/*
 * Bounded VMX-root -> STM -> VMX-root execution for firmware testing.
 *
 * Intel SDM, Vol. 3C, 32.15.6 and 32.15.7.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/log.h"
#include "accel/tcg/cpu-ldst.h"
#include "exec/cputlb.h"
#include "system/memory.h"
#include "tcg/helper-tcg.h"
#include "tcg/stm.h"

enum {
    VMCS_EXECUTIVE = 0x200c,
    VMCS_LINK = 0x2800,
    VMCS_DEBUGCTL = 0x2802,
    VMCS_PAT = 0x2804,
    VMCS_EFER = 0x2806,
    VMCS_EXIT_CTLS = 0x400c,
    VMCS_ENTRY_CTLS = 0x4012,
    VMCS_ENTRY_MSR_COUNT = 0x4014,
    VMCS_ENTRY_INTR = 0x4016,
    VMCS_ERROR = 0x4400,
    VMCS_EXIT_REASON = 0x4402,
    VMCS_EXIT_LENGTH = 0x440c,
    VMCS_INTERRUPTIBILITY = 0x4824,
    VMCS_ACTIVITY = 0x4826,
    VMCS_SMBASE = 0x4828,
    VMCS_SYSENTER_CS = 0x482a,
    VMCS_CR0 = 0x6800,
    VMCS_CR3 = 0x6802,
    VMCS_CR4 = 0x6804,
    VMCS_DR7 = 0x681a,
    VMCS_RSP = 0x681c,
    VMCS_RIP = 0x681e,
    VMCS_RFLAGS = 0x6820,
    VMCS_PENDING_DEBUG = 0x6822,
    VMCS_SYSENTER_ESP = 0x6824,
    VMCS_SYSENTER_EIP = 0x6826,
};

/*
 * The opaque, guest-resident VMCS layout is migration-stable.  In particular,
 * VMCLEAR must flush all state: SEA copies a cleared VMCS into MSEG.
 * Bytes 0..7 are the architectural revision/abort words; byte 8 is launch state.
 */
static unsigned vmcs_offset(unsigned field)
{
    unsigned width = (field >> 13) & 3;
    unsigned type = (field >> 10) & 3;
    unsigned index = (field >> 1) & 31;

    return 16 + ((width * 4 + type) * 32 + index) * 8;
}

static bool vmcs_field_supported(target_ulong field)
{
    if ((field & 1) && ((field >> 13) & 3) != 1) {
        return false;
    }
    switch (field & ~(target_ulong)1) {
    case 0x0800 ... 0x080e: /* Guest selectors */
    case 0x0c00 ... 0x0c0c: /* Host selectors */
    case 0x2006 ... 0x200c: /* MSR lists and executive VMCS */
    case 0x2800 ... 0x2808: /* Guest link pointer and MSRs */
    case 0x2c00 ... 0x2c04: /* Host MSRs */
    case 0x4000 ... 0x401e: /* Controls */
    case 0x4400 ... 0x440e: /* Exit information */
    case 0x4800 ... 0x482a: /* Guest segments and non-register state */
    case 0x4c00:           /* Host SYSENTER_CS */
    case 0x6000 ... 0x600e: /* CR masks, shadows and targets */
    case 0x6400 ... 0x640a: /* Exit qualification and I/O state */
    case 0x6800 ... 0x6826: /* Guest natural-width state */
    case 0x6c00 ... 0x6c16: /* Host natural-width state */
        return true;
    default:
        return false;
    }
}

static uint64_t vmcs_read(CPUX86State *env, unsigned field)
{
    return x86_ldq_phys(env_cpu(env), env->stm_vmcs + vmcs_offset(field));
}

static void vmcs_write(CPUX86State *env, unsigned field, uint64_t value)
{
    x86_stq_phys(env_cpu(env), env->stm_vmcs + vmcs_offset(field), value);
}

static void vmx_result(CPUX86State *env, unsigned flags)
{
    unsigned mask = CC_C | CC_P | CC_A | CC_Z | CC_S | CC_O;

    cpu_load_eflags(env, (cpu_compute_eflags(env) & ~mask) | flags, mask);
}

