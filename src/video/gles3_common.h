#pragma once

#include "keel/array.h"
#include "keel/bare/gpu_ir.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/hash_map.h"
#include "keel/memory.h"
#include "keel/optional.h"
#include "keel/string.h"

namespace keel::bare::gles3_detail {

constexpr u32 kGlDepthBit = 0x00000100u;
constexpr u32 kGlStencilBit = 0x00000400u;
constexpr u32 kGlColorBit = 0x00004000u;
constexpr u32 kGlUnsignedByte = 0x1401u;
constexpr u32 kGlUnsignedShort = 0x1403u;
constexpr u32 kGlFloat = 0x1406u;
constexpr u32 kGlBlend = 0x0BE2u;
constexpr u32 kGlScissorTest = 0x0C11u;
constexpr u32 kGlDepthTest = 0x0B71u;
constexpr u32 kGlStencilTest = 0x0B90u;
constexpr u32 kGlCompileStatus = 0x8B81u;
constexpr u32 kGlLinkStatus = 0x8B82u;
constexpr u32 kGlFragmentShader = 0x8B30u;
constexpr u32 kGlFramebufferComplete = 0x8CD5u;
constexpr u32 kGlFramebufferIncompleteAttachment = 0x8CD6u;
constexpr u32 kGlReadFramebuffer = 0x8CA8u;
constexpr u32 kGlDrawFramebuffer = 0x8CA9u;
constexpr u32 kGlColorAttachment0 = 0x8CE0u;
constexpr u32 kGlDepthStencilAttachment = 0x821Au;
constexpr u32 kGlStencilAttachment = 0x8D20u;
constexpr u32 kGlTexture0 = 0x84C0u;
constexpr u32 kGlArrayBuffer = 0x8892u;
constexpr u32 kGlElementArrayBuffer = 0x8893u;
constexpr u32 kGlVendor = 0x1F00u;
constexpr u32 kGlRenderer = 0x1F01u;
constexpr u32 kGlVersion = 0x1F02u;
constexpr u32 kGlStencilBits = 0x0D57u;
constexpr u32 kGlR8 = 0x8229u;
constexpr u32 kGlRg8 = 0x822Bu;
constexpr u32 kGlR32f = 0x822Eu;
constexpr u32 kGlRgba16f = 0x881Au;
constexpr u32 kGlRgba32f = 0x8814u;
constexpr u32 kGlFormatRgb = 0x1907u;
constexpr u32 kGlNearest = 0x2600u;
constexpr u32 kGlClampToEdge = 0x812Fu;
constexpr u32 kGlTexMagFilter = 0x2800u;
constexpr u32 kGlTexMinFilter = 0x2801u;
constexpr u32 kGlTexWrapS = 0x2802u;
constexpr u32 kGlTexWrapT = 0x2803u;

inline constexpr usize kMaxUniformVec4Slots = 128u;
inline constexpr usize kMaxUniformFloats = kMaxUniformVec4Slots * 4u;

struct GlesUniformEntry {
    i32 vs_slot = -1;
    i32 fs_slot = -1;
    GpuIrBase base = GpuIrBase::Float;
    bool is_sampler = false;
};

struct StreamedBufEntry {
    u32 bid = 0u;
    u64 va = 0u;
    u32 sz = 0u;
};

/// Dynamic page-granularity first-fit GPU VA range allocator with coalescing.
class GpuVaRangeAllocator {
public:
    struct Span {
        u64 base = 0u;
        usize pages = 0u;
    };

    void init(u64 base_va, u64 limit_va) noexcept {
        m_free.clear();
        const u64 page_sz = as<u64>(kPageSize);
        const u64 aligned_base = (base_va + page_sz - 1u) & ~(page_sz - 1u);
        const u64 aligned_limit = limit_va & ~(page_sz - 1u);
        if (aligned_limit > aligned_base) {
            m_free.push_back(Span{aligned_base, as<usize>((aligned_limit - aligned_base) / page_sz)});
        }
    }

