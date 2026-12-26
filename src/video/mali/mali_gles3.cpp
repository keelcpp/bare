#include "../gles3_common.h"
#include "keel/bare/rockchip_mali_gpu.h"

namespace keel::bare {

namespace {

using namespace gles3_detail;

// GPU 48-bit LPAE VA layout
constexpr u64 kMaliVaJobDesc = 0x000010000000ULL;
constexpr u64 kMaliVaVbo = 0x000010100000ULL;
constexpr u64 kMaliVaScanoutBase = 0x000012000000ULL;
constexpr u64 kMaliVaScanoutStride = 0x000002000000ULL;
constexpr u64 kMaliVaTexRangeBase = 0x000020000000ULL;
constexpr u64 kMaliVaTexRangeLimit = 0x000100000000ULL;

// Descriptor offsets inside each dynamically sized 64B-aligned job slot
constexpr usize kOffIdvsJob = 0x0000u;    // 96 bytes (IDVS Job Descriptor)
constexpr usize kOffDcd = 0x0080u;        // 64 bytes (Draw Call Descriptor)
constexpr usize kOffMfbd = 0x0100u;       // 64 bytes (Multi-Sample Framebuffer Descriptor)
constexpr usize kOffRt0 = 0x0140u;        // 64 bytes (Render Target 0 Descriptor)
constexpr usize kOffFauVs = 0x0200u;      // 1024 bytes (VS FAU uniform buffer)
constexpr usize kOffFauFs = 0x0600u;      // 1024 bytes (FS FAU uniform buffer)
constexpr usize kOffTexDesc = 0x0A00u;    // 8 * 64 = 512 bytes
constexpr usize kOffAttrDesc = 0x0C00u;   // 8 * 32 = 256 bytes
constexpr usize kOffShaders = 0x1000u;    // VS & FS machine code

[[nodiscard]] bool mali_cstr_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == *b;
}

struct MaliShaderObj {
    GpuShaderStage stage = GpuShaderStage::Vertex;
    String source{};
    GpuIrModule ir{};
    MaliShaderKernel kernel{};
    bool compiled = false;
};

struct MaliProgramObj {
    u32 vs_id = 0u;
    u32 fs_id = 0u;
    bool linked = false;
    MaliShaderKernel vs_kernel{};
    MaliShaderKernel fs_kernel{};
    HashMap<String, i32> uniform_locs{};
    Array<GlesUniformEntry> uniform_map{};
    StaticArray<f32, kMaxUniformFloats> vs_consts{};
    StaticArray<f32, kMaxUniformFloats> fs_consts{};
    StaticArray<u8, 8> vs_sampler_unit{0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
    StaticArray<u8, 8> fs_sampler_unit{0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
};

struct MaliBufferObj {
    Array<u8> data{};
};

struct MaliTexObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x8058u;
    u32 bytes_per_px = 4u;
    u32 min_filter = 0x2601u;
    u32 mag_filter = 0x2601u;
    u32 wrap_s = 0x812Fu;
    u32 wrap_t = 0x812Fu;
    u64 gpu_va = 0u;
    usize mapped_pages = 0u;
    DmaBuffer dma{};
};

struct MaliRboObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x88F0u;
};

struct MaliFboObj {
    u32 color_tex = 0u;
    u32 ds_rbo = 0u;
};

struct MaliAttribState {
    bool enabled = false;
    i32 size = 4;
    u32 type = 0x1406u;
    u8 normalized = 0u;
    i32 stride = 16;
    usize offset = 0u;
    u32 buffer_id = 0u;
    u32 divisor = 0u;
};

struct MaliVaoObj {
    u32 element_buffer = 0u;
    MaliAttribState attribs[8]{};
};

} // namespace

struct MaliGlEs3Context::Impl {
    PageBitmapAllocator* pages = nullptr;
    MaliDevice* mali = nullptr;
    RkVop2DisplayDevice* display = nullptr;
    DmaBuffer job_dma{};
    DmaBuffer vbo_dma{};
    usize job_pages_mapped = 0u;
    usize vbo_pages_mapped = 0u;
    usize job_ring_cursor = 0u;
    usize vbo_ring_cursor = 0u;
    GpuVaRangeAllocator tex_va_alloc{};

    u64 scanout_va[RkVop2DisplayDevice::kMaxScanouts]{};
    usize scanout_pages[RkVop2DisplayDevice::kMaxScanouts]{};
    u32 mapped_scanout_count = 0u;

    u32 next_id = 1u;
    u32 last_err = 0u;
    u32 cur_program = 0u;
    u32 cur_vao = 0u;
    u32 cur_array_buf = 0u;
    u32 cur_tex_unit = 0u;
    u32 bound_tex[8]{};
    u32 cur_read_fbo = 0u;
    u32 cur_draw_fbo = 0u;
    u32 cur_rbo = 0u;
    u32 fbo0_w = 1280u;
    u32 fbo0_h = 800u;
    i32 vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 800;
    i32 sc_x = 0, sc_y = 0, sc_w = 1280, sc_h = 800;
    bool scissor_en = false;
    bool blend_en = false;
    bool depth_en = false;
    bool depth_mask = true;
    bool stencil_en = false;
    u8 color_mask[4]{1u, 1u, 1u, 1u};
    f32 clear_color[4]{0.0f, 0.0f, 0.0f, 1.0f};
    u32 clear_bgra = 0xFF000000u;
    u32 draw_submits = 0u;

    HashMap<u32, MaliShaderObj> shaders{};
    HashMap<u32, MaliProgramObj> programs{};
    HashMap<u32, MaliBufferObj> buffers{};
    HashMap<u32, MaliTexObj> textures{};
    HashMap<u32, MaliRboObj> rbos{};
    HashMap<u32, MaliFboObj> fbos{};
    HashMap<u32, MaliVaoObj> vaos{};

    u32 alloc_id() noexcept { return next_id++; }

    void flush_rings() noexcept {
        if (mali) mali->wait_idle();
        job_ring_cursor = 0u;
        vbo_ring_cursor = 0u;
    }

    void unmap_texture(MaliTexObj& t) noexcept {
        if (t.gpu_va != 0u && t.mapped_pages > 0u) {
            if (mali && mali->mmu().is_initialized()) {
                mali->mmu().unmap_pages(t.gpu_va, t.mapped_pages);
            }
            tex_va_alloc.free_pages(t.gpu_va, t.mapped_pages);
        }
        t.gpu_va = 0u;
        t.mapped_pages = 0u;
        t.dma.reset();
    }

    MutByteRef target_color_bytes(u32 fbo_id, u32& out_w, u32& out_h, u32& out_pitch, u32& out_bpp, u64& out_va) noexcept {
        if (fbo_id != 0u) {
            if (auto* f = fbos.get(fbo_id)) {
                if (auto* t = textures.get(f->color_tex)) {
                    if (t->dma.is_valid()) {
                        out_w = t->width; out_h = t->height;
                        out_bpp = t->bytes_per_px;
                        out_pitch = t->width * t->bytes_per_px; out_va = t->gpu_va;
                        return t->dma.bytes();
                    }
                }
            }
            out_w = 0u; out_h = 0u; out_pitch = 0u; out_bpp = 0u; out_va = 0u;
            return {};
        }
        if (display && display->is_initialized()) {
            const u32 back = display->back_scanout_index();
            out_w = display->display_width();
            out_h = display->display_height();
            out_bpp = 4u;
            out_pitch = display->display_fb_info().pitch_bytes;
            out_va = (back < mapped_scanout_count) ? scanout_va[back] : 0u;
            return display->scanout_bytes(back);
        }
        out_w = fbo0_w; out_h = fbo0_h; out_bpp = 4u; out_pitch = fbo0_w * 4u; out_va = 0u;
        return {};
    }

