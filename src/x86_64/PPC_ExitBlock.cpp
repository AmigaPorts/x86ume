/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__
#include "emu68/x86_64/PPC_ExitBlock.hpp"

#include "tlsf.h"

namespace Emu68::PPC {

struct ExitBlockList::Block : public Node {
    size_t size;
    size_t instruction_count;
    size_t loop_displacement;
    X86_64::Fixup branches[5];
    unsigned branch_count;
    uint8_t code[];
};

ExitBlockList::~ExitBlockList()
{
    while (auto* block = blocks.remHead()) { tlsf_free(allocator, block); }
}

bool ExitBlockList::collect()
{
    auto& e = context.native();
    auto& pending = context.pending_exit;
    if (!context.good()) { return false; }
    if (!pending.branch_count) { return true; }
    if (pending.branch_count > 5 || pending.end != e.size() || pending.start >= pending.end) {
        e.invalidate();
        return false;
    }
    for (unsigned i = 0; i < pending.branch_count; ++i) {
        size_t offset = pending.branches[i].displacement;
        if (offset > pending.start || pending.start - offset < 4) {
            e.invalidate();
            return false;
        }
    }
    size_t size = pending.end - pending.start;
    if (!pending.instruction_count || pending.instruction_count > size ||
        pending.instruction_count > e.instructionCount() || size > SIZE_MAX - sizeof(Block)) {
        e.invalidate();
        return false;
    }
    auto* block = static_cast<Block*>(tlsf_malloc(allocator, sizeof(Block) + size));
    if (!block) { e.invalidate(); return false; }
    block->size = size;
    block->instruction_count = pending.instruction_count;
    block->branch_count = pending.branch_count;
    block->loop_displacement = pending.loop_displacement;
    for (unsigned i = 0; i < pending.branch_count; ++i) { block->branches[i] = pending.branches[i]; }
    for (size_t i = 0; i < size; ++i) { block->code[i] = context.tc_CodeStart[pending.start + i]; }
    blocks.addTail(block);
    e.rewind({pending.start, e.instructionCount() - pending.instruction_count});
    pending = {};
    return context.good();
}

bool ExitBlockList::emit(Observer observer, void* data)
{
    auto& e = context.native();
    if (context.pending_exit.branch_count) { e.invalidate(); }
    while (auto* block = blocks.remHead()) {
        size_t target = e.size();
        if (context.good()) {
            e.append(block->code, block->size, block->instruction_count);
            if (block->loop_displacement) {
                e.bind({target + block->loop_displacement}, 0);
            }
            for (unsigned i = 0; i < block->branch_count; ++i) { e.bind(block->branches[i], target); }
        }
        if (context.good() && observer) { observer(data, target, block->size); }
        tlsf_free(allocator, block);
    }
    return context.good();
}

} // namespace Emu68::PPC