    void reset() noexcept {
        m_free.clear();
    }

    [[nodiscard]] Optional<u64> alloc_pages(usize page_count, usize align_pages = 1u) noexcept {
        if (page_count == 0u) return kNullOpt;
        const u64 page_sz = as<u64>(kPageSize);
        const u64 align_bytes = as<u64>((align_pages > 0u) ? align_pages : 1u) * page_sz;
        for (usize i = 0u; i < m_free.size(); ++i) {
            const Span s = m_free[i];
            const u64 aligned = (s.base + align_bytes - 1u) & ~(align_bytes - 1u);
            const usize lead = as<usize>((aligned - s.base) / page_sz);
            if (lead + page_count > s.pages) continue;
            const usize tail = s.pages - lead - page_count;
            if (lead == 0u && tail == 0u) {
                for (usize j = i + 1u; j < m_free.size(); ++j) m_free[j - 1u] = m_free[j];
                m_free.pop_back();
            } else if (lead == 0u) {
                m_free[i] = Span{aligned + as<u64>(page_count) * page_sz, tail};
            } else if (tail == 0u) {
                m_free[i] = Span{s.base, lead};
            } else {
                m_free[i] = Span{s.base, lead};
                m_free.push_back(Span{});
                for (usize j = m_free.size() - 1u; j > i + 1u; --j) m_free[j] = m_free[j - 1u];
                m_free[i + 1u] = Span{aligned + as<u64>(page_count) * page_sz, tail};
            }
            return aligned;
        }
        return kNullOpt;
    }

