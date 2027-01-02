/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "emu68/x86_64/PPC_TranslatorContext.hpp"

namespace Emu68::PPC {

// Native counterpart of the exit list in PPC_Translator.cpp. Branch offsets
// and block lengths are bytes; none of the stored data is executable metadata.
class ExitBlockList {
    struct Block;
    PPCTranslatorContext& context;
    void* allocator;
    List<Block> blocks;

public:
    ExitBlockList(PPCTranslatorContext& ctx, void* tlsf) : context(ctx), allocator(tlsf) {}
    ~ExitBlockList();
    ExitBlockList(const ExitBlockList&) = delete;
    ExitBlockList& operator=(const ExitBlockList&) = delete;
    bool collect();
    using Observer = void (*)(void* data, size_t offset, size_t size);
    bool emit(Observer observer = nullptr, void* data = nullptr);
};

} // namespace Emu68::PPC
