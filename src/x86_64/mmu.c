/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "mmu.h"
#include "config.h"
#include "emu68/pc/memory.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/memory_type.h"
#include "spinlock.h"
#include "support.h"

__attribute__((used, section(".mmu"), aligned(4096))) struct MmuPage mmu_root;
__attribute__((used, section(".mmu"), aligned(4096))) struct MmuPage mmu_user_L1;
__attribute__((used, section(".mmu"), aligned(4096))) struct MmuPage mmu_kernel_L1;
__attribute__((used, section(".mmu"), aligned(4096))) struct MmuPage mmu_kernel_L2;

// The original bootstrap maps the first 320 GiB through the physical window.
// Use 2-MiB leaves, available on every supported host, without requiring 1-GiB
// page support. These tables move with the kernel, not with the MMU page pool.
__attribute__((section(".mmu"), aligned(4096))) static struct MmuPage mmu_physical_L2[X86_PHYS_WINDOW_SIZE >> 30];

// mmu_init creates a linear physical window. Once mmu_map touches a
// directory, its pages can also alias frames in other GiB ranges.
static uint8_t physical_remapped[X86_PHYS_WINDOW_SIZE >> 30];

static struct MmuPage* mmu_free_pages;
static uintptr_t mmu_pool;
static spinlock_t map_lock;

static struct MmuPage* physicalTable(uint64_t entry)
{
    return (struct MmuPage*)((entry & X86_PAGE_ADDRESS) + X86_PHYS_VIRT_OFFSET);
}

static struct MmuPage* rootTable(void)
{
    uintptr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return physicalTable(cr3);
}

static struct MmuPage* getPage(void)
{
    if (!mmu_free_pages) {
        kprintf("Out of 4K pages for MMU tables!\n");
        for (;;) {
            cpu_wait();
        }
    }
    struct MmuPage* page = mmu_free_pages;
    mmu_free_pages = page->mp_next;
    for (unsigned i = 0; i < 512; ++i) {
        page->mp_entries[i] = 0;
    }
    return page;
}

static void freePage(struct MmuPage* page)
{
    page->mp_next = mmu_free_pages;
    mmu_free_pages = page;
}

static uint64_t tableEntry(struct MmuPage* page)
{
    return ((uintptr_t)page - X86_PHYS_VIRT_OFFSET) | X86_PAGE_PRESENT | X86_PAGE_WRITE | X86_PAGE_USER;
}

static struct MmuPage* directory(uintptr_t virt)
{
    struct MmuPage* root = rootTable();
    unsigned index = (virt >> 39) & 511;
    if (!(root->mp_entries[index] & X86_PAGE_PRESENT)) {
        root->mp_entries[index] = tableEntry(getPage());
    }
    return physicalTable(root->mp_entries[index]);
}

static void mirrorPage(uintptr_t virt)
{
    if (virt < UINT64_C(0x100000000)) {
        unsigned index = virt >> 30;
        struct MmuPage* low = directory(virt);
        struct MmuPage* high = directory(UINT64_C(0xffffffff00000000));
        low->mp_entries[index + 4] = low->mp_entries[index];
        high->mp_entries[index + 508] = low->mp_entries[index];
    }
}

static void removeEntry(uint64_t* entry, uintptr_t virt, int mirrored)
{
    *entry = 0;
    if (mirrored) {
        mirrorPage(virt);
    }
    // Invalidate before changing a page size or reusing a former table page.
    mmuInvalidateTlb();
}

// Use the same two page-table indices as directory() and pageDirectory().
static unsigned physicalDirectory(unsigned root, unsigned index)
{
    if (root != ((X86_PHYS_VIRT_OFFSET >> 39) & 511)) {
        return X86_PHYS_WINDOW_SIZE >> 30;
    }

    return index - ((X86_PHYS_VIRT_OFFSET >> 30) & 511);
}

static struct MmuPage* pageDirectory(uintptr_t virt)
{
    unsigned gigabyte = physicalDirectory((virt >> 39) & 511, (virt >> 30) & 511);
    if (gigabyte < (X86_PHYS_WINDOW_SIZE >> 30)) {
        physical_remapped[gigabyte] = 1;
    }

    struct MmuPage* pdpt = directory(virt);
    uint64_t* slot = &pdpt->mp_entries[(virt >> 30) & 511];
    uint64_t entry = *slot;
    if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) {
        *slot = tableEntry(getPage());
        mirrorPage(virt);
    } else if (entry & X86_PAGE_LARGE) {
        struct MmuPage* page = getPage();
        uint64_t base = entry & X86_PAGE_ADDRESS & ~UINT64_C(0x3fffffff);
        uint64_t flags = entry & ~X86_PAGE_ADDRESS;
        flags |= entry & 0x1000; // PAT has the same position for 1-GiB and 2-MiB leaves.
        for (unsigned i = 0; i < 512; ++i) {
            page->mp_entries[i] = (base + ((uint64_t)i << 21)) | flags;
        }
        removeEntry(slot, virt, 1);
        *slot = tableEntry(page);
        mirrorPage(virt);
    }
    return physicalTable(*slot);
}