    void write_uniform_f4(i32 loc, f32 x, f32 y, f32 z, f32 w) noexcept {
        auto* p = programs.get(cur_program);
        if (!p || loc <= 0) return;
        const usize idx = as<usize>(loc - 1);
        if (idx >= p->uniform_map.size()) return;
        const auto& u = p->uniform_map[idx];
        if (u.vs_slot >= 0 && as<usize>(u.vs_slot) < kMaxUniformVec4Slots) {
            const usize base = as<usize>(u.vs_slot) * 4u;
            p->vs_consts[base + 0u] = x; p->vs_consts[base + 1u] = y;
            p->vs_consts[base + 2u] = z; p->vs_consts[base + 3u] = w;
        }
        if (u.fs_slot >= 0 && as<usize>(u.fs_slot) < kMaxUniformVec4Slots) {
            const usize base = as<usize>(u.fs_slot) * 4u;
            p->fs_consts[base + 0u] = x; p->fs_consts[base + 1u] = y;
            p->fs_consts[base + 2u] = z; p->fs_consts[base + 3u] = w;
        }
    }

    void submit_draw(u32 count, u32 instances, bool indexed, u32 index_type, usize index_off) noexcept {
        if (!mali || !mali->has_3d_ready() || count == 0u) return;

        u32 rt_w = 0u, rt_h = 0u, rt_pitch = 0u, rt_bpp = 4u;
        u64 rt_va = 0u;
        keel::discard(target_color_bytes(cur_draw_fbo, rt_w, rt_h, rt_pitch, rt_bpp, rt_va));
        if (rt_w == 0u) rt_w = fbo0_w;
        if (rt_h == 0u) rt_h = fbo0_h;
        if (rt_pitch == 0u) rt_pitch = rt_w * 4u;

        u32 sx0 = 0u, sy0 = 0u, sx1 = rt_w, sy1 = rt_h;
        if (!compute_top_left_scissor(scissor_en, sc_x, sc_y, sc_w, sc_h, rt_w, rt_h, sx0, sy0, sx1, sy1)) {
            return;
        }

        MaliProgramObj* prog = programs.get(cur_program);
        usize vs_len = 0u, fs_off = 0u, fs_len = 0u;
        if (prog && prog->linked) {
            vs_len = prog->vs_kernel.code.size();
            fs_off = (vs_len + 63u) & ~usize{63};
            fs_len = prog->fs_kernel.code.size();
        }
        const usize needed_slot = (kOffShaders + fs_off + fs_len + 63u) & ~usize{63};
        if (needed_slot > job_dma.size_bytes()) return;
        if (job_ring_cursor + needed_slot > job_dma.size_bytes()) {
            mali->wait_idle();
            job_ring_cursor = 0u;
        }
        const usize slot_off = job_ring_cursor;
        job_ring_cursor += needed_slot;
        const u64 slot_va = kMaliVaJobDesc + as<u64>(slot_off);
        u8* base = job_dma.virt() + slot_off;
        mem_zero(base, kOffShaders);

        // 1. Copy compiled VS/FS shader kernels + separate VS/FS FAU uniforms into job slot
        u64 vs_va = 0u, fs_va = 0u;
        if (prog && prog->linked) {
            if (vs_len > 0u) mem_copy(base + kOffShaders, prog->vs_kernel.code.data(), vs_len);
            if (fs_len > 0u) mem_copy(base + kOffShaders + fs_off, prog->fs_kernel.code.data(), fs_len);
            vs_va = slot_va + as<u64>(kOffShaders);
            fs_va = slot_va + as<u64>(kOffShaders + fs_off);
            mem_copy(base + kOffFauVs, prog->vs_consts.data(), 1024u);
            mem_copy(base + kOffFauFs, prog->fs_consts.data(), 1024u);
        }

        // 2. Stream active VAO buffers & IBO into persistent vbo_dma ring with buffer_id deduplication
        StreamedBufEntry streamed[9]{};
        u32 streamed_cnt = 0u;
        auto stream_buf = [&](u32 bid, u64& out_va) -> bool {
            for (u32 k = 0u; k < streamed_cnt; ++k) {
                if (streamed[k].bid == bid) {
                    out_va = streamed[k].va;
                    return true;
                }
            }
            auto* b = buffers.get(bid);
            if (!b || b->data.empty() || b->data.size() > vbo_dma.size_bytes()) return false;
            usize aligned = (vbo_ring_cursor + 63u) & ~usize{63};
            if (aligned + b->data.size() > vbo_dma.size_bytes()) {
                mali->wait_idle();
                vbo_ring_cursor = 0u;
                aligned = 0u;
                if (b->data.size() > vbo_dma.size_bytes()) return false;
            }
            mem_copy(vbo_dma.virt() + aligned, b->data.data(), b->data.size());
            out_va = kMaliVaVbo + as<u64>(aligned);
            vbo_ring_cursor = aligned + b->data.size();
            if (streamed_cnt < 9u) {
                streamed[streamed_cnt++] = StreamedBufEntry{bid, out_va, as<u32>(b->data.size())};
            }
            return true;
        };

        u64 idx_va = 0u;
        if (auto* vao = vaos.get(cur_vao)) {
            for (u32 i = 0u; i < 8u; ++i) {
                if (!vao->attribs[i].enabled) continue;
                u64 bva = 0u;
                keel::discard(stream_buf(vao->attribs[i].buffer_id, bva));
                u32* ad = reinterpret_cast<u32*>(base + kOffAttrDesc + i * 32u);
                ad[0] = as<u32>((bva + as<u64>(vao->attribs[i].offset)) & 0xFFFFFFFFULL);
                ad[1] = as<u32>((bva + as<u64>(vao->attribs[i].offset)) >> 32);
                ad[2] = as<u32>(vao->attribs[i].stride);
                ad[3] = vao->attribs[i].divisor;
            }
            if (indexed && vao->element_buffer != 0u) {
                if (stream_buf(vao->element_buffer, idx_va)) {
                    idx_va += as<u64>(index_off);
                }
            }
        }

        // 3. Write 64-byte Texture Descriptors (8 sampler slots mapped via fs_sampler_unit)
        for (u32 s = 0u; s < 8u; ++s) {
            const u32 unit = prog ? prog->fs_sampler_unit[s] : s;
            if (unit >= 8u) continue;
            if (auto* t = textures.get(bound_tex[unit])) {
                if (t->gpu_va != 0u) {
                    u32* td = reinterpret_cast<u32*>(base + kOffTexDesc + s * 64u);
                    td[0] = (t->width & 0xFFFFu) | ((t->height & 0xFFFFu) << 16u);
                    td[1] = t->internal_fmt;
                    td[2] = as<u32>(t->gpu_va & 0xFFFFFFFFULL);
                    td[3] = as<u32>(t->gpu_va >> 32);
                    td[4] = t->min_filter;
                    td[5] = t->mag_filter;
                }
            }
        }

        // 4. Write 64-byte MFBD + 64-byte Render Target 0 Descriptor
        const bool is_bgra = (cur_draw_fbo == 0u);
        u32* mfbd = reinterpret_cast<u32*>(base + kOffMfbd);
        mfbd[0] = 0x00000001u | (1u << 16u); // 1 color target, linear
        mfbd[1] = ((rt_w - 1u) & 0xFFFFu) | (((rt_h - 1u) & 0xFFFFu) << 16u);
        mfbd[2] = is_bgra ? pack_bgra8(clear_color) : pack_rgba8(clear_color);
        mfbd[4] = as<u32>((slot_va + kOffRt0) & 0xFFFFFFFFULL);
        mfbd[5] = as<u32>((slot_va + kOffRt0) >> 32);

        u32* rt0 = reinterpret_cast<u32*>(base + kOffRt0);
        rt0[0] = is_bgra ? 0x00000080u : 0x00000060u; // BGRA8888 scanout vs RGBA8888 FBO linear writeback
        rt0[1] = rt_pitch;
        rt0[2] = as<u32>(rt_va & 0xFFFFFFFFULL);
        rt0[3] = as<u32>(rt_va >> 32);

        // 5. Write 64-byte Draw Call Descriptor (DCD) with inclusive scissor bounds
        u32* dcd = reinterpret_cast<u32*>(base + kOffDcd);
        dcd[0] = (blend_en ? 1u : 0u) | (depth_en ? 2u : 0u) | (stencil_en ? 4u : 0u) | (scissor_en ? 8u : 0u);
        dcd[2] = as<u32>(fs_va & 0xFFFFFFFFULL);
        dcd[3] = as<u32>(fs_va >> 32);
        dcd[4] = as<u32>((slot_va + kOffFauFs) & 0xFFFFFFFFULL);
        dcd[5] = as<u32>((slot_va + kOffFauFs) >> 32);
        dcd[6] = as<u32>((slot_va + kOffAttrDesc) & 0xFFFFFFFFULL);
        dcd[7] = as<u32>((slot_va + kOffAttrDesc) >> 32);
        dcd[8] = as<u32>((slot_va + kOffTexDesc) & 0xFFFFFFFFULL);
        dcd[9] = as<u32>((slot_va + kOffTexDesc) >> 32);
        dcd[10] = (sx0 & 0xFFFFu) | ((sy0 & 0xFFFFu) << 16u);
        dcd[11] = ((sx1 - 1u) & 0xFFFFu) | (((sy1 - 1u) & 0xFFFFu) << 16u);

        // 6. Write 96-byte Indexed Vertex / Fragment Job Descriptor (IDVS)
        u32* idvs = reinterpret_cast<u32*>(base + kOffIdvsJob);
        idvs[4] = 0x00000009u; // job_type = IDVS (9)
        idvs[8] = count;
        idvs[9] = (instances > 0u) ? instances : 1u;
        idvs[10] = indexed ? ((index_type == kGlUnsignedShort) ? 2u : 3u) : 0u;
        idvs[12] = as<u32>(idx_va & 0xFFFFFFFFULL);
        idvs[13] = as<u32>(idx_va >> 32);
        idvs[14] = as<u32>(vs_va & 0xFFFFFFFFULL);
        idvs[15] = as<u32>(vs_va >> 32);
        idvs[16] = as<u32>((slot_va + kOffDcd) & 0xFFFFFFFFULL);
        idvs[17] = as<u32>((slot_va + kOffDcd) >> 32);
        idvs[18] = as<u32>((slot_va + kOffMfbd) & 0xFFFFFFFFULL);
        idvs[19] = as<u32>((slot_va + kOffMfbd) >> 32);
        idvs[20] = as<u32>((slot_va + kOffFauVs) & 0xFFFFFFFFULL);
        idvs[21] = as<u32>((slot_va + kOffFauVs) >> 32);

        if (mali->arch() == MaliArch::BifrostG52) {
            if (mali->submit_jm_job(slot_va + kOffIdvsJob, 1u).is_ok() &&
                mali->submit_jm_job(slot_va + kOffMfbd, 0u).is_ok()) {
                ++draw_submits;
            }
        } else {
            if (mali->submit_csf_ring(slot_va + kOffIdvsJob, 256u).is_ok()) {
                ++draw_submits;
            }
        }
    }
};

