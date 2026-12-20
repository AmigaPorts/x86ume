/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/x86_64/vectors.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/pc/memory.h"
#include "support.h"
#include "M68k.h"
#include "emu68/pc/io_ports.h"
#include "emu68/pc/amiga.h"
#include "emu68/pc/autoconfig.h"
#include "emu68/pc/rom.h"
#include "disasm.h"
#include "tlsf.h"

#include <stddef.h>

#pragma GCC target("general-regs-only")

_Static_assert(sizeof(struct CpuExceptionFrame) == 192, "Exception frame size");
_Static_assert(offsetof(struct CpuExceptionFrame, fault_address) == 8, "Fault address offset");
_Static_assert(offsetof(struct CpuExceptionFrame, rax) == 16, "Integer register offset");
_Static_assert(offsetof(struct CpuExceptionFrame, vector) == 136, "Vector offset");
_Static_assert(offsetof(struct CpuExceptionFrame, rip) == 152, "Hardware frame offset");
_Static_assert(sizeof(struct CpuFpState) == 832, "Exception FP save area size");

static const uint16_t REGMAP[16] = {
    offsetof(struct CpuExceptionFrame, rax), offsetof(struct CpuExceptionFrame, rcx),
    offsetof(struct CpuExceptionFrame, rdx), offsetof(struct CpuExceptionFrame, rbx),
    offsetof(struct CpuExceptionFrame, rsp), offsetof(struct CpuExceptionFrame, rbp),
    offsetof(struct CpuExceptionFrame, rsi), offsetof(struct CpuExceptionFrame, rdi),
    offsetof(struct CpuExceptionFrame, r8), offsetof(struct CpuExceptionFrame, r9),
    offsetof(struct CpuExceptionFrame, r10), offsetof(struct CpuExceptionFrame, r11),
    offsetof(struct CpuExceptionFrame, r12), offsetof(struct CpuExceptionFrame, r13),
    offsetof(struct CpuExceptionFrame, r14), offsetof(struct CpuExceptionFrame, r15)
};

uint64_t SYSGetValueFromReg(uint8_t reg, const struct CpuExceptionFrame* ctx)
{
    if (reg >= 16) {
        return 0;
    }
    return *(const uint64_t*)((const uint8_t*)ctx + REGMAP[reg]);
}

void SYSPutValueToReg(uint64_t value, uint8_t reg, struct CpuExceptionFrame* ctx)
{
    if (reg < 16) {
        *(uint64_t*)((uint8_t*)ctx + REGMAP[reg]) = value;
    }
}

// Standard XSAVE layout with XCR0=7, established by cpuInit. MXCSR is saved
// independently of XSTATE_BV[1], and must not be reset when materializing the
// XMM bank. The x87 component and reserved bytes also remain untouched.
static const unsigned VECTOR_OFFSET[2] = {160, 576};

int SYSGetValueFromVector(uint8_t reg, uint8_t value[32], const struct CpuExceptionFrame* ctx)
{
    if (reg >= 16) {
        return 0;
    }
    for (unsigned half = 0; half < 2; ++half) {
        unsigned present = ctx->fp->data[512] & (2u << half);
        for (unsigned i = 0; i < 16; ++i) {
            value[16 * half + i] = present ? ctx->fp->data[VECTOR_OFFSET[half] + 16 * reg + i] : 0;
        }
    }
    return 1;
}

int SYSPutValueToVector(const uint8_t value[32], uint8_t reg, struct CpuExceptionFrame* ctx)
{
    if (reg >= 16) {
        return 0;
    }
    // Copy first so callers may use bytes already inside the saved image.
    uint8_t copy[32];
    for (unsigned i = 0; i < 32; ++i) {
        copy[i] = value[i];
    }
    for (unsigned half = 0; half < 2; ++half) {
        if (!(ctx->fp->data[512] & (2u << half))) {
            for (unsigned i = 0; i < 256; ++i) {
                ctx->fp->data[VECTOR_OFFSET[half] + i] = 0;
            }
        }
        for (unsigned i = 0; i < 16; ++i) {
            ctx->fp->data[VECTOR_OFFSET[half] + 16 * reg + i] = copy[16 * half + i];
        }
    }
    ctx->fp->data[512] |= 6;
    return 1;
}

struct InstructionBytes {
    const uint8_t* code;
    size_t size;
    unsigned length;
    int good;
};

static uint8_t readInstructionByte(struct InstructionBytes* bytes)
{
    if (bytes->length == bytes->size || bytes->length == 15) {
        bytes->good = 0;
        return 0;
    }
    return bytes->code[bytes->length++];
}

static uint64_t readInstructionValue(struct InstructionBytes* bytes, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
        value |= (uint64_t)readInstructionByte(bytes) << (8 * i);
    }
    return value;
}

