// mali-400: mali_render
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "mali_internal.h"
#include "core/util/bc.h"
#include "core/util/draw_constant.h"
#include "drivers/common/window_mailbox.h"
#include "core/util/range_heap.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace fb::mali {

VertexJob vertex{};
ColorClear color_clear{};
PpAux pp_aux{};
static PpAux spare;

namespace {

struct Mali400Shader {
    bool is_vertex = false;
    pp::CompiledFragment compiled{};
    P::Shader* sw_vs = nullptr;
    bool in_use = false;
};

constexpr uint32_t kMaxPpShaders = 64u;
Mali400Shader g_pp_shaders[kMaxPpShaders]{};

const Mali400Shader* find_mali_shader(const P::Shader* ptr) {
    if (!ptr) return nullptr;
    for (uint32_t i = 0u; i < kMaxPpShaders; ++i) {
        if (g_pp_shaders[i].in_use && reinterpret_cast<const P::Shader*>(&g_pp_shaders[i]) == ptr) {
            return &g_pp_shaders[i];
        }
    }
    return nullptr;
}

const Mali400Shader* find_pp_shader(const P::Shader* ptr) {
    const auto* s = find_mali_shader(ptr);
    return (s && !s->is_vertex) ? s : nullptr;
}

inline bool pipe_decline(FbDev* display, const char* why) {
    if (display) display->pipe_reason = why;
    return false;
}

inline bool unpack_texel_rgba8(abi::PipeFmt f, const uint8_t* p, uint8_t out[4]) {
    switch (f) {
    case abi::PipeFmt::kR8G8B8A8Unorm:
    case abi::PipeFmt::kR8G8B8A8Srgb:
        out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = p[3];
        return true;
    case abi::PipeFmt::kB8G8R8A8Unorm:
    case abi::PipeFmt::kB8G8R8A8Srgb:
        out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; out[3] = p[3];
        return true;
    case abi::PipeFmt::kB5G6R5Unorm: {
        const uint16_t v = uint16_t(p[0] | (uint16_t(p[1]) << 8));
        const uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
        out[0] = uint8_t((r << 3) | (r >> 2));
        out[1] = uint8_t((g << 2) | (g >> 4));
        out[2] = uint8_t((b << 3) | (b >> 2));
        out[3] = 255u;
        return true;
    }
    case abi::PipeFmt::kB4G4R4A4Unorm: {
        const uint16_t v = uint16_t(p[0] | (uint16_t(p[1]) << 8));
        out[0] = uint8_t(((v >> 8) & 15u) * 17u);
        out[1] = uint8_t(((v >> 4) & 15u) * 17u);
        out[2] = uint8_t((v & 15u) * 17u);
        out[3] = uint8_t(((v >> 12) & 15u) * 17u);
        return true;
    }
    case abi::PipeFmt::kB5G5R5A1Unorm: {
        const uint16_t v = uint16_t(p[0] | (uint16_t(p[1]) << 8));
        const uint32_t r = (v >> 10) & 31u, g = (v >> 5) & 31u, b = v & 31u;
        out[0] = uint8_t((r << 3) | (r >> 2));
        out[1] = uint8_t((g << 3) | (g >> 2));
        out[2] = uint8_t((b << 3) | (b >> 2));
        out[3] = (v & 0x8000u) ? 255u : 0u;
        return true;
    }
    case abi::PipeFmt::kR8Unorm:
        out[0] = p[0]; out[1] = 0u; out[2] = 0u; out[3] = 255u;
        return true;
    case abi::PipeFmt::kR8G8Unorm:
        out[0] = p[0]; out[1] = p[1]; out[2] = 0u; out[3] = 255u;
        return true;
    default:
        return false;
    }
}

inline uint8_t swz_byte(const uint8_t rgba[4], uint8_t sel) {
    switch (sel) {
    case abi::kPipeSwzR: return rgba[0];
    case abi::kPipeSwzG: return rgba[1];
    case abi::kPipeSwzB: return rgba[2];
    case abi::kPipeSwzA: return rgba[3];
    case abi::kPipeSwz0: return 0u;
    case abi::kPipeSwz1: return 255u;
    default:             return rgba[0];
    }
}

// Validate every source and destination before committing a draw. A
// null descriptor walks the same layout without touching GPU memory.
bool texture(const P::Texture& t, const P::Sampler& samp, uint32_t& off, uint32_t* desc,
             uint8_t* backing = nullptr, uint32_t va = PpAux::kTexDataVa, bool descriptor_only = false,
             bool large = false, uint8_t* const* banks = nullptr) {
    using F = abi::PipeFmt;
    const bool bc = t.fmt == F::kBc1Unorm || t.fmt == F::kBc2Unorm || t.fmt == F::kBc3Unorm;
    const auto& fi = P::fmt_info(t.fmt);
    uint8_t zero[8]{}, pixel[4]{};
    if (!t.mem.vram || !t.width || !t.height || t.width > 1024 || t.height > 1024 ||
        t.base_level || !t.levels || t.tiling || samp.compare != abi::kPipeNone || samp.max_aniso > 1 ||
        t.fmt == F::kR8G8B8A8Srgb || t.fmt == F::kB8G8R8A8Srgb ||
        (!bc && !unpack_texel_rgba8(t.fmt, zero, pixel))) return false;
    const uint32_t last = samp.mip == abi::PipeMipFilter::kNone ? 0 :
                          (t.max_level < t.levels ? t.max_level : t.levels - 1);
    if (last > 10 || (last && (samp.min_lod > 0 || samp.max_lod < float(last) || samp.lod_bias != 0))) return false;
    const bool opaque = t.swizzle[3] == abi::kPipeSwz1;
    const bool direct = (t.fmt == F::kB8G8R8A8Unorm || t.fmt == F::kR8G8B8A8Unorm) &&
                        t.swizzle[0] == 0 && t.swizzle[1] == 1 && t.swizzle[2] == 2 &&
                        (t.swizzle[3] == 3 || opaque);
    if (large && (!direct || !t.content_version || last || off || (desc && !banks))) return false;
    const uint32_t block = bc ? 4u : 1u, bytes = bc ? gpu::bc::block_bytes(t.fmt) : fi.bytes;
    for (uint32_t l = 0; l <= last; ++l) {
        const uint32_t w = t.width >> l ? t.width >> l : 1, h = t.height >> l ? t.height >> l : 1;
        const uint32_t pitch = (w * 4u + 63u) & ~63u;
        off = (off + 255u) & ~255u;
        const uint32_t rows = last ? (h + 15u) & ~15u : h;
        // The split backing only handles whole linear rows in each bank.
        if (large) {
            if (PpAux::kTexMaxBytes % pitch || pitch * rows > 4 * PpAux::kTexMaxBytes) return false;
        } else if (off + pitch * rows > PpAux::kTexMaxBytes) return false;
        const uint32_t src_pitch = P::linear_pitch(t, l);
        const uint64_t src_off = P::linear_offset(t, l, t.first_layer);
        const uint32_t row_bytes = ((w + block - 1) / block) * bytes;
        if (src_pitch < row_bytes || src_off > t.mem.size ||
            uint64_t((h - 1) / block) * src_pitch + row_bytes > t.mem.size - src_off) return false;
        if (desc) {
            const auto* src = reinterpret_cast<const uint8_t*>(uintptr_t(t.mem.vram)) + src_off;
            if (!l) {
                pp::pack_texture_desc(desc, va + off, w, h, pitch, samp, !direct || t.fmt == F::kR8G8B8A8Unorm);
                if (last) {
                    desc[0] &= cpu_to_le32(0xffffu);
                    desc[1] |= cpu_to_le32(last << 24);
                    desc[2] &= cpu_to_le32(~(1u << 8));
                    desc[6] |= cpu_to_le32(3u << 13);
                }
                if (last && samp.mip == abi::PipeMipFilter::kLinear) desc[2] |= cpu_to_le32(3u << 9);
            } else pp::mip_address(desc, l, va + off);
            if (descriptor_only) {
                off += pitch * rows;
                continue;
            }
            auto* dst = (backing ? backing : pp_aux.tex_data) + off;
            if (!last && direct) {
                for (unsigned y = 0; y < h; ++y) {
                    const unsigned start = y * pitch;
                    auto* out = large ? banks[start / PpAux::kTexMaxBytes] + (start % PpAux::kTexMaxBytes) : dst + start;
                    const auto* row = src + y * src_pitch;
                    if (!opaque) __builtin_memcpy(out, row, w * 4u);
                    else for (unsigned x = 0; x < w; ++x)
                        abi::wr_le32(out + x * 4, abi::rd_le32(row + x * 4) | 0xff000000u);
                }
            } else {
                // The PP walks mipmapped levels in U-interleaved 16x16 tiles.
                // Build each tile in cached memory before writing the DMA window.
                alignas(64) uint32_t tile[256];
                for (unsigned ty = 0; ty < h; ty += 16) {
                    for (unsigned tx = 0; tx < w; tx += 16) {
                        const unsigned th = h - ty < 16 ? h - ty : 16, tw = w - tx < 16 ? w - tx : 16;
                        if (th != 16 || tw != 16) __builtin_memset(tile, 0, sizeof(tile));
                        if (direct) {
                            // U-interleaving is separable by XOR. Compute the
                            // row component only once for a full scanline.
                            for (unsigned y = 0; y < th; ++y) {
                                const auto* row = src + (ty + y) * src_pitch + tx * 4;
                                const unsigned a = pp::tile_index(0, y);
                                const auto mask = opaque ? 0xff000000u : 0u;
                                for (unsigned x = 0; x < tw; ++x)
                                    tile[a ^ pp::tile_index(x, 0)] = cpu_to_le32(abi::rd_le32(row + x * 4) | mask);
                            }
                            __builtin_memcpy(dst + ty * pitch + tx * 64, tile, sizeof(tile));
                            continue;
                        }
                        for (unsigned y = 0; y < th; y += block) {
                            const auto* row = src + ((ty + y) / block) * src_pitch;
                            for (unsigned x = 0; x < tw; x += block) {
                                uint8_t raw[64];
                                const auto* p = row + ((tx + x) / block) * bytes;
                                if (bc) gpu::bc::decode(t.fmt, p, raw);
                                else unpack_texel_rgba8(t.fmt, p, raw);
                                for (unsigned j = 0; j < block && y + j < th; ++j) {
                                    for (unsigned k = 0; k < block && x + k < tw; ++k) {
                                        auto& word = tile[last ? pp::tile_index(x + k, y + j) : 16 * (y + j) + x + k];
                                        const auto* in = raw + (j * block + k) * 4;
                                        for (unsigned c = 0; c < 4; ++c)
                                            reinterpret_cast<uint8_t*>(&word)[c] = swz_byte(in, t.swizzle[c]);
                                    }
                                }
                            }
                        }
                        if (last) __builtin_memcpy(dst + ty * pitch + tx * 64, tile, sizeof(tile));
                        else for (unsigned y = 0; y < th; ++y)
                            __builtin_memcpy(dst + (ty + y) * pitch + tx * 4, tile + y * 16, tw * 4);
                    }
                }
            }
        }
        off += pitch * rows;
    }
    return true;
}

// Share the 4 MiB resident aperture between small sprites, wall textures
// and complete mip chains. Allocate backing in reclaimable DMA windows.
// A draw pins its ranges until every tile in this pass has finished.
struct TextureWindow {
    static constexpr unsigned kBase = PpAux::kResidentVa;
    static constexpr unsigned kSize = PpAux::kTexMaxBytes;
    static_assert(kSize <= abi::kDmaAllocMaxPages * kPageBytes);
    gpu::RangeHeap heap;
    uint8_t* dma = nullptr;

    static void set_mapping(unsigned base, uint32_t first_pte) {
        auto* entries = pp_aux.mem->resident + (base - kBase) / kPageBytes;
        for (unsigned off = 0; off < kSize; off += kPageBytes)
            entries[off / kPageBytes] = first_pte ? cpu_to_le32(first_pte + off) : 0;
        spare.resident_stale = true;
    }

    bool ensure(unsigned base) {
        if (dma) return true;
        uint64_t pa = 0, ptr = 0;
        if (!heap.init(base, kSize) || !Mali400::allocate_window(*device.io, pa, ptr, kSize)) return false;
        dma = reinterpret_cast<uint8_t*>(uintptr_t(ptr));
        set_mapping(base, uint32_t(pa) | 7u);
        return true;
    }
};
TextureWindow tex_windows[PpAux::kResidentTables * (4u << 20) / TextureWindow::kSize];

struct ResidentTexture {
    P::Texture tex;
    P::Sampler sampler;
    gpu::Vec<uint8_t> snapshot;
    uint32_t addr = 0, bytes = 0;
    uint32_t descriptor[16]{};
    uint64_t age = 0;
    bool pending = false, reading = false;

