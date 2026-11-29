#ifndef _DISASM_H
#define _DISASM_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

void disasm_init();
void disasm_open();
void disasm_close();
void disasm_print(uint16_t *m68k_addr, uint16_t m68k_count, const void *arm_addr, size_t arm_size, const void *arm_start);
void disasm_print_ppc(uint32_t *ppc_addr, uint32_t ppc_count, const void *arm_addr, size_t arm_size, const void *arm_start);
void disasm_print_ppc_only(uint32_t *ppc_addr);
#if defined(__aarch64__)
void disasm_print_arm_only(uint32_t *arm_addr);
#elif defined(__x86_64__)
// The caller supplies a readable native instruction stream, beginning at a
// known instruction boundary. Decode within that extent to find the faulting
// instruction; x86 instructions cannot be located by subtracting from the PC.
void disasm_print_x86_64_only(const void *code_start, size_t code_size, const void *code_addr);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _DISASM_H */
