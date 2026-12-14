// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Host tests for the native G4GPU backend: no GPU, no game files. Guest objects are host
// buffers laid out with the offsets from g4_layout.h; the "eboot image" is a host buffer that
// covers the class-range tables and the engine globals.
//
// Build: g++ -std=c++20 -I../src test_g4.cpp ../src/*.cpp -o test_g4 && ./test_g4

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "g4_context.h"
#include "g4_exec.h"
#include "g4_install.h"
#include "g4_lcue.h"
#include "g4_passes.h"
#include "g4_recorder.h"
#include "g4_shader.h"

using namespace Vulkan::NativeG4;
using namespace Vulkan::NativeG4::Layout;

static int g_fail = 0;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                               \
            ++g_fail;                                                                              \
        }                                                                                          \
    } while (0)

template <typename T>
static u64 A(T* p) {
    return reinterpret_cast<u64>(p);
}

struct Buf {
    std::vector<u8> v;
    explicit Buf(size_t n) : v(n, 0) {}
    u64 at(u64 off = 0) {
        return A(v.data()) + off;
    }
};

// ---- fake eboot image: [0xa4b1000, 0xbb01000) ------------------------------------------------
static constexpr u64 kImageLow = 0xa4b1000;
static Buf g_image(0xbb01000 - kImageLow);
static Buf g_globals(0x1000);

static void SetupImage() {
    Image::base = g_image.at() - kImageLow;
    Wr<u16>(Image::At(SrvTextureClassRange), 10);
    Wr<u16>(Image::At(SrvTextureClassRange) + 2, 12);
    Wr<u16>(Image::At(UavBufferClassRange), 20);
    Wr<u16>(Image::At(UavBufferClassRange) + 2, 21);
    Wr<u64>(Image::At(EngineGlobals), g_globals.at());
    Wr<u32>(g_globals.at(EngineFrameCounter), 77);
}

// ---- guest command buffer --------------------------------------------------------------------
struct FakeCb {
    Buf obj{0x40};
    Buf mem{0x1000};
    FakeCb() {
        Wr<u64>(obj.at(Cb::CmdPtr), mem.at());
        Wr<u64>(obj.at(Cb::End), mem.at(mem.v.size()));
    }
    u64 used() {
        return Rd<u64>(obj.at(Cb::CmdPtr)) - mem.at();
    }
    void WriteOther(u32 dwords) {
        Wr<u64>(obj.at(Cb::CmdPtr), Rd<u64>(obj.at(Cb::CmdPtr)) + dwords * 4ull);
    }
};

// ---- a recording device -----------------------------------------------------------------------
struct FakeDevice : Device {
    std::vector<std::array<u32, 3>> dispatches;
    std::vector<ComputeState> states;
    u32 barriers = 0, gds = 0;
    bool label_ready = false;
    void Dispatch(const ComputeState& cs, const std::array<u32, 3>& g) override {
        dispatches.push_back(g);
        states.push_back(cs);
    }
    void DispatchIndirect(const ComputeState&, u64, u32) override {}
    void Barrier(const OpBarrier&) override {
        ++barriers;
    }
    void WriteLabel(const OpWriteLabel&) override {}
    bool LabelReady(const OpWaitLabel&) override {
        return label_ready;
    }
    void GdsCounters(const OpGdsCounters&) override {
        ++gds;
    }
    void CopyBuffer(const OpCopyBuffer&) override {}
};

static void TestHashes() {
    CHECK(ShaderIdHash("ShaderProgram_FXAAComputePass1") == 0xb052a86cu);
    const char* name = ShaderNameForId(0xb052a86cu);
    CHECK(name != nullptr && std::string_view{name} == "FXAAComputePass1");
    CHECK(Passes().size() > 0 && Passes()[0].hot_rank == 1);
}

static void TestDecodeCs() {
    Buf sh(0x40);
    Wr<u32>(sh.at(0), 0x800000 | 0x1234);
    Wr<u32>(sh.at(8), 0x00abcdef);
    Wr<u32>(sh.at(0xc), 0);
    Wr<u32>(sh.at(0x10), 0x11);
    Wr<u32>(sh.at(0x14), 0x22);
    Wr<u32>(sh.at(0x18), 64);
    Wr<u32>(sh.at(0x1c), 1);
    Wr<u32>(sh.at(0x20), 1);
    const CsShaderRegs r = DecodeCsShader(sh.at());
    CHECK(r.code_address == (0x00abcdefull << 8));
    CHECK(r.code_size == 0x1234);
    CHECK(r.rsrc1 == 0x11 && r.rsrc2 == 0x22 && r.num_threads[0] == 64);
}