namespace {

constinit MaliGlEs3Context* g_mali_cur_ctx = nullptr;
constinit MaliGlEs3Context::Impl* g_mali_cur_impl = nullptr;
inline MaliGlEs3Context::Impl* mcur() noexcept { return g_mali_cur_impl; }

const u8* mgl_GetString(u32 name) {
    if (name == kGlVersion) return reinterpret_cast<const u8*>("OpenGL ES 3.0 KeelBare-Mali");
    if (name == kGlRenderer) return reinterpret_cast<const u8*>("ARM Mali Bifrost/Valhall");
    if (name == kGlVendor) return reinterpret_cast<const u8*>("KeelBare");
    return reinterpret_cast<const u8*>("");
}
u32 mgl_GetError() { auto* s = mcur(); if (!s) return 0u; const u32 e = s->last_err; s->last_err = 0u; return e; }
void mgl_GetIntegerv(u32 pname, i32* data) { if (data) *data = (pname == kGlStencilBits) ? 8 : 0; }
void mgl_GetFramebufferAttachmentParameteriv(u32, u32, u32 pname, i32* p) { if (p) *p = (pname == 0x8217u) ? 8 : 0; }
void mgl_Viewport(i32 x, i32 y, i32 w, i32 h) {
    if (auto* s = mcur()) {
        s->vp_x = x;
        s->vp_y = y;
        if (w > 0) s->vp_w = w;
        if (h > 0) s->vp_h = h;
    }
}
void mgl_Scissor(i32 x, i32 y, i32 w, i32 h) { if (auto* s = mcur()) { s->sc_x = x; s->sc_y = y; s->sc_w = w; s->sc_h = h; } }
void mgl_Enable(u32 c) {
    auto* s = mcur(); if (!s) return;
    if (c == kGlBlend) s->blend_en = true;
    else if (c == kGlScissorTest) s->scissor_en = true;
    else if (c == kGlDepthTest) s->depth_en = true;
    else if (c == kGlStencilTest) s->stencil_en = true;
}
void mgl_Disable(u32 c) {
    auto* s = mcur(); if (!s) return;
    if (c == kGlBlend) s->blend_en = false;
    else if (c == kGlScissorTest) s->scissor_en = false;
    else if (c == kGlDepthTest) s->depth_en = false;
    else if (c == kGlStencilTest) s->stencil_en = false;
}
void mgl_ClearColor(f32 r, f32 g, f32 b, f32 a) {
    auto* s = mcur(); if (!s) return;
    s->clear_color[0] = r; s->clear_color[1] = g; s->clear_color[2] = b; s->clear_color[3] = a;
    s->clear_bgra = pack_bgra8(s->clear_color);
}
void mgl_ClearDepthf(f32) {}
void mgl_ClearDepth(f64) {}
void mgl_ClearStencil(i32) {}
void mgl_Clear(u32 mask) {
    auto* s = mcur();
    if (!s || (mask & (kGlColorBit | kGlDepthBit | kGlStencilBit)) == 0u) return;
    s->flush_rings();
    if ((mask & kGlColorBit) != 0u) {
        u32 w = 0u, h = 0u, pitch = 0u, bpp = 4u;
        u64 va = 0u;
        MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, w, h, pitch, bpp, va);
        u32 x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
        if (compute_top_left_scissor(s->scissor_en, s->sc_x, s->sc_y, s->sc_w, s->sc_h, w, h, x0, y0, x1, y1)) {
            clear_color_rect(dst, w, h, pitch, bpp, x0, y0, x1, y1, s->clear_color, s->color_mask, s->cur_draw_fbo == 0u);
        }
    }
}
void mgl_DepthFunc(u32) {}
void mgl_DepthMask(u8 f) { if (auto* s = mcur()) s->depth_mask = (f != 0u); }
void mgl_ColorMask(u8 r, u8 g, u8 b, u8 a) { if (auto* s = mcur()) { s->color_mask[0] = r; s->color_mask[1] = g; s->color_mask[2] = b; s->color_mask[3] = a; } }
void mgl_StencilFunc(u32, i32, u32) {}
void mgl_StencilOp(u32, u32, u32) {}
void mgl_StencilOpSeparate(u32, u32, u32, u32) {}
void mgl_StencilMask(u32) {}
void mgl_BlendFuncSeparate(u32, u32, u32, u32) {}
void mgl_BlendColor(f32, f32, f32, f32) {}
void mgl_BlendEquation(u32) {}
void mgl_PixelStorei(u32, i32) {}