static uint64_t pageAttributes(uint32_t attr_low, uint32_t attr_high, unsigned shift)
{
    uint64_t entry = X86_PAGE_MAPPED;
    if (attr_low & MMU_ACCESS) {
        entry |= X86_PAGE_PRESENT;
    }
    if (!(attr_low & MMU_READ_ONLY)) {
        entry |= X86_PAGE_WRITE;
    }
    if (attr_low & MMU_ALLOW_EL0) {
        entry |= X86_PAGE_USER;
    }
    if (!(attr_low & MMU_NG)) {
        entry |= X86_PAGE_GLOBAL;
    }
    // Use the reset PAT entries: WB at 0, WT at 1, UC at 3. Ordinary uncached
    // RAM and device memory both use UC on x86, with no speculative MMIO reads.
    switch (attr_low & MMU_ATTR(7)) {
        case MMU_ATTR_CACHED:
            break;
        case MMU_ATTR_WRITETHROUGH:
            entry |= X86_PAGE_PWT;
            break;
        default:
            entry |= X86_PAGE_PCD | X86_PAGE_PWT;
            break;
    }
    // Preserve the original split high-attribute convention for each page size.
    uint64_t high = (uint64_t)attr_high << shift;
    unsigned execute_bit = (attr_low & MMU_ALLOW_EL0) ? 54 : 53;
    if (high & (UINT64_C(1) << execute_bit)) {
        entry |= X86_PAGE_NX;
    }
    return entry;
}

static void put2mPage(uintptr_t phys, uintptr_t virt, uint32_t attr_low, uint32_t attr_high)
{
    struct MmuPage* pd = pageDirectory(virt);
    uint64_t* slot = &pd->mp_entries[(virt >> 21) & 511];
    uint64_t old = *slot;
    if ((old & X86_PAGE_PRESENT) && !(old & X86_PAGE_LARGE)) {
        removeEntry(slot, virt, 0);
        freePage(physicalTable(old));
    }
    *slot = (phys & X86_PAGE_ADDRESS & ~UINT64_C(0x1fffff)) |
        pageAttributes(attr_low, attr_high, 52) | X86_PAGE_LARGE;
}

static void put4kPage(uintptr_t phys, uintptr_t virt, uint32_t attr_low, uint32_t attr_high)
{
    struct MmuPage* pd = pageDirectory(virt);
    uint64_t* slot = &pd->mp_entries[(virt >> 21) & 511];
    uint64_t entry = *slot;
    if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) {
        *slot = tableEntry(getPage());
    } else if (entry & X86_PAGE_LARGE) {
        struct MmuPage* page = getPage();
        uint64_t base = entry & X86_PAGE_ADDRESS & ~UINT64_C(0x1fffff);
        uint64_t flags = (entry & ~X86_PAGE_ADDRESS) & ~X86_PAGE_LARGE;
        if (entry & 0x1000) {
            flags |= 0x80; // Translate the large-page PAT bit into the 4-KiB position.
        }
        for (unsigned i = 0; i < 512; ++i) {
            page->mp_entries[i] = (base + ((uint64_t)i << 12)) | flags;
        }
        removeEntry(slot, virt, 0);
        *slot = tableEntry(page);
    }
    struct MmuPage* pt = physicalTable(*slot);
    pt->mp_entries[(virt >> 12) & 511] = (phys & X86_PAGE_ADDRESS) | pageAttributes(attr_low, attr_high, 48);
}

uintptr_t mmu_virt2phys(uintptr_t addr)
{
    struct MmuPage* table = rootTable();
    for (unsigned shift = 39; ; shift -= 9) {
        uint64_t entry = table->mp_entries[(addr >> shift) & 511];
        if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) {
            return (uintptr_t)-1;
        }
        if (shift == 12 || ((shift == 30 || shift == 21) && (entry & X86_PAGE_LARGE))) {
            uintptr_t mask = (UINT64_C(1) << shift) - 1;
            return (entry & X86_PAGE_ADDRESS & ~mask) | (addr & mask);
        }
        table = physicalTable(entry);
    }
}

size_t mmuAccessibleSize(uintptr_t address, size_t size, int write)
{
    size_t done = 0;
    while (done < size) {
        uintptr_t current = address + done;
        if (current < address || (uintptr_t)((intptr_t)(current << 16) >> 16) != current) { break; }
        struct MmuPage* table = rootTable();
        unsigned shift = 39;
        for (;;) {
            uint64_t entry = table->mp_entries[(current >> shift) & 511];
            if (!(entry & X86_PAGE_PRESENT) || (write && !(entry & X86_PAGE_WRITE))) { return done; }
            if (shift == 12 || ((shift == 30 || shift == 21) && (entry & X86_PAGE_LARGE))) { break; }
            table = physicalTable(entry);
            shift -= 9;
        }
        size_t page_size = UINT64_C(1) << shift;
        size_t length = page_size - (current & (page_size - 1));
        if (length > size - done) { length = size - done; }
        done += length;
    }
    return done;
}

