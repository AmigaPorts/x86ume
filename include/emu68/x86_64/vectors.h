/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "emu68/x86_64/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

// Select before guest execution. ROM platforms disable the standalone
// physical-window fallback so unmapped devices remain inaccessible.
void SYSSetPhysicalFallback(int enabled);

struct CpuExceptionFrame {
    struct CpuFpState* fp;
    uint64_t fault_address; // Captured CR2; meaningful for a page fault.
    uint64_t rax, rcx, rdx, rbx, rbp, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
};

// Native interrupt-gate entries. Install after cpuInit, using per-CPU stacks
// and cpuInitTables. Exceptions with hardware error codes must be delivered
// by hardware, not INT. The caller selects each gate's privilege and may use
// the dedicated NMI/TLB, timer and spurious entries instead where appropriate.
extern void (*const cpuExceptionVectors[256])(void);

// Install for fixed APIC interrupts routed to the M68k CPU (original role 0),
// after initializing its context and local APIC. Preserves all GPR/FP state,
// reports M68kReportInterrupt(1) and returns with native IRQs masked. The guest
// interrupt library owns APIC EOI and device acknowledgement. SR/RTE restore
// native IRQ masking; the accepted APIC vector stays in service until EOI.
// Never use for exceptions, NMI, the PPC timer or the APIC spurious vector.
void m68kInterrupt(void);

// Native register numbers follow ModRM/REX: RAX..RDI, R8..R15. RSP refers
// to the interrupted stack, not the handler's stack. These access whole
// registers; instruction-specific partial writes belong to the fault decoder.
// Invalid integer register numbers read as zero and writes have no effect.
uint64_t SYSGetValueFromReg(uint8_t reg, const struct CpuExceptionFrame* ctx);
void SYSPutValueToReg(uint64_t value, uint8_t reg, struct CpuExceptionFrame* ctx);

// Transfer the 32 saved bytes of YMM0..YMM15, low bytes first. Initial-state
// components read as zero. Writing materializes any initial component before
// marking it present, preserving the other registers and MXCSR. Returns zero
// for an invalid register without modifying the output or saved image.
int SYSGetValueFromVector(uint8_t reg, uint8_t value[32], const struct CpuExceptionFrame* ctx);
int SYSPutValueToVector(const uint8_t value[32], uint8_t reg, struct CpuExceptionFrame* ctx);

enum CpuMemoryOperation {
    CPU_MEMORY_LOAD, CPU_MEMORY_STORE,
    CPU_MEMORY_ADD, CPU_MEMORY_OR, CPU_MEMORY_ADC, CPU_MEMORY_SBB,
    CPU_MEMORY_AND, CPU_MEMORY_SUB, CPU_MEMORY_XOR, CPU_MEMORY_CMP,
    CPU_MEMORY_EXCHANGE, CPU_MEMORY_COMPARE_EXCHANGE,
    CPU_MEMORY_TEST, CPU_MEMORY_NOT, CPU_MEMORY_NEG,
    CPU_MEMORY_LOAD_VECTOR, CPU_MEMORY_STORE_VECTOR,
    CPU_MEMORY_LOAD_MXCSR, CPU_MEMORY_STORE_MXCSR,
    CPU_MEMORY_CALL, CPU_MEMORY_JUMP
};

struct CpuMemoryAccess {
    uint64_t address;
    uint64_t immediate;
    enum CpuMemoryOperation operation;
    uint8_t length;
    uint8_t size;
    uint8_t reg;
    uint8_t reg_size;
    uint8_t reg_shift;
    uint8_t sign_extend;
    uint8_t byte_swap;
    uint8_t locked;
    uint8_t memory_source;  // Arithmetic with the register as the left operand.
};

// Decode the explicit memory operands used by the emitter, plus immediate and
// absolute MOV stores/loads used by compiled helpers. code_size is the readable
// extent at the faulting RIP; at most 15 bytes are inspected. Addresses use
// saved GPRs and ctx->rip, not the address of this copy of the instruction.
// A store or arithmetic operand with reg=0xff uses immediate, extended to size.
// Vector loads replace the low size bytes
// and clear the rest of YMM. reg_shift distinguishes AH..BH from REX byte regs.
// Unsupported forms (including segment overrides), invalid forms
// and truncated input return zero without changing access or ctx. Decoding
// does not access the operand, perform the operation or advance the saved RIP.
int SYSDecodeMemoryAccess(const uint8_t* code, size_t code_size,
    const struct CpuExceptionFrame* ctx, struct CpuMemoryAccess* access);

// Standalone access through the original direct physical window. Values are
// native memory bytes; guest endian conversion remains in translated code.
// The PC platform supplies original standalone system-counter reads and UART
// data/status accesses separately. The reserved guest peripheral range never
// aliases the PC physical window; unsupported device accesses fail recovery.
// The second value is used only for a 16-byte transfer. Unsupported sizes fail.
// Explicit Amiga layouts also supply fixed all-one reads and discard writes
// to the absent motherboard interval, without accessing PC physical memory.
int SYSWriteValToAddr(uint64_t value, uint64_t value2, int size, uint64_t far);
int SYSReadValFromAddr(uint64_t* value, uint64_t* value2, int size, uint64_t far);

// Complete MOV, memory arithmetic, TEST, NOT, NEG, XCHG, CMPXCHG and MXCSR data faults through the
// standalone physical window, then advance RIP by the decoded length.
// code/code_size have the same readable-extent contract as the decoder. Partial
// GPR writes, sign extension and vector writes follow native semantics. MOV,
// XCHG and NOT preserve flags; arithmetic replaces only arithmetic flags. Native locked
// operations retain atomicity against other mappings of the same physical RAM.
// Unsupported operations or faults leave the frame/image and memory untouched.
// Compile with no red zone, as required by kernel exception handling. The caller
// supplies resident instruction bytes and a valid direct mapping for the entire
// operand, except for supported counter reads and UART data/status accesses supplied
// by the platform.
// Read/modify/write arithmetic can fault in either phase; replay requires a writable
// direct operand in either case. Device CMP/TEST sample once without writing, and ordinary
// UART arithmetic reads once and writes once. Locked/exchange UART operations
// are rejected before reading. Unsupported device accesses fail without
// falling through to physical RAM. MXCSR loads reject unsupported bits using
// the saved hardware mask; transfers preserve the vector component presence bits. Indirect control flow
// faults are not handled here. This is not the guest exception dispatcher or a
// PPC reservation implementation.
int SYSPageFaultReadHandler(struct CpuExceptionFrame* ctx, const uint8_t* code, size_t code_size);
int SYSPageFaultWriteHandler(struct CpuExceptionFrame* ctx, const uint8_t* code, size_t code_size);

// As in aarch64/vectors.c, the entry saves interrupted state before calling
// SYSHandler. The handler may repair registers, the return frame and the FP
// image. The frame and its FP storage are valid only during this call; do not
// replace fp. IRQs remain masked and DF is clear, with the default masked FP
// environment for C code. Interrupted FP state and RFLAGS are restored on exit.
// FS/GS selectors and bases are unchanged; handlers must leave them unchanged.
// The production dispatcher recovers supported standalone data accesses after
// checking resident instruction bytes and the complete direct-window operand.
// Unhandled exceptions print native diagnostics and halt, as in the original.
// Page tables and resident code must remain stable while the handler runs.
void SYSHandler(uint32_t vector, struct CpuExceptionFrame* ctx);

#ifdef __cplusplus
}
#endif