u32 mgl_CreateShader(u32 type) { auto* s = mcur(); if (!s) return 0u; const u32 id = s->alloc_id(); MaliShaderObj sh{}; sh.stage = (type == kGlFragmentShader) ? GpuShaderStage::Fragment : GpuShaderStage::Vertex; s->shaders.put(id, keel::move(sh)); return id; }
void mgl_ShaderSource(u32 shader, i32 count, const char* const* strings, const i32* lengths) {
    auto* s = mcur(); if (!s || !strings || count <= 0) return;
    auto* sh = s->shaders.get(shader); if (!sh) return;
    sh->source.clear();
    for (i32 i = 0; i < count; ++i) { if (!strings[i]) continue; if (lengths && lengths[i] >= 0) sh->source.append(StringRef(strings[i], as<usize>(lengths[i]))); else sh->source.append(StringRef(strings[i])); }
}
void mgl_CompileShader(u32 shader) {
    auto* s = mcur(); if (!s || !s->mali) return;
    auto* sh = s->shaders.get(shader); if (!sh) return;
    auto ir_r = glsl_to_gpu_ir(sh->stage, sh->source.as_ref());
    if (ir_r.is_err()) { sh->compiled = false; return; }
    sh->ir = keel::move(ir_r.value());
    auto mk_r = compile_mali_shader(sh->ir, s->mali->arch());
    if (mk_r.is_err()) { sh->compiled = false; return; }
    sh->kernel = keel::move(mk_r.value());
    sh->compiled = true;
}
void mgl_GetShaderiv(u32 shader, u32 pname, i32* params) { auto* s = mcur(); if (!s || !params) return; auto* sh = s->shaders.get(shader); *params = (pname == kGlCompileStatus && sh && sh->compiled) ? 1 : 0; }
void mgl_GetShaderInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void mgl_DeleteShader(u32 shader) { if (auto* s = mcur()) s->shaders.remove(shader); }

u32 mgl_CreateProgram() { auto* s = mcur(); if (!s) return 0u; const u32 id = s->alloc_id(); s->programs.put(id, MaliProgramObj{}); return id; }
void mgl_AttachShader(u32 prog, u32 shader) { auto* s = mcur(); if (!s) return; auto* p = s->programs.get(prog); auto* sh = s->shaders.get(shader); if (!p || !sh) return; if (sh->stage == GpuShaderStage::Vertex) p->vs_id = shader; else p->fs_id = shader; }
void mgl_LinkProgram(u32 prog) {
    auto* s = mcur(); if (!s || !s->mali) return;
    auto* p = s->programs.get(prog); if (!p) return;
    auto* vs = s->shaders.get(p->vs_id); auto* fs = s->shaders.get(p->fs_id);
    if (!vs || !fs || !vs->compiled || !fs->compiled) { p->linked = false; return; }
    if (link_ir_varyings(vs->ir, fs->ir).is_err()) { p->linked = false; return; }
    auto vk = compile_mali_shader(vs->ir, s->mali->arch());
    auto fk = compile_mali_shader(fs->ir, s->mali->arch());
    if (vk.is_err() || fk.is_err()) { p->linked = false; return; }
    p->vs_kernel = keel::move(vk.value());
    p->fs_kernel = keel::move(fk.value());
    mem_zero(p->vs_consts.data(), p->vs_consts.size() * sizeof(f32));
    mem_zero(p->fs_consts.data(), p->fs_consts.size() * sizeof(f32));
    for (u8 i = 0u; i < 8u; ++i) {
        p->vs_sampler_unit[i] = i;
        p->fs_sampler_unit[i] = i;
    }
    populate_program_uniforms(vs->ir, fs->ir, p->uniform_locs, p->uniform_map);
    p->linked = true;
}
void mgl_GetProgramiv(u32 prog, u32 pname, i32* params) { auto* s = mcur(); if (!s || !params) return; auto* p = s->programs.get(prog); *params = (pname == kGlLinkStatus && p && p->linked) ? 1 : 0; }
void mgl_GetProgramInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void mgl_UseProgram(u32 prog) { if (auto* s = mcur()) s->cur_program = prog; }
void mgl_DeleteProgram(u32 prog) { if (auto* s = mcur()) s->programs.remove(prog); }
i32 mgl_GetUniformLocation(u32 prog, const char* name) {
    auto* s = mcur(); if (!s || !name) return -1;
    auto* p = s->programs.get(prog); if (!p) return -1;
    return lookup_uniform_location(p->uniform_locs, name);
}
void mgl_Uniform1i(i32 loc, i32 v) {
    auto* s = mcur(); if (!s || loc <= 0) return;
    auto* p = s->programs.get(s->cur_program); if (!p) return;
    const usize idx = as<usize>(loc - 1);
    if (idx >= p->uniform_map.size()) return;
    const auto& u = p->uniform_map[idx];
    if (u.is_sampler) {
        const u8 unit = (v < 0) ? 0u : ((v > 7) ? 7u : as<u8>(v));
        if (u.vs_slot >= 0 && u.vs_slot < 8) p->vs_sampler_unit[u.vs_slot] = unit;
        if (u.fs_slot >= 0 && u.fs_slot < 8) p->fs_sampler_unit[u.fs_slot] = unit;
        return;
    }
    if (u.base == GpuIrBase::Int || u.base == GpuIrBase::UInt || u.base == GpuIrBase::Bool) {
        f32 bits_f = 0.0f;
        mem_copy(&bits_f, &v, sizeof(f32));
        s->write_uniform_f4(loc, bits_f, 0.0f, 0.0f, 0.0f);
        return;
    }
    s->write_uniform_f4(loc, as<f32>(v), 0.0f, 0.0f, 0.0f);
}
void mgl_Uniform1iv(i32 loc, i32 count, const i32* v) {
    if (!v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) mgl_Uniform1i(loc + i, v[i]);
}
void mgl_Uniform1f(i32 loc, f32 x) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, 0.0f, 0.0f, 0.0f); }
void mgl_Uniform1fv(i32 loc, i32 count, const f32* v) {
    auto* s = mcur(); if (!s || !v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i], 0.0f, 0.0f, 0.0f);
}
void mgl_Uniform2f(i32 loc, f32 x, f32 y) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, 0.0f, 0.0f); }
void mgl_Uniform2fv(i32 loc, i32 count, const f32* v) {
    auto* s = mcur(); if (!s || !v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i * 2 + 0], v[i * 2 + 1], 0.0f, 0.0f);
}
void mgl_Uniform3f(i32 loc, f32 x, f32 y, f32 z) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, z, 0.0f); }
void mgl_Uniform3fv(i32 loc, i32 count, const f32* v) {
    auto* s = mcur(); if (!s || !v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i * 3 + 0], v[i * 3 + 1], v[i * 3 + 2], 0.0f);
}
void mgl_Uniform4f(i32 loc, f32 x, f32 y, f32 z, f32 w) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, z, w); }
void mgl_Uniform4fv(i32 loc, i32 count, const f32* v) {
    auto* s = mcur(); if (!s || !v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i * 4 + 0], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]);
}
void mgl_UniformMatrix4fv(i32 loc, i32 count, u8 transpose, const f32* v) {
    auto* s = mcur(); if (!s || !v || count <= 0) return;
    for (i32 m = 0; m < count; ++m) {
        const f32* mat = v + as<usize>(m) * 16u;
        for (i32 c = 0; c < 4; ++c) {
            if (transpose) s->write_uniform_f4(loc + m * 4 + c, mat[c], mat[4 + c], mat[8 + c], mat[12 + c]);
            else s->write_uniform_f4(loc + m * 4 + c, mat[c * 4 + 0], mat[c * 4 + 1], mat[c * 4 + 2], mat[c * 4 + 3]);
        }
    }
}

