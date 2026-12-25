#include "keel/bare/intel_gpu.h"
#include "keel/hash_map.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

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

constexpr u64 kGpuVaSurfaceHeap = 0x000010000000ULL;
constexpr u64 kGpuVaDynamicHeap = 0x000010100000ULL;
constexpr u64 kGpuVaInstHeap = 0x000010200000ULL;
constexpr u64 kGpuVaBatchBuf = 0x000010300000ULL;
constexpr u64 kGpuVaFencePage = 0x000010400000ULL;
constexpr u64 kGpuVaVboArena = 0x000010500000ULL;
constexpr u64 kGpuVaScanoutBase = 0x000012000000ULL;
constexpr u64 kGpuVaScanoutStride = 0x000002000000ULL;
constexpr u64 kGpuVaTexBase = 0x000020000000ULL;
constexpr u64 kGpuVaTexStride = 0x000001000000ULL;

constexpr usize kHeapPages = 4u;
constexpr usize kBatchPages = 4u;
constexpr usize kVboArenaPages = 8u; // 32 KiB streaming VBO/IBO ring

[[nodiscard]] bool intel_cstr_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == *b;
}

[[nodiscard]] u32 pack_bgra8(const f32 c[4]) noexcept {
    auto ch = [](f32 v) noexcept -> u32 {
        const f32 cl = (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
        return as<u32>(cl * 255.0f + 0.5f) & 0xFFu;
    };
    return ch(c[2]) | (ch(c[1]) << 8u) | (ch(c[0]) << 16u) | (ch(c[3]) << 24u);
}

[[nodiscard]] u32 isl_vertex_fmt(i32 size, u32 type, u8 normalized) noexcept {
    if (type == kGlUnsignedByte && size == 4) {
        return (normalized != 0u) ? 0x0C7u : 0x0CBu; // R8G8B8A8_UNORM / UINT
    }
    if (type == kGlFloat) {
        if (size == 1) return 0x0C2u; // R32_FLOAT
        if (size == 2) return 0x085u; // R32G32_FLOAT
        if (size == 3) return 0x041u; // R32G32B32_FLOAT
    }
    return 0x004u; // R32G32B32A32_FLOAT
}

[[nodiscard]] u32 tex_bpp_from_fmt(u32 internal_fmt) noexcept {
    if (internal_fmt == kGlR8) return 1u;
    if (internal_fmt == kGlRg8) return 2u;
    if (internal_fmt == kGlRgba16f) return 8u;
    if (internal_fmt == kGlRgba32f) return 16u;
    return 4u; // GL_RGB8 expands to RGBA8
}

[[nodiscard]] u32 isl_tex_fmt(u32 internal_fmt) noexcept {
    if (internal_fmt == kGlR8) return 0x140u;      // R8_UNORM
    if (internal_fmt == kGlRg8) return 0x10Au;     // R8G8_UNORM
    if (internal_fmt == kGlR32f) return 0x0C2u;    // R32_FLOAT
    if (internal_fmt == kGlRgba16f) return 0x046u; // R16G16B16A16_FLOAT
    if (internal_fmt == kGlRgba32f) return 0x004u; // R32G32B32A32_FLOAT
    return 0x0C7u;                                 // R8G8B8A8_UNORM
}

struct IntelShaderObj {
    GpuShaderStage stage = GpuShaderStage::Vertex;
    String source{};
    GpuIrModule ir{};
    IntelEuKernel kernel{};
    bool compiled = false;
};

struct IntelUniformEntry {
    i32 vs_slot = -1;
    i32 fs_slot = -1;
};

struct IntelProgramObj {
    u32 vs_id = 0u;
    u32 fs_id = 0u;
    bool linked = false;
    IntelEuKernel vs_kernel{};
    IntelEuKernel fs_kernel{};
    HashMap<String, i32> uniform_locs{};
    Array<IntelUniformEntry> uniform_map{};
    StaticArray<f32, 64 * 4> vs_consts{};
    StaticArray<f32, 64 * 4> fs_consts{};
};

struct IntelBufferObj {
    Array<u8> data{};
};

struct IntelTextureObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x8058u;
    u32 bytes_per_px = 4u;
    u32 min_filter = 0x2601u;
    u32 mag_filter = 0x2601u;
    u32 wrap_s = kGlClampToEdge;
    u32 wrap_t = kGlClampToEdge;
    u64 gpu_va = 0u;
    DmaBuffer dma{};
};

struct IntelRenderbufferObj {
    u32 width = 0u;
    u32 height = 0u;
    u32 internal_fmt = 0x88F0u; // GL_DEPTH24_STENCIL8
};

struct IntelFboObj {
    u32 color_tex = 0u;
    u32 ds_rbo = 0u;
};

struct IntelAttribState {
    bool enabled = false;
    i32 size = 4;
    u32 type = kGlFloat;
    u8 normalized = 0u;
    i32 stride = 16;
    usize offset = 0u;
    u32 buffer_id = 0u;
    u32 divisor = 0u;
};

struct IntelVaoObj {
    u32 element_buffer = 0u;
    IntelAttribState attribs[8]{};
};

} // namespace

struct IntelGlEs3Context::Impl {
    PageBitmapAllocator* pages = nullptr;
    IntelGpuDevice* gpu = nullptr;

    DmaBuffer surface_heap{};
    DmaBuffer dynamic_heap{};
    DmaBuffer inst_heap{};
    DmaBuffer batch_dma{};
    DmaBuffer fence_dma{};
    DmaBuffer vbo_arena{};
    u64 scanout_va[IntelGpuDevice::kMaxScanouts]{};
    usize scanout_pages[IntelGpuDevice::kMaxScanouts]{};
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
    u32 unpack_align = 4u;
    i32 vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 800;
    i32 sc_x = 0, sc_y = 0, sc_w = 1280, sc_h = 800;
    bool blend_en = false;
    u32 blend_src_rgb = 1u, blend_dst_rgb = 0u, blend_src_a = 1u, blend_dst_a = 0u;
    u32 blend_eq = 0x8006u;
    f32 blend_color[4]{0.0f, 0.0f, 0.0f, 0.0f};
    bool scissor_en = false;
    bool depth_en = false;
    bool depth_mask = true;
    u32 depth_func = 0x0203u;
    bool stencil_en = false;
    u32 stencil_func = 0x0207u;
    i32 stencil_ref = 0;
    u32 stencil_mask = 0xFFu;
    u32 stencil_wmask = 0xFFu;
    u32 stencil_sfail = 0x1E00u, stencil_dpfail = 0x1E00u, stencil_dppass = 0x1E00u;
    u8 color_mask[4]{1u, 1u, 1u, 1u};
    f32 clear_color[4]{0.0f, 0.0f, 0.0f, 1.0f};
    f64 clear_depth = 1.0;
    i32 clear_stencil = 0;

    u32 draw_submits = 0u;
    u64 fence_seq = 1u;
    Array<u32> last_batch{};

    HashMap<u32, IntelShaderObj> shaders{};
    HashMap<u32, IntelProgramObj> programs{};
    HashMap<u32, IntelBufferObj> buffers{};
    HashMap<u32, IntelTextureObj> textures{};
    HashMap<u32, IntelRenderbufferObj> rbos{};
    HashMap<u32, IntelFboObj> fbos{};
    HashMap<u32, IntelVaoObj> vaos{};

