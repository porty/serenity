/*
 * Copyright (c) 2018-2020, Andreas Kling <kling@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/ScopeGuard.h>
#include <Kernel/FileSystem/Inode.h>
#include <Kernel/Memory/InodeVMObject.h>

namespace Kernel::Memory {

InodeVMObject::InodeVMObject(Inode& inode, FixedArray<RefPtr<PhysicalRAMPage>>&& new_physical_pages, Bitmap dirty_pages)
    : VMObject(move(new_physical_pages))
    , m_inode(inode)
    , m_dirty_pages(move(dirty_pages))
{
}

InodeVMObject::InodeVMObject(InodeVMObject const& other, FixedArray<RefPtr<PhysicalRAMPage>>&& new_physical_pages, Bitmap dirty_pages)
    : VMObject(move(new_physical_pages))
    , m_inode(other.m_inode)
    , m_dirty_pages(move(dirty_pages))
{
    for (size_t i = 0; i < page_count(); ++i)
        m_dirty_pages.set(i, other.m_dirty_pages.get(i));
}

InodeVMObject::~InodeVMObject() = default;

size_t InodeVMObject::amount_clean() const
{
    size_t count = 0;
    VERIFY(page_count() == m_dirty_pages.size());
    for (size_t i = 0; i < page_count(); ++i) {
        if (!m_dirty_pages.get(i) && m_physical_pages[i])
            ++count;
    }
    return count * PAGE_SIZE;
}

size_t InodeVMObject::amount_dirty() const
{
    size_t count = 0;
    for (size_t i = 0; i < m_dirty_pages.size(); ++i) {
        if (m_dirty_pages.get(i))
            ++count;
    }
    return count * PAGE_SIZE;
}

bool InodeVMObject::is_page_dirty(size_t page_index) const
{
    VERIFY(m_lock.is_locked());
    return m_dirty_pages.get(page_index);
}

void InodeVMObject::set_page_dirty(size_t page_index, bool is_dirty)
{
    VERIFY(m_lock.is_locked());
    m_dirty_pages.set(page_index, is_dirty);

    // Dirty pages can be modified without us noticing.
    if (auto& page = m_physical_pages[page_index])
        page->set_instruction_cache_coherent(false);
}

int InodeVMObject::release_all_clean_pages()
{
    SpinlockLocker locker(m_lock);
    return release_clean_pages_locked(page_count());
}

int InodeVMObject::release_clean_pages_if_unlocked(int page_amount)
{
    auto previous_interrupts_state = m_lock.try_lock();
    if (!previous_interrupts_state.has_value())
        return 0;
    ScopeGuard unlock_guard = [&] { m_lock.unlock(*previous_interrupts_state); };
    return release_clean_pages_locked(page_amount);
}

int InodeVMObject::release_clean_pages_locked(int page_amount)
{
    VERIFY(m_lock.is_locked());
    if (m_writeback_in_progress)
        return 0;

    // Other processors can use a page until it's unmapped and their TLBs are flushed, so we have to keep it alive until then.
    int count = 0;
    Array<RefPtr<PhysicalRAMPage>, 256> released_pages;
    size_t released_page_count = 0;
    auto unmap_released_pages = [&] {
        if (released_page_count == 0)
            return;
        remap_regions_locked();
        for (auto& page : released_pages)
            page = nullptr;
        released_page_count = 0;
    };

    for (size_t i = 0; i < page_count() && count < page_amount; ++i) {
        if (!m_dirty_pages.get(i) && m_physical_pages[i]) {
            if (released_page_count == released_pages.size())
                unmap_released_pages();
            released_pages[released_page_count++] = move(m_physical_pages[i]);
            ++count;
        }
    }
    unmap_released_pages();
    return count;
}

u32 InodeVMObject::writable_mappings() const
{
    u32 count = 0;
    const_cast<InodeVMObject&>(*this).for_each_region([&](auto& region) {
        if (region.is_writable())
            ++count;
    });
    return count;
}

}
