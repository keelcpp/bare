#include "keel/bare/virgl_gles3.h"
#include "keel/hash_map.h"
#include "keel/memory.h"
#include "keel/format.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

// ============================================================================
// VirGL Wire Protocol & Gallium3D Constants
// ============================================================================

constexpr u32 virgl_cmd0(u32 cmd, u32 obj, u32 len_dwords) noexcept {
    return (cmd & 0xFFu) | ((obj & 0xFFu) << 8u) | ((len_dwords & 0xFFFFu) << 16u);
}

constexpr u32 kCcmdCreateObject = 1u;
constexpr u32 kCcmdBindObject = 2u;
constexpr u32 kCcmdDestroyObject = 3u;
constexpr u32 kCcmdSetViewportState = 4u;
constexpr u32 kCcmdSetFramebufferState = 5u;
constexpr u32 kCcmdSetVertexBuffers = 6u;
constexpr u32 kCcmdClear = 7u;
constexpr u32 kCcmdDrawVbo = 8u;
constexpr u32 kCcmdResourceInlineWrite = 9u;
constexpr u32 kCcmdSetSamplerViews = 10u;
constexpr u32 kCcmdSetIndexBuffer = 11u;
constexpr u32 kCcmdSetConstantBuffer = 12u;
constexpr u32 kCcmdSetStencilRef = 13u;
constexpr u32 kCcmdSetBlendColor = 14u;
constexpr u32 kCcmdSetScissorState = 15u;
constexpr u32 kCcmdBlit = 16u;
constexpr u32 kCcmdBindSamplerStates = 18u;
constexpr u32 kCcmdBindShader = 31u;

constexpr u32 kObjBlend = 1u;
constexpr u32 kObjRasterizer = 2u;
constexpr u32 kObjDsa = 3u;
constexpr u32 kObjShader = 4u;
constexpr u32 kObjVertexElements = 5u;
constexpr u32 kObjSamplerView = 6u;
constexpr u32 kObjSamplerState = 7u;
constexpr u32 kObjSurface = 8u;

constexpr u32 kPipeShaderVertex = 0u;
constexpr u32 kPipeShaderFragment = 1u;

constexpr u32 kPipeBuffer = 0u;
constexpr u32 kPipeTexture2d = 2u;

constexpr u32 kPipeBindDepthStencil = 1u << 0;
constexpr u32 kPipeBindRenderTarget = 1u << 1;
constexpr u32 kPipeBindSamplerView = 1u << 3;
constexpr u32 kPipeBindVertexBuffer = 1u << 4;
constexpr u32 kPipeBindIndexBuffer = 1u << 5;

constexpr u32 kFmtB8G8R8X8Unorm = 2u;
constexpr u32 kFmtZ16Unorm = 16u;
constexpr u32 kFmtZ24UnormS8Uint = 19u;
constexpr u32 kFmtS8UintZ24Unorm = 20u;
constexpr u32 kFmtZ32FloatS8X24Uint = 126u;
constexpr u32 kFmtR32Float = 28u;
constexpr u32 kFmtR32G32Float = 29u;
constexpr u32 kFmtR32G32B32Float = 30u;
constexpr u32 kFmtR32G32B32A32Float = 31u;
constexpr u32 kFmtR8Unorm = 64u;
constexpr u32 kFmtR8G8Unorm = 65u;
constexpr u32 kFmtR8G8B8A8Unorm = 67u;
constexpr u32 kFmtR16G16B16A16Float = 94u;
constexpr u32 kFmtR8G8B8A8Uint = 138u;

constexpr u32 kPipeSwizzleIdentity = 0u | (1u << 3) | (2u << 6) | (3u << 9); // R,G,B,A

constexpr u32 kPipePrimTriangles = 4u;

constexpr u32 kPipeClearDepth = 1u << 0;
constexpr u32 kPipeClearStencil = 1u << 1;
constexpr u32 kPipeClearColor0 = 1u << 2;

constexpr u32 kPipeMaskRgba = 0xFu;
constexpr u32 kPipeMaskZ = 0x10u;
constexpr u32 kPipeMaskS = 0x20u;

constexpr u32 kPipeFuncNever = 0u;
constexpr u32 kPipeFuncLess = 1u;
constexpr u32 kPipeFuncEqual = 2u;
constexpr u32 kPipeFuncLequal = 3u;
constexpr u32 kPipeFuncGreater = 4u;
constexpr u32 kPipeFuncNotEqual = 5u;
constexpr u32 kPipeFuncGequal = 6u;
constexpr u32 kPipeFuncAlways = 7u;

constexpr u32 kPipeStencilKeep = 0u;
constexpr u32 kPipeStencilZero = 1u;
constexpr u32 kPipeStencilReplace = 2u;
constexpr u32 kPipeStencilIncr = 3u;
constexpr u32 kPipeStencilDecr = 4u;
constexpr u32 kPipeStencilInvert = 5u;
constexpr u32 kPipeStencilIncrWrap = 6u;
constexpr u32 kPipeStencilDecrWrap = 7u;

constexpr u32 kPipeBlendAdd = 0u;
constexpr u32 kPipeBfOne = 0x01u;
constexpr u32 kPipeBfSrcColor = 0x02u;
constexpr u32 kPipeBfSrcAlpha = 0x03u;
constexpr u32 kPipeBfDstAlpha = 0x04u;
constexpr u32 kPipeBfDstColor = 0x05u;
constexpr u32 kPipeBfConstColor = 0x07u;
constexpr u32 kPipeBfConstAlpha = 0x08u;
constexpr u32 kPipeBfZero = 0x11u;
constexpr u32 kPipeBfInvSrcColor = 0x12u;
constexpr u32 kPipeBfInvSrcAlpha = 0x13u;
constexpr u32 kPipeBfInvDstAlpha = 0x14u;
constexpr u32 kPipeBfInvDstColor = 0x15u;
constexpr u32 kPipeBfInvConstColor = 0x17u;
constexpr u32 kPipeBfInvConstAlpha = 0x18u;

constexpr u32 kPipeTexWrapRepeat = 0u;
constexpr u32 kPipeTexWrapClampToEdge = 2u;
constexpr u32 kPipeTexFilterNearest = 0u;
constexpr u32 kPipeTexFilterLinear = 1u;
constexpr u32 kPipeTexMipLinear = 1u;
constexpr u32 kPipeTexMipNone = 2u;

// GL constants (GLES 3.0 subset)
constexpr u32 kGlDepthBufferBit = 0x00000100u;
constexpr u32 kGlStencilBufferBit = 0x00000400u;
constexpr u32 kGlColorBufferBit = 0x00004000u;
constexpr u32 kGlTriangles = 0x0004u;
constexpr u32 kGlUnsignedByte = 0x1401u;
constexpr u32 kGlUnsignedInt = 0x1405u;
constexpr u32 kGlFloat = 0x1406u;
constexpr u32 kGlBlend = 0x0BE2u;
constexpr u32 kGlScissorTest = 0x0C11u;
constexpr u32 kGlDepthTest = 0x0B71u;
constexpr u32 kGlStencilTest = 0x0B90u;
constexpr u32 kGlLequal = 0x0203u;
constexpr u32 kGlNotEqual = 0x0205u;
constexpr u32 kGlAlways = 0x0207u;
constexpr u32 kGlFront = 0x0404u;
constexpr u32 kGlBack = 0x0405u;
constexpr u32 kGlKeep = 0x1E00u;
constexpr u32 kGlInvert = 0x150Au;
constexpr u32 kGlIncrWrap = 0x8507u;
constexpr u32 kGlDecrWrap = 0x8508u;
constexpr u32 kGlOneMinusSrcColor = 0x0301u;
constexpr u32 kGlSrcAlpha = 0x0302u;
constexpr u32 kGlOneMinusSrcAlpha = 0x0303u;
constexpr u32 kGlConstantColor = 0x8001u;
constexpr u32 kGlFramebuffer = 0x8D40u;
constexpr u32 kGlReadFramebuffer = 0x8CA8u;
constexpr u32 kGlDrawFramebuffer = 0x8CA9u;
constexpr u32 kGlColorAttachment0 = 0x8CE0u;
constexpr u32 kGlDepthStencilAttachment = 0x821Au;
constexpr u32 kGlStencilAttachment = 0x8D20u;
constexpr u32 kGlFramebufferComplete = 0x8CD5u;
constexpr u32 kGlStencilBits = 0x0D57u;
constexpr u32 kGlMaxSamples = 0x8D57u;
constexpr u32 kGlSamples = 0x80A9u;
constexpr u32 kGlTexture0 = 0x84C0u;
constexpr u32 kGlTextureMagFilter = 0x2800u;
constexpr u32 kGlTextureMinFilter = 0x2801u;
constexpr u32 kGlTextureWrapS = 0x2802u;
constexpr u32 kGlTextureWrapT = 0x2803u;
constexpr u32 kGlNearest = 0x2600u;
constexpr u32 kGlLinear = 0x2601u;
constexpr u32 kGlLinearMipmapLinear = 0x2703u;
constexpr u32 kGlClampToEdge = 0x812Fu;
constexpr u32 kGlR8 = 0x8229u;
constexpr u32 kGlRg8 = 0x822Bu;
constexpr u32 kGlRgb8 = 0x8051u;
constexpr u32 kGlR32f = 0x822Eu;
constexpr u32 kGlRgba16f = 0x881Au;
constexpr u32 kGlRgba32f = 0x8814u;
constexpr u32 kGlFormatRgb = 0x1907u;
constexpr u32 kGlArrayBuffer = 0x8892u;
constexpr u32 kGlElementArrayBuffer = 0x8893u;
constexpr u32 kGlFragmentShader = 0x8B30u;
constexpr u32 kGlCompileStatus = 0x8B81u;
constexpr u32 kGlLinkStatus = 0x8B82u;
constexpr u32 kGlVendor = 0x1F00u;
constexpr u32 kGlRenderer = 0x1F01u;
constexpr u32 kGlVersion = 0x1F02u;
constexpr u32 kGlUnpackAlignment = 0x0CF5u;

constexpr usize kStagingDmaPages = 1024u; // 4 MiB reusable staging DMA buffer
constexpr usize kStagingDmaBytes = kStagingDmaPages * kPageSize;
constexpr usize kInlineWriteMaxBytes = 524288u;   // 512 KiB inline texture/VBO payload limit
constexpr usize kInlineWriteChunkBytes = 131072u; // 128 KiB (32768 dwords + 11 hdr <= 0xFFFF cmd0 limit)
constexpr usize kMaxCmdDwords = 393216u;          // 1.5 MiB command buffer (< 2 MiB submit DMA)
constexpr usize kMaxTexUnits = 8u;
constexpr usize kMaxVertexAttribs = 8u;
constexpr usize kMaxSamplerSlots = 4u;

[[nodiscard]] inline u32 pick_ds_format(ByteRef caps, bool& out_has_stencil) noexcept {
    // virgl_caps_v1: max_version (1 dword) + sampler.bitmask[16] + render.bitmask[16]
    //              + depthstencil.bitmask[16] -> starts at dword 33.
    constexpr usize kDepthStencilWordBase = 33u;
    constexpr usize kMinCapBytes = (kDepthStencilWordBase + 16u) * 4u;
    out_has_stencil = false;
    if (caps.size() < kMinCapBytes) {
        return 0u;
    }
    auto supports = [&](u32 fmt) noexcept -> bool {
        const usize wi = kDepthStencilWordBase + as<usize>(fmt >> 5u);
        u32 word = 0u;
        mem_copy(&word, caps.data() + wi * 4u, 4u);
        return ((word >> (fmt & 31u)) & 1u) != 0u;
    };
    if (supports(kFmtS8UintZ24Unorm)) { out_has_stencil = true; return kFmtS8UintZ24Unorm; }
    if (supports(kFmtZ24UnormS8Uint)) { out_has_stencil = true; return kFmtZ24UnormS8Uint; }
    if (supports(kFmtZ32FloatS8X24Uint)) { out_has_stencil = true; return kFmtZ32FloatS8X24Uint; }
    if (supports(kFmtZ16Unorm)) { out_has_stencil = false; return kFmtZ16Unorm; }
    return 0u;
}

[[nodiscard]] inline u32 f32_bits(f32 v) noexcept {
    u32 b = 0u;
    mem_copy(&b, &v, 4u);
    return b;
}

[[nodiscard]] inline u32 map_blend_factor(u32 gl_bf) noexcept {
    switch (gl_bf) {
        case 0u: return kPipeBfZero;
        case 1u: return kPipeBfOne;
        case 0x0300u: return kPipeBfSrcColor;
        case kGlOneMinusSrcColor: return kPipeBfInvSrcColor;
        case kGlSrcAlpha: return kPipeBfSrcAlpha;
        case kGlOneMinusSrcAlpha: return kPipeBfInvSrcAlpha;
        case 0x0304u: return kPipeBfDstAlpha;
        case 0x0305u: return kPipeBfInvDstAlpha;
        case 0x0306u: return kPipeBfDstColor;
        case 0x0307u: return kPipeBfInvDstColor;
        case kGlConstantColor: return kPipeBfConstColor;
        case 0x8002u: return kPipeBfInvConstColor;
        case 0x8003u: return kPipeBfConstAlpha;
        case 0x8004u: return kPipeBfInvConstAlpha;
        default: return kPipeBfOne;
    }
}

[[nodiscard]] inline u32 map_gl_func(u32 gl_fn) noexcept {
    switch (gl_fn) {
        case 0x0200u: return kPipeFuncNever;
        case 0x0201u: return kPipeFuncLess;
        case 0x0202u: return kPipeFuncEqual;
        case kGlLequal: return kPipeFuncLequal;
        case 0x0204u: return kPipeFuncGreater;
        case kGlNotEqual: return kPipeFuncNotEqual;
        case 0x0206u: return kPipeFuncGequal;
        case kGlAlways: return kPipeFuncAlways;
        default: return kPipeFuncAlways;
    }
}

