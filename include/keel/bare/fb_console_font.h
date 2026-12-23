#pragma once

#include "keel/bare/fb_console.h"

#if __has_include("keel/font.h")
#include "keel/font.h"
#include "keel/math.h"

namespace keel::bare {

[[nodiscard]] inline Result<FbGlyphAtlas> build_glyph_atlas_from_font_face(
    const keel::font::FontFace& face,
    f32 font_size_px = 16.0f,
    Allocator* alloc = nullptr
) {
    if (!face.is_valid() || font_size_px < 4.0f || font_size_px > 96.0f) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const f32 upem = as<f32>(face.units_per_em() > 0u ? face.units_per_em() : 1000u);
    const f32 scale = font_size_px / upem;

    const u32 gid_m = face.glyph_index(u32{'M'});
    const f32 adv_m = face.advance_width_px(gid_m, font_size_px, keel::font::Hinting::Light);
    i32 cell_w_i = keel::ceil_i32(adv_m);
    if (cell_w_i < 6) cell_w_i = 6;

    i32 asc_i = keel::ceil_i32(as<f32>(face.ascender()) * scale);
    i32 desc_i = keel::ceil_i32(as<f32>(-face.descender()) * scale);
    i32 gap_i = keel::ceil_i32(as<f32>(face.line_gap()) * scale);
    if (asc_i < 4) asc_i = keel::ceil_i32(font_size_px * 0.8f);
    if (desc_i < 1) desc_i = keel::ceil_i32(font_size_px * 0.2f);
    if (gap_i < 1) gap_i = 1;

    const u32 cell_w = as<u32>(cell_w_i);
    const u32 baseline_y = as<u32>(asc_i);
    const u32 cell_h = as<u32>(asc_i + desc_i + gap_i);

    Allocator* use_alloc = alloc ? alloc : default_allocator();
    keel::font::RasterScratch scratch(use_alloc);
    keel::font::GlyphBitmap bmp(use_alloc);
    keel::font::RasterOptions opts{};
    opts.hinting = keel::font::Hinting::Light;
    opts.subpixel = false;

    auto raster_cb = [&](u32 cp, MutByteRef cell_out) noexcept {
        if (cp < 0x20u || cp == 0x7Fu) {
            return;
        }
        const u32 gid = face.glyph_index(cp);
        if (gid == 0u && cp != 0xFFFDu) {
            return;
        }
        const Error re = face.rasterize(gid, font_size_px, opts, bmp, &scratch);
        if (re.is_err() || bmp.empty || bmp.width == 0u || bmp.height == 0u) {
            return;
        }
        const i32 dst_x0 = as<i32>(bmp.bearing_x);
        const i32 dst_y0 = as<i32>(baseline_y) - as<i32>(bmp.bearing_y);
        for (u32 sy = 0u; sy < as<u32>(bmp.height); ++sy) {
            const i32 dy = dst_y0 + as<i32>(sy);
            if (dy < 0 || as<u32>(dy) >= cell_h) continue;
            const u8* src_row = bmp.pixels.data() + as<usize>(sy) * as<usize>(bmp.stride_bytes);
            u8* dst_row = cell_out.data() + as<usize>(dy) * as<usize>(cell_w);
            for (u32 sx = 0u; sx < as<u32>(bmp.width); ++sx) {
                const i32 dx = dst_x0 + as<i32>(sx);
                if (dx < 0 || as<u32>(dx) >= cell_w) continue;
                const u8 cov = src_row[sx];
                if (cov > dst_row[as<usize>(dx)]) {
                    dst_row[as<usize>(dx)] = cov;
                }
            }
        }
    };

    return FbGlyphAtlas::build_from_callback(
        cell_w,
        cell_h,
        baseline_y,
        default_console_extra_codepoints(),
        FunctionRef<void(u32, MutByteRef)>(raster_cb),
        use_alloc
    );
}

[[nodiscard]] inline Result<FbGlyphAtlas> build_glyph_atlas_from_ttf(
    ByteRef ttf_bytes,
    f32 font_size_px = 16.0f,
    Allocator* alloc = nullptr
) {
    auto face_r = keel::font::FontFace::from_bytes(ttf_bytes, 0u, alloc);
    if (face_r.is_err()) {
        return face_r.error();
    }
    return build_glyph_atlas_from_font_face(face_r.value(), font_size_px, alloc);
}

[[nodiscard]] inline Result<FbGlyphAtlas> build_builtin_ttf_glyph_atlas(
    f32 font_size_px = 16.0f,
    Allocator* alloc = nullptr
) {
    Array<u8> ttf = build_builtin_mono_ttf(alloc);
    return build_glyph_atlas_from_ttf(ByteRef(ttf.data(), ttf.size()), font_size_px, alloc);
}

[[nodiscard]] inline Result<FbGlyphAtlas> build_glyph_atlas_from_ttf_file(
    StringRef path,
    f32 font_size_px = 16.0f,
    Allocator* alloc = nullptr
) {
    auto face_r = keel::font::FontFace::from_file(path, 0u, alloc);
    if (face_r.is_err()) {
        return face_r.error();
    }
    return build_glyph_atlas_from_font_face(face_r.value(), font_size_px, alloc);
}

} // namespace keel::bare

#endif // __has_include("keel/font.h")
