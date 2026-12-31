/*
 * Copyright (c) 2024, Sönke Holz <soenke.holz@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Format.h>
#include <Kernel/Arch/aarch64/Time/ARMv8Timer.h>
#include <Kernel/Firmware/DeviceTree/DeviceTree.h>
#include <Kernel/Firmware/DeviceTree/Driver.h>
#include <Kernel/Firmware/DeviceTree/Management.h>

namespace Kernel {

static ARMv8Timer* s_the = nullptr;

ARMv8Timer::ARMv8Timer(InterruptNumber interrupt_number, u32 frequency)
    : HardwareTimer(interrupt_number)
    , TimeSource(TimeSource::CounterSize::Bits64)
    , m_frequency(frequency)
{
    m_interrupt_interval = m_frequency / OPTIMAL_TICKS_PER_SECOND_RATE;

    set_compare(read_counter_raw() + m_interrupt_interval);
}

ErrorOr<NonnullLockRefPtr<ARMv8Timer>> ARMv8Timer::initialize(InterruptNumber interrupt_number, u32 frequency)
{
    auto timer = TRY(adopt_nonnull_lock_ref_or_enomem(new (nothrow) ARMv8Timer(interrupt_number, frequency)));

    // Enable the physical timer.
    auto ctl = Aarch64::CNTV_CTL_EL0::read();
    ctl.IMASK = 0;
    ctl.ENABLE = 1;
    Aarch64::CNTV_CTL_EL0::write(ctl);

    // Let programs read the virtual counter, but nothing else. See userspace_counter().
    // NOTE: This register exists once per CPU.
    Aarch64::CNTKCTL_EL1 kernel_control = {};
    kernel_control.EL0VCTEN = 1;
    Aarch64::CNTKCTL_EL1::write(kernel_control);

    timer->enable_irq();

    s_the = &timer.leak_ref();

    return NonnullLockRefPtr { *s_the };
}

bool ARMv8Timer::is_initialized()
{
    return s_the != nullptr;
}

ARMv8Timer& ARMv8Timer::the()
{
    return *s_the;
}

bool ARMv8Timer::handle_irq()
{
    HardwareTimer::handle_irq();

    if (Aarch64::CNTV_CTL_EL0::read().ISTATUS == 0)
        return false;

    // Count from when this interrupt was due and not from now, since the ticks would otherwise get slower the later we handle them.
    auto now = read_counter_raw();
    auto next_compare = Aarch64::CNTV_CVAL_EL0::read().CompareValue + m_interrupt_interval;
    if (next_compare <= now)
        next_compare = now + m_interrupt_interval;
    set_compare(next_compare);

    return true;
}

void ARMv8Timer::disable()
{
    disable_irq();
}

u64 ARMv8Timer::read_counter_raw() const
{
    // The CPU could otherwise read the counter before executing the instructions in front of this.
    asm volatile("isb" ::: "memory");
    return Aarch64::CNTVCT_EL0::read().VirtualCount;
}

u64 ARMv8Timer::read_counter_unordered()
{
    return Aarch64::CNTVCT_EL0::read().VirtualCount;
}

void ARMv8Timer::set_compare(u64 compare)
{
    Aarch64::CNTV_CVAL_EL0::write(Aarch64::CNTV_CVAL_EL0 {
        .CompareValue = compare,
    });
}

static constinit Array const compatibles_array = {
    "arm,armv7-timer"sv, // The Raspberry Pi 3 and QEMU virt machine use this compatible string even for AArch64.
    "arm,armv8-timer"sv,
};

EARLY_DEVICETREE_DRIVER(ARMv8TimerDriver, compatibles_array);

// https://www.kernel.org/doc/Documentation/devicetree/bindings/timer/arm,arch_timer.yaml
ErrorOr<void> ARMv8TimerDriver::probe(DeviceTree::Device const& device, StringView) const
{
    if (device.node().has_property("interrupt-names"sv))
        return ENOTSUP; // TODO: Support the interrupt-names property.

    enum class DeviceTreeTimerInterruptIndex {
        EL3Physical = 0,          // "sec-phys"
        EL1Physical = 1,          // "phys"
        EL1Virtual = 2,           // "virt"
        NonSecureEL2Physical = 3, // "hyp-phys"
    };

    // Use the EL1 virtual timer, as that timer should should be accessible to us both on device and in a VM.
    auto interrupt_number = TRY(device.get_interrupt_number(to_underlying(DeviceTreeTimerInterruptIndex::EL1Virtual)));

    u32 frequency = 0;

    auto clock_frequency_property = device.node().get_property("clock-frequency"sv);
    if (clock_frequency_property.has_value()) {
        if (clock_frequency_property->size() != sizeof(u32)) {
            dmesgln("ARMv8Timer: \"clock-frequency\" property for \"{}\" has invalid size: {}", device.node_name(), clock_frequency_property->size());
            return EINVAL;
        }

        frequency = clock_frequency_property->as<u32>();
    } else {
        frequency = Aarch64::CNTFRQ_EL0::read().ClockFrequency;
    }

    if (frequency == 0) {
        dmesgln("ARMv8Timer: Unable to determine clock frequency for \"{}\"", device.node_name());
        return EINVAL;
    }

    auto timer = TRY(ARMv8Timer::initialize(interrupt_number, frequency));

    TRY(TimeManagement::the().register_hardware_timer(timer));
    TRY(TimeManagement::the().register_time_source(move(timer)));

    return {};
}

}
