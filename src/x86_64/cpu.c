/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/cpu.h"
#include "emu68/x86_64/memory_type.h"

// Initialization runs before SSE/AVX are available.
#pragma GCC target("general-regs-only")

struct CpuId {
    uint32_t eax, ebx, ecx, edx;
};

static struct CpuId cpuId(uint32_t leaf, uint32_t subleaf)
{
    struct CpuId result;
    __asm__ volatile("cpuid" : "=a"(result.eax), "=b"(result.ebx), "=c"(result.ecx), "=d"(result.edx)
        : "a"(leaf), "c"(subleaf) : "memory");
    return result;
}

static uint64_t readMsr(uint32_t index)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return ((uint64_t)high << 32) | low;
}

uint32_t cpuCacheBlockSize(void)
{
    if (cpuId(0, 0).eax < 1) { return 0; }
    struct CpuId features = cpuId(1, 0);
    if (!(features.edx & (1u << 19))) { return 0; }
    uint32_t size = ((features.ebx >> 8) & 255) * 8;
    return size && !(size & (size - 1)) ? size : 0;
}

static void writeMsr(uint32_t index, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(index), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

int cpuReadMemoryTypes(struct CpuMemoryTypes* result)
{
    if (!result) { return 0; }
    struct CpuId basic = cpuId(0, 0);
    enum CpuMemoryVendor vendor;
    if (basic.ebx == 0x756e6547 && basic.edx == 0x49656e69 && basic.ecx == 0x6c65746e) {
        vendor = CPU_MEMORY_INTEL;
    } else if (basic.ebx == 0x68747541 && basic.edx == 0x69746e65 && basic.ecx == 0x444d4163) {
        vendor = CPU_MEMORY_AMD;
    } else { return 0; }
    const uint32_t required = (1u << 5) | (1u << 12) | (1u << 16); // MSR, MTRR, PAT.
    if (basic.eax < 1 || (cpuId(1, 0).edx & required) != required ||
        cpuId(0x80000000, 0).eax < 0x80000008) { return 0; }
    unsigned physical_bits = cpuId(0x80000008, 0).eax & 255;
    if (physical_bits < 32 || physical_bits > 52) { return 0; }
    result->vendor = vendor;
    result->physical_bits = physical_bits;
    __asm__ volatile("mov %%cr0, %0" : "=r"(result->cr0));
    result->pat = readMsr(0x277);
    result->capability = readMsr(0xfe);
    result->default_type = readMsr(0x2ff);
    for (unsigned i = 0; i < 11; ++i) {
        unsigned index = i == 0 ? 0x250 : i < 3 ? 0x257 + i : 0x265 + i;
        result->fixed[i] = (result->capability & (1u << 8)) ? readMsr(index) : 0;
    }
    for (unsigned i = 0; i < 255; ++i) {
        result->variable[i].base = i < (result->capability & 255) ? readMsr(0x200 + i * 2) : 0;
        result->variable[i].mask = i < (result->capability & 255) ? readMsr(0x201 + i * 2) : 0;
    }
    result->amd_syscfg = vendor == CPU_MEMORY_AMD ? readMsr(0xc0010010) : 0;
    result->amd_top_mem2 = (result->amd_syscfg & (1u << 21)) ? readMsr(0xc001001d) : 0;
    return 1;
}

static void setMemoryTypes(uintptr_t cr0, uintptr_t cr4)
{
    // Program PAT with caching disabled and no cached translations. This is
    // per-CPU boot setup, before secondary CPUs can execute translated code.
    uintptr_t uncached = (cr0 | (1u << 30)) & ~(UINT64_C(1) << 29);
    uintptr_t no_global = cr4 & ~(uintptr_t)0x80;
    uintptr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr0; wbinvd; mov %1, %%cr4; mov %2, %%cr3"
        : : "r"(uncached), "r"(no_global), "r"(cr3) : "memory");
    // PAT entries 0=WB, 1=WT, 2=UC-, 3=UC, repeated for the upper four slots.
    writeMsr(0x277, UINT64_C(0x0007040600070406));
    __asm__ volatile("wbinvd; mov %0, %%cr3; mov %1, %%cr4; mov %2, %%cr0"
        : : "r"(cr3), "r"(cr4), "r"(cr0) : "memory");
}

