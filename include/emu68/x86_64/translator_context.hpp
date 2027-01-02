/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#pragma once

#include "emu68/x86_64/emitter.hpp"

namespace Emu68 {

struct TranslatorContext {
    // Native x86 code addresses and offsets are bytes, never ARM instruction words.
    uint8_t* tc_CodeStart;
    uint8_t* tc_CodePtr;
    uint32_t tc_InsnCount = 0;
    bool tc_SupervisorChecked = false;
    bool tc_FPUChecked = false;

private:
    X86_64::Emitter tc_Emitter;

protected:
    void setCodeBuffer(uint8_t* start, size_t capacity)
    {
        tc_CodeStart = start;
        tc_Emitter = X86_64::Emitter(start, capacity, &tc_CodePtr);
    }

public:
    TranslatorContext() : TranslatorContext(nullptr, 0) {}
    TranslatorContext(uint8_t* start, size_t capacity)
        : tc_CodeStart(start), tc_CodePtr(start), tc_Emitter(start, capacity, &tc_CodePtr) {}
    TranslatorContext(const TranslatorContext&) = delete;
    TranslatorContext& operator=(const TranslatorContext&) = delete;

    // Keep the original allocator interface used by the guest register wrappers.
    virtual uint8_t allocARMRegister() = 0;
    virtual uint8_t allocFPRegister() = 0;
    virtual void freeARMRegister(uint8_t reg) = 0;
    virtual void freeFPRegister(uint8_t reg) = 0;

    X86_64::Emitter& native() { return tc_Emitter; }
    bool good() const { return tc_Emitter.good(); }
    void emitStop() { tc_Emitter.data32(0xffffffff); }
    void emitBreak() { tc_Emitter.data32(0xfffffff1); }
    void emitLoadImmediate(uint8_t rd, uint32_t immediate)
    {
        if (rd >= X86_64::NO_REGISTER) { tc_Emitter.invalidate(); return; }
        tc_Emitter.mov32(static_cast<X86_64::Register>(rd), immediate);
    }
};

} // namespace Emu68