int mmuReadMapping(uintptr_t address, struct MmuMapping* result)
{
    if (!result || (uintptr_t)((intptr_t)(address << 16) >> 16) != address) { return 0; }
    struct MmuPage* table = rootTable();
    uint64_t permissions = X86_PAGE_WRITE | X86_PAGE_USER;
    uint64_t no_execute = 0;
    for (unsigned shift = 39; ; shift -= 9) {
        uint64_t entry = table->mp_entries[(address >> shift) & 511];
        if (!(entry & X86_PAGE_PRESENT)) { return 0; }
        uint64_t inherited = permissions;
        permissions &= entry;
        no_execute |= entry & X86_PAGE_NX;
        if (shift == 12 || ((shift == 30 || shift == 21) && (entry & X86_PAGE_LARGE))) {
            size_t page_size = UINT64_C(1) << shift;
            uintptr_t offset = address & (page_size - 1);
            struct MmuMapping mapping = {
                .physical = (entry & X86_PAGE_ADDRESS & ~(page_size - 1)) | offset,
                .size = page_size - offset,
                .pat_index = ((entry >> 3) & 3) | (((entry >> (shift == 12 ? 7 : 12)) & 1) << 2),
                .writable = !!(permissions & X86_PAGE_WRITE),
                .user = !!(permissions & X86_PAGE_USER),
                .executable = !no_execute,
                .global = !!(entry & X86_PAGE_GLOBAL),
                .user_parent = !!(inherited & X86_PAGE_USER)
            };
            *result = mapping;
            return 1;
        }
        table = physicalTable(entry);
    }
}

static int checkCacheAliases(struct MmuPage* table, unsigned shift,
    const struct CpuMemoryTypes* state, uintptr_t physical, size_t size, unsigned pat_index)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table->mp_entries[i];
        if (!(entry & X86_PAGE_PRESENT)) { continue; }
        if (shift != 12 && !(shift != 39 && (entry & X86_PAGE_LARGE))) {
            if (!checkCacheAliases(physicalTable(entry), shift - 9, state, physical, size, pat_index)) { return 0; }
            continue;
        }
        size_t page_size = UINT64_C(1) << shift;
        uintptr_t base = entry & X86_PAGE_ADDRESS & ~(page_size - 1);
        uintptr_t end = base + page_size;
        if (base >= physical + size || end <= physical) { continue; }
        unsigned alias_pat = ((entry >> 3) & 3) | (((entry >> (shift == 12 ? 7 : 12)) & 1) << 2);
        struct CpuMemoryRange range;
        if (!cpuResolveMemoryType(state, base, alias_pat, &range)) { return 0; }
        enum CpuMemoryType type = range.type;
        // A large leaf spanning different effective types is not safe merely
        // because the requested subsection agrees with the proposed mapping.
        uintptr_t current = base;
        while (range.size < end - current) {
            current += range.size;
            if (!cpuResolveMemoryType(state, current, alias_pat, &range) || range.type != type) { return 0; }
        }
        if (end > physical + size) { end = physical + size; }
        for (uintptr_t current = base > physical ? base : physical; current < end;) {
            if (!cpuResolveMemoryType(state, current, pat_index, &range) || range.type != type) { return 0; }
            if (range.size >= end - current) { break; }
            current += range.size;
        }
    }
    return 1;
}

int mmuCheckCacheAliases(const struct CpuMemoryTypes* state, uintptr_t physical,
    size_t size, unsigned pat_index)
{
    if (!size || ((physical | size) & 4095) || size > UINTPTR_MAX - physical) { return 0; }
    // Validate even ranges with no current alias. Walk MTRR boundaries, never
    // physical data; callers still need the firmware description of this range.
    for (size_t done = 0; done < size;) {
        struct CpuMemoryRange range;
        if (!cpuResolveMemoryType(state, physical + done, pat_index, &range)) { return 0; }
        if (range.size >= size - done) { break; }
        done += range.size;
    }
    return checkCacheAliases(rootTable(), 39, state, physical, size, pat_index);
}

// The sole PPC execution CPU owns the reservation. Protect every writable
// alias of its physical page. A private supervisor alias commits the store
// while CR0.WP remains enabled on every CPU.
#define RESERVATION_ADDRESS UINT64_C(0xffffffe400000000)
#define PAGE_ACCESSED_DIRTY UINT64_C(0x60)

struct ReservationChange {
    struct ReservationChange* next;
    uint64_t* slot;
    uint64_t entry;
    struct MmuPage* child;
};