    u32 alloc_id() noexcept { return next_id++; }

    void unmap_texture(IntelTextureObj& t) noexcept {
        if (t.gpu_va != 0u && gpu && gpu->ppgtt().is_initialized()) {
            gpu->ppgtt().unmap_pages(t.gpu_va, t.dma.page_count());
        }
        t.gpu_va = 0u;
        t.dma.reset();
    }

    MutByteRef target_color_bytes(u32 fbo_id, u32& out_w, u32& out_h, u32& out_pitch, u64& out_gpu_va) noexcept {
        if (fbo_id != 0u) {
            if (auto* f = fbos.get(fbo_id)) {
                if (auto* t = textures.get(f->color_tex)) {
                    if (t->dma.is_valid()) {
                        out_w = t->width;
                        out_h = t->height;
                        out_pitch = t->width * t->bytes_per_px;
                        out_gpu_va = t->gpu_va;
                        return t->dma.bytes();
                    }
                }
            }
            out_w = 0u; out_h = 0u; out_pitch = 0u; out_gpu_va = 0u;
            return {};
        }
        const u32 back = gpu->back_scanout_index();
        out_w = gpu->display_width();
        out_h = gpu->display_height();
        out_pitch = gpu->display_fb_info().pitch_bytes;
        out_gpu_va = (back < mapped_scanout_count) ? scanout_va[back] : 0u;
        return gpu->scanout_bytes(back);
    }

    void write_uniform_f4(i32 loc, f32 x, f32 y, f32 z, f32 w) noexcept {
        auto* p = programs.get(cur_program);
        if (!p || loc <= 0) return;
        const usize idx = as<usize>(loc - 1);
        if (idx >= p->uniform_map.size()) return;
        const auto& u = p->uniform_map[idx];
        if (u.vs_slot >= 0 && as<usize>(u.vs_slot) < 64u) {
            const usize base = as<usize>(u.vs_slot) * 4u;
            p->vs_consts[base + 0u] = x; p->vs_consts[base + 1u] = y;
            p->vs_consts[base + 2u] = z; p->vs_consts[base + 3u] = w;
        }
        if (u.fs_slot >= 0 && as<usize>(u.fs_slot) < 64u) {
            const usize base = as<usize>(u.fs_slot) * 4u;
            p->fs_consts[base + 0u] = x; p->fs_consts[base + 1u] = y;
            p->fs_consts[base + 2u] = z; p->fs_consts[base + 3u] = w;
        }
    }

