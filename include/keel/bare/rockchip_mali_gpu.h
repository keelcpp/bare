#pragma once

#include "keel/array.h"
#include "keel/bare/dma.h"
#include "keel/bare/fdt.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/gpu_ir.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/smart_ptr.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

enum class MaliArch : u8 {
    Unknown = 0,
    BifrostG52 = 1,   // RK356x, Job Manager (0 firmware required)
    ValhallG610 = 2,  // RK3588, Command Stream Frontend (optional mali_csffw.bin)
};

/// Rockchip RK356x / RK3588 VOP2 `DisplayDriver` (`Esmart0` scanout + `Smart0` 64x64 cursor + `REG_CFG_DONE`).
class RkVop2DisplayDevice final : public DisplayDriver {
public:
    static constexpr u32 kMaxScanouts = 3u;
    static constexpr u32 kCursorSize = 64u;

    RkVop2DisplayDevice() noexcept = default;
    ~RkVop2DisplayDevice() noexcept override { shutdown(); }

    RkVop2DisplayDevice(const RkVop2DisplayDevice&) = delete;
    RkVop2DisplayDevice& operator=(const RkVop2DisplayDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& vop2_mmio,
                                  GpuMmioIo* pmu_mmio = nullptr,
                                  GpuMmioIo* cru_mmio = nullptr,
                                  bool is_rk3588 = false,
                                  u32 width = 1280u,
                                  u32 height = 800u,
                                  u32 scanout_buffers = 2u) noexcept;
    [[nodiscard]] Error init_fdt(PageBitmapAllocator& pages,
                                 const FdtSummary& fdt,
                                 u32 width = 1280u,
                                 u32 height = 800u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_rk3588() const noexcept { return m_is_3588; }
    [[nodiscard]] u32 active_vp() const noexcept { return m_vp; }
    [[nodiscard]] u32 scanout_count() const noexcept override { return m_scanout_count; }
    [[nodiscard]] u32 active_scanout_index() const noexcept override { return m_active_buf; }
    [[nodiscard]] u32 back_scanout_index() const noexcept override {
        return (m_scanout_count > 1u) ? ((m_active_buf + 1u) % m_scanout_count) : 0u;
    }
    [[nodiscard]] MutByteRef scanout_bytes(u32 buffer_index) noexcept override {
        return (buffer_index < m_scanout_count) ? m_scanout_dma[buffer_index].bytes() : MutByteRef{};
    }
    [[nodiscard]] ByteRef scanout_bytes(u32 buffer_index) const noexcept override {
        if (buffer_index >= m_scanout_count) return {};
        const auto& b = m_scanout_dma[buffer_index];
        return ByteRef(b.virt(), b.size_bytes());
    }
    [[nodiscard]] Error flip_scanout(u32 buffer_index, bool wait_vsync = true) noexcept override;
    [[nodiscard]] u64 scanout_phys(u32 idx) const noexcept {
        return (idx < m_scanout_count) ? m_scanout_dma[idx].phys() : 0u;
    }
    [[nodiscard]] Error flip_next_buffer(bool wait_vsync = true) noexcept;
    [[nodiscard]] u32 cfg_done_commits() const noexcept {
        LockGuard<Mutex> lk(m_display_mu);
        return m_cfg_done_commits;
    }

    // DisplayDriver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::RockchipMali; }
    [[nodiscard]] StringRef backend_name() const noexcept override {
        return m_is_3588 ? "Rockchip RK3588 VOP2" : "Rockchip RK356x VOP2";
    }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{m_cursor_dma.is_valid(), m_scanout_count >= 2u, true, false, true, 7680u, 4320u};
    }
    [[nodiscard]] u32 display_width() const noexcept override { return m_fb.width; }
    [[nodiscard]] u32 display_height() const noexcept override { return m_fb.height; }
    [[nodiscard]] const FramebufferInfo& display_fb_info() const noexcept override { return m_fb; }
    [[nodiscard]] MutByteRef display_scanout_bytes() noexcept override {
        if (m_scanout_count == 0u) return {};
        return m_scanout_dma[back_scanout_index()].bytes();
    }
    [[nodiscard]] ByteRef display_scanout_bytes() const noexcept override {
        if (m_scanout_count == 0u) return {};
        const auto& b = m_scanout_dma[back_scanout_index()];
        return ByteRef(b.virt(), b.size_bytes());
    }
    void display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept override;
    void display_flush_full() noexcept override;
    [[nodiscard]] Error present_flip(u64 fb_phys, u32 pitch_bytes) noexcept override;
    [[nodiscard]] Error wait_vblank() noexcept override;
    void display_set_cursor_image(const u32* bgra64x64,
                                  u32 hot_x,
                                  u32 hot_y,
                                  u32 x,
                                  u32 y,
                                  bool visible) noexcept override;
    void display_move_cursor(u32 x, u32 y, bool visible = true) noexcept override;

private:
    bool m_initialized = false;
    bool m_is_3588 = false;
    u32 m_vp = 0u;
    GpuMmioIo* m_vop2 = nullptr;
    GpuMmioIo* m_pmu = nullptr;
    GpuMmioIo* m_cru = nullptr;
    LiveMmioIo m_live_vop2{};
    u8* m_mapped_vop2 = nullptr;
    usize m_mapped_vop2_bytes = 0u;

