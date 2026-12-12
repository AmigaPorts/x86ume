/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "emu68/x86_64/M68k_TranslatorContext.hpp"

namespace Emu68::M68k {

// Translation-unit exit list, following M68k_Translator.c. Collect after each
// handler; emit after the main epilogue. TLSF storage is released on failure too.
class ExitBlockList {
    struct Block;
    M68kTranslatorContext& context;
    void* allocator;
    List blocks;

public:
    ExitBlockList(M68kTranslatorContext& ctx, void* tlsf);
    ~ExitBlockList();
    ExitBlockList(const ExitBlockList&) = delete;
    ExitBlockList& operator=(const ExitBlockList&) = delete;
    bool collect();
    bool emit(void (*record)(void*, size_t, size_t) = nullptr, void* data = nullptr);
};

} // namespace Emu68::M68k
