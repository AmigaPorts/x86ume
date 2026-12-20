/*
    Copyright © 2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_X86_64_PPC_JIT_HPP
#define EMU68_X86_64_PPC_JIT_HPP

#include <stdint.h>
#include <stdarg.h>
#include <emu68/ppc/PPCState.hpp>
#include <emu68/ppc/Emit.hpp>
#include <emu68/ppc/PPCTranslationUnit.hpp>

#include "M68k.h"

#include <emu68/TranslatorContext>
#include <emu68/ppc/PPCTranslatorContext.hpp>

namespace Emu68::PPC {

void InitContext(struct PPCState *ppc);
void PrintContext(struct PPCState *ppc);

extern uint32_t ppc_epoch;
extern uint32_t ppc_last_pc;
extern PPCState* ppc_context;

static inline uint32_t GET_EPOCH()
{
    return ppc_epoch;
}

static inline struct PPCState *GET_HOST_CTX()
{
    return ppc_context;
}

#define GPRn(n) (n)
#define FPRn(n) (n)
#define CRn     32
#define XERn    33
#define LRn     34
#define CTRn    35
#define FPSCRn  36
#define PCn     37

namespace Emit {

int bx(PPCTranslatorContext* tc, uint32_t opcode);
int bcx(PPCTranslatorContext* tc, uint32_t opcode);
int bclrx(PPCTranslatorContext* tc, uint32_t opcode);
int bcctrx(PPCTranslatorContext* tc, uint32_t opcode);
int crand(PPCTranslatorContext* tc, uint32_t opcode);
int crandc(PPCTranslatorContext* tc, uint32_t opcode);
int crnand(PPCTranslatorContext* tc, uint32_t opcode);
int cror(PPCTranslatorContext* tc, uint32_t opcode);
int crorc(PPCTranslatorContext* tc, uint32_t opcode);
int crnor(PPCTranslatorContext* tc, uint32_t opcode);
int crxor(PPCTranslatorContext* tc, uint32_t opcode);
int creqv(PPCTranslatorContext* tc, uint32_t opcode);
int mcrf(PPCTranslatorContext* tc, uint32_t opcode);
int mfcr(PPCTranslatorContext* tc, uint32_t opcode);
int mtcrf(PPCTranslatorContext* tc, uint32_t opcode);
int mcrxr(PPCTranslatorContext* tc, uint32_t opcode);
int subfex(PPCTranslatorContext* tc, uint32_t opcode);
int lswi(PPCTranslatorContext *tc, uint32_t opcode);
int stswi(PPCTranslatorContext *tc, uint32_t opcode);
int mtsr(PPCTranslatorContext *tc, uint32_t opcode);
int mtsrin(PPCTranslatorContext *tc, uint32_t opcode);
int mfsr(PPCTranslatorContext *tc, uint32_t opcode);
int mfsrin(PPCTranslatorContext *tc, uint32_t opcode);
int tlbie(PPCTranslatorContext *tc, uint32_t opcode);
int tlbsync(PPCTranslatorContext *tc, uint32_t opcode);

void setCRnLogic(PPCTranslatorContext *tc, uint8_t cr);
void setCRnLogicNoMinus(PPCTranslatorContext *tc, uint8_t cr);
void setCRnUnsigned(PPCTranslatorContext *tc, uint8_t cr);
void setCRnSigned(PPCTranslatorContext *tc, uint8_t cr);

} // Emit

} // Emu68::PPC

#endif /* EMU68_X86_64_PPC_JIT_HPP */
