#include "keel/bare/rpi_gpu.h"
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

// GPU VA layout within 32 MiB V3D 1-level MMU table (8 pages = 8192 PTEs)
constexpr u32 kV3dVaBcl = 0x00100000u;
constexpr u32 kV3dVaRcl = 0x00104000u;
constexpr u32 kV3dVaShader = 0x00108000u;
constexpr u32 kV3dVaUnif = 0x0010C000u;
constexpr u32 kV3dVaTile = 0x00110000u;
constexpr u32 kV3dVaVbo = 0x00120000u;
constexpr u32 kV3dVaScanoutBase = 0x00200000u;
constexpr u32 kV3dVaScanoutStride = 0x00200000u;
constexpr u32 kV3dVaTexBase = 0x00800000u;
constexpr u32 kV3dVaTexStride = 0x00040000u;
constexpr usize kV3dVboPages = 4u;

[[nodiscard]] bool v3d_cstr_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == *b;
}

[[nodiscard]] u32 v3d_pack_bgra(const f32 c[4]) noexcept {
    auto ch = [](f32 x) noexcept -> u32 {
        const f32 cl = (x < 0.0f) ? 0.0f : ((x > 1.0f) ? 1.0f : x);
        return as<u32>(cl * 255.0f + 0.5f) & 0xFFu;
    };
    return ch(c[2]) | (ch(c[1]) << 8u) | (ch(c[0]) << 16u) | (ch(c[3]) << 24u);
}

[[nodiscard]] u32 v3d_tex_bpp(u32 ifmt) noexcept {
    if (ifmt == kGlR8) return 1u;
    if (ifmt == kGlRg8) return 2u;
    if (ifmt == kGlRgba16f) return 8u;
    if (ifmt == kGlRgba32f) return 16u;
    return 4u;
}

struct V3dShaderObj {
    GpuShaderStage stage = GpuShaderStage::Vertex;
    String source{};
    GpuIrModule ir{};
    V3dQpuKernel kernel{};
    bool compiled = false;
};

struct V3dUniformEntry {
    i32 vs_slot = -1;
    i32 fs_slot = -1;
};

struct V3dProgramObj {
    u32 vs_id = 0u;
    u32 fs_id = 0u;
    bool linked = false;
    V3dQpuKernel vs_kernel{};
    V3dQpuKernel fs_kernel{};
    HashMap<String, i32> uniform_locs{};
    Array<V3dUniformEntry> uniform_map{};
    StaticArray<f32, 64 * 4> uniforms{};
};

struct V3dBufferObj {
    Array<u8> data{};
};

struct V3dTexObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x8058u;
    u32 bytes_per_px = 4u;
    u32 min_filter = 0x2601u;
    u32 mag_filter = 0x2601u;
    u32 wrap_s = 0x812Fu;
    u32 wrap_t = 0x812Fu;
    bool uif_tiled = false;
    u32 gpu_va = 0u;
    DmaBuffer dma{};
};

struct V3dRboObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x88F0u;
};

struct V3dFboObj {
    u32 color_tex = 0u;
    u32 ds_rbo = 0u;
};

struct V3dAttribState {
    bool enabled = false;
    i32 size = 4;
    u32 type = 0x1406u;
    u8 normalized = 0u;
    i32 stride = 16;
    usize offset = 0u;
    u32 buffer_id = 0u;
    u32 divisor = 0u;
};

struct V3dVaoObj {
    u32 element_buffer = 0u;
    V3dAttribState attribs[8]{};
};

} // namespace

struct V3dGlEs3Context::Impl {
    PageBitmapAllocator* pages = nullptr;
    V3dDevice* v3d = nullptr;
    RpiHvsDisplayDevice* display = nullptr;
    DmaBuffer bcl_dma{};
    DmaBuffer rcl_dma{};
    DmaBuffer shader_dma{};
    DmaBuffer unif_dma{};
    DmaBuffer tile_dma{};
    DmaBuffer vbo_dma{};
    u32 scanout_va[RpiHvsDisplayDevice::kMaxScanouts]{};
    usize scanout_pages[RpiHvsDisplayDevice::kMaxScanouts]{};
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
    bool stencil_en = false;
    bool depth_en = false;
    bool depth_mask = true;
    f32 clear_color[4]{0.0f, 0.0f, 0.0f, 1.0f};
    u32 clear_rgba = 0xFF000000u;

    Array<u8> last_bcl{};
    Array<u8> last_rcl{};
    u32 draw_submits = 0u;

    HashMap<u32, V3dShaderObj> shaders{};
    HashMap<u32, V3dProgramObj> programs{};
    HashMap<u32, V3dBufferObj> buffers{};
    HashMap<u32, V3dTexObj> textures{};
    HashMap<u32, V3dRboObj> rbos{};
    HashMap<u32, V3dFboObj> fbos{};
    HashMap<u32, V3dVaoObj> vaos{};

    u32 alloc_id() noexcept { return next_id++; }

    void unmap_texture(V3dTexObj& t) noexcept {
        if (t.gpu_va != 0u && v3d && v3d->mmu().is_initialized()) {
            v3d->mmu().unmap_pages(t.gpu_va, t.dma.page_count());
        }
        t.gpu_va = 0u;
        t.dma.reset();
    }

    MutByteRef target_color_bytes(u32 fbo_id, u32& out_w, u32& out_h, u32& out_pitch, u32& out_va) noexcept {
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
            out_va = (back < mapped_scanout_count) ? scanout_va[back] : (kV3dVaTile + 8192u);
            return display->scanout_bytes(back);
        }
        out_w = width; out_h = height; out_pitch = width * 4u; out_va = kV3dVaTile + 8192u;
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

