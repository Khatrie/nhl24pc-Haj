// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native table, 0b phase 2a): where each binding of a stage reads its sharp, as a static
// place relative to the RC2 root ranges. It joins the SRT walker's source paths (user SGPR
// pointer plus immediate offsets, Shader::SrtSource) with the pipeline's ApplyResourceMeta
// program, which says what every user SGPR holds. The result depends only on the two, so the list
// step can compute it once per (pipeline, stage). Nothing binds through it yet.

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <boost/container/small_vector.hpp>
#include <fmt/format.h>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include "common/logging/log.h"
#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/native_ir/ir_format.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

struct BindingSource {
    enum class Kind : u8 {
        Range,    ///< at byte `offset` from root range `range`
        Nested,   ///< a pointer is at range + offset; the sharp is at byte `nested_offset` of it
        Constant, ///< the V# ApplyResourceMeta builds for constant range `range`
        Literal,  ///< fixed words of the pipeline
        Dynamic,  ///< the walker computes an offset at run time
        Unmapped, ///< anything else: register state the program does not set, mixed sources
    };
    /// Why a binding is Unmapped.
    enum class Reason : u8 {
        None,
        InvalidFetch,    ///< the recompiler could not flatten the sharp
        NoSource,        ///< a flattened dword without a recorded source
        UserSgprUnset,   ///< words straight from a user SGPR the program does not load
        UserSgprPointer, ///< words straight from a user SGPR holding a patched pointer
        RootUnset,       ///< walked through a user SGPR the program does not load
        RootVertexTable, ///< that SGPR is the pipeline's vertex table pointer
        RootFetchShader, ///< that SGPR is the pipeline's fetch shader pointer
        RootSplit,       ///< the SGPR pair is not loaded from consecutive template dwords
        RootLiteral,     ///< a pointer the program writes without patching it
        NestedNoPatch,   ///< a pointer in the flat table that no A record writes
        TableNotSharp,   ///< a flat table place no C record writes
        Underflow,       ///< the sharp starts before its source does
        Mixed,           ///< the dwords come from different places
        Count,
    };
    Kind kind = Kind::Unmapped;
    Reason reason = Reason::None;
    u16 flat = 0; ///< the flattened dword that failed
    u8 range = 0;
    u32 offset = 0;
    u32 nested_offset = 0;
};

/// In the order of Shader::Info's buffers, images and samplers. Special buffers are Literal.
struct StageBindingMap {
    boost::container::small_vector<BindingSource, 8> buffers;
    boost::container::small_vector<BindingSource, 8> images;
    boost::container::small_vector<BindingSource, 4> samplers;
};

class StageBindingMapper {
public:
    StageBindingMapper(const Shader::Info& info_, const ResourceMetaProgram& meta_)
        : info{info_}, meta{meta_} {
        ReadTemplate();
        ReadPatches();
    }

    StageBindingMap Map() const {
        StageBindingMap map;
        for (const auto& buffer : info.buffers) {
            map.buffers.push_back(buffer.IsSpecial()
                                      ? BindingSource{.kind = BindingSource::Kind::Literal}
                                      : MapSharp(buffer.sharp_fetch, 4));
        }
        for (const auto& image : info.images) {
            map.images.push_back(MapSharp(image.sharp_fetch, image.is_r128 ? 4 : 8));
        }
        for (const auto& sampler : info.samplers) {
            map.samplers.push_back(MapSharp(sampler.sharp_fetch, 4));
        }
        return map;
    }

