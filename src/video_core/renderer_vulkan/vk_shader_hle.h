// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

namespace AmdGpu {
struct Buffer;
struct ComputeProgram;
union Regs;
} // namespace AmdGpu

namespace Shader {
struct Info;
}

namespace Vulkan {

class Rasterizer;

/// Attempts to execute a shader using HLE if possible.
bool ExecuteShaderHLE(const Shader::Info& info, std::span<const AmdGpu::Buffer> buffers,
                      const AmdGpu::Regs& regs, const AmdGpu::ComputeProgram& cs_program,
                      Rasterizer& rasterizer);

} // namespace Vulkan
