/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "emu68/x86_64/emitter.hpp"

struct TranslatorContext;

// Consume flags from a native scalar comparison and replace guest FPSR N/Z/I/NAN.
// The caller owns the allocated FPSR register and marks it dirty. Other FPSR bits
// and the FP environment are unchanged; integer guest flags must be canonical.
extern "C" void EMIT_GetFPUFlags(struct TranslatorContext* ctx, uint8_t fpsr);

namespace Emu68::M68k {

class M68kTranslatorContext;

// Prepare before the native arithmetic instruction, then finish immediately
// after it. updated names live guest CCR bits; from_native selects the bits
// supplied by x86 flags (X uses CF). Other updated bits are cleared. Bits not
// in updated, including the rest of SR, are retained. Capture any input X
// before preparation when emitting an operation with extend.
//
// Preparation may change native flags. finish preserves the producer's flags
// and records which still describe guest CCR. sticky_zero implements old Z &&
// result Z and therefore does not advertise native Z as the guest Z value.
// A zero update mask allocates nothing and emits no code. There are no runtime
// helper calls, branches or native-stack accesses.
class FlagUpdate {
    M68kTranslatorContext& context;
    uint8_t updated;
    uint8_t from_native;
    X86_64::Register cc = X86_64::NO_REGISTER;
    X86_64::Register scratch = X86_64::NO_REGISTER;
    X86_64::Register old_zero = X86_64::NO_REGISTER;
    bool finished = false;

public:
    FlagUpdate(M68kTranslatorContext& ctx, uint8_t update_mask, uint8_t native_mask, bool sticky_zero = false);
    ~FlagUpdate();
    FlagUpdate(const FlagUpdate&) = delete;
    FlagUpdate& operator=(const FlagUpdate&) = delete;
    void finish();
};

// Test a guest integer condition. CCR contains canonical M68k SR bits, not
// ARM's internal C/V ordering. native_flags names guest C/V/Z/N bits whose
// corresponding x86 flags are still valid. The returned condition can feed
// Jcc, SETcc or CMOVcc immediately. Only scratch and native flags may change.
// Scratch must differ from ccr; neither operand may be RSP.
X86_64::Condition testCondition(X86_64::Emitter& emitter, uint8_t condition,
    X86_64::Register ccr, X86_64::Register scratch, uint8_t native_flags = 0);

} // namespace Emu68::M68k