    void emit_and_submit_draw(u32 prim_mode, u32 first, u32 count, u32 instances, bool indexed, u32 index_type, usize index_off) noexcept {
        if (!gpu || !gpu->has_3d_engine()) return;
        IntelProgramObj* prog = programs.get(cur_program);
        IntelVaoObj* vao = vaos.get(cur_vao);
        if (!prog || !prog->linked || !vao || count == 0u) return;

        // 1. Upload VS & PS EU kernels into instruction heap
        const usize vs_off = 0u;
        const usize vs_len = prog->vs_kernel.code.size();
        const usize ps_off = (vs_len + 63u) & ~usize{63};
        const usize ps_len = prog->fs_kernel.code.size();
        if (ps_off + ps_len <= inst_heap.size_bytes()) {
            if (vs_len > 0u) mem_copy(inst_heap.virt() + vs_off, prog->vs_kernel.code.data(), vs_len);
            if (ps_len > 0u) mem_copy(inst_heap.virt() + ps_off, prog->fs_kernel.code.data(), ps_len);
        }

        // 2. Write 64B RENDER_SURFACE_STATE for RT0 (PPGTT GPU VA!) + active texture units (BTI 1..8)
        u32 rt_w = 0u, rt_h = 0u, rt_pitch = 0u;
        u64 rt_va = 0u;
        keel::discard(target_color_bytes(cur_draw_fbo, rt_w, rt_h, rt_pitch, rt_va));
        if (rt_w == 0u) rt_w = gpu->display_width();
        if (rt_h == 0u) rt_h = gpu->display_height();
        if (rt_pitch == 0u) rt_pitch = rt_w * 4u;

        auto write_rss = [&](usize slot_idx, u64 gpu_va, u32 w, u32 h, u32 pitch, u32 fmt) {
            if ((slot_idx + 1u) * 64u > surface_heap.size_bytes()) return;
            u32* rss = reinterpret_cast<u32*>(surface_heap.virt() + slot_idx * 64u);
            mem_zero(rss, 64u);
            rss[0] = (1u << 29u) | (fmt << 18u); // SURFTYPE_2D | format
            rss[2] = ((w > 0u ? (w - 1u) : 0u) & 0x3FFFu) | (((h > 0u ? (h - 1u) : 0u) & 0x3FFFu) << 16u);
            rss[3] = (pitch > 0u) ? (pitch - 1u) : 0u;
            rss[8] = as<u32>(gpu_va & 0xFFFFFFFFULL);
            rss[9] = as<u32>(gpu_va >> 32);
        };
        write_rss(0u, rt_va, rt_w, rt_h, rt_pitch, 0x0C7u);
        for (u32 u = 0u; u < 8u; ++u) {
            if (auto* t = textures.get(bound_tex[u])) {
                if (t->gpu_va != 0u && t->width > 0u && t->height > 0u) {
                    write_rss(1u + u, t->gpu_va, t->width, t->height, t->width * t->bytes_per_px, isl_tex_fmt(t->internal_fmt));
                }
            }
        }
        // Binding Table at offset 1024 inside surface_heap
        const usize bt_off = 1024u;
        if (bt_off + 9u * 4u <= surface_heap.size_bytes()) {
            u32* bt = reinterpret_cast<u32*>(surface_heap.virt() + bt_off);
            for (u32 i = 0u; i < 9u; ++i) bt[i] = i * 64u;
        }

        // 3. Write dynamic heap: BLEND_STATE(0), CC_STATE(64), SAMPLER_STATE(128..256),
        //    SCISSOR(256), VIEWPORT(320), VS_CONST(512), PS_CONST(1536)
        u8* dyn = dynamic_heap.virt();
        mem_zero(dyn, 2560u);
        {
            u32* bs = reinterpret_cast<u32*>(dyn + 0u);
            bs[1] = (blend_en ? (1u << 31u) : 0u) | ((blend_src_rgb & 0x1Fu) << 24u) | ((blend_dst_rgb & 0x1Fu) << 19u);
            u32* cc = reinterpret_cast<u32*>(dyn + 64u);
            cc[0] = as<u32>(stencil_ref & 0xFF);
            mem_copy(cc + 1u, blend_color, 16u);
            for (u32 u = 0u; u < 8u; ++u) {
                u32* ss = reinterpret_cast<u32*>(dyn + 128u + u * 16u);
                if (auto* t = textures.get(bound_tex[u])) {
                    const u32 min_f = (t->min_filter == kGlNearest) ? 0u : 1u;
                    const u32 mag_f = (t->mag_filter == kGlNearest) ? 0u : 1u;
                    const u32 ws = (t->wrap_s == kGlClampToEdge) ? 1u : 0u;
                    const u32 wt = (t->wrap_t == kGlClampToEdge) ? 1u : 0u;
                    ss[0] = (min_f << 17u) | (mag_f << 14u);
                    ss[3] = (ws << 6u) | (wt << 3u);
                }
            }
            u32* sc = reinterpret_cast<u32*>(dyn + 256u);
            sc[0] = as<u32>(sc_x & 0xFFFF) | (as<u32>(sc_y & 0xFFFF) << 16u);
            sc[1] = as<u32>((sc_x + sc_w) & 0xFFFF) | (as<u32>((sc_y + sc_h) & 0xFFFF) << 16u);
            f32* vp = reinterpret_cast<f32*>(dyn + 320u);
            vp[0] = as<f32>(vp_w) * 0.5f;
            vp[1] = as<f32>(vp_h) * -0.5f;
            vp[3] = as<f32>(vp_x) + as<f32>(vp_w) * 0.5f;
            vp[4] = as<f32>(vp_y) + as<f32>(vp_h) * 0.5f;
            mem_copy(dyn + 512u, prog->vs_consts.data(), 1024u);
            mem_copy(dyn + 1536u, prog->fs_consts.data(), 1024u);
        }

        Intel3dBatchState st{};
        st.surface_state_base = kGpuVaSurfaceHeap;
        st.dynamic_state_base = kGpuVaDynamicHeap;
        st.instruction_base = kGpuVaInstHeap;
        st.binding_table_offset = as<u32>(bt_off);
        st.sampler_state_offset = 128u;
        st.blend_state_offset = 0u;
        st.cc_state_offset = 64u;
        st.vs_const_va = kGpuVaDynamicHeap + 512u;
        st.vs_const_len = 32u;
        st.ps_const_va = kGpuVaDynamicHeap + 1536u;
        st.ps_const_len = 32u;
        st.vs_kernel_offset = as<u64>(vs_off);
        st.ps_kernel_offset = as<u64>(ps_off);
        st.vs_grf_count = (prog->vs_kernel.grf_used + 7u) / 8u;
        st.ps_grf_count = (prog->fs_kernel.grf_used + 7u) / 8u;
        st.ps_simd_width = prog->fs_kernel.simd_width;
        st.prim_topology = (prim_mode == 4u) ? 4u : prim_mode;
        st.vertex_count = count;
        st.start_vertex = first;
        st.instance_count = (instances > 0u) ? instances : 1u;
        st.depth_test = depth_en;
        st.depth_write = depth_mask;
        st.depth_func = depth_func & 0x7u;
        st.stencil_test = stencil_en;
        st.stencil_func = stencil_func & 0x7u;
        st.stencil_ref = as<u32>(stencil_ref & 0xFF);
        st.stencil_read_mask = stencil_mask & 0xFFu;
        st.stencil_write_mask = stencil_wmask & 0xFFu;
        st.blend_enable = blend_en;
        st.ps_uses_kill = prog->fs_kernel.uses_kill;
        st.fence_gpu_va = kGpuVaFencePage;
        st.fence_value = fence_seq++;

        // 4. Stream VAO vertex buffers & IBO into mapped vbo_arena
        usize vbo_cursor = 0u;
        auto stream_buf = [&](u32 bid, u64& out_va, u32& out_sz) -> bool {
            auto* b = buffers.get(bid);
            if (!b || b->data.empty()) return false;
            const usize aligned = (vbo_cursor + 63u) & ~usize{63};
            if (aligned + b->data.size() > vbo_arena.size_bytes()) return false;
            mem_copy(vbo_arena.virt() + aligned, b->data.data(), b->data.size());
            out_va = kGpuVaVboArena + as<u64>(aligned);
            out_sz = as<u32>(b->data.size());
            vbo_cursor = aligned + b->data.size();
            return true;
        };

        u32 vb_cnt = 0u;
        for (u32 i = 0u; i < 8u; ++i) {
            if (!vao->attribs[i].enabled) continue;
            u64 bva = kGpuVaVboArena;
            u32 bsz = 0u;
            keel::discard(stream_buf(vao->attribs[i].buffer_id, bva, bsz));
            st.vertex_elem_buf[st.vertex_elem_count] = vb_cnt;
            st.vertex_elem_fmt[st.vertex_elem_count] = isl_vertex_fmt(vao->attribs[i].size, vao->attribs[i].type, vao->attribs[i].normalized);
            st.vertex_elem_off[st.vertex_elem_count] = as<u32>(vao->attribs[i].offset);
            st.vertex_elem_div[st.vertex_elem_count] = vao->attribs[i].divisor;
            st.vertex_buffer_va[vb_cnt] = bva;
            st.vertex_buffer_size[vb_cnt] = bsz;
            st.vertex_buffer_stride[vb_cnt] = as<u32>(vao->attribs[i].stride);
            ++st.vertex_elem_count;
            ++vb_cnt;
        }
        st.vertex_buffer_count = vb_cnt;

        if (indexed && vao->element_buffer != 0u) {
            u64 iba = 0u;
            u32 isz = 0u;
            if (stream_buf(vao->element_buffer, iba, isz) && index_off < as<usize>(isz)) {
                st.has_index_buffer = true;
                st.index_buffer_va = iba + as<u64>(index_off);
                st.index_buffer_size = isz - as<u32>(index_off);
                st.index_format = (index_type == kGlUnsignedShort) ? 1u : 2u;
            }
        }

        last_batch.clear();
        build_intel_3d_batch(last_batch, gpu->gen(), st);
        const usize batch_bytes = last_batch.size() * sizeof(u32);
        if (batch_bytes <= batch_dma.size_bytes()) {
            mem_copy(batch_dma.virt(), last_batch.data(), batch_bytes);
            if (gpu->submit_batch_buffer(kGpuVaBatchBuf, as<u32>(batch_bytes), false).is_ok()) {
                ++draw_submits;
            }
        }
    }
};

