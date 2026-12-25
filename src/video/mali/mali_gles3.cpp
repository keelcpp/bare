#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/hash_map.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kGlDepthBit = 0x00000100u;
constexpr u32 kGlStencilBit = 0x00000400u;
constexpr u32 kGlColorBit = 0x00004000u;
constexpr u32 kGlUnsignedShort = 0x1403u;
constexpr u32 kGlFragmentShader = 0x8B30u;
constexpr u32 kGlCompileStatus = 0x8B81u;
constexpr u32 kGlLinkStatus = 0x8B82u;
constexpr u32 kGlFramebufferComplete = 0x8CD5u;
constexpr u32 kGlFramebufferIncompleteAttachment = 0x8CD6u;
constexpr u32 kGlReadFramebuffer = 0x8CA8u;
constexpr u32 kGlDrawFramebuffer = 0x8CA9u;
constexpr u32 kGlColorAttachment0 = 0x8CE0u;
constexpr u32 kGlDepthStencilAttachment = 0x821Au;
constexpr u32 kGlVendor = 0x1F00u;
constexpr u32 kGlRenderer = 0x1F01u;
constexpr u32 kGlVersion = 0x1F02u;
constexpr u32 kGlStencilBits = 0x0D57u;
constexpr u32 kGlTexture0 = 0x84C0u;
constexpr u32 kGlArrayBuffer = 0x8892u;
constexpr u32 kGlElementArrayBuffer = 0x8893u;
constexpr u32 kGlR8 = 0x8229u;
constexpr u32 kGlRg8 = 0x822Bu;
constexpr u32 kGlRgba16f = 0x881Au;
constexpr u32 kGlRgba32f = 0x8814u;
constexpr u32 kGlFormatRgb = 0x1907u;

// GPU 48-bit LPAE VA layout
constexpr u64 kMaliVaJobDesc = 0x000010000000ULL;    // 4 pages (16 KiB): IDVS, DCD, MFBD, RT0, Shader, FAU
constexpr u64 kMaliVaVbo = 0x000010100000ULL;        // 4 pages (16 KiB)
constexpr u64 kMaliVaScanoutBase = 0x000012000000ULL;
constexpr u64 kMaliVaScanoutStride = 0x000002000000ULL;
constexpr u64 kMaliVaTexBase = 0x000020000000ULL;
constexpr u64 kMaliVaTexStride = 0x000001000000ULL;
constexpr usize kMaliJobPages = 4u;
constexpr usize kMaliVboPages = 4u;

// Descriptor offsets inside `job_dma` (16 KiB)
constexpr usize kOffIdvsJob = 0x0000u;    // 96 bytes (IDVS Job Descriptor)
constexpr usize kOffDcd = 0x0080u;        // 64 bytes (Draw Call Descriptor)
constexpr usize kOffMfbd = 0x0100u;       // 64 bytes (Multi-Sample Framebuffer Descriptor)
constexpr usize kOffRt0 = 0x0140u;        // 64 bytes (Render Target 0 Descriptor)
constexpr usize kOffFau = 0x0200u;        // 1024 bytes (FAU uniform buffer)
constexpr usize kOffTexDesc = 0x0600u;    // 8 * 64 = 512 bytes
constexpr usize kOffAttrDesc = 0x0800u;   // 8 * 32 = 256 bytes
constexpr usize kOffShaders = 0x1000u;    // VS & FS machine code

[[nodiscard]] bool mali_cstr_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == *b;
}

[[nodiscard]] u32 mali_pack_bgra(const f32 c[4]) noexcept {
    auto ch = [](f32 x) noexcept -> u32 {
        const f32 cl = (x < 0.0f) ? 0.0f : ((x > 1.0f) ? 1.0f : x);
        return as<u32>(cl * 255.0f + 0.5f) & 0xFFu;
    };
    return ch(c[2]) | (ch(c[1]) << 8u) | (ch(c[0]) << 16u) | (ch(c[3]) << 24u);
}