[[nodiscard]] inline u32 map_stencil_op(u32 gl_op) noexcept {
    switch (gl_op) {
        case kGlKeep: return kPipeStencilKeep;
        case 0u: return kPipeStencilZero;
        case 0x1E01u: return kPipeStencilReplace;
        case 0x1E02u: return kPipeStencilIncr;
        case 0x1E03u: return kPipeStencilDecr;
        case kGlIncrWrap: return kPipeStencilIncrWrap;
        case kGlDecrWrap: return kPipeStencilDecrWrap;
        case kGlInvert: return kPipeStencilInvert;
        default: return kPipeStencilKeep;
    }
}

[[nodiscard]] inline u32 calc_last_level(u32 w, u32 h) noexcept {
    u32 m = (w > h) ? w : h;
    u32 lvl = 0u;
    while (m > 1u && lvl < 12u) {
        m >>= 1u;
        ++lvl;
    }
    return lvl;
}

[[nodiscard]] inline bool cstr_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == *b;
}

[[nodiscard]] inline u32 vertex_fmt_exact(i32 size, u32 type, u8 normalized) noexcept {
    if (type == kGlUnsignedByte && size == 4) {
        return (normalized != 0u) ? kFmtR8G8B8A8Unorm : kFmtR8G8B8A8Uint;
    }
    if (type == kGlFloat) {
        if (size == 1) return kFmtR32Float;
        if (size == 2) return kFmtR32G32Float;
        if (size == 3) return kFmtR32G32B32Float;
        return kFmtR32G32B32A32Float;
    }
    return kFmtR32G32B32A32Float;
}

// ============================================================================
// Object Tables
// ============================================================================

constexpr u32 kBufferRingSlots = 3u;

struct BufferObj {
    u32 res_id = 0u;
    usize active_offset = 0u;
    usize byte_size = 0u;
    u32 ring_res[kBufferRingSlots]{};
    usize ring_cap[kBufferRingSlots]{};
    u64 slot_frame[kBufferRingSlots]{};
    usize slot_used[kBufferRingSlots]{};
};

struct TextureObj {
    u32 res_id = 0u;
    u32 sview_handle = 0u;
    u32 width = 0u;
    u32 height = 0u;
    u32 virgl_fmt = kFmtR8G8B8A8Unorm;
    u32 last_level = 0u;
    u32 bytes_per_px = 4u;
    u32 min_filter = kGlLinear;
    u32 mag_filter = kGlLinear;
    u32 wrap_s = kGlClampToEdge;
    u32 wrap_t = kGlClampToEdge;
    bool has_mip_storage = false;
};

struct RenderbufferObj {
    u32 res_id = 0u;
    u32 width = 0u;
    u32 height = 0u;
    u32 virgl_fmt = kFmtZ24UnormS8Uint;
};

struct FboObj {
    u32 color_surf = 0u;
    u32 color_res = 0u;
    u32 color_fmt = kFmtR8G8B8A8Unorm;
    u32 ds_surf = 0u;
    u32 ds_res = 0u;
    u32 width = 0u;
    u32 height = 0u;
    bool complete = false;
};

struct VertexAttribState {
    bool enabled = false;
    i32 size = 4;
    u32 type = kGlFloat;
    u8 normalized = 0u;
    i32 stride = 0;
    usize offset = 0u;
    u32 divisor = 0u;
    u32 buffer_id = 0u;
};

struct VaoObj {
    VertexAttribState attribs[kMaxVertexAttribs]{};
    u32 element_buffer = 0u;
};

struct ShaderObj {
    u32 stage = kPipeShaderVertex;
    String source{};
    bool compiled = false;
    String info_log{};
    VirglTranslatedShader translated{};
};

[[nodiscard]] VirglTranslatedShader clone_translated_shader(const VirglTranslatedShader& src) noexcept {
    VirglTranslatedShader out{};
    out.stage = src.stage;
    out.tgsi = src.tgsi.clone();
    out.attribs.reserve(src.attribs.size());
    for (const auto& a : src.attribs) {
        VirglAttribDecl c{};
        c.name = a.name.clone();
        c.location = a.location;
        c.in_index = a.in_index;
        c.components = a.components;
        out.attribs.push_back(keel::move(c));
    }
    out.varyings.reserve(src.varyings.size());
    for (const auto& v : src.varyings) {
        VirglVaryingDecl c{};
        c.name = v.name.clone();
        c.reg_index = v.reg_index;
        c.generic_slot = v.generic_slot;
        c.components = v.components;
        c.is_flat = v.is_flat;
        c.is_int = v.is_int;
        out.varyings.push_back(keel::move(c));
    }
    out.uniforms.reserve(src.uniforms.size());
    for (const auto& u : src.uniforms) {
        VirglUniformDecl c{};
        c.name = u.name.clone();
        c.slot = u.slot;
        c.array_size = u.array_size;
        c.components = u.components;
        c.type = u.type;
        out.uniforms.push_back(keel::move(c));
    }
    out.const_vec4_count = src.const_vec4_count;
    out.sampler_count = src.sampler_count;
    out.out_color_count = src.out_color_count;
    out.uses_vertex_id = src.uses_vertex_id;
    out.uses_instance_id = src.uses_instance_id;
    out.uses_discard = src.uses_discard;
    return out;
}

struct LinkedUniform {
    String name{};
    i32 vs_slot = -1;
    i32 fs_slot = -1;
    u32 array_size = 1u;
    VirglScalarType type = VirglScalarType::Float;
};

struct ProgramObj {
    u32 vs_id = 0u;
    u32 fs_id = 0u;
    u32 vs_handle = 0u;
    u32 fs_handle = 0u;
    bool linked = false;
    String info_log{};
    VirglTranslatedShader vs_tgsi{};
    VirglTranslatedShader fs_tgsi{};
    Array<LinkedUniform> uniforms{};
    Array<u32> vs_cbuf{};
    Array<u32> fs_cbuf{};
    bool vs_cbuf_dirty = true;
    bool fs_cbuf_dirty = true;
    i32 fs_sampler_to_texunit[kMaxSamplerSlots]{0, 1, 2, 3};
    i32 vs_sampler_to_texunit[kMaxSamplerSlots]{0, 1, 2, 3};
};

VirglGlEs3Context* g_current_ctx = nullptr;
VirglGlEs3Context::Impl* g_current_impl = nullptr;

} // namespace

struct VirglGlEs3Context::Impl {
    PageBitmapAllocator* pages = nullptr;
    VirtioGpuDevice* gpu = nullptr;
    u32 ctx_id = 1u;
    DmaBuffer staging_dma{};
    Array<u32> cmd{};

    u32 next_obj_handle = 1u;
    u32 next_gl_id = 1u;
    u64 frame_serial = 1u;
    Array<u32> deferred_unref_res{};

    // Default FBO (0) backed by VirtIO-GPU scanout resource
    u32 fbo0_color_surf = 0u;
    u32 fbo0_ds_res = 0u;
    u32 fbo0_ds_surf = 0u;
    u32 fbo0_w = 0u;
    u32 fbo0_h = 0u;
    u32 fbo0_fmt = kFmtB8G8R8X8Unorm;
    u32 ds_fmt = 0u;
    bool ds_has_stencil = false;

    // State caches (CSO handles)
    HashMap<u64, u32> blend_cso{};
    HashMap<u64, u32> rast_cso{};
    HashMap<u64, u32> dsa_cso{};
    HashMap<u64, u32> samp_cso{};
    HashMap<u64, u32> ve_cso{};

    u32 bound_blend_cso = 0u;
    u32 bound_rast_cso = 0u;
    u32 bound_dsa_cso = 0u;
    u32 bound_ve_cso = 0u;
    u32 bound_num_vbs = 0u;
    u32 bound_vs_handle = 0u;
    u32 bound_fs_handle = 0u;

    // GL objects
    HashMap<u32, BufferObj> buffers{};
    HashMap<u32, TextureObj> textures{};
    HashMap<u32, RenderbufferObj> rbos{};
    HashMap<u32, FboObj> fbos{};
    HashMap<u32, VaoObj> vaos{};
    HashMap<u32, ShaderObj> shaders{};
    HashMap<u32, ProgramObj> programs{};

    // Active GL state
    u32 cur_program = 0u;
    u32 cur_vao = 0u;
    u32 cur_array_buf = 0u;
    u32 cur_rbo = 0u;
    u32 cur_draw_fbo = 0u;
    u32 cur_read_fbo = 0u;
    u32 cur_tex_unit = 0u;
    u32 bound_tex[kMaxTexUnits]{};
    u32 unpack_align = 4u;

    i32 vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 800;
    i32 sc_x = 0, sc_y = 0, sc_w = 1280, sc_h = 800;
    bool scissor_en = false;
    bool blend_en = false;
    bool depth_en = false;
    bool depth_write = true;
    u32 depth_func = kGlLequal;
    bool stencil_en = false;
    u32 stencil_func = kGlAlways;
    i32 stencil_ref = 0;
    u32 stencil_valuemask = 0xFFu;
    u32 stencil_writemask = 0xFFu;
    u32 stencil_front_sfail = kGlKeep, stencil_front_dpfail = kGlKeep, stencil_front_dppass = kGlKeep;
    u32 stencil_back_sfail = kGlKeep, stencil_back_dpfail = kGlKeep, stencil_back_dppass = kGlKeep;
    bool color_mask[4]{true, true, true, true};
    u32 blend_src_rgb = kGlSrcAlpha, blend_dst_rgb = kGlOneMinusSrcAlpha;
    u32 blend_src_a = 1u, blend_dst_a = kGlOneMinusSrcAlpha;
    f32 blend_color[4]{0.0f, 0.0f, 0.0f, 0.0f};
    f32 clear_color[4]{0.0f, 0.0f, 0.0f, 1.0f};
    f64 clear_depth = 1.0;
    i32 clear_stencil = 0;
    bool fb_dirty = true;
    bool vp_sc_dirty = true;
    u32 last_err = 0u;

    u32 alloc_handle() noexcept { return next_obj_handle++; }
    u32 alloc_id() noexcept { return next_gl_id++; }

    void emit(u32 w) noexcept { cmd.push_back(w); }

    void drain_deferred_unrefs() noexcept {
        if (!gpu || deferred_unref_res.empty()) return;
        for (u32 rid : deferred_unref_res) {
            if (rid != 0u) {
                keel::discard(gpu->ctx_detach_resource(ctx_id, rid));
                keel::discard(gpu->resource_unref(rid));
            }
        }
        deferred_unref_res.clear();
    }

    void flush() noexcept {
        if (!gpu) return;
        if (!cmd.empty()) {
            keel::discard(gpu->submit_3d(ctx_id, ArrayRef<u32>(cmd.data(), cmd.size())));
            cmd.clear();
        }
        drain_deferred_unrefs();
    }

    void ensure_cmd_space(usize need_dwords) noexcept {
        if (cmd.size() + need_dwords > kMaxCmdDwords) {
            flush();
        }
    }

    void destroy_obj(u32 handle) noexcept {
        if (handle == 0u) return;
        ensure_cmd_space(2u);
        emit(virgl_cmd0(kCcmdDestroyObject, 0u, 1u));
        emit(handle);
    }

    void detach_and_unref(u32 res_id) noexcept {
        if (!gpu || res_id == 0u) return;
        flush();
        keel::discard(gpu->ctx_detach_resource(ctx_id, res_id));
        keel::discard(gpu->resource_unref(res_id));
    }

    [[nodiscard]] u32 create_res3d(u32 target, u32 fmt, u32 bind, u32 w, u32 h, u32 last_level = 0u) noexcept {
        if (!gpu) return 0u;
        const u32 rid = gpu->alloc_resource_id();
        VirtioGpuResourceCreate3d c3d{};
        c3d.resource_id = rid;
        c3d.target = target;
        c3d.format = fmt;
        c3d.bind = bind;
        c3d.width = (w > 0u) ? w : 1u;
        c3d.height = (h > 0u) ? h : 1u;
        c3d.depth = 1u;
        c3d.array_size = 1u;
        c3d.last_level = last_level;
        c3d.nr_samples = 0u;
        if (gpu->resource_create_3d(c3d).is_err()) {
            return 0u;
        }
        if (gpu->ctx_attach_resource(ctx_id, rid).is_err()) {
            keel::discard(gpu->resource_unref(rid));
            return 0u;
        }
        return rid;
    }