int SYSDecodeMemoryAccess(const uint8_t* code, size_t code_size,
    const struct CpuExceptionFrame* ctx, struct CpuMemoryAccess* access)
{
    if (!code || !ctx || !access) {
        return 0;
    }
    struct InstructionBytes bytes = {code, code_size, 0, 1};
    struct CpuMemoryAccess result = {0};
    unsigned operand16 = 0, address32 = 0, rex = 0, rex_present = 0, locked = 0;
    unsigned map = 0, vex = 0, prefix = 0;
    uint8_t opcode = readInstructionByte(&bytes);
    while (bytes.good && (opcode == 0x66 || opcode == 0x67 || opcode == 0xf0)) {
        if (opcode == 0x66) {
            if (operand16) { return 0; }
            operand16 = 1;
        } else if (opcode == 0x67) {
            if (address32) { return 0; }
            address32 = 1;
        } else {
            if (locked) { return 0; }
            locked = 1;
        }
        opcode = readInstructionByte(&bytes);
    }
    if ((opcode & 0xf0) == 0x40) {
        rex_present = 1;
        rex = opcode & 15;
        opcode = readInstructionByte(&bytes);
    }
    if (opcode == 0xc4 || opcode == 0xc5) {
        if (operand16 || locked || rex_present) { return 0; }
        vex = 1;
        unsigned first = readInstructionByte(&bytes);
        unsigned last = first;
        rex = (~first & 0x80) >> 5;
        map = 1;
        if (opcode == 0xc4) {
            map = first & 31;
            rex |= (~first & 0x60) >> 5;
            last = readInstructionByte(&bytes);
            rex |= (last & 0x80) >> 4;
        }
        // These memory moves reserve vvvv=1111 and use 128-bit/scalar forms.
        if ((last & 0x7c) != 0x78 || map != 1) { return 0; }
        prefix = last & 3;
        opcode = readInstructionByte(&bytes);
    } else if (opcode == 0x0f) {
        map = 1;
        opcode = readInstructionByte(&bytes);
    }
    unsigned width = rex & 8 ? 8 : operand16 ? 2 : 4;
    unsigned immediate_size = 0;
    unsigned group = 0;
    unsigned absolute = 0;
    unsigned lock_allowed = 0;
    result.reg_size = width;
    if (vex) {
        if (opcode != 0x10 && opcode != 0x11) { return 0; }
        result.operation = opcode == 0x10 ? CPU_MEMORY_LOAD_VECTOR : CPU_MEMORY_STORE_VECTOR;
        result.size = prefix == 2 ? 4 : prefix == 3 ? 8 : 16;
        result.reg_size = 32;
    } else if (map == 0) {
        if (opcode >= 0x88 && opcode <= 0x8b) {
            result.operation = opcode & 2 ? CPU_MEMORY_LOAD : CPU_MEMORY_STORE;
            result.size = result.reg_size = opcode & 1 ? width : 1;
        } else if (opcode == 0x63) {
            if (!(rex & 8)) { return 0; }
            result.operation = CPU_MEMORY_LOAD;
            result.size = 4;
            result.sign_extend = 1;
        } else if (opcode == 0xc6 || opcode == 0xc7) {
            result.operation = CPU_MEMORY_STORE;
            result.size = opcode == 0xc6 ? 1 : width;
            immediate_size = result.size == 8 ? 4 : result.size;
            group = 1;
        } else if (opcode == 0x80 || opcode == 0x81 || opcode == 0x83) {
            result.size = opcode == 0x80 ? 1 : width;
            immediate_size = opcode == 0x83 ? 1 : result.size == 8 ? 4 : result.size;
            group = 4;
        } else if (opcode == 0x84 || opcode == 0x85) {
            result.operation = CPU_MEMORY_TEST;
            result.size = result.reg_size = opcode & 1 ? width : 1;
        } else if (opcode == 0xf6 || opcode == 0xf7) {
            result.size = opcode & 1 ? width : 1;
            group = 5;
        } else if (opcode >= 0xa0 && opcode <= 0xa3) {
            result.operation = opcode & 2 ? CPU_MEMORY_STORE : CPU_MEMORY_LOAD;
            result.size = result.reg_size = opcode & 1 ? width : 1;
            absolute = 1;
        } else if (opcode == 0x86 || opcode == 0x87) {
            result.operation = CPU_MEMORY_EXCHANGE;
            result.size = result.reg_size = opcode & 1 ? width : 1;
            result.locked = 1;
            lock_allowed = 1;
        } else if (opcode <= 0x3b && !(opcode & 4)) {
            result.operation = CPU_MEMORY_ADD + (opcode >> 3);
            result.size = result.reg_size = opcode & 1 ? width : 1;
            result.memory_source = !!(opcode & 2);
            lock_allowed = !result.memory_source && result.operation != CPU_MEMORY_CMP;
        } else if (opcode == 0xff) {
            if (operand16) { return 0; }
            result.size = 8;
            result.reg_size = 0;
            group = 2;
        } else {
            return 0;
        }
    } else {
        switch (opcode) {
            case 0x38:
                // Word and longword MOVBE use the same memory addressing
                // as MOV. Swap the data only at the bus boundary.
                opcode = readInstructionByte(&bytes);
                if ((width != 2 && width != 4) || (opcode != 0xf0 && opcode != 0xf1)) { return 0; }
                result.operation = opcode == 0xf0 ? CPU_MEMORY_LOAD : CPU_MEMORY_STORE;
                result.size = width;
                result.byte_swap = 1;
                break;
            case 0xb6: case 0xb7: case 0xbe: case 0xbf:
                result.operation = CPU_MEMORY_LOAD;
                result.size = opcode & 1 ? 2 : 1;
                result.sign_extend = !!(opcode & 8);
                if (result.reg_size <= result.size) { return 0; }
                break;
            case 0xb0: case 0xb1:
                result.operation = CPU_MEMORY_COMPARE_EXCHANGE;
                result.size = result.reg_size = opcode & 1 ? width : 1;
                lock_allowed = 1;
                break;
            case 0xae:
                if (operand16) { return 0; }
                result.size = 4;
                result.reg_size = 0;
                group = 3;
                break;
            default:
                return 0;
        }
    }
    result.locked |= locked;
    unsigned relative = 0;
    if (absolute) {
        result.address = readInstructionValue(&bytes, address32 ? 4 : 8);
    } else {
        uint8_t modrm = readInstructionByte(&bytes);
        unsigned mode = modrm >> 6;
        unsigned reg = (modrm >> 3) & 7;
        unsigned base = modrm & 7;
        if (mode == 3) { return 0; }
        result.reg = reg | ((rex & 4) << 1);
        if (group == 1) {
            if (reg != 0) { return 0; }
            result.reg = 0xff;
            result.reg_size = 0;
        } else if (group == 4) {
            result.operation = CPU_MEMORY_ADD + reg;
            result.reg = 0xff;
            result.reg_size = 0;
            lock_allowed = result.operation != CPU_MEMORY_CMP;
        } else if (group == 5) {
            if (reg != 0 && reg != 2 && reg != 3) { return 0; }
            result.operation = reg == 0 ? CPU_MEMORY_TEST : reg == 2 ? CPU_MEMORY_NOT : CPU_MEMORY_NEG;
            result.reg = 0xff;
            result.reg_size = 0;
            if (reg == 0) { immediate_size = result.size == 8 ? 4 : result.size; }
            else { lock_allowed = 1; }
        } else if (group == 2) {
            if (reg != 2 && reg != 4) { return 0; }
            result.operation = reg == 2 ? CPU_MEMORY_CALL : CPU_MEMORY_JUMP;
            result.reg = 0xff;
        } else if (group == 3) {
            if (reg != 2 && reg != 3) { return 0; }
            result.operation = reg == 2 ? CPU_MEMORY_LOAD_MXCSR : CPU_MEMORY_STORE_MXCSR;
            result.reg = 0xff;
        }
        unsigned no_base = mode == 0 && base == 5;
        unsigned displacement_size = mode == 1 ? 1 : mode == 2 || no_base ? 4 : 0;
        if (base == 4) {
            uint8_t sib = readInstructionByte(&bytes);
            unsigned index = ((sib >> 3) & 7) | ((rex & 2) << 2);
            base = sib & 7;
            no_base = mode == 0 && base == 5;
            if (no_base) { displacement_size = 4; }
            if (index != 4) {
                result.address = SYSGetValueFromReg(index, ctx) << (sib >> 6);
            }
        } else if (no_base) {
            relative = 1;
        }
        if (!no_base) {
            result.address += SYSGetValueFromReg(base | ((rex & 1) << 3), ctx);
        }
        if (displacement_size == 1) {
            result.address += (int64_t)(int8_t)readInstructionByte(&bytes);
        } else if (displacement_size == 4) {
            result.address += (int64_t)(int32_t)readInstructionValue(&bytes, 4);
        }
    }
    if (immediate_size) {
        result.immediate = readInstructionValue(&bytes, immediate_size);
        if (group == 4 && opcode == 0x83) {
            result.immediate = (int64_t)(int8_t)result.immediate;
            result.immediate &= UINT64_MAX >> (64 - 8 * result.size);
        } else if (result.size == 8) { result.immediate = (int64_t)(int32_t)result.immediate; }
    }
    if (!bytes.good || (locked && !lock_allowed)) { return 0; }
    result.length = bytes.length;
    if (relative) { result.address += ctx->rip + result.length; }
    // Truncate after the complete sum, including next EIP for relative forms.
    // Access width is independent: a crossing operand is not split at 4 GiB.
    if (address32) { result.address = (uint32_t)result.address; }
    if (!vex && !rex_present && result.reg_size == 1 && result.reg >= 4 && result.reg < 8) {
        result.reg -= 4;
        result.reg_shift = 8;
    }
    *access = result;
    return 1;
}