void mgl_GenVertexArrays(i32 n, u32* a) { auto* s = mcur(); if (!s || !a || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->vaos.put(id, MaliVaoObj{}); a[i] = id; } }
void mgl_BindVertexArray(u32 a) { if (auto* s = mcur()) s->cur_vao = a; }
void mgl_DeleteVertexArrays(i32 n, const u32* a) { auto* s = mcur(); if (!s || !a || n <= 0) return; for (i32 i = 0; i < n; ++i) s->vaos.remove(a[i]); }
void mgl_GenBuffers(i32 n, u32* b) { auto* s = mcur(); if (!s || !b || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->buffers.put(id, MaliBufferObj{}); b[i] = id; } }
void mgl_BindBuffer(u32 target, u32 buf) {
    auto* s = mcur(); if (!s) return;
    if (target == kGlArrayBuffer) s->cur_array_buf = buf;
    else if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) v->element_buffer = buf; }
}
void mgl_BufferData(u32 target, isize size, const void* data, u32) {
    auto* s = mcur(); if (!s || size < 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    b->data.resize(as<usize>(size), u8{0});
    if (data && size > 0) mem_copy(b->data.data(), data, as<usize>(size));
}
void mgl_BufferSubData(u32 target, isize offset, isize size, const void* data) {
    auto* s = mcur(); if (!s || !data || offset < 0 || size <= 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    const usize uoff = as<usize>(offset), usz = as<usize>(size);
    if (uoff + usz <= b->data.size()) mem_copy(b->data.data() + uoff, data, usz);
}
void mgl_DeleteBuffers(i32 n, const u32* b) { auto* s = mcur(); if (!s || !b || n <= 0) return; for (i32 i = 0; i < n; ++i) s->buffers.remove(b[i]); }
void mgl_EnableVertexAttribArray(u32 idx) { auto* s = mcur(); if (!s || idx >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[idx].enabled = true; }
void mgl_VertexAttribPointer(u32 idx, i32 sz, u32 type, u8 norm, i32 stride, const void* ptr) {
    auto* s = mcur(); if (!s || idx >= 8u) return;
    if (auto* v = s->vaos.get(s->cur_vao)) {
        auto& a = v->attribs[idx];
        a.size = sz; a.type = type; a.normalized = norm;
        a.stride = (stride > 0) ? stride : (sz * 4);
        a.offset = reinterpret_cast<usize>(ptr);
        a.buffer_id = s->cur_array_buf;
    }
}
void mgl_VertexAttribDivisor(u32 idx, u32 div) { auto* s = mcur(); if (!s || idx >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[idx].divisor = div; }
void mgl_DrawArraysInstanced(u32, i32, i32 count, i32 inst) { if (auto* s = mcur()) { if (count > 0 && inst > 0) s->submit_draw(as<u32>(count), as<u32>(inst), false, 0u, 0u); } }
void mgl_DrawArrays(u32 mode, i32 first, i32 count) { mgl_DrawArraysInstanced(mode, first, count, 1); }
void mgl_DrawElements(u32, i32 count, u32 type, const void* indices) { if (auto* s = mcur()) { if (count > 0) s->submit_draw(as<u32>(count), 1u, true, type, reinterpret_cast<usize>(indices)); } }

void mgl_GenTextures(i32 n, u32* t) { auto* s = mcur(); if (!s || !t || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->textures.put(id, MaliTexObj{}); t[i] = id; } }
void mgl_ActiveTexture(u32 t) { if (auto* s = mcur()) { if (t >= kGlTexture0 && t < kGlTexture0 + 8u) s->cur_tex_unit = t - kGlTexture0; } }
void mgl_BindTexture(u32, u32 t) { if (auto* s = mcur()) s->bound_tex[s->cur_tex_unit] = t; }
void mgl_TexParameteri(u32, u32 pname, i32 param) {
    auto* s = mcur(); if (!s) return;
    if (auto* t = s->textures.get(s->bound_tex[s->cur_tex_unit])) {
        if (pname == kGlTexMinFilter) t->min_filter = as<u32>(param);
        else if (pname == kGlTexMagFilter) t->mag_filter = as<u32>(param);
        else if (pname == kGlTexWrapS) t->wrap_s = as<u32>(param);
        else if (pname == kGlTexWrapT) t->wrap_t = as<u32>(param);
    }
}
void mgl_TexImage2D(u32, i32, i32 ifmt, i32 w, i32 h, i32, u32 format, u32, const void* pixels) {
    auto* s = mcur(); if (!s || !s->pages || !s->mali || w <= 0 || h <= 0) return;
    const u32 tid = s->bound_tex[s->cur_tex_unit];
    auto* t = s->textures.get(tid); if (!t) return;
    s->unmap_texture(*t);
    t->width = as<u32>(w); t->height = as<u32>(h); t->internal_fmt = as<u32>(ifmt);
    t->bytes_per_px = tex_bpp_from_fmt(t->internal_fmt);
    const usize total_bytes = as<usize>(t->width) * as<usize>(t->height) * as<usize>(t->bytes_per_px);
    const usize pages_n = (total_bytes + kPageSize - 1u) / kPageSize;
    auto dr = DmaBuffer::alloc(*s->pages, pages_n, 1u);
    if (dr.is_err()) return;
    auto va_opt = s->tex_va_alloc.alloc_pages(pages_n);
    if (!va_opt.has_value()) return;
    const u64 va = va_opt.value();
    if (s->mali->mmu().map_pages(va, dr.value().phys(), pages_n, true).is_err()) {
        s->tex_va_alloc.free_pages(va, pages_n);
        return;
    }
    t->dma = keel::move(dr.value());
    t->gpu_va = va;
    t->mapped_pages = pages_n;
    if (pixels) {
        if (format == kGlFormatRgb && t->bytes_per_px == 4u) {
            const u8* src = static_cast<const u8*>(pixels);
            u8* dst = t->dma.virt();
            const usize px_cnt = as<usize>(t->width) * as<usize>(t->height);
            for (usize i = 0u; i < px_cnt; ++i) {
                dst[i * 4u + 0u] = src[i * 3u + 0u];
                dst[i * 4u + 1u] = src[i * 3u + 1u];
                dst[i * 4u + 2u] = src[i * 3u + 2u];
                dst[i * 4u + 3u] = 0xFFu;
            }
        } else {
            mem_copy(t->dma.virt(), pixels, total_bytes);
        }
    }
}
void mgl_TexSubImage2D(u32, i32, i32 xo, i32 yo, i32 w, i32 h, u32 format, u32, const void* pixels) {
    auto* s = mcur(); if (!s || !pixels || xo < 0 || yo < 0 || w <= 0 || h <= 0) return;
    auto* t = s->textures.get(s->bound_tex[s->cur_tex_unit]);
    if (!t || !t->dma.is_valid() || as<u32>(xo + w) > t->width || as<u32>(yo + h) > t->height) return;
    const u8* src = static_cast<const u8*>(pixels);
    const usize dst_stride = as<usize>(t->width) * as<usize>(t->bytes_per_px);
    if (format == kGlFormatRgb && t->bytes_per_px == 4u) {
        for (i32 r = 0; r < h; ++r) {
            u8* dst_row = t->dma.virt() + as<usize>(yo + r) * dst_stride + as<usize>(xo) * 4u;
            const u8* src_row = src + as<usize>(r * w) * 3u;
            for (i32 c = 0; c < w; ++c) {
                dst_row[c * 4 + 0] = src_row[c * 3 + 0]; dst_row[c * 4 + 1] = src_row[c * 3 + 1];
                dst_row[c * 4 + 2] = src_row[c * 3 + 2]; dst_row[c * 4 + 3] = 0xFFu;
            }
        }
    } else {
        const usize rb = as<usize>(w) * as<usize>(t->bytes_per_px);
        for (i32 r = 0; r < h; ++r) {
            mem_copy(t->dma.virt() + as<usize>(yo + r) * dst_stride + as<usize>(xo) * as<usize>(t->bytes_per_px), src + as<usize>(r) * rb, rb);
        }
    }
}
void mgl_DeleteTextures(i32 n, const u32* t) {
    auto* s = mcur(); if (!s || !t || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (auto* tx = s->textures.get(t[i])) s->unmap_texture(*tx);
        s->textures.remove(t[i]);
    }
}
void mgl_GenFramebuffers(i32 n, u32* f) { auto* s = mcur(); if (!s || !f || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->fbos.put(id, MaliFboObj{}); f[i] = id; } }
void mgl_DeleteFramebuffers(i32 n, const u32* f) { auto* s = mcur(); if (!s || !f || n <= 0) return; for (i32 i = 0; i < n; ++i) s->fbos.remove(f[i]); }
void mgl_BindFramebuffer(u32 target, u32 f) {
    auto* s = mcur(); if (!s) return;
    if (target == kGlReadFramebuffer) s->cur_read_fbo = f;
    else if (target == kGlDrawFramebuffer) s->cur_draw_fbo = f;
    else { s->cur_read_fbo = f; s->cur_draw_fbo = f; }
}
void mgl_FramebufferTexture2D(u32, u32 attach, u32, u32 tex, i32) {
    auto* s = mcur(); if (!s) return;
    if (auto* f = s->fbos.get(s->cur_draw_fbo)) { if (attach == kGlColorAttachment0) f->color_tex = tex; }
}
u32 mgl_CheckFramebufferStatus(u32) {
    auto* s = mcur(); if (!s) return kGlFramebufferIncompleteAttachment;
    if (s->cur_draw_fbo == 0u) return kGlFramebufferComplete;
    auto* f = s->fbos.get(s->cur_draw_fbo);
    if (!f) return kGlFramebufferIncompleteAttachment;
    auto* t = s->textures.get(f->color_tex);
    return (t && t->dma.is_valid()) ? kGlFramebufferComplete : kGlFramebufferIncompleteAttachment;
}
void mgl_BlitFramebuffer(i32 sx0, i32 sy0, i32 sx1, i32 sy1, i32, i32, i32, i32, u32, u32) {
    auto* s = mcur(); if (!s || sx1 <= sx0 || sy1 <= sy0) return;
    s->flush_rings();
    u32 sw = 0u, sh = 0u, sp = 0u, sbpp = 4u, dw = 0u, dh = 0u, dp = 0u, dbpp = 4u;
    u64 sva = 0u, dva = 0u;
    MutByteRef src = s->target_color_bytes(s->cur_read_fbo, sw, sh, sp, sbpp, sva);
    MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, dw, dh, dp, dbpp, dva);
    if (!src.empty() && !dst.empty()) {
        copy_dirty_rect_bgra32(dst, ByteRef(src.data(), src.size()), (sw < dw) ? sw : dw, (sh < dh) ? sh : dh, (sp < dp) ? sp : dp, as<u32>(sx0), as<u32>(sy0), as<u32>(sx1 - sx0), as<u32>(sy1 - sy0));
    }
}
void mgl_GenRenderbuffers(i32 n, u32* r) { auto* s = mcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->rbos.put(id, MaliRboObj{}); r[i] = id; } }
void mgl_DeleteRenderbuffers(i32 n, const u32* r) { auto* s = mcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) s->rbos.remove(r[i]); }
void mgl_BindRenderbuffer(u32, u32 r) { if (auto* s = mcur()) s->cur_rbo = r; }
void mgl_RenderbufferStorage(u32, u32 ifmt, i32 w, i32 h) { auto* s = mcur(); if (!s || w <= 0 || h <= 0) return; if (auto* r = s->rbos.get(s->cur_rbo)) { r->internal_fmt = ifmt; r->width = as<u32>(w); r->height = as<u32>(h); } }
void mgl_FramebufferRenderbuffer(u32, u32 attach, u32, u32 r) {
    auto* s = mcur(); if (!s) return;
    if (auto* f = s->fbos.get(s->cur_draw_fbo)) {
        if (attach == kGlDepthStencilAttachment || attach == kGlStencilAttachment) f->ds_rbo = r;
    }
}

} // namespace