struct ReservationPage {
    struct ReservationPage* next;
    unsigned used;
    struct ReservationChange changes[127];
};

static struct ReservationPage* reservation_pages;
static struct ReservationChange* reservation_changes;
static uint64_t* reservation_slot;
static uintptr_t reservation_word;
static int reservation_valid;

// WAITRSV polls this aligned word without taking the mapping lock. Only
// the PPC CPU can establish a reservation, but any CPU can invalidate it.
uintptr_t mmuReservationFlagAddress(void)
{
    return (uintptr_t)&reservation_valid;
}

static void discardReservationMappings(void);

static uintptr_t lockReservation(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    spinlock_acquire(&map_lock);
    return flags;
}

static void unlockReservation(uintptr_t flags)
{
    spinlock_release(&map_lock);
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

// A retained leaf must be wholly inside the request and have one effective
// type across its full extent. This also handles MTRR boundaries inside a leaf.
static int splitFirmwareLeaf(const struct CpuMemoryTypes* state, uintptr_t base, unsigned shift,
    uintptr_t physical, size_t size, unsigned pat_index)
{
    if (shift == 12) { return 0; }
    size_t page_size = UINT64_C(1) << shift;
    if (base < physical || page_size > physical + size - base) { return 1; }
    struct CpuMemoryRange range;
    if (!cpuResolveMemoryType(state, base, pat_index, &range)) { return 1; }
    enum CpuMemoryType type = range.type;
    uintptr_t current = base;
    while (range.size < base + page_size - current) {
        current += range.size;
        if (!cpuResolveMemoryType(state, current, pat_index, &range) || range.type != type) { return 1; }
    }
    return 0;
}

static int countFirmwareLeaf(const struct CpuMemoryTypes* state, uintptr_t base, unsigned shift,
    uintptr_t physical, size_t size, unsigned pat_index, unsigned* needed, unsigned available)
{
    size_t page_size = UINT64_C(1) << shift;
    if (base >= physical + size || base + page_size <= physical ||
        !splitFirmwareLeaf(state, base, shift, physical, size, pat_index)) { return 1; }
    if (*needed == available) { return 0; }
    ++*needed;
    if (shift > 21) {
        for (unsigned i = 0; i < 512; ++i) {
            if (!countFirmwareLeaf(state, base + ((uintptr_t)i << (shift - 9)), shift - 9,
                physical, size, pat_index, needed, available)) { return 0; }
        }
    }
    return 1;
}

// Count an upper bound before touching any live entry. Shared subtrees can
// appear through several aliases; over-counting is safe and unused pages return
// to the pool. Whole uniform leaves do not require new tables.
static int countFirmwarePages(struct MmuPage* table, unsigned shift, const struct CpuMemoryTypes* state,
    uintptr_t physical, size_t size, unsigned pat_index, unsigned* needed, unsigned available)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table->mp_entries[i];
        if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) { continue; }
        if (shift != 12 && !(shift != 39 && (entry & X86_PAGE_LARGE))) {
            if (!countFirmwarePages(physicalTable(entry), shift - 9, state,
                physical, size, pat_index, needed, available)) { return 0; }
            continue;
        }
        size_t page_size = UINT64_C(1) << shift;
        uintptr_t base = entry & X86_PAGE_ADDRESS & ~(page_size - 1);
        uintptr_t end = base + page_size;
        if (base >= physical + size || end <= physical) { continue; }
        uintptr_t first = base > physical ? base : physical;
        uintptr_t last = end < physical + size ? end : physical + size;
        unsigned alias_pat = ((entry >> 3) & 3) | (((entry >> (shift == 12 ? 7 : 12)) & 1) << 2);
        for (uintptr_t current = first; current < last;) {
            struct CpuMemoryRange actual, wanted;
            if (!cpuResolveMemoryType(state, current, alias_pat, &actual) ||
                !cpuResolveMemoryType(state, current, pat_index, &wanted)) { return 0; }
            // WB preserves existing policy. WT may narrow WB, but cannot undo
            // an existing UC policy or convert a WC/WP mapping into cached RAM.
            if (pat_index != 3 && actual.type != wanted.type &&
                !(pat_index == 1 && actual.type == CPU_MEMORY_WB && wanted.type == CPU_MEMORY_WT)) { return 0; }
            uint64_t step = actual.size < wanted.size ? actual.size : wanted.size;
            if (step >= last - current) { break; }
            current += step;
        }
        if (!countFirmwareLeaf(state, base, shift, physical, size, pat_index, needed, available)) { return 0; }
    }
    return 1;
}