namespace {

constinit IntelGlEs3Context* g_intel_cur_ctx = nullptr;
constinit IntelGlEs3Context::Impl* g_intel_cur_impl = nullptr;
inline IntelGlEs3Context::Impl* icur() noexcept { return g_intel_cur_impl; }

const u8* igl_GetString(u32 name) {
    if (name == kGlVersion) return reinterpret_cast<const u8*>("OpenGL ES 3.0 KeelBare-IntelEU");
    if (name == kGlRenderer) return reinterpret_cast<const u8*>("Intel Integrated Graphics (Gen9-Gen12 Xe)");
    if (name == kGlVendor) return reinterpret_cast<const u8*>("KeelBare");
    return reinterpret_cast<const u8*>("");
}
u32 igl_GetError() { auto* s = icur(); if (!s) return 0u; const u32 e = s->last_err; s->last_err = 0u; return e; }
void igl_GetIntegerv(u32 pname, i32* data) { if (data) *data = (pname == kGlStencilBits) ? 8 : 0; }
void igl_GetFramebufferAttachmentParameteriv(u32, u32, u32 pname, i32* params) { if (params) *params = (pname == 0x8217u) ? 8 : 0; }
void igl_Viewport(i32 x, i32 y, i32 w, i32 h) { if (auto* s = icur()) { s->vp_x = x; s->vp_y = y; s->vp_w = w; s->vp_h = h; } }
void igl_Scissor(i32 x, i32 y, i32 w, i32 h) { if (auto* s = icur()) { s->sc_x = x; s->sc_y = y; s->sc_w = w; s->sc_h = h; } }
void igl_Enable(u32 cap) {
    auto* s = icur(); if (!s) return;
    if (cap == kGlBlend) s->blend_en = true;
    else if (cap == kGlScissorTest) s->scissor_en = true;
    else if (cap == kGlDepthTest) s->depth_en = true;
    else if (cap == kGlStencilTest) s->stencil_en = true;
}
void igl_Disable(u32 cap) {
    auto* s = icur(); if (!s) return;
    if (cap == kGlBlend) s->blend_en = false;
    else if (cap == kGlScissorTest) s->scissor_en = false;
    else if (cap == kGlDepthTest) s->depth_en = false;
    else if (cap == kGlStencilTest) s->stencil_en = false;
}
void igl_ClearColor(f32 r, f32 g, f32 b, f32 a) { if (auto* s = icur()) { s->clear_color[0] = r; s->clear_color[1] = g; s->clear_color[2] = b; s->clear_color[3] = a; } }
void igl_ClearDepthf(f32 d) { if (auto* s = icur()) s->clear_depth = as<f64>(d); }
void igl_ClearDepth(f64 d) { if (auto* s = icur()) s->clear_depth = d; }
void igl_ClearStencil(i32 v) { if (auto* s = icur()) s->clear_stencil = v; }
void igl_Clear(u32 mask) {
    auto* s = icur();
    if (!s || !s->gpu || (mask & (kGlColorBit | kGlDepthBit | kGlStencilBit)) == 0u) return;
    if ((mask & kGlColorBit) != 0u) {
        u32 w = 0u, h = 0u, pitch = 0u;
        u64 va = 0u;
        MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, w, h, pitch, va);
        if (!dst.empty() && w > 0u && h > 0u && pitch >= w * 4u) {
            const u32 px = pack_bgra8(s->clear_color);
            for (u32 y = 0u; y < h; ++y) {
                u32* row = reinterpret_cast<u32*>(dst.data() + as<usize>(y) * as<usize>(pitch));
                for (u32 x = 0u; x < w; ++x) row[x] = px;
            }
        }
    }
}
void igl_DepthFunc(u32 fn) { if (auto* s = icur()) s->depth_func = fn; }
void igl_DepthMask(u8 f) { if (auto* s = icur()) s->depth_mask = (f != 0u); }
void igl_ColorMask(u8 r, u8 g, u8 b, u8 a) { if (auto* s = icur()) { s->color_mask[0] = r; s->color_mask[1] = g; s->color_mask[2] = b; s->color_mask[3] = a; } }
void igl_StencilFunc(u32 fn, i32 ref, u32 mask) { if (auto* s = icur()) { s->stencil_func = fn; s->stencil_ref = ref; s->stencil_mask = mask; } }
void igl_StencilOp(u32 sf, u32 df, u32 dp) { if (auto* s = icur()) { s->stencil_sfail = sf; s->stencil_dpfail = df; s->stencil_dppass = dp; } }
void igl_StencilOpSeparate(u32, u32 sf, u32 df, u32 dp) { igl_StencilOp(sf, df, dp); }
void igl_StencilMask(u32 mask) { if (auto* s = icur()) s->stencil_wmask = mask; }
void igl_BlendFuncSeparate(u32 sr, u32 dr, u32 sa, u32 da) { if (auto* s = icur()) { s->blend_src_rgb = sr; s->blend_dst_rgb = dr; s->blend_src_a = sa; s->blend_dst_a = da; } }
void igl_BlendColor(f32 r, f32 g, f32 b, f32 a) { if (auto* s = icur()) { s->blend_color[0] = r; s->blend_color[1] = g; s->blend_color[2] = b; s->blend_color[3] = a; } }
void igl_BlendEquation(u32 mode) { if (auto* s = icur()) s->blend_eq = mode; }
void igl_PixelStorei(u32 pname, i32 param) { if (auto* s = icur()) { if (pname == 0x0CF5u && param > 0) s->unpack_align = as<u32>(param); } }

u32 igl_CreateShader(u32 type) {
    auto* s = icur(); if (!s) return 0u;
    const u32 id = s->alloc_id();
    IntelShaderObj sh{};
    sh.stage = (type == kGlFragmentShader) ? GpuShaderStage::Fragment : GpuShaderStage::Vertex;
    s->shaders.put(id, keel::move(sh));
    return id;
}
void igl_ShaderSource(u32 shader, i32 count, const char* const* strings, const i32* lengths) {
    auto* s = icur(); if (!s || !strings || count <= 0) return;
    IntelShaderObj* sh = s->shaders.get(shader); if (!sh) return;
    sh->source.clear();
    for (i32 i = 0; i < count; ++i) {
        if (!strings[i]) continue;
        if (lengths && lengths[i] >= 0) sh->source.append(StringRef(strings[i], as<usize>(lengths[i])));
        else sh->source.append(StringRef(strings[i]));
    }
}
void igl_CompileShader(u32 shader) {
    auto* s = icur(); if (!s || !s->gpu) return;
    IntelShaderObj* sh = s->shaders.get(shader); if (!sh) return;
    auto ir_r = glsl_to_gpu_ir(sh->stage, sh->source.as_ref());
    if (ir_r.is_err()) { sh->compiled = false; return; }
    sh->ir = keel::move(ir_r.value());
    auto eu_r = compile_intel_eu_shader(sh->ir, s->gpu->gen());
    if (eu_r.is_err()) { sh->compiled = false; return; }
    sh->kernel = keel::move(eu_r.value());
    sh->compiled = true;
}
void igl_GetShaderiv(u32 shader, u32 pname, i32* params) {
    auto* s = icur(); if (!s || !params) return;
    IntelShaderObj* sh = s->shaders.get(shader);
    *params = (pname == kGlCompileStatus && sh && sh->compiled) ? 1 : 0;
}
void igl_GetShaderInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void igl_DeleteShader(u32 shader) { if (auto* s = icur()) s->shaders.remove(shader); }