MaliGlEs3Context::~MaliGlEs3Context() noexcept { shutdown(); }

Error MaliGlEs3Context::init(PageBitmapAllocator& pages,
                             MaliDevice& mali,
                             RkVop2DisplayDevice* display) noexcept {
    shutdown();
    if (!mali.is_initialized() || !mali.has_3d_ready()) {
        return Error{ErrorCode::NotSupported, 0};
    }
    auto impl = make_unique<Impl>();
    if (!impl) return Error{ErrorCode::OutOfRange, 0};
    impl->pages = &pages;
    impl->mali = &mali;
    impl->display = display;
    impl->tex_va_alloc.init(kMaliVaTexRangeBase, kMaliVaTexRangeLimit);
    if (display && display->is_initialized()) {
        impl->fbo0_w = display->display_width();
        impl->fbo0_h = display->display_height();
        impl->vp_x = 0;
        impl->vp_y = 0;
        impl->vp_w = as<i32>(impl->fbo0_w);
        impl->vp_h = as<i32>(impl->fbo0_h);
        impl->sc_w = as<i32>(impl->fbo0_w);
        impl->sc_h = as<i32>(impl->fbo0_h);
    }

    const usize free_p = pages.free_pages();
    const usize job_pages = (free_p >= 2048u) ? 64u : ((free_p >= 512u) ? 16u : 4u);
    const usize vbo_pages = choose_vbo_ring_pages(free_p, 4u);

    auto jd = DmaBuffer::alloc(pages, job_pages, 1u);
    auto vb = DmaBuffer::alloc(pages, vbo_pages, 1u);
    if (jd.is_err() || vb.is_err()) return Error{ErrorCode::OutOfRange, 0};
    impl->job_dma = keel::move(jd.value());
    impl->vbo_dma = keel::move(vb.value());
    impl->job_pages_mapped = job_pages;
    impl->vbo_pages_mapped = vbo_pages;

    if (mali.mmu().map_pages(kMaliVaJobDesc, impl->job_dma.phys(), job_pages, true).is_err() ||
        mali.mmu().map_pages(kMaliVaVbo, impl->vbo_dma.phys(), vbo_pages, false).is_err()) {
        return Error{ErrorCode::IoError, 0};
    }
    if (display && display->is_initialized()) {
        for (u32 i = 0u; i < display->scanout_count() && i < RkVop2DisplayDevice::kMaxScanouts; ++i) {
            const u64 va = kMaliVaScanoutBase + as<u64>(i) * kMaliVaScanoutStride;
            const MutByteRef sb = display->scanout_bytes(i);
            const usize sp = (sb.size() + kPageSize - 1u) / kPageSize;
            if (sp > 0u && mali.mmu().map_pages(va, display->scanout_phys(i), sp, true).is_ok()) {
                impl->scanout_va[i] = va;
                impl->scanout_pages[i] = sp;
                impl->mapped_scanout_count = i + 1u;
            }
        }
    }
    m_impl = keel::move(impl);
    m_initialized = true;
    return Error::ok();
}