[[nodiscard]] u32 mali_tex_bpp(u32 ifmt) noexcept {
    if (ifmt == kGlR8) return 1u;
    if (ifmt == kGlRg8) return 2u;
    if (ifmt == kGlRgba16f) return 8u;
    if (ifmt == kGlRgba32f) return 16u;
    return 4u;
}

struct MaliShaderObj {
    GpuShaderStage stage = GpuShaderStage::Vertex;
    String source{};
    GpuIrModule ir{};
    MaliShaderKernel kernel{};
    bool compiled = false;
};

struct MaliUniformEntry {
    i32 vs_slot = -1;
    i32 fs_slot = -1;
};

struct MaliProgramObj {
    u32 vs_id = 0u;
    u32 fs_id = 0u;
    bool linked = false;
    MaliShaderKernel vs_kernel{};
    MaliShaderKernel fs_kernel{};
    HashMap<String, i32> uniform_locs{};
    Array<MaliUniformEntry> uniform_map{};
    StaticArray<f32, 64 * 4> uniforms{};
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
    u32 width = 1280u;
    u32 height = 800u;
    bool blend_en = false;
    bool depth_en = false;
    bool depth_mask = true;
    bool stencil_en = false;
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

    void unmap_texture(MaliTexObj& t) noexcept {
        if (t.gpu_va != 0u && mali && mali->mmu().is_initialized()) {
            mali->mmu().unmap_pages(t.gpu_va, t.dma.page_count());
        }
        t.gpu_va = 0u;
        t.dma.reset();
    }

    MutByteRef target_color_bytes(u32 fbo_id, u32& out_w, u32& out_h, u32& out_pitch, u64& out_va) noexcept {
        if (fbo_id != 0u) {
            if (auto* f = fbos.get(fbo_id)) {
                if (auto* t = textures.get(f->color_tex)) {
                    if (t->dma.is_valid()) {
                        out_w = t->width; out_h = t->height;
                        out_pitch = t->width * t->bytes_per_px; out_va = t->gpu_va;
                        return t->dma.bytes();
                    }
                }
            }
            out_w = 0u; out_h = 0u; out_pitch = 0u; out_va = 0u;
            return {};
        }
        if (display && display->is_initialized()) {
            const u32 back = display->back_scanout_index();
            out_w = display->display_width();
            out_h = display->display_height();
            out_pitch = display->display_fb_info().pitch_bytes;
            out_va = (back < mapped_scanout_count) ? scanout_va[back] : 0u;
            return display->scanout_bytes(back);
        }
        out_w = width; out_h = height; out_pitch = width * 4u; out_va = 0u;
        return {};
    }

    void write_uniform_f4(i32 loc, f32 x, f32 y, f32 z, f32 w) noexcept {
        auto* p = programs.get(cur_program);
        if (!p || loc <= 0) return;
        const usize idx = as<usize>(loc - 1);
        if (idx >= p->uniform_map.size()) return;
        const usize base = idx * 4u;
        if (base + 4u <= p->uniforms.size()) {
            p->uniforms[base + 0u] = x; p->uniforms[base + 1u] = y;
            p->uniforms[base + 2u] = z; p->uniforms[base + 3u] = w;
        }
    }