    unsigned window() const { return (addr - TextureWindow::kBase) / TextureWindow::kSize; }
    void release() {
        if (addr) tex_windows[window()].heap.release(addr, bytes);
        addr = 0;
        age = 0;
        snapshot.reset();
    }
};
ResidentTexture resident[192];
uint64_t texture_age, texture_hits, texture_fills, texture_version_hits, staged_bytes;

bool snapshot_texture(const P::Texture& t, const P::Sampler& samp, uint32_t* desc) {
    if (!pass.custom_pp || !t.mem.size || (!t.content_version && (t.mem.size < 4096 || t.mem.size > TextureWindow::kSize))) return false;
    const auto* src = reinterpret_cast<const uint8_t*>(uintptr_t(t.mem.vram));
    ResidentTexture* victim = nullptr;
    for (auto& e : resident) {
        if (e.age && e.tex.mem.vram == t.mem.vram && e.tex.content_version == t.content_version &&
            !__builtin_memcmp(&e.tex, &t, sizeof(t)) &&
            (e.sampler.mip == abi::PipeMipFilter::kNone) == (samp.mip == abi::PipeMipFilter::kNone) &&
            (t.content_version || !__builtin_memcmp(e.snapshot.data(), src, t.mem.size))) {
            // Wrapping/filtering only changes the descriptor. Linear and
            // mipmapped views use different underlying tile layouts.
            if (__builtin_memcmp(&e.sampler, &samp, sizeof(samp))) {
                uint32_t bytes = 0;
                if (!texture(t, samp, bytes, e.descriptor, nullptr, e.addr, true)) return false;
                e.sampler = samp;
            }
            __builtin_memcpy(desc, e.descriptor, sizeof(e.descriptor));
            e.age = ++texture_age;
            e.pending = true;
            ++texture_hits;
            if (t.content_version) ++texture_version_hits;
            return true;
        }
        if (!e.pending && !e.reading && (!victim || e.age < victim->age)) victim = &e;
    }
    uint32_t bytes = 0;
    if (!victim || !texture(t, samp, bytes, nullptr) || bytes > TextureWindow::kSize) return false;
    victim->release();
    auto& e = *victim;
    // Preserve pending ranges even on a lightmap update or memory pressure.
    // If all space is pinned, the ordinary per-pass upload is still available.
    for (;;) {
        unsigned base = TextureWindow::kBase;
        for (auto& w : tex_windows) {
            if (!w.ensure(base)) break;
            e.addr = static_cast<uint32_t>(w.heap.alloc(bytes, 256));
            if (e.addr) break;
            base += TextureWindow::kSize;
        }
        if (e.addr) break;
        ResidentTexture* oldest = nullptr;
        for (auto& r : resident) {
            if (r.age && !r.pending && !r.reading && (!oldest || r.age < oldest->age)) oldest = &r;
        }
        if (!oldest) return false;
        oldest->release();
    }
    e.bytes = bytes;
    auto copy = t;
    if (!t.content_version) {
        // Externally writable storage has no reliable invalidation event.
        // Tile exactly the bytes we keep for the next comparison.
        if (!e.snapshot.append(src, t.mem.size)) { e.release(); return false; }
        copy.mem.vram = uintptr_t(e.snapshot.data());
    }
    auto* dst = tex_windows[e.window()].dma + (e.addr - TextureWindow::kBase) % TextureWindow::kSize;
    bytes = 0;
    if (!texture(copy, samp, bytes, e.descriptor, dst, e.addr)) { e.release(); return false; }
    __builtin_memcpy(desc, e.descriptor, sizeof(e.descriptor));
    e.tex = t;
    e.sampler = samp;
    e.age = ++texture_age;
    e.pending = true;
    ++texture_fills;
    return true;
}

#include "large_texture.h"

bool collect_fs_uniforms_and_tex(const P::State& host_st, const pp::CompiledFragment& fs,
                                 uint16_t fp16_u[pp::kMaxUniformVec4s * 4],
                                 P::Texture bound_tex[pp::kMaxTextures],
                                 P::Sampler bound_samp[pp::kMaxTextures], unsigned* large = nullptr) {
    for (uint8_t i = 0u; i < fs.uniform_vec4s; ++i) {
        const auto& u = fs.uniforms[i];
        if (u.buf >= P::kMaxCbufs) return false;
        const auto& cb = host_st.cb[P::kStageFs][u.buf];
        const auto* base = cb.cpu ? cb.cpu : gpu::sw::mem_at(static_cast<const uint8_t*>(nullptr), cb.mem.vram);
        const uint64_t sz = cb.cpu || (cb.bytes && cb.bytes < cb.mem.size) ? cb.bytes : cb.mem.size;
        if (!base || uint64_t(u.vec4_index) * 16u + 16u > sz) return false;
        for (uint32_t k = 0u; k < 4u; ++k) {
            fp16_u[i * 4u + k] = pp::f32_bits_to_f16(abi::rd_le32(base + uint64_t(u.vec4_index) * 16u + k * 4u));
        }
    }
    uint32_t offset = 0;
    for (uint8_t i = 0u; i < fs.texture_count; ++i) {
        const uint8_t unit = fs.tex_units[i];
        if (unit >= P::kMaxUnits || !host_st.tex[P::kStageFs][unit].bound()) return false;
        const auto& tb = host_st.tex[P::kStageFs][unit];
        if (tb.tex.target != abi::PipeTexTarget::k2D || tb.tex.driver_layout || tb.tex.driver_zs ||
            tb.tex.samples != 1u) return false;
        uint32_t next = offset;
        if (texture(tb.tex, tb.samp, next, nullptr)) offset = next;
        else {
            uint32_t size = 0;
            if (!large || !texture(tb.tex, tb.samp, size, nullptr, nullptr, 0, false, true) ||
                size <= PpAux::kTexMaxBytes) return false;
            *large |= 1u << i;
        }
        bound_tex[i] = tb.tex;
        bound_samp[i] = tb.samp;
    }
    return true;
}

bool prepare_custom_pp(const pp::CompiledFragment& fs, bool write_z, bool from_gp, unsigned first = 0,
                       const unsigned* large = nullptr) {
    if (!pp_aux.ensure(device)) return false;
    auto& m = pp_aux.mem->states[pass.draws];

    // Upload FP16 uniforms and pointer table
    const uint32_t uni_bytes = uint32_t(fs.uniform_vec4s) * 8u;
    if (uni_bytes) {
        for (uint32_t i = 0u; i < uint32_t(fs.uniform_vec4s) * 4u; ++i) {
            m.uniforms[i] = abi::cpu_to_le16(pass.fp16_uniforms[i]);
        }
        m.uniform_ptrs[0] = cpu_to_le32(pp_aux.va(m.uniforms));
    }

    uint32_t offset = pass.texture_bytes;
    auto* backing = pass.bank ? pp_aux.extra[pass.bank - 1] : pp_aux.tex_data;
    const uint32_t base_tex = pass.bank ? PpAux::kExtraVa + (pass.bank - 1) * PpAux::kTexMaxBytes : PpAux::kTexDataVa;
    for (unsigned i = 0; i < pass.tex_count; ++i) {
        if (large && large[i]) {
            const auto& t = pass.tex[i];
            pp::pack_texture_desc(m.tex_descs[i], large[i], t.width, t.height, (4u * t.width + 63u) & ~63u,
                                  pass.samp[i], t.fmt == abi::PipeFmt::kR8G8B8A8Unorm);
        } else if (!snapshot_texture(pass.tex[i], pass.samp[i], m.tex_descs[i]) &&
            !texture(pass.tex[i], pass.samp[i], offset, m.tex_descs[i], backing, base_tex)) return false;
        m.tex_ptrs[i] = cpu_to_le32(pp_aux.va(m.tex_descs[i]));
    }

    staged_bytes += offset - pass.texture_bytes;
    pass.texture_bytes = offset;
    const unsigned base = first * pp::kMaxVaryings * 16u;
    // Pack per-vertex multi-varyings into PpAux::varyings (when vertex shading ran on CPU;
    //    when from_gp == true, the GP writes interleaved varyings directly to PpAux::kVaryingVa)
    const uint32_t nvars = fs.varying_count;
    bool white = fs.white_words && !from_gp && !pass.batch.vertices.empty();
    if (!from_gp && nvars > 0u) {
        const uint32_t vcount = static_cast<uint32_t>(pass.batch.vertices.size());
        const uint32_t stride = nvars * 16u;
        for (uint32_t i = 0u; i < vcount; ++i) {
            const Vertex& v = pass.batch.vertices[i];
            uint8_t* dst = pp_aux.varyings + base + uint64_t(i) * stride;
            for (uint32_t k = 0u; k < 4u; ++k) {
                const auto lane = bits(v.value[k]);
                white &= lane == bits(1.0f);
                abi::wr_le32(dst + k * 4u, lane);
            }
            for (uint32_t vi = 1u; vi < nvars; ++vi) {
                const float* ex = pass.batch.extra.data() + (i * (nvars - 1u) + (vi - 1u)) * 4u;
                for (uint32_t k = 0u; k < 4u; ++k) abi::wr_le32(dst + vi * 16u + k * 4u, bits(ex[k]));
            }
        }
    }

    // Upload the selected shader and pack its 64-byte PP render state.
    pp::RenderStateConfig rsc{};
    rsc.blend = pass.blend;
    rsc.alpha_func = fs.alpha_func;
    rsc.alpha_ref = pass.alpha_ref;
    for (unsigned k = 0; k < 4u; ++k) rsc.blend_color[k] = pass.blend_color[k];
    rsc.depth_func = pass.compare;
    rsc.depth_write = write_z;
    // Keep each program 64-byte aligned. The white shortcut replaces
    // the first sample sequence with a shorter one.
    if (!pass.draws) pass.shader_words = 0;
    if (pass.shader_words + pp::Program::kMaxWords > PpAux::kShaderWords) return false;
    auto* shader = pp_aux.mem->shaders + pass.shader_words;
    rsc.shader_va = pp_aux.va(shader);
    rsc.first_instr_words = fs.upload(shader, white && fs.white_words <= fs.after_sample);
    pass.shader_words += (fs.program.word_count + 15u) & ~15u;
    rsc.varying_count = nvars;
    rsc.varyings_va = nvars ? PpAux::kVaryingVa + base : 0u;
    rsc.uniform_ptrs_va = uni_bytes ? pp_aux.va(m.uniform_ptrs) : 0u;
    rsc.uniform_bytes = uni_bytes;
    rsc.tex_ptrs_va = pass.tex_count ? pp_aux.va(m.tex_ptrs) : 0u;
    rsc.sampler_count = pass.tex_count;
    rsc.uses_discard = fs.uses_discard;
    return pp::pack_render_state(rsc, m.custom_state);
}

} // namespace

P::Shader* pp_shader_create(FbDev*, const S::Module& ir) {
    uint32_t slot = kMaxPpShaders;
    for (uint32_t i = 0u; i < kMaxPpShaders; ++i) {
        if (!g_pp_shaders[i].in_use) { slot = i; break; }
    }
    if (slot == kMaxPpShaders) return nullptr;
    auto& sh = g_pp_shaders[slot];
    sh = {};
    if (ir.stage == S::Stage::kFragment) {
        if (!pp::compile_fragment(ir, sh.compiled)) return nullptr;
        sh.is_vertex = false;
        sh.in_use = true;
        return reinterpret_cast<P::Shader*>(&sh);
    }
    if (ir.stage == S::Stage::kVertex) {
        if (!ir.arrays.empty() || !ir.images.empty() || !ir.sbufs.empty()) return nullptr;
        bool has_pos = false;
        for (const auto& o : ir.outputs) {
            if (o.sem == S::Sem::kPosition) has_pos = true;
        }
        if (!has_pos) return nullptr;
        sh.is_vertex = true;
        sh.sw_vs = gpu::sw::sw_shader_create(ir);
        sh.in_use = true;
        return reinterpret_cast<P::Shader*>(&sh);
    }
    return nullptr;
}

void pp_shader_destroy(FbDev*, P::Shader* ptr) {
    if (!ptr) return;
    for (uint32_t i = 0u; i < kMaxPpShaders; ++i) {
        if (g_pp_shaders[i].in_use && reinterpret_cast<P::Shader*>(&g_pp_shaders[i]) == ptr) {
            if (g_pp_shaders[i].is_vertex && g_pp_shaders[i].sw_vs) {
                gpu::sw::sw_shader_destroy(g_pp_shaders[i].sw_vs);
            }
            g_pp_shaders[i] = {};
            return;
        }
    }
}


// Uncached tile reads are latency bound. Issue a whole cache line at a
// time and leave only a short final span to the general memory routine.
static void copy_span(uint8_t* dst, const uint8_t* src, unsigned bytes) {
#if defined(__aarch64__)
    for (; bytes >= 64; bytes -= 64, dst += 64, src += 64)
        vst1q_u8_x4(dst, vld1q_u8_x4(src));
#endif
    if (bytes) __builtin_memcpy(dst, src, bytes);
}

// Host surfaces can be scanout memory or ordinary server allocations with
// no DMA page list. Only transfer the clipped draw region.
void transfer(const P::Surface& s, uint8_t* dma, const P::Rect& box, uint32_t pitch,
              const Coverage& coverage, bool store) {
    for (unsigned y = 0; y < box.h; y += kTileSize) {
        uint32_t row = coverage.rows[y / kTileSize];
        while (row) {
            const unsigned first = __builtin_ctz(row);
            const unsigned last = first + __builtin_ctz(~(row >> first));
            row &= ~0u << last;
            const unsigned x = first * kTileSize;
            const unsigned end = last * kTileSize;
            const unsigned bytes = 4 * ((end < box.w ? end : box.w) - x);
            for (unsigned i = y; i < y + kTileSize && i < box.h; ++i) {
                auto* host = raster32::at(s, box.x + x, box.y + i);
                auto* tile = dma + i * pitch + 4 * x;
                if (store) copy_span(host, tile, bytes);
                else copy_span(tile, host, bytes);
            }
        }
    }
}

bool overlaps(const P::Mem& m, uintptr_t start, uint64_t bytes) {
    return m.size && bytes && (start <= m.vram ? m.vram - start < bytes : start - m.vram < m.size);
}

bool contains(const P::Rect& outer, const P::Rect& inner) {
    return inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
           inner.y + inner.h <= outer.y + outer.h;
}

// A constant plane can start in the PP clear registers without a texture
// upload. Check every relevant bit, including stencil for packed Z.
bool uniform_stencil(const P::Surface& s, const P::Rect& r, uint32_t& value) {
    constexpr uint32_t mask = 0xff000000u;
    value = abi::rd_le32(raster32::at(s, r.x, r.y));
    const auto expected = gpu::splat(cpu_to_le32(value));
    for (unsigned y = 0; y < r.h; ++y) {
        const auto* row = raster32::at(s, r.x, r.y + y);
        gpu::VU different{};
        unsigned x = 0;
        for (; x + 4 <= r.w; x += 4) {
            gpu::VU pixels;
            __builtin_memcpy(&pixels, row + 4 * x, 16);
            different |= pixels ^ expected;
        }
        if ((different[0] | different[1] | different[2] | different[3]) & cpu_to_le32(mask)) return false;
        for (; x < r.w; ++x) if ((abi::rd_le32(row + x * 4) ^ value) & mask) return false;
    }
    return true;
}

#include "drivers/mali-400/frame.h"
static bool post_pixels(FbDev*, Mali400::Batch&, bool, P::Mem, P::Mem);
#include "drivers/mali-400/present.h"