    void submit_draw(u32 mode, u32 count, u32 instances, bool indexed, u32 index_type, usize index_off) noexcept {
        if (!v3d || !v3d->is_initialized() || count == 0u) return;

        // Upload shaders, uniforms, and GL_SHADER_STATE record
        if (auto* prog = programs.get(cur_program)) {
            if (prog->linked) {
                const usize vs_len = prog->vs_kernel.code.size();
                const usize fs_off = (vs_len + 15u) & ~usize{15};
                const usize fs_len = prog->fs_kernel.code.size();
                if (64u + fs_off + fs_len <= shader_dma.size_bytes()) {
                    u32* hdr = reinterpret_cast<u32*>(shader_dma.virt());
                    hdr[0] = kV3dVaShader + 64u;
                    hdr[1] = kV3dVaShader + 64u + as<u32>(fs_off);
                    hdr[2] = kV3dVaUnif;
                    if (vs_len > 0u) mem_copy(shader_dma.virt() + 64u, prog->vs_kernel.code.data(), vs_len);
                    if (fs_len > 0u) mem_copy(shader_dma.virt() + 64u + fs_off, prog->fs_kernel.code.data(), fs_len);
                }
                mem_copy(unif_dma.virt(), prog->uniforms.data(), prog->uniforms.size() * sizeof(f32));
            }
        }

        // Stream VAO vertex buffers & IBO into mapped vbo_dma
        usize cursor = 0u;
        auto stream_buf = [&](u32 bid, u32& out_va) -> bool {
            auto* b = buffers.get(bid);
            if (!b || b->data.empty()) return false;
            const usize aligned = (cursor + 15u) & ~usize{15};
            if (aligned + b->data.size() > vbo_dma.size_bytes()) return false;
            mem_copy(vbo_dma.virt() + aligned, b->data.data(), b->data.size());
            out_va = kV3dVaVbo + as<u32>(aligned);
            cursor = aligned + b->data.size();
            return true;
        };

        u32 idx_va = 0u;
        if (auto* vao = vaos.get(cur_vao)) {
            u32* attr_rec = reinterpret_cast<u32*>(shader_dma.virt() + 16u);
            for (u32 i = 0u; i < 4u; ++i) {
                if (!vao->attribs[i].enabled) continue;
                u32 bva = 0u;
                if (stream_buf(vao->attribs[i].buffer_id, bva)) {
                    attr_rec[i * 2u + 0u] = bva + as<u32>(vao->attribs[i].offset);
                    attr_rec[i * 2u + 1u] = as<u32>(vao->attribs[i].stride);
                }
            }
            if (indexed && vao->element_buffer != 0u) {
                if (stream_buf(vao->element_buffer, idx_va)) {
                    idx_va += as<u32>(index_off);
                }
            }
        }

        u32 rt_w = 0u, rt_h = 0u, rt_pitch = 0u, rt_va = 0u;
        keel::discard(target_color_bytes(cur_draw_fbo, rt_w, rt_h, rt_pitch, rt_va));

        V3dCleDrawParams p{};
        p.width = (rt_w > 0u) ? rt_w : width;
        p.height = (rt_h > 0u) ? rt_h : height;
        p.tile_alloc_va = kV3dVaTile;
        p.tile_alloc_size = 4096u;
        p.tile_state_va = kV3dVaTile + 4096u;
        p.shader_state_va = kV3dVaShader;
        p.rt_color_va = rt_va;
        p.clear_color_rgba = clear_rgba;
        p.vertex_count = count;
        p.instance_count = (instances > 0u) ? instances : 1u;
        p.prim_mode = mode;
        p.indexed = indexed;
        p.index_va = idx_va;
        p.index_type = (index_type == kGlUnsignedShort) ? 0u : 1u;
        p.blend_enable = blend_en;
        p.stencil_enable = stencil_en;
        p.depth_test = depth_en;

        last_bcl.clear();
        last_rcl.clear();
        build_v3d_bcl(last_bcl, p, v3d->v3d_ver());
        build_v3d_rcl(last_rcl, p, v3d->v3d_ver());
        if (last_bcl.size() <= bcl_dma.size_bytes() && last_rcl.size() <= rcl_dma.size_bytes()) {
            mem_copy(bcl_dma.virt(), last_bcl.data(), last_bcl.size());
            mem_copy(rcl_dma.virt(), last_rcl.data(), last_rcl.size());
            if (v3d->submit_cl(kV3dVaBcl, as<u32>(last_bcl.size()),
                               kV3dVaRcl, as<u32>(last_rcl.size())).is_ok()) {
                ++draw_submits;
            }
        }
    }
};