    void submit_draw(u32 count, u32 instances, bool indexed, u32 index_type, usize index_off) noexcept {
        if (!mali || !mali->has_3d_ready() || count == 0u) return;
        u8* base = job_dma.virt();
        mem_zero(base, 0x1000u);

        u32 rt_w = 0u, rt_h = 0u, rt_pitch = 0u;
        u64 rt_va = 0u;
        keel::discard(target_color_bytes(cur_draw_fbo, rt_w, rt_h, rt_pitch, rt_va));
        if (rt_w == 0u) rt_w = width;
        if (rt_h == 0u) rt_h = height;
        if (rt_pitch == 0u) rt_pitch = rt_w * 4u;

        // 1. Copy compiled VS/FS shader kernels + FAU uniforms into job_dma
        u64 vs_va = 0u, fs_va = 0u;
        if (auto* prog = programs.get(cur_program)) {
            if (prog->linked) {
                const usize vs_len = prog->vs_kernel.code.size();
                const usize fs_off = (vs_len + 63u) & ~usize{63};
                const usize fs_len = prog->fs_kernel.code.size();
                if (kOffShaders + fs_off + fs_len <= job_dma.size_bytes()) {
                    if (vs_len > 0u) mem_copy(base + kOffShaders, prog->vs_kernel.code.data(), vs_len);
                    if (fs_len > 0u) mem_copy(base + kOffShaders + fs_off, prog->fs_kernel.code.data(), fs_len);
                    vs_va = kMaliVaJobDesc + as<u64>(kOffShaders);
                    fs_va = kMaliVaJobDesc + as<u64>(kOffShaders + fs_off);
                }
                mem_copy(base + kOffFau, prog->uniforms.data(), prog->uniforms.size() * sizeof(f32));
            }
        }

        // 2. Stream active VAO buffers & IBO into vbo_dma and write Attribute Descriptors
        usize cursor = 0u;
        auto stream_buf = [&](u32 bid, u64& out_va) -> bool {
            auto* b = buffers.get(bid);
            if (!b || b->data.empty()) return false;
            const usize aligned = (cursor + 63u) & ~usize{63};
            if (aligned + b->data.size() > vbo_dma.size_bytes()) return false;
            mem_copy(vbo_dma.virt() + aligned, b->data.data(), b->data.size());
            out_va = kMaliVaVbo + as<u64>(aligned);
            cursor = aligned + b->data.size();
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

        // 3. Write 64-byte Texture Descriptors (8 units)
        for (u32 u = 0u; u < 8u; ++u) {
            if (auto* t = textures.get(bound_tex[u])) {
                if (t->gpu_va != 0u) {
                    u32* td = reinterpret_cast<u32*>(base + kOffTexDesc + u * 64u);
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
        u32* mfbd = reinterpret_cast<u32*>(base + kOffMfbd);
        mfbd[0] = 0x00000001u | (1u << 16u); // 1 color target, linear
        mfbd[1] = ((rt_w - 1u) & 0xFFFFu) | (((rt_h - 1u) & 0xFFFFu) << 16u);
        mfbd[2] = clear_bgra;
        mfbd[4] = as<u32>((kMaliVaJobDesc + kOffRt0) & 0xFFFFFFFFULL);
        mfbd[5] = as<u32>((kMaliVaJobDesc + kOffRt0) >> 32);

        u32* rt0 = reinterpret_cast<u32*>(base + kOffRt0);
        rt0[0] = 0x00000080u; // BGRA8888 linear writeback
        rt0[1] = rt_pitch;
        rt0[2] = as<u32>(rt_va & 0xFFFFFFFFULL);
        rt0[3] = as<u32>(rt_va >> 32);

        // 5. Write 64-byte Draw Call Descriptor (DCD)
        u32* dcd = reinterpret_cast<u32*>(base + kOffDcd);
        dcd[0] = (blend_en ? 1u : 0u) | (depth_en ? 2u : 0u) | (stencil_en ? 4u : 0u);
        dcd[2] = as<u32>(fs_va & 0xFFFFFFFFULL);
        dcd[3] = as<u32>(fs_va >> 32);
        dcd[4] = as<u32>((kMaliVaJobDesc + kOffFau) & 0xFFFFFFFFULL);
        dcd[5] = as<u32>((kMaliVaJobDesc + kOffFau) >> 32);
        dcd[6] = as<u32>((kMaliVaJobDesc + kOffAttrDesc) & 0xFFFFFFFFULL);
        dcd[7] = as<u32>((kMaliVaJobDesc + kOffAttrDesc) >> 32);
        dcd[8] = as<u32>((kMaliVaJobDesc + kOffTexDesc) & 0xFFFFFFFFULL);
        dcd[9] = as<u32>((kMaliVaJobDesc + kOffTexDesc) >> 32);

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
        idvs[16] = as<u32>((kMaliVaJobDesc + kOffDcd) & 0xFFFFFFFFULL);
        idvs[17] = as<u32>((kMaliVaJobDesc + kOffDcd) >> 32);
        idvs[18] = as<u32>((kMaliVaJobDesc + kOffMfbd) & 0xFFFFFFFFULL);
        idvs[19] = as<u32>((kMaliVaJobDesc + kOffMfbd) >> 32);

        if (mali->arch() == MaliArch::BifrostG52) {
            if (mali->submit_jm_job(kMaliVaJobDesc + kOffIdvsJob, 1u).is_ok() &&
                mali->submit_jm_job(kMaliVaJobDesc + kOffMfbd, 0u).is_ok()) {
                ++draw_submits;
            }
        } else {
            if (mali->submit_csf_ring(kMaliVaJobDesc + kOffIdvsJob, 256u).is_ok()) {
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
void mgl_Viewport(i32, i32, i32 w, i32 h) { if (auto* s = mcur()) { if (w > 0) s->width = as<u32>(w); if (h > 0) s->height = as<u32>(h); } }
void mgl_Scissor(i32, i32, i32, i32) {}
void mgl_Enable(u32 c) { auto* s = mcur(); if (!s) return; if (c == 0x0BE2u) s->blend_en = true; else if (c == 0x0B71u) s->depth_en = true; else if (c == 0x0B90u) s->stencil_en = true; }
void mgl_Disable(u32 c) { auto* s = mcur(); if (!s) return; if (c == 0x0BE2u) s->blend_en = false; else if (c == 0x0B71u) s->depth_en = false; else if (c == 0x0B90u) s->stencil_en = false; }
void mgl_ClearColor(f32 r, f32 g, f32 b, f32 a) {
    auto* s = mcur(); if (!s) return;
    s->clear_color[0] = r; s->clear_color[1] = g; s->clear_color[2] = b; s->clear_color[3] = a;
    s->clear_bgra = mali_pack_bgra(s->clear_color);
}
void mgl_ClearDepthf(f32) {}
void mgl_ClearDepth(f64) {}
void mgl_ClearStencil(i32) {}
void mgl_Clear(u32 mask) {
    auto* s = mcur();
    if (!s || (mask & (kGlColorBit | kGlDepthBit | kGlStencilBit)) == 0u) return;
    if ((mask & kGlColorBit) != 0u) {
        u32 w = 0u, h = 0u, pitch = 0u;
        u64 va = 0u;
        MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, w, h, pitch, va);
        if (!dst.empty() && w > 0u && h > 0u && pitch >= w * 4u) {
            const u32 px = s->clear_bgra;
            for (u32 y = 0u; y < h; ++y) {
                u32* row = reinterpret_cast<u32*>(dst.data() + as<usize>(y) * as<usize>(pitch));
                for (u32 x = 0u; x < w; ++x) row[x] = px;
            }
        }
    }
}
void mgl_DepthFunc(u32) {}
void mgl_DepthMask(u8 f) { if (auto* s = mcur()) s->depth_mask = (f != 0u); }
void mgl_ColorMask(u8, u8, u8, u8) {}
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
    p->uniform_locs.clear();
    p->uniform_map.clear();
    for (const auto& u : vs->ir.uniforms) {
        const i32 loc = as<i32>(p->uniform_map.size()) + 1;
        p->uniform_map.push_back(MaliUniformEntry{as<i32>(u.slot), -1});
        p->uniform_locs.put(String::from(u.name.as_ref()), loc);
    }
    for (const auto& u : fs->ir.uniforms) {
        if (i32* ex = p->uniform_locs.get(u.name.as_ref())) {
            p->uniform_map[as<usize>(*ex - 1)].fs_slot = as<i32>(u.slot);
        } else {
            const i32 loc = as<i32>(p->uniform_map.size()) + 1;
            p->uniform_map.push_back(MaliUniformEntry{-1, as<i32>(u.slot)});
            p->uniform_locs.put(String::from(u.name.as_ref()), loc);
        }
    }
    p->linked = true;
}
void mgl_GetProgramiv(u32 prog, u32 pname, i32* params) { auto* s = mcur(); if (!s || !params) return; auto* p = s->programs.get(prog); *params = (pname == kGlLinkStatus && p && p->linked) ? 1 : 0; }
void mgl_GetProgramInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void mgl_UseProgram(u32 prog) { if (auto* s = mcur()) s->cur_program = prog; }
void mgl_DeleteProgram(u32 prog) { if (auto* s = mcur()) s->programs.remove(prog); }
i32 mgl_GetUniformLocation(u32 prog, const char* name) { auto* s = mcur(); if (!s || !name) return -1; auto* p = s->programs.get(prog); if (!p) return -1; if (i32* l = p->uniform_locs.get(StringRef(name))) return *l; return -1; }
void mgl_Uniform1i(i32 loc, i32 v) { if (auto* s = mcur()) s->write_uniform_f4(loc, as<f32>(v), 0.0f, 0.0f, 0.0f); }
void mgl_Uniform1f(i32 loc, f32 x) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, 0.0f, 0.0f, 0.0f); }
void mgl_Uniform2f(i32 loc, f32 x, f32 y) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, 0.0f, 0.0f); }
void mgl_Uniform3f(i32 loc, f32 x, f32 y, f32 z) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, z, 0.0f); }
void mgl_Uniform4f(i32 loc, f32 x, f32 y, f32 z, f32 w) { if (auto* s = mcur()) s->write_uniform_f4(loc, x, y, z, w); }
void mgl_Uniform4fv(i32 loc, i32 count, const f32* v) { auto* s = mcur(); if (!s || !v || count <= 0) return; for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i * 4 + 0], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]); }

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
        if (pname == 0x2801u) t->min_filter = as<u32>(param);
        else if (pname == 0x2800u) t->mag_filter = as<u32>(param);
        else if (pname == 0x2802u) t->wrap_s = as<u32>(param);
        else if (pname == 0x2803u) t->wrap_t = as<u32>(param);
    }
}
void mgl_TexImage2D(u32, i32, i32 ifmt, i32 w, i32 h, i32, u32 format, u32, const void* pixels) {
    auto* s = mcur(); if (!s || !s->pages || !s->mali || w <= 0 || h <= 0) return;
    const u32 tid = s->bound_tex[s->cur_tex_unit];
    auto* t = s->textures.get(tid); if (!t) return;
    s->unmap_texture(*t);
    t->width = as<u32>(w); t->height = as<u32>(h); t->internal_fmt = as<u32>(ifmt);
    t->bytes_per_px = mali_tex_bpp(t->internal_fmt);
    const usize total_bytes = as<usize>(t->width) * as<usize>(t->height) * as<usize>(t->bytes_per_px);
    const usize pages_n = (total_bytes + kPageSize - 1u) / kPageSize;
    auto dr = DmaBuffer::alloc(*s->pages, pages_n, 1u);
    if (dr.is_err()) return;
    const u64 va = kMaliVaTexBase + as<u64>(tid & 0x3Fu) * kMaliVaTexStride;
    if (s->mali->mmu().map_pages(va, dr.value().phys(), pages_n, true).is_err()) return;
    t->dma = keel::move(dr.value());
    t->gpu_va = va;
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
    u32 sw = 0u, sh = 0u, sp = 0u, dw = 0u, dh = 0u, dp = 0u;
    u64 sva = 0u, dva = 0u;
    MutByteRef src = s->target_color_bytes(s->cur_read_fbo, sw, sh, sp, sva);
    MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, dw, dh, dp, dva);
    if (!src.empty() && !dst.empty()) {
        copy_dirty_rect_bgra32(dst, ByteRef(src.data(), src.size()), (sw < dw) ? sw : dw, (sh < dh) ? sh : dh, (sp < dp) ? sp : dp, as<u32>(sx0), as<u32>(sy0), as<u32>(sx1 - sx0), as<u32>(sy1 - sy0));
    }
}
void mgl_GenRenderbuffers(i32 n, u32* r) { auto* s = mcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->rbos.put(id, MaliRboObj{}); r[i] = id; } }
void mgl_DeleteRenderbuffers(i32 n, const u32* r) { auto* s = mcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) s->rbos.remove(r[i]); }
void mgl_BindRenderbuffer(u32, u32 r) { if (auto* s = mcur()) s->cur_rbo = r; }
void mgl_RenderbufferStorage(u32, u32 ifmt, i32 w, i32 h) { auto* s = mcur(); if (!s || w <= 0 || h <= 0) return; if (auto* r = s->rbos.get(s->cur_rbo)) { r->internal_fmt = ifmt; r->width = as<u32>(w); r->height = as<u32>(h); } }
void mgl_FramebufferRenderbuffer(u32, u32 attach, u32, u32 r) { auto* s = mcur(); if (!s) return; if (auto* f = s->fbos.get(s->cur_draw_fbo)) { if (attach == kGlDepthStencilAttachment) f->ds_rbo = r; } }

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
    if (display && display->is_initialized()) {
        impl->width = display->display_width();
        impl->height = display->display_height();
    }
    auto jd = DmaBuffer::alloc(pages, kMaliJobPages, 1u);
    auto vb = DmaBuffer::alloc(pages, kMaliVboPages, 1u);
    if (jd.is_err() || vb.is_err()) return Error{ErrorCode::OutOfRange, 0};
    impl->job_dma = keel::move(jd.value());
    impl->vbo_dma = keel::move(vb.value());
    if (mali.mmu().map_pages(kMaliVaJobDesc, impl->job_dma.phys(), kMaliJobPages, true).is_err() ||
        mali.mmu().map_pages(kMaliVaVbo, impl->vbo_dma.phys(), kMaliVboPages, false).is_err()) {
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
        if (m_impl->mali && m_impl->mali->mmu().is_initialized()) {
            auto& mmu = m_impl->mali->mmu();
            for (u32 i = 0u; i < m_impl->mapped_scanout_count; ++i) {
                mmu.unmap_pages(m_impl->scanout_va[i], m_impl->scanout_pages[i]);
            }
            mmu.unmap_pages(kMaliVaVbo, kMaliVboPages);
            mmu.unmap_pages(kMaliVaJobDesc, kMaliJobPages);
        }
        m_impl->vbo_dma.reset();
        m_impl->job_dma.reset();
        m_impl.reset();
    }
    m_initialized = false;
}

