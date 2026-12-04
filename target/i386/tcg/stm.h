/*
 * Experimental TCG VMX-root STM calls.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef I386_TCG_STM_H
#define I386_TCG_STM_H

#define STM_VMCS_REVISION 1
#define STM_MSEG_REVISION 0
#define STM_VMCS_SIZE 4096

#define STM_EXIT_CTLS (VMX_VM_EXIT_SAVE_DEBUG_CONTROLS | \
                       VMX_VM_EXIT_HOST_ADDR_SPACE_SIZE | \
                       VMX_VM_EXIT_SAVE_IA32_PAT | VMX_VM_EXIT_SAVE_IA32_EFER)
#define STM_ENTRY_CTLS (VMX_VM_ENTRY_LOAD_DEBUG_CONTROLS | \
                        VMX_VM_ENTRY_IA32E_MODE | \
                        VMX_VM_ENTRY_DEACT_DUAL_MONITOR | \
                        VMX_VM_ENTRY_LOAD_IA32_PAT | VMX_VM_ENTRY_LOAD_IA32_EFER)
#define STM_CR0_FIXED0 (CR0_PE_MASK | CR0_PG_MASK | CR0_NE_MASK)
#define STM_CR0_FIXED1 (CR0_PE_MASK | CR0_MP_MASK | CR0_EM_MASK | \
                        CR0_TS_MASK | CR0_ET_MASK | CR0_NE_MASK | \
                        CR0_WP_MASK | CR0_AM_MASK | CR0_NW_MASK | \
                        CR0_CD_MASK | CR0_PG_MASK)

enum {
    STM_VMXON,
    STM_VMCLEAR,
    STM_VMPTRLD,
    STM_VMPTRST,
};

enum {
    STM_VMCALL,
    STM_VMLAUNCH,
    STM_VMRESUME,
    STM_VMXOFF,
};

#define STM_VMCS_WRITE 1
#define STM_VMCS_MEMORY 2

uint64_t stm_vmx_msr(CPUX86State *env, uint32_t index);

#endif
