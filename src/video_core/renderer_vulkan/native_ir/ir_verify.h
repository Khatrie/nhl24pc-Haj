// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>
#include "common/types.h"

namespace Vulkan::NativeIr {

struct VerifyOutcome {
    bool checked{};
    bool matched{};
    std::string detail;
};

VerifyOutcome VerifyRecord(std::span<const u8> record, std::span<const u32> pm4);

} // namespace Vulkan::NativeIr