void MaliGlEs3Context::make_current() noexcept { g_mali_cur_ctx = this; g_mali_cur_impl = m_impl.get(); }
MaliGlEs3Context* MaliGlEs3Context::current() noexcept { return g_mali_cur_ctx; }
void MaliGlEs3Context::gles_flush() noexcept {}
void MaliGlEs3Context::gles_swap_buffers() noexcept {
    if (m_impl && m_impl->display && m_impl->display->is_initialized()) {
        keel::discard(m_impl->display->flip_scanout(m_impl->display->back_scanout_index(), m_vsync));
    }
}
Error MaliGlEs3Context::resize_default_framebuffer(u32, u32 new_w, u32 new_h) noexcept {
    if (!m_impl || new_w == 0u || new_h == 0u) return Error{ErrorCode::InvalidArgument, 0};
    m_impl->width = new_w; m_impl->height = new_h;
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
        {"glUniform1f", reinterpret_cast<void*>(&mgl_Uniform1f)},
        {"glUniform2f", reinterpret_cast<void*>(&mgl_Uniform2f)},
        {"glUniform3f", reinterpret_cast<void*>(&mgl_Uniform3f)},
        {"glUniform4f", reinterpret_cast<void*>(&mgl_Uniform4f)},
        {"glUniform4fv", reinterpret_cast<void*>(&mgl_Uniform4fv)},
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