void MaliGlEs3Context::shutdown() noexcept {
    if (g_mali_cur_ctx == this) { g_mali_cur_ctx = nullptr; g_mali_cur_impl = nullptr; }
    if (m_impl) {
        for (auto e : m_impl->textures) m_impl->unmap_texture(e.value);
        m_impl->textures.clear();
        m_impl->tex_va_alloc.reset();
        if (m_impl->mali && m_impl->mali->mmu().is_initialized()) {
            auto& mmu = m_impl->mali->mmu();
            for (u32 i = 0u; i < m_impl->mapped_scanout_count; ++i) {
                mmu.unmap_pages(m_impl->scanout_va[i], m_impl->scanout_pages[i]);
            }
            if (m_impl->vbo_pages_mapped > 0u) mmu.unmap_pages(kMaliVaVbo, m_impl->vbo_pages_mapped);
            if (m_impl->job_pages_mapped > 0u) mmu.unmap_pages(kMaliVaJobDesc, m_impl->job_pages_mapped);
        }
        m_impl->vbo_dma.reset();
        m_impl->job_dma.reset();
        m_impl.reset();
    }
    m_initialized = false;
}

void MaliGlEs3Context::make_current() noexcept { g_mali_cur_ctx = this; g_mali_cur_impl = m_impl.get(); }
MaliGlEs3Context* MaliGlEs3Context::current() noexcept { return g_mali_cur_ctx; }
void MaliGlEs3Context::gles_flush() noexcept {
    if (m_impl) m_impl->flush_rings();
}
void MaliGlEs3Context::gles_swap_buffers() noexcept {
    if (m_impl && m_impl->display && m_impl->display->is_initialized()) {
        m_impl->flush_rings();
        keel::discard(m_impl->display->flip_scanout(m_impl->display->back_scanout_index(), m_vsync));
    }
}
Error MaliGlEs3Context::resize_default_framebuffer(u32, u32 new_w, u32 new_h) noexcept {
    if (!m_impl || new_w == 0u || new_h == 0u) return Error{ErrorCode::InvalidArgument, 0};
    m_impl->fbo0_w = new_w; m_impl->fbo0_h = new_h;
    m_impl->vp_x = 0; m_impl->vp_y = 0;
    m_impl->vp_w = as<i32>(new_w); m_impl->vp_h = as<i32>(new_h);
    m_impl->sc_w = as<i32>(new_w); m_impl->sc_h = as<i32>(new_h);
    return Error::ok();
}
u32 MaliGlEs3Context::draw_submit_count() const noexcept { return m_impl ? m_impl->draw_submits : 0u; }