namespace {

constinit V3dGlEs3Context* g_v3d_cur_ctx = nullptr;
constinit V3dGlEs3Context::Impl* g_v3d_cur_impl = nullptr;
inline V3dGlEs3Context::Impl* vcur() noexcept { return g_v3d_cur_impl; }

const u8* vgl_GetString(u32 name) {
    if (name == kGlVersion) return reinterpret_cast<const u8*>("OpenGL ES 3.0 KeelBare-V3D");
    if (name == kGlRenderer) return reinterpret_cast<const u8*>("Broadcom V3D 4.2/7.1 TBDR");
    if (name == kGlVendor) return reinterpret_cast<const u8*>("KeelBare");
    return reinterpret_cast<const u8*>("");
}
u32 vgl_GetError() { auto* s = vcur(); if (!s) return 0u; const u32 e = s->last_err; s->last_err = 0u; return e; }
void vgl_GetIntegerv(u32 pname, i32* data) { if (data) *data = (pname == kGlStencilBits) ? 8 : 0; }
void vgl_GetFramebufferAttachmentParameteriv(u32, u32, u32 pname, i32* p) { if (p) *p = (pname == 0x8217u) ? 8 : 0; }
void vgl_Viewport(i32, i32, i32 w, i32 h) { if (auto* s = vcur()) { if (w > 0) s->width = as<u32>(w); if (h > 0) s->height = as<u32>(h); } }
void vgl_Scissor(i32, i32, i32, i32) {}
void vgl_Enable(u32 c) { auto* s = vcur(); if (!s) return; if (c == 0x0BE2u) s->blend_en = true; else if (c == 0x0B71u) s->depth_en = true; else if (c == 0x0B90u) s->stencil_en = true; }
void vgl_Disable(u32 c) { auto* s = vcur(); if (!s) return; if (c == 0x0BE2u) s->blend_en = false; else if (c == 0x0B71u) s->depth_en = false; else if (c == 0x0B90u) s->stencil_en = false; }
void vgl_ClearColor(f32 r, f32 g, f32 b, f32 a) {
    auto* s = vcur(); if (!s) return;
    s->clear_color[0] = r; s->clear_color[1] = g; s->clear_color[2] = b; s->clear_color[3] = a;
    s->clear_rgba = v3d_pack_bgra(s->clear_color);
}
void vgl_ClearDepthf(f32) {}
void vgl_ClearDepth(f64) {}
void vgl_ClearStencil(i32) {}
void vgl_Clear(u32 mask) {
    auto* s = vcur();
    if (!s || (mask & (kGlColorBit | kGlDepthBit | kGlStencilBit)) == 0u) return;
    if ((mask & kGlColorBit) != 0u) {
        u32 w = 0u, h = 0u, pitch = 0u, va = 0u;
        MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, w, h, pitch, va);
        if (!dst.empty() && w > 0u && h > 0u && pitch >= w * 4u) {
            const u32 px = s->clear_rgba;
            for (u32 y = 0u; y < h; ++y) {
                u32* row = reinterpret_cast<u32*>(dst.data() + as<usize>(y) * as<usize>(pitch));
                for (u32 x = 0u; x < w; ++x) row[x] = px;
            }
        }
    }
}
void vgl_DepthFunc(u32) {}
void vgl_DepthMask(u8 f) { if (auto* s = vcur()) s->depth_mask = (f != 0u); }
void vgl_ColorMask(u8, u8, u8, u8) {}
void vgl_StencilFunc(u32, i32, u32) {}
void vgl_StencilOp(u32, u32, u32) {}
void vgl_StencilOpSeparate(u32, u32, u32, u32) {}
void vgl_StencilMask(u32) {}
void vgl_BlendFuncSeparate(u32, u32, u32, u32) {}
void vgl_BlendColor(f32, f32, f32, f32) {}
void vgl_BlendEquation(u32) {}
void vgl_PixelStorei(u32, i32) {}

u32 vgl_CreateShader(u32 type) { auto* s = vcur(); if (!s) return 0u; const u32 id = s->alloc_id(); V3dShaderObj sh{}; sh.stage = (type == kGlFragmentShader) ? GpuShaderStage::Fragment : GpuShaderStage::Vertex; s->shaders.put(id, keel::move(sh)); return id; }
void vgl_ShaderSource(u32 shader, i32 count, const char* const* strings, const i32* lengths) {
    auto* s = vcur(); if (!s || !strings || count <= 0) return;
    auto* sh = s->shaders.get(shader); if (!sh) return;
    sh->source.clear();
    for (i32 i = 0; i < count; ++i) { if (!strings[i]) continue; if (lengths && lengths[i] >= 0) sh->source.append(StringRef(strings[i], as<usize>(lengths[i]))); else sh->source.append(StringRef(strings[i])); }
}
void vgl_CompileShader(u32 shader) {
    auto* s = vcur(); if (!s || !s->v3d) return;
    auto* sh = s->shaders.get(shader); if (!sh) return;
    auto ir_r = glsl_to_gpu_ir(sh->stage, sh->source.as_ref());
    if (ir_r.is_err()) { sh->compiled = false; return; }
    sh->ir = keel::move(ir_r.value());
    auto qpu_r = compile_v3d_qpu_shader(sh->ir, s->v3d->v3d_ver());
    if (qpu_r.is_err()) { sh->compiled = false; return; }
    sh->kernel = keel::move(qpu_r.value());
    sh->compiled = true;
}
void vgl_GetShaderiv(u32 shader, u32 pname, i32* params) { auto* s = vcur(); if (!s || !params) return; auto* sh = s->shaders.get(shader); *params = (pname == kGlCompileStatus && sh && sh->compiled) ? 1 : 0; }
void vgl_GetShaderInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void vgl_DeleteShader(u32 shader) { if (auto* s = vcur()) s->shaders.remove(shader); }