static u64 g_grow_base = 0;
static u64 PS4_SYSV_ABI Grow(u64, u32 dwords, u32* out, u64) {
    *out = dwords + 64;
    return g_grow_base;
}

static void TestLcue() {
    Buf gfx(0xb000);
    Buf iro(0x120);
    Buf ring(0x400);
    const u64 cue = gfx.at(Gfx::Cue);
    // IRO: 16 dwords; table SGPR 2 (flat), resource sub-table at dword 4; slot 0 at shadow dword
    // 4, slot 1 straight into user SGPR 8; rw slot 0 at dword 8.
    for (u32 i = 0; i < 0x120; i += 2) {
        Wr<u16>(iro.at(i), 0xffff);
    }
    Wr<u16>(iro.at(Iro::RequiredDwords), 16);
    for (u32 f = 4; f <= 0x11; ++f) {
        Wr<u8>(iro.at(f), Iro::NoSgpr);
    }
    Wr<u8>(iro.at(Iro::SgprFlatTable), 2);
    Wr<u8>(iro.at(Iro::SgprResourceTable), 4);
    Wr<u16>(iro.at(Iro::OffResourceTable), 4);
    Wr<u16>(iro.at(Iro::Resource), 4);
    Wr<u16>(iro.at(Iro::Resource + 2), Iro::InUserSgpr | 8);
    Wr<u16>(iro.at(Iro::Rw), 8);
    Wr<u64>(cue + Cue::Iro, iro.at());
    Wr<u64>(cue + Cue::RingPtr, ring.at());
    Wr<u64>(cue + Cue::RingEnd, ring.at(ring.v.size()));

    std::array<UserData, 3> user{};
    NativeLcue lcue{cue, user};
    const u32 vs0[4] = {1, 2, 3, 4};
    const u32 vs1[4] = {5, 6, 7, 8};
    const u32 rw0[4] = {9, 10, 11, 12};
    lcue.SetBuffer(Stage::Cs, 0, A(vs0));
    lcue.SetBuffer(Stage::Cs, 1, A(vs1));
    lcue.SetRwBuffer(Stage::Cs, 0, A(rw0));
    CHECK(Rd<u8>(cue + Cue::ResourcesDirty) == 1);
    CHECK(user[0].sgpr[8] == 5 && user[0].sgpr[11] == 8);
    CHECK(lcue.CommitCompute());
    CHECK(Rd<u8>(cue + Cue::ResourcesDirty) == 0);
    CHECK(Rd<u32>(ring.at(4 * 4)) == 1 && Rd<u32>(ring.at(8 * 4)) == 9);
    const u64 flat = user[0].sgpr[2] | (u64{user[0].sgpr[3]} << 32);
    const u64 res = user[0].sgpr[4] | (u64{user[0].sgpr[5]} << 32);
    CHECK(flat == ring.at());
    CHECK(res == ring.at(16));
    CHECK(Rd<u64>(cue + Cue::RingPtr) == ring.at(64));

    // A commit with nothing dirty keeps the previous pointers and allocates nothing.
    CHECK(lcue.CommitCompute());
    CHECK(Rd<u64>(cue + Cue::RingPtr) == ring.at(64));

    // Ring exhausted: the grow callback hands back a new block.
    Buf ring2(0x400);
    g_grow_base = ring2.at();
    Wr<u64>(cue + Cue::RingPtr, ring.at(ring.v.size() - 8));
    Wr<u64>(cue + Cue::GrowFn, A(&Grow));
    lcue.SetBuffer(Stage::Cs, 0, A(vs0));
    CHECK(lcue.CommitCompute());
    CHECK(user[0].sgpr[2] == static_cast<u32>(ring2.at()));
    CHECK(Rd<u64>(cue + Cue::RingEnd) == ring2.at((16 + 64) * 4));

    // The compute engine layout: single stage, fields at the CCUE offsets.
    Buf gfx2(0x2000);
    const u64 ccue = gfx2.at(Ccue::FromGfx);
    Wr<u64>(ccue + Ccue::Iro, iro.at());
    Wr<u64>(ccue + Cue::RingPtr, ring.at());
    Wr<u64>(ccue + Cue::RingEnd, ring.at(ring.v.size()));
    std::array<UserData, 3> user2{};
    NativeLcue c2{ccue, user2, ComputeCue};
    c2.SetBuffer(Stage::Cs, 0, A(vs1));
    CHECK(Rd<u8>(ccue + Ccue::ResourcesDirty) == 1);
    CHECK(Rd<u32>(ccue + Ccue::Shadow + 16) == 5);
}