// Standalone programs retain the original physical-window fault fallback.
// A ROM platform owns its address map; holes and read-only mappings must not
// be bypassed through a writable alias of unrelated PC physical memory.
static int physical_fallback = 1;

void SYSSetPhysicalFallback(int enabled)
{
    physical_fallback = enabled;
}

// Standalone memory access, as in aarch64/vectors.c. Values describe native
// memory bytes; guest endian conversion belongs to the translated instruction.
int SYSWriteValToAddr(uint64_t value, uint64_t value2, int size, uint64_t far)
{
    if (pcWriteAutoConfig(value, size, far)) { return 1; }
    if (emu68IsRomAddress(far, size)) { return 1; }
    if (pcWriteAmigaAbsent(value, value2, far, size)) { return 1; }
    if (pcIsIoPortAccess(far, size)) { return pcWriteIoPort(value, size, far); }
    if (pcIsPeripheralAccess(far, size)) { return 0; }
    if (far == 0xdeadbeef && size == 1) {
        kprintf("%c", value);
        return 1;
    }

    if (!physical_fallback) { return 0; }
    switch (size) {
        case 1:
            *(uint8_t*)(far + X86_PHYS_VIRT_OFFSET) = value;
            break;
        case 2:
            *(uint16_t*)(far + X86_PHYS_VIRT_OFFSET) = value;
            break;
        case 4:
            *(uint32_t*)(far + X86_PHYS_VIRT_OFFSET) = value;
            break;
        case 8:
            *(uint64_t*)(far + X86_PHYS_VIRT_OFFSET) = value;
            break;
        case 16:
            *(uint64_t*)(far + X86_PHYS_VIRT_OFFSET) = value;
            *(uint64_t*)(far + (X86_PHYS_VIRT_OFFSET + 8)) = value2;
            break;
        default:
            return 0;
    }

    return 1;
}

