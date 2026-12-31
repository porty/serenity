/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/RefPtr.h>
#include <AK/Types.h>
#include <Kernel/FileSystem/SysFS/Subsystems/Kernel/Configuration/BooleanVariable.h>

namespace Kernel {

class SysFSDropLoopbackPackets final : public SysFSSystemBooleanVariable {
public:
    virtual StringView name() const override { return "drop_loopback_packets"sv; }
    static NonnullRefPtr<SysFSDropLoopbackPackets> must_create(SysFSDirectory const&);

private:
    virtual bool value() const override;
    virtual ErrorOr<void> set_value(bool new_value) override;

    explicit SysFSDropLoopbackPackets(SysFSDirectory const&);
};

}
