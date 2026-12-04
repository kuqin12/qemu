/*
 * Execute a guest monitor from MSEG, including SEA-style VMCS relocation.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>

#define MSEG 0x400000
#define VMCS 0x200000
#define VMXON 0x201000
#define CF_ZF 0x41

static void outl(uint16_t port, uint32_t value)
{
    asm volatile("outl %0, %1" : : "a"(value), "d"(port));
}

static void outb(uint16_t port, uint8_t value)
{
    asm volatile("outb %0, %1" : : "a"(value), "d"(port));
}

static void puts_debug(const char *s)
{
    while (*s) {
        outb(0xe9, *s++);
    }
}

__attribute__((noreturn))
static void fail(unsigned line)
{
    puts_debug("STM FAIL\n");
    outl(0xf4, line);
    for (;;) {
        asm volatile("hlt");
    }
}

#define CHECK(x) do { if (!(x)) { fail(__LINE__); } } while (0)

static uint64_t rdmsr(uint32_t index)
{
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(index));
    return lo | ((uint64_t)hi << 32);
}

static void wrmsr(uint32_t index, uint64_t value)
{
    asm volatile("wrmsr" : : "c"(index), "a"((uint32_t)value),
                 "d"((uint32_t)(value >> 32)));
}

static uint64_t vmread(uint64_t field)
{
    uint64_t value, flags;
    asm volatile("vmread %2, %0; pushfq; popq %1"
                 : "=r"(value), "=r"(flags) : "r"(field) : "cc");
    CHECK(!(flags & CF_ZF));
    return value;
}

static void vmwrite(uint64_t field, uint64_t value)
{
    uint64_t flags;
    asm volatile("vmwrite %1, %2; pushfq; popq %0"
                 : "=r"(flags) : "r"(value), "r"(field) : "cc");
    CHECK(!(flags & CF_ZF));
}

static uint64_t vmcall(uint64_t api, uint64_t *buffer, uint64_t size,
                       uint64_t pages)
{
    uint64_t flags;
    asm volatile("vmcall; pushfq; popq %1"
                 : "+a"(api), "=r"(flags), "+b"(buffer), "+c"(size),
                   "+d"(pages)
                 : : "rsi", "rdi", "r8", "r9", "r10", "r11",
                     "cc", "memory");
    CHECK(!(flags & CF_ZF));
    return api;
}

extern const uint8_t stm_entry[], stm_entry_end[], smm_entry[], smm_entry_end[];
extern void ud_handler(void), gp_handler(void);
volatile uint64_t fault_resume;
volatile unsigned fault_vector;

static struct {
    uint16_t offset_lo, selector;
    uint8_t ist, type;
    uint16_t offset_mid;
    uint32_t offset_hi, reserved;
} idt[32];

static void install_fault_handlers(void)
{
    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } idtr = { sizeof(idt) - 1, (uintptr_t)idt };
    unsigned vectors[] = { 6, 13 };
    uintptr_t handlers[] = { (uintptr_t)ud_handler, (uintptr_t)gp_handler };
    unsigned i;

    for (i = 0; i < 2; i++) {
        unsigned v = vectors[i];
        idt[v].offset_lo = handlers[i];
        idt[v].selector = 8;
        idt[v].type = 0x8e;
        idt[v].offset_mid = handlers[i] >> 16;
        idt[v].offset_hi = handlers[i] >> 32;
    }
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
}

#define EXPECT_FAULT(insn, vector, ...) do {                            \
    fault_vector = 0;                                                  \
    asm volatile("lea 1f(%%rip), %%r11\n"                               \
                 "mov %%r11, fault_resume(%%rip)\n"                    \
                 insn "\n1:\n" : : __VA_ARGS__                        \
                 : "r11", "cc", "memory");                             \
    fault_resume = 0;                                                  \
    CHECK(fault_vector == (vector));                                   \
} while (0)

/*
 * This code is copied, not called by the test. Only a real VMCALL transition
 * can execute it. Its stack, CR3, selectors and exit reason are checked before
 * the VMCS is cleared/copied and VMLAUNCH returns to the caller.
 */