    void free_pages(u64 va, usize page_count) noexcept {
        if (page_count == 0u) return;
        const u64 page_sz = as<u64>(kPageSize);
        const u64 end_va = va + as<u64>(page_count) * page_sz;
        usize ins = 0u;
        while (ins < m_free.size() && m_free[ins].base < va) ++ins;
        m_free.push_back(Span{});
        for (usize j = m_free.size() - 1u; j > ins; --j) m_free[j] = m_free[j - 1u];
        m_free[ins] = Span{va, page_count};

        // Coalesce with next
        if (ins + 1u < m_free.size() && end_va == m_free[ins + 1u].base) {
            m_free[ins].pages += m_free[ins + 1u].pages;
            for (usize j = ins + 2u; j < m_free.size(); ++j) m_free[j - 1u] = m_free[j];
            m_free.pop_back();
        }
        // Coalesce with prev
        if (ins > 0u) {
            Span& prev = m_free[ins - 1u];
            if (prev.base + as<u64>(prev.pages) * page_sz == m_free[ins].base) {
                prev.pages += m_free[ins].pages;
                for (usize j = ins + 1u; j < m_free.size(); ++j) m_free[j - 1u] = m_free[j];
                m_free.pop_back();
            }
        }
    }

private:
    Array<Span> m_free{};
};

/// Chooses streaming VBO ring page count adaptively so both real hardware (large pool)
/// and tight host unit tests succeed with zero OOM failures.
[[nodiscard]] inline usize choose_vbo_ring_pages(usize free_pages, usize min_pages = 4u) noexcept {
    if (free_pages >= 4096u) return 256u; // 1 MiB
    if (free_pages >= 1024u) return 64u;  // 256 KiB
    if (free_pages >= 256u) return 16u;   // 64 KiB
    return (min_pages > 8u) ? 8u : min_pages;
}

/// Converts OpenGL bottom-left `glScissor(sc_x, sc_y, sc_w, sc_h)` to top-left surface coordinates
/// `[x0..x1) x [y0..y1)`. Returns false if the intersection with `[0..rt_w) x [0..rt_h)` is empty.
[[nodiscard]] inline bool compute_top_left_scissor(
    bool scissor_en,
    i32 sc_x, i32 sc_y, i32 sc_w, i32 sc_h,
    u32 rt_w, u32 rt_h,
    u32& out_x0, u32& out_y0, u32& out_x1, u32& out_y1
) noexcept {
    if (rt_w == 0u || rt_h == 0u) {
        out_x0 = out_y0 = out_x1 = out_y1 = 0u;
        return false;
    }
    if (!scissor_en) {
        out_x0 = 0u;
        out_y0 = 0u;
        out_x1 = rt_w;
        out_y1 = rt_h;
        return true;
    }
    if (sc_w <= 0 || sc_h <= 0) {
        out_x0 = out_y0 = out_x1 = out_y1 = 0u;
        return false;
    }
    const i64 rw = as<i64>(rt_w);
    const i64 rh = as<i64>(rt_h);
    auto clamp_i64 = [](i64 v, i64 lo, i64 hi) noexcept -> i64 {
        return (v < lo) ? lo : ((v > hi) ? hi : v);
    };
    const i64 x0 = clamp_i64(as<i64>(sc_x), 0, rw);
    const i64 x1 = clamp_i64(as<i64>(sc_x) + as<i64>(sc_w), 0, rw);
    const i64 top_y0 = rh - (as<i64>(sc_y) + as<i64>(sc_h));
    const i64 top_y1 = rh - as<i64>(sc_y);
    const i64 y0 = clamp_i64(top_y0, 0, rh);
    const i64 y1 = clamp_i64(top_y1, 0, rh);
    if (x1 <= x0 || y1 <= y0) {
        out_x0 = out_y0 = out_x1 = out_y1 = 0u;
        return false;
    }
    out_x0 = as<u32>(x0);
    out_y0 = as<u32>(y0);
    out_x1 = as<u32>(x1);
    out_y1 = as<u32>(y1);
    return true;
}

[[nodiscard]] inline u32 pack_bgra8(const f32 c[4]) noexcept {
    auto ch = [](f32 v) noexcept -> u32 {
        const f32 cl = (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
        return as<u32>(cl * 255.0f + 0.5f) & 0xFFu;
    };
    return ch(c[2]) | (ch(c[1]) << 8u) | (ch(c[0]) << 16u) | (ch(c[3]) << 24u);
}

[[nodiscard]] inline u32 pack_rgba8(const f32 c[4]) noexcept {
    auto ch = [](f32 v) noexcept -> u32 {
        const f32 cl = (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
        return as<u32>(cl * 255.0f + 0.5f) & 0xFFu;
    };
    return ch(c[0]) | (ch(c[1]) << 8u) | (ch(c[2]) << 16u) | (ch(c[3]) << 24u);
}

[[nodiscard]] inline u16 f32_to_f16_bits(f32 x) noexcept {
    u32 bits = 0u;
    mem_copy(&bits, &x, sizeof(u32));
    const u16 sign = as<u16>((bits >> 16u) & 0x8000u);
    const i32 exp = as<i32>((bits >> 23u) & 0xFFu) - 127 + 15;
    const u32 mant = bits & 0x007FFFFFu;
    if (exp <= 0) return sign;
    if (exp >= 31) return as<u16>(sign | 0x7C00u);
    return as<u16>(sign | (as<u32>(exp) << 10u) | (mant >> 13u));
}

/// Clears a top-left rectangle `[x0..x1) x [y0..y1)` of a 1/2/4/8/16-BPP color target,
/// respecting `color_mask[4]` (`{R, G, B, A}`) and scanout BGRA8 vs FBO RGBA8 byte order.
inline void clear_color_rect(
    MutByteRef dst, u32 w, u32 h, u32 pitch, u32 bpp,
    u32 x0, u32 y0, u32 x1, u32 y1,
    const f32 clear_color[4],
    const u8 color_mask[4],
    bool is_bgra = true
) noexcept {
    if (dst.empty() || w == 0u || h == 0u || bpp == 0u || pitch < w * bpp) return;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return;

    const u64 max_bytes = as<u64>(dst.size());
    if (bpp == 4u) {
        const u32 px = is_bgra ? pack_bgra8(clear_color) : pack_rgba8(clear_color);
        const u32 wm = is_bgra
            ? ((color_mask[2] ? 0x000000FFu : 0u) | // B
               (color_mask[1] ? 0x0000FF00u : 0u) | // G
               (color_mask[0] ? 0x00FF0000u : 0u) | // R
               (color_mask[3] ? 0xFF000000u : 0u))  // A
            : ((color_mask[0] ? 0x000000FFu : 0u) | // R
               (color_mask[1] ? 0x0000FF00u : 0u) | // G
               (color_mask[2] ? 0x00FF0000u : 0u) | // B
               (color_mask[3] ? 0xFF000000u : 0u)); // A
        if (wm == 0u) return;
        for (u32 y = y0; y < y1; ++y) {
            const u64 row_off = as<u64>(y) * as<u64>(pitch);
            if (row_off + as<u64>(x1) * 4u > max_bytes) break;
            u32* row = reinterpret_cast<u32*>(dst.data() + as<usize>(row_off));
            if (wm == 0xFFFFFFFFu) {
                for (u32 x = x0; x < x1; ++x) row[x] = px;
            } else {
                const u32 src_masked = px & wm;
                const u32 keep_mask = ~wm;
                for (u32 x = x0; x < x1; ++x) row[x] = (row[x] & keep_mask) | src_masked;
            }
        }
        return;
    }

    auto ch8 = [](f32 v) noexcept -> u8 {
        const f32 cl = (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
        return as<u8>(cl * 255.0f + 0.5f);
    };
    if (bpp == 1u) {
        if (!color_mask[0]) return;
        const u8 r8 = ch8(clear_color[0]);
        for (u32 y = y0; y < y1; ++y) {
            const u64 row_off = as<u64>(y) * as<u64>(pitch);
            if (row_off + as<u64>(x1) > max_bytes) break;
            mem_set(dst.data() + as<usize>(row_off) + x0, r8, x1 - x0);
        }
    } else if (bpp == 2u) {
        const u8 r8 = ch8(clear_color[0]);
        const u8 g8 = ch8(clear_color[1]);
        for (u32 y = y0; y < y1; ++y) {
            const u64 row_off = as<u64>(y) * as<u64>(pitch);
            if (row_off + as<u64>(x1) * 2u > max_bytes) break;
            u8* row = dst.data() + as<usize>(row_off);
            for (u32 x = x0; x < x1; ++x) {
                if (color_mask[0]) row[x * 2u + 0u] = r8;
                if (color_mask[1]) row[x * 2u + 1u] = g8;
            }
        }
    } else if (bpp == 8u) {
        u16 rgba16[4]{
            f32_to_f16_bits(clear_color[0]),
            f32_to_f16_bits(clear_color[1]),
            f32_to_f16_bits(clear_color[2]),
            f32_to_f16_bits(clear_color[3]),
        };
        for (u32 y = y0; y < y1; ++y) {
            const u64 row_off = as<u64>(y) * as<u64>(pitch);
            if (row_off + as<u64>(x1) * 8u > max_bytes) break;
            u16* row = reinterpret_cast<u16*>(dst.data() + as<usize>(row_off));
            for (u32 x = x0; x < x1; ++x) {
                for (u32 c = 0u; c < 4u; ++c) {
                    if (color_mask[c]) row[x * 4u + c] = rgba16[c];
                }
            }
        }
    } else if (bpp == 16u) {
        for (u32 y = y0; y < y1; ++y) {
            const u64 row_off = as<u64>(y) * as<u64>(pitch);
            if (row_off + as<u64>(x1) * 16u > max_bytes) break;
            f32* row = reinterpret_cast<f32*>(dst.data() + as<usize>(row_off));
            for (u32 x = x0; x < x1; ++x) {
                for (u32 c = 0u; c < 4u; ++c) {
                    if (color_mask[c]) row[x * 4u + c] = clear_color[c];
                }
            }
        }
    }
}

/// Appends decimal unsigned integer to `String`.
inline void append_u32_dec(String& s, u32 v) noexcept {
    char buf[16]{};
    usize n = 0u;
    if (v == 0u) {
        s.push_back('0');
        return;
    }
    while (v > 0u && n < sizeof(buf)) {
        buf[n++] = as<char>('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) s.push_back(buf[--n]);
}

/// Expands VS and FS `GpuIrUniformDecl` entries into consecutive `GlesUniformEntry` locations,
/// registering `"name"`, `"name[0]"`, and `"name[i]"` aliases for arrays.
inline void populate_program_uniforms(
    const GpuIrModule& vs_ir,
    const GpuIrModule& fs_ir,
    HashMap<String, i32>& out_locs,
    Array<GlesUniformEntry>& out_map
) noexcept {
    out_locs.clear();
    out_map.clear();

    auto register_stage = [&](const Array<GpuIrUniformDecl>& decls, bool is_vs) noexcept {
        for (const auto& u : decls) {
            const bool is_samp = (u.base == GpuIrBase::Sampler2D);
            const u32 arr_n = (u.array_size > 0u) ? u.array_size : 1u;
            const u32 cols_n = as<u32>((u.cols > 1u) ? u.cols : 1u);
            const u32 elem_cnt = is_samp ? 1u : (arr_n * cols_n);
            if (i32* existing = out_locs.get(u.name.as_ref())) {
                const usize base_idx = as<usize>(*existing - 1);
                for (u32 k = 0u; k < elem_cnt && base_idx + k < out_map.size(); ++k) {
                    if (is_vs) out_map[base_idx + k].vs_slot = as<i32>(u.slot + k);
                    else out_map[base_idx + k].fs_slot = as<i32>(u.slot + k);
                }
                continue;
            }
            const i32 base_loc = as<i32>(out_map.size()) + 1;
            for (u32 k = 0u; k < elem_cnt; ++k) {
                GlesUniformEntry e{};
                e.vs_slot = is_vs ? as<i32>(u.slot + k) : -1;
                e.fs_slot = is_vs ? -1 : as<i32>(u.slot + k);
                e.base = u.base;
                e.is_sampler = is_samp;
                out_map.push_back(e);
            }
            out_locs.put(String::from(u.name.as_ref()), base_loc);
            if (!is_samp && arr_n > 1u) {
                for (u32 i = 0u; i < arr_n; ++i) {
                    String alias = String::from(u.name.as_ref());
                    alias.push_back('[');
                    append_u32_dec(alias, i);
                    alias.push_back(']');
                    out_locs.put(keel::move(alias), base_loc + as<i32>(i * cols_n));
                }
            }
        }
    };

    register_stage(vs_ir.uniforms, true);
    register_stage(fs_ir.uniforms, false);
}

[[nodiscard]] inline i32 lookup_uniform_location(const HashMap<String, i32>& locs, const char* name) noexcept {
    if (!name) return -1;
    const StringRef req(name);
    if (const i32* loc = locs.get(req)) return *loc;
    if (req.ends_with("[0]")) {
        const StringRef base(req.data(), req.size() - 3u);
        if (const i32* loc = locs.get(base)) return *loc;
    }
    return -1;
}

[[nodiscard]] inline u32 tex_bpp_from_fmt(u32 internal_fmt) noexcept {
    if (internal_fmt == kGlR8) return 1u;
    if (internal_fmt == kGlRg8) return 2u;
    if (internal_fmt == kGlR32f) return 4u;
    if (internal_fmt == kGlRgba16f) return 8u;
    if (internal_fmt == kGlRgba32f) return 16u;
    return 4u;
}

} // namespace keel::bare::gles3_detail