static void TestRecorder() {
    FakeCb cb;
    BatchPool& pool = BatchPool::Instance();
    CHECK(pool.Append(cb.obj.at(), OpBarrier{OpBarrier::Kind::WaitIdle, 0x38}, 1));
    CHECK(pool.Append(cb.obj.at(), OpDispatch{{}, {1, 2, 3}}, 1));
    CHECK(cb.used() == NativeBatchNopDwords * 4); // one NOP for both ops
    const u32 hdr = Rd<u32>(cb.mem.at());
    CHECK(hdr == (0xC0001000u | (3u << 16)));      // type 3 NOP, 4 body dwords
    u64 id{};
    u32 gen{};
    std::array<u32, 4> body{};
    Copy(A(body.data()), cb.mem.at(4), 16);
    CHECK(ParseBatchNop(body, id, gen));

    cb.WriteOther(3); // an engine packet in between splits the batch
    CHECK(pool.Append(cb.obj.at(), OpWaitLabel{0x1000, 1}, 1));
    CHECK(pool.Append(cb.obj.at(), OpDispatch{{}, {4, 5, 6}}, 1));
    CHECK(cb.used() == (NativeBatchNopDwords * 2 + 3) * 4);
    u64 id2{};
    u32 gen2{};
    Copy(A(body.data()), cb.mem.at((NativeBatchNopDwords + 3) * 4 + 4), 16);
    CHECK(ParseBatchNop(body, id2, gen2));
    CHECK(id2 != id);

    FakeDevice dev;
    CHECK(RunNativeBatch(id, gen, dev) == RunResult::Done);
    CHECK(dev.barriers == 1 && dev.dispatches.size() == 1 && dev.dispatches[0][2] == 3);
    CHECK(RunNativeBatch(id, gen, dev) == RunResult::Unknown); // released

    CHECK(RunNativeBatch(id2, gen2, dev) == RunResult::Blocked);
    CHECK(dev.dispatches.size() == 1);
    dev.label_ready = true;
    CHECK(RunNativeBatch(id2, gen2, dev) == RunResult::Done);
    CHECK(dev.dispatches.size() == 2 && dev.dispatches[1][0] == 4);
}

// ---- full dispatch through the slot ------------------------------------------------------------
static Buf g_uav_type(0x40);
static u64 PS4_SYSV_ABI ViewType(u64) {
    return g_uav_type.at();
}