    /// The loaded dwords of a sharp and where the walker reads each.
    template <typename Fetch>
    std::string DescribeSharp(const Fetch& fetch, u32 dwords) const {
        std::string out = fmt::format("summary {} mask {:#x}:", static_cast<u32>(fetch.summary),
                                      static_cast<u32>(fetch.load_mask));
        const bool single = fetch.summary == Fetch::Summary::SingleLoad;
        for (u32 i = 0; i < dwords; ++i) {
            if (!single && !(fetch.load_mask & (1u << i))) {
                out += " imm";
                continue;
            }
            const u32 flat = single ? fetch.offsets[0] + i : fetch.offsets[i];
            if (flat < Shader::NUM_USER_DATA_REGS) {
                out += fmt::format(" f{}=s{}", flat, flat);
            } else if (flat - Shader::NUM_USER_DATA_REGS < info.srt_info.sources.size()) {
                const auto& s = info.srt_info.sources[flat - Shader::NUM_USER_DATA_REGS];
                if (s.dynamic) {
                    out += fmt::format(" f{}=dynamic", flat);
                } else if (s.depth) {
                    out +=
                        fmt::format(" f{}=s{}->{}->{}", flat, s.sgpr, s.pointer_offset, s.offset);
                } else {
                    out += fmt::format(" f{}=s{}+{}", flat, s.sgpr, s.offset);
                }
            } else {
                out += fmt::format(" f{}=?", flat);
            }
        }
        return out;
    }

    /// What the program loads into the stage's user SGPRs, and its C records.
    std::string DescribeProgram() const {
        std::string out = "sgprs";
        for (u32 i = 0; i < sgpr_dword.size(); ++i) {
            const u32 at = sgpr_dword[i];
            if (at == NotWritten) {
                continue;
            }
            if (const auto it = patches.find(at); it != patches.end()) {
                out += it->second.table_self
                           ? fmt::format(" s{}@{}:B+{:#x}", i, at, it->second.offset)
                           : fmt::format(" s{}@{}:A r{}+{:#x}", i, at, it->second.range,
                                         it->second.offset);
            } else {
                out += fmt::format(" s{}@{}:{:#x}", i, at, Template(at));
            }
        }
        out += fmt::format("; template {} dwords, C", meta.template_dwords);
        for (u32 i = 0; i < meta.cb_sharps; ++i) {
            out += fmt::format(" {}:r{}", RdGuest<u16>(meta.CbSharps(), 4 * i),
                               RdGuest<u8>(meta.CbSharps(), 4 * i + 2));
        }
        return out;
    }

private:
    using Kind = BindingSource::Kind;
    using Reason = BindingSource::Reason;

    struct Patch {
        bool table_self; ///< B record (a pointer into the flat table), else A (into a range)
        u8 range;
        u64 offset; ///< bytes
    };

    static constexpr u32 NotWritten = ~0u;
    /// SPI_SHADER_USER_DATA_PS_0; the other hardware stages follow 0x40 registers apart.
    static constexpr u32 UserDataPs = 0x2c0c;
    static constexpr u32 ShRegBase = 0x2c00;
    static constexpr u32 OpSetShReg = 0x76;

    u32 Template(u32 dword) const {
        return dword < meta.template_dwords ? RdGuest<u32>(meta.Template(), 4 * dword) : 0;
    }

    /// Which template dword each user SGPR of this stage is loaded from.
    void ReadTemplate() {
        sgpr_dword.fill(NotWritten);
        const u32 first = UserDataPs + 0x40 * static_cast<u32>(info.hw_stage);
        for (u32 i = 0; i < meta.template_dwords;) {
            const u32 header = Template(i);
            if ((header >> 30) != 3) {
                ++i;
                continue;
            }
            const u32 count = ((header >> 16) & 0x3fff) + 1;
            const u32 body = i + 1;
            const u32 end = std::min(meta.template_dwords, body + count);
            i = body + count;
            if (((header >> 8) & 0xff) != OpSetShReg || body >= end) {
                continue;
            }
            const u32 reg = ShRegBase + (Template(body) & 0xffff);
            for (u32 k = body + 1; k < end; ++k) {
                const u32 sgpr = reg + (k - body - 1) - first;
                if (sgpr < sgpr_dword.size()) {
                    sgpr_dword[sgpr] = k;
                }
            }
        }
    }

    void ReadPatches() {
        const auto read = [this](u32 dword) {
            return u64{Template(dword)} | u64{Template(dword + 1)} << 32;
        };
        for (u32 i = 0; i < meta.range_patches; ++i) {
            const u32 at = RdGuest<u8>(meta.RangePatches(), i);
            const u64 q = read(at);
            patches[at] = {false, static_cast<u8>(q & 0xff), q >> 8};
        }
        for (u32 i = 0; i < meta.table_patches; ++i) {
            const u32 at = RdGuest<u8>(meta.TablePatches(), i);
            patches[at] = {true, 0, read(at)};
        }
    }