int SYSReadValFromAddr(uint64_t* value, uint64_t* value2, int size, uint64_t far)
{
    if (pcReadAutoConfig(value, size, far)) { return 1; }
    if (pcReadAmigaAbsent(value, value2, far, size)) { return 1; }
    if (pcIsIoPortAccess(far, size)) { return pcReadIoPort(value, size, far); }
    if (pcIsPeripheralAccess(far, size)) { return 0; }
    if (!physical_fallback) { return 0; }
    switch (size) {
        case 1:
            *value = *(uint8_t*)(far + X86_PHYS_VIRT_OFFSET);
            break;
        case 2:
            *value = *(uint16_t*)(far + X86_PHYS_VIRT_OFFSET);
            break;
        case 4:
            *value = *(uint32_t*)(far + X86_PHYS_VIRT_OFFSET);
            break;
        case 8:
            *value = *(uint64_t*)(far + X86_PHYS_VIRT_OFFSET);
            break;
        case 16:
            *value = *(uint64_t*)(far + X86_PHYS_VIRT_OFFSET);
            *value2 = *(uint64_t*)(far + (X86_PHYS_VIRT_OFFSET + 8));
            break;
        default:
            return 0;
    }

    return 1;
}

static int decodeDataFault(struct CpuExceptionFrame* ctx, const uint8_t* code, size_t code_size,
    struct CpuMemoryAccess* access, int write)
{
    // Only ordinary data faults. Reserved page-table bits, instruction fetch,
    // protection keys and shadow-stack faults require their own dispatch.
    if (!ctx || ctx->vector != 14 || (ctx->error & ~UINT64_C(7)) || !!(ctx->error & 2) != write) {
        return 0;
    }
    return SYSDecodeMemoryAccess(code, code_size, ctx, access) &&
        ctx->fault_address - access->address < access->size;
}

// Fault recovery must use the native operation on the same physical bytes.
// A separate read/write pair (even under a handler lock) would not be atomic
// against CPUs accessing another mapping of those bytes. Kernel code uses no
// red zone, so PUSHFQ captures arithmetic flags without changing control flags.
#define MEMORY_ARITHMETIC_WIDTH(type, suffix, operation) do { \
    if (access->locked) { \
        __asm__ volatile("btq $0, %[carry]; lock " operation suffix " %[source], %[memory]; pushfq; pop %[flags]" \
            : [memory] "+m"(*(type*)address), [flags] "=r"(flags) \
            : [source] "q"((type)source), [carry] "r"(ctx->rflags) : "cc", "memory"); \
    } else { \
        __asm__ volatile("btq $0, %[carry]; " operation suffix " %[source], %[memory]; pushfq; pop %[flags]" \
            : [memory] "+m"(*(type*)address), [flags] "=r"(flags) \
            : [source] "q"((type)source), [carry] "r"(ctx->rflags) : "cc", "memory"); \
    } \
} while (0)

#define MEMORY_ARITHMETIC(operation) do { \
    switch (access->size) { \
        case 1: MEMORY_ARITHMETIC_WIDTH(uint8_t, "b", operation); break; \
        case 2: MEMORY_ARITHMETIC_WIDTH(uint16_t, "w", operation); break; \
        case 4: MEMORY_ARITHMETIC_WIDTH(uint32_t, "l", operation); break; \
        case 8: MEMORY_ARITHMETIC_WIDTH(uint64_t, "q", operation); break; \
        default: return 0; \
    } \
} while (0)

#define MEMORY_COMPARE(type, suffix, operation) \
    __asm__ volatile(operation suffix " %[source], %[memory]; pushfq; pop %[flags]" \
        : [flags] "=r"(flags) \
        : [memory] "m"(*(const type*)address), [source] "q"((type)source) : "cc")

#define MEMORY_UNARY_WIDTH(type, suffix, operation) do { \
    if (access->locked) { \
        __asm__ volatile("lock " operation suffix " %[memory]; pushfq; pop %[flags]" \
            : [memory] "+m"(*(type*)address), [flags] "=r"(flags) : : "cc", "memory"); \
    } else { \
        __asm__ volatile(operation suffix " %[memory]; pushfq; pop %[flags]" \
            : [memory] "+m"(*(type*)address), [flags] "=r"(flags) : : "cc", "memory"); \
    } \
} while (0)

#define MEMORY_UNARY(operation) do { \
    switch (access->size) { \
        case 1: MEMORY_UNARY_WIDTH(uint8_t, "b", operation); break; \
        case 2: MEMORY_UNARY_WIDTH(uint16_t, "w", operation); break; \
        case 4: MEMORY_UNARY_WIDTH(uint32_t, "l", operation); break; \
        case 8: MEMORY_UNARY_WIDTH(uint64_t, "q", operation); break; \
        default: return 0; \
    } \
} while (0)

#define MEMORY_EXCHANGE(type, suffix) do { \
    type value = source; \
    __asm__ volatile("xchg" suffix " %[value], %[memory]" \
        : [value] "+q"(value), [memory] "+m"(*(type*)address) : : "memory"); \
    source = value; \
} while (0)

#define MEMORY_COMPARE_EXCHANGE(type, suffix) do { \
    type value = ctx->rax; \
    if (access->locked) { \
        __asm__ volatile("lock cmpxchg" suffix " %[source], %[memory]; pushfq; pop %[flags]" \
            : "+a"(value), [memory] "+m"(*(type*)address), [flags] "=r"(flags) \
            : [source] "q"((type)source) : "cc", "memory"); \
    } else { \
        __asm__ volatile("cmpxchg" suffix " %[source], %[memory]; pushfq; pop %[flags]" \
            : "+a"(value), [memory] "+m"(*(type*)address), [flags] "=r"(flags) \
            : [source] "q"((type)source) : "cc", "memory"); \
    } \
    source = value; \
} while (0)

