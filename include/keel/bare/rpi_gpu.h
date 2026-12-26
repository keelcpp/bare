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

/// VideoCore Mailbox Property Channel 8 controller (`SetPowerState`, `SetClockRate`).
class VcMailbox {
public:
    static constexpr u32 kPropChannel = 8u;
    static constexpr u32 kTagSetPowerState = 0x00028001u;
    static constexpr u32 kTagSetClockRate = 0x00038002u;
    static constexpr u32 kPowerDeviceV3d = 10u;
    static constexpr u32 kClockV3d = 5u;

    VcMailbox() noexcept = default;
    ~VcMailbox() noexcept { shutdown(); }

    VcMailbox(const VcMailbox&) = delete;
    VcMailbox& operator=(const VcMailbox&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             GpuMmioIo& mbox_mmio,
                             bool is_bcm2712 = false) noexcept;
    [[nodiscard]] Error init_fdt(PageBitmapAllocator& pages, const FdtSummary& fdt) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_mmio != nullptr && m_msg_dma.is_valid(); }
    [[nodiscard]] Error set_power_state(u32 device_id, bool on) noexcept;
    [[nodiscard]] Error set_clock_rate(u32 clock_id, u32 hz) noexcept;
    [[nodiscard]] u32 call_count() const noexcept { return m_call_count; }

private:
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mbox{};
    u8* m_mapped_mbox = nullptr;
    usize m_mapped_mbox_bytes = 0u;
    DmaBuffer m_msg_dma{};
    u32 m_call_count = 0u;
};

/// Raspberry Pi 4/5 Hardware Video Scaler (`HVS`) + PixelValve `DisplayDriver`.
class RpiHvsDisplayDevice final : public DisplayDriver {
public:
    static constexpr u32 kMaxScanouts = 3u;
    static constexpr u32 kCursorSize = 64u;
    static constexpr u32 kDlistEndMarker = 0x80000000u;

    RpiHvsDisplayDevice() noexcept = default;
    ~RpiHvsDisplayDevice() noexcept override { shutdown(); }

    RpiHvsDisplayDevice(const RpiHvsDisplayDevice&) = delete;
    RpiHvsDisplayDevice& operator=(const RpiHvsDisplayDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& hvs_mmio,
                                  GpuMmioIo* pv_mmio,
                                  u32 width,
                                  u32 height,
                                  bool is_bcm2712 = false,
                                  u32 scanout_buffers = 2u) noexcept;
    [[nodiscard]] Error init_fdt(PageBitmapAllocator& pages,
                                 const FdtSummary& fdt,
                                 u32 width,
                                 u32 height) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_bcm2712() const noexcept { return m_is_2712; }
    [[nodiscard]] u32 active_channel() const noexcept { return m_channel; }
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
    [[nodiscard]] u32 current_dlist_head() const noexcept {
        LockGuard<Mutex> lk(m_display_mu);
        return m_last_dlist_head;
    }
    [[nodiscard]] u32 dlist_word_at(usize word_idx) const noexcept;
    [[nodiscard]] Error flip_next_buffer(bool wait_vsync = true) noexcept;

    // DisplayDriver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::RpiV3d; }
    [[nodiscard]] StringRef backend_name() const noexcept override {
        return m_is_2712 ? "RPi5 HVS (BCM2712)" : "RPi4 HVS (BCM2711)";
    }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{m_cursor_dma.is_valid(), m_scanout_count >= 2u, true, false, true, 4096u, 2160u};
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
    void rebuild_and_commit_dlist(u32 buf_idx, bool cursor_vis, u32 cx, u32 cy) noexcept;

    bool m_initialized = false;
    bool m_is_2712 = false;
    u32 m_channel = 0u;
    GpuMmioIo* m_hvs = nullptr;
    GpuMmioIo* m_pv = nullptr;
    LiveMmioIo m_live_hvs{};
    LiveMmioIo m_live_pv{};
    u8* m_mapped_hvs = nullptr;
    usize m_mapped_hvs_bytes = 0u;
    u8* m_mapped_pv = nullptr;
    usize m_mapped_pv_bytes = 0u;