    FramebufferInfo m_fb{};
    u32 m_scanout_count = 0u;
    u32 m_active_buf = 0u;
    DmaBuffer m_scanout_dma[kMaxScanouts]{};

    DmaBuffer m_cursor_dma{};
    bool m_cursor_uploaded = false;
    u32 m_cursor_hot_x = 0u;
    u32 m_cursor_hot_y = 0u;
    u32 m_cfg_done_commits = 0u;
    mutable Mutex m_display_mu{};
};

/// 4-level 48-bit LPAE MMU for ARM Mali (`AS0..AS7`, `MEMATTR`, `AS_COMMAND_FLUSH_PT`).
class MaliMmu {
public:
    static constexpr u64 kLpaeEntryTable = 0x3ULL;
    static constexpr u64 kLpaeEntryPage = 0x3ULL;
    static constexpr u64 kLpaeAttrIdxShift = 2u;
    static constexpr u64 kLpaeAccessFlag = 1ULL << 10;
    static constexpr u64 kLpaeAddrMask = 0x0000FFFFFFFFF000ULL;

    MaliMmu() noexcept = default;
    ~MaliMmu() noexcept { shutdown(); }

    MaliMmu(const MaliMmu&) = delete;
    MaliMmu& operator=(const MaliMmu&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages, GpuMmioIo& gpu_mmio, u32 as_idx = 0u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_mmio != nullptr && m_pgd_phys != 0u; }
    [[nodiscard]] u64 pgd_phys() const noexcept { return m_pgd_phys; }
    [[nodiscard]] Error map_pages(u64 gpu_va, u64 phys_addr, usize page_count, bool writable = true, bool uncached = false) noexcept;
    void unmap_pages(u64 gpu_va, usize page_count) noexcept;
    void flush_pt() noexcept;
    [[nodiscard]] Optional<u64> translate(u64 gpu_va) const noexcept;

private:
    [[nodiscard]] u64* alloc_table(u64& out_phys) noexcept;
    [[nodiscard]] u64* phys_to_table(u64 phys) const noexcept;

    PageBitmapAllocator* m_pages = nullptr;
    GpuMmioIo* m_mmio = nullptr;
    u32 m_as_idx = 0u;
    u64 m_pgd_phys = 0u;
    u64* m_pgd_virt = nullptr;
    Array<DmaBuffer> m_tables{};
};

/// Compiled ARM Mali shader kernel (Bifrost Clause+Tuple or Valhall 64-bit).
struct MaliShaderKernel {
    MaliArch arch = MaliArch::BifrostG52;
    GpuShaderStage stage = GpuShaderStage::Vertex;
    Array<u8> code{};
    u32 reg_used = 0u;
    u32 clause_count = 0u;
    bool uses_tex = false;
    bool has_blend = false;
};

struct MaliDisasmSummary {
    u32 inst_count = 0u;
    u32 clause_count = 0u;
    u32 tex_count = 0u;
    u32 blend_count = 0u;
    bool valid_encoding = true;
};

