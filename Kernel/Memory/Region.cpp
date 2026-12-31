/*
 * Copyright (c) 2018-2022, Andreas Kling <kling@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/StringView.h>
#include <Kernel/Arch/PageDirectory.h>
#include <Kernel/Arch/PageFault.h>
#include <Kernel/Debug.h>
#include <Kernel/FileSystem/Inode.h>
#include <Kernel/Interrupts/InterruptDisabler.h>
#include <Kernel/Library/Panic.h>
#include <Kernel/Memory/AnonymousVMObject.h>
#include <Kernel/Memory/MMIOVMObject.h>
#include <Kernel/Memory/MemoryManager.h>
#include <Kernel/Memory/Region.h>
#include <Kernel/Memory/SharedInodeVMObject.h>
#include <Kernel/Tasks/Process.h>
#include <Kernel/Tasks/Scheduler.h>
#include <Kernel/Tasks/Thread.h>

namespace Kernel::Memory {

Region::Region()
    : m_range(VirtualRange({}, 0))
{
}

Region::Region(NonnullLockRefPtr<VMObject> vmobject, size_t offset_in_vmobject, OwnPtr<KString> name, Region::Access access, MemoryType memory_type, bool shared)
    : m_range(VirtualRange({}, 0))
    , m_offset_in_vmobject(offset_in_vmobject)
    , m_vmobject(move(vmobject))
    , m_name(move(name))
    , m_access(access)
    , m_shared(shared)
    , m_memory_type(memory_type)
{
    update_shadow_permission_bits(access);
    m_vmobject->add_region(*this);
}

Region::Region(VirtualRange const& range, NonnullLockRefPtr<VMObject> vmobject, size_t offset_in_vmobject, OwnPtr<KString> name, Region::Access access, MemoryType memory_type, bool shared)
    : m_range(range)
    , m_offset_in_vmobject(offset_in_vmobject)
    , m_vmobject(move(vmobject))
    , m_name(move(name))
    , m_access(access)
    , m_shared(shared)
    , m_memory_type(memory_type)
{
    VERIFY(m_range.base().is_page_aligned());
    VERIFY(m_range.size());
    VERIFY((m_range.size() % PAGE_SIZE) == 0);

    update_shadow_permission_bits(access);
    m_vmobject->add_region(*this);
}

bool Region::may_have_dirtied_inode_pages() const
{
    // The region might have been writable earlier, if the file was opened for writing.
    return vmobject().is_shared_inode() && (is_writable() || mmapped_from_writable());
}

void Region::destroy(NonnullOwnPtr<Region> region)
{
    VERIFY(!Processor::in_critical());

    NonnullLockRefPtr<VMObject> vmobject = region->vmobject();
    bool needs_writeback = region->may_have_dirtied_inode_pages();
    delete region.leak_ptr();
    if (needs_writeback)
        (void)static_cast<SharedInodeVMObject&>(*vmobject).sync_before_destroying();
}

Region::~Region()
{
    m_vmobject->remove_region(*this);

    if (m_page_directory) {
        SpinlockLocker pd_locker(m_page_directory->get_lock());
        // NOTE: Even if the region isn't accessible (PROT_NONE), it may have page tables from when it was.
        unmap_with_locks_held(ShouldFlushTLB::Yes, pd_locker);
        VERIFY(!m_page_directory);
    }

    if (is_kernel())
        MM.unregister_kernel_region(*this);

    // Extend the lifetime of the region if there are any page faults in progress for this region's pages.
    // Both the removal of regions from the region trees and the fetching of the regions from the tree
    // during the start of page fault handling are serialized under the address space spinlock. This means
    // that once the region is removed no more page faults on this region can start, so this counter will
    // eventually reach 0. And similarly since we can only reach the region destructor once the region was
    // removed from the appropriate region tree, it is guaranteed that any page faults that are still being
    // handled have already increased this counter, and will be allowed to finish before deallocation.
    while (m_in_progress_page_faults)
        Processor::wait_check();
}

ErrorOr<NonnullOwnPtr<Region>> Region::create_unbacked()
{
    return adopt_nonnull_own_or_enomem(new (nothrow) Region);
}

ErrorOr<NonnullOwnPtr<Region>> Region::create_unplaced(NonnullLockRefPtr<VMObject> vmobject, size_t offset_in_vmobject, OwnPtr<KString> name, Region::Access access, MemoryType memory_type, bool shared)
{
    return adopt_nonnull_own_or_enomem(new (nothrow) Region(move(vmobject), offset_in_vmobject, move(name), access, memory_type, shared));
}

ErrorOr<NonnullOwnPtr<Region>> Region::try_clone(ClonedVMObjects& cloned_vmobjects)
{
    VERIFY(Process::has_current());

    if (m_shared) {
        VERIFY(!m_stack);
        if (vmobject().is_inode())
            VERIFY(vmobject().is_shared_inode());

        // Create a new region backed by the same VMObject.

        OwnPtr<KString> region_name;
        if (m_name)
            region_name = TRY(m_name->try_clone());

        auto region = TRY(Region::try_create_user_accessible(
            m_range, vmobject(), m_offset_in_vmobject, move(region_name), access(), m_memory_type, m_shared));
        region->set_mmap(m_mmap, m_mmapped_from_readable, m_mmapped_from_writable);
        region->set_shared(m_shared);
        region->set_syscall_region(is_syscall_region());
        return region;
    }

    if (vmobject().is_inode())
        VERIFY(vmobject().is_private_inode());

    LockRefPtr<VMObject> vmobject_clone;
    if (auto it = cloned_vmobjects.find(&vmobject()); it != cloned_vmobjects.end()) {
        vmobject_clone = it->value;
    } else {
        vmobject_clone = TRY(vmobject().try_clone());
        TRY(cloned_vmobjects.try_set(&vmobject(), vmobject_clone));
    }

    // Set up a COW region. The parent (this) region becomes COW as well!
    // NOTE: AnonymousVMObject::try_clone() already remaps its regions.
    if (is_writable() && !vmobject().is_anonymous())
        remap();

    OwnPtr<KString> clone_region_name;
    if (m_name)
        clone_region_name = TRY(m_name->try_clone());

    auto clone_region = TRY(Region::try_create_user_accessible(
        m_range, vmobject_clone.release_nonnull(), m_offset_in_vmobject, move(clone_region_name), access(), m_memory_type, m_shared));

    if (m_stack) {
        VERIFY(vmobject().is_anonymous());
        clone_region->set_stack(true);
    }
    clone_region->set_syscall_region(is_syscall_region());
    clone_region->set_mmap(m_mmap, m_mmapped_from_readable, m_mmapped_from_writable);
    return clone_region;
}

void Region::set_vmobject(NonnullLockRefPtr<VMObject>&& obj)
{
    if (m_vmobject.ptr() == obj.ptr())
        return;
    m_vmobject->remove_region(*this);
    m_vmobject = move(obj);
    m_vmobject->add_region(*this);
}

size_t Region::cow_pages() const
{
    if (!vmobject().is_anonymous())
        return 0;
    return static_cast<AnonymousVMObject const&>(vmobject()).cow_pages();
}

size_t Region::amount_dirty() const
{
    if (!vmobject().is_inode())
        return amount_resident();
    return static_cast<InodeVMObject const&>(vmobject()).amount_dirty();
}

size_t Region::amount_resident() const
{
    size_t bytes = 0;
    for (size_t i = 0; i < page_count(); ++i) {
        auto page = physical_page(i);
        if (page && !page->is_shared_zero_page() && !page->is_lazy_committed_page())
            bytes += PAGE_SIZE;
    }
    return bytes;
}

size_t Region::amount_shared() const
{
    size_t bytes = 0;
    for (size_t i = 0; i < page_count(); ++i) {
        auto page = physical_page(i);
        if (page && page->ref_count() > 1 && !page->is_shared_zero_page() && !page->is_lazy_committed_page())
            bytes += PAGE_SIZE;
    }
    return bytes;
}

ErrorOr<NonnullOwnPtr<Region>> Region::try_create_user_accessible(VirtualRange const& range, NonnullLockRefPtr<VMObject> vmobject, size_t offset_in_vmobject, OwnPtr<KString> name, Region::Access access, MemoryType memory_type, bool shared)
{
    return adopt_nonnull_own_or_enomem(new (nothrow) Region(range, move(vmobject), offset_in_vmobject, move(name), access, memory_type, shared));
}

bool Region::should_cow(size_t page_index) const
{
    if (!vmobject().is_anonymous())
        return false;
    return static_cast<AnonymousVMObject const&>(vmobject()).should_cow(first_page_index() + page_index, m_shared);
}

bool Region::should_dirty_on_write(size_t page_index, ShouldLockVMObject should_lock_vmobject) const
{
    if (!vmobject().is_inode())
        return false;

    auto is_not_dirty = [&](size_t page_index) -> bool {
        VERIFY(vmobject().m_lock.is_locked());
        return !static_cast<InodeVMObject const&>(vmobject()).is_page_dirty(first_page_index() + page_index);
    };

    if (should_lock_vmobject == ShouldLockVMObject::Yes) {
        SpinlockLocker locker(vmobject().m_lock);
        return is_not_dirty(page_index);
    }

    return is_not_dirty(page_index);
}

void Region::flush_instruction_cache_if_needed(size_t page_index, PhysicalRAMPage& page, ShouldLockVMObject should_lock_vmobject)
{
    // Some architectures require an explicit synchronization operation after writing to memory that will be executed.
    // This is required even if no instructions were previously fetched from that (physical) memory location,
    // because some systems have an I-cache that is not coherent with the D-cache,
    // resulting in the I-cache being filled with old values if the contents of the D-cache aren't written back yet.
    // The page can also have been filled or modified through a mapping that isn't executable.
    if (page.is_instruction_cache_coherent())
        return;

    // A dirty page can still be modified through another mapping, so we have to do this again the next time it's mapped.
    page.set_instruction_cache_coherent(should_dirty_on_write(page_index, should_lock_vmobject));

    InterruptDisabler disabler;
    auto* ptr = MM.quickmap_page(page);
    Processor::flush_instruction_cache(VirtualAddress { ptr }, PAGE_SIZE);
    MM.unquickmap_page();
}

static bool tlbs_may_need_flush(PageTableEntry const& old_entry, PageTableEntry const& new_entry)
{
#if ARCH(X86_64)
    // Flushing the whole TLB doesn't flush global pages, so regions can't use them.
    VERIFY(!old_entry.is_global() && !new_entry.is_global());

    // x86 processors never cache entries that are not present, and notice changes to them without a flush.
    return old_entry.is_present() && old_entry != new_entry;
#else
    // Other architectures can also need the flush, or the barriers in it, to notice new entries.
    (void)old_entry;
    (void)new_entry;
    return true;
#endif
}

static bool is_unused_page(PhysicalRAMPage const& page)
{
    return page.is_shared_zero_page() || page.is_lazy_committed_page();
}

void Region::flush_stale_pages(StalePages const& stale_pages)
{
    if (stale_pages.first < stale_pages.end)
        MemoryManager::flush_tlb(m_page_directory, vaddr_from_page_index(stale_pages.first), stale_pages.end - stale_pages.first);
}

bool Region::map_individual_page_impl(size_t page_index, RefPtr<PhysicalRAMPage> page, ShouldLockVMObject should_lock_vmobject, bool readable, bool writeable, StalePages& stale_pages)
{
    if (!page)
        return map_individual_page_impl(page_index, {}, false, false, should_lock_vmobject, stale_pages);
    // Don't map user pages that haven't been used yet, handle_fault() does that when they are read. Most of them are written to first,
    // and replacing a page that isn't mapped doesn't take flushing the TLBs of all processors.
    // NOTE: This still allocates the page table, so that running out of memory is usually noticed now. It's not a guarantee, since
    //       unmapping a neighboring region releases the page table if nothing in it is mapped.
    if (is_user() && is_unused_page(*page))
        return map_individual_page_impl(page_index, {}, false, false, should_lock_vmobject, stale_pages);
    if (is_executable() && vmobject().is_inode())
        flush_instruction_cache_if_needed(page_index, *page, should_lock_vmobject);
    return map_individual_page_impl(page_index, page->paddr(), readable, writeable && !page->is_shared_zero_page() && !page->is_lazy_committed_page(), should_lock_vmobject, stale_pages);
}

bool Region::map_individual_page_impl(size_t page_index, PhysicalAddress paddr, StalePages& stale_pages)
{
    return map_individual_page_impl(page_index, paddr, is_readable(), is_writable(), ShouldLockVMObject::Yes, stale_pages);
}

bool Region::map_individual_page_impl(size_t page_index, PhysicalAddress paddr, bool readable, bool writable, ShouldLockVMObject should_lock_vmobject, StalePages& stale_pages)
{
    VERIFY(m_page_directory->get_lock().is_locked_by_current_processor());

    auto page_vaddr = vaddr_from_page_index(page_index);

    bool user_allowed = page_vaddr.get() >= USER_RANGE_BASE && is_user_address(page_vaddr);
    if (is_mmap() && !user_allowed) {
        PANIC("About to map mmap'ed page at a kernel address");
    }

    auto update_entry = [&](PageTableEntry& entry, PageTableEntry const& new_entry) {
        if (tlbs_may_need_flush(entry, new_entry))
            stale_pages.add(page_index);
        entry = new_entry;
    };

    if (!readable && !writable && !is_readable() && !is_writable()) {
        // Nothing in this region is accessible, so there is no need to allocate page tables for it.
        if (auto* pte = MM.pte(*m_page_directory, page_vaddr))
            update_entry(*pte, {});
        return true;
    }

    auto* pte = MM.ensure_pte(*m_page_directory, page_vaddr);
    if (!pte)
        return false;

    if (!readable && !writable) {
        update_entry(*pte, {});
        return true;
    }

    bool is_writable = writable && !(should_cow(page_index) || should_dirty_on_write(page_index, should_lock_vmobject));

    // Other processors can use the entry at any time, so don't let them see one that is only partly changed.
    auto new_entry = *pte;
    new_entry.set_memory_type(m_memory_type);
    new_entry.set_physical_page_base(paddr.get());
    new_entry.set_present(true);
    new_entry.set_writable(is_writable);
    if (Processor::current().has_nx())
        new_entry.set_execute_disabled(!is_executable());
    new_entry.set_user_allowed(user_allowed);
    update_entry(*pte, new_entry);

    return true;
}

bool Region::map_individual_page_impl(size_t page_index, ShouldLockVMObject should_lock_vmobject, bool readable, bool writeable, StalePages& stale_pages)
{
    RefPtr<PhysicalRAMPage> page = nullptr;
    if (should_lock_vmobject == ShouldLockVMObject::Yes)
        page = physical_page(page_index);
    else
        page = physical_page_locked(page_index);
    return map_individual_page_impl(page_index, page, should_lock_vmobject, readable, writeable, stale_pages);
}

bool Region::remap_vmobject_page(size_t page_index, NonnullRefPtr<PhysicalRAMPage> physical_page, ShouldLockVMObject should_lock_vmobject)
{
    // The VMObject may be used by other address spaces, which don't prevent this region from being mapped or unmapped right now.
    // If it's not mapped yet, map() will take the current state of the VMObject into account.
    auto page_directory = m_page_directory;
    if (!page_directory)
        return true;
    SpinlockLocker page_lock(page_directory->get_lock());
    if (!m_page_directory)
        return true;

    // NOTE: `page_index` is a VMObject page index, so first we convert it to a Region page index.
    // The region doesn't have to include all of the VMObject, for example after changing the protection of a part of it.
    if (!translate_vmobject_page(page_index))
        return true;

    StalePages stale_pages;
    bool success = map_individual_page_impl(page_index, physical_page, should_lock_vmobject, is_readable(), is_writable(), stale_pages);
    flush_stale_pages(stale_pages);
    return success;
}

void Region::unmap(ShouldFlushTLB should_flush_tlb)
{
    if (!m_page_directory)
        return;
    SpinlockLocker pd_locker(m_page_directory->get_lock());
    unmap_with_locks_held(should_flush_tlb, pd_locker);
}

void Region::unmap_with_locks_held(ShouldFlushTLB should_flush_tlb, SpinlockLocker<RecursiveSpinlock<LockRank::None>>&)
{
    if (!m_page_directory)
        return;
    // Other processors can still walk a page table after it has been removed from the page directory, since they may have cached
    // the page directory entry. So we can only release the page tables once the TLBs are flushed.
    Array<RefPtr<PhysicalRAMPage>, 32> released_page_tables;
    size_t released_page_table_count = 0;
    StalePages stale_pages;
    auto flush_and_release_page_tables = [&] {
        if (should_flush_tlb == ShouldFlushTLB::Yes)
            flush_stale_pages(stale_pages);
        stale_pages = {};
        for (auto& page_table : released_page_tables)
            page_table = nullptr;
        released_page_table_count = 0;
    };

    size_t count = page_count();
    for (size_t page_index = 0; page_index < count;) {
        auto page_vaddr = vaddr_from_page_index(page_index);
        size_t next_page_index = min(count, page_index + 512 - (page_vaddr.get() / PAGE_SIZE) % 512);
        // Nothing has been mapped here if there is no page table.
        if (auto* entries = MM.pte(*m_page_directory, page_vaddr)) {
            for (size_t i = page_index; i < next_page_index; ++i) {
                auto& entry = entries[i - page_index];
                if (entry.is_null())
                    continue;
                entry.clear();
                stale_pages.add(i);
            }
            if (auto page_table = MM.release_pte(*m_page_directory, page_vaddr, MemoryManager::IsLastPTERelease::Yes)) {
                // Flushing any page also flushes the cached page directory entries.
                stale_pages.add(page_index);
                released_page_tables[released_page_table_count++] = move(page_table);
                if (released_page_table_count == released_page_tables.size())
                    flush_and_release_page_tables();
            }
        }
        page_index = next_page_index;
    }
    flush_and_release_page_tables();
    m_page_directory = nullptr;
}

void Region::set_page_directory(PageDirectory& page_directory)
{
    VERIFY(!m_page_directory || m_page_directory == &page_directory);
    m_page_directory = page_directory;
}

ErrorOr<void> Region::map_impl(PageDirectory& page_directory, ShouldLockVMObject should_lock_vmobject, ShouldFlushTLB should_flush_tlb, bool readable, bool writeable)
{
    // Page fault handlers and VMObject::remap_regions() lock the VMObject before the page directory. We need to use the same
    // order, or two processors could wait for each other forever. This also keeps the VMObject unchanged while we are mapping it.
    if (should_lock_vmobject == ShouldLockVMObject::Yes) {
        SpinlockLocker vmobject_lock(vmobject().m_lock);
        return map_impl(page_directory, ShouldLockVMObject::No, should_flush_tlb, readable, writeable);
    }

    VERIFY(vmobject().m_lock.is_locked());
    SpinlockLocker page_lock(page_directory.get_lock());

    // FIXME: Find a better place for this sanity check(?)
    if (is_user() && !is_shared()) {
        VERIFY(!vmobject().is_shared_inode());
    }

    set_page_directory(page_directory);
    constexpr size_t page_table_coverage = 512 * PAGE_SIZE;
    bool out_of_memory = false;
    StalePages stale_pages;
    size_t page_index = 0;
    while (page_index < page_count()) {
        if (map_individual_page_impl(page_index, should_lock_vmobject, readable, writeable, stale_pages)) {
            ++page_index;
            continue;
        }
        // We couldn't allocate a page table. Still map everything else, so that the callers which can't undo what they did leave the
        // region in a state that handle_fault() can deal with.
        out_of_memory = true;
        auto next_page_table = vaddr_from_page_index(page_index).get() / page_table_coverage * page_table_coverage + page_table_coverage;
        page_index = (next_page_table - vaddr().get()) / PAGE_SIZE;
    }
    if (should_flush_tlb == ShouldFlushTLB::Yes)
        flush_stale_pages(stale_pages);
    if (out_of_memory)
        return ENOMEM;
    return {};
}

ErrorOr<void> Region::map(PageDirectory& page_directory, ShouldFlushTLB should_flush_tlb)
{
    // Flushing the data cache requires this region to be in the current address space,
    // or in the always mapped kernel address space.
    VERIFY(&page_directory == Memory::PageDirectory::find_current() || &page_directory == &MM.kernel_page_directory());

    if (!m_page_directory && !is_readable() && !is_writable()) {
        // There is nothing to map, so don't allocate any page tables. We do still need to attach the region to the page directory though.
        SpinlockLocker page_lock(page_directory.get_lock());
        set_page_directory(page_directory);
        return {};
    }

    MM.prepare_for_allocating_page_tables(page_count() / 512 + 2);

    // NOTE: The !Processor::current().has_self_snooping() check assumes that either all or none of
    //       the processors in an SMP system support self-snooping, since a context switch can happen
    //       after that check.
    if (m_memory_type != MemoryType::Normal && !Processor::current().has_self_snooping()) {
        // The physical pages used by this region could have previously been used by a cacheable region,
        // so some cache lines might still contain data for this region.
        // Because non-cacheable accesses bypass the data cache, those lines could later be written back
        // after the underlying physical memory has changed.
        // Since we don't track whether physical pages were previously mapped as cacheable,
        // always flush the data cache to remove any stale entries for this region.
        // If the processor supports self-snooping, the processor will snoop its own cache and handle
        // such memory type conflicts transparently.

        if (!is_writable()) {
            // Temporarily map it as writable, so we can flush the data cache.
            // In this case, we always need to flush the TLB to change the permissions,
            // both when making the mapping writable and when reverting to the original permissions.

            TRY(map_impl(page_directory, ShouldLockVMObject::Yes, ShouldFlushTLB::Yes, true, true));
            Processor::flush_data_cache(vaddr(), PAGE_SIZE * page_count());

            TRY(map_impl(page_directory, ShouldLockVMObject::Yes, ShouldFlushTLB::Yes, is_readable(), is_writable()));
        } else {
            TRY(map_impl(page_directory, ShouldLockVMObject::Yes, should_flush_tlb, is_readable(), is_writable()));
            Processor::flush_data_cache(vaddr(), PAGE_SIZE * page_count());
        }
        return {};
    }

    return map_impl(page_directory, ShouldLockVMObject::Yes, should_flush_tlb, is_readable(), is_writable());
}

ErrorOr<void> Region::map(PageDirectory& page_directory, PhysicalAddress paddr, ShouldFlushTLB should_flush_tlb)
{
    SpinlockLocker page_lock(page_directory.get_lock());
    set_page_directory(page_directory);
    StalePages stale_pages;
    size_t page_index = 0;
    while (page_index < page_count()) {
        if (!map_individual_page_impl(page_index, paddr, stale_pages))
            break;
        ++page_index;
        paddr = paddr.offset(PAGE_SIZE);
    }
    if (should_flush_tlb == ShouldFlushTLB::Yes)
        flush_stale_pages(stale_pages);
    if (page_index == page_count())
        return {};
    return ENOMEM;
}

void Region::remap_impl(ShouldLockVMObject should_lock_vmobject)
{
    // The VMObject has to be locked before the page directory, see map_impl().
    if (should_lock_vmobject == ShouldLockVMObject::Yes) {
        SpinlockLocker vmobject_lock(vmobject().m_lock);
        return remap_impl(ShouldLockVMObject::No);
    }

    // See remap_vmobject_page().
    auto page_directory = m_page_directory;
    if (!page_directory)
        return;
    SpinlockLocker page_lock(page_directory->get_lock());
    if (!m_page_directory)
        return;

    if (m_vmobject->is_mmio()) {
        if (map(*page_directory, static_cast<MMIOVMObject const&>(*m_vmobject).base_address()).is_error())
            TODO();
        return;
    }

    if (map_impl(*page_directory, should_lock_vmobject, ShouldFlushTLB::Yes, is_readable(), is_writable()).is_error()) {
        // There are no page tables for some of the pages. handle_fault() tries to allocate them again when they are accessed.
        dbgln("MM: Not enough memory to remap all of the region at {}", vaddr());
    }
}

void Region::release_empty_page_tables(size_t end_page)
{
    VERIFY(m_page_directory->get_lock().is_locked_by_current_processor());
    // See unmap_with_locks_held() for why this needs to flush the TLBs first.
    Array<RefPtr<PhysicalRAMPage>, 32> released_page_tables;
    size_t released_page_table_count = 0;
    size_t first_unflushed_page = 0;
    auto flush_and_release_page_tables = [&](size_t end) {
        if (released_page_table_count == 0)
            return;
        MemoryManager::flush_tlb(m_page_directory, vaddr_from_page_index(first_unflushed_page), end - first_unflushed_page);
        for (auto& page_table : released_page_tables)
            page_table = nullptr;
        released_page_table_count = 0;
        first_unflushed_page = end;
    };

    for (size_t page_index = 0; page_index < end_page;) {
        auto page_vaddr = vaddr_from_page_index(page_index);
        size_t next_page_index = min(end_page, page_index + 512 - (page_vaddr.get() / PAGE_SIZE) % 512);
        // This doesn't release page tables that are in use.
        if (auto* pte = MM.pte(*m_page_directory, page_vaddr); pte && pte->is_null()) {
            if (auto page_table = MM.release_pte(*m_page_directory, page_vaddr, MemoryManager::IsLastPTERelease::Yes)) {
                released_page_tables[released_page_table_count++] = move(page_table);
                if (released_page_table_count == released_page_tables.size())
                    flush_and_release_page_tables(next_page_index);
            }
        }
        page_index = next_page_index;
    }
    flush_and_release_page_tables(end_page);
}

ErrorOr<void> Region::change_access(Access access)
{
    // The page tables may not exist yet if the region wasn't accessible. Allocate them before changing anything, since we wouldn't
    // be able to go back otherwise.
    // NOTE: They can't go away again before we use them, since that takes unmapping something in the same address space.
    if (m_page_directory && has_any_flag(access, Access::ReadWrite)) {
        MM.prepare_for_allocating_page_tables(page_count() / 512 + 2);

        SpinlockLocker page_lock(m_page_directory->get_lock());
        for (size_t page_index = 0; page_index < page_count(); ++page_index) {
            auto page_vaddr = vaddr_from_page_index(page_index);
            if (page_index != 0 && (page_vaddr.get() / PAGE_SIZE) % 512 != 0)
                continue;
            if (!MM.ensure_pte(*m_page_directory, page_vaddr)) {
                release_empty_page_tables(page_index);
                return ENOMEM;
            }
        }
    }

    set_readable(has_flag(access, Access::Read));
    set_writable(has_flag(access, Access::Write));
    set_executable(has_flag(access, Access::Execute));
    remap();
    return {};
}

void Region::remap_with_locked_vmobject()
{
    remap_impl(ShouldLockVMObject::No);
}

void Region::remap()
{
    remap_impl(ShouldLockVMObject::Yes);
}

void Region::clear_to_zero()
{
    VERIFY(vmobject().is_anonymous());
    SpinlockLocker locker(vmobject().m_lock);
    for (auto i = 0u; i < page_count(); ++i) {
        auto& page = physical_page_slot(i);
        VERIFY(page);
        if (page->is_shared_zero_page())
            continue;
        page = MM.shared_zero_page();
    }
}

PageFaultResponse Region::handle_fault(PageFault const& fault)
{
    auto page_index_in_region = page_index_from_address(fault.vaddr());

    if (fault.is_user() && !is_user()) {
        dbgln("User-mode page fault in non-user Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
        return PageFaultResponse::ShouldCrash;
    }

    if (fault.is_kernel() && is_user() && !fault.was_smap_disabled()) {
        dbgln("Kernel-mode page fault in user Region({})[{}] at {} (with SMAP enabled)", this, page_index_in_region, fault.vaddr());
        return PageFaultResponse::ShouldCrash;
    }

    // This check needs to be before the is_read() check, since both is_instruction_fetch() and is_read() is true for instruction fetch page faults.
    if (fault.is_instruction_fetch() && !is_executable()) {
        dbgln("Instruction fetch page fault in non-executable Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
        return PageFaultResponse::ShouldCrash;
    }

    if (fault.is_read() && !is_readable()) {
        dbgln("Read page fault in non-readable Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
        return PageFaultResponse::ShouldCrash;
    }

    if (fault.is_write() && !is_writable()) {
        dbgln("Write page fault in non-writable Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
        return PageFaultResponse::ShouldCrash;
    }

    if (fault.is_write()) {
        auto phys_page = physical_page(page_index_in_region);
        if (phys_page && (phys_page->is_shared_zero_page() || phys_page->is_lazy_committed_page())) {
            dbgln_if(PAGE_FAULT_DEBUG, "Zero page fault in Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
            return handle_zero_fault(page_index_in_region, *phys_page);
        }

        if (should_cow(page_index_in_region)) {
            dbgln_if(PAGE_FAULT_DEBUG, "CoW page fault in Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
            return handle_cow_fault(page_index_in_region);
        }

        if (vmobject().is_inode()) {
            dbgln_if(PAGE_FAULT_DEBUG, "Inode write page fault in Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
            return handle_inode_write_fault(page_index_in_region);
        }
    }

    if (fault.is_read() && vmobject().is_inode()) {
        dbgln_if(PAGE_FAULT_DEBUG, "Inode read page fault in Region({})[{}] at {}", this, page_index_in_region, fault.vaddr());
        return handle_inode_fault(page_index_in_region);
    }

    // None of the previous checks could find a reason for this page fault, this can mean two things:
    // a) Another thread already handled a page fault for this page before we could do so.
    //    In this case, we can simply return and execution should continue normally.
    // b) A bug (maybe we forgot a check here, the page tables are desynced from our state, or something else).

    // To be completely sure that this isn't a bug, look in the page table entry associated with the fault
    // address. If an address translation with this PTE would succeed, then this is case a).
    // Otherwise this is case b) and we should panic :^(.

    {
        // The page can become copy-on-write (again) at any time if another thread calls fork(). And if another thread is still
        // handling a fault for this page, it might not have updated the page table yet. Both happens with the VMObject locked.
        SpinlockLocker vmobject_locker(vmobject().m_lock);
        if (fault.is_write() && should_cow(page_index_in_region)) {
            // The next page fault takes care of it.
            return PageFaultResponse::Continue;
        }

        SpinlockLocker locker(m_page_directory->get_lock());
        auto* page_table_entry = MM.pte(*m_page_directory, fault.vaddr());

        if (page_table_entry == nullptr || !page_table_entry->is_present()) {
            // Pages that haven't been used yet are only mapped when they are read, see map_individual_page_impl().
            if (auto page = physical_page_locked(page_index_in_region); page && is_user() && is_unused_page(*page)) {
                StalePages stale_pages;
                bool success = map_individual_page_impl(page_index_in_region, page->paddr(), is_readable(), false, ShouldLockVMObject::No, stale_pages);
                flush_stale_pages(stale_pages);
                if (success)
                    return PageFaultResponse::Continue;
                dmesgln("MM: Unable to allocate a page table to handle a page fault");
                return PageFaultResponse::OutOfMemory;
            }
        }

        if (page_table_entry == nullptr) {
            // There was not enough memory for this page table when the region was mapped, so try again.
            if (auto page = physical_page_locked(page_index_in_region)) {
                if (remap_vmobject_page(translate_to_vmobject_page(page_index_in_region), page.release_nonnull(), ShouldLockVMObject::No))
                    return PageFaultResponse::Continue;
                dmesgln("MM: Unable to allocate a page table to handle a page fault");
                return PageFaultResponse::OutOfMemory;
            }
        }

        auto error = [&fault, page_table_entry](StringView message) {
            dbgln("BUG! Unhandled page fault at {}: {}", fault.vaddr(), message);

            if (page_table_entry) {
                dbgln("Associated page table entry:");
                dbgln("     - Physical address: {:p}", page_table_entry->physical_page_base());
                dbgln("     - Points to lazy committed page? {}", page_table_entry->physical_page_base() == MM.lazy_committed_page().paddr().get());
                dbgln("     - Points to shared zero page? {}", page_table_entry->physical_page_base() == MM.shared_zero_page().paddr().get());
            }

            PANIC("Unhandled page fault");
        };

        if (page_table_entry == nullptr)
            error("Page table not present"sv);

        if (!page_table_entry->is_present())
            error("Page table entry not present"sv);

        if (!page_table_entry->is_writable() && fault.is_write())
            error("Page table entry not writable"sv);

        if (page_table_entry->is_execute_disabled() && fault.is_instruction_fetch())
            error("Page table entry not executable"sv);

        if (!page_table_entry->is_user_allowed() && fault.is_user())
            error("Page table entry not user-accessible"sv);

        if (page_table_entry->is_user_allowed() && fault.is_kernel() && !fault.was_smap_disabled())
            error("Page table entry user-accessible and SMAP enabled"sv);
    }

    return PageFaultResponse::Continue;
}

PageFaultResponse Region::handle_zero_fault(size_t page_index_in_region, PhysicalRAMPage& page_in_slot_at_time_of_fault)
{
    VERIFY(vmobject().is_anonymous());

    auto& anonymous_vmobject = static_cast<AnonymousVMObject&>(vmobject());

    SpinlockLocker locker(anonymous_vmobject.m_lock);

    auto& page_slot = physical_page_slot(page_index_in_region);
    auto page_index_in_vmobject = translate_to_vmobject_page(page_index_in_region);

    bool already_handled = !page_slot.is_null() && !page_slot->is_shared_zero_page() && !page_slot->is_lazy_committed_page();

    if (already_handled) {
        if (!remap_vmobject_page(page_index_in_vmobject, *page_slot)) {
            dmesgln("MM: handle_zero_fault was unable to allocate a physical page");
            return PageFaultResponse::OutOfMemory;
        }
        return PageFaultResponse::Continue;
    }

    auto current_thread = Thread::current();
    if (current_thread != nullptr)
        current_thread->did_zero_fault();

    RefPtr<PhysicalRAMPage> new_physical_page;

    if (page_in_slot_at_time_of_fault.is_lazy_committed_page()) {
        new_physical_page = anonymous_vmobject.allocate_committed_page({});
        dbgln_if(PAGE_FAULT_DEBUG, "      >> ALLOCATED COMMITTED {}", new_physical_page->paddr());
    } else {
        auto page_or_error = MM.allocate_physical_page(MemoryManager::ShouldZeroFill::Yes);
        if (page_or_error.is_error()) {
            dmesgln("MM: handle_zero_fault was unable to allocate a physical page");
            return PageFaultResponse::OutOfMemory;
        }
        new_physical_page = page_or_error.release_value();
        dbgln_if(PAGE_FAULT_DEBUG, "      >> ALLOCATED {}", new_physical_page->paddr());
    }

    page_slot = new_physical_page;

    if (m_shared) {
        if (!anonymous_vmobject.remap_regions_one_page(page_index_in_vmobject, *new_physical_page)) {
            dmesgln("MM: handle_zero_fault was unable to allocate a physical page");
            return PageFaultResponse::OutOfMemory;
        }
    } else {
        if (!remap_vmobject_page(page_index_in_vmobject, *new_physical_page)) {
            dmesgln("MM: handle_zero_fault was unable to allocate a physical page");
            return PageFaultResponse::OutOfMemory;
        }
    }
    return PageFaultResponse::Continue;
}

PageFaultResponse Region::handle_cow_fault(size_t page_index_in_region)
{
    auto current_thread = Thread::current();
    if (current_thread)
        current_thread->did_cow_fault();

    if (!vmobject().is_anonymous())
        return PageFaultResponse::ShouldCrash;

    VERIFY(!m_shared);

    auto page_index_in_vmobject = translate_to_vmobject_page(page_index_in_region);

    // FIXME: Find a better way to ensure proper synchronization during copy-on-write fault handling that doesn't
    //        require taking a global lock. This lock currently causes us to never handle COW faults concurrently.
    //        Just taking the VMObject's lock isn't enough since each process that has access to the COW pages
    //        refers to it using a different VMObject (and Region) after a fork(). A fork() clones all regions
    //        and VMObjects for the child process, but keeps reusing the same physical pages inside the cloned VMObject.
    static Spinlock<LockRank::None> s_cow_lock;
    SpinlockLocker cow_locker(s_cow_lock);

    SpinlockLocker vmobject_locker(vmobject().m_lock);

    // Another thread may have handled a fault for this page before we got the lock.
    if (!should_cow(page_index_in_region)) {
        if (!remap_vmobject_page(page_index_in_vmobject, *physical_page_slot(page_index_in_region)))
            return PageFaultResponse::OutOfMemory;
        return PageFaultResponse::Continue;
    }

    // The process we shared the page with can drop it at any time, so keep it alive until no other processor can use it through this region.
    RefPtr<PhysicalRAMPage> replaced_page;
    auto response = reinterpret_cast<AnonymousVMObject&>(vmobject()).handle_cow_fault(page_index_in_vmobject, vaddr().offset(page_index_in_region * PAGE_SIZE), replaced_page);
    if (!remap_vmobject_page(page_index_in_vmobject, *vmobject().physical_pages()[page_index_in_vmobject]))
        return PageFaultResponse::OutOfMemory;
    return response;
}

PageFaultResponse Region::handle_inode_fault(size_t page_index_in_region, bool mark_page_dirty)
{
    VERIFY(vmobject().is_inode());
    VERIFY(!g_scheduler_lock.is_locked_by_current_processor());

    auto& inode_vmobject = static_cast<InodeVMObject&>(vmobject());
    auto page_index_in_vmobject = translate_to_vmobject_page(page_index_in_region);
    auto& physical_page_slot = inode_vmobject.physical_pages()[page_index_in_vmobject];

    {
        // NOTE: The VMObject lock is required when manipulating the VMObject's physical page slot.
        SpinlockLocker locker(inode_vmobject.m_lock);

        if (!physical_page_slot.is_null()) {
            dbgln_if(PAGE_FAULT_DEBUG, "handle_inode_fault: Page faulted in by someone else before reading, remapping.");
            if (mark_page_dirty)
                inode_vmobject.set_page_dirty(page_index_in_vmobject, true);
            if (!remap_vmobject_page(page_index_in_vmobject, *physical_page_slot, ShouldLockVMObject::No))
                return PageFaultResponse::OutOfMemory;
            return PageFaultResponse::Continue;
        }
    }

    dbgln_if(PAGE_FAULT_DEBUG, "Inode fault in {} page index: {}", name(), page_index_in_region);

    auto current_thread = Thread::current();
    if (current_thread)
        current_thread->did_inode_fault();

    u8 page_buffer[PAGE_SIZE];
    auto& inode = inode_vmobject.inode();

    auto buffer = UserOrKernelBuffer::for_kernel_buffer(page_buffer);
    auto result = inode.read_bytes(page_index_in_vmobject * PAGE_SIZE, PAGE_SIZE, buffer, nullptr);

    if (result.is_error()) {
        dmesgln("handle_inode_fault: Error ({}) while reading from inode", result.error());
        return PageFaultResponse::ShouldCrash;
    }

    auto nread = result.value();
    // Note: If we received 0, it means we are at the end of file or after it,
    // which means we should return bus error.
    if (nread == 0)
        return PageFaultResponse::BusError;

    // If we read less than a page, zero out the rest to avoid leaking uninitialized data.
    if (nread < PAGE_SIZE)
        memset(page_buffer + nread, 0, PAGE_SIZE - nread);

    // Allocate a new physical page, and copy the read inode contents into it.
    auto new_physical_page_or_error = MM.allocate_physical_page(MemoryManager::ShouldZeroFill::No);
    if (new_physical_page_or_error.is_error()) {
        dmesgln("MM: handle_inode_fault was unable to allocate a physical page");
        return PageFaultResponse::OutOfMemory;
    }
    auto new_physical_page = new_physical_page_or_error.release_value();
    {
        InterruptDisabler disabler;
        u8* dest_ptr = MM.quickmap_page(*new_physical_page);
        memcpy(dest_ptr, page_buffer, PAGE_SIZE);
        MM.unquickmap_page();
    }

    {
        SpinlockLocker locker(inode_vmobject.m_lock);

        // Someone else can assign a new page before we get here, so check if physical_page_slot is still null.
        if (physical_page_slot.is_null()) {
            physical_page_slot = new_physical_page;
            // Something went wrong if a newly loaded page is already marked dirty
            VERIFY(!inode_vmobject.is_page_dirty(page_index_in_vmobject));
        } else {
            dbgln_if(PAGE_FAULT_DEBUG, "handle_inode_fault: Page faulted in by someone else, remapping.");
        }

        if (mark_page_dirty)
            inode_vmobject.set_page_dirty(page_index_in_vmobject, true);
        if (!remap_vmobject_page(page_index_in_vmobject, *physical_page_slot, ShouldLockVMObject::No))
            return PageFaultResponse::OutOfMemory;
        return PageFaultResponse::Continue;
    }
}

PageFaultResponse Region::handle_inode_write_fault(size_t page_index_in_region)
{
    VERIFY(vmobject().is_inode());
    auto& inode_vmobject = static_cast<InodeVMObject&>(vmobject());
    auto page_index_in_vmobject = translate_to_vmobject_page(page_index_in_region);
    auto& physical_page_slot = inode_vmobject.physical_pages()[page_index_in_vmobject];

    {
        SpinlockLocker locker(inode_vmobject.m_lock);

        if (!physical_page_slot.is_null()) {
            dbgln_if(PAGE_FAULT_DEBUG, "handle_inode_write_fault: Marking page dirty and remapping.");
            inode_vmobject.set_page_dirty(page_index_in_vmobject, true);
            if (!remap_vmobject_page(page_index_in_vmobject, *physical_page_slot, ShouldLockVMObject::No))
                return PageFaultResponse::OutOfMemory;
            return PageFaultResponse::Continue;
        }
    }

    // This page was either not mapped yet or it was purged before we held the lock.
    // Handle this like a page-not-present fault, except we mark the page as dirty when we remap it
    dbgln_if(PAGE_FAULT_DEBUG, "handle_inode_write_fault: Page not present, calling handle_inode_fault to load the page and mark it dirty.");
    return handle_inode_fault(page_index_in_region, true);
}

RefPtr<PhysicalRAMPage> Region::physical_page_locked(size_t index) const
{
    VERIFY(vmobject().m_lock.is_locked());
    VERIFY(index < page_count());
    return vmobject().physical_pages()[first_page_index() + index];
}

RefPtr<PhysicalRAMPage> Region::physical_page(size_t index) const
{
    SpinlockLocker vmobject_locker(vmobject().m_lock);
    return physical_page_locked(index);
}

RefPtr<PhysicalRAMPage>& Region::physical_page_slot(size_t index)
{
    VERIFY(vmobject().m_lock.is_locked());
    VERIFY(index < page_count());
    return vmobject().physical_pages()[first_page_index() + index];
}

void Region::update_shadow_permission_bits(Access access)
{
    if (has_flag(access, Read))
        m_has_been_readable.set();
    if (has_flag(access, Write))
        m_has_been_writable.set();
    if (has_flag(access, Execute))
        m_has_been_executable.set();
}

}