static void rotate_staging() {
    // Texture uploads change contents, but only allocating or releasing
    // a window changes its mapping. Never patch the previous PP's live
    // table. Synchronize it here once it is idle, before making it active.
    if (spare.resident_stale) {
        __builtin_memcpy(spare.mem->resident, pp_aux.mem->resident, sizeof(pp_aux.mem->resident));
        spare.resident_stale = false;
    }
    const auto previous = pp_aux;
    pp_aux = spare;
    spare = previous;
}

// The two optional DE2 frames share the uncached DMA pool with retained
// tiles. Release idle windows before trying to find contiguous frames.
// Finish display writes before reclaiming their backing storage.
bool reclaim_tiles(FbDev* display) {
    if (!release_present(display)) return false;
    if (!device.ready || device.halted) return false;
    bool freed = false;
    // Small allocations made late in a large batch can split a free
    // display-sized range. Both caches can be rebuilt from the next draw.
    if (!vertex.draws && !pass.draws && !pass.custom_pp) {
        for (unsigned i = 1; i < VertexJob::kBanks; ++i) {
            auto& input = vertex.inputs[i];
            if (!input || usr::ring_call(*device.io, usr::make_sqe(abi::OpCode::kUnmap, 0,
                    reinterpret_cast<uintptr_t>(input), kDmaSize, 0, 113))) continue;
            input = nullptr;
            vertex.resident.clear();
            auto* pages = vertex.mem->table + (VertexJob::kInputs - VertexJob::kBase + i * kDmaSize) / kPageBytes;
            __builtin_memset(pages, 0, sizeof(*pages) * (kDmaSize / kPageBytes));
            freed = true;
        }
        if (frame_map.mem && !usr::ring_call(*device.io, usr::make_sqe(abi::OpCode::kUnmap, 0,
                reinterpret_cast<uintptr_t>(frame_map.mem), kDmaSize, 0, 113))) {
            for (unsigned i = 0; i < 8; ++i) device.job->directory[(FrameMap::kColorVa >> 22) + i] = 0;
            device.job->directory[FrameMap::kStreamVa >> 22] = 0;
            frame_map.mem = nullptr;
            frame_map.last_width = frame_map.last_height = 0;
            freed = true;
        }
    }
    // Large texture batches can occupy eight more MiB than the next
    // client needs. Drop staging banks only between completed passes.
    if (pp_aux.mem && !pass.custom_pp && !pass.draws) {
        // Keep the original allocation. The later bank can divide the
        // contiguous range needed by a fullscreen display buffer.
        if (pp_aux.secondary) {
            rotate_staging();
            pp_aux.bind(device);
        }
        if (spare.secondary) freed |= spare.release_idle(device);
        for (unsigned i = 0; i < LargeTextures::kSlots; ++i) freed |= large_textures.release(i);
        for (unsigned i = 0; i < 8; ++i) {
            auto& bank = pp_aux.extra[i];
            if (!bank || usr::ring_call(*device.io, usr::make_sqe(abi::OpCode::kUnmap, 0,
                    reinterpret_cast<uintptr_t>(bank), PpAux::kTexMaxBytes, 0, 113))) continue;
            bank = nullptr;
            auto* entries = pp_aux.mem->extra[i / 4] + (i % 4) * (PpAux::kTexMaxBytes / kPageBytes);
            __builtin_memset(entries, 0, sizeof(*entries) * (PpAux::kTexMaxBytes / kPageBytes));
            freed = true;
        }
        // Retire every cached range before returning its DMA window.
        for (unsigned i = 0; i < sizeof(tex_windows) / sizeof(tex_windows[0]); ++i) {
            auto& w = tex_windows[i];
            if (!w.dma) continue;
            bool busy = false;
            for (auto& e : resident) if (e.pending && e.window() == i) busy = true;
            if (busy || usr::ring_call(*device.io, usr::make_sqe(abi::OpCode::kUnmap, 0,
                    reinterpret_cast<uintptr_t>(w.dma), TextureWindow::kSize, 0, 113))) continue;
            for (auto& e : resident) if (e.addr && e.window() == i) e.release();
            w.heap.reset();
            w.dma = nullptr;
            TextureWindow::set_mapping(TextureWindow::kBase + i * TextureWindow::kSize, 0);
            freed = true;
        }
    }
    auto release = [&](auto& slot) {
        if (slot.cpu && !usr::ring_call(*device.io, usr::make_sqe(abi::OpCode::kUnmap, 0,
                reinterpret_cast<uintptr_t>(slot.cpu), kDmaSize, 0, 113))) {
            slot = {};
            freed = true;
        }
    };
    for (auto& t : colors)
        for (unsigned i = t.count; i < t.slots.size(); ++i) release(t.slots[i]);
    for (unsigned i = depth_cache.count; i < DepthCache::kSlots; ++i) release(depth_cache.slots[i]);
    if (freed) {
        // Linear and windowed views may alias the same released slots.
        frame_map.unmap(FrameMap::kColorVa, FrameMap::kDisplayVa - FrameMap::kColorVa);
        for (unsigned off = DepthCache::kAperture; off < kScreenAperture; off += kPageBytes)
            device.job->table[(off - kGpuVa) / kPageBytes] = 0;
    }
    return freed;
}

static uint64_t split_state, split_tex, split_resolve, split_limit, split_slice, split_clear, folded_clear, replaced_clear;
static uint64_t textured, multitex, blended, batches, windows, bin_jobs;
static uint64_t upload_us, tile_us, copy_us, vertex_us;
static uint64_t tick() { return usr::clock_us(*device.io); }

// Retained attachments and any display mapping belong to this
// submission until its pixel processors have retired.
static unsigned posted_cores;
static bool posted_display;
static uint64_t posted_splits;
static uint64_t posted_frames, posted_at, posted_us;
static P::Mem posted_color, posted_depth;

static uint64_t concurrent_vs;

bool finish_present(FbDev* display, bool submit_vertices) {
    if (!posted_cores) return true;
    posted_us += tick() - posted_at;
    Mali400::Batch jobs{device, true, posted_cores};
    posted_cores = 0;
    if (!frames.active()) display->pipe_finish_present = nullptr;
    // The preceding PLBU has retired and invalidated L2. Its pixel jobs
    // read the other staging set. Give the GP its own directory so the
    // current batch can write positions and varyings outside live PP maps,
    // including scanout during the preceding frame's final writeback.
    bool ok = true;
    if (submit_vertices && pass.draws && vertex.draws &&
        !(device.read(kPpInterrupt) & 1u)) {
        auto* dir = pp_aux.mem->gp_directory;
        dir[VertexJob::kBase >> 22] = device.job->directory[VertexJob::kBase >> 22];
        dir[PpAux::kBase >> 22] = cpu_to_le32(pp_aux.table_pa | 1u);
        dma_barrier();
        ok = device.reset_engines(*device.io, true, 0) && device.set_page_table(*device.io, kGeometryMmu,
            pp_aux.table_pa + offsetof(PpAux::Memory, gp_directory));
        if (ok) {
            vertex.start(device);
            jobs.pending_vs = true;
            ++concurrent_vs;
        }
    }
    const bool launched = jobs.pending_vs;
    if (!jobs.finish() || !ok) {
        display->hw_info = "mali400-present-failed";
        device.ready = false;
        return false;
    }
    if (launched) vertex.transformed = true;
    if (posted_display) frame_map.unmap(FrameMap::kDisplayVa, display->pitch * display->height);
    for (auto& e : resident) e.reading = false;
    pp_aux.bind(device);
    return !posted_display || frames.show(display);
}

static bool release_present(FbDev* display) {
    if (!finish_present(display) || !frames.release(display)) return false;
    display->pipe_finish_present = nullptr;
    return true;
}

static bool post_pixels(FbDev* display, Mali400::Batch& jobs, bool present, P::Mem color, P::Mem depth) {
    // Binning releases GP inputs. Positions, shader data and varyings
    // stay in the previous staging set until pixel processing completes.
    // No live directory entries change until finish_present().
    if (!spare.ensure(device, false)) return jobs.finish() && (!present || frames.show(display));
    for (auto& e : resident) e.reading = e.pending;
    rotate_staging();
    posted_cores = jobs.pending_pp;
    posted_color = color;
    posted_depth = depth;
    jobs.pending_pp = 0;
    jobs.mapped = false;
    posted_at = tick();
    posted_display = present;
    if (present) ++posted_frames;
    else ++posted_splits;
    display->pipe_finish_present = release_present;
    display->pipe_idle_present = [](FbDev* d) {
        return frames.active() && finish_present(d) && frames.submit(d, true) && frames.retire(d);
    };
    return true;
}

void status(FbDev* display, gpu::Vec<char>& out) {
    auto field = [&](const char* key, uint64_t value) {
        char buf[24];
        (void)out.append(key, usr::cstr_len(key));
        (void)out.append(buf, usr::append_uint(buf, 0, value));
    };
    field(" pp_jobs=", device.pixel_jobs);
    field(" mirrored=", device.mirrored);
    field(" posted=", posted_frames);
    field(" posted_splits=", posted_splits);
    field(" concurrent_vs=", concurrent_vs);
    field(" window_flips=", frames.flips);
    field(" window_starts=", frames.starts);
    field(" window_replaced=", frames.replaced);
    field(" posted_us=", posted_us);
    field(" bin_us=", device.bin_us);
    field(" pixel_us=", device.pixel_us);
    field(" present_us=", device.present_us);
    field(" pp=", device.cores);
    field(" gp_vs=", vertex_draws);
    field(" host_vs=", host_draws);
    field(" pp_fs=", pp_draws);
    field(" batches=", batches);
    field(" state=", split_state);
    field(" tspace=", split_tex);
    field(" resolve=", split_resolve);
    field(" vspace=", split_limit);
    field(" slice=", split_slice);
    field(" clear=", split_clear);
    field(" folded=", folded_clear);
    field(" replaced=", replaced_clear);
    field(" delays=", device.delays);
    field(" windows=", windows);
    field(" bin_jobs=", bin_jobs);
    field(" queued=", copy_plan.queued);
    field(" reused=", copy_plan.hits);
    field(" upload_us=", upload_us);
    field(" tile_us=", tile_us);
    field(" copy_us=", copy_us);
    field(" vertex_us=", vertex_us);
    field(" tex_staged_bytes=", staged_bytes);
    field(" tex_hits=", texture_hits);
    field(" tex_verified=", texture_version_hits);
    field(" tex_fills=", texture_fills);
    field(" pp_tex=", textured);
    field(" pp_multi=", multitex);
    field(" pp_blend=", blended);
    field(" pipe_draws=", pipe_draws);
    field(" geo_hits=", vertex.hits);
    field(" geo_uploads=", vertex.uploads);
    field(" fb_dma=", display->fb_dma != 0);
    field(" scanout_dma=", display->scanout_dma != 0);
    field(" direct_frames=", direct_frames);
    field(" color_readbacks=", color_readbacks);
    field(" depth_readbacks=", depth_cache.readbacks);
}


#include "texture_vertex.h"

