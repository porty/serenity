/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Kernel/FileSystem/SysFS/Subsystems/Kernel/Configuration/DropLoopbackPackets.h>
#include <Kernel/Net/LoopbackAdapter.h>
#include <Kernel/Sections.h>

namespace Kernel {

UNMAP_AFTER_INIT SysFSDropLoopbackPackets::SysFSDropLoopbackPackets(SysFSDirectory const& parent_directory)
    : SysFSSystemBooleanVariable(parent_directory)
{
}

UNMAP_AFTER_INIT NonnullRefPtr<SysFSDropLoopbackPackets> SysFSDropLoopbackPackets::must_create(SysFSDirectory const& parent_directory)
{
    return adopt_ref_if_nonnull(new (nothrow) SysFSDropLoopbackPackets(parent_directory)).release_nonnull();
}

bool SysFSDropLoopbackPackets::value() const
{
    return LoopbackAdapter::drops_all_packets();
}

ErrorOr<void> SysFSDropLoopbackPackets::set_value(bool new_value)
{
    LoopbackAdapter::set_drops_all_packets(new_value);
    return {};
}

}
