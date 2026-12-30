/*
 * Copyright (c) 2023, kleines Filmröllchen <filmroellchen@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Types.h>

VALIDATE_IS_AARCH64()

namespace Kernel {

struct [[gnu::aligned(16)]] FPUState {
    u8 buffer[512]; // Q0-Q31
    u64 fpcr;
    u64 fpsr;
};

static_assert(sizeof(FPUState) == 528);
static_assert(__builtin_offsetof(FPUState, fpcr) == 512);

extern "C" void store_fpu_state(FPUState* fpu_state);
extern "C" void load_fpu_state(FPUState const* fpu_state);

}