static void splitFirmwarePages(struct MmuPage* table, unsigned shift, const struct CpuMemoryTypes* state,
    uintptr_t physical, size_t size, unsigned pat_index, struct MmuPage** pages)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t* slot = &table->mp_entries[i];
        uint64_t entry = *slot;
        if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) { continue; }
        if (shift == 12) { continue; }
        if (shift != 39 && (entry & X86_PAGE_LARGE)) {
            uintptr_t mask = (UINT64_C(1) << shift) - 1;
            uintptr_t base = entry & X86_PAGE_ADDRESS & ~mask;
            if (base >= physical + size || base + mask < physical ||
                !splitFirmwareLeaf(state, base, shift, physical, size, pat_index)) { continue; }
            struct MmuPage* child = *pages;
            *pages = child->mp_next;
            uint64_t attributes = entry & ~X86_PAGE_ADDRESS;
            if (shift == 21) {
                attributes &= ~X86_PAGE_LARGE;
                if (entry & 0x1000) { attributes |= 0x80; }
            } else { attributes |= entry & 0x1000; }
            for (unsigned j = 0; j < 512; ++j) {
                child->mp_entries[j] = (base + ((uintptr_t)j << (shift - 9))) | attributes;
            }
            // Each child retains the original leaf restrictions; ancestors are
            // unchanged. Keep the new parent permissive so a later ordinary
            // mmu_map can change a child's permissions independently.
            __atomic_store_n(slot, tableEntry(child), __ATOMIC_RELEASE);
        }
        splitFirmwarePages(physicalTable(*slot), shift - 9, state, physical, size, pat_index, pages);
    }
}

static void typeFirmwarePages(struct MmuPage* table, unsigned shift, uintptr_t physical,
    size_t size, unsigned pat_index)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t* slot = &table->mp_entries[i];
        uint64_t entry = *slot;
        if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) { continue; }
        if (shift == 12 || (shift != 39 && (entry & X86_PAGE_LARGE))) {
            size_t page_size = UINT64_C(1) << shift;
            uintptr_t base = entry & X86_PAGE_ADDRESS & ~(page_size - 1);
            if (base >= physical && base - physical < size && page_size <= physical + size - base) {
                // Keep the large-page PS bit; its PAT selector bit is at 12.
                uint64_t pat_bit = UINT64_C(1) << (shift == 12 ? 7 : 12);
                entry &= ~(pat_bit | X86_PAGE_PCD | X86_PAGE_PWT);
                entry |= (uint64_t)(pat_index & 3) << 3;
                __atomic_store_n(slot, entry, __ATOMIC_RELEASE);
            }
        } else {
            typeFirmwarePages(physicalTable(entry), shift - 9, physical, size, pat_index);
        }
    }
}

int mmuPrepareFirmwareMapping(const struct CpuMemoryTypes* state, uintptr_t physical,
    size_t size, unsigned pat_index)
{
    if (!state || !size || ((physical | size) & 4095) || size > UINTPTR_MAX - physical ||
        (pat_index != 0 && pat_index != 1 && pat_index != 3) || (state->pat & 255) != CPU_MEMORY_WB ||
        ((state->pat >> 8) & 255) != CPU_MEMORY_WT || ((state->pat >> 24) & 255) != CPU_MEMORY_UC) { return 0; }
    for (size_t done = 0; done < size;) {
        struct CpuMemoryRange range;
        if (!cpuResolveMemoryType(state, physical + done, pat_index, &range)) { return 0; }
        if (range.size >= size - done) { break; }
        done += range.size;
    }
    uintptr_t flags = lockReservation();
    uintptr_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    if (!mmu_pool || !mmuIsBootstrapOnly() || reservation_valid || cr0 != state->cr0) {
        unlockReservation(flags);
        return 0;
    }
    discardReservationMappings();
    unsigned available = 0, needed = 0;
    for (struct MmuPage* page = mmu_free_pages; page; page = page->mp_next) { ++available; }
    if (!countFirmwarePages(rootTable(), 39, state, physical, size, pat_index, &needed, available)) {
        unlockReservation(flags);
        return 0;
    }
    struct MmuPage* pages = NULL;
    while (needed--) {
        struct MmuPage* page = getPage();
        page->mp_next = pages;
        pages = page;
    }
    // Keep cache fills disabled across both stages. Do not combine a page-size
    // change with a cache-type change (Intel SDM 4.10.4.2 and 12.12.4).
    uintptr_t disabled = (cr0 | (UINT64_C(1) << 30)) & ~(UINT64_C(1) << 29);
    __asm__ volatile("mov %0, %%cr0; wbinvd" : : "r"(disabled) : "memory");
    mmuInvalidateTlb();
    splitFirmwarePages(rootTable(), 39, state, physical, size, pat_index, &pages);
    mmuInvalidateTlb();
    if (pat_index) { typeFirmwarePages(rootTable(), 39, physical, size, pat_index); }
    __asm__ volatile("wbinvd" : : : "memory");
    mmuInvalidateTlb();
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    while (pages) {
        struct MmuPage* page = pages;
        pages = page->mp_next;
        freePage(page);
    }
    unlockReservation(flags);
    return 1;
}