    FramebufferInfo m_fb{};
    u32 m_scanout_count = 0u;
    u32 m_active_buf = 0u;
    DmaBuffer m_scanout_dma[kMaxScanouts]{};

    DmaBuffer m_cursor_dma{};
    bool m_cursor_uploaded = false;
    bool m_cursor_visible = false;
    u32 m_cursor_x = 0u;
    u32 m_cursor_y = 0u;
    u32 m_cursor_hot_x = 0u;
    u32 m_cursor_hot_y = 0u;
    u32 m_dlist_slot = 0u;
    u32 m_last_dlist_head = 0u;
    mutable Mutex m_display_mu{};
};

/// Single-level 4 KiB GPU MMU for Broadcom V3D 4.2 / 7.1 (up to 4 GiB VA).
class V3dMmu {
public:
    static constexpr u32 kPteValid = 1u << 28;
    static constexpr u32 kPteWritable = 1u << 29;

    V3dMmu() noexcept = default;
    ~V3dMmu() noexcept { shutdown(); }

    V3dMmu(const V3dMmu&) = delete;
    V3dMmu& operator=(const V3dMmu&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages, GpuMmioIo& hub_mmio, usize pt_pages = 1u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_hub != nullptr && m_pt_dma.is_valid(); }
    [[nodiscard]] Error map_pages(u32 gpu_va, u64 phys_addr, usize page_count, bool writable = true) noexcept;
    void unmap_pages(u32 gpu_va, usize page_count) noexcept;
    void flush_tlb() noexcept;
    [[nodiscard]] Optional<u64> translate(u32 gpu_va) const noexcept;
    [[nodiscard]] usize entry_count() const noexcept { return m_entry_count; }
    [[nodiscard]] u64 va_limit_bytes() const noexcept {
        return as<u64>(m_entry_count) * as<u64>(kPageSize);
    }

private:
    GpuMmioIo* m_hub = nullptr;
    DmaBuffer m_pt_dma{};
    usize m_entry_count = 0u;
};

/// Compiled Broadcom V3D 4.2 / 7.1 64-bit QPU shader kernel.
struct V3dQpuKernel {
    u32 v3d_ver = 42u; // 42 = RPi4 V3D 4.2, 71 = RPi5 V3D 7.1
    GpuShaderStage stage = GpuShaderStage::Vertex;
    Array<u8> code{};
    u32 unif_count = 0u;
    u32 vary_count = 0u;
    u32 rf_used = 0u;
    bool uses_thrsw = false;
    bool uses_tmu = false;
};

struct V3dQpuDisasmSummary {
    u32 inst_count = 0u;
    u32 thrsw_count = 0u;
    u32 ldvary_count = 0u;
    u32 tmu_count = 0u;
    bool has_delay_slots_after_thrsw = true;
};

[[nodiscard]] Result<V3dQpuKernel> compile_v3d_qpu_shader(const GpuIrModule& ir, u32 v3d_ver) noexcept;
[[nodiscard]] Result<V3dQpuDisasmSummary> validate_v3d_qpu_kernel(const V3dQpuKernel& kernel,
                                                                  u32 v3d_ver) noexcept;

struct V3dCleDrawParams {
    u32 width = 1280u;
    u32 height = 800u;
    u32 clip_x = 0u;
    u32 clip_y = 0u;
    u32 clip_w = 0u;
    u32 clip_h = 0u;
    u32 tile_alloc_va = 0u;
    u32 tile_alloc_size = 0u;
    u32 tile_state_va = 0u;
    u32 shader_state_va = 0u;
    u32 rt_color_va = 0u;
    bool rt_is_bgra = true;
    i32 vp_cx_fixed16 = 0;
    i32 vp_cy_fixed16 = 0;
    u32 clear_color_rgba = 0xFF000000u;
    u32 vertex_count = 0u;
    u32 instance_count = 1u;
    u32 prim_mode = 4u; // triangles
    bool indexed = false;
    u32 index_va = 0u;
    u32 index_type = 0u; // 0 = u16, 1 = u32
    bool blend_enable = false;
    bool stencil_enable = false;
    bool depth_test = false;
};