void* MaliGlEs3Context::get_proc_address(const char* name) noexcept {
    if (!name) return nullptr;
    struct Entry { const char* name; void* fn; };
    static const Entry kTable[] = {
        {"glGetString", reinterpret_cast<void*>(&mgl_GetString)},
        {"glGetError", reinterpret_cast<void*>(&mgl_GetError)},
        {"glGetIntegerv", reinterpret_cast<void*>(&mgl_GetIntegerv)},
        {"glGetFramebufferAttachmentParameteriv", reinterpret_cast<void*>(&mgl_GetFramebufferAttachmentParameteriv)},
        {"glViewport", reinterpret_cast<void*>(&mgl_Viewport)},
        {"glScissor", reinterpret_cast<void*>(&mgl_Scissor)},
        {"glEnable", reinterpret_cast<void*>(&mgl_Enable)},
        {"glDisable", reinterpret_cast<void*>(&mgl_Disable)},
        {"glClearColor", reinterpret_cast<void*>(&mgl_ClearColor)},
        {"glClearDepthf", reinterpret_cast<void*>(&mgl_ClearDepthf)},
        {"glClearDepth", reinterpret_cast<void*>(&mgl_ClearDepth)},
        {"glClearStencil", reinterpret_cast<void*>(&mgl_ClearStencil)},
        {"glClear", reinterpret_cast<void*>(&mgl_Clear)},
        {"glDepthFunc", reinterpret_cast<void*>(&mgl_DepthFunc)},
        {"glDepthMask", reinterpret_cast<void*>(&mgl_DepthMask)},
        {"glColorMask", reinterpret_cast<void*>(&mgl_ColorMask)},
        {"glStencilFunc", reinterpret_cast<void*>(&mgl_StencilFunc)},
        {"glStencilOp", reinterpret_cast<void*>(&mgl_StencilOp)},
        {"glStencilOpSeparate", reinterpret_cast<void*>(&mgl_StencilOpSeparate)},
        {"glStencilMask", reinterpret_cast<void*>(&mgl_StencilMask)},
        {"glBlendFuncSeparate", reinterpret_cast<void*>(&mgl_BlendFuncSeparate)},
        {"glBlendColor", reinterpret_cast<void*>(&mgl_BlendColor)},
        {"glBlendEquation", reinterpret_cast<void*>(&mgl_BlendEquation)},
        {"glPixelStorei", reinterpret_cast<void*>(&mgl_PixelStorei)},
        {"glCreateShader", reinterpret_cast<void*>(&mgl_CreateShader)},
        {"glShaderSource", reinterpret_cast<void*>(&mgl_ShaderSource)},
        {"glCompileShader", reinterpret_cast<void*>(&mgl_CompileShader)},
        {"glGetShaderiv", reinterpret_cast<void*>(&mgl_GetShaderiv)},
        {"glGetShaderInfoLog", reinterpret_cast<void*>(&mgl_GetShaderInfoLog)},
        {"glDeleteShader", reinterpret_cast<void*>(&mgl_DeleteShader)},
        {"glCreateProgram", reinterpret_cast<void*>(&mgl_CreateProgram)},
        {"glAttachShader", reinterpret_cast<void*>(&mgl_AttachShader)},
        {"glLinkProgram", reinterpret_cast<void*>(&mgl_LinkProgram)},
        {"glGetProgramiv", reinterpret_cast<void*>(&mgl_GetProgramiv)},
        {"glGetProgramInfoLog", reinterpret_cast<void*>(&mgl_GetProgramInfoLog)},
        {"glUseProgram", reinterpret_cast<void*>(&mgl_UseProgram)},
        {"glDeleteProgram", reinterpret_cast<void*>(&mgl_DeleteProgram)},
        {"glGetUniformLocation", reinterpret_cast<void*>(&mgl_GetUniformLocation)},
        {"glUniform1i", reinterpret_cast<void*>(&mgl_Uniform1i)},
        {"glUniform1iv", reinterpret_cast<void*>(&mgl_Uniform1iv)},
        {"glUniform1f", reinterpret_cast<void*>(&mgl_Uniform1f)},
        {"glUniform1fv", reinterpret_cast<void*>(&mgl_Uniform1fv)},
        {"glUniform2f", reinterpret_cast<void*>(&mgl_Uniform2f)},
        {"glUniform2fv", reinterpret_cast<void*>(&mgl_Uniform2fv)},
        {"glUniform3f", reinterpret_cast<void*>(&mgl_Uniform3f)},
        {"glUniform3fv", reinterpret_cast<void*>(&mgl_Uniform3fv)},
        {"glUniform4f", reinterpret_cast<void*>(&mgl_Uniform4f)},
        {"glUniform4fv", reinterpret_cast<void*>(&mgl_Uniform4fv)},
        {"glUniformMatrix4fv", reinterpret_cast<void*>(&mgl_UniformMatrix4fv)},
        {"glGenVertexArrays", reinterpret_cast<void*>(&mgl_GenVertexArrays)},
        {"glBindVertexArray", reinterpret_cast<void*>(&mgl_BindVertexArray)},
        {"glDeleteVertexArrays", reinterpret_cast<void*>(&mgl_DeleteVertexArrays)},
        {"glGenBuffers", reinterpret_cast<void*>(&mgl_GenBuffers)},
        {"glBindBuffer", reinterpret_cast<void*>(&mgl_BindBuffer)},
        {"glBufferData", reinterpret_cast<void*>(&mgl_BufferData)},
        {"glBufferSubData", reinterpret_cast<void*>(&mgl_BufferSubData)},
        {"glDeleteBuffers", reinterpret_cast<void*>(&mgl_DeleteBuffers)},
        {"glEnableVertexAttribArray", reinterpret_cast<void*>(&mgl_EnableVertexAttribArray)},
        {"glVertexAttribPointer", reinterpret_cast<void*>(&mgl_VertexAttribPointer)},
        {"glVertexAttribDivisor", reinterpret_cast<void*>(&mgl_VertexAttribDivisor)},
        {"glDrawArrays", reinterpret_cast<void*>(&mgl_DrawArrays)},
        {"glDrawArraysInstanced", reinterpret_cast<void*>(&mgl_DrawArraysInstanced)},
        {"glDrawElements", reinterpret_cast<void*>(&mgl_DrawElements)},
        {"glGenTextures", reinterpret_cast<void*>(&mgl_GenTextures)},
        {"glBindTexture", reinterpret_cast<void*>(&mgl_BindTexture)},
        {"glActiveTexture", reinterpret_cast<void*>(&mgl_ActiveTexture)},
        {"glTexParameteri", reinterpret_cast<void*>(&mgl_TexParameteri)},
        {"glTexImage2D", reinterpret_cast<void*>(&mgl_TexImage2D)},
        {"glTexSubImage2D", reinterpret_cast<void*>(&mgl_TexSubImage2D)},
        {"glDeleteTextures", reinterpret_cast<void*>(&mgl_DeleteTextures)},
        {"glGenFramebuffers", reinterpret_cast<void*>(&mgl_GenFramebuffers)},
        {"glDeleteFramebuffers", reinterpret_cast<void*>(&mgl_DeleteFramebuffers)},
        {"glBindFramebuffer", reinterpret_cast<void*>(&mgl_BindFramebuffer)},
        {"glFramebufferTexture2D", reinterpret_cast<void*>(&mgl_FramebufferTexture2D)},
        {"glCheckFramebufferStatus", reinterpret_cast<void*>(&mgl_CheckFramebufferStatus)},
        {"glBlitFramebuffer", reinterpret_cast<void*>(&mgl_BlitFramebuffer)},
        {"glGenRenderbuffers", reinterpret_cast<void*>(&mgl_GenRenderbuffers)},
        {"glDeleteRenderbuffers", reinterpret_cast<void*>(&mgl_DeleteRenderbuffers)},
        {"glBindRenderbuffer", reinterpret_cast<void*>(&mgl_BindRenderbuffer)},
        {"glRenderbufferStorage", reinterpret_cast<void*>(&mgl_RenderbufferStorage)},
        {"glFramebufferRenderbuffer", reinterpret_cast<void*>(&mgl_FramebufferRenderbuffer)},
    };
    for (const auto& e : kTable) {
        if (mali_cstr_eq(name, e.name)) return e.fn;
    }
    return nullptr;
}

} // namespace keel::bare