u32 igl_CreateProgram() { auto* s = icur(); if (!s) return 0u; const u32 id = s->alloc_id(); s->programs.put(id, IntelProgramObj{}); return id; }
void igl_AttachShader(u32 prog, u32 shader) {
    auto* s = icur(); if (!s) return;
    auto* p = s->programs.get(prog); auto* sh = s->shaders.get(shader);
    if (!p || !sh) return;
    if (sh->stage == GpuShaderStage::Vertex) p->vs_id = shader; else p->fs_id = shader;
}
void igl_LinkProgram(u32 prog) {
    auto* s = icur(); if (!s || !s->gpu) return;
    auto* p = s->programs.get(prog); if (!p) return;
    auto* vs = s->shaders.get(p->vs_id); auto* fs = s->shaders.get(p->fs_id);
    if (!vs || !fs || !vs->compiled || !fs->compiled) { p->linked = false; return; }
    if (link_ir_varyings(vs->ir, fs->ir).is_err()) { p->linked = false; return; }
    auto vk = compile_intel_eu_shader(vs->ir, s->gpu->gen());
    auto fk = compile_intel_eu_shader(fs->ir, s->gpu->gen());
    if (vk.is_err() || fk.is_err()) { p->linked = false; return; }
    p->vs_kernel = keel::move(vk.value());
    p->fs_kernel = keel::move(fk.value());
    p->uniform_locs.clear();
    p->uniform_map.clear();
    for (const auto& u : vs->ir.uniforms) {
        const i32 loc = as<i32>(p->uniform_map.size()) + 1;
        p->uniform_map.push_back(IntelUniformEntry{as<i32>(u.slot), -1});
        p->uniform_locs.put(String::from(u.name.as_ref()), loc);
    }
    for (const auto& u : fs->ir.uniforms) {
        if (i32* existing = p->uniform_locs.get(u.name.as_ref())) {
            p->uniform_map[as<usize>(*existing - 1)].fs_slot = as<i32>(u.slot);
        } else {
            const i32 loc = as<i32>(p->uniform_map.size()) + 1;
            p->uniform_map.push_back(IntelUniformEntry{-1, as<i32>(u.slot)});
            p->uniform_locs.put(String::from(u.name.as_ref()), loc);
        }
    }
    p->linked = true;
}
void igl_GetProgramiv(u32 prog, u32 pname, i32* params) {
    auto* s = icur(); if (!s || !params) return;
    auto* p = s->programs.get(prog);
    *params = (pname == kGlLinkStatus && p && p->linked) ? 1 : 0;
}
void igl_GetProgramInfoLog(u32, i32 max_len, i32* len, char* log) { if (len) *len = 0; if (log && max_len > 0) log[0] = '\0'; }
void igl_UseProgram(u32 prog) { if (auto* s = icur()) s->cur_program = prog; }
void igl_DeleteProgram(u32 prog) { if (auto* s = icur()) s->programs.remove(prog); }
i32 igl_GetUniformLocation(u32 prog, const char* name) {
    auto* s = icur(); if (!s || !name) return -1;
    auto* p = s->programs.get(prog); if (!p) return -1;
    if (i32* loc = p->uniform_locs.get(StringRef(name))) return *loc;
    return -1;
}
void igl_Uniform1i(i32 loc, i32 v) { if (auto* s = icur()) s->write_uniform_f4(loc, as<f32>(v), 0.0f, 0.0f, 0.0f); }
void igl_Uniform1f(i32 loc, f32 x) { if (auto* s = icur()) s->write_uniform_f4(loc, x, 0.0f, 0.0f, 0.0f); }
void igl_Uniform2f(i32 loc, f32 x, f32 y) { if (auto* s = icur()) s->write_uniform_f4(loc, x, y, 0.0f, 0.0f); }
void igl_Uniform3f(i32 loc, f32 x, f32 y, f32 z) { if (auto* s = icur()) s->write_uniform_f4(loc, x, y, z, 0.0f); }
void igl_Uniform4f(i32 loc, f32 x, f32 y, f32 z, f32 w) { if (auto* s = icur()) s->write_uniform_f4(loc, x, y, z, w); }
void igl_Uniform4fv(i32 loc, i32 count, const f32* v) {
    auto* s = icur();
    if (!s || !v || count <= 0) return;
    for (i32 i = 0; i < count; ++i) {
        s->write_uniform_f4(loc + i, v[i * 4 + 0], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]);
    }
}

