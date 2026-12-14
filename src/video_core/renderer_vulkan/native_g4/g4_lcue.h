// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): native Lightweight Constant Update Engine.
//
// The PS4 shaders read their resources from one flat table per stage, pointed to by user SGPRs,
// plus a few descriptors placed straight into user SGPRs (CONTEXT_SLOTS.md 1.1). The guest LCUE
// builds that table in a 6 KB shadow inside the Gnmx context, copies it into a ring in GPU memory
// at commit time and writes SET_SH_REG packets for the user SGPRs.
//
// This class does the same work without packets: the table still goes into guest memory (the
// shaders dereference it, and the fork's recompiler reads sharps through it), while the user SGPR
// values go into a host-side UserData shadow that the dispatch/draw record copies. The guest's own
// cue fields (shadow, ring pointers, dirty bytes) are kept bit-exact so guest code that still runs
// (setShader in slots 72/112/113, reset in slot 17) sees the state it expects.

#pragma once

#include <array>
#include <span>

#include "g4_layout.h"
#include "g4_shader.h"

namespace Vulkan::NativeG4 {

/// User SGPR values for one hardware stage, as SET_SH_REG would have left them. They persist
/// across dispatches/draws exactly like the registers did (a commit without dirty resources
/// writes nothing and the previous pointers stay live).
struct UserData {
    std::array<u32, NumUserSgprs> sgpr{};
    void Write(u32 first, std::span<const u32> values);
    void WritePointer(u32 first, u64 address);
};

class NativeLcue {
public:
    /// Graphics: cue = gfx + 0x128, layout GfxCue. Compute context: cue = gfx + 0x100, layout
    /// ComputeCue. user = one UserData per stage (CS, PS, VS).
    NativeLcue(u64 cue, std::array<UserData, 3>& user,
               const Layout::CueLayout& layout = Layout::GfxCue)
        : cue{cue}, user{user}, lay{layout} {}

    u64 Address() const {
        return cue;
    }
    const Layout::CueLayout& Fields() const {
        return lay;
    }
    void MarkResourcesDirty(Layout::Stage stage);

    // Setters with the guest encoding (C: 0x7c8ac60 V#, 0x7c8ad40 T#, 0x7c8acd0 rw V#,
    // 0x7c8adb0 rw T#, 0x7c8ae20 S#, 0x7c8abf0 CB V#).
    void SetBuffer(Layout::Stage stage, u32 slot, u64 vsharp16);
    void SetTexture(Layout::Stage stage, u32 slot, u64 tsharp32);
    void SetRwBuffer(Layout::Stage stage, u32 slot, u64 vsharp16);
    void SetRwTexture(Layout::Stage stage, u32 slot, u64 tsharp32);
    void SetSampler(Layout::Stage stage, u32 slot, u64 ssharp16);
    void SetConstantBuffer(Layout::Stage stage, u32 slot, u64 vsharp16);
    /// slot 131: user SRT data written at the program's user-SRT SGPR (IRO+0x10).
    void SetUserSrt(Layout::Stage stage, u64 data, u32 dwords);

    /// CS commit (C: 0x7c89cb0). Returns false only when the ring is out of space and the guest
    /// grow callback gave none (the guest then skipped the copy too).
    bool CommitCompute();
    /// Graphics stage commit (C: 0x7c89f00 per stage). VS also gets the VB table pointer.
    bool CommitStage(Layout::Stage stage);

    u64 BoundShader(Layout::Stage stage) const;
    IroView Iro(Layout::Stage stage) const;
    bool ShaderDirty(Layout::Stage stage) const;
    void ClearShaderDirty(Layout::Stage stage);

    /// Bump allocation in the LCUE resource ring (cue+0x20/+0x30, grow callback at cue+0).
    u64 AllocateRing(u32 dwords);

private:
    void Place(Layout::Stage stage, u16 entry, u64 src, u32 dwords);
    u64 Shadow(Layout::Stage stage) const;

    u32 Index(Layout::Stage stage) const {
        return lay.single_stage ? 0u : static_cast<u32>(stage);
    }

    u64 cue;
    std::array<UserData, 3>& user;
    Layout::CueLayout lay;
};

} // namespace Vulkan::NativeG4