bool execute(FbDev* display, Writeback* copy, bool continuing) {
    if (!finish_present(display, true)) return false;
    const auto& batch = pass.batch;
    const auto& box = pass.box;
    const auto& c = pass.color;
    const auto& zs = pass.zs;
    const bool z = zs.valid(), write_z = pass.write_z, rgba = c.fmt == abi::PipeFmt::kR8G8B8A8Unorm;
    const bool cleared = RenderPass::same(c, color_clear.surface) && contains(color_clear.region, box);
    auto& cache = depth_cache;

    const bool private_color = pass.draws && !display->pipe_draw && c.mem.size > kPageBytes &&
        !overlaps(c.mem, reinterpret_cast<uintptr_t>(display->pixels), display->fb_bytes);
    auto* target = retain_color(c, cleared && contains(batch.clip, color_clear.region),
                                private_color ? &batch.clip : nullptr);
    const auto area = target ? target->region : box;
    // Only reuse depth on the exact window grid which produced it.
    // A new window must write every tile before it can be sampled.
    const bool keep_depth = z && private_color && target && contains(cache.region, area) &&
                            RenderPass::same(zs, cache.surface);
    if (z && (!RenderPass::same(zs, cache.surface) || !contains(cache.region, area) ||
              (cache.count && (!keep_depth || !contains(cache.grid, area) || !contains(area, cache.grid)))))
        cache.store();
    if (z && cache.surface.valid() && !cache.count) cache.grid = keep_depth ? area : P::Rect{};
    const bool native = vertex.draws && !pass.draws;
    const bool custom = pass.custom_pp;
    const auto start = tick();
    if (custom && !pass.draws && !prepare_custom_pp(pass.fs, write_z, native)) return false;
    upload_us += tick() - start;
    DirectFrame frame;
    const bool direct = native && target && frame.bind(device, *display, c, area);
    if (direct) {
        target->discard();
        target = nullptr;
    }
    Mali400::Batch jobs{device};
    if (native && !vertex.run(device, &jobs)) {
        display->hw_info = "mali400-vertex-failed";
        device.ready = false;
        return false;
    }
    ++batches;
    bool binned = false;
    unsigned previous_mask = 0;
    const bool global = pass.draws && !native && target &&
                        area.w <= 2048 && area.h <= 1280;
    // A tiled first draw (e.g. before a depth clear) must not pin the
    // backing layout forever. Convert once, while the old grid is idle.
    if (global && target->count && !target->linear && !(area.w % 64) && !(area.h % kTileSize) &&
        z && keep_depth && !cache.count && frame_map.ensure(device)) {
        target->store();
        target->surface = c;
        target->region = area;
        target->preserve = true;
    }
    // A framebuffer-wide PP stream replaces repeated window submissions.
    // Keep existing attachments and all ordinary fallback semantics.
    if (global && area.w && area.h && !(area.w % 64) && !(area.h % kTileSize) &&
        (!z || (keep_depth && cache.surface.valid())) && (!target->count || target->linear) &&
        (!z || !cache.count || cache.linear) && frame_map.ensure(device)) {
        const auto rows = FrameMap::rows(area.w);
        const auto count = (area.h + rows - 1) / rows;
        const auto pitch = area.w * 4;
        if (count <= DepthCache::kSlots && (target->slots.size() >= count || target->slots.resize(count)) &&
            frame_map.bind(target->slots, count, FrameMap::kColorVa, area) &&
            (!z || (!write_z && !cache.count) || frame_map.bind(cache.slots, count, FrameMap::kDepthVa, area))) {
            if (!target->count && target->preserve) {
                for (unsigned i = 0; i < count; ++i) {
                    const auto& slot = target->slots[i];
                    for (unsigned y = 0; y < slot.box.h; ++y)
                        copy_span(slot.cpu + y * pitch, raster32::at(c, slot.box.x, slot.box.y + y), pitch);
                }
            }
            Commands cmd{device};

            const bool sparse = (target->preserve || target->count) && (!write_z || cache.count);
            // A full tile stream can write the retained image and the
            // display from the same PP job. Sparse passes must still copy
            // the unchanged tiles. Complete all mappings before launch.
            if (copy && !sparse && copy->start == c.mem.vram && copy->pitch == c.pitch &&
                copy->rect.x == area.x && copy->rect.y == area.y && copy->rect.w == area.w && copy->rect.h == area.h) {
                // A sparse update or a software fallback must not keep
                // allocating and restoring a whole set of scanout frames.
                const bool seed = !frames.active() && can_seed_frames(*display, area);
                if (copy->post && frames.acquire(display, area, !seed)) {
                    display->pipe_finish_present = release_present;
                    if (seed && !seed_frames(display)) {
                        display->hw_info = "mali400-scanout-copy-failed";
                        device.ready = false;
                        return false;
                    }
                }
                frame_map.map(FrameMap::kDisplayVa, uint32_t(frames.address(display)), display->pitch * display->height, 5);
                cmd.mirror = FrameMap::kDisplayVa + area.y * display->pitch + area.x * 4;
                cmd.mirror_pitch = display->pitch;
            } else copy_plan.prepare(device, area);
            // Build tile lists and commands while the GP runs. Each CPU
            // draw writes only its own range in the shared position array.
            // A shifted window reads back GP positions for CPU rebasing.
            const bool post_vs = batch.clip.x == area.x && batch.clip.y == area.y;
            if (vertex.draws && !vertex.run(device, &jobs, post_vs)) {
                if (cmd.mirror) frame_map.unmap(FrameMap::kDisplayVa, display->pitch * display->height);
                return false;
            }
            frame_map.begin(cmd, area, sparse ? &batch : nullptr);
            cmd.post = true;
            cmd.color_va = FrameMap::kColorVa;
            cmd.depth_va = FrameMap::kDepthVa;
            cmd.color_pitch = cmd.depth_pitch = pitch;
            if (target->count || target->preserve) cmd.reload(area.w, area.h, false, rgba, cmd.color_va);
            if (z && cache.count) cmd.reload(area.w, area.h, true, false, cmd.depth_va);
            else if (z) cmd.clear_zs = cache.value;
            for (unsigned i = 0; i < pass.draws; ++i)
                emit_textured(cmd, i, area);
            ++windows;
            ++bin_jobs;
            const auto job = tick();
            // On a batch split, prepare the next draw list in the other
            // staging set while the PP finishes this private attachment.
            // A split never queues a display flip. A new copy plan still
            // needs its independent binning job before we retire this pass.
            const bool defer = cmd.mirror ? copy->post : continuing && !copy_plan.bytes && display->hw_queue_scanout;
            bool ok = cmd.run(area.w, area.h, write_z, rgba, cleared ? color_clear.rgba : 0, &jobs);
            if (ok) {
                if (defer && jobs.pending_pp) ok = post_pixels(display, jobs, cmd.mirror != 0, pass.color.mem, pass.zs.mem);
                else ok = cmd.mirror ? jobs.finish() : copy_plan.finish(jobs, area);
            }
            if (cmd.mirror && !posted_cores) frame_map.unmap(FrameMap::kDisplayVa, display->pitch * display->height);
            if (!ok) {
                display->hw_info = "mali400-frame-failed";
                device.ready = false;
                return false;
            }
            tile_us += tick() - job;
            if (cmd.mirror) {
                copy->done = true;
                ++device.mirrored;
            }
            target->linear = true;
            target->count = count;
            if (write_z) {
                cache.linear = true;
                cache.count = count;
                for (unsigned i = 0; i < count; ++i) cache.slots[i].pitch = pitch;
            }
            return true;
        }
    }
    if (!native && vertex.draws && !vertex.run(device, &jobs)) return false;
    // Resolve a change of layout before rebinding a smaller window.
    if (target && target->linear && target->count) {
        target->store();
        target->region = area;
        target->surface = c;
        target->preserve = true;
    }
    if (z && cache.linear && cache.count) cache.store();
    if (z) cache.linear = false;
    for (unsigned y = 0; y < area.h; y += kWindow) {
        for (unsigned x = 0; x < area.w; x += kWindow) {
            const P::Rect r{area.x + x, area.y + y, area.w - x < kWindow ? area.w - x : kWindow,
                            area.h - y < kWindow ? area.h - y : kWindow};
            const unsigned w = (r.w + 15) & ~15u, h = (r.h + 15) & ~15u;
            Coverage coverage;
            if (native) {
                // Direct writeback must also clear every empty tile.
                if (!direct && !vertex.intersects(x, y, w, h)) continue;
                for (unsigned i = 0; i < h / kTileSize; ++i) coverage.rows[i] = (1u << (w / kTileSize)) - 1;
            } else if (!coverage.mark(batch, r.x, r.y, r.w, r.h)) continue;
            Commands cmd{device};
            bool reuse = false;
            if (target && !target->bind(cmd, r, reuse)) {
                target->store();
                target = nullptr;
            }
            const bool previous_z = keep_depth && cache.surface.valid() && cache.rebind(cmd, r);
            if ((global && target && !target->preserve && !reuse) ||
                (keep_depth && write_z && !previous_z && cache.surface.valid()))
                for (unsigned i = 0; i < h / kTileSize; ++i) coverage.rows[i] = (1u << (w / kTileSize)) - 1;
            if (native) cmd.begin(area.w, area.h, nullptr, x, y, w, h);
            else if (global) cmd.begin(area.w, area.h, &coverage, x, y, w, h);
            else cmd.begin(w, h, target && !target->preserve && !reuse ? nullptr : &coverage);
            if (target && (reuse || target->preserve)) {
                cmd.reload(w, h, false, rgba, kTileAperture);
            } else if (!target && !cleared) {
                transfer(c, device.color, r, w * 4, coverage, false);
                cmd.reload(w, h, false, rgba, kColor, native ? x : 0, native ? y : 0);
            }
            if (previous_z) {
                cmd.reload(w, h, true, false, DepthCache::kAperture);
            } else if (z && (native || cache.surface.valid())) {
                cmd.clear_zs = cache.value;
                if (write_z && cache.surface.valid() && !cache.reserve(cmd, r, w * 4, coverage)) cache.store();
            } else if (z) {
                transfer(zs, device.depth, r, w * 4, coverage, false);
                cmd.reload(w, h, true, false, kColor, native ? x : 0, native ? y : 0);
            }
            if (native) {
                // Only this window's tiles occur in either PP stream. Bias
                // the writeback addresses to their global tile coordinates.
                const unsigned offset = (y * w + x) * 4;
                cmd.depth_pitch = w * 4;
                cmd.color_pitch = direct ? c.pitch : w * 4;
                cmd.color_va = direct ? DirectFrame::kVa : cmd.color_va - offset;
                cmd.depth_va -= offset;
                cmd.reuse_bins = binned && cleared && (!z || cache.surface.valid());
                if (custom) cmd.draw_pp(vertex.indices, vertex.cull, pp_aux.va(pp_aux.mem->states[0].custom_state),
                                        VertexJob::kPosition, vertex.va(vertex.mem->elements));
                else cmd.draw(vertex.indices, pass.compare, write_z, vertex.cull, true);
                binned = true;
            } else if (custom) {
                if (global) {
                    const unsigned offset = (y * w + x) * 4;
                    cmd.depth_pitch = cmd.color_pitch = w * 4;
                    cmd.color_va -= offset;
                    cmd.depth_va -= offset;
                    cmd.reuse_bins = binned && previous_mask == cmd.reload_mask;
                    previous_mask = cmd.reload_mask;
                    binned = true;
                }
                if (!cmd.reuse_bins) for (unsigned i = 0; i < (pass.draws ? pass.draws : 1u); ++i) {
                    const auto& b = pass.bounds[i];
                    if (!global && pass.draws && (b.x >= r.x + r.w || b.y >= r.y + r.h ||
                                       b.x + b.w <= r.x || b.y + b.h <= r.y)) continue;
                    emit_textured(cmd, i, global ? area : r);
                }
            } else cmd.triangles(batch.vertices.data(), batch.vertices.size(), r.x, r.y, pass.compare, write_z);
            ++windows;
            if (!cmd.reuse_bins) ++bin_jobs;
            const auto job = tick();
            if (!cmd.run(native || global ? area.w : w, native || global ? area.h : h, write_z, rgba,
                         cleared ? color_clear.rgba : 0, &jobs)) {
                display->hw_info = "mali400-job-failed";
                device.ready = false;
                return false;
            }
            const auto completed = tick();
            tile_us += completed - job;
            if (target) { if (!reuse) ++target->count; }
            else if (!direct) {
                transfer(c, device.color, r, w * 4, coverage, true);
                ++color_readbacks;
            }
            if (write_z && cache.surface.valid()) { if (!previous_z) ++cache.count; }
            else if (write_z) {
                transfer(zs, device.depth, r, w * 4, coverage, true);
                ++cache.readbacks;
            }
            copy_us += tick() - completed;
        }
    }
    if (!jobs.finish()) {
        display->hw_info = "mali400-mmu-failed";
        device.ready = false;
        return false;
    }
    if (direct) ++direct_frames;
    return true;
}

static void reset_pass() {
    large_textures.pending = 0;
    vertex.clear();
    color_clear.surface = {};
    if (pass.custom_pp) for (auto& e : resident) e.pending = false;
    pass.custom_pp = false;
    pass.bank = pass.draws = pass.texture_bytes = pass.next_position = pass.shader_words = 0;
    pass.batch.vertices.clear();
    pass.batch.extra.clear();
}

bool flush(FbDev* display, bool slice_end) {
    if (!slice_end && !release_present(display)) return false;
    return flush_pass(display, slice_end, nullptr);
}

bool flush_pass(FbDev* display, bool slice_end, Writeback* copy, bool continuing) {
    // Large streams split between draws. All vertex inputs, programs and
    // uniforms have already been copied. Only unshared, offscreen BOs can
    // remain pending until presentation or a conflicting access.
    if (slice_end && pass.draws && display->hw_queue_scanout) return true;
    if (slice_end && vertex.draws) {
        for (const auto& t : colors)
            if (t.surface.valid() && RenderPass::same(pass.color, t.surface)) return true;
    }
    if (!vertex.draws && pass.batch.vertices.empty()) {
        // Creating a client buffer may end an otherwise empty command
        // stream. A private, unmapped clear is still valid after that.
        const auto& m = color_clear.surface.mem;
        if (m.size <= kPageBytes || overlaps(m, reinterpret_cast<uintptr_t>(display->pixels), display->fb_bytes))
            color_clear.surface = {};
        return true;
    }
    if (slice_end) ++split_slice;
    const bool ok = execute(display, copy, continuing);
    if (ok) vertex_draws += vertex.draws;
    reset_pass();
    return ok;
}

static bool conflicts(FbDev* display, uintptr_t start, uint64_t bytes) {
    return posted_cores && (overlaps(posted_color, start, bytes) || overlaps(posted_depth, start, bytes) ||
                            (start < uintptr_t(display->pixels) + display->fb_bytes && start + bytes > uintptr_t(display->pixels)));
}

bool resolve(FbDev* display, uintptr_t start, uint64_t bytes) {
    if (conflicts(display, start, bytes) && !finish_present(display)) return false;
    if (pass.draws && (overlaps(pass.color.mem, start, bytes) || overlaps(pass.zs.mem, start, bytes))) ++split_resolve;
    if ((vertex.draws || !pass.batch.vertices.empty()) && (overlaps(pass.color.mem, start, bytes) || overlaps(pass.zs.mem, start, bytes)) &&
        !flush(display)) return false;
    resolve_colors(start, bytes);
    if (overlaps(color_clear.surface.mem, start, bytes)) color_clear.surface = {};
    if (overlaps(depth_cache.surface.mem, start, bytes)) depth_cache.store();
    return true;
}

// Keep a depth reset inside the tile list, in order with surrounding
// geometry. A masked rectangle writes only depth, preserving stencil and
// color. Only exact zero and one bypass the normal clear conversion.
bool append_depth_clear(const P::State& st, const P::Rect& r, float depth) {
    if (!pass.draws || pass.draws == kMaxPpDraws || pass.next_position + 6 > PpAux::kVertices ||
        st.ncolor != 1 || !RenderPass::same(st.color[0], pass.color) || !RenderPass::same(st.zs, pass.zs) ||
        !contains(pass.batch.clip, r) || contains(r, pass.batch.clip) || (depth != 0 && depth != 1))
        return false;
    const float l = r.x, t = r.y, b = r.y + r.h, h = r.x + r.w;
    const Vertex rect[] = {{l, t, depth, 1, {}}, {h, t, depth, 1, {}}, {l, b, depth, 1, {}},
                           {l, b, depth, 1, {}}, {h, t, depth, 1, {}}, {h, b, depth, 1, {}}};
    if (!pass.batch.vertices.append(rect, 6)) return false;
    const unsigned i = pass.draws++;
    auto* state = pp_aux.mem->states[i].custom_state;
    __builtin_memcpy(state, device.job->state, sizeof(Job::state));
    state[2] = cpu_to_le32(kReplaceColor);
    state[3] = cpu_to_le32(1u | (kAlways << 1) | (3u << 4));
    state[15] = cpu_to_le32(address(offsetof(Job, colors)));
    texture_vertex.ranges[i] = {};
    pass.clips[i] = pass.bounds[i] = r;
    pass.positions[i] = pass.next_position;
    pass.next_position += 8;
    pass.starts[i + 1] = pass.batch.vertices.size();
    pass.write_z = true;
    pass.box = pass.batch.clip;
    return true;
}