void build_v3d_bcl(Array<u8>& out_bcl, const V3dCleDrawParams& p, u32 v3d_ver) noexcept;
void build_v3d_rcl(Array<u8>& out_rcl, const V3dCleDrawParams& p, u32 v3d_ver) noexcept;

/// Broadcom V3D 4.2 / 7.1 Control List Executor device.
class V3dDevice {
public:
    V3dDevice() noexcept = default;
    ~V3dDevice() noexcept { shutdown(); }

    V3dDevice(const V3dDevice&) = delete;
    V3dDevice& operator=(const V3dDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& hub_mmio,
                                  GpuMmioIo& core_mmio,
                                  u32 v3d_ver = 42u) noexcept;
    [[nodiscard]] Error init_fdt(PageBitmapAllocator& pages, const FdtSummary& fdt) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u32 v3d_ver() const noexcept { return m_v3d_ver; }
    [[nodiscard]] V3dMmu& mmu() noexcept { return m_mmu; }
    [[nodiscard]] const V3dMmu& mmu() const noexcept { return m_mmu; }
    [[nodiscard]] Error submit_cl(u32 bcl_va, u32 bcl_size, u32 rcl_va, u32 rcl_size) noexcept;
    [[nodiscard]] u32 bfc_count() const noexcept { return m_bfc; }
    [[nodiscard]] u32 rfc_count() const noexcept { return m_rfc; }

private:
    bool m_initialized = false;
    u32 m_v3d_ver = 42u;
    GpuMmioIo* m_hub = nullptr;
    GpuMmioIo* m_core = nullptr;
    LiveMmioIo m_live_hub{};
    LiveMmioIo m_live_core{};
    u8* m_mapped_hub = nullptr;
    usize m_mapped_hub_bytes = 0u;
    u8* m_mapped_core = nullptr;
    usize m_mapped_core_bytes = 0u;
    V3dMmu m_mmu{};
    u32 m_bfc = 0u;
    u32 m_rfc = 0u;
};

/// OpenGL ES 3.0 backend backed by Broadcom V3D 4.2 / 7.1 TBDR (`QPU` + `BCL`/`RCL`).
class V3dGlEs3Context final : public GlEs3Driver {
public:
    using ProcAddressFn = GlEs3Driver::ProcAddressFn;

    V3dGlEs3Context() noexcept = default;
    ~V3dGlEs3Context() noexcept override;

    V3dGlEs3Context(const V3dGlEs3Context&) = delete;
    V3dGlEs3Context& operator=(const V3dGlEs3Context&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             V3dDevice& v3d,
                             RpiHvsDisplayDevice* display = nullptr) noexcept;
    void shutdown() noexcept;

    void make_current() noexcept;
    [[nodiscard]] static V3dGlEs3Context* current() noexcept;
    [[nodiscard]] static void* get_proc_address(const char* name) noexcept;
    [[nodiscard]] static ProcAddressFn get_proc_address_fn() noexcept {
        return &V3dGlEs3Context::get_proc_address;
    }

    // GlEs3Driver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::RpiV3d; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return "v3d-qpu-gles3"; }
    [[nodiscard]] bool gles_is_initialized() const noexcept override { return m_initialized; }
    void gles_make_current() noexcept override { make_current(); }
    [[nodiscard]] void* resolve_proc(const char* proc_name) const noexcept override {
        return get_proc_address(proc_name);
    }
    [[nodiscard]] ProcAddressFn gles_proc_address_fn() const noexcept override {
        return &V3dGlEs3Context::get_proc_address;
    }
    void gles_flush() noexcept override;
    void gles_swap_buffers() noexcept override;
    void gles_set_vsync(bool enabled) noexcept override { m_vsync = enabled; }
    [[nodiscard]] Error resize_default_framebuffer(u32 old_res_id, u32 new_w, u32 new_h) noexcept override;

    [[nodiscard]] usize last_bcl_bytes() const noexcept;
    [[nodiscard]] usize last_rcl_bytes() const noexcept;
    [[nodiscard]] u32 draw_submit_count() const noexcept;

    struct Impl;

private:
    UniquePtr<Impl> m_impl{};
    bool m_initialized = false;
    bool m_vsync = true;
};

} // namespace keel::bare