[[nodiscard]] Result<MaliShaderKernel> compile_mali_shader(const GpuIrModule& ir, MaliArch arch) noexcept;
[[nodiscard]] Result<MaliDisasmSummary> validate_mali_kernel(const MaliShaderKernel& kernel,
                                                             MaliArch arch) noexcept;

/// ARM Mali GPU device supporting Bifrost G52 (Job Manager, 0 firmware) and
/// Valhall G610 (CSF with optional `mali_csffw.bin` + clean fallback).
class MaliDevice {
public:
    MaliDevice() noexcept = default;
    ~MaliDevice() noexcept { shutdown(); }

    MaliDevice(const MaliDevice&) = delete;
    MaliDevice& operator=(const MaliDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& gpu_mmio,
                                  MaliArch arch,
                                  ByteRef csf_firmware_blob = {}) noexcept;
    [[nodiscard]] Error init_fdt(PageBitmapAllocator& pages,
                                 const FdtSummary& fdt,
                                 ByteRef csf_firmware_blob = {}) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] MaliArch arch() const noexcept { return m_arch; }
    [[nodiscard]] bool has_3d_ready() const noexcept { return m_3d_ready; }
    [[nodiscard]] bool csf_fallback_active() const noexcept { return m_csf_fallback; }
    [[nodiscard]] MaliMmu& mmu() noexcept { return m_mmu; }
    [[nodiscard]] const MaliMmu& mmu() const noexcept { return m_mmu; }

    [[nodiscard]] Error submit_jm_job(u64 job_desc_va, u32 slot_idx) noexcept;
    [[nodiscard]] Error submit_csf_ring(u64 ring_va, u32 size_bytes) noexcept;
    void wait_idle() noexcept;
    [[nodiscard]] u32 submit_count() const noexcept { return m_submit_count; }

private:
    bool m_initialized = false;
    bool m_3d_ready = false;
    bool m_csf_fallback = false;
    MaliArch m_arch = MaliArch::Unknown;
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped_mmio = nullptr;
    usize m_mapped_mmio_bytes = 0u;
    MaliMmu m_mmu{};
    DmaBuffer m_csf_fw_dma{};
    DmaBuffer m_csf_ring_dma{};
    u32 m_submit_count = 0u;
};

/// OpenGL ES 3.0 backend backed by ARM Mali Bifrost JM / Valhall CSF.
class MaliGlEs3Context final : public GlEs3Driver {
public:
    using ProcAddressFn = GlEs3Driver::ProcAddressFn;

    MaliGlEs3Context() noexcept = default;
    ~MaliGlEs3Context() noexcept override;

    MaliGlEs3Context(const MaliGlEs3Context&) = delete;
    MaliGlEs3Context& operator=(const MaliGlEs3Context&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             MaliDevice& mali,
                             RkVop2DisplayDevice* display = nullptr) noexcept;
    void shutdown() noexcept;

    void make_current() noexcept;
    [[nodiscard]] static MaliGlEs3Context* current() noexcept;
    [[nodiscard]] static void* get_proc_address(const char* name) noexcept;
    [[nodiscard]] static ProcAddressFn get_proc_address_fn() noexcept {
        return &MaliGlEs3Context::get_proc_address;
    }

    // GlEs3Driver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::RockchipMali; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return "mali-gles3"; }
    [[nodiscard]] bool gles_is_initialized() const noexcept override { return m_initialized; }
    void gles_make_current() noexcept override { make_current(); }
    [[nodiscard]] void* resolve_proc(const char* proc_name) const noexcept override {
        return get_proc_address(proc_name);
    }
    [[nodiscard]] ProcAddressFn gles_proc_address_fn() const noexcept override {
        return &MaliGlEs3Context::get_proc_address;
    }
    void gles_flush() noexcept override;
    void gles_swap_buffers() noexcept override;
    void gles_set_vsync(bool enabled) noexcept override { m_vsync = enabled; }
    [[nodiscard]] Error resize_default_framebuffer(u32 old_res_id, u32 new_w, u32 new_h) noexcept override;

    [[nodiscard]] u32 draw_submit_count() const noexcept;

    struct Impl;

private:
    UniquePtr<Impl> m_impl{};
    bool m_initialized = false;
    bool m_vsync = true;
};

} // namespace keel::bare