    /// The patched pointer in user SGPRs `sgpr` and `sgpr + 1`, if the program writes one.
    const Patch* Pointer(u32 sgpr) const {
        if (sgpr + 1 >= sgpr_dword.size() || sgpr_dword[sgpr] == NotWritten ||
            sgpr_dword[sgpr + 1] != sgpr_dword[sgpr] + 1) {
            return nullptr;
        }
        const auto it = patches.find(sgpr_dword[sgpr]);
        return it == patches.end() ? nullptr : &it->second;
    }

    static BindingSource Fail(BindingSource::Reason reason, u32 flat) {
        return {.kind = Kind::Unmapped, .reason = reason, .flat = static_cast<u16>(flat)};
    }

    /// The source of flattened dword `flat`; offsets are those of this dword.
    BindingSource MapDword(u32 flat) const {
        constexpr u32 UserRegs = Shader::NUM_USER_DATA_REGS;
        if (flat < UserRegs) {
            const u32 at = sgpr_dword[flat];
            if (at == NotWritten) {
                return Fail(Reason::UserSgprUnset, flat);
            }
            if (patches.contains(at) || (at != 0 && patches.contains(at - 1))) {
                return Fail(Reason::UserSgprPointer, flat);
            }
            return {.kind = Kind::Literal};
        }
        const auto& sources = info.srt_info.sources;
        if (flat - UserRegs >= sources.size()) {
            return Fail(Reason::NoSource, flat);
        }
        const Shader::SrtSource& s = sources[flat - UserRegs];
        if (s.dynamic) {
            return {.kind = Kind::Dynamic, .flat = static_cast<u16>(flat)};
        }
        const Patch* root = Pointer(s.sgpr);
        if (!root) {
            if (s.sgpr + 1 >= sgpr_dword.size() || sgpr_dword[s.sgpr] == NotWritten ||
                sgpr_dword[s.sgpr + 1] == NotWritten) {
                return Fail(Reason::RootUnset, flat);
            }
            return Fail(sgpr_dword[s.sgpr + 1] != sgpr_dword[s.sgpr] + 1 ? Reason::RootSplit
                                                                         : Reason::RootLiteral,
                        flat);
        }
        if (!root->table_self) {
            const u32 base = static_cast<u32>(root->offset);
            if (s.depth == 0) {
                return {.kind = Kind::Range,
                        .flat = static_cast<u16>(flat),
                        .range = root->range,
                        .offset = base + 4 * s.offset};
            }
            return {.kind = Kind::Nested,
                    .flat = static_cast<u16>(flat),
                    .range = root->range,
                    .offset = base + 4 * s.pointer_offset,
                    .nested_offset = 4 * s.offset};
        }
        // A pointer into the flat table: what the program put at that place of the table.
        const u32 table = static_cast<u32>(root->offset / 4);
        if (s.depth != 0) {
            const auto it = patches.find(meta.template_dwords + table + s.pointer_offset);
            if (it == patches.end() || it->second.table_self) {
                return Fail(Reason::NestedNoPatch, flat);
            }
            return {.kind = Kind::Range,
                    .flat = static_cast<u16>(flat),
                    .range = it->second.range,
                    .offset = static_cast<u32>(it->second.offset) + 4 * s.offset};
        }
        const u32 dword = table + s.offset;
        for (u32 i = 0; i < meta.cb_sharps; ++i) {
            const u32 at = RdGuest<u16>(meta.CbSharps(), 4 * i);
            if (dword >= at && dword < at + 4) {
                return {.kind = Kind::Constant,
                        .flat = static_cast<u16>(flat),
                        .range = RdGuest<u8>(meta.CbSharps(), 4 * i + 2),
                        .offset = 4 * (dword - at)};
            }
        }
        return Fail(Reason::TableNotSharp, flat);
    }
    /// The place of a whole sharp: every loaded dword has to come from consecutive dwords of one.
    template <typename Fetch>
    BindingSource MapSharp(const Fetch& fetch, u32 dwords) const {
        using Summary = typename Fetch::Summary;
        if (fetch.summary == Summary::Invalid) {
            return Fail(Reason::InvalidFetch, 0);
        }
        BindingSource sharp{.kind = Kind::Literal};
        bool first = true;
        for (u32 i = 0; i < dwords; ++i) {
            u32 flat;
            if (fetch.summary == Summary::SingleLoad) {
                flat = fetch.offsets[0] + i;
            } else if (fetch.load_mask & (1u << i)) {
                flat = fetch.offsets[i];
            } else {
                continue; // an immediate of the shader
            }
            BindingSource source = MapDword(flat);
            if (source.kind == Kind::Dynamic || source.kind == Kind::Unmapped) {
                return source;
            }
            if (source.kind == Kind::Literal) {
                if (!first && sharp.kind != Kind::Literal) {
                    return Fail(Reason::Mixed, flat);
                }
                first = false;
                continue;
            }
            // Offsets of the sharp's first dword.
            u32& moving = source.kind == Kind::Nested ? source.nested_offset : source.offset;
            if (moving < 4 * i) {
                return Fail(Reason::Underflow, flat);
            }
            moving -= 4 * i;
            if (first) {
                sharp = source;
                first = false;
            } else if (sharp.kind != source.kind || sharp.range != source.range ||
                       sharp.offset != source.offset ||
                       sharp.nested_offset != source.nested_offset) {
                return Fail(Reason::Mixed, flat);
            }
        }
        return sharp;
    }

