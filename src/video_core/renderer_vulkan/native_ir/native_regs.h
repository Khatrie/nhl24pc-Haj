// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 3): the register state the fork's pipeline cache and binding code
// read, filled from the RC2 pipeline object, the pass's CB/DB blocks and the per-draw user data.
// No PM4 is built or parsed from the command stream.

#pragma once

#include <array>
#include <memory>
#include <span>
#include <vector>

#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/native_ir/ir_format.h"

namespace Vulkan::NativeIr {

/// The graphics register ranges a list starts from: SH, context and uconfig.
inline constexpr std::array<std::pair<u32, u32>, 3> SeedRanges{{
    {AmdGpu::Regs::ShRegWordOffset, AmdGpu::Regs::ShRegWordOffset + 0x400},
    {AmdGpu::Regs::ContextRegWordOffset, AmdGpu::Regs::ContextRegWordOffset + 0x400},
    {AmdGpu::Regs::UconfigRegWordOffset, AmdGpu::Regs::UconfigRegWordOffset + 0x400},
}};

/// Copies the SeedRanges of the command stream's registers where a list runs.
std::vector<u32> CaptureSeed(const AmdGpu::Regs& live);

class NativeRegs {
public:
    struct UserData {
        std::vector<u32> block;
        std::vector<u8> table_patches;
        u32 template_dwords = 0;
    };

    NativeRegs();

    void SetPipeline(u64 pipeline);
    void SetPass(const BeginRenderPassRec& pass);
    void SetColorTargetMask(u32 mask);
    /// RC2 drops HTILE while the bound depth-stencil state enables neither test.
    void SetDepthStencilEnabled(bool enabled);
    void SetPrimitive(u8 prim);
    /// PA_CL_CLIP_CNTL and PA_SU_SC_MODE_CNTL as RC2's RasterizerState handler writes them. They
    /// choose shader variants (user clip planes, clip disable, clip space) and baked pipeline state
    /// (depth clip, polygon mode, provoking vertex), so they can't come from the seed.
    void SetRasterizer(const RasterizerRec& r);
    /// CB_BLEND0..7_CONTROL as RC2's BlendState handler writes them (dual-source and min/max blend
    /// variants are keyed on them).
    void SetBlend(const u8* rec, u16 size);
    /// Runs the pipeline's ApplyResourceMeta program on the shadow ranges and writes the user
    /// SGPR packets it yields. Returns false when the program can't be applied natively.
    bool SetUserData(const u64* shadow, UserData* prepared = nullptr);
    void ApplyUserData(const UserData& prepared);
    /// Points the pipeline's vertex table user SGPRs at `table` (host-visible V#s).
    void SetVertexTable(u64 table);
    /// Takes every register the native path has not written from `seed`, the command stream's
    /// state where the list runs (CaptureSeed).
    void Seed(std::span<const u32> seed);

    const AmdGpu::Regs& Get() const noexcept {
        return *regs;
    }
    u64 Pipeline() const noexcept {
        return pipeline;
    }
    /// A hash of every register outside the stages' user data, kept up to date as they are
    /// written: equal digests mean the pipeline lookup sees the same registers.
    u64 Digest() const noexcept {
        return digest;
    }

private:
    void Write(u32 index, u32 value);
    void Store(u32 index, u32 value);
    void WriteVsPointer(u32 sgpr, u64 address);
    void WritePackets(std::span<const u32> pm4);
    void WriteHtile();
    void BuildSeedCopies();

    std::unique_ptr<AmdGpu::Regs> regs;
    std::vector<bool> owned;
    struct SeedCopy {
        u32 destination;
        u32 source;
        u32 count;
    };
    std::vector<SeedCopy> seed_copies;
    bool seed_copies_dirty = true;
    u64 pipeline = 0;
    u64 digest = 0;
    bool tessellated = false;
    bool tess_logged = false;
    bool depth_stencil_enabled = false;
    u32 z_info = 0;
    u32 htile_base = 0;
    std::vector<u32> user_block;
};

/// Writes the SET_*_REG packets of a PM4 span into `regs`; other packets are skipped.
void WriteRegPackets(std::span<const u32> pm4, AmdGpu::Regs& regs);

} // namespace Vulkan::NativeIr