Result clear(FbDev* display, const P::State& st, const P::Clear& op) {
    const auto& z = st.zs;
    // A 2D compositor replaces the complete clipped color region without
    // binding a depth buffer. Keep that clear on the PP until presentation.
    if (device.ready && !display->pipe_draw && st.ncolor == 1 && !z.valid() && !st.stencil.valid() &&
        op.mask == abi::kPipeClearColor && st.blend[0].color_mask == 15 && P::target_samples(st) == 1 &&
        st.views == 1 && st.color[0].fmt == abi::PipeFmt::kB8G8R8A8Unorm) {
        const auto& c = st.color[0];
        const auto r = st.scissor_en ? st.scissor : P::Rect{0, 0, c.width, c.height};
        uint8_t pixel[16];
        if (!raster32::valid_surface(c) || !r.w || !r.h || r.x >= c.width || r.y >= c.height ||
            r.w > c.width - r.x || r.h > c.height - r.y || r.w % 64 || r.h % kTileSize ||
            c.mem.size <= kPageBytes || overlaps(c.mem, reinterpret_cast<uintptr_t>(display->pixels), display->fb_bytes) ||
            !gpu::sw::sw_pack_clear(abi::PipeFmt::kR8G8B8A8Unorm, op, pixel)) return Result::kDeclined;
        if (!flush_pass(display, false, nullptr) || !finish_present(display)) return Result::kFailed;
        prepare_color_clear(st, op, r);
        color_clear = {c, r, abi::rd_le32(pixel)};
        if (defer_color(display, c, op)) return Result::kSubmitted;
        color_clear.surface = {};
        return Result::kDeclined;
    }
    // Client-mapped depth surfaces can be modified without bo_view.
    // The server only permits such surfaces in its one-page SHM path.
    if (!device.ready || !raster32::valid_surface(z) || z.fmt != abi::PipeFmt::kZ24UnormS8Uint ||
        P::target_samples(st) != 1 || st.stencil.valid() || !(op.mask & abi::kPipeClearDepth) ||
        (!(op.mask & abi::kPipeClearNoMasks) && !st.ds.depth_write) || (op.mask & abi::kPipeClearStencil) ||
        z.mem.size <= kPageBytes) return Result::kDeclined;
    P::Rect r{0, 0, z.width, z.height};
    if (st.scissor_en) {
        const auto& sc = st.scissor;
        if (!sc.w || !sc.h || sc.x >= r.w || sc.y >= r.h || sc.w > r.w - sc.x || sc.h > r.h - sc.y)
            return Result::kDeclined;
        r = sc;
    }
    if (!(op.mask & abi::kPipeClearColor) && append_depth_clear(st, r, op.depth)) {
        ++folded_clear;
        return Result::kSubmitted;
    }
    // A depth-only clear can commute with pending color-only draws. A
    // full replacement of both attachments can discard those draws entirely.
    const bool same = pass.draws && st.ncolor == 1 && RenderPass::same(pass.color, st.color[0]) &&
                      !overlaps(pass.color.mem, z.mem.vram, z.mem.size) && contains(r, pass.batch.clip);
    const bool fold = same && !pass.zs.valid() && !(op.mask & abi::kPipeClearColor);
    const bool replace = same && (op.mask & abi::kPipeClearColor) &&
                         ((op.mask & abi::kPipeClearNoMasks) || st.blend[0].color_mask == 15) &&
                         (!pass.write_z || RenderPass::same(pass.zs, z));
    if (replace) {
        ++replaced_clear;
        reset_pass();
    } else if (fold) {
        ++folded_clear;
    } else {
        if (pass.draws) ++split_clear;
        if (!flush_pass(display, false, nullptr)) return Result::kFailed;
    }
    // A full depth reset only replaces the cached clear value. No
    // pixels from the outstanding pass need to be imported in this case.
    auto& cache = depth_cache;
    if (posted_cores) {
        bool wait = !RenderPass::same(z, cache.surface) || !contains(cache.region, r) || !contains(r, cache.region);
        if (op.mask & abi::kPipeClearColor) {
            for (unsigned i = 0; i < st.ncolor; ++i) {
                const auto& c = st.color[i];
                for (const auto& t : colors)
                    if (overlaps(t.surface.mem, c.mem.vram, c.mem.size) &&
                        !(RenderPass::same(t.surface, c) && contains(r, t.region) &&
                          ((op.mask & abi::kPipeClearNoMasks) || st.blend[i].color_mask == 15))) wait = true;
            }
        }
        if (wait && !finish_present(display)) return Result::kFailed;
    }
    if (!(op.mask & abi::kPipeClearColor) && RenderPass::same(z, cache.surface) &&
        !contains(r, cache.region) && cache.clear_rect(r, gpu::sw::unorm24(op.depth)))
        return Result::kSubmitted;
    uint32_t stencil;
    if (RenderPass::same(z, cache.surface) && contains(cache.region, r) && contains(r, cache.region)) {
        stencil = cache.value;
    } else {
        cache.store();
        if (!uniform_stencil(z, r, stencil)) return Result::kDeclined;
    }
    // Other aspects use the same packing and write masks as software draws.
    if (!fold) color_clear.surface = {};
    prepare_color_clear(st, op, r);
    if (op.mask & abi::kPipeClearColor) {
        P::Clear color = op;
        color.mask &= ~abi::kPipeClearDepth;
        const auto& c = st.color[0];
        uint8_t pixel[16];
        if (st.ncolor == 1 && c.width == z.width && c.height == z.height &&
            (c.fmt == abi::PipeFmt::kB8G8R8A8Unorm || c.fmt == abi::PipeFmt::kR8G8B8A8Unorm) &&
            ((op.mask & abi::kPipeClearNoMasks) || st.blend[0].color_mask == 15) &&
            gpu::sw::sw_pack_clear(abi::PipeFmt::kR8G8B8A8Unorm, color, pixel))
            color_clear = {c, r, abi::rd_le32(pixel)};
        if ((!color_clear.surface.valid() || !defer_color(display, c, color)) &&
            !gpu::sw::sw_pipe_clear(nullptr, UINT64_MAX, st, color)) return Result::kFailed;
    }
    cache.surface = z;
    cache.region = r;
    cache.value = (stencil & 0xff000000u) | gpu::sw::unorm24(op.depth);
    cache.count = 0;
    return Result::kSubmitted;
}

// Accept a cleared pass only when all of its geometry can remain in
// GP output buffers through binning. Unsupported state uses shared T&L.
bool shade(const P::State& st, const P::Draw& draw, const S::Io& input) {
    const auto& c = st.color[0];
    const auto& area = color_clear.region;
    const auto& vp = st.vp;
    const bool z = st.ds.depth_test && st.zs.valid();
    const auto depth = z ? st.zs : P::Surface{};
    const auto func = z ? st.ds.depth_func : abi::PipeCompare::kAlways;
    const bool write = z && st.ds.depth_write;
    if (!vertex.ready || !pass.batch.vertices.empty() || !st.vs_ir || !gpu::sw::can_prepare_triangles(st, draw) ||
        !RenderPass::same(c, color_clear.surface) || !area.w || !area.h || area.w > 4096 || area.h > 4096 ||
        (z && (depth_cache.count || !RenderPass::same(depth, depth_cache.surface) || !contains(depth_cache.region, area))) ||
        (st.rs.flags & abi::kPipeRsTwoSide) || input.interp == S::Interp::kNoPerspective ||
        vertex.draws == VertexJob::kDraws) return false;
    const auto sc = st.scissor_en ? st.scissor : P::Rect{0, 0, c.width, c.height};
    if (sc.x != area.x || sc.y != area.y || sc.w != area.w || sc.h != area.h || !(vp.w > 0 && (vp.h > 0 || vp.h < 0) &&
        vp.znear >= 0 && vp.znear <= 1 && vp.zfar >= 0 && vp.zfar <= 1)) return false;
    namespace fm = gpu::fmath;
    const float x0 = fm::max(0, fm::ceil(vp.x - 0.5f) - area.x);
    const float y0 = fm::max(0, fm::ceil(fm::min(vp.y, vp.y + vp.h) - 0.5f) - area.y);
    const float x1 = fm::min(float(area.w), fm::ceil(vp.x + vp.w - 0.5f) - area.x);
    const float y1 = fm::min(float(area.h), fm::ceil(fm::max(vp.y, vp.y + vp.h) - 0.5f) - area.y);
    if (!(x0 < x1 && y0 < y1)) return false;
    const P::Rect clip{uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0)};
    const bool ccw = st.rs.flags & abi::kPipeRsFrontCcw;
    uint32_t cull = 0;
    if (st.rs.cull == abi::PipeCull::kBack) cull = ccw ? 0x20000 : 0x40000;
    if (st.rs.cull == abi::PipeCull::kFront) cull = ccw ? 0x40000 : 0x20000;
    if (st.rs.cull == abi::PipeCull::kFrontAndBack) return false;
    if (vertex.draws && (vertex.cull != cull || !RenderPass::same(pass.zs, depth) || pass.compare != func ||
        pass.write_z != write || !contains(vertex.clip, clip) || !contains(clip, vertex.clip))) return false;
    const bool flat = input.interp == S::Interp::kFlat ||
                      (input.sem == S::Sem::kColor && (st.rs.flags & abi::kPipeRsFlatShade));
    static mali::Inputs in;
    static gp::Compiler variants[2];
    auto& compiler = variants[flat];
    auto& cache = vertex.resident;
    P::GeometryKey key;
    const bool cacheable = key.capture(st, draw, flat) &&
                           (vertex.draws < cache.size() || cache.resize(vertex.draws + 1));
    auto* entry = vertex.draws < cache.size() ? &cache[vertex.draws] : nullptr;
    const bool hit = cacheable && entry->valid && entry->key == key;
    gp::AttributeBounds measured;
    if (!hit && (!in.prepare(st, draw, flat, VertexJob::kCapacity - vertex.indices) ||
                 !measured.measure(in, flat) || !vertex.reserve(device, in.data.size() * sizeof(float)))) return false;
    const auto& attributes = hit ? entry->attributes : measured;
    const unsigned n = hit ? entry->vertices : in.data.size() / (attributes.attribs * 4);
    if (n > VertexJob::kCapacity - vertex.vertices || !compiler.compile(st, attributes, input, flat, area) ||
        !vertex.fits(compiler)) return false;
    if (!vertex.draws) {
        pass.color = c;
        pass.zs = depth;
        pass.compare = func;
        pass.write_z = write;
        pass.box = pass.batch.clip = area;
        vertex.cull = cull;
        vertex.clip = clip;
    }
    for (unsigned k = 0; k < 2; ++k) vertex.bounds[vertex.draws][k] = compiler.bounds[k];
    if (hit) {
        vertex.indices += entry->indices;
        ++vertex.hits;
    } else {
        for (unsigned i : in.indices) vertex.mem->elements[vertex.indices++] = abi::cpu_to_le16(vertex.vertices + i);
        if (entry) {
            if (!cacheable || !entry->valid || entry->vertices != n || entry->attributes.attribs != attributes.attribs ||
                entry->indices != in.indices.size()) cache.resize(vertex.draws + 1);
            entry->valid = cacheable;
            if (cacheable) {
                entry->key = key;
                entry->attributes = measured;
                entry->vertices = n;
                entry->indices = in.indices.size();
            }
        }
        ++vertex.uploads;
    }
    vertex.append(compiler.program, compiler.words, compiler.nwords, hit ? nullptr : in.data.data(), attributes.attribs, n);
    return true;
}

