#pragma once

#include "keel/array.h"
#include "keel/bare/dma.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/virtio_gpu.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/smart_ptr.h"
#include "keel/string.h"

namespace keel::bare {

enum class VirglShaderStage : u8 {
    Vertex = 0,
    Fragment = 1,
};

enum class VirglScalarType : u8 {
    Float = 0,
    Int = 1,
    Sampler2D = 2,
};

struct VirglAttribDecl {
    String name{};
    u32 location = 0u;
    u32 in_index = 0u;
    u8 components = 4u;
};

struct VirglVaryingDecl {
    String name{};
    u32 reg_index = 0u;     // OUT[reg_index] (VS) or IN[reg_index] (FS)
    u32 generic_slot = 0u;  // GENERIC[generic_slot]
    u8 components = 4u;
    bool is_flat = false;
    bool is_int = false;
};

struct VirglUniformDecl {
    String name{};
    u32 slot = 0u;          // CONST[0][slot] for non-samplers, or SAMP[slot] for samplers
    u32 array_size = 1u;
    u8 components = 4u;
    VirglScalarType type = VirglScalarType::Float;
};

struct VirglTranslatedShader {
    VirglShaderStage stage = VirglShaderStage::Vertex;
    String tgsi{};
    Array<VirglAttribDecl> attribs{};
    Array<VirglVaryingDecl> varyings{};
    Array<VirglUniformDecl> uniforms{};
    u32 const_vec4_count = 0u;
    u32 sampler_count = 0u;
    u32 out_color_count = 1u;
    bool uses_vertex_id = false;
    bool uses_instance_id = false;
    bool uses_discard = false;
};

/// Translates a GLSL ES 3.0 / 2.0 vertex or fragment shader subset into TGSI text
/// compatible with QEMU/virglrenderer (`VIRGL_OBJECT_SHADER`).
/// Pure portable code: runs identically on host (for unit tests) and bare-metal targets.
[[nodiscard]] Result<VirglTranslatedShader> glsl_to_tgsi(
    VirglShaderStage stage,
    StringRef source
) noexcept;

/// Rewrites `GENERIC[slot]` declarations in linked VS and FS TGSI outputs so that
/// every matching varying name shares an identical `GENERIC[slot]` index across stages.
[[nodiscard]] Error link_tgsi_varyings(
    VirglTranslatedShader& vs,
    VirglTranslatedShader& fs
) noexcept;

/// Minimal freestanding OpenGL ES 3.0 state tracker backed by VirtIO-GPU VirGL (`SUBMIT_3D`).
/// Exposes a dynamic OpenGL ES 3.0 procedure-address loader (`void* (*)(const char*)`)
/// for freestanding GLES 3.0 clients.
class VirglGlEs3Context final : public GlEs3Driver {
public:
    using ProcAddressFn = GlEs3Driver::ProcAddressFn;

    VirglGlEs3Context() noexcept = default;
    ~VirglGlEs3Context() noexcept override;

    VirglGlEs3Context(const VirglGlEs3Context&) = delete;
    VirglGlEs3Context& operator=(const VirglGlEs3Context&) = delete;
    VirglGlEs3Context(VirglGlEs3Context&&) = delete;
    VirglGlEs3Context& operator=(VirglGlEs3Context&&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             VirtioGpuDevice& gpu,
                             u32 ctx_id = 1u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u32 ctx_id() const noexcept { return m_ctx_id; }

    void make_current() noexcept;
    [[nodiscard]] static VirglGlEs3Context* current() noexcept;
    [[nodiscard]] static void* get_proc_address(const char* name) noexcept;
    [[nodiscard]] static ProcAddressFn get_proc_address_fn() noexcept { return &VirglGlEs3Context::get_proc_address; }

    void flush() noexcept;
    void swap_buffers() noexcept;
    [[nodiscard]] Error resize_fbo0(u32 old_scanout_res_id, u32 new_w, u32 new_h) noexcept;

    // GlEs3Driver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::VirtioGpu; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return "virgl-gles3"; }
    [[nodiscard]] bool gles_is_initialized() const noexcept override { return m_initialized; }
    void gles_make_current() noexcept override { make_current(); }
    [[nodiscard]] void* resolve_proc(const char* proc_name) const noexcept override {
        return get_proc_address(proc_name);
    }
    [[nodiscard]] ProcAddressFn gles_proc_address_fn() const noexcept override {
        return &VirglGlEs3Context::get_proc_address;
    }
    void gles_flush() noexcept override { flush(); }
    void gles_swap_buffers() noexcept override { swap_buffers(); }
    void gles_set_vsync(bool enabled) noexcept override { m_vsync = enabled; }
    [[nodiscard]] Error gles_readback_scanout() noexcept override;
    [[nodiscard]] Error resize_default_framebuffer(u32 old_res_id, u32 new_w, u32 new_h) noexcept override {
        return resize_fbo0(old_res_id, new_w, new_h);
    }

    struct Impl;

private:
    UniquePtr<Impl> m_impl{};
    bool m_initialized = false;
    bool m_vsync = true;
    u32 m_ctx_id = 1u;
};

} // namespace keel::bare