static void vmx_fail(CPUX86State *env, unsigned error)
{
    if (env->stm_vmcs == UINT64_MAX) {
        vmx_result(env, CC_C);
    } else {
        vmcs_write(env, VMCS_ERROR, error);
        vmx_result(env, CC_Z);
    }
}

static void vmx_check(CPUX86State *env, bool vmxon, uintptr_t ra)
{
    if (!env_archcpu(env)->tcg_stm ||
        !(env->features[FEAT_1_ECX] & CPUID_EXT_VMX) ||
        !(env->cr[4] & CR4_VMXE_MASK) ||
        !(env->hflags & HF_CS64_MASK) ||
        (vmxon && (env->hflags & HF_SMM_MASK) && !env->stm_active) ||
        (!vmxon && !env->stm_vmx_active)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    if ((env->hflags & HF_CPL_MASK) != 0) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
}

static bool physical_range_valid(CPUX86State *env, uint64_t pa,
                                 unsigned size, bool write)
{
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    uint64_t max = MAKE_64BIT_MASK(0, env_archcpu(env)->phys_bits);

    return pa <= max && size - 1 <= max - pa &&
           address_space_access_valid(cpu_addressspace(env_cpu(env), attrs),
                                      pa, size, write, attrs);
}

static bool vmcs_address_valid(CPUX86State *env, uint64_t pa)
{
    return !(pa & 0xfff) &&
           physical_range_valid(env, pa, STM_VMCS_SIZE, true);
}

uint64_t stm_vmx_msr(CPUX86State *env, uint32_t index)
{
    switch (index) {
    case MSR_IA32_VMX_BASIC:
        return STM_VMCS_REVISION | ((uint64_t)STM_VMCS_SIZE << 32) |
               (1ULL << 49) | (6ULL << 50) | (1ULL << 55);
    case MSR_IA32_VMX_EXIT_CTLS:
    case MSR_IA32_VMX_TRUE_EXIT_CTLS:
        return (uint64_t)STM_EXIT_CTLS << 32;
    case MSR_IA32_VMX_ENTRY_CTLS:
    case MSR_IA32_VMX_TRUE_ENTRY_CTLS:
        return (uint64_t)STM_ENTRY_CTLS << 32;
    case MSR_IA32_VMX_MISC:
        return ((uint64_t)STM_MSEG_REVISION << 32) | (1U << 15);
    case MSR_IA32_VMX_CR0_FIXED0:
        return STM_CR0_FIXED0;
    case MSR_IA32_VMX_CR0_FIXED1:
        return STM_CR0_FIXED1;
    case MSR_IA32_VMX_CR4_FIXED0:
        return CR4_VMXE_MASK;
    case MSR_IA32_VMX_CR4_FIXED1:
        return (uint32_t)~cr4_reserved_bits(env);
    case MSR_IA32_VMX_VMCS_ENUM:
        return 0x2a;
    default:
        /* No non-root execution, EPT, VPID, VM functions or secondary controls. */
        return 0;
    }
}

void helper_stm_pointer(CPUX86State *env, target_ulong addr, uint32_t op)
{
    uintptr_t ra = GETPC();
    uint64_t pa;

    vmx_check(env, op == STM_VMXON, ra);
    if (op == STM_VMXON) {
        if ((env->cr[0] & STM_CR0_FIXED0) != STM_CR0_FIXED0 ||
            (env->cr[0] & ~(uint64_t)STM_CR0_FIXED1) ||
            (env->cr[4] & cr4_reserved_bits(env)) ||
            (env->msr_ia32_feature_control &
             (FEATURE_CONTROL_LOCKED |
              FEATURE_CONTROL_VMXON_ENABLED_OUTSIDE_SMX)) !=
            (FEATURE_CONTROL_LOCKED |
             FEATURE_CONTROL_VMXON_ENABLED_OUTSIDE_SMX)) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        if (env->stm_vmx_active) {
            vmx_fail(env, 15);
            return;
        }
    }
    if (op == STM_VMPTRST) {
        cpu_stq_data_ra(env, addr, env->stm_vmcs, ra);
        vmx_result(env, 0);
        return;
    }
    pa = cpu_ldq_data_ra(env, addr, ra);
    if (!vmcs_address_valid(env, pa)) {
        if (op == STM_VMXON) {
            vmx_result(env, CC_C);
        } else {
            vmx_fail(env, op == STM_VMCLEAR ? 2 : 9);
        }
        return;
    }
    if (op != STM_VMXON && pa == env->stm_vmxon) {
        vmx_fail(env, op == STM_VMCLEAR ? 3 : 10);
        return;
    }
    if (op != STM_VMCLEAR &&
        x86_ldl_phys(env_cpu(env), pa) != STM_VMCS_REVISION) {
        if (op == STM_VMXON) {
            vmx_result(env, CC_C);
        } else {
            vmx_fail(env, 11);
        }
        return;
    }
    switch (op) {
    case STM_VMXON:
        env->stm_vmx_active = true;
        env->stm_vmxon = pa;
        env->stm_vmcs = UINT64_MAX;
        break;
    case STM_VMCLEAR:
        x86_stl_phys(env_cpu(env), pa + 8, 0);
        if (pa == env->stm_vmcs) {
            env->stm_vmcs = UINT64_MAX;
        }
        break;
    case STM_VMPTRLD:
        env->stm_vmcs = pa;
        break;
    default:
        g_assert_not_reached();
    }
    vmx_result(env, 0);
}

void helper_stm_vmcs(CPUX86State *env, target_ulong field,
                     target_ulong operand, uint32_t op)
{
    uintptr_t ra = GETPC();
    uint64_t value;
    unsigned width = (field >> 13) & 3;

    vmx_check(env, false, ra);
    if (env->stm_vmcs == UINT64_MAX) {
        vmx_result(env, CC_C);
        return;
    }
    if (!vmcs_field_supported(field)) {
        qemu_log_mask(LOG_UNIMP, "STM: unsupported VMCS field 0x"
                      TARGET_FMT_lx "\n", field);
        vmx_fail(env, 12);
        return;
    }
    if ((op & STM_VMCS_WRITE) && ((field >> 10) & 3) == 1) {
        vmx_fail(env, 13);
        return;
    }
    if (op & STM_VMCS_WRITE) {
        value = op & STM_VMCS_MEMORY ?
                cpu_ldq_data_ra(env, operand, ra) : operand;
        if (field & 1) {
            value = (vmcs_read(env, field) & UINT32_MAX) |
                    (value << 32);
        } else if (width == 0) {
            value = (uint16_t)value;
        } else if (width == 2) {
            value = (uint32_t)value;
        }
        vmcs_write(env, field, value);
    } else {
        value = vmcs_read(env, field);
        if (field & 1) {
            value >>= 32;
        } else if (width == 0) {
            value = (uint16_t)value;
        } else if (width == 2) {
            value = (uint32_t)value;
        }
        if (op & STM_VMCS_MEMORY) {
            cpu_stq_data_ra(env, operand, value, ra);
        } else {
            env->regs[operand] = value;
        }
    }
    vmx_result(env, 0);
}

static void save_segment(CPUX86State *env, const SegmentCache *seg, int i)
{
    vmcs_write(env, 0x0800 + i * 2, seg->selector);
    vmcs_write(env, 0x4800 + i * 2, seg->limit);
    vmcs_write(env, 0x4814 + i * 2,
               ((seg->flags >> 8) & 0xf0ff) |
               (seg->flags & DESC_P_MASK ? 0 : 1U << 16));
    vmcs_write(env, 0x6806 + i * 2, seg->base);
}

static void save_caller(CPUX86State *env, unsigned len)
{
    uint32_t controls = vmcs_read(env, VMCS_EXIT_CTLS);
    uint32_t blocking = (env->hflags2 & HF2_NMI_MASK) ? 8 : 0;
    int i;

    for (i = 0; i < 6; i++) {
        save_segment(env, &env->segs[i], i);
    }
    save_segment(env, &env->ldt, 6);
    save_segment(env, &env->tr, 7);
    vmcs_write(env, 0x4810, env->gdt.limit);
    vmcs_write(env, 0x4812, env->idt.limit);
    vmcs_write(env, 0x6816, env->gdt.base);
    vmcs_write(env, 0x6818, env->idt.base);
    vmcs_write(env, VMCS_CR0, env->cr[0]);
    vmcs_write(env, VMCS_CR3, env->cr[3]);
    vmcs_write(env, VMCS_CR4, env->cr[4]);
    vmcs_write(env, VMCS_RIP, env->eip);
    vmcs_write(env, VMCS_RSP, env->regs[R_ESP]);
    vmcs_write(env, VMCS_RFLAGS, cpu_compute_eflags(env) & ~RF_MASK);
    vmcs_write(env, VMCS_SYSENTER_CS, env->sysenter_cs);
    vmcs_write(env, VMCS_SYSENTER_ESP, env->sysenter_esp);
    vmcs_write(env, VMCS_SYSENTER_EIP, env->sysenter_eip);
    vmcs_write(env, VMCS_SMBASE, env->smbase);
    vmcs_write(env, VMCS_INTERRUPTIBILITY, blocking);
    vmcs_write(env, VMCS_ACTIVITY, 0);
    vmcs_write(env, VMCS_PENDING_DEBUG, 0);
    vmcs_write(env, VMCS_EXECUTIVE, env->stm_vmxon);
    vmcs_write(env, VMCS_EXIT_REASON, (1U << 29) | 18);
    vmcs_write(env, VMCS_EXIT_LENGTH, len);
    vmcs_write(env, 0x4404, 0);
    vmcs_write(env, 0x4408, 0);
    vmcs_write(env, 0x6400, 0);
    if (controls & (1U << 2)) {
        vmcs_write(env, VMCS_DR7, env->dr[7]);
        vmcs_write(env, VMCS_DEBUGCTL, 0);
    }
    if (controls & (1U << 18)) {
        vmcs_write(env, VMCS_PAT, env->pat);
    }
    if (controls & (1U << 20)) {
        vmcs_write(env, VMCS_EFER, env->efer);
    }
}

static bool stm_enter(CPUX86State *env, unsigned len)
{
    CPUState *cs = env_cpu(env);
    uint32_t base = env->msr_smm_monitor_ctl & 0xfffff000;
    uint32_t header[8], cr4, flags;
    uint16_t code, data;
    int i;

    if ((env->hflags & HF_SMM_MASK) ||
        !(env->msr_smm_monitor_ctl & 1)) {
        vmx_fail(env, 1);
        return false;
    }
    if (env->stm_vmcs == UINT64_MAX) {
        vmx_result(env, CC_C);
        return false;
    }
    if (x86_ldl_phys(cs, env->stm_vmcs + 8)) {
        vmx_fail(env, 19);
        return false;
    }
    if (vmcs_read(env, VMCS_EXIT_CTLS) & ~STM_EXIT_CTLS) {
        vmx_fail(env, 20);
        return false;
    }
    if (env->hflags & HF_INHIBIT_IRQ_MASK) {
        qemu_log_mask(LOG_UNIMP, "STM: VMCALL in an interrupt shadow\n");
        vmx_fail(env, 1);
        return false;
    }

    /* MSEG is read through the SMM address space, including on failed entry. */
    env->hflags |= HF_SMM_MASK;
    for (i = 0; i < ARRAY_SIZE(header); i++) {
        header[i] = x86_ldl_phys(cs, (uint64_t)base + i * 4);
    }
    env->hflags &= ~HF_SMM_MASK;
    if (header[0] != STM_MSEG_REVISION) {
        vmx_fail(env, 22);
        return false;
    }
    if (header[1] != 1) {
        vmx_fail(env, 24);
        return false;
    }
    save_caller(env, len);
    env->stm_active = true;
    env->hflags |= HF_SMM_MASK;
    env->hflags2 |= HF2_NMI_MASK;
    env->hflags &= ~HF_INHIBIT_IRQ_MASK;

    /* Changing paging modes must not leave translations from the caller. */
    cpu_x86_update_cr0(env, env->cr[0] & ~CR0_PG_MASK);
    cpu_load_efer(env, env->efer | MSR_EFER_LME | MSR_EFER_LMA);
    cr4 = (env->cr[4] & ~(CR4_MCE_MASK | CR4_PGE_MASK | CR4_CET_MASK |
                         CR4_PCIDE_MASK | CR4_PSE_MASK)) | CR4_PAE_MASK;
    cpu_x86_update_cr4(env, cr4);
    cpu_x86_update_cr3(env, ((base + header[7]) & 0xfffff000) |
                      (header[7] & 0x18));
    cpu_x86_update_cr0(env, (env->cr[0] & (CR0_CD_MASK | CR0_NW_MASK)) |
                      STM_CR0_FIXED0 | CR0_ET_MASK | CR0_MP_MASK);
    helper_set_dr(env, 7, DR7_FIXED_1);
    cpu_load_eflags(env, 2, ~0U);
    code = header[4] & 0xfff8;
    if (!code) {
        code = 8;
    }
    data = code + 8;
    if (!data) {
        data = 8;
    }
    flags = DESC_P_MASK | DESC_S_MASK | DESC_G_MASK |
            DESC_W_MASK | DESC_A_MASK;
    for (i = 0; i < 6; i++) {
        cpu_x86_load_seg_cache(env, i, i == R_CS ? code : data, 0,
                              UINT32_MAX, flags | (i == R_CS ?
                              DESC_CS_MASK | DESC_L_MASK : DESC_B_MASK));
    }
    env->ldt = (SegmentCache) { 0 };
    env->gdt.base = (uint32_t)(base + header[3]);
    env->gdt.limit = (uint16_t)header[2];
    env->idt.limit = 0;
    env->eip = (uint32_t)(base + header[5]);
    env->regs[R_ESP] = (uint32_t)(base + header[6]);
    tlb_flush(cs);
    qemu_log_mask(CPU_LOG_INT, "STM: MSEG entry at 0x" TARGET_FMT_lx "\n",
                  env->eip);
    return true;
}

static SegmentCache load_segment(CPUX86State *env, int i)
{
    uint32_t ar = vmcs_read(env, 0x4814 + i * 2);
    SegmentCache seg = {
        .selector = vmcs_read(env, 0x0800 + i * 2),
        .limit = vmcs_read(env, 0x4800 + i * 2),
        .base = vmcs_read(env, 0x6806 + i * 2),
        .flags = (ar & 0xf0ff) << 8,
    };

    if (ar & (1U << 16)) {
        seg.flags &= ~DESC_P_MASK;
    }
    return seg;
}

static bool canonical(uint64_t value, uint64_t cr4)
{
    int bits = cr4 & CR4_LA57_MASK ? 57 : 48;

    return (int64_t)value == sextract64(value, 0, bits);
}

static bool entry_msrs_valid(CPUX86State *env)
{
    uint64_t pa = vmcs_read(env, 0x200a);
    uint32_t count = vmcs_read(env, VMCS_ENTRY_MSR_COUNT);
    CPUState *cs = env_cpu(env);
    unsigned i;

    if (!count) {
        return true;
    }
    if (count > 512 || (pa & 15) ||
        !physical_range_valid(env, pa, count * 16, false)) {
        return false;
    }
    /* SEA restores a disabled PMU. Other MSR-list operations are not modeled. */
    for (i = 0; i < count; i++, pa += 16) {
        if (x86_ldl_phys(cs, pa) != MSR_CORE_PERF_GLOBAL_CTRL ||
            x86_ldl_phys(cs, pa + 4) || x86_ldq_phys(cs, pa + 8)) {
            qemu_log_mask(LOG_UNIMP, "STM: unsupported VM-entry MSR list\n");
            return false;
        }
    }
    return true;
}

static bool stm_return(CPUX86State *env, bool resume)
{
    CPUState *cs = env_cpu(env);
    uint32_t controls, blocking;
    uint64_t cr0, cr3, cr4, efer, link, rflags, pat;
    SegmentCache segs[8];
    int i;

    if (env->stm_vmcs == UINT64_MAX) {
        vmx_result(env, CC_C);
        return false;
    }
    if (!!x86_ldl_phys(cs, env->stm_vmcs + 8) != resume) {
        vmx_fail(env, resume ? 5 : 4);
        return false;
    }
    controls = vmcs_read(env, VMCS_ENTRY_CTLS);
    if (!env->stm_active || !(env->hflags & HF_SMM_MASK) ||
        !(controls & (1U << 11)) || !(controls & (1U << 9)) ||
        (controls & ~STM_ENTRY_CTLS) ||
        (vmcs_read(env, VMCS_ENTRY_INTR) & (1U << 31))) {
        qemu_log_mask(LOG_UNIMP,
                      "STM: unsupported VM entry: VMCS=0x%" PRIx64
                      " controls=0x%x active=%d SMM=%d intr=0x%" PRIx64 "\n",
                      env->stm_vmcs, controls, env->stm_active,
                      !!(env->hflags & HF_SMM_MASK),
                      vmcs_read(env, VMCS_ENTRY_INTR));
        vmx_fail(env, 7);
        return false;
    }
    if (vmcs_read(env, VMCS_EXECUTIVE) != env->stm_vmxon) {
        vmx_fail(env, 18);
        return false;
    }
    if (env->hflags & HF_INHIBIT_IRQ_MASK) {
        vmx_fail(env, 26);
        return false;
    }
    cr0 = vmcs_read(env, VMCS_CR0);
    cr3 = vmcs_read(env, VMCS_CR3);
    cr4 = vmcs_read(env, VMCS_CR4);
    efer = controls & VMX_VM_ENTRY_LOAD_IA32_EFER ?
           vmcs_read(env, VMCS_EFER) : env->efer;
    link = vmcs_read(env, VMCS_LINK);
    rflags = vmcs_read(env, VMCS_RFLAGS);
    blocking = vmcs_read(env, VMCS_INTERRUPTIBILITY);
    pat = controls & VMX_VM_ENTRY_LOAD_IA32_PAT ?
          vmcs_read(env, VMCS_PAT) : env->pat;
    for (i = 0; i < 8; i++) {
        segs[i] = load_segment(env, i);
    }
    if ((cr0 & STM_CR0_FIXED0) != STM_CR0_FIXED0 ||
        (cr0 & ~(uint64_t)STM_CR0_FIXED1) ||
        (cr4 & (CR4_VMXE_MASK | CR4_PAE_MASK)) !=
        (CR4_VMXE_MASK | CR4_PAE_MASK) ||
        (cr4 & cr4_reserved_bits(env)) ||
        (cr3 >> env_archcpu(env)->phys_bits) ||
        !(efer & MSR_EFER_LME) ||
        (efer & ~(MSR_EFER_SCE | MSR_EFER_LME | MSR_EFER_LMA |
                  MSR_EFER_NXE)) ||
        !(segs[R_CS].flags & DESC_L_MASK) ||
        (segs[R_CS].flags & (DESC_B_MASK | DESC_DPL_MASK)) ||
        !(rflags & 2) || (rflags & (VM_MASK | 0xffffffffffc08028ULL)) ||
        (blocking & ~12U) || vmcs_read(env, VMCS_ACTIVITY) ||
        vmcs_read(env, VMCS_PENDING_DEBUG) ||
        ((controls & (1U << 2)) && vmcs_read(env, VMCS_DEBUGCTL)) ||
        !canonical(vmcs_read(env, VMCS_RIP), cr4) ||
        !canonical(vmcs_read(env, VMCS_RSP), cr4)) {
        qemu_log_mask(LOG_UNIMP, "STM: unsupported/invalid return state\n");
        vmx_fail(env, 7);
        return false;
    }
    for (i = 0; i < 8; i++) {
        if (!canonical(segs[i].base, cr4) ||
            (((pat >> (i * 8)) & 0xff) > 7) ||
            (((pat >> (i * 8)) & 0xff) == 2) ||
            (((pat >> (i * 8)) & 0xff) == 3)) {
            vmx_fail(env, 7);
            return false;
        }
    }
    if (link != UINT64_MAX &&
        (link == env->stm_vmxon || !vmcs_address_valid(env, link) ||
         x86_ldl_phys(cs, link) != STM_VMCS_REVISION)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "STM: invalid return VMCS-link pointer 0x%" PRIx64 "\n",
                      link);
        vmx_fail(env, 7);
        return false;
    }
    if (!canonical(vmcs_read(env, 0x6816), cr4) ||
        !canonical(vmcs_read(env, 0x6818), cr4) ||
        !canonical(vmcs_read(env, VMCS_SYSENTER_ESP), cr4) ||
        !canonical(vmcs_read(env, VMCS_SYSENTER_EIP), cr4) ||
        !entry_msrs_valid(env)) {
        vmx_fail(env, 7);
        return false;
    }

    /* All validation precedes architectural state changes. */
    x86_stl_phys(cs, env->stm_vmcs + 8, 1);
    cpu_x86_update_cr0(env, env->cr[0] & ~CR0_PG_MASK);
    cpu_load_efer(env, efer | MSR_EFER_LMA);
    cpu_x86_update_cr4(env, cr4);
    cpu_x86_update_cr3(env, cr3);
    cpu_x86_update_cr0(env, cr0);
    env->pat = pat;
    env->sysenter_cs = vmcs_read(env, VMCS_SYSENTER_CS);
    env->sysenter_esp = vmcs_read(env, VMCS_SYSENTER_ESP);
    env->sysenter_eip = vmcs_read(env, VMCS_SYSENTER_EIP);
    env->smbase = vmcs_read(env, VMCS_SMBASE);
    if (controls & (1U << 2)) {
        helper_set_dr(env, 7, vmcs_read(env, VMCS_DR7));
    }
    if (vmcs_read(env, VMCS_ENTRY_MSR_COUNT)) {
        env->msr_global_ctrl = 0;
    }
    for (i = 0; i < 6; i++) {
        cpu_x86_load_seg_cache(env, i, segs[i].selector, segs[i].base,
                              segs[i].limit, segs[i].flags);
    }
    env->ldt = segs[6];
    env->tr = segs[7];
    env->gdt.base = vmcs_read(env, 0x6816);
    env->gdt.limit = vmcs_read(env, 0x4810);
    env->idt.base = vmcs_read(env, 0x6818);
    env->idt.limit = vmcs_read(env, 0x4812);
    env->regs[R_ESP] = vmcs_read(env, VMCS_RSP);
    env->eip = vmcs_read(env, VMCS_RIP);
    cpu_load_eflags(env, rflags, ~0U);
    env->hflags &= ~(HF_SMM_MASK | HF_INHIBIT_IRQ_MASK);
    env->hflags2 &= ~(HF2_NMI_MASK | HF2_SMM_INSIDE_NMI_MASK);
    if (blocking & 8) {
        env->hflags2 |= HF2_NMI_MASK;
    }
    env->stm_active = false;
    env->stm_vmcs = link;
    tlb_flush(cs);
    qemu_log_mask(CPU_LOG_INT, "STM: returned to VMX root at 0x"
                  TARGET_FMT_lx "\n", env->eip);
    return true;
}

void helper_stm_control(CPUX86State *env, uint32_t op, uint32_t len)
{
    vmx_check(env, false, GETPC());
    switch (op) {
    case STM_VMCALL:
        if (stm_enter(env, len)) {
            return;
        }
        break;
    case STM_VMLAUNCH:
    case STM_VMRESUME:
        if (stm_return(env, op == STM_VMRESUME)) {
            return;
        }
        break;
    case STM_VMXOFF:
        if (env->stm_active) {
            vmx_fail(env, 23);
        } else {
            env->stm_vmx_active = false;
            env->stm_vmcs = UINT64_MAX;
            vmx_result(env, 0);
        }
        break;
    default:
        g_assert_not_reached();
    }
    env->eip += len;
}