u32 vgl_CreateProgram() { auto* s = vcur(); if (!s) return 0u; const u32 id = s->alloc_id(); s->programs.put(id, V3dProgramObj{}); return id; }
void vgl_AttachShader(u32 prog, u32 shader) { auto* s = vcur(); if (!s) return; auto* p = s->programs.get(prog); auto* sh = s->shaders.get(shader); if (!p || !sh) return; if (sh->stage == GpuShaderStage::Vertex) p->vs_id = shader; else p->fs_id = shader; }
void vgl_LinkProgram(u32 prog) {
    auto* s = vcur(); if (!s || !s->v3d) return;
    auto* p = s->programs.get(prog); if (!p) return;
    auto* vs = s->shaders.get(p->vs_id); auto* fs = s->shaders.get(p->fs_id);
    if (!vs || !fs || !vs->compiled || !fs->compiled) { p->linked = false; return; }
    if (link_ir_varyings(vs->ir, fs->ir).is_err()) { p->linked = false; return; }
    auto vk = compile_v3d_qpu_shader(vs->ir, s->v3d->v3d_ver());
    auto fk = compile_v3d_qpu_shader(fs->ir, s->v3d->v3d_ver());
    if (vk.is_err() || fk.is_err()) { p->linked = false; return; }
    p->vs_kernel = keel::move(vk.value());
    p->fs_kernel = keel::move(fk.value());
    p->uniform_locs.clear();
    p->uniform_map.clear();
    for (const auto& u : vs->ir.uniforms) {
        const i32 loc = as<i32>(p->uniform_map.size()) + 1;
        p->uniform_map.push_back(V3dUniformEntry{as<i32>(u.slot), -1});
        p->uniform_locs.put(String::from(u.name.as_ref()), loc);
    }
    for (const auto& u : fs->ir.uniforms) {
        if (i32* ex = p->uniform_locs.get(u.name.as_ref())) {
            p->uniform_map[as<usize>(*ex - 1)].fs_slot = as<i32>(u.slot);
        } else {
            const i32 loc = as<i32>(p->uniform_map.size()) + 1;
            p->uniform_map.push_back(V3dUniformEntry{-1, as<i32>(u.slot)});
            p->uniform_locs.put(String::from(u.name.as_ref()), loc);
        }
    }
    p->linked = true;
}
void vgl_GetProgramiv(u32 prog, u32 pname, i32* params) { auto* s = vcur(); if (!s || !params) return; auto* p = s->programs.get(prog); *params = (pname == kGlLinkStatus && p && p->linked) ? 1 : 0; }
void vgl_GetProgramInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void vgl_UseProgram(u32 prog) { if (auto* s = vcur()) s->cur_program = prog; }
void vgl_DeleteProgram(u32 prog) { if (auto* s = vcur()) s->programs.remove(prog); }
i32 vgl_GetUniformLocation(u32 prog, const char* name) { auto* s = vcur(); if (!s || !name) return -1; auto* p = s->programs.get(prog); if (!p) return -1; if (i32* l = p->uniform_locs.get(StringRef(name))) return *l; return -1; }
void vgl_Uniform1i(i32 loc, i32 v) { if (auto* s = vcur()) s->write_uniform_f4(loc, as<f32>(v), 0.0f, 0.0f, 0.0f); }
void vgl_Uniform1f(i32 loc, f32 x) { if (auto* s = vcur()) s->write_uniform_f4(loc, x, 0.0f, 0.0f, 0.0f); }
void vgl_Uniform2f(i32 loc, f32 x, f32 y) { if (auto* s = vcur()) s->write_uniform_f4(loc, x, y, 0.0f, 0.0f); }
void vgl_Uniform3f(i32 loc, f32 x, f32 y, f32 z) { if (auto* s = vcur()) s->write_uniform_f4(loc, x, y, z, 0.0f); }
void vgl_Uniform4f(i32 loc, f32 x, f32 y, f32 z, f32 w) { if (auto* s = vcur()) s->write_uniform_f4(loc, x, y, z, w); }
void vgl_Uniform4fv(i32 loc, i32 count, const f32* v) { auto* s = vcur(); if (!s || !v || count <= 0) return; for (i32 i = 0; i < count; ++i) s->write_uniform_f4(loc + i, v[i * 4 + 0], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]); }