    void upload_bytes_3d(u32 res_id, u32 level, u32 x, u32 y, u32 w, u32 h,
                         const void* src, usize byte_len, u32 stride, u32 raw_row) noexcept {
        if (!gpu || res_id == 0u || !src || byte_len == 0u || w == 0u || h == 0u || raw_row == 0u) return;

        // Fast in-order inline write for 1D and 2D texture uploads (incl. odd-sized R8 glyphs)
        const usize tight_bytes = as<usize>(raw_row) * as<usize>(h);
        if (tight_bytes <= kInlineWriteMaxBytes && stride >= raw_row && raw_row <= kInlineWriteChunkBytes) {
            const u32 max_rows = as<u32>(kInlineWriteChunkBytes / as<usize>(raw_row));
            const u8* s8 = static_cast<const u8*>(src);
            u32 row = 0u;
            while (row < h) {
                const u32 chunk_rows = (h - row > max_rows) ? max_rows : (h - row);
                const usize chunk_bytes = as<usize>(raw_row) * as<usize>(chunk_rows);
                const u32 dwords = as<u32>((chunk_bytes + 3u) / 4u);
                ensure_cmd_space(12u + dwords);
                emit(virgl_cmd0(kCcmdResourceInlineWrite, 0u, 11u + dwords));
                emit(res_id);
                emit(level);
                emit(0u);      // usage
                emit(raw_row); // tight row stride
                emit(0u);      // layer_stride
                emit(x);
                emit(y + row);
                emit(0u);      // z
                emit(w);
                emit(chunk_rows);
                emit(1u);      // d
                const usize start = cmd.size();
                cmd.resize(start + dwords, 0u);
                u8* dst = reinterpret_cast<u8*>(cmd.data() + start);
                const u8* chunk_src = s8 + as<usize>(row) * as<usize>(stride);
                if (stride == raw_row) {
                    mem_copy(dst, chunk_src, chunk_bytes);
                } else {
                    for (u32 r = 0u; r < chunk_rows; ++r) {
                        mem_copy(dst + as<usize>(r) * as<usize>(raw_row),
                                 chunk_src + as<usize>(r) * as<usize>(stride),
                                 raw_row);
                    }
                }
                row += chunk_rows;
            }
            return;
        }

        // Large uploads use DMA staging + TRANSFER_TO_HOST_3D (flush cmd first for strict order!)
        flush();
        if (!staging_dma.is_valid() || byte_len > kStagingDmaBytes) {
            // Chunk row-by-row for oversized 2D uploads
            if (h > 1u && stride > 0u && stride <= kStagingDmaBytes) {
                const u32 max_rows = as<u32>(kStagingDmaBytes / stride);
                u32 row = 0u;
                while (row < h) {
                    const u32 chunk_rows = (h - row > max_rows) ? max_rows : (h - row);
                    const usize chunk_bytes = as<usize>(chunk_rows) * stride;
                    upload_bytes_3d(res_id, level, x, y + row, w, chunk_rows,
                                    static_cast<const u8*>(src) + as<usize>(row) * stride,
                                    chunk_bytes, stride, raw_row);
                    row += chunk_rows;
                }
            }
            return;
        }

        mem_copy(staging_dma.virt(), src, byte_len);
        dma_wmb();
        VirtioGpuMemEntry me{};
        me.addr = staging_dma.phys();
        me.length = as<u32>(byte_len);
        if (gpu->resource_attach_backing(res_id, ArrayRef<VirtioGpuMemEntry>(&me, 1u)).is_ok()) {
            keel::discard(gpu->transfer_to_host_3d(
                ctx_id, res_id, level, VirtioGpuBox{x, y, 0u, w, h, 1u}, 0u, stride, 0u
            ));
            keel::discard(gpu->resource_detach_backing(res_id));
        }
    }

    void upload_buffer_data(u32 res_id, usize offset, const void* src, usize byte_len) noexcept {
        if (!gpu || res_id == 0u || !src || byte_len == 0u) return;
        if (byte_len <= kInlineWriteMaxBytes) {
            const u8* s8 = static_cast<const u8*>(src);
            usize done = 0u;
            while (done < byte_len) {
                const usize rem = byte_len - done;
                const usize chunk = (rem > kInlineWriteChunkBytes) ? kInlineWriteChunkBytes : rem;
                const u32 dwords = as<u32>((chunk + 3u) / 4u);
                ensure_cmd_space(12u + dwords);
                emit(virgl_cmd0(kCcmdResourceInlineWrite, 0u, 11u + dwords));
                emit(res_id);
                emit(0u);
                emit(0u);
                emit(0u);
                emit(0u);
                emit(as<u32>(offset + done));
                emit(0u);
                emit(0u);
                emit(as<u32>(chunk));
                emit(1u);
                emit(1u);
                const usize start = cmd.size();
                cmd.resize(start + dwords, 0u);
                mem_copy(cmd.data() + start, s8 + done, chunk);
                done += chunk;
            }
            return;
        }
        flush();
        if (!staging_dma.is_valid()) return;
        // For offset > 0 or large buffers, copy chunks via staging DMA + transfer_to_host_3d
        usize done = 0u;
        while (done < byte_len) {
            const usize rem = byte_len - done;
            const usize chunk = (rem > kStagingDmaBytes) ? kStagingDmaBytes : rem;
            mem_copy(staging_dma.virt(), static_cast<const u8*>(src) + done, chunk);
            dma_wmb();
            VirtioGpuMemEntry me{};
            me.addr = staging_dma.phys();
            me.length = as<u32>(chunk);
            if (gpu->resource_attach_backing(res_id, ArrayRef<VirtioGpuMemEntry>(&me, 1u)).is_ok()) {
                // Transfer chunk into buffer at byte offset `offset + done`.
                keel::discard(gpu->transfer_to_host_3d(
                    ctx_id, res_id, 0u, VirtioGpuBox{as<u32>(offset + done), 0u, 0u, as<u32>(chunk), 1u, 1u}, 0u, 0u, 0u
                ));
                keel::discard(gpu->resource_detach_backing(res_id));
            }
            done += chunk;
        }
    }

    u32 create_surface(u32 res_id, u32 fmt, u32 level = 0u) noexcept {
        const u32 h = alloc_handle();
        ensure_cmd_space(6u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjSurface, 5u));
        emit(h);
        emit(res_id);
        emit(fmt);
        emit(level);
        emit(0u);
        return h;
    }

    u32 create_sampler_view(u32 res_id, u32 fmt, u32 last_level = 0u) noexcept {
        const u32 h = alloc_handle();
        ensure_cmd_space(7u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjSamplerView, 6u));
        emit(h);
        emit(res_id);
        emit(fmt | (kPipeTexture2d << 24u));
        emit(0u);
        emit(last_level << 8u);
        emit(kPipeSwizzleIdentity);
        return h;
    }

    u32 get_or_create_blend_cso() noexcept {
        u32 cm = 0u;
        if (color_mask[0]) cm |= 1u;
        if (color_mask[1]) cm |= 2u;
        if (color_mask[2]) cm |= 4u;
        if (color_mask[3]) cm |= 8u;
        const u32 sr = map_blend_factor(blend_src_rgb);
        const u32 dr = map_blend_factor(blend_dst_rgb);
        const u32 sa = map_blend_factor(blend_src_a);
        const u32 da = map_blend_factor(blend_dst_a);
        const u32 s2 = (blend_en ? 1u : 0u) |
                       (kPipeBlendAdd << 1u) |
                       (sr << 4u) |
                       (dr << 9u) |
                       (kPipeBlendAdd << 14u) |
                       (sa << 17u) |
                       (da << 22u) |
                       (cm << 27u);
        const u64 key = as<u64>(s2);
        if (u32* found = blend_cso.get(key)) return *found;
        const u32 h = alloc_handle();
        ensure_cmd_space(12u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjBlend, 11u));
        emit(h);
        emit(0u); // S0
        emit(0u); // S1
        emit(s2); // S2[0]
        for (u32 i = 1u; i < 8u; ++i) emit(0u);
        blend_cso.put(key, h);
        return h;
    }

    u32 get_or_create_rast_cso() noexcept {
        const u32 s0 = (1u << 1u) | // depth_clip
                       ((scissor_en ? 1u : 0u) << 14u) |
                       (1u << 15u) | // front_ccw
                       (1u << 29u);  // half_pixel_center
        const u64 key = as<u64>(s0);
        if (u32* found = rast_cso.get(key)) return *found;
        const u32 h = alloc_handle();
        ensure_cmd_space(10u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjRasterizer, 9u));
        emit(h);
        emit(s0);
        emit(f32_bits(1.0f)); // point_size
        emit(0u);             // sprite_coord_enable
        emit(0u);             // S3
        emit(f32_bits(1.0f)); // line_width
        emit(0u);             // offset_units
        emit(0u);             // offset_scale
        emit(0u);             // offset_clamp
        rast_cso.put(key, h);
        return h;
    }

    u32 get_or_create_dsa_cso() noexcept {
        const u32 s0 = (depth_en ? 1u : 0u) |
                       ((depth_write ? 1u : 0u) << 1u) |
                       (map_gl_func(depth_func) << 2u);
        const u32 sf = map_gl_func(stencil_func);
        const u32 s1 = (stencil_en ? 1u : 0u) |
                       (sf << 1u) |
                       (map_stencil_op(stencil_front_sfail) << 4u) |
                       (map_stencil_op(stencil_front_dppass) << 7u) |
                       (map_stencil_op(stencil_front_dpfail) << 10u) |
                       ((stencil_valuemask & 0xFFu) << 13u) |
                       ((stencil_writemask & 0xFFu) << 21u);
        const u32 s2 = (stencil_en ? 1u : 0u) |
                       (sf << 1u) |
                       (map_stencil_op(stencil_back_sfail) << 4u) |
                       (map_stencil_op(stencil_back_dppass) << 7u) |
                       (map_stencil_op(stencil_back_dpfail) << 10u) |
                       ((stencil_valuemask & 0xFFu) << 13u) |
                       ((stencil_writemask & 0xFFu) << 21u);
        const u64 key = (as<u64>(s0) << 40u) ^ (as<u64>(s1) << 16u) ^ as<u64>(s2);
        if (u32* found = dsa_cso.get(key)) return *found;
        const u32 h = alloc_handle();
        ensure_cmd_space(6u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjDsa, 5u));
        emit(h);
        emit(s0);
        emit(s1);
        emit(s2);
        emit(0u); // alpha_ref
        dsa_cso.put(key, h);
        return h;
    }

    u32 get_or_create_sampler_cso(const TextureObj& tex) noexcept {
        const u32 ws = (tex.wrap_s == kGlClampToEdge) ? kPipeTexWrapClampToEdge : kPipeTexWrapRepeat;
        const u32 wt = (tex.wrap_t == kGlClampToEdge) ? kPipeTexWrapClampToEdge : kPipeTexWrapRepeat;
        const u32 mag = (tex.mag_filter == kGlNearest) ? kPipeTexFilterNearest : kPipeTexFilterLinear;
        u32 minf = kPipeTexFilterLinear;
        u32 mipf = kPipeTexMipNone;
        if (tex.min_filter == kGlNearest) {
            minf = kPipeTexFilterNearest;
            mipf = kPipeTexMipNone;
        } else if (tex.min_filter == kGlLinearMipmapLinear) {
            minf = kPipeTexFilterLinear;
            mipf = kPipeTexMipLinear;
        }
        const u32 s0 = ws | (wt << 3u) | (kPipeTexWrapClampToEdge << 6u) |
                       (minf << 9u) | (mipf << 11u) | (mag << 13u);
        const u64 key = as<u64>(s0) | (tex.has_mip_storage ? (1ULL << 32u) : 0ULL);
        if (u32* found = samp_cso.get(key)) return *found;
        const u32 h = alloc_handle();
        ensure_cmd_space(10u);
        emit(virgl_cmd0(kCcmdCreateObject, kObjSamplerState, 9u));
        emit(h);
        emit(s0);
        emit(0u);
        emit(0u);
        emit(f32_bits(tex.has_mip_storage ? 12.0f : 0.0f));
        emit(0u); emit(0u); emit(0u); emit(0u);
        samp_cso.put(key, h);
        return h;
    }

    void sync_framebuffer_state() noexcept {
        if (!fb_dirty) return;
        fb_dirty = false;
        u32 csurf = fbo0_color_surf;
        u32 zsurf = fbo0_ds_surf;
        if (cur_draw_fbo != 0u) {
            if (auto* f = fbos.get(cur_draw_fbo)) {
                csurf = f->color_surf;
                zsurf = f->ds_surf;
            }
        }
        ensure_cmd_space(4u);
        emit(virgl_cmd0(kCcmdSetFramebufferState, 0u, 3u));
        emit(1u);
        emit(zsurf);
        emit(csurf);
        vp_sc_dirty = true;
    }

    void sync_viewport_and_scissor() noexcept {
        if (!vp_sc_dirty) return;
        vp_sc_dirty = false;
        const bool top_down = (cur_draw_fbo == 0u);
        u32 fbh = fbo0_h;
        if (!top_down) {
            if (auto* f = fbos.get(cur_draw_fbo)) fbh = f->height;
        }
        const f32 w = as<f32>(vp_w > 0 ? vp_w : 1);
        const f32 h = as<f32>(vp_h > 0 ? vp_h : 1);
        const f32 cx = as<f32>(vp_x) + w * 0.5f;
        const f32 cy = top_down ? (as<f32>(fbh) - (as<f32>(vp_y) + h * 0.5f)) : (as<f32>(vp_y) + h * 0.5f);
        const f32 sy = top_down ? (-h * 0.5f) : (h * 0.5f);

        ensure_cmd_space(12u);
        emit(virgl_cmd0(kCcmdSetViewportState, 0u, 7u));
        emit(0u);
        emit(f32_bits(w * 0.5f));
        emit(f32_bits(sy));
        emit(f32_bits(0.5f));
        emit(f32_bits(cx));
        emit(f32_bits(cy));
        emit(f32_bits(0.5f));

        i32 minx = sc_x;
        i32 maxx = sc_x + sc_w;
        i32 miny = sc_y;
        i32 maxy = sc_y + sc_h;
        if (top_down) {
            miny = as<i32>(fbh) - (sc_y + sc_h);
            maxy = as<i32>(fbh) - sc_y;
        }
        if (minx < 0) minx = 0;
        if (miny < 0) miny = 0;
        if (maxx < minx) maxx = minx;
        if (maxy < miny) maxy = miny;
        if (minx > 65535) minx = 65535;
        if (miny > 65535) miny = 65535;
        if (maxx > 65535) maxx = 65535;
        if (maxy > 65535) maxy = 65535;

        emit(virgl_cmd0(kCcmdSetScissorState, 0u, 3u));
        emit(0u);
        emit(as<u32>(minx) | (as<u32>(miny) << 16u));
        emit(as<u32>(maxx) | (as<u32>(maxy) << 16u));
    }

    void sync_draw_state(ProgramObj& prog, VaoObj& vao) noexcept {
        sync_framebuffer_state();
        sync_viewport_and_scissor();

        const u32 bh = get_or_create_blend_cso();
        if (bh != bound_blend_cso) {
            ensure_cmd_space(2u);
            emit(virgl_cmd0(kCcmdBindObject, kObjBlend, 1u));
            emit(bh);
            bound_blend_cso = bh;
        }
        const u32 rh = get_or_create_rast_cso();
        if (rh != bound_rast_cso) {
            ensure_cmd_space(2u);
            emit(virgl_cmd0(kCcmdBindObject, kObjRasterizer, 1u));
            emit(rh);
            bound_rast_cso = rh;
        }
        const u32 dh = get_or_create_dsa_cso();
        if (dh != bound_dsa_cso) {
            ensure_cmd_space(2u);
            emit(virgl_cmd0(kCcmdBindObject, kObjDsa, 1u));
            emit(dh);
            bound_dsa_cso = dh;
        }
        ensure_cmd_space(7u);
        emit(virgl_cmd0(kCcmdSetStencilRef, 0u, 1u));
        const u32 sr = as<u32>(stencil_ref) & 0xFFu;
        emit(sr | (sr << 8u));
        emit(virgl_cmd0(kCcmdSetBlendColor, 0u, 4u));
        emit(f32_bits(blend_color[0]));
        emit(f32_bits(blend_color[1]));
        emit(f32_bits(blend_color[2]));
        emit(f32_bits(blend_color[3]));

        if (prog.vs_handle != bound_vs_handle) {
            ensure_cmd_space(3u);
            emit(virgl_cmd0(kCcmdBindShader, 0u, 2u));
            emit(prog.vs_handle);
            emit(kPipeShaderVertex);
            bound_vs_handle = prog.vs_handle;
        }
        if (prog.fs_handle != bound_fs_handle) {
            ensure_cmd_space(3u);
            emit(virgl_cmd0(kCcmdBindShader, 0u, 2u));
            emit(prog.fs_handle);
            emit(kPipeShaderFragment);
            bound_fs_handle = prog.fs_handle;
        }

        // Upload constant buffers
        if (!prog.vs_cbuf.empty()) {
            const u32 nw = as<u32>(prog.vs_cbuf.size());
            ensure_cmd_space(3u + nw);
            emit(virgl_cmd0(kCcmdSetConstantBuffer, 0u, 2u + nw));
            emit(kPipeShaderVertex);
            emit(0u);
            for (u32 w : prog.vs_cbuf) emit(w);
            prog.vs_cbuf_dirty = false;
        }
        if (!prog.fs_cbuf.empty()) {
            const u32 nw = as<u32>(prog.fs_cbuf.size());
            ensure_cmd_space(3u + nw);
            emit(virgl_cmd0(kCcmdSetConstantBuffer, 0u, 2u + nw));
            emit(kPipeShaderFragment);
            emit(0u);
            for (u32 w : prog.fs_cbuf) emit(w);
            prog.fs_cbuf_dirty = false;
        }

        // Bind sampler views & states for VS & FS
        auto bind_samplers = [&](u32 stage_pipe, u32 count, const i32* map_unit) {
            if (count == 0u || count > kMaxSamplerSlots) return;
            u32 views[kMaxSamplerSlots]{};
            u32 states[kMaxSamplerSlots]{};
            for (u32 s = 0u; s < count; ++s) {
                const i32 u = map_unit[s];
                if (u >= 0 && as<usize>(u) < kMaxTexUnits) {
                    const u32 tid = bound_tex[u];
                    if (auto* t = textures.get(tid)) {
                        views[s] = t->sview_handle;
                        states[s] = get_or_create_sampler_cso(*t);
                    }
                }
            }
            ensure_cmd_space(6u + count * 2u);
            emit(virgl_cmd0(kCcmdSetSamplerViews, 0u, 2u + count));
            emit(stage_pipe);
            emit(0u);
            for (u32 s = 0u; s < count; ++s) emit(views[s]);
            emit(virgl_cmd0(kCcmdBindSamplerStates, 0u, 2u + count));
            emit(stage_pipe);
            emit(0u);
            for (u32 s = 0u; s < count; ++s) emit(states[s]);
        };
        bind_samplers(kPipeShaderVertex, prog.vs_tgsi.sampler_count, prog.vs_sampler_to_texunit);
        bind_samplers(kPipeShaderFragment, prog.fs_tgsi.sampler_count, prog.fs_sampler_to_texunit);

        // Bind vertex elements & vertex buffers matching active VS inputs (0-attrib emptyVao shaders bind VE handle 0)
        const u32 n_in = as<u32>(prog.vs_tgsi.attribs.size());
        if (n_in == 0u) {
            if (bound_ve_cso != 0u) {
                ensure_cmd_space(2u);
                emit(virgl_cmd0(kCcmdBindObject, kObjVertexElements, 1u));
                emit(0u);
                bound_ve_cso = 0u;
            }
            if (bound_num_vbs != 0u) {
                ensure_cmd_space(1u);
                emit(virgl_cmd0(kCcmdSetVertexBuffers, 0u, 0u));
                bound_num_vbs = 0u;
            }
        } else {
            u64 vhash = 14695981039346656037ULL;
            for (u32 i = 0u; i < n_in; ++i) {
                const u32 loc = prog.vs_tgsi.attribs[i].location;
                const VertexAttribState& va = (loc < kMaxVertexAttribs) ? vao.attribs[loc] : VertexAttribState{};
                const u32 fmt = vertex_fmt_exact(va.size, va.type, va.normalized);
                const u32 stride_u = (va.stride > 0) ? as<u32>(va.stride) : 16u;
                const u32 elem_off = as<u32>(va.offset % as<usize>(stride_u));
                vhash = (vhash ^ as<u64>(elem_off)) * 1099511628211ULL;
                vhash = (vhash ^ as<u64>(va.divisor)) * 1099511628211ULL;
                vhash = (vhash ^ as<u64>(fmt)) * 1099511628211ULL;
                vhash = (vhash ^ as<u64>(i)) * 1099511628211ULL;
            }
            u32 veh = 0u;
            if (u32* f = ve_cso.get(vhash)) {
                veh = *f;
            } else {
                veh = alloc_handle();
                ensure_cmd_space(2u + n_in * 4u);
                emit(virgl_cmd0(kCcmdCreateObject, kObjVertexElements, 1u + n_in * 4u));
                emit(veh);
                for (u32 i = 0u; i < n_in; ++i) {
                    const u32 loc = prog.vs_tgsi.attribs[i].location;
                    const VertexAttribState& va = (loc < kMaxVertexAttribs) ? vao.attribs[loc] : VertexAttribState{};
                    const u32 fmt = vertex_fmt_exact(va.size, va.type, va.normalized);
                    const u32 stride_u = (va.stride > 0) ? as<u32>(va.stride) : 16u;
                    const u32 elem_off = as<u32>(va.offset % as<usize>(stride_u));
                    emit(elem_off);
                    emit(va.divisor);
                    emit(i);
                    emit(fmt);
                }
                ve_cso.put(vhash, veh);
            }
            if (veh != bound_ve_cso) {
                ensure_cmd_space(2u);
                emit(virgl_cmd0(kCcmdBindObject, kObjVertexElements, 1u));
                emit(veh);
                bound_ve_cso = veh;
            }

            ensure_cmd_space(1u + n_in * 3u);
            emit(virgl_cmd0(kCcmdSetVertexBuffers, 0u, n_in * 3u));
            for (u32 i = 0u; i < n_in; ++i) {
                const u32 loc = prog.vs_tgsi.attribs[i].location;
                const VertexAttribState& va = (loc < kMaxVertexAttribs) ? vao.attribs[loc] : VertexAttribState{};
                const u32 stride_u = (va.stride > 0) ? as<u32>(va.stride) : 16u;
                const u32 elem_off = as<u32>(va.offset % as<usize>(stride_u));
                u32 res_id = 0u;
                usize base_off = 0u;
                if (auto* b = buffers.get(va.buffer_id)) {
                    res_id = b->res_id;
                    base_off = b->active_offset;
                }
                const u32 buf_off = as<u32>(base_off + (va.offset - as<usize>(elem_off)));
                emit(stride_u);
                emit(buf_off);
                emit(res_id);
            }
            bound_num_vbs = n_in;
        }
    }
};