static void TestDispatchSlot() {
    Buf ctx(0x70000), gfx(0xb000), b(0x1900), prog(0x220), shader(0x40), ring(0x1000);
    Buf view(0x200), viewres(0x40), vt(0x10), iro_dummy(0);
    FakeCb cb;
    // Graphics context: its vtable is not the compute one.
    Wr<u64>(ctx.at(0), vt.at());
    Wr<u64>(vt.at(0), A(&ViewType));
    Wr<u64>(ctx.at(Ctx::Gfx), gfx.at());
    Wr<u64>(ctx.at(Ctx::Binding), b.at());
    Wr<u64>(ctx.at(Ctx::CsProgram), prog.at());
    Wr<u8>(ctx.at(Ctx::AutoSyncDisabled), 1);
    Wr<u32>(ctx.at(Ctx::PendingBarriers), BarrierBits::CsPartialFlush);
    // gfx: dcb at +0xe8 is a CommandBuffer object (we point its fields at the fake cb memory).
    Copy(gfx.at(Gfx::DrawCb), cb.obj.at(), 0x30);
    const u64 dcb = gfx.at(Gfx::DrawCb);
    const u64 cue = gfx.at(Gfx::Cue);
    Wr<u64>(cue + Cue::RingPtr, ring.at());
    Wr<u64>(cue + Cue::RingEnd, ring.at(ring.v.size()));
    Wr<u64>(cue + Cue::BoundShader, shader.at());
    // Program: IRO inline at +0xd8, one UAV in slot 2 at table dword 0, rw table at SGPR 6.
    const u64 iro = prog.at(CsPsProgram::Iro);
    for (u32 i = 0; i < 0x120; i += 2) {
        Wr<u16>(iro + i, 0xffff);
    }
    Wr<u16>(iro + Iro::RequiredDwords, 4);
    for (u32 f = 4; f <= 0x11; ++f) {
        Wr<u8>(iro + f, Iro::NoSgpr);
    }
    Wr<u8>(iro + Iro::SgprRwTable, 6);
    Wr<u16>(iro + Iro::OffRwTable, 0);
    Wr<u16>(iro + Iro::Rw + 4, 0);
    Wr<u64>(cue + Cue::Iro, iro);
    Wr<u64>(prog.at(CsPsProgram::UavMask), 0b100);
    Wr<u64>(b.at(B::UavDirty), ~0ull);
    // UAV view in slot 2: a buffer view (class 20) with a V# at [view+0xd0].
    static u32 vsharp[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    Wr<u64>(view.at(0), vt.at());
    Wr<u16>(g_uav_type.at(0x30), 20);
    Wr<u64>(view.at(View::UavBufferVSharp), A(vsharp));
    Wr<u64>(view.at(View::Resource), viewres.at());
    Wr<u64>(b.at(B::Uavs + 2 * 8), view.at());
    // Shader regs.
    Wr<u32>(shader.at(8), 0x1000);
    Wr<u32>(shader.at(0x10), 0x5);
    Wr<u32>(shader.at(0x14), 0x6);
    Wr<u32>(shader.at(0x18), 256);
    Wr<u32>(shader.at(0x1c), 1);
    Wr<u32>(shader.at(0x20), 1);

    Slots::Dispatch(ctx.at(), 0, 8, 4, 1);

    CHECK(Rd<u32>(ctx.at(Ctx::PendingBarriers)) == 0);
    CHECK(Rd<u32>(ctx.at(Ctx::DispatchCounter)) == 1);
    CHECK(Rd<u32>(viewres.at(Resource::UavFrameStamp)) == 77);
    CHECK(Rd<u32>(ring.at(0)) == 0xaa && Rd<u32>(ring.at(12)) == 0xdd);
    // One NOP in the dcb carrying the barrier and the dispatch.
    const u64 cmd = Rd<u64>(dcb + Cb::CmdPtr);
    CHECK(cmd == cb.mem.at(NativeBatchNopDwords * 4));
    std::array<u32, 4> body{};
    Copy(A(body.data()), cb.mem.at(4), 16);
    u64 id{};
    u32 gen{};
    CHECK(ParseBatchNop(body, id, gen));
    FakeDevice dev;
    CHECK(RunNativeBatch(id, gen, dev) == RunResult::Done);
    CHECK(dev.barriers == 1);
    CHECK(dev.dispatches.size() == 1 && dev.dispatches[0][0] == 8 && dev.dispatches[0][1] == 4);
    if (!dev.states.empty()) {
        const ComputeState& cs = dev.states[0];
        CHECK(cs.code_address == 0x100000);
        CHECK(cs.rsrc1 == 5 && cs.rsrc2 == 6 && cs.num_threads[0] == 256);
        CHECK(cs.user_data[6] == static_cast<u32>(ring.at()));
        CHECK(cs.user_data[7] == static_cast<u32>(ring.at() >> 32));
    }

    // Auto-sync on: a WaitIdle barrier follows the dispatch in the same batch.
    Wr<u8>(ctx.at(Ctx::AutoSyncDisabled), 0);
    Slots::Dispatch(ctx.at(), 0, 1, 1, 1);
    Copy(A(body.data()), cb.mem.at(NativeBatchNopDwords * 4 + 4), 16);
    CHECK(ParseBatchNop(body, id, gen));
    FakeDevice dev2;
    CHECK(RunNativeBatch(id, gen, dev2) == RunResult::Done);
    CHECK(dev2.dispatches.size() == 1 && dev2.barriers == 1);

    // User SRT data lands in the user SGPR shadow.
    Wr<u8>(iro + Iro::SgprUserSrt, 12);
    const u32 srt[2] = {0x1111, 0x2222};
    Slots::SetUserSrtData(ctx.at(), 0, A(srt), 2);
    CHECK(StateFor(ctx.at()).user[0].sgpr[12] == 0x1111 &&
          StateFor(ctx.at()).user[0].sgpr[13] == 0x2222);

    // barrier(flags): bit0 -> CbAction, bit3 -> FlushDbMeta.
    Slots::Barrier(ctx.at(), 0b1001);
    const auto stats = BatchPool::Instance().GetStats();
    CHECK(stats.ops >= 6);
}

int main() {
    SetupImage();
    TestHashes();
    TestDecodeCs();
    TestLcue();
    TestRecorder();
    TestDispatchSlot();
    // Install() refuses an image whose vtables do not hold the expected functions.
    const InstallResult r = Install(g_image.at() - kImageLow);
    CHECK(!r.ok && r.patched == 0 && r.mismatched > 0);
    std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "all passed", g_fail);
    return g_fail ? 1 : 0;
}