static void recordReservation(uint64_t* slot, struct MmuPage* child)
{
    if (!reservation_pages || reservation_pages->used == 127) {
        struct ReservationPage* page = (void*)getPage();
        page->next = reservation_pages;
        reservation_pages = page;
    }
    struct ReservationChange* change = &reservation_pages->changes[reservation_pages->used++];
    change->next = reservation_changes;
    change->slot = slot;
    change->entry = *slot;
    change->child = child;
    reservation_changes = change;
}

static void protectReservation(struct MmuPage* table, unsigned shift, uintptr_t physical, unsigned parent)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t* slot = &table->mp_entries[i];
        uint64_t entry = *slot;
        if (slot == reservation_slot || !(entry & X86_PAGE_PRESENT) || !(entry & X86_PAGE_WRITE)) { continue; }
        if (shift == 12 || (shift != 39 && (entry & X86_PAGE_LARGE))) {
            uintptr_t mask = (UINT64_C(1) << shift) - 1;
            if ((entry & X86_PAGE_ADDRESS & ~mask) != (physical & ~mask)) { continue; }
            if (shift == 12) {
                recordReservation(slot, NULL);
                *slot = entry & ~X86_PAGE_WRITE;
                continue;
            }
            struct MmuPage* child = getPage();
            recordReservation(slot, child);
            uint64_t attributes = entry & ~X86_PAGE_ADDRESS;
            if (shift == 21) {
                attributes &= ~X86_PAGE_LARGE;
                if (entry & 0x1000) { attributes |= 0x80; }
            } else { attributes |= entry & 0x1000; }
            uintptr_t base = entry & X86_PAGE_ADDRESS & ~mask;
            for (unsigned j = 0; j < 512; ++j) {
                child->mp_entries[j] = (base + ((uintptr_t)j << (shift - 9))) | attributes;
            }
            // Change only page size first: every address keeps its physical
            // frame and attributes. Flush before changing the leaf permission.
            // A kernel alias may share this large page with active host stacks.
            uint64_t replacement = tableEntry(child) | (entry & X86_PAGE_NX);
            if (!(entry & X86_PAGE_USER)) { replacement &= ~X86_PAGE_USER; }
            __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
            mmuInvalidateTlb();
        }

        // An untouched physical directory can only cover its own GiB.
        // Walk all other mappings, including remapped physical aliases.
        if (shift == 30) {
            unsigned gigabyte = physicalDirectory(parent, i);
            if (gigabyte < (X86_PHYS_WINDOW_SIZE >> 30) && gigabyte != (physical >> 30) &&
                !physical_remapped[gigabyte]) {
                continue;
            }
        }

        protectReservation(physicalTable(*slot), shift - 9, physical, i);
    }
}

static void clearReservation(void)
{
    if (!reservation_valid) { return; }
    __atomic_store_n(&reservation_valid, 0, __ATOMIC_RELEASE);
    *reservation_slot = 0;
    // Restore permissions and flush before merging page sizes. Both old and
    // new translations then describe the same frames and attributes (SDM 4.10.4.2).
    for (struct ReservationChange* change = reservation_changes; change; change = change->next) {
        if (!change->child) {
            uint64_t status = *change->slot & PAGE_ACCESSED_DIRTY;
            __atomic_store_n(change->slot, change->entry | status, __ATOMIC_RELEASE);
        }
    }
    mmuInvalidateTlb();
}

// Keep the last page's alias list and splits between atomic operations.
// Only the page-table shape survives; all guest writes are permitted again.
// Discard the list under map_lock before any mapping can change or move.
static void discardReservationMappings(void)
{
    clearReservation();
    for (struct ReservationChange* change = reservation_changes; change; change = change->next) {
        if (change->child) {
            uint64_t status = *change->slot & PAGE_ACCESSED_DIRTY;
            for (unsigned i = 0; i < 512; ++i) { status |= change->child->mp_entries[i] & PAGE_ACCESSED_DIRTY; }
            __atomic_store_n(change->slot, change->entry | status, __ATOMIC_RELEASE);
            mmuInvalidateTlb();
            freePage(change->child);
        }
    }
    reservation_changes = NULL;
    while (reservation_pages) {
        struct ReservationPage* page = reservation_pages;
        reservation_pages = page->next;
        freePage((void*)page);
    }
}

// Inaccessible standalone RAM is serviced through the physical window.
static uintptr_t reservationPhysical(uintptr_t address)
{
    if (mmuAccessibleSize(address, 4, 0) == 4) { return mmu_virt2phys(address); }
    if (address < pcPeripheralBase) { return address; }
    return UINTPTR_MAX;
}