const char* cpuInit(void)
{
    struct CpuId basic = cpuId(0, 0);
    if (basic.eax < 0xd) {
        return "CPU does not provide XSAVE enumeration";
    }
    struct CpuId features = cpuId(1, 0);
    if (!(features.edx & (1u << 4))) {
        return "CPU does not support TSC";
    }
    const uint32_t required_edx = (1u << 0) | (1u << 5) | (1u << 6) | (1u << 9) |
        (1u << 13) | (1u << 16) | (1u << 19) | (1u << 24) | (1u << 25) | (1u << 26);
    if ((features.edx & required_edx) != required_edx || !cpuCacheBlockSize()) {
        return "CPU requires x87, MSR, PAE, APIC, PGE, PAT, CLFLUSH, FXSR and SSE2";
    }
    if (!(features.ecx & (1u << 12))) {
        return "CPU does not support FMA";
    }
    if (!(features.ecx & (1u << 23))) {
        return "CPU does not support POPCNT";
    }
    if (!(features.ecx & (1u << 26)) || !(features.ecx & (1u << 28))) {
        return "CPU requires XSAVE and AVX";
    }
    struct CpuId extended = cpuId(0x80000000, 0);
    if (extended.eax < 0x80000001 || !(cpuId(0x80000001, 0).edx & (1u << 20))) {
        return "CPU does not support execute protection";
    }
    struct CpuId xstate = cpuId(0xd, 0);
    struct CpuId ymm = cpuId(0xd, 2);
    if ((xstate.eax & 7) != 7 || ymm.eax != 256 || ymm.ebx != 576) {
        return "CPU does not provide the x87/SSE/AVX state layout";
    }

    uintptr_t flags, cr0, cr4;
    __asm__ volatile("pushfq; pop %0; mov %%cr0, %1; mov %%cr4, %2"
        : "=r"(flags), "=r"(cr0), "=r"(cr4));
    if (flags & (1u << 9)) {
        return "CPU initialization requires IRQs masked";
    }
    // Startup uses one shared four-level root, without PCIDs or protection keys.
    if (cr4 & ((1u << 12) | (1u << 17))) {
        return "CPU initialization requires four-level paging without PCIDs";
    }

    // Enable ordinary cached accesses, supervisor write protection, native FP
    // exceptions and eager FP ownership. Supervisor accesses to user mappings
    // follow the original EL1 mapping contract, so SMEP/SMAP/PKE stay disabled.
    cr0 = (cr0 | (1u << 1) | (1u << 5) | (1u << 16)) &
        ~((UINT64_C(1) << 2) | (1u << 3) | (1u << 29) | (1u << 30));
    cr4 = (cr4 | (1u << 7) | (1u << 9) | (1u << 10) | (1u << 18)) &
        ~((uintptr_t)(1u << 2) | (1u << 20) | (1u << 21) | (1u << 22));
    setMemoryTypes(cr0, cr4);
    writeMsr(0xc0000080, readMsr(0xc0000080) | (1u << 11));
    __asm__ volatile("xsetbv" : : "c"(0), "a"(7), "d"(0) : "memory");
    const uint32_t mxcsr = 0x1f80;
    __asm__ volatile("fninit; vzeroall; ldmxcsr %0" : : "m"(mxcsr) : "memory");
    return 0;
}

// Assembly entries prevent compiler-generated instructions or memory-library
// calls from altering interrupted/restored FP state. All vector registers are
// caller-saved in the native C ABI.
__asm__(
".text\n.global cpuSaveFpState\n.type cpuSaveFpState, @function\n"
"cpuSaveFpState:\n"
// XSAVE does not initialize reserved header bytes or clear unrelated XSTATE_BV
// bits. Initialize the complete header even when the caller reuses storage.
"    xor %eax, %eax\n"
"    mov %rax, 512(%rdi)\n    mov %rax, 520(%rdi)\n"
"    mov %rax, 528(%rdi)\n    mov %rax, 536(%rdi)\n"
"    mov %rax, 544(%rdi)\n    mov %rax, 552(%rdi)\n"
"    mov %rax, 560(%rdi)\n    mov %rax, 568(%rdi)\n"
"    mov $7, %eax\n    xor %edx, %edx\n    xsave64 (%rdi)\n    ret\n"
".size cpuSaveFpState, .-cpuSaveFpState\n"
".global cpuRestoreFpState\n.type cpuRestoreFpState, @function\n"
"cpuRestoreFpState:\n"
"    mov $7, %eax\n    xor %edx, %edx\n    xrstor64 (%rdi)\n    ret\n"
".size cpuRestoreFpState, .-cpuRestoreFpState\n"
);