// ============================================================================
// Lifecycle
// ============================================================================

VirglGlEs3Context::~VirglGlEs3Context() noexcept {
    shutdown();
}

Error VirglGlEs3Context::init(PageBitmapAllocator& pages, VirtioGpuDevice& gpu, u32 ctx_id) noexcept {
    shutdown();
    if (!gpu.is_initialized() || !gpu.has_virgl() || !gpu.is_scanout_3d()) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const Error ce = gpu.ctx_create(ctx_id, "keel-gles3");
    if (ce.is_err()) return ce;
    const Error ae = gpu.ctx_attach_resource(ctx_id, gpu.scanout_resource_id());
    if (ae.is_err()) {
        keel::discard(gpu.ctx_destroy(ctx_id));
        return ae;
    }

    auto impl = make_unique<Impl>();
    impl->pages = &pages;
    impl->gpu = &gpu;
    impl->ctx_id = ctx_id;
    impl->fbo0_w = gpu.width();
    impl->fbo0_h = gpu.height();
    impl->fbo0_fmt = gpu.scanout_format();
    impl->vp_w = as<i32>(gpu.width());
    impl->vp_h = as<i32>(gpu.height());
    impl->sc_w = as<i32>(gpu.width());
    impl->sc_h = as<i32>(gpu.height());

    auto st_r = DmaBuffer::alloc(pages, kStagingDmaPages, 1u);
    if (st_r.is_err()) {
        keel::discard(gpu.ctx_detach_resource(ctx_id, gpu.scanout_resource_id()));
        keel::discard(gpu.ctx_destroy(ctx_id));
        return st_r.error();
    }
    impl->staging_dma = keel::move(st_r.value());
    impl->cmd.reserve(32768u);

    impl->fbo0_color_surf = impl->create_surface(gpu.scanout_resource_id(), impl->fbo0_fmt, 0u);
    impl->ds_fmt = pick_ds_format(gpu.virgl_caps_bytes(), impl->ds_has_stencil);
    if (impl->ds_fmt != 0u) {
        impl->fbo0_ds_res = impl->create_res3d(
            kPipeTexture2d, impl->ds_fmt, kPipeBindDepthStencil, impl->fbo0_w, impl->fbo0_h, 0u
        );
        if (impl->fbo0_ds_res != 0u) {
            impl->fbo0_ds_surf = impl->create_surface(impl->fbo0_ds_res, impl->ds_fmt, 0u);
        }
    }
    impl->fb_dirty = true;
    impl->vp_sc_dirty = true;
    impl->flush();

    m_impl = keel::move(impl);
    m_ctx_id = ctx_id;
    m_initialized = true;
    return Error::ok();
}

void VirglGlEs3Context::shutdown() noexcept {
    if (!m_impl) return;
    if (g_current_ctx == this) {
        g_current_ctx = nullptr;
        g_current_impl = nullptr;
    }
    m_impl->flush();
    for (const auto& e : m_impl->programs) {
        if (e.value.vs_handle != 0u) m_impl->destroy_obj(e.value.vs_handle);
        if (e.value.fs_handle != 0u) m_impl->destroy_obj(e.value.fs_handle);
    }
    for (const auto& e : m_impl->fbos) {
        if (e.value.color_surf != 0u) m_impl->destroy_obj(e.value.color_surf);
        if (e.value.ds_surf != 0u) m_impl->destroy_obj(e.value.ds_surf);
    }
    for (const auto& e : m_impl->textures) {
        if (e.value.sview_handle != 0u) m_impl->destroy_obj(e.value.sview_handle);
        if (e.value.res_id != 0u) m_impl->deferred_unref_res.push_back(e.value.res_id);
    }
    for (const auto& e : m_impl->rbos) {
        if (e.value.res_id != 0u) m_impl->deferred_unref_res.push_back(e.value.res_id);
    }
    for (const auto& e : m_impl->buffers) {
        for (u32 k = 0u; k < kBufferRingSlots; ++k) {
            if (e.value.ring_res[k] != 0u) m_impl->deferred_unref_res.push_back(e.value.ring_res[k]);
        }
    }
    for (const auto& e : m_impl->blend_cso) m_impl->destroy_obj(e.value);
    for (const auto& e : m_impl->rast_cso) m_impl->destroy_obj(e.value);
    for (const auto& e : m_impl->dsa_cso) m_impl->destroy_obj(e.value);
    for (const auto& e : m_impl->samp_cso) m_impl->destroy_obj(e.value);
    for (const auto& e : m_impl->ve_cso) m_impl->destroy_obj(e.value);
    if (m_impl->fbo0_ds_surf != 0u) m_impl->destroy_obj(m_impl->fbo0_ds_surf);
    if (m_impl->fbo0_color_surf != 0u) m_impl->destroy_obj(m_impl->fbo0_color_surf);
    if (m_impl->fbo0_ds_res != 0u) m_impl->deferred_unref_res.push_back(m_impl->fbo0_ds_res);
    m_impl->flush();
    if (m_impl->gpu) {
        keel::discard(m_impl->gpu->ctx_detach_resource(m_ctx_id, m_impl->gpu->scanout_resource_id()));
        keel::discard(m_impl->gpu->ctx_destroy(m_ctx_id));
    }
    m_impl.reset();
    m_initialized = false;
}

void VirglGlEs3Context::make_current() noexcept {
    g_current_ctx = this;
    g_current_impl = m_impl.get();
}

VirglGlEs3Context* VirglGlEs3Context::current() noexcept {
    return g_current_ctx;
}

void VirglGlEs3Context::flush() noexcept {
    if (m_impl) m_impl->flush();
}

void VirglGlEs3Context::swap_buffers() noexcept {
    if (!m_impl || !m_impl->gpu) return;
    m_impl->flush();
    keel::discard(m_impl->gpu->resource_flush(
        m_impl->gpu->scanout_resource_id(), 0u, 0u, m_impl->fbo0_w, m_impl->fbo0_h
    ));
    ++m_impl->frame_serial;
}

Error VirglGlEs3Context::gles_readback_scanout() noexcept {
    if (!m_initialized || !m_impl || !m_impl->gpu) {
        return Error{ErrorCode::NotSupported, 0};
    }
    m_impl->flush();
    return m_impl->gpu->readback_scanout_to_dma(m_ctx_id);
}