// A kernel-owned page explicitly exported writable to the guest (for example
// the PPC boot stack) remains reservable. Host-private pages have no such alias.
static int reservationGuestPage(struct MmuPage* table, unsigned shift, uintptr_t physical)
{
    const uint64_t required = X86_PAGE_PRESENT | X86_PAGE_WRITE | X86_PAGE_USER;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table->mp_entries[i];
        if ((entry & required) != required) { continue; }
        if (shift == 12 || (shift != 39 && (entry & X86_PAGE_LARGE))) {
            uintptr_t mask = (UINT64_C(1) << shift) - 1;
            if ((entry & X86_PAGE_ADDRESS & ~mask) == (physical & ~mask)) { return 1; }
        } else if (reservationGuestPage(physicalTable(entry), shift - 9, physical)) { return 1; }
    }
    return 0;
}

// Kernel stacks, allocator metadata and page tables cannot be write-protected:
// a fault there could recurse into this monitor while its lock is held. Such
// host-private accesses lose the reservation, never succeed without tracking.
static int reservationMemory(uintptr_t physical)
{
    extern char __bss_end[];
    const uintptr_t kernel_base = UINT64_C(0xffffff8000000000);
    uintptr_t kernel_size = (uintptr_t)__bss_end - kernel_base;
    // Production startup places the main TLSF heap immediately after BSS.
    // A static main pool is already covered by the BSS extent.
    if ((uintptr_t)tlsf >= (uintptr_t)__bss_end &&
        (uintptr_t)tlsf < kernel_base + ((uintptr_t)KERNEL_SYS_PAGES << 21)) {
        kernel_size = (uintptr_t)KERNEL_SYS_PAGES << 21;
    }
    uintptr_t kernel_physical = mmu_virt2phys(kernel_base);
    if (physical - mmu_pool < 2 * 1024 * 1024) { return 0; }
    return physical - kernel_physical >= kernel_size || reservationGuestPage(rootTable(), 39, physical);
}

uint32_t mmuLoadReserve(uintptr_t address)
{
    // The original exclusive load faults on an unaligned operand.
    if (address & 3) {
        kprintf("[PPC] Unaligned reservation address %p\n", address);
        for (;;) { cpu_wait(); }
    }
    uint32_t value = *(volatile uint32_t*)address;
    uintptr_t flags = lockReservation();
    uintptr_t physical = reservationPhysical(address);

    // Repeated LWARX anywhere on the page uses the same protected aliases.
    // Reload under the lock in case a writer invalidated the earlier load.
    if (reservation_changes && (physical >> 12) == (reservation_word >> 12)) {
        if (!reservation_valid) {
            put4kPage(physical & ~UINT64_C(4095), RESERVATION_ADDRESS,
                MMU_ACCESS | MMU_ATTR_CACHED, 1u << (53 - 48));
            for (struct ReservationChange* change = reservation_changes; change; change = change->next) {
                if (!change->child) {
                    __atomic_fetch_and(change->slot, ~X86_PAGE_WRITE, __ATOMIC_RELEASE);
                }
            }
            mmuInvalidateTlb();
        }
        reservation_word = physical;
        value = *(volatile uint32_t*)(RESERVATION_ADDRESS + (physical & 4095));
        __atomic_store_n(&reservation_valid, 1, __ATOMIC_RELEASE);
        unlockReservation(flags);
        return value;
    }

    discardReservationMappings();
    if (physical != UINTPTR_MAX && reservationMemory(physical) && !pcIsPeripheralAccess(physical, 4) &&
        mmuAccessibleSize(physical + X86_PHYS_VIRT_OFFSET, 4, 1) == 4) {
        put4kPage(physical & ~UINT64_C(4095), RESERVATION_ADDRESS,
            MMU_ACCESS | MMU_ATTR_CACHED, 1u << (53 - 48));
        struct MmuPage* pd = pageDirectory(RESERVATION_ADDRESS);
        struct MmuPage* pt = physicalTable(pd->mp_entries[(RESERVATION_ADDRESS >> 21) & 511]);
        reservation_slot = &pt->mp_entries[(RESERVATION_ADDRESS >> 12) & 511];
        protectReservation(rootTable(), 39, physical, 0);
        mmuInvalidateTlb();
        reservation_word = physical;
        value = *(volatile uint32_t*)(RESERVATION_ADDRESS + (physical & 4095));
        __atomic_store_n(&reservation_valid, 1, __ATOMIC_RELEASE);
    }
    unlockReservation(flags);
    return value;
}

void mmuClearReservation(void)
{
    uintptr_t flags = lockReservation();
    clearReservation();
    unlockReservation(flags);
}

int mmuStoreConditional(uintptr_t address, uint32_t value)
{
    uintptr_t flags = lockReservation();
    int success = reservation_valid && reservationPhysical(address) == reservation_word;
    if (success) {
        __atomic_store_n((uint32_t*)(RESERVATION_ADDRESS + (reservation_word & 4095)), value, __ATOMIC_RELEASE);
    }
    clearReservation();
    unlockReservation(flags);
    return success;
}