static void putPartialRegister(uint64_t value, unsigned reg, unsigned size, unsigned shift,
    struct CpuExceptionFrame* ctx)
{
    uint64_t mask = UINT64_MAX >> (64 - 8 * size);
    value &= mask;
    if (size < 4) {
        value = (SYSGetValueFromReg(reg, ctx) & ~(mask << shift)) | (value << shift);
    }
    SYSPutValueToReg(value, reg, ctx);
}

static int handleMemoryArithmetic(struct CpuExceptionFrame* ctx, const struct CpuMemoryAccess* access)
{
    uintptr_t address = access->address + X86_PHYS_VIRT_OFFSET;
    uint64_t source = access->reg == 0xff ? access->immediate :
        SYSGetValueFromReg(access->reg, ctx) >> access->reg_shift;
    uint64_t flags;
    uint64_t device_value;
    int io = pcIsIoPortAccess(access->address, access->size);
    int config = pcIsAutoConfigAccess(access->address, access->size);
    int rom = emu68IsRomAddress(access->address, access->size);
    int absent = pcIsAmigaAbsentAccess(access->address, access->size);
    if (!rom && !absent && !io && pcIsPeripheralAccess(access->address, access->size)) { return 0; }
    if (!rom && !absent && !io && !physical_fallback) { return 0; }
    if (rom) {
        // ARM translates this as a mapped ROM read followed by a discarded
        // bus write. x86 can combine both in one faulting instruction: replay
        // against a local copy, preserving its result/flags and the ROM bytes.
        device_value = 0;
        for (unsigned i = 0; i < access->size; ++i) {
            device_value |= (uint64_t)((const uint8_t*)access->address)[i] << (8 * i);
        }
        address = (uintptr_t)&device_value;
    } else if (access->memory_source) {
        if (!SYSReadValFromAddr(&device_value, NULL, access->size, access->address)) { return 0; }
    } else if (absent && !config) {
        // Replay the native operation on the bus read, then forward the write.
        if (!pcReadAmigaAbsent(&device_value, NULL, access->address, access->size)) { return 0; }
        address = (uintptr_t)&device_value;
    } else if (io || config) {
        // Replay an ordinary guest read/modify/write as one device read and
        // one device write. A local copy cannot implement a locked operation.
        if (access->locked || access->operation < CPU_MEMORY_ADD ||
            (access->operation > CPU_MEMORY_CMP && access->operation != CPU_MEMORY_TEST &&
             access->operation != CPU_MEMORY_NOT && access->operation != CPU_MEMORY_NEG) ||
            !SYSReadValFromAddr(&device_value, NULL, access->size, access->address)) { return 0; }
        address = (uintptr_t)&device_value;
    }
    if (access->memory_source) {
        // The bus supplies only the right operand. Replay against the saved
        // register so that subtraction, comparison and carry keep their order.
        uint64_t reg = source;
        source = device_value;
        device_value = reg;
        address = (uintptr_t)&device_value;
    }
    switch (access->operation) {
        case CPU_MEMORY_ADD: MEMORY_ARITHMETIC("add"); break;
        case CPU_MEMORY_OR: MEMORY_ARITHMETIC("or"); break;
        case CPU_MEMORY_ADC: MEMORY_ARITHMETIC("adc"); break;
        case CPU_MEMORY_SBB: MEMORY_ARITHMETIC("sbb"); break;
        case CPU_MEMORY_AND: MEMORY_ARITHMETIC("and"); break;
        case CPU_MEMORY_SUB: MEMORY_ARITHMETIC("sub"); break;
        case CPU_MEMORY_XOR: MEMORY_ARITHMETIC("xor"); break;
        case CPU_MEMORY_CMP:
            switch (access->size) {
                case 1: MEMORY_COMPARE(uint8_t, "b", "cmp"); break;
                case 2: MEMORY_COMPARE(uint16_t, "w", "cmp"); break;
                case 4: MEMORY_COMPARE(uint32_t, "l", "cmp"); break;
                case 8: MEMORY_COMPARE(uint64_t, "q", "cmp"); break;
                default: return 0;
            }
            break;
        case CPU_MEMORY_TEST:
            switch (access->size) {
                case 1: MEMORY_COMPARE(uint8_t, "b", "test"); break;
                case 2: MEMORY_COMPARE(uint16_t, "w", "test"); break;
                case 4: MEMORY_COMPARE(uint32_t, "l", "test"); break;
                case 8: MEMORY_COMPARE(uint64_t, "q", "test"); break;
                default: return 0;
            }
            break;
        case CPU_MEMORY_NOT: MEMORY_UNARY("not"); break;
        case CPU_MEMORY_NEG: MEMORY_UNARY("neg"); break;
        case CPU_MEMORY_EXCHANGE:
            switch (access->size) {
                case 1: MEMORY_EXCHANGE(uint8_t, "b"); break;
                case 2: MEMORY_EXCHANGE(uint16_t, "w"); break;
                case 4: MEMORY_EXCHANGE(uint32_t, "l"); break;
                case 8: MEMORY_EXCHANGE(uint64_t, "q"); break;
                default: return 0;
            }
            putPartialRegister(source, access->reg, access->size, access->reg_shift, ctx);
            return !absent || pcWriteAmigaAbsent(device_value, 0, access->address, access->size);
        case CPU_MEMORY_COMPARE_EXCHANGE:
            switch (access->size) {
                case 1: MEMORY_COMPARE_EXCHANGE(uint8_t, "b"); break;
                case 2: MEMORY_COMPARE_EXCHANGE(uint16_t, "w"); break;
                case 4: MEMORY_COMPARE_EXCHANGE(uint32_t, "l"); break;
                case 8: MEMORY_COMPARE_EXCHANGE(uint64_t, "q"); break;
                default: return 0;
            }
            // On success the full accumulator survives. A failed 32-bit
            // comparison writes EAX and clears its upper half.
            if (!(flags & 0x40)) { putPartialRegister(source, 0, access->size, 0, ctx); }
            break;
        default:
            return 0;
    }
    if (access->memory_source) {
        if (access->operation != CPU_MEMORY_CMP) {
            putPartialRegister(device_value, access->reg, access->size, access->reg_shift, ctx);
        }
    } else if ((absent || io || config) && access->operation != CPU_MEMORY_CMP && access->operation != CPU_MEMORY_TEST &&
        (access->operation != CPU_MEMORY_COMPARE_EXCHANGE || (flags & 0x40)) &&
        !SYSWriteValToAddr(device_value, 0, access->size, access->address)) { return 0; }
    if (access->operation != CPU_MEMORY_NOT) {
        ctx->rflags = (ctx->rflags & ~UINT64_C(0x8d5)) | (flags & 0x8d5);
    }
    return 1;
}