    const Shader::Info& info;
    const ResourceMetaProgram& meta;
    std::array<u32, Shader::NUM_USER_DATA_REGS> sgpr_dword{};
    tsl::robin_map<u32, Patch> patches;
};

/// Where the bindings of one stage of an RC2 pipeline come from.
inline StageBindingMap MapStageBindings(const Shader::Info& info, const ResourceMetaProgram& meta) {
    return StageBindingMapper{info, meta}.Map();
}

/// Phase 2 coverage (NHLPORT_NATIVE_TABLE_MAP_LOG=1, or with the bind stats): one line for each
/// RC2 pipeline, with the totals so far.
class BindingMapLog {
public:
    static bool Enabled() {
        static const bool enabled = [] {
            const char* v = std::getenv("NHLPORT_NATIVE_TABLE_MAP_LOG");
            return (v && v[0] == '1') || Rc2BindStatsEnabled();
        }();
        return enabled;
    }

    template <typename Stages>
    void Note(u64 pipeline, const Stages& stages) {
        ResourceMetaProgram meta{};
        if (!pipeline || !noted.insert(pipeline).second || !DecodeResourceMeta(pipeline, meta)) {
            return;
        }
        const u32 vertex_table = RdGuest<u8>(pipeline, Rc2Pipeline::OffVertexTableSgpr);
        const u32 fetch_shader = RdGuest<u8>(pipeline, OffFetchShaderSgpr);
        Counts counts{};
        const u64 unmapped_before = total[static_cast<size_t>(BindingSource::Kind::Unmapped)];
        for (const Shader::Info* stage : stages) {
            if (!stage) {
                continue;
            }
            const StageBindingMapper mapper{*stage, meta};
            const StageBindingMap map = mapper.Map();
            const bool vertex = stage->hw_stage == Shader::HwStage::Vertex ||
                                stage->hw_stage == Shader::HwStage::Local;
            const auto note = [&](u32 resource, size_t index, BindingSource source,
                                  const auto& fetch, u32 dwords) {
                ++counts[static_cast<size_t>(source.kind)];
                if (source.kind != BindingSource::Kind::Unmapped) {
                    return;
                }
                using Reason = BindingSource::Reason;
                if (vertex && (source.reason == Reason::RootUnset ||
                               source.reason == Reason::UserSgprUnset)) {
                    const u32 sgpr =
                        source.flat < Shader::NUM_USER_DATA_REGS
                            ? source.flat
                            : stage->srt_info.sources[source.flat - Shader::NUM_USER_DATA_REGS]
                                  .sgpr;
                    if (sgpr == vertex_table || sgpr == vertex_table + 1) {
                        source.reason = Reason::RootVertexTable;
                    } else if (sgpr == fetch_shader || sgpr == fetch_shader + 1) {
                        source.reason = Reason::RootFetchShader;
                    }
                }
                const size_t reason = static_cast<size_t>(source.reason);
                ++reasons[resource][reason];
                if (samples[resource][reason] < SamplesEach) {
                    ++samples[resource][reason];
                    LOG_INFO(Render_Vulkan,
                             "native table unmapped: pipeline {:#x} hw {} shader {:#x} {} {} "
                             "reason {} flat {}; {}; {}; vertex table s{} fetch s{}",
                             pipeline, static_cast<u32>(stage->hw_stage), u64{stage->pgm_hash},
                             ResourceNames[resource], index, ReasonNames[reason], source.flat,
                             mapper.DescribeSharp(fetch, dwords), mapper.DescribeProgram(),
                             vertex_table, fetch_shader);
                }
            };
            for (size_t i = 0; i < map.buffers.size(); ++i) {
                if (!stage->buffers[i].IsSpecial()) {
                    note(0, i, map.buffers[i], stage->buffers[i].sharp_fetch, 4);
                }
            }
            for (size_t i = 0; i < map.images.size(); ++i) {
                note(1, i, map.images[i], stage->images[i].sharp_fetch,
                     stage->images[i].is_r128 ? 4 : 8);
            }
            for (size_t i = 0; i < map.samplers.size(); ++i) {
                note(2, i, map.samplers[i], stage->samplers[i].sharp_fetch, 4);
            }
        }
        for (size_t i = 0; i < counts.size(); ++i) {
            total[i] += counts[i];
        }
        LOG_INFO(Render_Vulkan,
                 "native table map: pipeline {:#x} range {} nested {} constant {} literal {} "
                 "dynamic {} unmapped {}; {} pipelines: {} {} {} {} {} {}",
                 pipeline, counts[0], counts[1], counts[2], counts[3], counts[4], counts[5],
                 noted.size(), total[0], total[1], total[2], total[3], total[4], total[5]);
        if (total[static_cast<size_t>(BindingSource::Kind::Unmapped)] == unmapped_before) {
            return;
        }
        std::string breakdown;
        for (size_t resource = 0; resource < reasons.size(); ++resource) {
            breakdown += fmt::format(" {}:", ResourceNames[resource]);
            for (size_t reason = 0; reason < ReasonCount; ++reason) {
                if (reasons[resource][reason]) {
                    breakdown +=
                        fmt::format(" {}={}", ReasonNames[reason], reasons[resource][reason]);
                }
            }
        }
        LOG_INFO(Render_Vulkan, "native table unmapped totals:{}", breakdown);
    }

private:
    using Counts = std::array<u64, 6>; ///< by BindingSource::Kind

    static constexpr size_t ReasonCount = static_cast<size_t>(BindingSource::Reason::Count);
    static constexpr std::array<const char*, ReasonCount> ReasonNames{"none",
                                                                      "invalid_fetch",
                                                                      "no_source",
                                                                      "user_sgpr_unset",
                                                                      "user_sgpr_pointer",
                                                                      "root_unset",
                                                                      "root_vertex_table",
                                                                      "root_fetch_shader",
                                                                      "root_split",
                                                                      "root_literal",
                                                                      "nested_no_patch",
                                                                      "table_not_sharp",
                                                                      "underflow",
                                                                      "mixed"};
    static constexpr std::array<const char*, 3> ResourceNames{"buffer", "image", "sampler"};
    static constexpr u32 SamplesEach = 4; ///< lines per resource kind and reason
    static constexpr u32 OffFetchShaderSgpr = 0xc4;

    tsl::robin_set<u64> noted;
    Counts total{};
    std::array<std::array<u64, ReasonCount>, 3> reasons{};
    std::array<std::array<u32, ReasonCount>, 3> samples{};
};
} // namespace Vulkan::NativeIr