int mmuReservationFault(uintptr_t address, int write)
{
    uintptr_t flags = lockReservation();
    if (write && reservation_valid) {
        uintptr_t physical = reservationPhysical(address);
        if ((physical >> 12) == (reservation_word >> 12)) { clearReservation(); }
    }
    // Another CPU may already have cleared protection before this fault took
    // the lock. Retry only if the original mapping is now writable.
    int retry = mmuAccessibleSize(address, 1, write) == 1;
    unlockReservation(flags);
    return retry;
}

// Work on the copied tables through the physical window. Tables from the
// separate MMU pool stay in place; their references to copied tables move too.
static void relocateTable(struct MmuPage* table, unsigned shift, uintptr_t base,
    uintptr_t from, uintptr_t to)
{
    const uintptr_t kernel_base = UINT64_C(0xffffff8000000000);
    const uintptr_t kernel_size = (uintptr_t)KERNEL_SYS_PAGES << 21;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t entry = table->mp_entries[i];
        if (!(entry & (X86_PAGE_PRESENT | X86_PAGE_MAPPED))) { continue; }
        uintptr_t address = base | ((uintptr_t)i << shift);
        if (shift == 39 && i >= 256) { address |= UINT64_C(0xffff000000000000); }
        if (shift == 12 || ((shift == 30 || shift == 21) && (entry & X86_PAGE_LARGE))) {
            // Only the kernel mapping moves. Guest RAM, JIT aliases and the
            // physical window retain their physical addresses and attributes.
            if (address >= kernel_base && address - kernel_base < kernel_size) {
                table->mp_entries[i] = entry + (to - from);
            }
        } else {
            uintptr_t physical = entry & X86_PAGE_ADDRESS;
            if (physical >= from && physical - from < kernel_size) {
                entry += to - from;
                table->mp_entries[i] = entry;
            }
            relocateTable(physicalTable(entry), shift - 9, address, from, to);
        }
    }
}

uintptr_t mmuRelocateTables(uintptr_t from, uintptr_t to)
{
    uintptr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    cr3 += to - from;
    relocateTable(physicalTable(cr3), 39, 0, from, to);
    return cr3;
}

void mmu_init(void)
{
    // Finish the physical window before touching the reserved page pool: the
    // original allocator may place that pool above 4 GiB. Kernel and physical
    // mappings need independent directories for subsequent kernel relocation.
    for (unsigned gigabyte = 0; gigabyte < (X86_PHYS_WINDOW_SIZE >> 30); ++gigabyte) {
        struct MmuPage* page = &mmu_physical_L2[gigabyte];
        for (unsigned i = 0; i < 512; ++i) {
            page->mp_entries[i] = ((uint64_t)gigabyte << 30) | ((uint64_t)i << 21) |
                X86_PAGE_PRESENT | X86_PAGE_WRITE | X86_PAGE_LARGE | X86_PAGE_GLOBAL;
        }
        mmu_kernel_L1.mp_entries[64 + gigabyte] = mmu_virt2phys((uintptr_t)page) |
            X86_PAGE_PRESENT | X86_PAGE_WRITE;
    }
    mmuInvalidateTlb();
    const char* error = pcCheckMemory();
    if (error) {
        setup_serial();
        kprintf("[MMU] %s\n", error);
        for (;;) {
            cpu_wait();
        }
    }
    uintptr_t mmu_ploc = mmuReserveMemory();
    mmu_pool = mmu_ploc;
    for (unsigned i = 0; i < 4; ++i) {
        mmu_user_L1.mp_entries[i] = 0;
    }
    mmu_ploc += X86_PHYS_VIRT_OFFSET;
    for (unsigned i = 0; i < 512; ++i) {
        freePage((struct MmuPage*)(mmu_ploc + i * sizeof(struct MmuPage)));
    }
    mmuInvalidateTlb();
}

void mmu_map(uintptr_t phys, uintptr_t virt, uintptr_t length, uint32_t attr_low, uint32_t attr_high)
{
    uintptr_t flags = lockReservation();
    discardReservationMappings();
    // Keep the original alignment, page-size selection and trailing-byte policy.
    while ((virt & 0x1fffff) && length >= 4096) {
        put4kPage(phys, virt, attr_low, attr_high);
        phys += 4096;
        virt += 4096;
        length -= 4096;
    }
    if (!(phys & 0x1fffff)) {
        while (length >= 2 * 1024 * 1024) {
            put2mPage(phys, virt, attr_low, attr_high);
            phys += 2 * 1024 * 1024;
            virt += 2 * 1024 * 1024;
            length -= 2 * 1024 * 1024;
        }
    }
    while (length >= 4096) {
        put4kPage(phys, virt, attr_low, attr_high);
        phys += 4096;
        virt += 4096;
        length -= 4096;
    }
    mmuInvalidateTlb();
    unlockReservation(flags);
}
