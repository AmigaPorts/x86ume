/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_X86_64_M68K_JIT_H
#define EMU68_X86_64_M68K_JIT_H

#include <stdint.h>
#include <stdarg.h>

#include <emu68/m68k/state.h>
#include <emu68/m68k/opcode.h>
#include <emu68/m68k/translation_unit.h>

#include "md5.h"
#include "lists.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FIXUP_JCC           0x00000f80

struct TranslatorContext {
    uint8_t *       tc_CodeStart;
    uint8_t *       tc_CodeEnd;
    uint8_t *       tc_CodePtr;
    union {
        uint16_t *  tc_M68kCodeStart;
        uint32_t *  tc_PPCCodeStart;
    };
    union {
        uint16_t *  tc_M68kCodePtr;
        uint32_t *  tc_PPCCodePtr;
    };
    union {
        uint16_t *  tc_OrigM68kCodePtr;
        uint32_t *  tc_OrigPPCCodePtr;
    };
};

#define FP_FLAGS    0x80

enum {
    C_PI = 0,
    C_PI_2,
    C_PI_4,
    C_1_PI,
    C_2_PI,
    C_2_SQRTPI,
    C_1_2PI,
    C_SQRT2,
    C_SQRT1_2,
    C_0_5,
    C_1_5,
    C_LOG10_2 = 0x0b,
    C_E,
    C_LOG2E,
    C_LOG10E,
    C_ZERO,
    C_SIN_COEFF = 0x10,  /* 21-poly for sine approximation - error margin within double precision */
    C_COS_COEFF = 0x20,  /* 20-poly for cosine approximation -error margin within double precision */

    C_SIN_COEFF_SINGLE = 0x1a,
    C_COS_COEFF_SINGLE = 0x2a,

    C_LN2 = 0x30,
    C_LN10,
    C_10P0,
    C_10P1,
    C_10P2,
    C_10P4,
    C_10P8,
    C_10P16,
    C_10P32,
    C_10P64,
    C_10P128,
    C_10P256,
    C_10P512,
    C_10P1024,
    C_10P2048,
    C_10P4096,

    C_TWO54,
    C_LN2HI,
    C_LN2LO,
    C_LG1,
    C_LG2,
    C_LG3,
    C_LG4,
    C_LG5,
    C_LG6,
    C_LG7
};

/* FPU constants are stored here */
extern double const FPUConstants[128];

void EMIT_GetOffsetPC(struct TranslatorContext *ctx, int8_t *offset);
void EMIT_AdvancePC(struct TranslatorContext *ctx, uint8_t offset);
void EMIT_FlushPC(struct TranslatorContext *ctx);
void EMIT_ResetOffsetPC(struct TranslatorContext *ctx);
void EMIT_LoadFromEffectiveAddress(struct TranslatorContext *ctx, uint8_t size, uint8_t *arm_reg, uint8_t ea, uint8_t *ext_words, uint8_t read_only, int32_t *imm_offset);
void EMIT_StoreToEffectiveAddress(struct TranslatorContext *ctx, uint8_t size, uint8_t *arm_reg, uint8_t ea, uint8_t *ext_words, int sign_extend);
void EMIT_Exception(struct TranslatorContext *ctx, uint16_t exception, uint8_t format, ...);
bool EMIT_LocalExit(struct TranslatorContext *ctx, uint32_t insn_count_fixup, uint16_t *pc);
bool EMIT_ChainedExit(struct TranslatorContext *ctx, uint32_t insn_count_fixup, uint16_t *target);
void EMIT_JumpOnCondition(struct TranslatorContext *ctx, uint8_t m68k_condition, uint32_t distance, uint32_t *type);
void EMIT_JumpOnFPUCondition(struct TranslatorContext *ctx, uint8_t fpu_condition, uint32_t distance, uint32_t *jump_type);