void igl_GenVertexArrays(i32 n, u32* arrays) { auto* s = icur(); if (!s || !arrays || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->vaos.put(id, IntelVaoObj{}); arrays[i] = id; } }
void igl_BindVertexArray(u32 arr) { if (auto* s = icur()) s->cur_vao = arr; }
void igl_DeleteVertexArrays(i32 n, const u32* arrays) { auto* s = icur(); if (!s || !arrays || n <= 0) return; for (i32 i = 0; i < n; ++i) s->vaos.remove(arrays[i]); }
void igl_GenBuffers(i32 n, u32* bufs) { auto* s = icur(); if (!s || !bufs || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->buffers.put(id, IntelBufferObj{}); bufs[i] = id; } }
void igl_BindBuffer(u32 target, u32 buf) {
    auto* s = icur(); if (!s) return;
    if (target == kGlArrayBuffer) s->cur_array_buf = buf;
    else if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) v->element_buffer = buf; }
}
void igl_BufferData(u32 target, isize size, const void* data, u32) {
    auto* s = icur(); if (!s || size < 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    b->data.resize(as<usize>(size), u8{0});
    if (data && size > 0) mem_copy(b->data.data(), data, as<usize>(size));
}
void igl_BufferSubData(u32 target, isize offset, isize size, const void* data) {
    auto* s = icur(); if (!s || !data || offset < 0 || size <= 0) return;
    u32 bid = (target == kGlArrayBuffer) ? s->cur_array_buf : 0u;
    if (target == kGlElementArrayBuffer) { if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer; }
    auto* b = s->buffers.get(bid); if (!b) return;
    const usize uoff = as<usize>(offset), usz = as<usize>(size);
    if (uoff + usz <= b->data.size()) mem_copy(b->data.data() + uoff, data, usz);
}
void igl_DeleteBuffers(i32 n, const u32* bufs) { auto* s = icur(); if (!s || !bufs || n <= 0) return; for (i32 i = 0; i < n; ++i) s->buffers.remove(bufs[i]); }
void igl_EnableVertexAttribArray(u32 index) { auto* s = icur(); if (!s || index >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[index].enabled = true; }
void igl_VertexAttribPointer(u32 index, i32 size, u32 type, u8 normalized, i32 stride, const void* ptr) {
    auto* s = icur(); if (!s || index >= 8u) return;
    if (auto* v = s->vaos.get(s->cur_vao)) {
        auto& a = v->attribs[index];
        a.size = size; a.type = type; a.normalized = normalized;
        a.stride = (stride > 0) ? stride : (size * 4);
        a.offset = reinterpret_cast<usize>(ptr);
        a.buffer_id = s->cur_array_buf;
    }
}
void igl_VertexAttribDivisor(u32 index, u32 div) { auto* s = icur(); if (!s || index >= 8u) return; if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[index].divisor = div; }

void igl_DrawArraysInstanced(u32 mode, i32 first, i32 count, i32 inst_count) {
    if (auto* s = icur()) { if (count > 0 && inst_count > 0) s->emit_and_submit_draw(mode, as<u32>(first), as<u32>(count), as<u32>(inst_count), false, 0u, 0u); }
}
void igl_DrawArrays(u32 mode, i32 first, i32 count) { igl_DrawArraysInstanced(mode, first, count, 1); }
void igl_DrawElements(u32 mode, i32 count, u32 type, const void* indices) {
    if (auto* s = icur()) { if (count > 0) s->emit_and_submit_draw(mode, 0u, as<u32>(count), 1u, true, type, reinterpret_cast<usize>(indices)); }
}

void igl_GenTextures(i32 n, u32* tex) { auto* s = icur(); if (!s || !tex || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->textures.put(id, IntelTextureObj{}); tex[i] = id; } }
void igl_ActiveTexture(u32 tex) { if (auto* s = icur()) { if (tex >= kGlTexture0 && tex < kGlTexture0 + 8u) s->cur_tex_unit = tex - kGlTexture0; } }
void igl_BindTexture(u32, u32 tex) { if (auto* s = icur()) s->bound_tex[s->cur_tex_unit] = tex; }
void igl_TexParameteri(u32, u32 pname, i32 param) {
    auto* s = icur(); if (!s) return;
    if (auto* t = s->textures.get(s->bound_tex[s->cur_tex_unit])) {
        if (pname == kGlTexMinFilter) t->min_filter = as<u32>(param);
        else if (pname == kGlTexMagFilter) t->mag_filter = as<u32>(param);
        else if (pname == kGlTexWrapS) t->wrap_s = as<u32>(param);
        else if (pname == kGlTexWrapT) t->wrap_t = as<u32>(param);
    }
}
void igl_TexImage2D(u32, i32, i32 internalfmt, i32 w, i32 h, i32, u32 format, u32, const void* pixels) {
    auto* s = icur(); if (!s || !s->pages || !s->gpu || w <= 0 || h <= 0) return;
    const u32 tid = s->bound_tex[s->cur_tex_unit];
    auto* t = s->textures.get(tid); if (!t) return;
    s->unmap_texture(*t);
    t->width = as<u32>(w); t->height = as<u32>(h);
    t->internal_fmt = as<u32>(internalfmt);
    t->bytes_per_px = tex_bpp_from_fmt(t->internal_fmt);
    const usize total_bytes = as<usize>(t->width) * as<usize>(t->height) * as<usize>(t->bytes_per_px);
    const usize pages_n = (total_bytes + kPageSize - 1u) / kPageSize;
    auto dr = DmaBuffer::alloc(*s->pages, pages_n, 1u);
    if (dr.is_err()) return;
    const u64 va = kGpuVaTexBase + as<u64>(tid & 0xFFu) * kGpuVaTexStride;
    if (s->gpu->ppgtt().map_pages(va, dr.value().phys(), pages_n, true).is_err()) return;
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
void igl_TexSubImage2D(u32, i32, i32 xo, i32 yo, i32 w, i32 h, u32 format, u32, const void* pixels) {
    auto* s = icur(); if (!s || !pixels || xo < 0 || yo < 0 || w <= 0 || h <= 0) return;
    auto* t = s->textures.get(s->bound_tex[s->cur_tex_unit]);
    if (!t || !t->dma.is_valid()) return;
    if (as<u32>(xo + w) > t->width || as<u32>(yo + h) > t->height) return;
    const u8* src = static_cast<const u8*>(pixels);
    const usize dst_stride = as<usize>(t->width) * as<usize>(t->bytes_per_px);
    if (format == kGlFormatRgb && t->bytes_per_px == 4u) {
        for (i32 r = 0; r < h; ++r) {
            u8* dst_row = t->dma.virt() + as<usize>(yo + r) * dst_stride + as<usize>(xo) * 4u;
            const u8* src_row = src + as<usize>(r * w) * 3u;
            for (i32 c = 0; c < w; ++c) {
                dst_row[c * 4 + 0] = src_row[c * 3 + 0];
                dst_row[c * 4 + 1] = src_row[c * 3 + 1];
                dst_row[c * 4 + 2] = src_row[c * 3 + 2];
                dst_row[c * 4 + 3] = 0xFFu;
            }
        }
    } else {
        const usize row_bytes = as<usize>(w) * as<usize>(t->bytes_per_px);
        for (i32 r = 0; r < h; ++r) {
            mem_copy(t->dma.virt() + as<usize>(yo + r) * dst_stride + as<usize>(xo) * as<usize>(t->bytes_per_px),
                     src + as<usize>(r) * row_bytes, row_bytes);
        }
    }
}
void igl_DeleteTextures(i32 n, const u32* tex) {
    auto* s = icur(); if (!s || !tex || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (auto* t = s->textures.get(tex[i])) s->unmap_texture(*t);
        s->textures.remove(tex[i]);
    }
}

void igl_GenFramebuffers(i32 n, u32* fbos) { auto* s = icur(); if (!s || !fbos || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->fbos.put(id, IntelFboObj{}); fbos[i] = id; } }
void igl_DeleteFramebuffers(i32 n, const u32* fbos) { auto* s = icur(); if (!s || !fbos || n <= 0) return; for (i32 i = 0; i < n; ++i) s->fbos.remove(fbos[i]); }
void igl_BindFramebuffer(u32 target, u32 fbo) {
    auto* s = icur(); if (!s) return;
    if (target == kGlReadFramebuffer) s->cur_read_fbo = fbo;
    else if (target == kGlDrawFramebuffer) s->cur_draw_fbo = fbo;
    else { s->cur_read_fbo = fbo; s->cur_draw_fbo = fbo; }
}
void igl_FramebufferTexture2D(u32, u32 attach, u32, u32 tex, i32) {
    auto* s = icur(); if (!s) return;
    if (auto* f = s->fbos.get(s->cur_draw_fbo)) {
        if (attach == kGlColorAttachment0) f->color_tex = tex;
    }
}
u32 igl_CheckFramebufferStatus(u32) {
    auto* s = icur(); if (!s) return kGlFramebufferIncompleteAttachment;
    if (s->cur_draw_fbo == 0u) return kGlFramebufferComplete;
    auto* f = s->fbos.get(s->cur_draw_fbo);
    if (!f) return kGlFramebufferIncompleteAttachment;
    auto* t = s->textures.get(f->color_tex);
    return (t && t->dma.is_valid()) ? kGlFramebufferComplete : kGlFramebufferIncompleteAttachment;
}
void igl_BlitFramebuffer(i32 sx0, i32 sy0, i32 sx1, i32 sy1,
                         i32 dx0, i32 dy0, i32 dx1, i32 dy1, u32, u32) {
    auto* s = icur(); if (!s || !s->gpu) return;
    u32 sw = 0u, sh = 0u, sp = 0u, dw = 0u, dh = 0u, dp = 0u;
    u64 sva = 0u, dva = 0u;
    MutByteRef src = s->target_color_bytes(s->cur_read_fbo, sw, sh, sp, sva);
    MutByteRef dst = s->target_color_bytes(s->cur_draw_fbo, dw, dh, dp, dva);
    if (src.empty() || dst.empty() || sx1 <= sx0 || sy1 <= sy0 || dx1 <= dx0 || dy1 <= dy0) return;
    const u32 cw = as<u32>(sx1 - sx0);
    const u32 ch = as<u32>(sy1 - sy0);
    copy_dirty_rect_bgra32(dst, ByteRef(src.data(), src.size()),
                           (sw < dw) ? sw : dw, (sh < dh) ? sh : dh,
                           (sp < dp) ? sp : dp,
                           as<u32>(sx0), as<u32>(sy0), cw, ch);
}
void igl_GenRenderbuffers(i32 n, u32* rbos) { auto* s = icur(); if (!s || !rbos || n <= 0) return; for (i32 i = 0; i < n; ++i) { const u32 id = s->alloc_id(); s->rbos.put(id, IntelRenderbufferObj{}); rbos[i] = id; } }
void igl_DeleteRenderbuffers(i32 n, const u32* rbos) { auto* s = icur(); if (!s || !rbos || n <= 0) return; for (i32 i = 0; i < n; ++i) s->rbos.remove(rbos[i]); }
void igl_BindRenderbuffer(u32, u32 rbo) { if (auto* s = icur()) s->cur_rbo = rbo; }
void igl_RenderbufferStorage(u32, u32 ifmt, i32 w, i32 h) {
    auto* s = icur(); if (!s || w <= 0 || h <= 0) return;
    if (auto* r = s->rbos.get(s->cur_rbo)) { r->internal_fmt = ifmt; r->width = as<u32>(w); r->height = as<u32>(h); }
}
void igl_FramebufferRenderbuffer(u32, u32 attach, u32, u32 rbo) {
    auto* s = icur(); if (!s) return;
    if (auto* f = s->fbos.get(s->cur_draw_fbo)) {
        if (attach == kGlDepthStencilAttachment) f->ds_rbo = rbo;
    }
}

} // namespace

IntelGlEs3Context::~IntelGlEs3Context() noexcept { shutdown(); }

Error IntelGlEs3Context::init(PageBitmapAllocator& pages, IntelGpuDevice& gpu) noexcept {
    shutdown();
    if (!gpu.is_initialized() || !gpu.has_3d_engine()) {
        return Error{ErrorCode::NotSupported, 0};
    }
    auto impl = make_unique<Impl>();
    if (!impl) return Error{ErrorCode::OutOfRange, 0};
    impl->pages = &pages;
    impl->gpu = &gpu;

    auto sh = DmaBuffer::alloc(pages, kHeapPages, 1u);
    auto dh = DmaBuffer::alloc(pages, kHeapPages, 1u);
    auto ih = DmaBuffer::alloc(pages, kHeapPages, 1u);
    auto bb = DmaBuffer::alloc(pages, kBatchPages, 1u);
    auto fp = DmaBuffer::alloc(pages, 1u, 1u);
    auto vb = DmaBuffer::alloc(pages, kVboArenaPages, 1u);
    if (sh.is_err() || dh.is_err() || ih.is_err() || bb.is_err() || fp.is_err() || vb.is_err()) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    impl->surface_heap = keel::move(sh.value());
    impl->dynamic_heap = keel::move(dh.value());
    impl->inst_heap = keel::move(ih.value());
    impl->batch_dma = keel::move(bb.value());
    impl->fence_dma = keel::move(fp.value());
    impl->vbo_arena = keel::move(vb.value());

    IntelPpgtt48& pg = gpu.ppgtt();
    if (pg.map_pages(kGpuVaSurfaceHeap, impl->surface_heap.phys(), kHeapPages, true).is_err() ||
        pg.map_pages(kGpuVaDynamicHeap, impl->dynamic_heap.phys(), kHeapPages, true).is_err() ||
        pg.map_pages(kGpuVaInstHeap, impl->inst_heap.phys(), kHeapPages, false).is_err() ||
        pg.map_pages(kGpuVaBatchBuf, impl->batch_dma.phys(), kBatchPages, false).is_err() ||
        pg.map_pages(kGpuVaFencePage, impl->fence_dma.phys(), 1u, true, true).is_err() ||
        pg.map_pages(kGpuVaVboArena, impl->vbo_arena.phys(), kVboArenaPages, false).is_err()) {
        return Error{ErrorCode::IoError, 0};
    }

    // Map all scanout buffers into PPGTT48 so RENDER_SURFACE_STATE uses GPU VA, not raw PA.
    for (u32 i = 0u; i < gpu.scanout_count() && i < IntelGpuDevice::kMaxScanouts; ++i) {
        const u64 va = kGpuVaScanoutBase + as<u64>(i) * kGpuVaScanoutStride;
        const MutByteRef sb = gpu.scanout_bytes(i);
        const usize spages = (sb.size() + kPageSize - 1u) / kPageSize;
        if (spages > 0u && pg.map_pages(va, gpu.scanout_phys(i), spages, true).is_ok()) {
            impl->scanout_va[i] = va;
            impl->scanout_pages[i] = spages;
            impl->mapped_scanout_count = i + 1u;
        }
    }

    impl->vp_w = as<i32>(gpu.display_width());
    impl->vp_h = as<i32>(gpu.display_height());
    impl->sc_w = impl->vp_w;
    impl->sc_h = impl->vp_h;

    m_impl = keel::move(impl);
    m_initialized = true;
    return Error::ok();
}

void IntelGlEs3Context::shutdown() noexcept {
    if (g_intel_cur_ctx == this) {
        g_intel_cur_ctx = nullptr;
        g_intel_cur_impl = nullptr;
    }
    if (m_impl) {
        for (auto e : m_impl->textures) {
            m_impl->unmap_texture(e.value);
        }
        m_impl->textures.clear();
        if (m_impl->gpu && m_impl->gpu->ppgtt().is_initialized()) {
            auto& pg = m_impl->gpu->ppgtt();
            for (u32 i = 0u; i < m_impl->mapped_scanout_count; ++i) {
                pg.unmap_pages(m_impl->scanout_va[i], m_impl->scanout_pages[i]);
            }
            pg.unmap_pages(kGpuVaVboArena, kVboArenaPages);
            pg.unmap_pages(kGpuVaSurfaceHeap, kHeapPages);
            pg.unmap_pages(kGpuVaDynamicHeap, kHeapPages);
            pg.unmap_pages(kGpuVaInstHeap, kHeapPages);
            pg.unmap_pages(kGpuVaBatchBuf, kBatchPages);
            pg.unmap_pages(kGpuVaFencePage, 1u);
        }
        m_impl->vbo_arena.reset();
        m_impl->fence_dma.reset();
        m_impl->batch_dma.reset();
        m_impl->inst_heap.reset();
        m_impl->dynamic_heap.reset();
        m_impl->surface_heap.reset();
        m_impl.reset();
    }
    m_initialized = false;
}

void IntelGlEs3Context::make_current() noexcept { g_intel_cur_ctx = this; g_intel_cur_impl = m_impl.get(); }
IntelGlEs3Context* IntelGlEs3Context::current() noexcept { return g_intel_cur_ctx; }
void IntelGlEs3Context::gles_flush() noexcept {}
void IntelGlEs3Context::gles_swap_buffers() noexcept {
    if (m_impl && m_impl->gpu) {
        keel::discard(m_impl->gpu->flip_scanout(m_impl->gpu->back_scanout_index(), m_vsync));
    }
}
Error IntelGlEs3Context::resize_default_framebuffer(u32, u32 new_w, u32 new_h) noexcept {
    if (!m_impl || new_w == 0u || new_h == 0u) return Error{ErrorCode::InvalidArgument, 0};
    m_impl->vp_w = as<i32>(new_w); m_impl->vp_h = as<i32>(new_h);
    m_impl->sc_w = m_impl->vp_w; m_impl->sc_h = m_impl->vp_h;
    return Error::ok();
}
usize IntelGlEs3Context::last_batch_dword_count() const noexcept { return m_impl ? m_impl->last_batch.size() : 0u; }
u32 IntelGlEs3Context::draw_submit_count() const noexcept { return m_impl ? m_impl->draw_submits : 0u; }

void* IntelGlEs3Context::get_proc_address(const char* name) noexcept {
    if (!name) return nullptr;
    struct Entry { const char* name; void* fn; };
    static const Entry kTable[] = {
        {"glGetString", reinterpret_cast<void*>(&igl_GetString)},
        {"glGetError", reinterpret_cast<void*>(&igl_GetError)},
        {"glGetIntegerv", reinterpret_cast<void*>(&igl_GetIntegerv)},
        {"glGetFramebufferAttachmentParameteriv", reinterpret_cast<void*>(&igl_GetFramebufferAttachmentParameteriv)},
        {"glViewport", reinterpret_cast<void*>(&igl_Viewport)},
        {"glScissor", reinterpret_cast<void*>(&igl_Scissor)},
        {"glEnable", reinterpret_cast<void*>(&igl_Enable)},
        {"glDisable", reinterpret_cast<void*>(&igl_Disable)},
        {"glClearColor", reinterpret_cast<void*>(&igl_ClearColor)},
        {"glClearDepthf", reinterpret_cast<void*>(&igl_ClearDepthf)},
        {"glClearDepth", reinterpret_cast<void*>(&igl_ClearDepth)},
        {"glClearStencil", reinterpret_cast<void*>(&igl_ClearStencil)},
        {"glClear", reinterpret_cast<void*>(&igl_Clear)},
        {"glDepthFunc", reinterpret_cast<void*>(&igl_DepthFunc)},
        {"glDepthMask", reinterpret_cast<void*>(&igl_DepthMask)},
        {"glColorMask", reinterpret_cast<void*>(&igl_ColorMask)},
        {"glStencilFunc", reinterpret_cast<void*>(&igl_StencilFunc)},
        {"glStencilOp", reinterpret_cast<void*>(&igl_StencilOp)},
        {"glStencilOpSeparate", reinterpret_cast<void*>(&igl_StencilOpSeparate)},
        {"glStencilMask", reinterpret_cast<void*>(&igl_StencilMask)},
        {"glBlendFuncSeparate", reinterpret_cast<void*>(&igl_BlendFuncSeparate)},
        {"glBlendColor", reinterpret_cast<void*>(&igl_BlendColor)},
        {"glBlendEquation", reinterpret_cast<void*>(&igl_BlendEquation)},
        {"glPixelStorei", reinterpret_cast<void*>(&igl_PixelStorei)},
        {"glCreateShader", reinterpret_cast<void*>(&igl_CreateShader)},
        {"glShaderSource", reinterpret_cast<void*>(&igl_ShaderSource)},
        {"glCompileShader", reinterpret_cast<void*>(&igl_CompileShader)},
        {"glGetShaderiv", reinterpret_cast<void*>(&igl_GetShaderiv)},
        {"glGetShaderInfoLog", reinterpret_cast<void*>(&igl_GetShaderInfoLog)},
        {"glDeleteShader", reinterpret_cast<void*>(&igl_DeleteShader)},
        {"glCreateProgram", reinterpret_cast<void*>(&igl_CreateProgram)},
        {"glAttachShader", reinterpret_cast<void*>(&igl_AttachShader)},
        {"glLinkProgram", reinterpret_cast<void*>(&igl_LinkProgram)},
        {"glGetProgramiv", reinterpret_cast<void*>(&igl_GetProgramiv)},
        {"glGetProgramInfoLog", reinterpret_cast<void*>(&igl_GetProgramInfoLog)},
        {"glUseProgram", reinterpret_cast<void*>(&igl_UseProgram)},
        {"glDeleteProgram", reinterpret_cast<void*>(&igl_DeleteProgram)},
        {"glGetUniformLocation", reinterpret_cast<void*>(&igl_GetUniformLocation)},
        {"glUniform1i", reinterpret_cast<void*>(&igl_Uniform1i)},
        {"glUniform1f", reinterpret_cast<void*>(&igl_Uniform1f)},
        {"glUniform2f", reinterpret_cast<void*>(&igl_Uniform2f)},
        {"glUniform3f", reinterpret_cast<void*>(&igl_Uniform3f)},
        {"glUniform4f", reinterpret_cast<void*>(&igl_Uniform4f)},
        {"glUniform4fv", reinterpret_cast<void*>(&igl_Uniform4fv)},
        {"glGenVertexArrays", reinterpret_cast<void*>(&igl_GenVertexArrays)},
        {"glBindVertexArray", reinterpret_cast<void*>(&igl_BindVertexArray)},
        {"glDeleteVertexArrays", reinterpret_cast<void*>(&igl_DeleteVertexArrays)},
        {"glGenBuffers", reinterpret_cast<void*>(&igl_GenBuffers)},
        {"glBindBuffer", reinterpret_cast<void*>(&igl_BindBuffer)},
        {"glBufferData", reinterpret_cast<void*>(&igl_BufferData)},
        {"glBufferSubData", reinterpret_cast<void*>(&igl_BufferSubData)},
        {"glDeleteBuffers", reinterpret_cast<void*>(&igl_DeleteBuffers)},
        {"glEnableVertexAttribArray", reinterpret_cast<void*>(&igl_EnableVertexAttribArray)},
        {"glVertexAttribPointer", reinterpret_cast<void*>(&igl_VertexAttribPointer)},
        {"glVertexAttribDivisor", reinterpret_cast<void*>(&igl_VertexAttribDivisor)},
        {"glDrawArrays", reinterpret_cast<void*>(&igl_DrawArrays)},
        {"glDrawArraysInstanced", reinterpret_cast<void*>(&igl_DrawArraysInstanced)},
        {"glDrawElements", reinterpret_cast<void*>(&igl_DrawElements)},
        {"glGenTextures", reinterpret_cast<void*>(&igl_GenTextures)},
        {"glBindTexture", reinterpret_cast<void*>(&igl_BindTexture)},
        {"glActiveTexture", reinterpret_cast<void*>(&igl_ActiveTexture)},
        {"glTexParameteri", reinterpret_cast<void*>(&igl_TexParameteri)},
        {"glTexImage2D", reinterpret_cast<void*>(&igl_TexImage2D)},
        {"glTexSubImage2D", reinterpret_cast<void*>(&igl_TexSubImage2D)},
        {"glDeleteTextures", reinterpret_cast<void*>(&igl_DeleteTextures)},
        {"glGenFramebuffers", reinterpret_cast<void*>(&igl_GenFramebuffers)},
        {"glDeleteFramebuffers", reinterpret_cast<void*>(&igl_DeleteFramebuffers)},
        {"glBindFramebuffer", reinterpret_cast<void*>(&igl_BindFramebuffer)},
        {"glFramebufferTexture2D", reinterpret_cast<void*>(&igl_FramebufferTexture2D)},
        {"glCheckFramebufferStatus", reinterpret_cast<void*>(&igl_CheckFramebufferStatus)},
        {"glBlitFramebuffer", reinterpret_cast<void*>(&igl_BlitFramebuffer)},
        {"glGenRenderbuffers", reinterpret_cast<void*>(&igl_GenRenderbuffers)},
        {"glDeleteRenderbuffers", reinterpret_cast<void*>(&igl_DeleteRenderbuffers)},
        {"glBindRenderbuffer", reinterpret_cast<void*>(&igl_BindRenderbuffer)},
        {"glRenderbufferStorage", reinterpret_cast<void*>(&igl_RenderbufferStorage)},
        {"glFramebufferRenderbuffer", reinterpret_cast<void*>(&igl_FramebufferRenderbuffer)},
    };
    for (const auto& e : kTable) {
        if (intel_cstr_eq(name, e.name)) return e.fn;
    }
    return nullptr;
}

} // namespace keel::bare
