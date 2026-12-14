// Host test: see tests/host/README.md for the build command.
// Property test for StageSpecialization::WalkSignature: two sets of guest words that feed the
// same signature must give an identical specialization (Assign + the SpecIdentical compare used by
// the pipeline cache). Words are mutated with random bit flips so that both "signature equal" and
// "signature differs" cases are common.
#include <cstdio>
#include <random>
#include "shader_recompiler/specialization.h"

namespace Shader::Gcn {
static FetchShaderData g_fetch;
bool ParseFetchShaderMemo(const Shader::Info&, FetchShaderData& out) {
    out = g_fetch;
    return out.size != 0;
}
} // namespace Shader::Gcn

using namespace Shader;

static bool SpecIdentical(const StageSpecialization& a, const StageSpecialization& b) {
    return a.info == b.info && a.runtime_info == b.runtime_info && a.bitset == b.bitset &&
           a.start == b.start && a.fetch_shader_data == b.fetch_shader_data &&
           a.fetch_shader_data.size == b.fetch_shader_data.size && a.vs_attribs == b.vs_attribs &&
           a.buffers == b.buffers && a.images == b.images && a.fmasks == b.fmasks &&
           a.samplers == b.samplers;
}

static std::vector<u32> Sig(const Info& info, const Gcn::FetchShaderData& fetch) {
    std::vector<u32> out;
    StageSpecialization::WalkSignature(info, fetch, [&](u32 v) { out.push_back(v); return true; });
    return out;
}

template <typename T>
static void Single(SharpFetch<T>& f, u16 off) {
    f.summary = SharpFetch<T>::Summary::SingleLoad;
    f.offsets[0] = off;
}