uint32_t EMIT_lineA(struct TranslatorContext *ctx);
uint32_t EMIT_Instruction(struct TranslatorContext *ctx);
uint32_t EMIT_FPU(struct TranslatorContext *ctx);
// Native counterparts of the original dispatcher diagnostics and REV fusion.
void EMIT_InjectRegisterDump(struct TranslatorContext *ctx, uint32_t address, uint32_t size);
void EMIT_NotImplemented(struct TranslatorContext *ctx, uint16_t opcode);
void EMIT_RejectTranslation(struct TranslatorContext *ctx);
void EMIT_LineFNotImplemented(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_PFLUSH(struct TranslatorContext *ctx, uint16_t opcode);
void EMIT_CacheRange(struct TranslatorContext *ctx, uint16_t opcode, uint16_t extension);
uint32_t EMIT_CINV(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CPUSH(struct TranslatorContext *ctx, uint16_t opcode);
void EMIT_FPUNotImplemented(struct TranslatorContext *ctx, uint16_t opcode, uint16_t extension);
uint32_t EMIT_ByteSwap(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EXG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ORI_TO_CCR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ANDI_TO_CCR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EORI_TO_CCR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_PACK_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_PACK_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_UNPK_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_UNPK_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDQ(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBQ(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_Scc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_TRAPcc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUB_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUB_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUB_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBX_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBX_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBX_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBA_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBA_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBA_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BRA(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BSR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_Bcc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_DBcc(struct TranslatorContext *ctx, uint16_t opcode);
/* Native handlers for AArch64 file-local or inline instruction bodies. */
uint32_t EMIT_CLR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_NOT(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_NEG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_NEGX(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_TST(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_TAS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EXT(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SWAP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEC(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_NBCD(struct TranslatorContext *ctx, uint16_t opcode);

uint32_t EMIT_MULS_W(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MULU_W(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_DIVS_W(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_DIVU_W(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MULS_L(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_DIVUS_L(struct TranslatorContext *ctx, uint16_t opcode);

uint32_t EMIT_JSR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_JMP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_RTS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_RTD(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_RTR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_RTE(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_STOP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_RESET(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_NOP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CHK(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SUBI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ORI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ANDI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EORI(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASL_B_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASL_L_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASL_W_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASL_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASR_B_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASR_L_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASR_W_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ASR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFCHG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFCHG_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFCLR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFCLR_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFEXTS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFEXTS_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFEXTU(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFEXTU_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFFFO(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFFFO_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFINS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFINS_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFSET(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFSET_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFTST(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BFTST_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_B_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_B_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_L_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_L_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_W_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_W_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSL_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_B_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_B_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_L_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_L_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_W_imm(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_W_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LSR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROL_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROL_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROR_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXL_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXL_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ROXR_reg(struct TranslatorContext *ctx, uint16_t opcode);

uint32_t EMIT_CAS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CAS2(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BTST(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BCHG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BCLR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BSET(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMP2(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVES(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ORI_TO_SR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ANDI_TO_SR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EORI_TO_SR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ILLEGAL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_BKPT(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_TRAP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_TRAPV(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEUSP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEfromSR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEtoSR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEfromCCR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEtoCCR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LEA(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_PEA(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LINK16(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_LINK32(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_UNLK(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVE16(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTRAPcc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FScc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FDBcc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FBcc(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMOVEControl(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMOVEM(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMOVEtoMEM(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMOVEtoREG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FADD(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSUB(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMUL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FDIV(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSGLMUL(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSGLDIV(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSQRT(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FLOGN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FLOGNP1(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FLOG10(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FLOG2(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FETOX(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FETOXM1(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSINH(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FCOSH(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FATAN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FATANH(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FACOS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FASIN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTAN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTANH(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTENTOX(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTWOTOX(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FMOVECR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSCALE(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSINCOS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FREM(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FSIN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FCOS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FINT(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FINTRZ(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FABS(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FNEG(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FGETEXP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FGETMAN(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FCMP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FTST(struct TranslatorContext *ctx, uint16_t opcode);
void FPU_FetchData(struct TranslatorContext *ctx, uint8_t *reg, uint16_t opcode,
    uint16_t opcode2, uint8_t *ext_count, uint8_t single);
uint32_t EMIT_FSAVE(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_FRESTORE(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_MOVEM(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_OR_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_OR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_OR_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_AND(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_AND_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_AND_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_AND_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ABCD_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ABCD_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SBCD_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_SBCD_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMP(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMP_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMP_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMP_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPA(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPA_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPA_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPA_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_CMPM(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EOR(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EOR_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EOR_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_EOR_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADD(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADD_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADD_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADD_ext(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDX(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDX_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDX_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDA(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDA_reg(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDA_mem(struct TranslatorContext *ctx, uint16_t opcode);
uint32_t EMIT_ADDA_ext(struct TranslatorContext *ctx, uint16_t opcode);


/* Swap V and C flags, used when storing SR/CCR to memory or loading from there */
[[gnu::always_inline]] inline uint32_t swapVC(uint32_t src)
{
    return (src & ~3U) | ((src & 1) << 1) | ((src >> 1) & 1);
}

void EMIT_LoadImmediate(struct TranslatorContext *ctx, uint8_t rd, uint32_t immed);
void EMIT_InjectPrintContext(struct TranslatorContext *ctx);
#ifdef __cplusplus
#define restrict __restrict__
#endif
void EMIT_InjectDebugStringV(struct TranslatorContext *ctx, const char * restrict format, va_list args);
void EMIT_InjectDebugString(struct TranslatorContext *ctx, const char * restrict format, ...);

uint8_t EMIT_TestCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);
uint8_t EMIT_TestFPUCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);

uint8_t M68K_GetCC(uint32_t **ptr);
uint8_t M68K_ModifyCC(uint32_t **ptr);
void M68K_FlushCC(uint32_t **ptr);

void LRU_InsertBlock(struct M68KTranslationUnit *unit);
uint32_t *LRU_FindBlock(uint32_t address);
void LRU_InvalidateByARMAddress(uint32_t *addr);

extern uint8_t host_flags;

#ifdef __cplusplus
}
#endif

#endif /* EMU68_X86_64_M68K_JIT_H */