#undef MEMORY_ARITHMETIC_WIDTH
#undef MEMORY_ARITHMETIC
#undef MEMORY_COMPARE
#undef MEMORY_UNARY_WIDTH
#undef MEMORY_UNARY
#undef MEMORY_EXCHANGE
#undef MEMORY_COMPARE_EXCHANGE

static int handlePageRead(struct CpuExceptionFrame* ctx, const struct CpuMemoryAccess* access)
{
    if (access->operation == CPU_MEMORY_LOAD) {
        uint64_t value;
        if (!SYSReadValFromAddr(&value, NULL, access->size, access->address)) {
            return 0;
        }
        if (access->byte_swap) {
            value = access->size == 2 ? __builtin_bswap16(value) : __builtin_bswap32(value);
        }
        if (access->sign_extend) {
            uint64_t sign = UINT64_C(1) << (8 * access->size - 1);
            value = (value ^ sign) - sign;
        }
        putPartialRegister(value, access->reg, access->reg_size, access->reg_shift, ctx);
    } else if (access->operation == CPU_MEMORY_LOAD_VECTOR && ctx->fp) {
        union {
            uint64_t words[4];
            uint8_t bytes[32];
        } value = {0};
        if (!SYSReadValFromAddr(&value.words[0], &value.words[1], access->size, access->address)) {
            return 0;
        }
        SYSPutValueToVector(value.bytes, access->reg, ctx);
    } else if (access->operation >= CPU_MEMORY_ADD && access->operation <= CPU_MEMORY_NEG) {
        if (!handleMemoryArithmetic(ctx, access)) { return 0; }
    } else if (access->operation == CPU_MEMORY_LOAD_MXCSR && ctx->fp) {
        uint64_t value;
        if (!SYSReadValFromAddr(&value, NULL, 4, access->address)) { return 0; }
        uint32_t mask = 0;
        for (unsigned i = 0; i < 4; ++i) { mask |= (uint32_t)ctx->fp->data[28 + i] << (8 * i); }
        if (!mask) { mask = 0xffbf; }
        // Invalid control bits would #GP. Leave recovery to the dispatcher,
        // rather than putting a bad value into the subsequent XRSTOR image.
        if (value & ~mask) { return 0; }
        for (unsigned i = 0; i < 4; ++i) { ctx->fp->data[24 + i] = value >> (8 * i); }
        // With XCR0=7, XRSTOR loads MXCSR independently of XSTATE_BV. Do not
        // mark SSE/AVX present: their initial vector banks must remain initial.
    } else {
        return 0;
    }
    ctx->rip += access->length;
    return 1;
}

int SYSPageFaultReadHandler(struct CpuExceptionFrame* ctx, const uint8_t* code, size_t code_size)
{
    struct CpuMemoryAccess access;
    if (!decodeDataFault(ctx, code, code_size, &access, 0)) {
        return 0;
    }
    return handlePageRead(ctx, &access);
}

static int handlePageWrite(struct CpuExceptionFrame* ctx, const struct CpuMemoryAccess* access)
{
    if (access->memory_source) { return 0; }
    if (access->operation == CPU_MEMORY_STORE) {
        uint64_t value = access->reg == 0xff ? access->immediate :
            SYSGetValueFromReg(access->reg, ctx) >> access->reg_shift;
        if (access->byte_swap) {
            value = access->size == 2 ? __builtin_bswap16(value) : __builtin_bswap32(value);
        }
        if (!SYSWriteValToAddr(value, 0, access->size, access->address)) {
            return 0;
        }
    } else if (access->operation == CPU_MEMORY_STORE_VECTOR && ctx->fp) {
        union {
            uint64_t words[4];
            uint8_t bytes[32];
        } value;
        SYSGetValueFromVector(access->reg, value.bytes, ctx);
        if (!SYSWriteValToAddr(value.words[0], value.words[1], access->size, access->address)) {
            return 0;
        }
    } else if (access->operation == CPU_MEMORY_STORE_MXCSR && ctx->fp) {
        uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) { value |= (uint32_t)ctx->fp->data[24 + i] << (8 * i); }
        if (!SYSWriteValToAddr(value, 0, 4, access->address)) { return 0; }
    } else if ((access->operation >= CPU_MEMORY_ADD && access->operation <= CPU_MEMORY_XOR) ||
        access->operation == CPU_MEMORY_EXCHANGE || access->operation == CPU_MEMORY_COMPARE_EXCHANGE ||
        access->operation == CPU_MEMORY_NOT || access->operation == CPU_MEMORY_NEG) {
        if (!handleMemoryArithmetic(ctx, access)) { return 0; }
    } else {
        return 0;
    }
    ctx->rip += access->length;
    return 1;
}