Error VirglGlEs3Context::resize_fbo0(u32 old_scanout_res_id, u32 new_w, u32 new_h) noexcept {
    if (!m_initialized || !m_impl || !m_impl->gpu || new_w == 0u || new_h == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_impl->flush();
    if (m_impl->fbo0_color_surf != 0u) {
        m_impl->destroy_obj(m_impl->fbo0_color_surf);
        m_impl->fbo0_color_surf = 0u;
    }
    if (m_impl->fbo0_ds_surf != 0u) {
        m_impl->destroy_obj(m_impl->fbo0_ds_surf);
        m_impl->fbo0_ds_surf = 0u;
    }
    if (m_impl->fbo0_ds_res != 0u) {
        m_impl->deferred_unref_res.push_back(m_impl->fbo0_ds_res);
        m_impl->fbo0_ds_res = 0u;
    }
    if (old_scanout_res_id != 0u && old_scanout_res_id != m_impl->gpu->scanout_resource_id()) {
        m_impl->deferred_unref_res.push_back(old_scanout_res_id);
    }
    m_impl->flush();

    const u32 new_res = m_impl->gpu->scanout_resource_id();
    const Error ae = m_impl->gpu->ctx_attach_resource(m_ctx_id, new_res);
    if (ae.is_err()) {
        return ae;
    }
    m_impl->fbo0_fmt = m_impl->gpu->scanout_format();
    m_impl->fbo0_w = new_w;
    m_impl->fbo0_h = new_h;
    m_impl->fbo0_color_surf = m_impl->create_surface(new_res, m_impl->fbo0_fmt, 0u);
    if (m_impl->ds_fmt != 0u) {
        m_impl->fbo0_ds_res = m_impl->create_res3d(
            kPipeTexture2d, m_impl->ds_fmt, kPipeBindDepthStencil, new_w, new_h, 0u
        );
        if (m_impl->fbo0_ds_res != 0u) {
            m_impl->fbo0_ds_surf = m_impl->create_surface(m_impl->fbo0_ds_res, m_impl->ds_fmt, 0u);
        }
    }
    m_impl->vp_x = 0;
    m_impl->vp_y = 0;
    m_impl->vp_w = as<i32>(new_w);
    m_impl->vp_h = as<i32>(new_h);
    m_impl->sc_x = 0;
    m_impl->sc_y = 0;
    m_impl->sc_w = as<i32>(new_w);
    m_impl->sc_h = as<i32>(new_h);
    m_impl->fb_dirty = true;
    m_impl->vp_sc_dirty = true;
    m_impl->flush();
    return Error::ok();
}

// ============================================================================
// GLES 3.0 Entry-Point Thunks
// ============================================================================

namespace {

[[nodiscard]] inline VirglGlEs3Context::Impl* cur_impl() noexcept {
    return g_current_impl;
}

const u8* gl_GetString(u32 name) {
    if (name == kGlVersion) return reinterpret_cast<const u8*>("OpenGL ES 3.0 KeelBare-VirGL");
    if (name == kGlRenderer) return reinterpret_cast<const u8*>("VirtIO-GPU VirGL 3D");
    if (name == kGlVendor) return reinterpret_cast<const u8*>("KeelBare");
    return reinterpret_cast<const u8*>("");
}

u32 gl_GetError() {
    auto* s = cur_impl();
    if (!s) return 0u;
    const u32 e = s->last_err;
    s->last_err = 0u;
    return e;
}

void gl_GetIntegerv(u32 pname, i32* data) {
    if (!data) return;
    auto* s = cur_impl();
    if (pname == kGlStencilBits) {
        *data = (s && s->fbo0_ds_surf != 0u && s->ds_has_stencil) ? 8 : 0;
    } else if (pname == kGlSamples || pname == kGlMaxSamples) {
        *data = 0;
    } else {
        *data = 0;
    }
}

void gl_GetFramebufferAttachmentParameteriv(u32, u32, u32 pname, i32* params) {
    if (!params) return;
    auto* s = cur_impl();
    if (pname == 0x8217u) *params = (s && s->fbo0_ds_surf != 0u && s->ds_has_stencil) ? 8 : 0;
    else *params = 0;
}

void gl_Viewport(i32 x, i32 y, i32 w, i32 h) {
    if (auto* s = cur_impl()) {
        s->vp_x = x; s->vp_y = y; s->vp_w = w; s->vp_h = h;
        s->vp_sc_dirty = true;
    }
}

void gl_Scissor(i32 x, i32 y, i32 w, i32 h) {
    if (auto* s = cur_impl()) {
        s->sc_x = x; s->sc_y = y; s->sc_w = w; s->sc_h = h;
        s->vp_sc_dirty = true;
    }
}

void gl_Enable(u32 cap) {
    auto* s = cur_impl();
    if (!s) return;
    if (cap == kGlBlend) s->blend_en = true;
    else if (cap == kGlScissorTest) s->scissor_en = true;
    else if (cap == kGlDepthTest) s->depth_en = true;
    else if (cap == kGlStencilTest) s->stencil_en = true;
}

void gl_Disable(u32 cap) {
    auto* s = cur_impl();
    if (!s) return;
    if (cap == kGlBlend) s->blend_en = false;
    else if (cap == kGlScissorTest) s->scissor_en = false;
    else if (cap == kGlDepthTest) s->depth_en = false;
    else if (cap == kGlStencilTest) s->stencil_en = false;
}

void gl_ClearColor(f32 r, f32 g, f32 b, f32 a) {
    if (auto* s = cur_impl()) {
        s->clear_color[0] = r; s->clear_color[1] = g; s->clear_color[2] = b; s->clear_color[3] = a;
    }
}

void gl_ClearDepthf(f32 d) {
    if (auto* s = cur_impl()) s->clear_depth = as<f64>(d);
}

void gl_ClearDepth(f64 d) {
    if (auto* s = cur_impl()) s->clear_depth = d;
}

void gl_ClearStencil(i32 v) {
    if (auto* s = cur_impl()) s->clear_stencil = v;
}

void gl_Clear(u32 mask) {
    auto* s = cur_impl();
    if (!s) return;
    s->sync_framebuffer_state();
    s->sync_viewport_and_scissor();
    const u32 rh = s->get_or_create_rast_cso();
    if (rh != s->bound_rast_cso) {
        s->ensure_cmd_space(2u);
        s->emit(virgl_cmd0(kCcmdBindObject, kObjRasterizer, 1u));
        s->emit(rh);
        s->bound_rast_cso = rh;
    }
    u32 bufs = 0u;
    if (mask & kGlColorBufferBit) bufs |= kPipeClearColor0;
    if (mask & kGlDepthBufferBit) bufs |= kPipeClearDepth;
    if (mask & kGlStencilBufferBit) bufs |= kPipeClearStencil;
    if (bufs == 0u) return;

    u32 d_lo = 0u, d_hi = 0u;
    mem_copy(&d_lo, &s->clear_depth, 4u);
    mem_copy(&d_hi, reinterpret_cast<const u8*>(&s->clear_depth) + 4u, 4u);

    s->ensure_cmd_space(9u);
    s->emit(virgl_cmd0(kCcmdClear, 0u, 8u));
    s->emit(bufs);
    s->emit(f32_bits(s->clear_color[0]));
    s->emit(f32_bits(s->clear_color[1]));
    s->emit(f32_bits(s->clear_color[2]));
    s->emit(f32_bits(s->clear_color[3]));
    s->emit(d_lo);
    s->emit(d_hi);
    s->emit(as<u32>(s->clear_stencil));
}

void gl_DepthFunc(u32 fn) {
    if (auto* s = cur_impl()) s->depth_func = fn;
}

void gl_DepthMask(u8 flag) {
    if (auto* s = cur_impl()) s->depth_write = (flag != 0u);
}

void gl_ColorMask(u8 r, u8 g, u8 b, u8 a) {
    if (auto* s = cur_impl()) {
        s->color_mask[0] = (r != 0u); s->color_mask[1] = (g != 0u);
        s->color_mask[2] = (b != 0u); s->color_mask[3] = (a != 0u);
    }
}

void gl_StencilFunc(u32 fn, i32 ref, u32 mask) {
    if (auto* s = cur_impl()) {
        s->stencil_func = fn;
        s->stencil_ref = ref;
        s->stencil_valuemask = mask;
    }
}

void gl_StencilOp(u32 sfail, u32 dpfail, u32 dppass) {
    if (auto* s = cur_impl()) {
        s->stencil_front_sfail = s->stencil_back_sfail = sfail;
        s->stencil_front_dpfail = s->stencil_back_dpfail = dpfail;
        s->stencil_front_dppass = s->stencil_back_dppass = dppass;
    }
}

void gl_StencilOpSeparate(u32 face, u32 sfail, u32 dpfail, u32 dppass) {
    auto* s = cur_impl();
    if (!s) return;
    if (face == kGlFront || face == 0x0408u) {
        s->stencil_front_sfail = sfail; s->stencil_front_dpfail = dpfail; s->stencil_front_dppass = dppass;
    }
    if (face == kGlBack || face == 0x0408u) {
        s->stencil_back_sfail = sfail; s->stencil_back_dpfail = dpfail; s->stencil_back_dppass = dppass;
    }
}

void gl_StencilMask(u32 mask) {
    if (auto* s = cur_impl()) s->stencil_writemask = mask;
}

void gl_BlendFuncSeparate(u32 srgb, u32 drgb, u32 sa, u32 da) {
    if (auto* s = cur_impl()) {
        s->blend_src_rgb = srgb; s->blend_dst_rgb = drgb;
        s->blend_src_a = sa; s->blend_dst_a = da;
    }
}

void gl_BlendColor(f32 r, f32 g, f32 b, f32 a) {
    if (auto* s = cur_impl()) {
        s->blend_color[0] = r; s->blend_color[1] = g; s->blend_color[2] = b; s->blend_color[3] = a;
    }
}

void gl_BlendEquation(u32) {}

void gl_PixelStorei(u32 pname, i32 param) {
    if (auto* s = cur_impl()) {
        if (pname == kGlUnpackAlignment && (param == 1 || param == 2 || param == 4 || param == 8)) {
            s->unpack_align = as<u32>(param);
        }
    }
}

// Shaders & Programs
u32 gl_CreateShader(u32 type) {
    auto* s = cur_impl();
    if (!s) return 0u;
    const u32 id = s->alloc_id();
    ShaderObj sh{};
    sh.stage = (type == kGlFragmentShader) ? kPipeShaderFragment : kPipeShaderVertex;
    s->shaders.put(id, keel::move(sh));
    return id;
}

void gl_ShaderSource(u32 shader, i32 count, const char* const* str, const i32* len) {
    auto* s = cur_impl();
    if (!s || !str || count <= 0) return;
    ShaderObj* sh = s->shaders.get(shader);
    if (!sh) return;
    sh->source.clear();
    for (i32 i = 0; i < count; ++i) {
        if (!str[i]) continue;
        if (len && len[i] >= 0) {
            sh->source.append(StringRef(str[i], as<usize>(len[i])));
        } else {
            usize n = 0u;
            while (str[i][n] != '\0') ++n;
            sh->source.append(StringRef(str[i], n));
        }
    }
}

void gl_CompileShader(u32 shader) {
    auto* s = cur_impl();
    if (!s) return;
    ShaderObj* sh = s->shaders.get(shader);
    if (!sh) return;
    const auto st = (sh->stage == kPipeShaderFragment) ? VirglShaderStage::Fragment : VirglShaderStage::Vertex;
    auto r = glsl_to_tgsi(st, sh->source.as_ref());
    if (r.is_ok()) {
        sh->translated = keel::move(r.value());
        sh->compiled = true;
        sh->info_log.clear();
    } else {
        sh->translated = VirglTranslatedShader{};
        sh->compiled = false;
        sh->info_log = String::from("GLSL-to-TGSI translation failed");
    }
}

void gl_GetShaderiv(u32 shader, u32 pname, i32* params) {
    if (!params) return;
    auto* s = cur_impl();
    ShaderObj* sh = s ? s->shaders.get(shader) : nullptr;
    if (pname == kGlCompileStatus) *params = (sh && sh->compiled) ? 1 : 0;
    else if (pname == 0x8B84u) *params = sh ? as<i32>(sh->info_log.size() + 1u) : 0;
    else *params = 0;
}

void gl_GetShaderInfoLog(u32 shader, i32 max_len, i32* out_len, char* buf) {
    auto* s = cur_impl();
    ShaderObj* sh = s ? s->shaders.get(shader) : nullptr;
    if (!buf || max_len <= 0) return;
    const usize n = sh ? ((sh->info_log.size() < as<usize>(max_len - 1)) ? sh->info_log.size() : as<usize>(max_len - 1)) : 0u;
    if (n > 0u) mem_copy(buf, sh->info_log.data(), n);
    buf[n] = '\0';
    if (out_len) *out_len = as<i32>(n);
}

void gl_DeleteShader(u32 shader) {
    if (auto* s = cur_impl()) s->shaders.remove(shader);
}

u32 gl_CreateProgram() {
    auto* s = cur_impl();
    if (!s) return 0u;
    const u32 id = s->alloc_id();
    s->programs.put(id, ProgramObj{});
    return id;
}

void gl_AttachShader(u32 program, u32 shader) {
    auto* s = cur_impl();
    if (!s) return;
    ProgramObj* p = s->programs.get(program);
    ShaderObj* sh = s->shaders.get(shader);
    if (!p || !sh) return;
    if (sh->stage == kPipeShaderVertex) p->vs_id = shader;
    else p->fs_id = shader;
}

void gl_LinkProgram(u32 program) {
    auto* s = cur_impl();
    if (!s) return;
    ProgramObj* p = s->programs.get(program);
    if (!p) return;
    ShaderObj* vs = s->shaders.get(p->vs_id);
    ShaderObj* fs = s->shaders.get(p->fs_id);
    if (!vs || !fs || !vs->compiled || !fs->compiled) {
        p->linked = false;
        p->info_log = String::from("Missing compiled VS or FS");
        return;
    }

    VirglTranslatedShader vs_copy = clone_translated_shader(vs->translated);
    VirglTranslatedShader fs_copy = clone_translated_shader(fs->translated);
    if (link_tgsi_varyings(vs_copy, fs_copy).is_err()) {
        p->linked = false;
        p->info_log = String::from("Varying link mismatch");
        return;
    }

    auto emit_create_shader = [&](const VirglTranslatedShader& ts, u32 pipe_stage) -> u32 {
        const u32 h = s->alloc_handle();
        const usize text_bytes = ts.tgsi.size() + 1u; // include NUL terminator
        const u32 text_dwords = as<u32>((text_bytes + 3u) / 4u);
        const u32 num_tokens = (text_bytes > 512u) ? as<u32>(text_bytes) : 512u;
        s->ensure_cmd_space(6u + text_dwords);
        s->emit(virgl_cmd0(kCcmdCreateObject, kObjShader, 5u + text_dwords));
        s->emit(h);
        s->emit(pipe_stage);
        s->emit(as<u32>(text_bytes));
        s->emit(num_tokens);
        s->emit(0u); // so_num_outputs
        const usize start = s->cmd.size();
        s->cmd.resize(start + text_dwords, 0u);
        mem_copy(s->cmd.data() + start, ts.tgsi.data(), ts.tgsi.size());
        return h;
    };

    p->vs_handle = emit_create_shader(vs_copy, kPipeShaderVertex);
    p->fs_handle = emit_create_shader(fs_copy, kPipeShaderFragment);
    p->vs_tgsi = keel::move(vs_copy);
    p->fs_tgsi = keel::move(fs_copy);
    p->vs_cbuf.resize(as<usize>(p->vs_tgsi.const_vec4_count) * 4u, 0u);
    p->fs_cbuf.resize(as<usize>(p->fs_tgsi.const_vec4_count) * 4u, 0u);
    p->uniforms.clear();

    auto merge_uniform = [&](const VirglUniformDecl& u, bool is_vs) {
        for (auto& lu : p->uniforms) {
            if (lu.name.as_ref() == u.name.as_ref()) {
                if (is_vs) lu.vs_slot = as<i32>(u.slot);
                else lu.fs_slot = as<i32>(u.slot);
                return;
            }
        }
        LinkedUniform nu{};
        nu.name = u.name.clone();
        nu.vs_slot = is_vs ? as<i32>(u.slot) : -1;
        nu.fs_slot = is_vs ? -1 : as<i32>(u.slot);
        nu.array_size = u.array_size;
        nu.type = u.type;
        p->uniforms.push_back(keel::move(nu));
    };
    for (const auto& u : p->vs_tgsi.uniforms) merge_uniform(u, true);
    for (const auto& u : p->fs_tgsi.uniforms) merge_uniform(u, false);

    p->linked = true;
    p->info_log.clear();
}

void gl_GetProgramiv(u32 program, u32 pname, i32* params) {
    if (!params) return;
    auto* s = cur_impl();
    ProgramObj* p = s ? s->programs.get(program) : nullptr;
    if (pname == kGlLinkStatus) *params = (p && p->linked) ? 1 : 0;
    else if (pname == 0x8B84u) *params = p ? as<i32>(p->info_log.size() + 1u) : 0;
    else *params = 0;
}

void gl_GetProgramInfoLog(u32 program, i32 max_len, i32* out_len, char* buf) {
    auto* s = cur_impl();
    ProgramObj* p = s ? s->programs.get(program) : nullptr;
    if (!buf || max_len <= 0) return;
    const usize n = p ? ((p->info_log.size() < as<usize>(max_len - 1)) ? p->info_log.size() : as<usize>(max_len - 1)) : 0u;
    if (n > 0u) mem_copy(buf, p->info_log.data(), n);
    buf[n] = '\0';
    if (out_len) *out_len = as<i32>(n);
}

void gl_UseProgram(u32 program) {
    if (auto* s = cur_impl()) s->cur_program = program;
}

void gl_DeleteProgram(u32 program) {
    auto* s = cur_impl();
    if (!s) return;
    if (ProgramObj* p = s->programs.get(program)) {
        if (p->vs_handle != 0u) s->destroy_obj(p->vs_handle);
        if (p->fs_handle != 0u) s->destroy_obj(p->fs_handle);
        if (s->bound_vs_handle == p->vs_handle) s->bound_vs_handle = 0u;
        if (s->bound_fs_handle == p->fs_handle) s->bound_fs_handle = 0u;
    }
    s->programs.remove(program);
}

// Uniforms
i32 gl_GetUniformLocation(u32 program, const char* name) {
    auto* s = cur_impl();
    if (!s || !name) return -1;
    ProgramObj* p = s->programs.get(program);
    if (!p || !p->linked) return -1;
    usize len = 0u;
    while (name[len] != '\0') ++len;
    StringRef req(name, len);
    if (req.ends_with("[0]")) req = StringRef(req.data(), req.size() - 3u);
    for (usize i = 0u; i < p->uniforms.size(); ++i) {
        if (p->uniforms[i].name.as_ref() == req) return as<i32>(i);
    }
    return -1;
}

void gl_Uniform1i(i32 loc, i32 v0) {
    auto* s = cur_impl();
    if (!s || loc < 0) return;
    ProgramObj* p = s->programs.get(s->cur_program);
    if (!p || as<usize>(loc) >= p->uniforms.size()) return;
    const LinkedUniform& u = p->uniforms[as<usize>(loc)];
    if (u.type == VirglScalarType::Sampler2D) {
        if (u.vs_slot >= 0 && u.vs_slot < as<i32>(kMaxSamplerSlots)) p->vs_sampler_to_texunit[u.vs_slot] = v0;
        if (u.fs_slot >= 0 && u.fs_slot < as<i32>(kMaxSamplerSlots)) p->fs_sampler_to_texunit[u.fs_slot] = v0;
        return;
    }
    u32 bits = 0u;
    mem_copy(&bits, &v0, 4u);
    if (u.vs_slot >= 0 && as<usize>(u.vs_slot) * 4u < p->vs_cbuf.size()) {
        p->vs_cbuf[as<usize>(u.vs_slot) * 4u] = bits;
        p->vs_cbuf_dirty = true;
    }
    if (u.fs_slot >= 0 && as<usize>(u.fs_slot) * 4u < p->fs_cbuf.size()) {
        p->fs_cbuf[as<usize>(u.fs_slot) * 4u] = bits;
        p->fs_cbuf_dirty = true;
    }
}

void gl_Uniform4f(i32 loc, f32 v0, f32 v1, f32 v2, f32 v3) {
    auto* s = cur_impl();
    if (!s || loc < 0) return;
    ProgramObj* p = s->programs.get(s->cur_program);
    if (!p || as<usize>(loc) >= p->uniforms.size()) return;
    const LinkedUniform& u = p->uniforms[as<usize>(loc)];
    const u32 vals[4] = {f32_bits(v0), f32_bits(v1), f32_bits(v2), f32_bits(v3)};
    if (u.vs_slot >= 0 && as<usize>(u.vs_slot) * 4u + 3u < p->vs_cbuf.size()) {
        for (usize k = 0u; k < 4u; ++k) p->vs_cbuf[as<usize>(u.vs_slot) * 4u + k] = vals[k];
        p->vs_cbuf_dirty = true;
    }
    if (u.fs_slot >= 0 && as<usize>(u.fs_slot) * 4u + 3u < p->fs_cbuf.size()) {
        for (usize k = 0u; k < 4u; ++k) p->fs_cbuf[as<usize>(u.fs_slot) * 4u + k] = vals[k];
        p->fs_cbuf_dirty = true;
    }
}

void gl_Uniform1f(i32 loc, f32 v0) { gl_Uniform4f(loc, v0, 0.0f, 0.0f, 0.0f); }
void gl_Uniform2f(i32 loc, f32 v0, f32 v1) { gl_Uniform4f(loc, v0, v1, 0.0f, 0.0f); }
void gl_Uniform3f(i32 loc, f32 v0, f32 v1, f32 v2) { gl_Uniform4f(loc, v0, v1, v2, 0.0f); }

void gl_Uniform4fv(i32 loc, i32 count, const f32* value) {
    auto* s = cur_impl();
    if (!s || loc < 0 || !value || count <= 0) return;
    ProgramObj* p = s->programs.get(s->cur_program);
    if (!p || as<usize>(loc) >= p->uniforms.size()) return;
    const LinkedUniform& u = p->uniforms[as<usize>(loc)];
    const u32 n = (as<u32>(count) < u.array_size) ? as<u32>(count) : u.array_size;
    for (u32 i = 0u; i < n; ++i) {
        if (u.vs_slot >= 0 && (as<usize>(u.vs_slot) + i) * 4u + 3u < p->vs_cbuf.size()) {
            for (usize k = 0u; k < 4u; ++k) p->vs_cbuf[(as<usize>(u.vs_slot) + i) * 4u + k] = f32_bits(value[i * 4u + k]);
            p->vs_cbuf_dirty = true;
        }
        if (u.fs_slot >= 0 && (as<usize>(u.fs_slot) + i) * 4u + 3u < p->fs_cbuf.size()) {
            for (usize k = 0u; k < 4u; ++k) p->fs_cbuf[(as<usize>(u.fs_slot) + i) * 4u + k] = f32_bits(value[i * 4u + k]);
            p->fs_cbuf_dirty = true;
        }
    }
}

// VAOs & Buffers
void gl_GenVertexArrays(i32 n, u32* arrays) {
    auto* s = cur_impl();
    if (!s || !arrays || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        const u32 id = s->alloc_id();
        s->vaos.put(id, VaoObj{});
        arrays[i] = id;
    }
}

void gl_BindVertexArray(u32 array) {
    if (auto* s = cur_impl()) s->cur_vao = array;
}

void gl_DeleteVertexArrays(i32 n, const u32* arrays) {
    auto* s = cur_impl();
    if (!s || !arrays || n <= 0) return;
    for (i32 i = 0; i < n; ++i) s->vaos.remove(arrays[i]);
}

void gl_GenBuffers(i32 n, u32* buffers) {
    auto* s = cur_impl();
    if (!s || !buffers || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        const u32 id = s->alloc_id();
        s->buffers.put(id, BufferObj{});
        buffers[i] = id;
    }
}

void gl_BindBuffer(u32 target, u32 buffer) {
    auto* s = cur_impl();
    if (!s) return;
    if (target == kGlArrayBuffer) s->cur_array_buf = buffer;
    else if (target == kGlElementArrayBuffer) {
        if (auto* v = s->vaos.get(s->cur_vao)) v->element_buffer = buffer;
    }
}

void gl_BufferData(u32 target, isize size, const void* data, u32) {
    auto* s = cur_impl();
    if (!s || size < 0) return;
    u32 bid = 0u;
    if (target == kGlArrayBuffer) bid = s->cur_array_buf;
    else if (target == kGlElementArrayBuffer) {
        if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer;
    }
    BufferObj* b = s->buffers.get(bid);
    if (!b) return;
    const usize want = (size > 0) ? as<usize>(size) : 16u;
    const usize aligned_want = (want + 63u) & ~as<usize>(63u);
    const u32 slot = as<u32>(s->frame_serial % as<u64>(kBufferRingSlots));
    if (b->slot_frame[slot] != s->frame_serial) {
        b->slot_frame[slot] = s->frame_serial;
        b->slot_used[slot] = 0u;
    }
    usize sub_off = b->slot_used[slot];
    const usize need_cap = sub_off + aligned_want;
    if (b->ring_res[slot] == 0u || need_cap > b->ring_cap[slot]) {
        if (b->ring_res[slot] != 0u) {
            s->deferred_unref_res.push_back(b->ring_res[slot]);
        }
        const usize grown = b->ring_cap[slot] * 2u;
        const usize new_cap = (need_cap > grown) ? need_cap : grown;
        const u32 bind_flag = (target == kGlElementArrayBuffer) ? kPipeBindIndexBuffer : kPipeBindVertexBuffer;
        b->ring_res[slot] = s->create_res3d(
            kPipeBuffer, kFmtR8Unorm, bind_flag, as<u32>(new_cap), 1u, 0u
        );
        b->ring_cap[slot] = (b->ring_res[slot] != 0u) ? new_cap : 0u;
        sub_off = 0u;
    }
    b->res_id = b->ring_res[slot];
    b->active_offset = sub_off;
    b->byte_size = want;
    b->slot_used[slot] = sub_off + aligned_want;
    if (data && size > 0 && b->res_id != 0u) {
        s->upload_buffer_data(b->res_id, b->active_offset, data, as<usize>(size));
    }
}

void gl_BufferSubData(u32 target, isize offset, isize size, const void* data) {
    auto* s = cur_impl();
    if (!s || !data || size <= 0 || offset < 0) return;
    u32 bid = 0u;
    if (target == kGlArrayBuffer) bid = s->cur_array_buf;
    else if (target == kGlElementArrayBuffer) {
        if (auto* v = s->vaos.get(s->cur_vao)) bid = v->element_buffer;
    }
    BufferObj* b = s->buffers.get(bid);
    if (!b || b->res_id == 0u) return;
    const usize off_u = as<usize>(offset);
    const usize sz_u = as<usize>(size);
    if (off_u >= b->byte_size) return;
    const usize clamped = (off_u + sz_u > b->byte_size) ? (b->byte_size - off_u) : sz_u;
    s->upload_buffer_data(b->res_id, b->active_offset + off_u, data, clamped);
}

void gl_DeleteBuffers(i32 n, const u32* buffers) {
    auto* s = cur_impl();
    if (!s || !buffers || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (BufferObj* b = s->buffers.get(buffers[i])) {
            for (u32 k = 0u; k < kBufferRingSlots; ++k) {
                if (b->ring_res[k] != 0u) {
                    s->deferred_unref_res.push_back(b->ring_res[k]);
                    b->ring_res[k] = 0u;
                }
            }
        }
        s->buffers.remove(buffers[i]);
    }
}

void gl_EnableVertexAttribArray(u32 index) {
    auto* s = cur_impl();
    if (!s || index >= kMaxVertexAttribs) return;
    if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[index].enabled = true;
}

void gl_VertexAttribPointer(u32 index, i32 size, u32 type, u8 normalized, i32 stride, const void* pointer) {
    auto* s = cur_impl();
    if (!s || index >= kMaxVertexAttribs) return;
    if (auto* v = s->vaos.get(s->cur_vao)) {
        auto& a = v->attribs[index];
        a.size = size;
        a.type = type;
        a.normalized = normalized;
        a.stride = (stride > 0) ? stride : (size * 4);
        a.offset = reinterpret_cast<usize>(pointer);
        a.buffer_id = s->cur_array_buf;
    }
}

void gl_VertexAttribDivisor(u32 index, u32 divisor) {
    auto* s = cur_impl();
    if (!s || index >= kMaxVertexAttribs) return;
    if (auto* v = s->vaos.get(s->cur_vao)) v->attribs[index].divisor = divisor;
}

// Draw Calls
void gl_DrawArraysInstanced(u32 mode, i32 first, i32 count, i32 instancecount) {
    auto* s = cur_impl();
    if (!s || count <= 0 || instancecount <= 0) return;
    ProgramObj* p = s->programs.get(s->cur_program);
    VaoObj* v = s->vaos.get(s->cur_vao);
    if (!p || !p->linked || !v) return;
    s->sync_draw_state(*p, *v);
    s->ensure_cmd_space(13u);
    s->emit(virgl_cmd0(kCcmdDrawVbo, 0u, 12u));
    s->emit(as<u32>(first));
    s->emit(as<u32>(count));
    s->emit((mode == kGlTriangles) ? kPipePrimTriangles : mode);
    s->emit(0u); // indexed = false
    s->emit(as<u32>(instancecount));
    s->emit(0u); // index_bias
    s->emit(0u); // start_instance
    s->emit(0u); // primitive_restart
    s->emit(0u); // restart_index
    s->emit(0u); // min_index
    s->emit(as<u32>(count - 1));
    s->emit(0u); // cso
}

void gl_DrawArrays(u32 mode, i32 first, i32 count) {
    gl_DrawArraysInstanced(mode, first, count, 1);
}

void gl_DrawElements(u32 mode, i32 count, u32 type, const void* indices) {
    auto* s = cur_impl();
    if (!s || count <= 0) return;
    ProgramObj* p = s->programs.get(s->cur_program);
    VaoObj* v = s->vaos.get(s->cur_vao);
    if (!p || !p->linked || !v) return;
    BufferObj* ib = s->buffers.get(v->element_buffer);
    if (!ib || ib->res_id == 0u) return;
    s->sync_draw_state(*p, *v);
    const u32 idx_sz = (type == kGlUnsignedInt) ? 4u : 2u;
    s->ensure_cmd_space(17u);
    s->emit(virgl_cmd0(kCcmdSetIndexBuffer, 0u, 3u));
    s->emit(ib->res_id);
    s->emit(idx_sz);
    s->emit(as<u32>(ib->active_offset + reinterpret_cast<usize>(indices)));
    s->emit(virgl_cmd0(kCcmdDrawVbo, 0u, 12u));
    s->emit(0u);
    s->emit(as<u32>(count));
    s->emit((mode == kGlTriangles) ? kPipePrimTriangles : mode);
    s->emit(1u); // indexed = true
    s->emit(1u);
    s->emit(0u);
    s->emit(0u);
    s->emit(0u);
    s->emit(0u);
    s->emit(0u);
    s->emit(0xFFFFFFFFu);
    s->emit(0u);
}

// Textures
void gl_GenTextures(i32 n, u32* textures) {
    auto* s = cur_impl();
    if (!s || !textures || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        const u32 id = s->alloc_id();
        s->textures.put(id, TextureObj{});
        textures[i] = id;
    }
}

void gl_ActiveTexture(u32 tex) {
    if (auto* s = cur_impl()) {
        if (tex >= kGlTexture0 && tex < kGlTexture0 + as<u32>(kMaxTexUnits)) {
            s->cur_tex_unit = tex - kGlTexture0;
        }
    }
}

void gl_BindTexture(u32, u32 tex) {
    if (auto* s = cur_impl()) s->bound_tex[s->cur_tex_unit] = tex;
}

void gl_TexParameteri(u32, u32 pname, i32 param) {
    auto* s = cur_impl();
    if (!s) return;
    TextureObj* t = s->textures.get(s->bound_tex[s->cur_tex_unit]);
    if (!t) return;
    if (pname == kGlTextureMinFilter) t->min_filter = as<u32>(param);
    else if (pname == kGlTextureMagFilter) t->mag_filter = as<u32>(param);
    else if (pname == kGlTextureWrapS) t->wrap_s = as<u32>(param);
    else if (pname == kGlTextureWrapT) t->wrap_t = as<u32>(param);
}

void gl_TexImage2D(u32, i32 level, i32 internalfmt, i32 w, i32 h, i32, u32 format, u32, const void* pixels) {
    auto* s = cur_impl();
    if (!s || w <= 0 || h <= 0 || level < 0) return;
    TextureObj* t = s->textures.get(s->bound_tex[s->cur_tex_unit]);
    if (!t) return;

    u32 fmt = kFmtR8G8B8A8Unorm;
    u32 bpp = 4u;
    u32 bind = kPipeBindSamplerView | kPipeBindRenderTarget;
    const u32 ifmt = as<u32>(internalfmt);
    if (ifmt == kGlR8) {
        fmt = kFmtR8Unorm;
        bpp = 1u;
        bind = kPipeBindSamplerView;
    } else if (ifmt == kGlRg8) {
        fmt = kFmtR8G8Unorm;
        bpp = 2u;
        bind = kPipeBindSamplerView;
    } else if (ifmt == kGlRgb8) {
        fmt = kFmtR8G8B8A8Unorm;
        bpp = 4u;
        bind = kPipeBindSamplerView | kPipeBindRenderTarget;
    } else if (ifmt == kGlR32f) {
        fmt = kFmtR32Float;
        bpp = 4u;
        bind = kPipeBindSamplerView;
    } else if (ifmt == kGlRgba16f) {
        fmt = kFmtR16G16B16A16Float;
        bpp = 8u;
        bind = kPipeBindSamplerView | kPipeBindRenderTarget;
    } else if (ifmt == kGlRgba32f) {
        fmt = kFmtR32G32B32A32Float;
        bpp = 16u;
        bind = kPipeBindSamplerView;
    }

    if (level == 0) {
        const bool want_mips = (t->min_filter == kGlLinearMipmapLinear);
        const u32 last_lvl = want_mips ? calc_last_level(as<u32>(w), as<u32>(h)) : 0u;
        if (t->res_id == 0u || t->width != as<u32>(w) || t->height != as<u32>(h) ||
            t->virgl_fmt != fmt || t->last_level != last_lvl) {
            if (t->sview_handle != 0u) s->destroy_obj(t->sview_handle);
            if (t->res_id != 0u) s->deferred_unref_res.push_back(t->res_id);
            t->res_id = s->create_res3d(kPipeTexture2d, fmt, bind, as<u32>(w), as<u32>(h), last_lvl);
            t->sview_handle = (t->res_id != 0u) ? s->create_sampler_view(t->res_id, fmt, last_lvl) : 0u;
            t->width = as<u32>(w);
            t->height = as<u32>(h);
            t->virgl_fmt = fmt;
            t->bytes_per_px = bpp;
            t->last_level = last_lvl;
            t->has_mip_storage = want_mips;
        }
    }
    if (pixels && t->res_id != 0u && as<u32>(level) <= t->last_level) {
        if (format == kGlFormatRgb && fmt == kFmtR8G8B8A8Unorm) {
            const u32 src_raw = as<u32>(w) * 3u;
            const u32 src_stride = (src_raw + (s->unpack_align - 1u)) & ~(s->unpack_align - 1u);
            const u32 dst_stride = as<u32>(w) * 4u;
            Array<u8> expanded{};
            expanded.resize(as<usize>(dst_stride) * as<usize>(h), u8{0});
            if (!expanded.empty()) {
                const auto* src = static_cast<const u8*>(pixels);
                for (i32 row = 0; row < h; ++row) {
                    const u8* srow = src + as<usize>(row) * as<usize>(src_stride);
                    u8* drow = expanded.data() + as<usize>(row) * as<usize>(dst_stride);
                    for (i32 col = 0; col < w; ++col) {
                        drow[col * 4 + 0] = srow[col * 3 + 0];
                        drow[col * 4 + 1] = srow[col * 3 + 1];
                        drow[col * 4 + 2] = srow[col * 3 + 2];
                        drow[col * 4 + 3] = 255u;
                    }
                }
                s->upload_bytes_3d(t->res_id, as<u32>(level), 0u, 0u, as<u32>(w), as<u32>(h),
                                   expanded.data(), expanded.size(), dst_stride, dst_stride);
            }
            return;
        }
        const u32 raw_row = as<u32>(w) * bpp;
        const u32 stride = (raw_row + (s->unpack_align - 1u)) & ~(s->unpack_align - 1u);
        s->upload_bytes_3d(t->res_id, as<u32>(level), 0u, 0u, as<u32>(w), as<u32>(h),
                           pixels, as<usize>(stride) * as<usize>(h), stride, raw_row);
    }
}

void gl_TexSubImage2D(u32, i32 level, i32 xoff, i32 yoff, i32 w, i32 h, u32 format, u32, const void* pixels) {
    auto* s = cur_impl();
    if (!s || !pixels || w <= 0 || h <= 0 || level < 0) return;
    TextureObj* t = s->textures.get(s->bound_tex[s->cur_tex_unit]);
    if (!t || t->res_id == 0u || as<u32>(level) > t->last_level) return;
    if (format == kGlFormatRgb && t->virgl_fmt == kFmtR8G8B8A8Unorm) {
        const u32 src_raw = as<u32>(w) * 3u;
        const u32 src_stride = (src_raw + (s->unpack_align - 1u)) & ~(s->unpack_align - 1u);
        const u32 dst_stride = as<u32>(w) * 4u;
        Array<u8> expanded{};
        expanded.resize(as<usize>(dst_stride) * as<usize>(h), u8{0});
        if (!expanded.empty()) {
            const auto* src = static_cast<const u8*>(pixels);
            for (i32 row = 0; row < h; ++row) {
                const u8* srow = src + as<usize>(row) * as<usize>(src_stride);
                u8* drow = expanded.data() + as<usize>(row) * as<usize>(dst_stride);
                for (i32 col = 0; col < w; ++col) {
                    drow[col * 4 + 0] = srow[col * 3 + 0];
                    drow[col * 4 + 1] = srow[col * 3 + 1];
                    drow[col * 4 + 2] = srow[col * 3 + 2];
                    drow[col * 4 + 3] = 255u;
                }
            }
            s->upload_bytes_3d(t->res_id, as<u32>(level), as<u32>(xoff), as<u32>(yoff), as<u32>(w), as<u32>(h),
                               expanded.data(), expanded.size(), dst_stride, dst_stride);
        }
        return;
    }
    const u32 raw_row = as<u32>(w) * t->bytes_per_px;
    const u32 stride = (raw_row + (s->unpack_align - 1u)) & ~(s->unpack_align - 1u);
    s->upload_bytes_3d(t->res_id, as<u32>(level), as<u32>(xoff), as<u32>(yoff), as<u32>(w), as<u32>(h),
                       pixels, as<usize>(stride) * as<usize>(h), stride, raw_row);
}

void gl_DeleteTextures(i32 n, const u32* textures) {
    auto* s = cur_impl();
    if (!s || !textures || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (TextureObj* t = s->textures.get(textures[i])) {
            if (t->sview_handle != 0u) s->destroy_obj(t->sview_handle);
            if (t->res_id != 0u) s->deferred_unref_res.push_back(t->res_id);
        }
        for (usize u = 0u; u < kMaxTexUnits; ++u) {
            if (s->bound_tex[u] == textures[i]) s->bound_tex[u] = 0u;
        }
        s->textures.remove(textures[i]);
    }
}

// Framebuffers & Renderbuffers
void gl_GenFramebuffers(i32 n, u32* fbos) {
    auto* s = cur_impl();
    if (!s || !fbos || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        const u32 id = s->alloc_id();
        s->fbos.put(id, FboObj{});
        fbos[i] = id;
    }
}

void gl_DeleteFramebuffers(i32 n, const u32* fbos) {
    auto* s = cur_impl();
    if (!s || !fbos || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (FboObj* f = s->fbos.get(fbos[i])) {
            if (f->color_surf != 0u) s->destroy_obj(f->color_surf);
            if (f->ds_surf != 0u) s->destroy_obj(f->ds_surf);
        }
        if (s->cur_draw_fbo == fbos[i]) {
            s->cur_draw_fbo = 0u;
            s->fb_dirty = true;
            s->vp_sc_dirty = true;
        }
        if (s->cur_read_fbo == fbos[i]) {
            s->cur_read_fbo = 0u;
        }
        s->fbos.remove(fbos[i]);
    }
}

void gl_BindFramebuffer(u32 target, u32 fbo) {
    auto* s = cur_impl();
    if (!s) return;
    if (target == kGlFramebuffer || target == kGlDrawFramebuffer) {
        if (s->cur_draw_fbo != fbo) {
            s->cur_draw_fbo = fbo;
            s->fb_dirty = true;
            s->vp_sc_dirty = true;
        }
    }
    if (target == kGlFramebuffer || target == kGlReadFramebuffer) {
        s->cur_read_fbo = fbo;
    }
}

void gl_FramebufferTexture2D(u32, u32 attachment, u32, u32 tex, i32 level) {
    auto* s = cur_impl();
    if (!s || s->cur_draw_fbo == 0u || attachment != kGlColorAttachment0) return;
    FboObj* f = s->fbos.get(s->cur_draw_fbo);
    TextureObj* t = s->textures.get(tex);
    if (!f || !t || t->res_id == 0u) return;
    if (f->color_surf != 0u) s->destroy_obj(f->color_surf);
    f->color_surf = s->create_surface(t->res_id, t->virgl_fmt, as<u32>(level));
    f->color_res = t->res_id;
    f->color_fmt = t->virgl_fmt;
    f->width = t->width;
    f->height = t->height;
    f->complete = (f->color_surf != 0u);
    s->fb_dirty = true;
}

u32 gl_CheckFramebufferStatus(u32) {
    auto* s = cur_impl();
    if (!s || s->cur_draw_fbo == 0u) return kGlFramebufferComplete;
    FboObj* f = s->fbos.get(s->cur_draw_fbo);
    return (f && f->complete) ? kGlFramebufferComplete : 0u;
}

void gl_GenRenderbuffers(i32 n, u32* rbos) {
    auto* s = cur_impl();
    if (!s || !rbos || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        const u32 id = s->alloc_id();
        s->rbos.put(id, RenderbufferObj{});
        rbos[i] = id;
    }
}

void gl_DeleteRenderbuffers(i32 n, const u32* rbos) {
    auto* s = cur_impl();
    if (!s || !rbos || n <= 0) return;
    for (i32 i = 0; i < n; ++i) {
        if (RenderbufferObj* r = s->rbos.get(rbos[i])) {
            if (r->res_id != 0u) s->deferred_unref_res.push_back(r->res_id);
        }
        if (s->cur_rbo == rbos[i]) s->cur_rbo = 0u;
        s->rbos.remove(rbos[i]);
    }
}

void gl_BindRenderbuffer(u32, u32 rbo) {
    if (auto* s = cur_impl()) s->cur_rbo = rbo;
}

void gl_RenderbufferStorage(u32, u32, i32 w, i32 h) {
    auto* s = cur_impl();
    if (!s || w <= 0 || h <= 0) return;
    RenderbufferObj* r = s->rbos.get(s->cur_rbo);
    if (!r) return;
    if (r->res_id != 0u) s->detach_and_unref(r->res_id);
    if (s->ds_fmt == 0u) {
        r->res_id = 0u;
        r->virgl_fmt = 0u;
        return;
    }
    r->virgl_fmt = s->ds_fmt;
    r->res_id = s->create_res3d(kPipeTexture2d, r->virgl_fmt, kPipeBindDepthStencil, as<u32>(w), as<u32>(h), 0u);
    r->width = as<u32>(w);
    r->height = as<u32>(h);
}

void gl_FramebufferRenderbuffer(u32, u32 attachment, u32, u32 rbo) {
    auto* s = cur_impl();
    if (!s || s->cur_draw_fbo == 0u) return;
    if (attachment != kGlDepthStencilAttachment && attachment != kGlStencilAttachment) return;
    FboObj* f = s->fbos.get(s->cur_draw_fbo);
    RenderbufferObj* r = s->rbos.get(rbo);
    if (!f || !r || r->res_id == 0u) return;
    if (f->ds_surf != 0u) s->destroy_obj(f->ds_surf);
    f->ds_surf = s->create_surface(r->res_id, r->virgl_fmt, 0u);
    f->ds_res = r->res_id;
    s->fb_dirty = true;
}

void gl_BlitFramebuffer(i32 sx0, i32 sy0, i32 sx1, i32 sy1,
                        i32 dx0, i32 dy0, i32 dx1, i32 dy1,
                        u32 mask, u32 filter) {
    auto* s = cur_impl();
    if (!s || !s->gpu) return;
    if (dx1 == dx0 || dy1 == dy0 || sx1 == sx0 || sy1 == sy0) return;
    u32 src_res = s->gpu->scanout_resource_id(), src_fmt = s->fbo0_fmt, src_h = s->fbo0_h;
    u32 dst_res = s->gpu->scanout_resource_id(), dst_fmt = s->fbo0_fmt, dst_h = s->fbo0_h;
    if (s->cur_read_fbo != 0u) {
        if (auto* f = s->fbos.get(s->cur_read_fbo)) {
            src_res = f->color_res; src_fmt = f->color_fmt; src_h = f->height;
        }
    }
    if (s->cur_draw_fbo != 0u) {
        if (auto* f = s->fbos.get(s->cur_draw_fbo)) {
            dst_res = f->color_res; dst_fmt = f->color_fmt; dst_h = f->height;
        }
    }
    if (src_res == 0u || dst_res == 0u) return;

    u32 bmask = 0u;
    if (mask & kGlColorBufferBit) bmask |= kPipeMaskRgba;
    if (mask & kGlDepthBufferBit) bmask |= kPipeMaskZ;
    if (mask & kGlStencilBufferBit) bmask |= kPipeMaskS;
    const u32 bflt = (filter == kGlLinear) ? 1u : 0u;
    const u32 s0 = bmask | (bflt << 8u);

    const i32 src_y0 = (s->cur_read_fbo == 0u) ? (as<i32>(src_h) - sy0) : sy0;
    const i32 src_y1 = (s->cur_read_fbo == 0u) ? (as<i32>(src_h) - sy1) : sy1;
    i32 d_y = dy0;
    i32 d_h = dy1 - dy0;
    i32 s_y = src_y0;
    i32 s_h = src_y1 - src_y0;
    if (s->cur_draw_fbo == 0u) {
        d_y = as<i32>(dst_h) - dy1;
        d_h = dy1 - dy0;
        s_y = src_y1;
        s_h = src_y0 - src_y1;
    }

    s->ensure_cmd_space(22u);
    s->emit(virgl_cmd0(kCcmdBlit, 0u, 21u));
    s->emit(s0);
    s->emit(0u); s->emit(0u); // scissor minx_miny, maxx_maxy
    s->emit(dst_res); s->emit(0u); s->emit(dst_fmt);
    s->emit(as<u32>(dx0)); s->emit(as<u32>(d_y)); s->emit(0u);
    s->emit(as<u32>(dx1 - dx0)); s->emit(as<u32>(d_h)); s->emit(1u);
    s->emit(src_res); s->emit(0u); s->emit(src_fmt);
    s->emit(as<u32>(sx0)); s->emit(as<u32>(s_y)); s->emit(0u);
    s->emit(as<u32>(sx1 - sx0)); s->emit(as<u32>(s_h)); s->emit(1u);
}

} // namespace

void* VirglGlEs3Context::get_proc_address(const char* name) noexcept {
    if (!name) return nullptr;
    struct Entry { const char* name; void* fn; };
    static const Entry kTable[] = {
        {"glGetString", reinterpret_cast<void*>(&gl_GetString)},
        {"glGetError", reinterpret_cast<void*>(&gl_GetError)},
        {"glGetIntegerv", reinterpret_cast<void*>(&gl_GetIntegerv)},
        {"glGetFramebufferAttachmentParameteriv", reinterpret_cast<void*>(&gl_GetFramebufferAttachmentParameteriv)},
        {"glViewport", reinterpret_cast<void*>(&gl_Viewport)},
        {"glScissor", reinterpret_cast<void*>(&gl_Scissor)},
        {"glEnable", reinterpret_cast<void*>(&gl_Enable)},
        {"glDisable", reinterpret_cast<void*>(&gl_Disable)},
        {"glClearColor", reinterpret_cast<void*>(&gl_ClearColor)},
        {"glClearDepthf", reinterpret_cast<void*>(&gl_ClearDepthf)},
        {"glClearDepth", reinterpret_cast<void*>(&gl_ClearDepth)},
        {"glClearStencil", reinterpret_cast<void*>(&gl_ClearStencil)},
        {"glClear", reinterpret_cast<void*>(&gl_Clear)},
        {"glDepthFunc", reinterpret_cast<void*>(&gl_DepthFunc)},
        {"glDepthMask", reinterpret_cast<void*>(&gl_DepthMask)},
        {"glColorMask", reinterpret_cast<void*>(&gl_ColorMask)},
        {"glStencilFunc", reinterpret_cast<void*>(&gl_StencilFunc)},
        {"glStencilOp", reinterpret_cast<void*>(&gl_StencilOp)},
        {"glStencilOpSeparate", reinterpret_cast<void*>(&gl_StencilOpSeparate)},
        {"glStencilMask", reinterpret_cast<void*>(&gl_StencilMask)},
        {"glBlendFuncSeparate", reinterpret_cast<void*>(&gl_BlendFuncSeparate)},
        {"glBlendColor", reinterpret_cast<void*>(&gl_BlendColor)},
        {"glBlendEquation", reinterpret_cast<void*>(&gl_BlendEquation)},
        {"glPixelStorei", reinterpret_cast<void*>(&gl_PixelStorei)},
        {"glCreateShader", reinterpret_cast<void*>(&gl_CreateShader)},
        {"glShaderSource", reinterpret_cast<void*>(&gl_ShaderSource)},
        {"glCompileShader", reinterpret_cast<void*>(&gl_CompileShader)},
        {"glGetShaderiv", reinterpret_cast<void*>(&gl_GetShaderiv)},
        {"glGetShaderInfoLog", reinterpret_cast<void*>(&gl_GetShaderInfoLog)},
        {"glDeleteShader", reinterpret_cast<void*>(&gl_DeleteShader)},
        {"glCreateProgram", reinterpret_cast<void*>(&gl_CreateProgram)},
        {"glAttachShader", reinterpret_cast<void*>(&gl_AttachShader)},
        {"glLinkProgram", reinterpret_cast<void*>(&gl_LinkProgram)},
        {"glGetProgramiv", reinterpret_cast<void*>(&gl_GetProgramiv)},
        {"glGetProgramInfoLog", reinterpret_cast<void*>(&gl_GetProgramInfoLog)},
        {"glUseProgram", reinterpret_cast<void*>(&gl_UseProgram)},
        {"glDeleteProgram", reinterpret_cast<void*>(&gl_DeleteProgram)},
        {"glGetUniformLocation", reinterpret_cast<void*>(&gl_GetUniformLocation)},
        {"glUniform1i", reinterpret_cast<void*>(&gl_Uniform1i)},
        {"glUniform1f", reinterpret_cast<void*>(&gl_Uniform1f)},
        {"glUniform2f", reinterpret_cast<void*>(&gl_Uniform2f)},
        {"glUniform3f", reinterpret_cast<void*>(&gl_Uniform3f)},
        {"glUniform4f", reinterpret_cast<void*>(&gl_Uniform4f)},
        {"glUniform4fv", reinterpret_cast<void*>(&gl_Uniform4fv)},
        {"glGenVertexArrays", reinterpret_cast<void*>(&gl_GenVertexArrays)},
        {"glBindVertexArray", reinterpret_cast<void*>(&gl_BindVertexArray)},
        {"glDeleteVertexArrays", reinterpret_cast<void*>(&gl_DeleteVertexArrays)},
        {"glGenBuffers", reinterpret_cast<void*>(&gl_GenBuffers)},
        {"glBindBuffer", reinterpret_cast<void*>(&gl_BindBuffer)},
        {"glBufferData", reinterpret_cast<void*>(&gl_BufferData)},
        {"glBufferSubData", reinterpret_cast<void*>(&gl_BufferSubData)},
        {"glDeleteBuffers", reinterpret_cast<void*>(&gl_DeleteBuffers)},
        {"glEnableVertexAttribArray", reinterpret_cast<void*>(&gl_EnableVertexAttribArray)},
        {"glVertexAttribPointer", reinterpret_cast<void*>(&gl_VertexAttribPointer)},
        {"glVertexAttribDivisor", reinterpret_cast<void*>(&gl_VertexAttribDivisor)},
        {"glDrawArrays", reinterpret_cast<void*>(&gl_DrawArrays)},
        {"glDrawArraysInstanced", reinterpret_cast<void*>(&gl_DrawArraysInstanced)},
        {"glDrawElements", reinterpret_cast<void*>(&gl_DrawElements)},
        {"glGenTextures", reinterpret_cast<void*>(&gl_GenTextures)},
        {"glBindTexture", reinterpret_cast<void*>(&gl_BindTexture)},
        {"glActiveTexture", reinterpret_cast<void*>(&gl_ActiveTexture)},
        {"glTexParameteri", reinterpret_cast<void*>(&gl_TexParameteri)},
        {"glTexImage2D", reinterpret_cast<void*>(&gl_TexImage2D)},
        {"glTexSubImage2D", reinterpret_cast<void*>(&gl_TexSubImage2D)},
        {"glDeleteTextures", reinterpret_cast<void*>(&gl_DeleteTextures)},
        {"glGenFramebuffers", reinterpret_cast<void*>(&gl_GenFramebuffers)},
        {"glDeleteFramebuffers", reinterpret_cast<void*>(&gl_DeleteFramebuffers)},
        {"glBindFramebuffer", reinterpret_cast<void*>(&gl_BindFramebuffer)},
        {"glFramebufferTexture2D", reinterpret_cast<void*>(&gl_FramebufferTexture2D)},
        {"glCheckFramebufferStatus", reinterpret_cast<void*>(&gl_CheckFramebufferStatus)},
        {"glBlitFramebuffer", reinterpret_cast<void*>(&gl_BlitFramebuffer)},
        {"glGenRenderbuffers", reinterpret_cast<void*>(&gl_GenRenderbuffers)},
        {"glDeleteRenderbuffers", reinterpret_cast<void*>(&gl_DeleteRenderbuffers)},
        {"glBindRenderbuffer", reinterpret_cast<void*>(&gl_BindRenderbuffer)},
        {"glRenderbufferStorage", reinterpret_cast<void*>(&gl_RenderbufferStorage)},
        {"glFramebufferRenderbuffer", reinterpret_cast<void*>(&gl_FramebufferRenderbuffer)},
    };
    for (const auto& e : kTable) {
        if (cstr_eq(name, e.name)) return e.fn;
    }
    return nullptr;
}

#else // !KEEL_FREESTANDING

struct VirglGlEs3Context::Impl {};

VirglGlEs3Context::~VirglGlEs3Context() noexcept = default;

Error VirglGlEs3Context::init(PageBitmapAllocator&, VirtioGpuDevice&, u32) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

void VirglGlEs3Context::shutdown() noexcept {}
void VirglGlEs3Context::make_current() noexcept {}
VirglGlEs3Context* VirglGlEs3Context::current() noexcept { return nullptr; }
void* VirglGlEs3Context::get_proc_address(const char*) noexcept { return nullptr; }
void VirglGlEs3Context::flush() noexcept {}
void VirglGlEs3Context::swap_buffers() noexcept {}
Error VirglGlEs3Context::gles_readback_scanout() noexcept {
    return Error{ErrorCode::NotSupported, 0};
}
Error VirglGlEs3Context::resize_fbo0(u32, u32, u32) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