Result raster(FbDev* display, const P::State& st, const P::Draw& draw) {
    // A finished image can catch an earlier vblank while we are still
    // preparing draws for the next one. Never wait here for either engine.
    if (frames.ready && !frames.submit(display, false)) return Result::kFailed;
    if (posted_cores && posted_display && frames.active() && !(pass.draws & 1u) &&
        (!frames.queued || (display->hw_scanout_pending && !display->hw_scanout_pending(display)))) {
        bool done = true;
        for (unsigned i = 0; i < posted_cores; ++i)
            done &= (device.read(kPpInterrupt + i * kPixelStride) & 1u) != 0;
        if (done && !finish_present(display)) return Result::kFailed;
    }
    using F = abi::PipeFmt;
    const auto& c = st.color[0];
    const bool rgba = c.fmt == F::kR8G8B8A8Unorm, z = st.ds.depth_test && st.zs.valid();
    const auto& blend = st.blend[0];
    if (!device.ready || !st.fs_ir || st.ncolor != 1 || !raster32::valid_surface(c) ||
        (!rgba && c.fmt != F::kB8G8R8A8Unorm) || blend.logic || blend.dual_source() ||
        st.ds.stencil || st.ds.bounds || (z && (!raster32::valid_surface(st.zs) || st.zs.fmt != F::kZ24UnormS8Uint ||
        st.zs.width != c.width || st.zs.height != c.height))) return Result::kDeclined;

    S::SimpleFragment fs;
    const bool fast_simple = !blend.enable && blend.color_mask == 15 &&
                             fs.match(*st.fs_ir) && fs.sampler == S::kNoRel;
    if (fast_simple) {
        if (shade(st, draw, st.fs_ir->inputs[fs.input])) return Result::kSubmitted;
        if (vertex.draws && !flush(display)) return Result::kFailed;
        gpu::sw::RasterBatch batch;
        batch.input = fs.input;
        batch.limit = kMaxVertices;
        P::Rect box;
        if (!gpu::sw::prepare_triangles(st, draw, batch)) return Result::kDeclined;
        if (batch.vertices.empty()) return Result::kEmpty;
        if (!raster32::bounds(batch, box) ||
            box.x + box.w > c.width || box.y + box.h > c.height) return Result::kDeclined;

        const auto& clip = batch.clip;
        if (clip.w > 4096 || clip.h > 4096) return Result::kDeclined;
        for (const auto& v : batch.vertices) {
            if (!(v.x >= float(clip.x + clip.w) - 4096 && v.x < float(clip.x) + 4096 &&
                  v.y >= float(clip.y + clip.h) - 4096 && v.y < float(clip.y) + 4096 &&
                  v.inv_w > 0 && gpu::fmath::isfinite(v.inv_w))) return Result::kDeclined;
        }
        const P::Surface depth = z ? st.zs : P::Surface{};
        const auto func = z ? st.ds.depth_func : abi::PipeCompare::kAlways;
        const bool write = z && st.ds.depth_write;
        auto& vertices = pass.batch.vertices;
        if (!vertices.empty() && !pass.compatible(c, depth, func, write, batch) && !flush(display)) return Result::kFailed;
        if (vertices.empty()) {
            pass.color = c;
            pass.zs = depth;
            pass.compare = func;
            pass.write_z = write;
            pass.custom_pp = false;
            pass.box = box;
            pass.batch.clip = clip;
            vertices = static_cast<gpu::Vec<Vertex>&&>(batch.vertices);
        } else {
            if (!vertices.append(batch.vertices.data(), batch.vertices.size())) return Result::kDeclined;
            auto& r = pass.box;
            const unsigned x1 = r.x + r.w > box.x + box.w ? r.x + r.w : box.x + box.w;
            const unsigned y1 = r.y + r.h > box.y + box.h ? r.y + r.h : box.y + box.h;
            if (box.x < r.x) r.x = box.x;
            if (box.y < r.y) r.y = box.y;
            r.w = x1 - r.x;
            r.h = y1 - r.y;
        }
        ++host_draws;
        return Result::kSubmitted;
    }

    auto decline = [&](const char* why) {
        display->pipe_reason = why;
        return Result::kDeclined;
    };
    // Programmable PP fragment shader + textured + alpha-blended 3D path
    uint32_t tmp_blend[3]{};
    if (!pp::pack_blend_words(blend, st.blend_color, tmp_blend)) return decline("mali400: blend");

    gpu::sw::RasterBatch batch;
    // Batched draws upload code and uniforms before returning. Borrow
    // cached code directly and keep pass.fs for the deferred single draw.
    static pp::CompiledFragment scratch;
    const auto* cached = find_pp_shader(st.raster_fs ? st.raster_fs : st.fs);
    const auto& compiled = cached ? cached->compiled : scratch;
    const P::DrawConstant constants{st, draw};
    if (!cached && !pp::compile_fragment(*st.fs_ir, scratch, false, &constants)) {
        // An inactive branch can hide indirect indexing and dynamic loops.
        // Only specialize after the ordinary compiler has declined a draw.
        S::Module variant;
        unsigned split = 0;
        if (!S::specialize_fragment(*st.fs_ir, variant, P::DrawConstant{st, draw, &split})) {
            if (split && gpu::sw::can_prepare_triangles(st, draw)) display->pipe_raster_prefix = split;
            return decline("mali400: shader");
        }
        P::prune_zero_samples(variant, constants);
        if (!pp::compile_fragment(variant, scratch) && !pp::compile_fragment(variant, scratch, true))
            return decline("mali400: specialized shader");
        if (variant.inputs.empty() || variant.inputs.size() > gpu::sw::kMaxRasterInputs ||
            compiled.varying_count != variant.inputs.size()) return decline("mali400: specialized inputs");
        unsigned j = 0;
        for (const auto& input : variant.inputs) {
            const auto& original = st.fs_ir->inputs;
            while (j < original.size() && (original[j].sem != input.sem || original[j].index != input.index)) ++j;
            if (j == original.size()) return decline("mali400: specialized input link");
            batch.selection[batch.selected++] = j++;
        }
    }
    if (compiled.varying_count > gpu::sw::kMaxRasterInputs) return decline("mali400: varyings");
    if (!display->pipe_draw && !compiled.texture_count && !blend.enable) return decline("mali400: no texture");
    if (compiled.uses_fragcoord || st.fs_ir->outputs.size() != 1)
        return decline("mali400: fragment state");
    uint16_t fp16_u[pp::kMaxUniformVec4s * 4]{};
    P::Texture bound_tex[pp::kMaxTextures]{};
    P::Sampler bound_samp[pp::kMaxTextures]{};
    uint8_t alpha_ref = 0;
    unsigned large = 0;
    if (!pp::alpha_reference(compiled, st, alpha_ref) ||
        !collect_fs_uniforms_and_tex(st, compiled, fp16_u, bound_tex, bound_samp, &large))
        return decline("mali400: unsupported uniforms or texture");
    if (!pp_aux.ensure(device)) return decline("mali400: DMA exhausted");

    batch.vertices.swap(texture_vertex.vertices);
    batch.extra.swap(texture_vertex.extra);
    batch.vertices.clear();
    batch.extra.clear();
    batch.limit = PpAux::kVertices;
    // Collect all inputs so a flat colour (replicated at each vertex)
    // can coexist with perspective-correct texture coordinates.
    // The shared geometry path expands aliased points into two triangles.
    // All four corners have the same W, so PointCoord is affine even on
    // hardware that always applies perspective correction.
    const bool points = draw.prim == abi::PipePrim::kPoints &&
                        !(st.rs.flags & (abi::kPipeRsPointSmooth | abi::kPipeRsOffsetPoint));
    // The shared triangle expander bakes polygon offset into vertex Z.
    // Keep the usual filled-triangle restrictions and leave bias off in PP.
    if (!gpu::sw::can_prepare_triangles(st, draw, true, points) ||
        (!batch.selected && compiled.varying_count != st.fs_ir->inputs.size()))
        return decline("mali400: primitive state");
    batch.prims = true;
    batch.clip_to_view = true;
    const auto begin = tick();
#ifdef MALI_DISABLE_TEXTURE_GP
    constexpr bool use_gp = false;
#else
    const bool use_gp = !points && !(st.rs.flags & abi::kPipeRsOffsetFill) &&
                        texture_vertex.prepare(st, draw, compiled, batch);
#endif
    if (!use_gp && !gpu::sw::prepare_triangles(st, draw, batch)) return decline("mali400: geometry");
    vertex_us += tick() - begin;
    if (batch.vertices.empty()) return Result::kEmpty;
    if (!use_gp && compiled.varying_count > 1 &&
        batch.extra.size() < batch.vertices.size() * (compiled.varying_count - 1u) * 4u)
        return decline("mali400: missing varyings");
    for (unsigned i = 0; i < compiled.varying_count; ++i)
        if (compiled.varying_inputs[i] != i || (!points && batch.inputs[i].np && !batch.inputs[i].flat))
            return decline("mali400: interpolation");
    P::Rect box;
    if (!raster32::bounds(batch, box)) return Result::kEmpty;
    if (box.x + box.w > c.width || box.y + box.h > c.height) return decline("mali400: bounds");

    const auto& clip = batch.clip;
    if (clip.w > 4096 || clip.h > 4096) return decline("mali400: coordinates");
    for (const auto& v : batch.vertices) {
        if (!(v.x >= float(clip.x + clip.w) - 4096 && v.x < float(clip.x) + 4096 &&
              v.y >= float(clip.y + clip.h) - 4096 && v.y < float(clip.y) + 4096 &&
              v.inv_w > 0 && gpu::fmath::isfinite(v.inv_w))) return decline("mali400: vertex");
    }

    // Each draw owns its shader, uniforms, texture snapshot and varying
    // range. The PLBU can then bin all draws for a tile in submission order.
    const auto depth = z ? st.zs : P::Surface{};
    const auto& previous = pass.batch.clip;
    const unsigned positions = use_gp ? texture_vertex.size() : batch.vertices.size();
    const bool space = pass.draws < kMaxPpDraws && pass.next_position + positions <= PpAux::kVertices &&
                       pass.shader_words + pp::Program::kMaxWords <= PpAux::kShaderWords;
    bool join = pass.draws && space && RenderPass::same(c, pass.color) &&
                (!z || !pass.zs.valid() || RenderPass::same(depth, pass.zs)) && contains(previous, clip);
    if (!join && pass.draws) {
        if (!space) ++split_limit;
        else ++split_state;
    }
    const bool fits = join;
    uint32_t used = pass.texture_bytes;
    for (unsigned i = 0; join && i < compiled.texture_count; ++i)
        if (!(large & (1u << i))) join = texture(bound_tex[i], bound_samp[i], used, nullptr);
    if (fits && !join && large_textures.extend(display, pass.bank)) {
        ++pass.bank;
        pass.texture_bytes = 0;
        join = true;
    }
    if (fits && !join) ++split_tex;
    if (!join && (vertex.draws || !pass.batch.vertices.empty()) &&
        !flush_pass(display, false, nullptr, true)) return Result::kFailed;
    unsigned addresses[pp::kMaxTextures]{};
    if (large && !large_textures.reserve(display, large, bound_tex, bound_samp, addresses))
        return decline("mali400: large textures");
    const unsigned first = pass.next_position;
    pass.bounds[pass.draws] = box;
    pass.clips[pass.draws] = clip;
    if (use_gp) batch.clip = texture_vertex.grid;
    // PLBU indexed destination addresses must be 64-byte aligned.
    pass.positions[pass.draws] = first;
    pass.next_position = (first + positions + 3u) & ~3u;
    if (join) {
        const auto& r = pass.box;
        const auto x1 = r.x + r.w > box.x + box.w ? r.x + r.w : box.x + box.w;
        const auto y1 = r.y + r.h > box.y + box.h ? r.y + r.h : box.y + box.h;
        if (r.x < box.x) box.x = r.x;
        if (r.y < box.y) box.y = r.y;
        box.w = x1 - box.x;
        box.h = y1 - box.y;
    }
    pass.color = c;
    // Every render state carries its own compare and write enable.
    // The PP writeback must retain depth if any draw updated it.
    if (!join || z) pass.zs = depth;
    pass.compare = z ? st.ds.depth_func : abi::PipeCompare::kAlways;
    const bool draw_write = z && st.ds.depth_write;
    pass.write_z = (join && pass.write_z) || draw_write;
    pass.custom_pp = true;
    pass.alpha_ref = alpha_ref;
    pass.blend = blend;
    for (unsigned k = 0; k < 4u; ++k) pass.blend_color[k] = st.blend_color[k];
    for (unsigned k = 0; k < uint32_t(compiled.uniform_vec4s) * 4u; ++k) pass.fp16_uniforms[k] = fp16_u[k];
    pass.tex_count = compiled.texture_count;
    for (unsigned k = 0; k < compiled.texture_count; ++k) {
        pass.tex[k] = bound_tex[k];
        pass.samp[k] = bound_samp[k];
    }
    pass.box = box;
    auto prior = static_cast<gpu::sw::RasterBatch&&>(pass.batch);
    pass.batch = static_cast<gpu::sw::RasterBatch&&>(batch);
    const auto upload = tick();
    if (use_gp) texture_vertex.append(st, first, compiled.varying_count);
    else texture_vertex.ranges[pass.draws] = {};
    if (!prepare_custom_pp(compiled, draw_write, use_gp, first, large ? addresses : nullptr)) {
        reset_pass();
        return Result::kFailed;
    }
    upload_us += tick() - upload;
    if (join) {
        if (!prior.vertices.append(pass.batch.vertices.data(), pass.batch.vertices.size())) {
            reset_pass();
            return Result::kFailed;
        }
        pass.batch.vertices.swap(texture_vertex.vertices);
        pass.batch.extra.swap(texture_vertex.extra);
        pass.batch = static_cast<gpu::sw::RasterBatch&&>(prior);
    } else {
        prior.vertices.swap(texture_vertex.vertices);
        prior.extra.swap(texture_vertex.extra);
    }
    pass.starts[++pass.draws] = pass.batch.vertices.size();
    if ((display->pipe_draw || c.mem.size <= kPageBytes || (z && depth.mem.size <= kPageBytes) ||
         overlaps(c.mem, reinterpret_cast<uintptr_t>(display->pixels), display->fb_bytes)) &&
        !flush(display)) return Result::kFailed;
    ++pp_draws;
    if (compiled.texture_count) ++textured;
    if (compiled.texture_count > 1) ++multitex;
    if (blend.enable) ++blended;
    return Result::kSubmitted;
}

bool triangle_covers(unsigned x, unsigned y) {
    return x >= 2 && y >= 2 && x + y < 15;
}

bool pixel_matches(uint32_t pixel, unsigned x, unsigned y, uint32_t clear) {
    if (!triangle_covers(x, y)) return pixel == clear;

    // The triangle legs span 12 pixels. Use twice the barycentric numerators for pixel centres.
    const unsigned green = 2 * (x - 2) + 1, blue = 2 * (y - 2) + 1;
    const unsigned weights[] = {24 - green - blue, green, blue};
    if ((pixel >> 24) != 255) return false;
    for (unsigned channel = 0; channel < 3; ++channel) {
        const unsigned actual = (pixel >> (8 * channel)) & 0xff;
        const unsigned expected = (weights[channel] * 255 + 12) / 24;
        if (actual + 1 < expected || actual > expected + 1) return false;
    }
    return true;
}

bool depth_matches(uint32_t sample, unsigned x, unsigned y) {
    if (!triangle_covers(x, y)) return sample == 0x00ffffff;
    return sample == 0x003fffff || sample == 0x00400000; // Z=1/4, allowing UNORM rounding.
}