asm(
    ".pushsection .text\n"
    ".global stm_entry, stm_entry_end, smm_entry, smm_entry_end\n"
    ".global ud_handler, gp_handler\n"
    "ud_handler:\n"
    "push %rax\n"
    "mov fault_resume(%rip), %rax\n"
    "test %rax, %rax\n"
    "jz 9f\n"
    "mov %rax, 8(%rsp)\n"
    "movl $6, fault_vector(%rip)\n"
    "pop %rax\n"
    "iretq\n"
    "gp_handler:\n"
    "push %rax\n"
    "mov fault_resume(%rip), %rax\n"
    "test %rax, %rax\n"
    "jz 9f\n"
    "mov %rax, 16(%rsp)\n"
    "movl $13, fault_vector(%rip)\n"
    "pop %rax\n"
    "add $8, %rsp\n"
    "iretq\n"
    "stm_entry:\n"
    "cmp $0x40f000, %rsp\n"
    "jne 9f\n"
    "mov %cs, %r8w\n"
    "cmp $8, %r8w\n"
    "jne 9f\n"
    "mov %ss, %r8w\n"
    "cmp $16, %r8w\n"
    "jne 9f\n"
    "mov $0x4402, %r8\n"
    "vmread %r8, %r9\n"
    "cmp $0x20000012, %r9\n"
    "jne 9f\n"
    "mov $0x6802, %r8\n"
    "vmread %r8, %r9\n"
    "mov %cr3, %r10\n"
    "cmp %r9, %r10\n"
    "jne 9f\n"
    "xor %rcx, %rax\n"
    "add %rdx, %rax\n"
    "mov %rax, (%rbx)\n"
    "incq 8(%rbx)\n"
    "push %rax\n"
    "mov $0xc0000080, %ecx\n"
    "rdmsr\n"
    "xor $1, %eax\n"
    "wrmsr\n"
    "mov $0x277, %ecx\n"
    "mov $0x06060606, %eax\n"
    "mov %eax, %edx\n"
    "wrmsr\n"
    "pop %rax\n"
    "sub $16, %rsp\n"
    "vmptrst (%rsp)\n"
    "vmclear (%rsp)\n"
    "jbe 9f\n"
    "mov (%rsp), %rsi\n"
    "mov $0x402000, %rdi\n"
    "mov $512, %rcx\n"
    "cld\n"
    "rep movsq\n"
    "movq $0x402000, (%rsp)\n"
    "vmptrld (%rsp)\n"
    "jbe 9f\n"
    "mov $0x681e, %r8\n"
    "vmread %r8, %r9\n"
    "mov $0x440c, %r10\n"
    "vmread %r10, %r11\n"
    "add %r11, %r9\n"
    "vmwrite %r9, %r8\n"
    "mov $0x6820, %r8\n"
    "vmread %r8, %r9\n"
    "and $-66, %r9\n"
    "vmwrite %r9, %r8\n"
    "mov $0x4012, %r8\n"
    "vmread %r8, %r9\n"
    "or $0x800, %r9\n"
    "vmwrite %r9, %r8\n"
    "vmxoff\n"
    "jnz 9f\n"
    "mov $0x4400, %r8\n"
    "vmread %r8, %r9\n"
    "cmp $23, %r9\n"
    "jne 9f\n"
    "vmcall\n"
    "jnz 9f\n"
    "vmread %r8, %r9\n"
    "cmp $1, %r9\n"
    "jne 9f\n"
    "vmresume\n"
    "jnz 9f\n"
    "mov $0x4400, %r8\n"
    "vmread %r8, %r9\n"
    "cmp $5, %r9\n"
    "jne 9f\n"
    "mov $0x2800, %r8\n"
    "xor %r9d, %r9d\n"
    "vmwrite %r9, %r8\n"
    "vmlaunch\n"
    "jnz 9f\n"
    "mov $0x4400, %r8\n"
    "vmread %r8, %r9\n"
    "cmp $7, %r9\n"
    "jne 9f\n"
    "mov $0x2800, %r8\n"
    "mov $0x200000, %r9\n"
    "vmwrite %r9, %r8\n"
    "vmlaunch\n"
    "9: mov $0x7f, %eax\n"
    "out %al, $0xf4\n"
    "hlt\n"
    "jmp 9b\n"
    "stm_entry_end:\n"
    ".code16\n"
    "smm_entry:\n"
    "mov $0x9b, %ecx\n"
    "mov $0x400001, %eax\n"
    "xor %edx, %edx\n"
    "wrmsr\n"
    "mov $0x400800, %esi\n"
    "incl (%esi)\n"
    "rsm\n"
    "smm_entry_end:\n"
    ".code64\n"
    ".popsection\n"
);