void vgl_GenVertexArrays(i32 n, u32* a) { auto* s = vcur(); if (!s || !a || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->vaos.put(id, V3dVaoObj{}); a[i] = id; } }
void vgl_BindVertexArray(u32 a) { if (auto* s = vcur()) s->cur_vao = a; }
void vgl_DeleteVertexArrays(i32 n, const u32* a) { auto* s = vcur(); if (!s || !a || n <= 0) return; for (i32 i = 0; i < n; ++i) s->vaos.remove(a[i]); }
void vgl_GenBuffers(i32 n, u32* b) { auto* s = vcur(); if (!s || !b || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->buffers.put(id, V3dBufferObj{}); b[i] = id; } }
void vgl_BindBuffer(u32 target, u32 buf) {
    auto* s = vcur(); if (!s) return;
    if (target == kGlArrayBuffer) s->cur_array_buf = buf;
    else if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) v->element_buffer = buf; }
}
void vgl_BufferData(u32 target, isize size, const void* data, u32) {
    auto* s = vcur(); if (!s || size < 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    b->data.resize(as<usize>(size), u8{0});
    if (data && size > 0) mem_copy(b->data.data(), data, as<usize>(size));
}
void vgl_BufferSubData(u32 target, isize offset, isize size, const void* data) {
    auto* s = vcur(); if (!s || !data || offset < 0 || size <= 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    const usize uoff = as<usize>(offset), usz = as<usize>(size);
    if (uoff + usz <= b->data.size()) mem_copy(b->data.data() + uoff, data, usz);
}
void vgl_DeleteBuffers(i32 n, const u32* b) { auto* s = vcur(); if (!s || !b || n <= 0) return; for (i32 i = 0; i < n; ++i) s->buffers.remove(b[i]); }
void vgl_EnableVertexAttribArray(u32 idx) { auto* s = vcur(); if (!s || idx >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[idx].enabled = true; }
void vgl_VertexAttribPointer(u32 idx, i32 sz, u32 type, u8 norm, i32 stride, const void* ptr) {
    auto* s = vcur(); if (!s || idx >= 8u) return;
    if (auto* v = s->vaos.get(s->cur_vao)) {
        auto& a = v->attribs[idx];
        a.size = sz; a.type = type; a.normalized = norm;
        a.stride = (stride > 0) ? stride : (sz * 4);
        a.offset = reinterpret_cast<usize>(ptr);
        a.buffer_id = s->cur_array_buf;
    }
}
void vgl_VertexAttribDivisor(u32 idx, u32 div) { auto* s = vcur(); if (!s || idx >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[idx].divisor = div; }
void vgl_DrawArraysInstanced(u32 mode, i32, i32 count, i32 inst) { if (auto* s = vcur()) { if (count > 0 && inst > 0) s->submit_draw(mode, as<u32>(count), as<u32>(inst), false, 0u, 0u); } }
void vgl_DrawArrays(u32 mode, i32 first, i32 count) { vgl_DrawArraysInstanced(mode, first, count, 1); }
void vgl_DrawElements(u32 mode, i32 count, u32 type, const void* indices) { if (auto* s = vcur()) { if (count > 0) s->submit_draw(mode, as<u32>(count), 1u, true, type, reinterpret_cast<usize>(indices)); } }

void vgl_GenTextures(i32 n, u32* t) { auto* s = vcur(); if (!s || !t || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->textures.put(id, V3dTexObj{}); t[i] = id; } }
void vgl_ActiveTexture(u32 t) { if (auto* s = vcur()) { if (t >= kGlTexture0 && t < kGlTexture0 + 8u) s->cur_tex_unit = t - kGlTexture0; } }
void vgl_BindTexture(u32, u32 t) { if (auto* s = vcur()) s->bound_tex[s->cur_tex_unit] = t; }
void vgl_TexParameteri(u32, u32 pname, i32 param) {
    auto* s = vcur(); if (!s) return;
    if (auto* t = s->textures.get(s->bound_tex[s->cur_tex_unit])) {
        if (pname == 0x2801u) t->min_filter = as<u32>(param);
        else if (pname == 0x2800u) t->mag_filter = as<u32>(param);
        else if (pname == 0x2802u) t->wrap_s = as<u32>(param);
        else if (pname == 0x2803u) t->wrap_t = as<u32>(param);
    }
}
void vgl_TexImage2D(u32, i32, i32 ifmt, i32 w, i32 h, i32, u32 format, u32, const void* pixels) {
    auto* s = vcur(); if (!s || !s->pages || !s->v3d || w <= 0 || h <= 0) return;
    const u32 tid = s->bound_tex[s->cur_tex_unit];
    auto* t = s->textures.get(tid); if (!t) return;
    s->unmap_texture(*t);
    t->width = as<u32>(w); t->height = as<u32>(h); t->internal_fmt = as<u32>(ifmt);
    t->bytes_per_px = v3d_tex_bpp(t->internal_fmt);
    t->uif_tiled = (w >= 64 && h >= 64);
    const usize total_bytes = as<usize>(t->width) * as<usize>(t->height) * as<usize>(t->bytes_per_px);
    const usize pages_n = (total_bytes + kPageSize - 1u) / kPageSize;
    auto dr = DmaBuffer::alloc(*s->pages, pages_n, 1u);
    if (dr.is_err()) return;
    const u32 va = kV3dVaTexBase + (tid & 0x1Fu) * kV3dVaTexStride;
    if (s->v3d->mmu().map_pages(va, dr.value().phys(), pages_n, true).is_err()) return;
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
void vgl_TexSubImage2D(u32, i32, i32 xo, i32 yo, i32 w, i32 h, u32 format, u32, const void* pixels) {
    auto* s = vcur(); if (!s || !pixels || xo < 0 || yo < 0 || w <= 0 || h <= 0) return;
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
void vgl_DeleteTextures(i32 n, const u32* t) {
    auto* s = vcur(); if (!s || !t || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (auto* tx = s->textures.get(t[i])) s->unmap_texture(*tx);
        s->textures.remove(t[i]);
    }
}
void vgl_GenFramebuffers(i32 n, u32* f) { auto* s = vcur(); if (!s || !f || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->fbos.put(id, V3dFboObj{}); f[i] = id; } }
void vgl_DeleteFramebuffers(i32 n, const u32* f) { auto* s = vcur(); if (!s || !f || n <= 0) return; for (i32 i = 0; i < n; ++i) s->fbos.remove(f[i]); }
void vgl_BindFramebuffer(u32 target, u32 f) {
    auto* s = vcur(); if (!s) return;
    if (target == kGlReadFramebuffer) s->cur_read_fbo = f;
    else if (target == kGlDrawFramebuffer) s->cur_draw_fbo = f;
    else { s->cur_read_fbo = f; s->cur_draw_fbo = f; }
}
void vgl_FramebufferTexture2D(u32, u32 attach, u32, u32 tex, i32) {
    auto* s = vcur(); if (!s) return;
    if (auto* f = s->fbos.get(s->cur_draw_fbo)) { if (attach == kGlColorAttachment0) f->color_tex = tex; }
}
u32 vgl_CheckFramebufferStatus(u32) {
    auto* s = vcur(); if (!s) return kGlFramebufferIncompleteAttachment;
    if (s->cur_draw_fbo == 0u) return kGlFramebufferComplete;
    auto* f = s->fbos.get(s->cur_draw_fbo);
    if (!f) return kGlFramebufferIncompleteAttachment;
    auto* t = s->textures.get(f->color_tex);
    return (t && t->dma.is_valid()) ? kGlFramebufferComplete : kGlFramebufferIncompleteAttachment;
}
void vgl_BlitFramebuffer(i32 sx0, i32 sy0, i32 sx1, i32 sy1, i32, i32, i32, i32, u32, u32) {
    auto* s = vcur(); if (!s || sx1 <= sx0 || sy1 <= sy0) return;
    u32 sw = 0u, sh = 0u, sp = 0u, dw = 0u, dh = 0u, dp = 0u, sva = 0u, dva = 0u;
    MutByteRef src = s->target_color_bytes(s->cur_read_fbo, sw, sh, sp, sva);
    MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, dw, dh, dp, dva);
    if (!src.empty() && !dst.empty()) {
        copy_dirty_rect_bgra32(dst, ByteRef(src.data(), src.size()), (sw < dw) ? sw : dw, (sh < dh) ? sh : dh, (sp < dp) ? sp : dp, as<u32>(sx0), as<u32>(sy0), as<u32>(sx1 - sx0), as<u32>(sy1 - sy0));
    }
}
void vgl_GenRenderbuffers(i32 n, u32* r) { auto* s = vcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->rbos.put(id, V3dRboObj{}); r[i] = id; } }
void vgl_DeleteRenderbuffers(i32 n, const u32* r) { auto* s = vcur(); if (!s || !r || n <= 0) return; for (i32 i = 0; i < n; ++i) s->rbos.remove(r[i]); }
void vgl_BindRenderbuffer(u32, u32 r) { if (auto* s = vcur()) s->cur_rbo = r; }
void vgl_RenderbufferStorage(u32, u32 ifmt, i32 w, i32 h) { auto* s = vcur(); if (!s || w <= 0 || h <= 0) return; if (auto* r = s->rbos.get(s->cur_rbo)) { r->internal_fmt = ifmt; r->width = as<u32>(w); r->height = as<u32>(h); } }
void vgl_FramebufferRenderbuffer(u32, u32 attach, u32, u32 r) { auto* s = vcur(); if (!s) return; if (auto* f = s->fbos.get(s->cur_draw_fbo)) { if (attach == kGlDepthStencilAttachment) f->ds_rbo = r; } }

} // namespace

V3dGlEs3Context::~V3dGlEs3Context() noexcept { shutdown(); }

Error V3dGlEs3Context::init(PageBitmapAllocator& pages, V3dDevice& v3d, RpiHvsDisplayDevice* display) noexcept {
    shutdown();
    if (!v3d.is_initialized()) return Error{ErrorCode::NotSupported, 0};
    auto impl = make_unique<Impl>();
    if (!impl) return Error{ErrorCode::OutOfRange, 0};
    impl->pages = &pages;
    impl->v3d = &v3d;
    impl->display = display;
    if (display && display->is_initialized()) {
        impl->width = display->display_width();
        impl->height = display->display_height();
    }
    auto bcl = DmaBuffer::alloc(pages, 1u, 1u);
    auto rcl = DmaBuffer::alloc(pages, 1u, 1u);
    auto sh = DmaBuffer::alloc(pages, 1u, 1u);
    auto un = DmaBuffer::alloc(pages, 1u, 1u);
    auto tl = DmaBuffer::alloc(pages, 2u, 1u);
    auto vb = DmaBuffer::alloc(pages, kV3dVboPages, 1u);
    if (bcl.is_err() || rcl.is_err() || sh.is_err() || un.is_err() || tl.is_err() || vb.is_err()) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    impl->bcl_dma = keel::move(bcl.value());
    impl->rcl_dma = keel::move(rcl.value());
    impl->shader_dma = keel::move(sh.value());
    impl->unif_dma = keel::move(un.value());
    impl->tile_dma = keel::move(tl.value());
    impl->vbo_dma = keel::move(vb.value());

    V3dMmu& mmu = v3d.mmu();
    if (mmu.map_pages(kV3dVaBcl, impl->bcl_dma.phys(), 1u, false).is_err() ||
        mmu.map_pages(kV3dVaRcl, impl->rcl_dma.phys(), 1u, false).is_err() ||
        mmu.map_pages(kV3dVaShader, impl->shader_dma.phys(), 1u, false).is_err() ||
        mmu.map_pages(kV3dVaUnif, impl->unif_dma.phys(), 1u, false).is_err() ||
        mmu.map_pages(kV3dVaTile, impl->tile_dma.phys(), 2u, true).is_err() ||
        mmu.map_pages(kV3dVaVbo, impl->vbo_dma.phys(), kV3dVboPages, false).is_err()) {
        return Error{ErrorCode::IoError, 0};
    }

    if (display && display->is_initialized()) {
        for (u32 i = 0u; i < display->scanout_count() && i < RpiHvsDisplayDevice::kMaxScanouts; ++i) {
            const u32 va = kV3dVaScanoutBase + i * kV3dVaScanoutStride;
            const MutByteRef sb = display->scanout_bytes(i);
            const usize sp = (sb.size() + kPageSize - 1u) / kPageSize;
            if (sp > 0u && mmu.map_pages(va, display->scanout_phys(i), sp, true).is_ok()) {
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

void V3dGlEs3Context::shutdown() noexcept {
    if (g_v3d_cur_ctx == this) { g_v3d_cur_ctx = nullptr; g_v3d_cur_impl = nullptr; }
    if (m_impl) {
        for (auto e : m_impl->textures) m_impl->unmap_texture(e.value);
        m_impl->textures.clear();
        if (m_impl->v3d && m_impl->v3d->mmu().is_initialized()) {
            auto& mmu = m_impl->v3d->mmu();
            for (u32 i = 0u; i < m_impl->mapped_scanout_count; ++i) {
                mmu.unmap_pages(m_impl->scanout_va[i], m_impl->scanout_pages[i]);
            }
            mmu.unmap_pages(kV3dVaVbo, kV3dVboPages);
            mmu.unmap_pages(kV3dVaBcl, 1u);
            mmu.unmap_pages(kV3dVaRcl, 1u);
            mmu.unmap_pages(kV3dVaShader, 1u);
            mmu.unmap_pages(kV3dVaUnif, 1u);
            mmu.unmap_pages(kV3dVaTile, 2u);
        }
        m_impl->vbo_dma.reset();
        m_impl->tile_dma.reset();
        m_impl->unif_dma.reset();
        m_impl->shader_dma.reset();
        m_impl->rcl_dma.reset();
        m_impl->bcl_dma.reset();
        m_impl.reset();
    }
    m_initialized = false;
}

void V3dGlEs3Context::make_current() noexcept { g_v3d_cur_ctx = this; g_v3d_cur_impl = m_impl.get(); }
V3dGlEs3Context* V3dGlEs3Context::current() noexcept { return g_v3d_cur_ctx; }
void V3dGlEs3Context::gles_flush() noexcept {}
void V3dGlEs3Context::gles_swap_buffers() noexcept {
    if (m_impl && m_impl->display && m_impl->display->is_initialized()) {
        keel::discard(m_impl->display->flip_scanout(m_impl->display->back_scanout_index(), m_vsync));
    }
}
Error V3dGlEs3Context::resize_default_framebuffer(u32, u32 new_w, u32 new_h) noexcept {
    if (!m_impl || new_w == 0u || new_h == 0u) return Error{ErrorCode::InvalidArgument, 0};
    m_impl->width = new_w; m_impl->height = new_h;
    return Error::ok();
}
usize V3dGlEs3Context::last_bcl_bytes() const noexcept { return m_impl ? m_impl->last_bcl.size() : 0u; }
usize V3dGlEs3Context::last_rcl_bytes() const noexcept { return m_impl ? m_impl->last_rcl.size() : 0u; }
u32 V3dGlEs3Context::draw_submit_count() const noexcept { return m_impl ? m_impl->draw_submits : 0u; }

void* V3dGlEs3Context::get_proc_address(const char* name) noexcept {
    if (!name) return nullptr;
    struct Entry { const char* name; void* fn; };
    static const Entry kTable[] = {
        {"glGetString", reinterpret_cast<void*>(&vgl_GetString)},
        {"glGetError", reinterpret_cast<void*>(&vgl_GetError)},
        {"glGetIntegerv", reinterpret_cast<void*>(&vgl_GetIntegerv)},
        {"glGetFramebufferAttachmentParameteriv", reinterpret_cast<void*>(&vgl_GetFramebufferAttachmentParameteriv)},
        {"glViewport", reinterpret_cast<void*>(&vgl_Viewport)},
        {"glScissor", reinterpret_cast<void*>(&vgl_Scissor)},
        {"glEnable", reinterpret_cast<void*>(&vgl_Enable)},
        {"glDisable", reinterpret_cast<void*>(&vgl_Disable)},
        {"glClearColor", reinterpret_cast<void*>(&vgl_ClearColor)},
        {"glClearDepthf", reinterpret_cast<void*>(&vgl_ClearDepthf)},
        {"glClearDepth", reinterpret_cast<void*>(&vgl_ClearDepth)},
        {"glClearStencil", reinterpret_cast<void*>(&vgl_ClearStencil)},
        {"glClear", reinterpret_cast<void*>(&vgl_Clear)},
        {"glDepthFunc", reinterpret_cast<void*>(&vgl_DepthFunc)},
        {"glDepthMask", reinterpret_cast<void*>(&vgl_DepthMask)},
        {"glColorMask", reinterpret_cast<void*>(&vgl_ColorMask)},
        {"glStencilFunc", reinterpret_cast<void*>(&vgl_StencilFunc)},
        {"glStencilOp", reinterpret_cast<void*>(&vgl_StencilOp)},
        {"glStencilOpSeparate", reinterpret_cast<void*>(&vgl_StencilOpSeparate)},
        {"glStencilMask", reinterpret_cast<void*>(&vgl_StencilMask)},
        {"glBlendFuncSeparate", reinterpret_cast<void*>(&vgl_BlendFuncSeparate)},
        {"glBlendColor", reinterpret_cast<void*>(&vgl_BlendColor)},
        {"glBlendEquation", reinterpret_cast<void*>(&vgl_BlendEquation)},
        {"glPixelStorei", reinterpret_cast<void*>(&vgl_PixelStorei)},
        {"glCreateShader", reinterpret_cast<void*>(&vgl_CreateShader)},
        {"glShaderSource", reinterpret_cast<void*>(&vgl_ShaderSource)},
        {"glCompileShader", reinterpret_cast<void*>(&vgl_CompileShader)},
        {"glGetShaderiv", reinterpret_cast<void*>(&vgl_GetShaderiv)},
        {"glGetShaderInfoLog", reinterpret_cast<void*>(&vgl_GetShaderInfoLog)},
        {"glDeleteShader", reinterpret_cast<void*>(&vgl_DeleteShader)},
        {"glCreateProgram", reinterpret_cast<void*>(&vgl_CreateProgram)},
        {"glAttachShader", reinterpret_cast<void*>(&vgl_AttachShader)},
        {"glLinkProgram", reinterpret_cast<void*>(&vgl_LinkProgram)},
        {"glGetProgramiv", reinterpret_cast<void*>(&vgl_GetProgramiv)},
        {"glGetProgramInfoLog", reinterpret_cast<void*>(&vgl_GetProgramInfoLog)},
        {"glUseProgram", reinterpret_cast<void*>(&vgl_UseProgram)},
        {"glDeleteProgram", reinterpret_cast<void*>(&vgl_DeleteProgram)},
        {"glGetUniformLocation", reinterpret_cast<void*>(&vgl_GetUniformLocation)},
        {"glUniform1i", reinterpret_cast<void*>(&vgl_Uniform1i)},
        {"glUniform1f", reinterpret_cast<void*>(&vgl_Uniform1f)},
        {"glUniform2f", reinterpret_cast<void*>(&vgl_Uniform2f)},
        {"glUniform3f", reinterpret_cast<void*>(&vgl_Uniform3f)},
        {"glUniform4f", reinterpret_cast<void*>(&vgl_Uniform4f)},
        {"glUniform4fv", reinterpret_cast<void*>(&vgl_Uniform4fv)},
        {"glGenVertexArrays", reinterpret_cast<void*>(&vgl_GenVertexArrays)},
        {"glBindVertexArray", reinterpret_cast<void*>(&vgl_BindVertexArray)},
        {"glDeleteVertexArrays", reinterpret_cast<void*>(&vgl_DeleteVertexArrays)},
        {"glGenBuffers", reinterpret_cast<void*>(&vgl_GenBuffers)},
        {"glBindBuffer", reinterpret_cast<void*>(&vgl_BindBuffer)},
        {"glBufferData", reinterpret_cast<void*>(&vgl_BufferData)},
        {"glBufferSubData", reinterpret_cast<void*>(&vgl_BufferSubData)},
        {"glDeleteBuffers", reinterpret_cast<void*>(&vgl_DeleteBuffers)},
        {"glEnableVertexAttribArray", reinterpret_cast<void*>(&vgl_EnableVertexAttribArray)},
        {"glVertexAttribPointer", reinterpret_cast<void*>(&vgl_VertexAttribPointer)},
        {"glVertexAttribDivisor", reinterpret_cast<void*>(&vgl_VertexAttribDivisor)},
        {"glDrawArrays", reinterpret_cast<void*>(&vgl_DrawArrays)},
        {"glDrawArraysInstanced", reinterpret_cast<void*>(&vgl_DrawArraysInstanced)},
        {"glDrawElements", reinterpret_cast<void*>(&vgl_DrawElements)},
        {"glGenTextures", reinterpret_cast<void*>(&vgl_GenTextures)},
        {"glBindTexture", reinterpret_cast<void*>(&vgl_BindTexture)},
        {"glActiveTexture", reinterpret_cast<void*>(&vgl_ActiveTexture)},
        {"glTexParameteri", reinterpret_cast<void*>(&vgl_TexParameteri)},
        {"glTexImage2D", reinterpret_cast<void*>(&vgl_TexImage2D)},
        {"glTexSubImage2D", reinterpret_cast<void*>(&vgl_TexSubImage2D)},
        {"glDeleteTextures", reinterpret_cast<void*>(&vgl_DeleteTextures)},
        {"glGenFramebuffers", reinterpret_cast<void*>(&vgl_GenFramebuffers)},
        {"glDeleteFramebuffers", reinterpret_cast<void*>(&vgl_DeleteFramebuffers)},
        {"glBindFramebuffer", reinterpret_cast<void*>(&vgl_BindFramebuffer)},
        {"glFramebufferTexture2D", reinterpret_cast<void*>(&vgl_FramebufferTexture2D)},
        {"glCheckFramebufferStatus", reinterpret_cast<void*>(&vgl_CheckFramebufferStatus)},
        {"glBlitFramebuffer", reinterpret_cast<void*>(&vgl_BlitFramebuffer)},
        {"glGenRenderbuffers", reinterpret_cast<void*>(&vgl_GenRenderbuffers)},
        {"glDeleteRenderbuffers", reinterpret_cast<void*>(&vgl_DeleteRenderbuffers)},
        {"glBindRenderbuffer", reinterpret_cast<void*>(&vgl_BindRenderbuffer)},
        {"glRenderbufferStorage", reinterpret_cast<void*>(&vgl_RenderbufferStorage)},
        {"glFramebufferRenderbuffer", reinterpret_cast<void*>(&vgl_FramebufferRenderbuffer)},
    };
    for (const auto& e : kTable) {
        if (v3d_cstr_eq(name, e.name)) return e.fn;
    }
    return nullptr;
}

} // namespace keel::bare