// Use separate submissions to catch stale color, depth or page tables.
bool verify(Mali400& gpu) {
    auto& ring = *gpu.io;
    if (!gpu.reset_engines(ring) || !gpu.flush_l2(ring) || !gpu.allocate(ring)) return false;
    gpu.write(kL2 + 0x1c, 3);
    gpu.write(kL2 + 0x18, 0x1c);
    init_job(*gpu.job);
    if (!verify_present(gpu)) return false;
    usr::KlogLine(ring).s("[mali400] copy test partial=").u(partial_height);
    vertex.ready = vertex.verify(gpu);
    usr::KlogLine(ring).s("[mali400] vertex processor=").u(vertex.ready);
    constexpr uint32_t clear = 0xc35a5a5au;
    // Exercise both writeback units, a gap in the tile list, channel
    // order and a nonzero clear stencil before enabling rasterization.
    Coverage sparse;
    sparse.rows[0] = 5;
    Commands pair{gpu};
    pair.begin(48, 16, &sparse);
    pair.clear_zs = 0xa53fffffu;
    if (!pair.run(48, 16, true, false, 0xff123456u)) return false;
    for (unsigned i = 0; i < 48 * 16; ++i) {
        const bool active = i % 48 / 16 != 1;
        if (abi::rd_le32(gpu.color + 4 * i) != (active ? 0xff563412u : 0u) ||
            abi::rd_le32(gpu.depth + 4 * i) != (active ? pair.clear_zs : 0u)) return false;
    }
    Commands first{gpu};
    first.begin(16, 16);
    if (!first.run(16, 16, true, true, clear)) return false;
    for (unsigned i = 0; i < 256; ++i)
        if (abi::rd_le32(gpu.color + 4 * i) != clear || abi::rd_le32(gpu.depth + 4 * i) != 0xffffff) return false;
    for (unsigned i = 0; i < 256; ++i) abi::wr_le32(gpu.depth + 4 * i, (i << 24) | 0xffffffu);
    Vertex v[] = {{14, 2, 0.25f, 1, {0, 1, 0, 1}}, {2, 2, 0.25f, 1, {1, 0, 0, 1}},
                  {2, 14, 0.25f, 1, {0, 0, 1, 1}}};
    for (unsigned pass = 0; pass < 2; ++pass) {
        Commands cmd{gpu};
        cmd.begin(16, 16);
        cmd.reload(16, 16, false, true);
        cmd.reload(16, 16, true, false);
        cmd.triangles(v, 3, 0, 0, abi::PipeCompare::kLess, true);
        if (!cmd.run(16, 16, true, true)) return false;
        unsigned pixels = 0, depth = 0;
        for (unsigned i = 0; i < 256; ++i) {
            pixels += pixel_matches(abi::rd_le32(gpu.color + 4 * i), i % 16, i / 16, clear);
            const uint32_t zs = abi::rd_le32(gpu.depth + 4 * i);
            depth += (zs >> 24) == i && depth_matches(zs & 0xffffffu, i % 16, i / 16);
        }
        usr::KlogLine(ring).s("[mali400] pass=").u(pass).s(" color=").u(pixels).s("/256 depth=").u(depth)
            .s("/256 sample=").x(abi::rd_le32(gpu.color + 340), 8).s(" z=").x(abi::rd_le32(gpu.depth + 340), 8)
            .s(" outside=").x(abi::rd_le32(gpu.color), 8).s(" z=").x(abi::rd_le32(gpu.depth), 8);
        if (pixels != 256 || depth != 256) return false;
        for (auto& vert : v) {
            vert.z = 0.75f;
            vert.value[0] = vert.value[2] = 0;
            vert.value[1] = 1;
        }
    }
    return true;
}

void discard_host(FbDev* dev, uintptr_t start, uint64_t bytes) {
    if (conflicts(dev, start, bytes)) (void)finish_present(dev);
    // The other attachment can survive this buffer's release.
    if ((vertex.draws || pass.draws) && (overlaps(pass.color.mem, start, bytes) || overlaps(pass.zs.mem, start, bytes)))
        (void)flush(dev);
    if (overlaps(color_clear.surface.mem, start, bytes)) color_clear.surface = {};
    discard_colors(start, bytes);
    if (overlaps(depth_cache.surface.mem, start, bytes)) depth_cache.discard();
}

// ============================================================================
// Programmable GPU pipe_draw, pipe_clear, pipe_caps, and sys BO management
// ============================================================================

namespace {

bool resolve_mem_host(const FbDev* display, P::Mem& m) {
    if (!m.size) return true;
    uint8_t* p = device.resolve_cpu(display, m.vram, m.size);
    if (!p) return false;
    m.vram = reinterpret_cast<uintptr_t>(p);
    return true;
}

bool translate_state_to_host(const FbDev* display, const P::State& st, const P::Draw& draw,
                             const pp::CompiledFragment& fs, P::State& out) {
    out = st;
    if (out.ncolor > 0u && out.color[0].valid() && !resolve_mem_host(display, out.color[0].mem)) return false;
    if (out.zs.valid() && !resolve_mem_host(display, out.zs.mem)) return false;
    for (uint32_t i = 0u; i < out.nattrib; ++i) {
        const uint32_t slot = out.attrib[i].slot;
        if (slot >= P::kMaxVertexBuffers) return false;
        if (out.vb[slot].mem.size) {
            uint8_t* p = device.resolve_cpu(display, st.vb[slot].mem.vram, st.vb[slot].mem.size);
            if (!p) return false;
            out.vb[slot].mem.vram = reinterpret_cast<uintptr_t>(p);
        }
    }
    if (draw.indexed && !resolve_mem_host(display, out.ib.mem)) return false;
    for (uint32_t stage = 0u; stage <= P::kStageFs; ++stage) {
        for (uint32_t b = 0u; b < P::kMaxCbufs; ++b) {
            auto& cb = out.cb[stage][b];
            if (!cb.cpu && cb.mem.size) {
                uint8_t* p = device.resolve_cpu(display, cb.mem.vram, cb.mem.size);
                if (!p) return false;
                cb.mem.vram = reinterpret_cast<uintptr_t>(p);
                cb.cpu = p;
            }
        }
    }
    for (uint8_t i = 0u; i < fs.texture_count; ++i) {
        const uint8_t unit = fs.tex_units[i];
        if (unit >= P::kMaxUnits || !out.tex[P::kStageFs][unit].bound()) return false;
        if (!resolve_mem_host(display, out.tex[P::kStageFs][unit].tex.mem)) return false;
    }
    return true;
}

bool resolve_fs_program(const P::State& st, pp::CompiledFragment& out) {
    if (const auto* cached = find_pp_shader(st.fs)) {
        out = cached->compiled;
        return true;
    }
    if (st.fs_ir && pp::compile_fragment(*st.fs_ir, out)) return true;
    return false;
}

// GPU-side GP vertex + programmable PP fragment draw (supports 0..4 varyings, textures, uniforms, alpha blend).
bool shade_custom(const P::State& st, const P::Draw& draw, const pp::CompiledFragment& fs,
                  const uint16_t fp16_u[pp::kMaxUniformVec4s * 4],
                  const P::Texture bound_tex[pp::kMaxTextures],
                  const P::Sampler bound_samp[pp::kMaxTextures]) {
    if (!vertex.ready || !st.vs_ir || !st.fs_ir || fs.varying_count > gp::Compiler::kMaxVaryings) return false;
    if (st.gs || st.gs_ir || st.tcs || st.tcs_ir || st.tes || st.tes_ir || st.so.nbuf || st.views != 1u ||
        draw.prim < abi::PipePrim::kTriangles || draw.prim > abi::PipePrim::kPolygon ||
        st.rs.poly_front != abi::PipePolyMode::kFill || st.rs.poly_back != abi::PipePolyMode::kFill ||
        (st.rs.flags & (abi::kPipeRsDiscard | abi::kPipeRsPolyStipple | abi::kPipeRsDepthClamp |
                        abi::kPipeRsOffsetFill | abi::kPipeRsTwoSide)) ||
        P::target_samples(st) != 1u || !(st.ms.mask & 1u) || st.ms.alpha_to_coverage || st.ms.alpha_to_one ||
        st.rs.cull == abi::PipeCull::kFrontAndBack || st.count_stats) return false;

    const auto& c = st.color[0];
    const auto& vp = st.vp;
    if (!(vp.w > 0 && (vp.h > 0 || vp.h < 0) && vp.znear >= 0 && vp.znear <= 1 && vp.zfar >= 0 && vp.zfar <= 1))
        return false;

    const P::Rect area = st.scissor_en ? st.scissor : P::Rect{0, 0, c.width, c.height};
    if (!area.w || !area.h || area.x + area.w > c.width || area.y + area.h > c.height ||
        area.w > 4096 || area.h > 4096) return false;

    namespace fm = gpu::fmath;
    const float x0 = fm::max(0, fm::ceil(vp.x - 0.5f) - area.x);
    const float y0 = fm::max(0, fm::ceil(fm::min(vp.y, vp.y + vp.h) - 0.5f) - area.y);
    const float x1 = fm::min(float(area.w), fm::ceil(vp.x + vp.w - 0.5f) - area.x);
    const float y1 = fm::min(float(area.h), fm::ceil(fm::max(vp.y, vp.y + vp.h) - 0.5f) - area.y);
    if (!(x0 < x1 && y0 < y1)) return false;
    const P::Rect clip{uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0)};

    S::Io inputs[gp::Compiler::kMaxVaryings]{};
    bool any_flat = false;
    for (uint8_t i = 0u; i < fs.varying_count; ++i) {
        const uint8_t idx = fs.varying_inputs[i];
        if (idx >= st.fs_ir->inputs.size()) return false;
        inputs[i] = st.fs_ir->inputs[idx];
        if (inputs[i].interp == S::Interp::kNoPerspective) return false;
        if (inputs[i].interp == S::Interp::kFlat ||
            (inputs[i].sem == S::Sem::kColor && (st.rs.flags & abi::kPipeRsFlatShade))) {
            any_flat = true;
        }
    }
    // Mixed flat + smooth varyings across multiple slots need per-slot provoking; fall back to SW VS if mixed.
    if (any_flat && fs.varying_count > 1u) {
        for (uint8_t i = 0u; i < fs.varying_count; ++i) {
            const bool f = inputs[i].interp == S::Interp::kFlat ||
                           (inputs[i].sem == S::Sem::kColor && (st.rs.flags & abi::kPipeRsFlatShade));
            if (!f) return false;
        }
    }

    const bool ccw = (st.rs.flags & abi::kPipeRsFrontCcw) != 0u;
    uint32_t cull = 0u;
    if (st.rs.cull == abi::PipeCull::kBack) cull = ccw ? 0x20000u : 0x40000u;
    if (st.rs.cull == abi::PipeCull::kFront) cull = ccw ? 0x40000u : 0x20000u;

    static mali::Inputs in;
    static gp::Compiler custom_compiler;
    gp::AttributeBounds measured;
    const uint32_t max_verts = fs.varying_count ? (kDmaSize / (fs.varying_count * 16u)) : VertexJob::kCapacity;
    const uint32_t limit = max_verts < VertexJob::kCapacity ? max_verts : VertexJob::kCapacity;
    if (!in.prepare(st, draw, any_flat, limit) || !measured.measure(in, any_flat)) return false;
    const unsigned n = in.data.size() / (measured.attribs * 4u);
    if (n > limit || !vertex.reserve(device, in.data.size() * sizeof(float))) return false;
    if (!custom_compiler.compile_multi(st, measured, inputs, fs.varying_count, any_flat, area) ||
        !vertex.fits(custom_compiler)) return false;
    if (!pp_aux.ensure(device)) return false;

    const bool z = st.ds.depth_test && st.zs.valid();
    pass.color = c;
    pass.zs = z ? st.zs : P::Surface{};
    pass.compare = z ? st.ds.depth_func : abi::PipeCompare::kAlways;
    pass.write_z = z && st.ds.depth_write;
    pass.custom_pp = true;
    pass.fs = fs;
    pass.blend = st.blend[0];
    for (unsigned k = 0; k < 4u; ++k) pass.blend_color[k] = st.blend_color[k];
    for (unsigned k = 0; k < uint32_t(fs.uniform_vec4s) * 4u; ++k) pass.fp16_uniforms[k] = fp16_u[k];
    pass.tex_count = fs.texture_count;
    for (unsigned k = 0; k < fs.texture_count; ++k) {
        pass.tex[k] = bound_tex[k];
        pass.samp[k] = bound_samp[k];
    }
    pass.box = pass.batch.clip = area;
    vertex.cull = cull;
    vertex.clip = clip;
    for (unsigned k = 0; k < 2u; ++k) vertex.bounds[0][k] = custom_compiler.bounds[k];
    for (unsigned i : in.indices) vertex.mem->elements[vertex.indices++] = abi::cpu_to_le16(i);
    ++vertex.uploads;
    vertex.append(custom_compiler.program, custom_compiler.words, custom_compiler.nwords,
                  in.data.data(), measured.attribs, n, fs.varying_count, PpAux::kVaryingVa);
    return true;
}

} // namespace

bool mali_sys_take(FbDev* self, uint64_t bytes, uint64_t& off, uint8_t*& cpu) {
    if (!device.ready || !bytes) return false;
    if (self->sys_limit && (bytes > self->sys_limit || self->sys_used > self->sys_limit - bytes)) return false;
    uint64_t actual = 0;
    if (!device.sys_take(bytes, off, cpu, actual)) return false;
    self->sys_used += actual;
    return true;
}

void mali_sys_give(FbDev* self, uint64_t off) {
    const uint64_t sz = device.sys_give(off);
    self->sys_used -= (sz <= self->sys_used) ? sz : self->sys_used;
}

uint8_t* mali_sys_cpu(const FbDev* self, uint64_t off, uint64_t bytes) {
    return device.resolve_cpu(self, off, bytes);
}

void mali_wait_idle(FbDev* dev) {
    (void)flush(dev);
}

bool mali_pipe_write(FbDev* dev, uint64_t dst, const void* data, uint32_t bytes) {
    if (!flush(dev)) return false;
    uint8_t* p = device.resolve_cpu(dev, dst, bytes);
    if (!p) return false;
    if (bytes) __builtin_memcpy(p, data, bytes);
    return true;
}

bool mali_pipe_copy(FbDev* dev, uint64_t dst, uint64_t src, uint64_t bytes) {
    if (!flush(dev)) return false;
    uint8_t* to = device.resolve_cpu(dev, dst, bytes);
    uint8_t* from = device.resolve_cpu(dev, src, bytes);
    if (!to || !from) return false;
    if (bytes) __builtin_memmove(to, from, size_t(bytes));
    return true;
}