static void copy_bytes(uint8_t *to, const uint8_t *from, unsigned size)
{
    while (size--) {
        *to++ = *from++;
    }
}

int main(void)
{
    volatile uint32_t *header = (void *)MSEG;
    uint64_t ptr = VMXON, flags, cr0, cr3, cr4, original_cr3;
    uint64_t buffer[2];
    uint64_t original_pat, original_efer, value;
    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } gdtr;
    unsigned i;

    buffer[0] = buffer[1] = 0;
    puts_debug("STM test start\n");
    outl(0xcf8, 0x8000f840);
    outl(0xcfc, 0x601);
    outl(0xcf8, 0x8000f844);
    outb(0xcfc, 0x80);
    install_fault_handlers();
    EXPECT_FAULT("vmcall", 6);
    if (!rdmsr(0x480)) {
        EXPECT_FAULT("vmxon %0", 6, "m"(ptr));
        puts_debug("STM disabled: PASS\n");
        return 0;
    }
    for (i = 0; i < 0x10000 / 4; i++) {
        header[i] = 0;
    }
    for (i = 0; i < 0x2000 / 4; i++) {
        ((volatile uint32_t *)VMCS)[i] = 0;
    }
    CHECK((rdmsr(0x480) >> 49) & 1);
    CHECK(((rdmsr(0x480) >> 32) & 0x1fff) == 4096);
    CHECK(!(rdmsr(0x486) & ~rdmsr(0x487)));
    CHECK(!(rdmsr(0x488) & ~rdmsr(0x489)));
    *(volatile uint32_t *)VMXON = (uint32_t)rdmsr(0x480);
    *(volatile uint32_t *)VMCS = (uint32_t)rdmsr(0x480);
    /* Match the revision-0 MSEG header shipped in STM/SEA images. */
    CHECK((rdmsr(0x485) >> 32) == 0);
    header[0] = 0;
    header[1] = 1;
    asm volatile("sgdt %0" : "=m"(gdtr));
    asm volatile("mov %%cr3, %0" : "=r"(original_cr3));
    header[2] = gdtr.limit;
    header[3] = gdtr.base - MSEG;
    header[4] = 8;
    header[5] = 0x1000;
    header[6] = 0xf000;
    header[7] = original_cr3 - MSEG;
    copy_bytes((void *)(MSEG + 0x1000), stm_entry, stm_entry_end - stm_entry);
    copy_bytes((void *)0x38000, smm_entry, smm_entry_end - smm_entry);

    /* Q35 APMC SMI enable. */
    outl(0x630, 0x21);
    outb(0xb2, 0);
    while (!(rdmsr(0x9b) & 1)) {
        asm volatile("pause");
    }
    puts_debug("SMM configured MSEG\n");
    EXPECT_FAULT("wrmsr", 13, "c"(0x9b), "a"(MSEG | 1), "d"(0));
    EXPECT_FAULT("wrmsr", 13, "c"(0x480), "a"(0), "d"(0));
    if (!(rdmsr(0x3a) & 1)) {
        wrmsr(0x3a, 5);
    }
    CHECK((rdmsr(0x3a) & 5) == 5);
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= rdmsr(0x486);
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= rdmsr(0x488);
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    asm volatile("vmxon %1; pushfq; popq %0"
                 : "=r"(flags) : "m"(ptr) : "cc", "memory");
    CHECK(!(flags & CF_ZF));
    asm volatile("vmxon %1; pushfq; popq %0"
                 : "=r"(flags) : "m"(ptr) : "cc", "memory");
    CHECK((flags & CF_ZF) == 1);
    EXPECT_FAULT("mov %0, %%cr4", 13, "r"(cr4 & ~(1ULL << 13)));
    EXPECT_FAULT("mov %0, %%cr3", 13, "r"(1ULL << 63));
    ptr = VMCS + 1;
    asm volatile("vmptrld %1; pushfq; popq %0"
                 : "=r"(flags) : "m"(ptr) : "cc", "memory");
    CHECK((flags & CF_ZF) == 1);
    ptr = VMCS;
    asm volatile("vmclear %1; pushfq; popq %0"
                 : "=r"(flags) : "m"(ptr) : "cc", "memory");
    CHECK(!(flags & CF_ZF));
    asm volatile("vmptrld %1; pushfq; popq %0"
                 : "=r"(flags) : "m"(ptr) : "cc", "memory");
    CHECK(!(flags & CF_ZF));
    vmwrite(0x2800, VMCS);
    vmwrite(0x400c, (1U << 2) | (1U << 9) | (1U << 18) | (1U << 20));
    vmwrite(0x4012, (1U << 2) | (1U << 9) | (1U << 14) | (1U << 15));

    /* 64-bit field high-half access and memory operand decoding. */
    vmwrite(0x2808, 0x1122334455667788ULL);
    CHECK(vmread(0x2809) == 0x11223344);
    vmwrite(0x2809, 0xaabbccdd);
    CHECK(vmread(0x2808) == 0xaabbccdd55667788ULL);
    value = 0x123456789abcdef0ULL;
    asm volatile("vmwrite %0, %1" : : "m"(value), "r"(0x2808ULL) : "cc");
    value = 0;
    asm volatile("vmread %1, %0" : "=m"(value) : "r"(0x2808ULL) : "cc");
    CHECK(value == 0x123456789abcdef0ULL);
    asm volatile("vmwrite %1, %2; pushfq; popq %0"
                 : "=r"(flags) : "r"(0ULL), "r"(0x4400ULL) : "cc");
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 13);
    value = 0xdeadbeef;
    asm volatile("vmread %2, %0; pushfq; popq %1"
                 : "+r"(value), "=r"(flags) : "r"(0x1234ULL) : "cc");
    CHECK(value == 0xdeadbeef);
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 12);

    /* Failed entry must not leave SMM/SMRAM translation state behind. */
    header[0]++;
    asm volatile("vmcall; pushfq; popq %0" : "=r"(flags) : : "cc", "memory");
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 22);
    header[0]--;
    header[1] = 3;
    asm volatile("vmcall; pushfq; popq %0" : "=r"(flags) : : "cc", "memory");
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 24);
    header[1] = 1;
    vmwrite(0x400c, 1U << 31);
    asm volatile("vmcall; pushfq; popq %0" : "=r"(flags) : : "cc", "memory");
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 20);
    vmwrite(0x400c, (1U << 2) | (1U << 9) | (1U << 18) | (1U << 20));
    asm volatile("vmlaunch; pushfq; popq %0" : "=r"(flags) : : "cc", "memory");
    CHECK((flags & CF_ZF) == 0x40 && vmread(0x4400) == 7);

    original_pat = rdmsr(0x277);
    original_efer = rdmsr(0xc0000080);
    for (i = 0; i < 3; i++) {
        uint64_t expected = ((0x10101 + i) ^ 0x12345678) + 0x87654321;
        CHECK(vmcall(0x10101 + i, buffer, 0x12345678, 0x87654321) == expected);
        CHECK(buffer[0] == expected && buffer[1] == i + 1);
        asm volatile("mov %%cr3, %0" : "=r"(cr3));
        CHECK(cr3 == original_cr3);
        CHECK(rdmsr(0x277) == original_pat);
        CHECK(rdmsr(0xc0000080) == original_efer);
        asm volatile("vmptrst %0" : "=m"(ptr) : : "memory", "cc");
        CHECK(ptr == VMCS);
    }
    outb(0xb2, 0);
    while (header[0x800 / 4] != 2) {
        asm volatile("pause");
    }
    CHECK(vmread(0x2800) == VMCS);
    asm volatile("vmxoff; pushfq; popq %0" : "=r"(flags) : : "cc");
    CHECK(!(flags & CF_ZF));
    EXPECT_FAULT("vmcall", 6);
    puts_debug("STM MSEG execution and return: PASS\n");
    return 0;
}