int SYSPageFaultWriteHandler(struct CpuExceptionFrame* ctx, const uint8_t* code, size_t code_size)
{
    struct CpuMemoryAccess access;
    if (!decodeDataFault(ctx, code, code_size, &access, 1)) {
        return 0;
    }
    return handlePageWrite(ctx, &access);
}

static unsigned exceptionCpu(void)
{
    uint32_t a = 0xb, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (b) { return d; }
    a = 1; c = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return b >> 24;
}

void SYSHandler(uint32_t vector, struct CpuExceptionFrame* ctx)
{
    if (vector == 14 && ctx->vector == 14 && !(ctx->error & ~UINT64_C(7)) &&
        mmuReservationFault(ctx->fault_address, !!(ctx->error & 2))) { return; }
    uintptr_t rip = ctx->rip;
    size_t readable = mmuAccessibleSize(rip, 15, 0);
    if (vector == 14 && ctx->vector == 14 && !(ctx->error & ~UINT64_C(7)) && readable) {
        const uint8_t* code = (const void*)rip;
        struct CpuMemoryAccess access;
        if (SYSDecodeMemoryAccess(code, readable, ctx, &access) &&
            ctx->fault_address - access.address < access.size) {
            int write = !!(ctx->error & 2);
            int console = write && access.operation == CPU_MEMORY_STORE &&
                access.address == 0xdeadbeef && access.size == 1;
            // An unlocked read/modify/write can fault during its read.
            // Replay still requires writable physical memory for the full operand.
            int modifies = write || (!access.memory_source && access.operation >= CPU_MEMORY_ADD &&
                access.operation <= CPU_MEMORY_NEG && access.operation != CPU_MEMORY_CMP &&
                access.operation != CPU_MEMORY_TEST);
            if (physical_fallback && modifies && !pcIsPeripheralAccess(access.address, access.size) && !console) {
                mmuReservationFault(access.address, 1);
                if ((access.address >> 12) != ((access.address + access.size - 1) >> 12)) {
                    mmuReservationFault(access.address + access.size - 1, 1);
                }
            }
            uintptr_t direct = access.address + X86_PHYS_VIRT_OFFSET;
            if (emu68IsRomAddress(access.address, access.size) ||
                pcIsAmigaAbsentAccess(access.address, access.size) ||
                pcIsPeripheralAccess(access.address, access.size) || console ||
                (physical_fallback && mmuAccessibleSize(direct, access.size, modifies) == access.size)) {
                int handled = write ? handlePageWrite(ctx, &access) : handlePageRead(ctx, &access);
                if (handled) { return; }
            }
        }
    }

    // Diagnostic JIT calls and tagged-unit validation have native call paths;
    // no ARM SVC/ESR interpretation belongs in the x86 exception dispatcher.
    kprintf("[JIT:SYS] Exception with vector %04x on APIC %d. RIP=%p, RFLAGS=%08x, ERROR=%p, CR2=%p\n",
        vector, exceptionCpu(), rip, ctx->rflags, ctx->error, ctx->fault_address);
    kprintf("[JIT:SYS] Failed instruction:");
    for (size_t i = 0; i < readable; ++i) { kprintf(" %02x", ((const uint8_t*)rip)[i]); }
    if (!readable) { kprintf(" unreadable"); }
    kprintf("\n");

#if defined(EMU68_ENABLE_DISASM)
    // Variable-length instructions require a known boundary to recover the
    // original four preceding/nine displayed instructions. Use the unit's
    // byte extent when RIP belongs to M68k code; otherwise start at RIP.
    const void* start = (const void*)rip;
    size_t length = mmuAccessibleSize(rip, 9 * 15, 0);
    extern struct List LRU;
    for (struct Node* node = LRU.lh_Head.ln_Next; node && node->ln_Next; node = node->ln_Next) {
        struct M68KTranslationUnit* unit = (void*)((char*)node - offsetof(struct M68KTranslationUnit, mt_LRUNode));
        uintptr_t entry = (uintptr_t)unit->mt_HostEntryPoint;
        if (rip >= entry && rip - entry < unit->mt_CodeSize) {
            size_t extent = mmuAccessibleSize(entry, unit->mt_CodeSize, 0);
            if (rip - entry < extent) { start = (const void*)entry; length = extent; }
            break;
        }
    }
    if (tlsf && length) {
        disasm_init();
        disasm_open();
        disasm_print_x86_64_only(start, length, (const void*)rip);
        disasm_close();
    }
#endif
    static const char* names[16] = {"RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
        "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"};
    for (unsigned i = 0; i < 16; i += 2) {
        kprintf("[JIT:SYS]  %s=%p   %s=%p\n", names[i], SYSGetValueFromReg(i, ctx),
            names[i + 1], SYSGetValueFromReg(i + 1, ctx));
    }
    for (;;) { cpu_wait(); }
}

// The original CPU 0 IRQ path reports the host request to the M68k loop.
// Install this entry only for sources routed to that CPU. PPC decrementer,
// TLB NMI and APIC spurious delivery have their own native entries.
static void m68kServiceInterrupt(void) __attribute__((used));
static void m68kServiceInterrupt(void)
{
    void M68kReportInterrupt(int irq);
    M68kReportInterrupt(1);
}