void mali_pipe_caps(FbDev*, abi::PipeCaps& c) {
    c = {};
    c.level = static_cast<uint32_t>(abi::PipeLevel::kSm2);
    c.hw_level = c.level;
    c.features = abi::kPipeFeatHw | abi::kPipeFeatVertexHw | abi::kPipeFeatFallback | abi::kPipeFeatNpot;
    c.max_tex_size = 256u;
    c.max_tex3d_size = 0u;
    c.max_cube_size = 0u;
    c.max_layers = 1u;
    c.max_fs_units = pp::kMaxTextures;
    c.max_vs_units = 0u;
    c.max_targets = 1u;
    c.max_attribs = P::kMaxAttribs;
    c.max_varyings = pp::kMaxVaryings;
    c.max_cbuf_vec4s = pp::kMaxUniformVec4s;
    c.max_vs_insts = 512u;
    c.max_fs_insts = 128u;
    c.max_temps = 10u;
    c.max_point_size = bits(1.0f);
    c.max_line_width = bits(1.0f);
    c.sample_counts = 1u;
}

uint32_t mali_pipe_fmt_caps(FbDev*, abi::PipeFmt f) {
    uint32_t c = P::fmt_is_vertex(f) ? abi::kFmtCapVertex : 0u;
    switch (f) {
    case abi::PipeFmt::kB8G8R8A8Unorm:
    case abi::PipeFmt::kR8G8B8A8Unorm:
        return c | abi::kFmtCapRender | abi::kFmtCapBlend | abi::kFmtCapFilter;
    case abi::PipeFmt::kZ24UnormS8Uint:
        return c | abi::kFmtCapRender;
    case abi::PipeFmt::kB5G6R5Unorm:
    case abi::PipeFmt::kB4G4R4A4Unorm:
    case abi::PipeFmt::kB5G5R5A1Unorm:
    case abi::PipeFmt::kR8Unorm:
    case abi::PipeFmt::kR8G8Unorm:
    case abi::PipeFmt::kB8G8R8A8Srgb:
    case abi::PipeFmt::kR8G8B8A8Srgb:
        return c | abi::kFmtCapFilter;
    default:
        return c;
    }
}

bool mali_pipe_draw_supported(FbDev* display, const P::State& st, const P::Draw& draw) {
    if (!device.ready) return pipe_decline(display, "mali400: GPU not ready");
    if (st.gs || st.gs_ir || st.tcs || st.tcs_ir || st.tes || st.tes_ir || st.so.nbuf)
        return pipe_decline(display, "mali400: GS/tess/SO unsupported");
    if (st.ncolor != 1u || !st.color[0].valid() || P::target_samples(st) != 1u || st.views != 1u)
        return pipe_decline(display, "mali400: unsupported target count/MSAA");
    if (draw.instances != 1u || draw.count < 3u || draw.count > kMaxVertices)
        return pipe_decline(display, "mali400: unsupported draw/instance count");
    if (draw.prim < abi::PipePrim::kTriangles || draw.prim > abi::PipePrim::kPolygon)
        return pipe_decline(display, "mali400: unsupported primitive");
    const auto& c = st.color[0];
    if (c.fmt != abi::PipeFmt::kR8G8B8A8Unorm && c.fmt != abi::PipeFmt::kB8G8R8A8Unorm)
        return pipe_decline(display, "mali400: unsupported RT format");
    if (!c.width || !c.height || c.width > 2048u || c.height > 2048u)
        return pipe_decline(display, "mali400: RT size out of range");
    if (st.ds.stencil || st.ds.bounds) return pipe_decline(display, "mali400: stencil/bounds unsupported");
    const bool z = st.ds.depth_test && st.zs.valid();
    if (z && (st.zs.fmt != abi::PipeFmt::kZ24UnormS8Uint || st.zs.width != c.width || st.zs.height != c.height))
        return pipe_decline(display, "mali400: unsupported depth surface");
    uint32_t tmp_blend[3]{};
    if (!pp::pack_blend_words(st.blend[0], st.blend_color, tmp_blend))
        return pipe_decline(display, "mali400: unsupported blend state");
    if (!st.vs_ir) return pipe_decline(display, "mali400: missing vertex IR");
    pp::CompiledFragment fs{};
    if (!resolve_fs_program(st, fs)) return pipe_decline(display, "mali400: unsupported fragment shader");
    if (fs.varying_count > gpu::sw::kMaxRasterInputs)
        return pipe_decline(display, "mali400: too many varyings");

    P::State host_st{};
    if (!translate_state_to_host(display, st, draw, fs, host_st))
        return pipe_decline(display, "mali400: unmapped buffer or surface");
    if (!raster32::valid_surface(host_st.color[0]) || (z && !raster32::valid_surface(host_st.zs)))
        return pipe_decline(display, "mali400: invalid surface layout");
    uint16_t fp16_u[pp::kMaxUniformVec4s * 4]{};
    P::Texture bound_tex[pp::kMaxTextures]{};
    P::Sampler bound_samp[pp::kMaxTextures]{};
    uint8_t alpha_ref = 0;
    if (!pp::alpha_reference(fs, host_st, alpha_ref) ||
        !collect_fs_uniforms_and_tex(host_st, fs, fp16_u, bound_tex, bound_samp))
        return pipe_decline(display, "mali400: unsupported uniforms or texture");
    return true;
}

bool mali_pipe_draw(FbDev* display, P::State& st, const P::Draw& draw) {
    if (!draw.supported && !mali_pipe_draw_supported(display, st, draw)) return false;
    pp::CompiledFragment fs{};
    if (!resolve_fs_program(st, fs)) return pipe_decline(display, "mali400: unsupported fragment shader");

    P::State host_st{};
    if (!translate_state_to_host(display, st, draw, fs, host_st))
        return pipe_decline(display, "mali400: unmapped buffer or surface");
    uint16_t fp16_u[pp::kMaxUniformVec4s * 4]{};
    P::Texture bound_tex[pp::kMaxTextures]{};
    P::Sampler bound_samp[pp::kMaxTextures]{};
    uint8_t alpha_ref = 0;
    if (!pp::alpha_reference(fs, host_st, alpha_ref) ||
        !collect_fs_uniforms_and_tex(host_st, fs, fp16_u, bound_tex, bound_samp))
        return pipe_decline(display, "mali400: unsupported uniforms or texture");

    if ((vertex.draws || !pass.batch.vertices.empty()) && !flush(display))
        return pipe_decline(display, "mali400: pending flush failed");

    pass.alpha_ref = alpha_ref;
    // 1. Primary path: full GPU-side GP vertex shader + PLBU binning + PP programmable fragment shader
    if (shade_custom(host_st, draw, fs, fp16_u, bound_tex, bound_samp)) {
        if (!flush(display)) return pipe_decline(display, "mali400: GP+PP execution failed");
        ++pp_draws;
        ++pipe_draws;
        return true;
    }

    // 2. Fallback vertex path: SW vertex T&L -> GPU PLBU + GPU PP programmable fragment shader
    const auto* mvs = find_mali_shader(st.vs);
    P::State sw_st = host_st;
    if (mvs && mvs->is_vertex) sw_st.vs = mvs->sw_vs;
    if (find_pp_shader(sw_st.fs)) sw_st.fs = nullptr;
    if (!sw_st.vs) return pipe_decline(display, "mali400: GP declined and no SW VS fallback");

    gpu::sw::RasterBatch batch;
    batch.limit = kMaxVertices;
    if (fs.varying_count > 0u) {
        batch.input = fs.varying_inputs[0];
        if (fs.varying_count > 1u) {
            batch.ninputs = fs.varying_count;
            for (uint32_t i = 0u; i < fs.varying_count; ++i) {
                const uint8_t idx = fs.varying_inputs[i];
                batch.inputs[i] = {idx, idx, fs.varying_flat[i], false};
            }
        }
    }
    P::Rect box{};
    const auto& c = host_st.color[0];
    if (!gpu::sw::prepare_triangles(sw_st, draw, batch) || !raster32::bounds(batch, box) ||
        box.x + box.w > c.width || box.y + box.h > c.height) {
        return pipe_decline(display, "mali400: triangle preparation failed");
    }
    const auto& clip = batch.clip;
    if (clip.w > 4096u || clip.h > 4096u) return pipe_decline(display, "mali400: clip out of range");
    for (const auto& v : batch.vertices) {
        if (!(v.x >= float(clip.x + clip.w) - 4096 && v.x < float(clip.x) + 4096 &&
              v.y >= float(clip.y + clip.h) - 4096 && v.y < float(clip.y) + 4096 &&
              v.inv_w > 0 && gpu::fmath::isfinite(v.inv_w))) {
            return pipe_decline(display, "mali400: vertex out of range");
        }
    }

    const bool z = host_st.ds.depth_test && host_st.zs.valid();
    pass.color = c;
    pass.zs = z ? host_st.zs : P::Surface{};
    pass.compare = z ? host_st.ds.depth_func : abi::PipeCompare::kAlways;
    pass.write_z = z && host_st.ds.depth_write;
    pass.custom_pp = true;
    pass.fs = fs;
    pass.blend = host_st.blend[0];
    for (unsigned k = 0; k < 4u; ++k) pass.blend_color[k] = host_st.blend_color[k];
    for (unsigned k = 0; k < uint32_t(fs.uniform_vec4s) * 4u; ++k) pass.fp16_uniforms[k] = fp16_u[k];
    pass.tex_count = fs.texture_count;
    for (unsigned k = 0; k < fs.texture_count; ++k) {
        pass.tex[k] = bound_tex[k];
        pass.samp[k] = bound_samp[k];
    }
    pass.box = box;
    pass.batch = static_cast<gpu::sw::RasterBatch&&>(batch);

    if (!flush(display)) return pipe_decline(display, "mali400: PP execution failed");
    ++host_draws;
    ++pp_draws;
    ++pipe_draws;
    return true;
}

bool mali_pipe_clear(FbDev* display, P::State& st, const P::Clear& op) {
    if (!device.ready) return pipe_decline(display, "mali400: GPU not ready");
    if (!op.mask) return true;
    if (op.mask & abi::kPipeClearStencil) return pipe_decline(display, "mali400: stencil clear unsupported");
    if (!flush(display)) return pipe_decline(display, "mali400: pending flush failed");

    const bool clr_color = (op.mask & abi::kPipeClearColor) != 0u;
    const bool clr_depth = (op.mask & abi::kPipeClearDepth) != 0u;
    if (clr_color && (st.ncolor != 1u || !st.color[0].valid() ||
                      (!(op.mask & abi::kPipeClearNoMasks) && st.blend[0].color_mask != 0xFu))) {
        return pipe_decline(display, "mali400: unsupported color clear state");
    }
    if (clr_depth && (!st.zs.valid() || st.zs.fmt != abi::PipeFmt::kZ24UnormS8Uint ||
                      (!(op.mask & abi::kPipeClearNoMasks) && !st.ds.depth_write))) {
        return pipe_decline(display, "mali400: unsupported depth clear state");
    }

    P::Surface c = clr_color ? st.color[0] : P::Surface{};
    P::Surface z = clr_depth ? st.zs : P::Surface{};
    if (clr_color) {
        if (c.fmt != abi::PipeFmt::kR8G8B8A8Unorm && c.fmt != abi::PipeFmt::kB8G8R8A8Unorm)
            return pipe_decline(display, "mali400: unsupported clear color format");
        if (!resolve_mem_host(display, c.mem) || !raster32::valid_surface(c))
            return pipe_decline(display, "mali400: unmapped clear color surface");
    }
    if (clr_depth) {
        if (!resolve_mem_host(display, z.mem) || !raster32::valid_surface(z))
            return pipe_decline(display, "mali400: unmapped clear depth surface");
        if (clr_color && (z.width != c.width || z.height != c.height))
            return pipe_decline(display, "mali400: mismatched clear dimensions");
    }

    const uint32_t fb_w = clr_color ? c.width : z.width;
    const uint32_t fb_h = clr_color ? c.height : z.height;
    if (!fb_w || !fb_h || fb_w > 2048u || fb_h > 2048u)
        return pipe_decline(display, "mali400: clear dimensions out of range");

    P::Rect area{0, 0, fb_w, fb_h};
    if (st.scissor_en) {
        const auto& sc = st.scissor;
        if (!sc.w || !sc.h || sc.x >= fb_w || sc.y >= fb_h || sc.w > fb_w - sc.x || sc.h > fb_h - sc.y)
            return pipe_decline(display, "mali400: invalid clear scissor");
        area = sc;
    }

    auto clamp_u8 = [](float f) -> uint32_t {
        if (f <= 0.0f) return 0u;
        if (f >= 1.0f) return 255u;
        return static_cast<uint32_t>(f * 255.0f + 0.5f);
    };
    const uint32_t clear_rgba = clamp_u8(op.color[0]) | (clamp_u8(op.color[1]) << 8) |
                                (clamp_u8(op.color[2]) << 16) | (clamp_u8(op.color[3]) << 24);
    const uint32_t clear_z24 = gpu::sw::unorm24(op.depth);
    const bool rgba = clr_color && (c.fmt == abi::PipeFmt::kR8G8B8A8Unorm);

    Mali400::Batch jobs{device};
    for (unsigned y = 0; y < area.h; y += kWindow) {
        for (unsigned x = 0; x < area.w; x += kWindow) {
            const P::Rect r{area.x + x, area.y + y, area.w - x < kWindow ? area.w - x : kWindow,
                            area.h - y < kWindow ? area.h - y : kWindow};
            const unsigned w = (r.w + 15u) & ~15u, h = (r.h + 15u) & ~15u;
            Coverage cov;
            for (unsigned row = 0; row < h / kTileSize; ++row) cov.rows[row] = (1u << (w / kTileSize)) - 1u;
            Commands cmd{device};
            cmd.begin(w, h);
            cmd.clear_zs = clear_z24;
            if (!cmd.run(w, h, clr_depth, rgba, clear_rgba, &jobs))
                return pipe_decline(display, "mali400: PP clear job failed");
            if (clr_color) transfer(c, device.color, r, w * 4u, cov, true);
            if (clr_depth) transfer(z, device.depth, r, w * 4u, cov, true);
        }
    }
    if (!jobs.finish()) return pipe_decline(display, "mali400: clear MMU finish failed");
    return true;
}

} // namespace fb::mali
