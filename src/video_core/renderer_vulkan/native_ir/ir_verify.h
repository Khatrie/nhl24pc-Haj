// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>
#include "common/types.h"

namespace Vulkan::NativeIr {

enum class Coverage : u32 {
    Stencil = 1 << 0,
    BackFaceStencil = 1 << 1,
    DepthBias = 1 << 2,
    IndependentBlend = 1 << 3,
    SeparateAlpha = 1 << 4,
};
constexpr u32 CoverageBits = 5;

struct VerifyOutcome {
    bool checked{};
    bool matched{};
    u32 coverage{};
    std::string detail;
};

VerifyOutcome VerifyRecord(std::span<const u8> record, std::span<const u32> pm4, u64 encoder);

} // namespace Vulkan::NativeIr