// As in curr_el_spx_irq, leave native IRQs masked until the guest changes SR
// or returns with RTE. The interrupt library owns hardware acknowledgement:
// x86 accepts the vector before entry, so retain the APIC in-service bit until
// the guest has identified and serviced it. An early EOI loses that identity
// and allows an asserted level input to interrupt again before guest dispatch.
// Preserve the other interrupted flags, all registers and FP state.
__asm__(
".pushsection .vectors, \"ax\", @progbits\n"
".global m68kInterrupt\n.type m68kInterrupt, @function\n"
"m68kInterrupt:\n"
"    push %rax\n    push %rbx\n    push %rcx\n    push %rdx\n"
"    push %rsi\n    push %rdi\n    push %rbp\n"
"    push %r8\n    push %r9\n    push %r10\n    push %r11\n"
"    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    cld\n    mov %rsp, %rbp\n    sub $896, %rsp\n    and $-64, %rsp\n"
"    mov %rsp, %rdi\n    call cpuSaveFpState\n"
"    fninit\n    movl $0x1f80, 832(%rsp)\n    ldmxcsr 832(%rsp)\n"
"    call m68kServiceInterrupt\n"
"    mov %rsp, %rdi\n    call cpuRestoreFpState\n    mov %rbp, %rsp\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n"
"    pop %r11\n    pop %r10\n    pop %r9\n    pop %r8\n"
"    pop %rbp\n    pop %rdi\n    pop %rsi\n"
"    pop %rdx\n    pop %rcx\n    pop %rbx\n    pop %rax\n"
"    andq $-513, 16(%rsp)\n" // Clear IF in the saved RFLAGS, after RIP and CS.
"    iretq\n"
".size m68kInterrupt, .-m68kInterrupt\n.popsection\n"
);

// Keep the hardware entries in .vectors, as on AArch64. Every entry supplies
// vector/error slots before the common save. Long mode supplies SS:RSP even
// without a privilege change, so the same return frame covers CPL0, CPL3 and
// IST entries. No guest register mapping is assumed by the hardware save.
__asm__(
".pushsection .vectors, \"ax\", @progbits\n"
".altmacro\n"
".macro CPU_VECTOR number\n"
".type .LcpuVector\\number, @function\n"
".LcpuVector\\number:\n"
".if (\\number != 8) && (\\number != 10) && (\\number != 11) && (\\number != 12) && "
"(\\number != 13) && (\\number != 14) && (\\number != 17) && (\\number != 21) && "
"(\\number != 29) && (\\number != 30)\n"
"    pushq $0\n"
".endif\n"
"    pushq $\\number\n"
"    jmp .LcpuExceptionEntry\n"
".size .LcpuVector\\number, .-.LcpuVector\\number\n"
".endm\n"
".set cpu_vector_number, 0\n"
".rept 256\n"
"    CPU_VECTOR %cpu_vector_number\n"
"    .set cpu_vector_number, cpu_vector_number + 1\n"
".endr\n"
".purgem CPU_VECTOR\n"
".noaltmacro\n"
".balign 16\n"
".type .LcpuExceptionEntry, @function\n"
".LcpuExceptionEntry:\n"
"    push %r15\n    push %r14\n    push %r13\n    push %r12\n"
"    push %r11\n    push %r10\n    push %r9\n    push %r8\n"
"    push %rdi\n    push %rsi\n    push %rbp\n    push %rbx\n"
"    push %rdx\n    push %rcx\n    push %rax\n"
// Capture CR2 before calling anything that could cause another page fault.
"    mov %cr2, %rax\n    push %rax\n    pushq $0\n"
"    cld\n    mov %rsp, %rbp\n"
"    sub $832, %rsp\n    and $-64, %rsp\n"
"    mov %rsp, (%rbp)\n    mov %rsp, %rdi\n    call cpuSaveFpState\n"
// C handlers must not inherit unmasked exceptions or guest rounding modes.
// FNINIT is the non-waiting form, safe with a pending x87 exception.
"    fninit\n    ldmxcsr .LcpuHandlerMxcsr(%rip)\n"
"    mov 136(%rbp), %edi\n    mov %rbp, %rsi\n    call SYSHandler\n"
"    mov %rsp, %rdi\n    call cpuRestoreFpState\n"
"    lea 16(%rbp), %rsp\n"
"    pop %rax\n    pop %rcx\n    pop %rdx\n    pop %rbx\n    pop %rbp\n"
"    pop %rsi\n    pop %rdi\n"
"    pop %r8\n    pop %r9\n    pop %r10\n    pop %r11\n"
"    pop %r12\n    pop %r13\n    pop %r14\n    pop %r15\n"
"    add $16, %rsp\n    iretq\n"
".size .LcpuExceptionEntry, .-.LcpuExceptionEntry\n"
".popsection\n"
".pushsection .rodata.cpuExceptionVectors, \"a\", @progbits\n"
".balign 8\n.global cpuExceptionVectors\n.type cpuExceptionVectors, @object\n"
"cpuExceptionVectors:\n"
".altmacro\n"
".macro CPU_VECTOR_ADDRESS number\n"
"    .quad .LcpuVector\\number\n"
".endm\n"
".set cpu_vector_number, 0\n"
".rept 256\n"
"    CPU_VECTOR_ADDRESS %cpu_vector_number\n"
"    .set cpu_vector_number, cpu_vector_number + 1\n"
".endr\n"
".purgem CPU_VECTOR_ADDRESS\n"
".noaltmacro\n"
".size cpuExceptionVectors, .-cpuExceptionVectors\n"
".LcpuHandlerMxcsr: .long 0x1f80\n"
".popsection\n"
);
