/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_ExitBlock.hpp"

#include "tlsf.h"

namespace Emu68::M68k {

struct ExitBlockList::Block {
    Node node;
    size_t size;
    size_t instruction_count;
    X86_64::Fixup branch;
    X86_64::Fixup second_branch;
    X86_64::Fixup loop;
    bool double_exit;
    uint8_t code[];
};

ExitBlockList::ExitBlockList(M68kTranslatorContext& ctx, void* tlsf)
    : context(ctx), allocator(tlsf)
{
    NEWLIST(&blocks);
}

ExitBlockList::~ExitBlockList()
{
    while (auto* node = REMHEAD(&blocks)) { tlsf_free(allocator, node); }
}

bool ExitBlockList::collect()
{
    auto& e = context.native();
    auto& pending = context.pending_exit;
    if (!context.good()) { return false; }
    if (!pending.present) { return true; }
    if (pending.end != e.size() || pending.start >= pending.end ||
        pending.branch.displacement > pending.start || pending.start - pending.branch.displacement < 4 ||
        (pending.double_exit && (pending.second_branch.displacement > pending.start ||
            pending.start - pending.second_branch.displacement < 4)) ||
        (pending.loop.displacement && (pending.loop.displacement < pending.start ||
            pending.loop.displacement > pending.end || pending.end - pending.loop.displacement < 4))) {
        e.invalidate();
        return false;
    }
    size_t size = pending.end - pending.start;
    if (!pending.instruction_count || pending.instruction_count > size ||
        pending.instruction_count > e.instructionCount()) {
        e.invalidate();
        return false;
    }
    if (size > SIZE_MAX - sizeof(Block)) { e.invalidate(); return false; }
    auto* block = static_cast<Block*>(tlsf_malloc(allocator, sizeof(Block) + size));
    if (!block) { e.invalidate(); return false; }
    block->size = size;
    block->instruction_count = pending.instruction_count;
    block->branch = pending.branch;
    block->second_branch = pending.second_branch;
    // The branch back to the entry moves with the exit bytes.
    block->loop = pending.loop.displacement ? X86_64::Fixup{pending.loop.displacement - pending.start} : X86_64::Fixup{};
    block->double_exit = pending.double_exit;
    for (size_t i = 0; i < size; ++i) { block->code[i] = context.tc_CodeStart[pending.start + i]; }
    ADDTAIL(&blocks, &block->node);
    e.rewind({pending.start, e.instructionCount() - pending.instruction_count});
    pending = {};
    return context.good();
}

bool ExitBlockList::emit(void (*record)(void*, size_t, size_t), void* data)
{
    auto& e = context.native();
    if (context.pending_exit.present) { e.invalidate(); }
    while (auto* node = REMHEAD(&blocks)) {
        auto* block = reinterpret_cast<Block*>(node);
        size_t target = e.size();
        if (context.good()) {
            e.append(block->code, block->size, block->instruction_count);
            e.bind(block->branch, target);
            if (block->double_exit) { e.bind(block->second_branch, target); }
            if (block->loop.displacement) { e.bind({target + block->loop.displacement}, 0); }
            if (context.good() && record) { record(data, target, block->size); }
        }
        tlsf_free(allocator, block);
    }
    return context.good();
}

} // namespace Emu68::M68k