int main() {
    std::mt19937 rng(1234);
    long equal_sig = 0, equal_sig_diff_words = 0, diff_sig_same_spec = 0, failures = 0, early = 0;
    const Profile profile{};
    for (int shape = 0; shape < 400; ++shape) {
        Info info{};
        info.sw_stage = (shape & 1) ? SwStage::Vertex : SwStage::Fragment;
        info.hw_stage = (shape & 1) ? HwStage::Vertex : HwStage::Fragment;
        u16 off = 0;
        const u32 nb = rng() % 6, ni = rng() % 6, ns = rng() % 4, nf = rng() % 3;
        for (u32 i = 0; i < nb; ++i) {
            BufferResource b{};
            Single(b.sharp_fetch, off);
            off += 4;
            b.is_formatted = rng() & 1;
            if (rng() % 4 == 0) {
                b.post_op = SharpFetchPostOp::BitwiseOrDw1WithImm;
                b.post_op_dw1_mask = rng();
            }
            info.buffers.push_back(b);
        }
        for (u32 i = 0; i < ni; ++i) {
            ImageResource im{};
            Single(im.sharp_fetch, off);
            off += 8;
            im.is_depth = rng() % 5 == 0;
            im.is_array = rng() & 1;
            im.is_written = rng() & 1;
            im.mip_fallback_mode = rng() % 3 == 0 ? MipStorageFallbackMode::DynamicIndex
                                                  : MipStorageFallbackMode::None;
            if (rng() % 6 == 0) {
                im.post_op = SharpFetchPostOp::ConvertCubeTo2DArray;
            }
            info.images.push_back(im);
        }
        for (u32 i = 0; i < ns; ++i) {
            SamplerResource s{};
            Single(s.sharp_fetch, off);
            off += 4;
            info.samplers.push_back(s);
        }
        for (u32 i = 0; i < nf; ++i) {
            info.fmasks.push_back(FMaskResource{.sharp_idx = off});
            off += 8;
        }
        // Vertex attributes read V#s straight from user data (sgpr_base == NumScalarRegs).
        Gcn::g_fetch = {};
        std::vector<u32> ud(64);
        if (info.sw_stage == SwStage::Vertex) {
            Gcn::g_fetch.size = 64;
            const u32 na = 1 + rng() % 4;
            for (u32 i = 0; i < na; ++i) {
                Gcn::VertexAttribute a{};
                a.sgpr_base = IR::NumScalarRegs;
                a.dword_offset = i * 4;
                a.instance_data = rng() % 4;
                if (rng() % 3 == 0) {
                    a.data_format = 1 + rng() % 15;
                    a.num_format = rng() % 6; // SnormNz (6) needs an 8/16-bit format
                }
                Gcn::g_fetch.attributes.push_back(a);
            }
        }
        info.srt_info.flattened_bufsize_dw = off;
        RuntimeInfo rt{};
        rt.sw.vs.step_rate_0 = 3;
        rt.sw.vs.step_rate_1 = 5;
        const Backend::Bindings start{};

        // Base words: mostly plausible sharps, so that valid and null both show up.
        std::vector<u32> base(off + 1);
        for (auto& w : base) {
            w = rng();
        }
        for (u32 i = 0; i < nb; ++i) {
            base[i * 4 + 3] &= 0x3FFFFFFFu; // buffer type 0
            if (rng() % 5 == 0) base[i * 4 + 2] = 0; // null
        }
        for (u32 i = 0; i < ud.size(); ++i) {
            ud[i] = rng();
        }
        for (int trial = 0; trial < 500; ++trial) {
            std::vector<u32> a_words = base, b_words = base, a_ud = ud, b_ud = ud;
            const auto flip = [&](std::vector<u32>& w) {
                const u32 n = rng() % 4;
                for (u32 k = 0; k < n; ++k) {
                    w[rng() % w.size()] ^= 1u << (rng() % 32);
                }
            };
            // Guest sharps never pair SnormNz with a format other than 8/16 bits (the emulator
            // stops on it), so that one number format is cleared from every generated sharp.
            const auto sanitize = [&](std::vector<u32>& w, std::vector<u32>& u) {
                for (u32 i = 0; i < nb; ++i) {
                    if (((w[i * 4 + 3] >> 12) & 7) == 6) w[i * 4 + 3] &= ~(7u << 12);
                }
                for (u32 i = 0; i < ni; ++i) {
                    u32& w1 = w[nb * 4 + i * 8 + 1];
                    if (((w1 >> 26) & 15) == 6) w1 &= ~(15u << 26);
                }
                for (u32 i = 0; i < u.size() / 4; ++i) {
                    if (((u[i * 4 + 3] >> 12) & 7) == 6) u[i * 4 + 3] &= ~(7u << 12);
                }
            };
            flip(a_words);
            flip(b_words);
            if (info.sw_stage == SwStage::Vertex) {
                flip(a_ud);
                flip(b_ud);
            }
            sanitize(a_words, a_ud);
            sanitize(b_words, b_ud);
            info.flattened_ud_buf.assign(a_words.begin(), a_words.end() - 1);
            info.user_data = a_ud;
            StageSpecialization sa;
            sa.Assign(info, rt, profile, start);
            const auto sig_a = Sig(info, Gcn::g_fetch);
            info.flattened_ud_buf.assign(b_words.begin(), b_words.end() - 1);
            info.user_data = b_ud;
            StageSpecialization sb;
            sb.Assign(info, rt, profile, start);
            const auto sig_b = Sig(info, Gcn::g_fetch);
            // The streaming compare used by the cache (stops at the first difference).
            const u32* next = sig_a.data();
            const u32* const end = next + sig_a.size();
            const bool streamed = StageSpecialization::WalkSignature(
                                      info, Gcn::g_fetch,
                                      [&](u32 v) { return next != end && *next++ == v; }) &&
                                  next == end;
            if (streamed != (sig_a == sig_b)) {
                ++failures;
                std::printf("streaming compare disagrees (shape %d trial %d)\n", shape, trial);
            }
            if (!streamed && next != end) ++early;
            const bool same_spec = SpecIdentical(sa, sb);
            if (sig_a == sig_b) {
                ++equal_sig;
                equal_sig_diff_words += a_words != b_words || a_ud != b_ud;
                if (!same_spec) {
                    ++failures;
                    if (failures < 10) std::printf("FAIL: equal signature, different spec (shape %d trial %d)\n", shape, trial);
                }
            } else if (same_spec) {
                ++diff_sig_same_spec;
            }
        }
    }
    std::printf("equal signature %ld (of which words differed %ld), different signature but same "
                "spec %ld, stopped early %ld, failures %ld\n",
                equal_sig, equal_sig_diff_words, diff_sig_same_spec, early, failures);
    return failures != 0;
}
