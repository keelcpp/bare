#pragma once

#include "keel/array.h"
#include "keel/bare/dma.h"
#include "keel/bare/edid.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/gpu_ir.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/smart_ptr.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

enum class IntelGen : u8 {
    Unknown = 0,
    Gen9 = 9,
    Gen11 = 11,
    Gen12 = 12,
};

struct IntelSkuInfo {
    u16 device_id = 0u;
    IntelGen gen = IntelGen::Unknown;
    bool default_requires_guc = false;
    StringRef name{};
};

[[nodiscard]] Optional<IntelSkuInfo> classify_intel_gpu_pci_id(u16 vendor_id,
                                                               u16 device_id) noexcept;

struct IntelGpuInitOptions {
    u32 pref_width = 1280u;
    u32 pref_height = 800u;
    u32 pref_dpi = 0u;
    u32 scanout_buffers = 2u; // 2 or 3 linear buffers
    bool enable_3d = true;
    bool force_require_guc = false;
    ByteRef guc_firmware_blob{};
};

/// 64-bit Global Graphics Translation Table (GGTT) manager over BAR0 + 0x800000.
class IntelGgtt {
public:
    static constexpr usize kBar0GgttOffset = 0x800000u;
    static constexpr u64 kPteValid = 1ULL << 0;
    static constexpr u64 kPteLlc = 1ULL << 1;

    IntelGgtt() noexcept = default;
    ~IntelGgtt() noexcept { shutdown(); }

    IntelGgtt(const IntelGgtt&) = delete;
    IntelGgtt& operator=(const IntelGgtt&) = delete;

    [[nodiscard]] Error init(GpuMmioIo& bar0,
                             usize entry_count,
                             usize reserved_low_pages = 256u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_mmio != nullptr && m_entry_count > 0u; }
    [[nodiscard]] usize entry_count() const noexcept { return m_entry_count; }
    [[nodiscard]] u64 alloc_pages(usize page_count) noexcept;
    void free_pages(u64 ggtt_offset, usize page_count) noexcept;
    [[nodiscard]] Error map_pages(u64 ggtt_offset, u64 phys_addr, usize page_count, bool cacheable = true) noexcept;
    void unmap_pages(u64 ggtt_offset, usize page_count) noexcept;
    [[nodiscard]] u64 read_pte(usize index) const noexcept;
    [[nodiscard]] u64 boot_gop_surf_offset() const noexcept { return m_boot_reserved_end; }
    void set_boot_reserved_end(u64 end_offset) noexcept;

private:
    GpuMmioIo* m_mmio = nullptr;
    usize m_entry_count = 0u;
    usize m_next_free_page = 256u;
    u64 m_boot_reserved_end = 0u;
    Array<u8> m_used_bitmap{};
};

/// 48-bit 4-level Per-Process Graphics Translation Table (PML4 -> PDPT -> PD -> PT).
class IntelPpgtt48 {
public:
    static constexpr u64 kPtePresent = 1ULL << 0;
    static constexpr u64 kPteWrite = 1ULL << 1;
    static constexpr u64 kPteUser = 1ULL << 2;
    static constexpr u64 kPtePwt = 1ULL << 3;
    static constexpr u64 kPtePcd = 1ULL << 4;
    static constexpr u64 kPteAddrMask = 0x000FFFFFFFFFF000ULL;

    IntelPpgtt48() noexcept = default;
    ~IntelPpgtt48() noexcept { shutdown(); }

    IntelPpgtt48(const IntelPpgtt48&) = delete;
    IntelPpgtt48& operator=(const IntelPpgtt48&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_pages != nullptr && m_pml4_phys != 0u; }
    [[nodiscard]] u64 pml4_phys() const noexcept { return m_pml4_phys; }
    [[nodiscard]] usize allocated_table_pages() const noexcept { return m_tables.size(); }

    [[nodiscard]] Error map_pages(u64 gpu_va, u64 phys_addr, usize page_count, bool writable = true, bool uncached = false) noexcept;
    void unmap_pages(u64 gpu_va, usize page_count) noexcept;
    [[nodiscard]] Optional<u64> translate(u64 gpu_va) const noexcept;

private:
    [[nodiscard]] u64* alloc_table(u64& out_phys) noexcept;
    [[nodiscard]] u64* phys_to_table(u64 phys) const noexcept;

    PageBitmapAllocator* m_pages = nullptr;
    u64 m_pml4_phys = 0u;
    u64* m_pml4_virt = nullptr;
    Array<DmaBuffer> m_tables{};
};

/// Compiled Intel EU shader binary (128-bit instructions, Gen9 or Gen12 Xe).
struct IntelEuKernel {
    IntelGen gen = IntelGen::Gen9;
    GpuShaderStage stage = GpuShaderStage::Vertex;
    Array<u8> code{};
    u32 grf_used = 0u;
    u32 simd_width = 8u;
    u32 urb_read_len = 1u;
    u32 binding_table_count = 0u;
    bool uses_kill = false;
};

struct IntelEuDisasmSummary {
    u32 inst_count = 0u;
    u32 send_count = 0u;
    u32 math_count = 0u;
    u32 swsb_annotated_count = 0u;
    u32 branch_count = 0u;
    u32 src_mod_count = 0u;
    bool has_eot = false;
    bool balanced_cf = true;
    bool jip_uip_valid = true;
};

/// Compiles `KeelGpuIr` into 128-bit Intel EU machine code (Gen9 / Gen12 Xe).
[[nodiscard]] Result<IntelEuKernel> compile_intel_eu_shader(const GpuIrModule& ir,
                                                            IntelGen gen) noexcept;

/// Decodes and validates a compiled Intel EU kernel (alignment, opcodes, Gen12 SWSB, CF balance, EOT).
[[nodiscard]] Result<IntelEuDisasmSummary> validate_intel_eu_kernel(const IntelEuKernel& kernel,
                                                                    IntelGen gen) noexcept;

/// Intel Gen9-Gen12 Xe Display + Execlist Engine (`RCS0` / `BCS0`).
class IntelGpuDevice final : public DisplayDriver {
public:
    static constexpr u32 kMaxScanouts = 3u;
    static constexpr u32 kCursorSize = 64u;
    static constexpr u32 kRcs0Base = 0x02000u;
    static constexpr u32 kBcs0Base = 0x22000u;

    struct EngineLrca {
        u32 mmio_base = 0u;
        DmaBuffer hws_dma{};
        DmaBuffer ring_dma{};
        DmaBuffer ctx_dma{};
        u64 hws_ggtt = 0u;
        u64 ring_ggtt = 0u;
        u64 ctx_ggtt = 0u;
        u32 ring_tail = 0u;
        u32 submit_count = 0u;
        u64 last_fence = 0u;
        bool ready = false;
    };

    IntelGpuDevice() noexcept = default;
    ~IntelGpuDevice() noexcept override { shutdown(); }

    IntelGpuDevice(const IntelGpuDevice&) = delete;
    IntelGpuDevice& operator=(const IntelGpuDevice&) = delete;

    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages,
                                 PcieBus& bus,
                                 const PcieDeviceInfo& dev,
                                 const IntelGpuInitOptions& opts = {}) noexcept;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& bar0_mmio,
                                  MutByteRef aperture_mem,
                                  u64 aperture_phys,
                                  u16 device_id,
                                  const IntelGpuInitOptions& opts = {}) noexcept;

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] IntelGen gen() const noexcept { return m_sku.gen; }
    [[nodiscard]] const IntelSkuInfo& sku() const noexcept { return m_sku; }
    [[nodiscard]] bool has_3d_engine() const noexcept { return m_3d_ready; }
    [[nodiscard]] bool guc_fallback_active() const noexcept { return m_guc_fallback; }
    [[nodiscard]] u32 active_pipe() const noexcept { return m_pipe; }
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
    [[nodiscard]] u64 scanout_ggtt(u32 idx) const noexcept {
        return (idx < m_scanout_count) ? m_scanout_ggtt[idx] : 0u;
    }
    [[nodiscard]] u64 scanout_phys(u32 idx) const noexcept {
        return (idx < m_scanout_count) ? m_scanout_dma[idx].phys() : 0u;
    }
    [[nodiscard]] IntelGgtt& ggtt() noexcept { return m_ggtt; }
    [[nodiscard]] const IntelGgtt& ggtt() const noexcept { return m_ggtt; }
    [[nodiscard]] IntelPpgtt48& ppgtt() noexcept { return m_ppgtt; }
    [[nodiscard]] const IntelPpgtt48& ppgtt() const noexcept { return m_ppgtt; }
    [[nodiscard]] const EngineLrca& rcs0() const noexcept { return m_rcs0; }
    [[nodiscard]] const EngineLrca& bcs0() const noexcept { return m_bcs0; }
    [[nodiscard]] GpuMmioIo* mmio() const noexcept { return m_mmio; }

    [[nodiscard]] Error forcewake_get(u32 domain_mask) noexcept;
    void forcewake_put(u32 domain_mask) noexcept;
    [[nodiscard]] Error flip_next_buffer(bool wait_vsync = true) noexcept;
    [[nodiscard]] Error submit_batch_buffer(u64 batch_gpu_va, u32 batch_bytes, bool is_blitter = false) noexcept;
    [[nodiscard]] u64 rcs0_submit_count() const noexcept { return as<u64>(m_rcs0.submit_count); }

    // DisplayDriver overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::Intel; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return m_sku.name; }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{m_cursor_dma.is_valid() && m_cursor_ggtt != 0u, m_scanout_count >= 2u, true, m_has_edid, m_3d_ready, 4096u, 4096u};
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
    [[nodiscard]] bool read_edid(EdidInfo& out) const noexcept override {
        if (!m_has_edid) return false;
        out = m_edid;
        return true;
    }
    [[nodiscard]] u8 display_backlight_percent() const noexcept override { return m_backlight_pct; }
    [[nodiscard]] Error display_set_backlight_percent(u8 percent) noexcept override;

    // Encodes Intel sign-magnitude CUR_POS coordinate (exposed for unit tests).
    [[nodiscard]] static u32 encode_cursor_pos_reg(i32 x, i32 y) noexcept;

private:
    [[nodiscard]] Error init_engine_lrca(PageBitmapAllocator& pages, EngineLrca& eng, u32 mmio_base) noexcept;
    void destroy_engine_lrca(EngineLrca& eng) noexcept;
    [[nodiscard]] bool read_edid_gmbus() noexcept;
    [[nodiscard]] bool read_edid_dp_aux() noexcept;

    bool m_initialized = false;
    bool m_3d_ready = false;
    bool m_guc_fallback = false;
    bool m_has_edid = false;
    EdidInfo m_edid{};
    IntelSkuInfo m_sku{};

    PageBitmapAllocator* m_pages = nullptr;
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped_bar0 = nullptr;
    usize m_mapped_bar0_bytes = 0u;
    MutByteRef m_aperture{};
    u64 m_aperture_phys = 0u;

    u32 m_pipe = 0u;
    FramebufferInfo m_fb{};
    u32 m_scanout_count = 0u;
    u32 m_active_buf = 0u;
    DmaBuffer m_scanout_dma[kMaxScanouts]{};
    u64 m_scanout_ggtt[kMaxScanouts]{};

    DmaBuffer m_cursor_dma{};
    u64 m_cursor_ggtt = 0u;
    i32 m_cursor_hot_x = 0;
    i32 m_cursor_hot_y = 0;
    bool m_cursor_uploaded = false;
    u8 m_backlight_pct = 100u;
    mutable Mutex m_display_mu{};

    DmaBuffer m_guc_fw_dma{};
    u64 m_guc_fw_ggtt = 0u;

    IntelGgtt m_ggtt{};
    IntelPpgtt48 m_ppgtt{};
    EngineLrca m_rcs0{};
    EngineLrca m_bcs0{};
    u32 m_forcewake_refs[3]{};
};

// Low-level Gen9/Gen12 3D batch buffer packet builders (shared by `intel_ring_3d.cpp` and `intel_gles3.cpp`).
struct Intel3dBatchState {
    u64 surface_state_base = 0u;
    u64 dynamic_state_base = 0u;
    u64 instruction_base = 0u;
    u64 vs_kernel_offset = 0u;
    u64 ps_kernel_offset = 0u;
    u32 vs_grf_count = 4u;
    u32 ps_grf_count = 4u;
    u32 ps_simd_width = 8u;
    u32 urb_vs_entries = 64u;
    u32 binding_table_offset = 0u;
    u32 sampler_state_offset = 0u;
    u32 blend_state_offset = 0u;
    u32 cc_state_offset = 0u;
    bool scissor_enable = false;
    u32 scissor_state_offset = 0u;
    u64 vs_const_va = 0u;
    u32 vs_const_len = 0u;
    u64 ps_const_va = 0u;
    u32 ps_const_len = 0u;
    bool has_index_buffer = false;
    u64 index_buffer_va = 0u;
    u32 index_buffer_size = 0u;
    u32 index_format = 1u; // 0=u16, 1=u32
    u32 vertex_buffer_count = 0u;
    u64 vertex_buffer_va[8]{};
    u32 vertex_buffer_size[8]{};
    u32 vertex_buffer_stride[8]{};
    u32 vertex_elem_count = 0u;
    u32 vertex_elem_fmt[8]{};
    u32 vertex_elem_buf[8]{};
    u32 vertex_elem_off[8]{};
    u32 vertex_elem_div[8]{};
    u32 vertex_count = 0u;
    u32 start_vertex = 0u;
    u32 instance_count = 1u;
    u32 prim_topology = 4u; // 3DPRIM_TRILIST
    bool depth_test = false;
    bool depth_write = false;
    u32 depth_func = 0x0203u;
    bool stencil_test = false;
    u32 stencil_func = 0x0207u;
    u32 stencil_ref = 0u;
    u32 stencil_read_mask = 0xFFu;
    u32 stencil_write_mask = 0xFFu;
    bool blend_enable = false;
    bool ps_uses_kill = false;
    u64 fence_gpu_va = 0u;
    u64 fence_value = 0u;
};

void build_intel_3d_batch(Array<u32>& out_dwords,
                          IntelGen gen,
                          const Intel3dBatchState& st) noexcept;

/// OpenGL ES 3.0 backend backed by Intel Gen9-Gen12 Xe (`RCS0` + 128-bit EU ISA).
class IntelGlEs3Context final : public GlEs3Driver {
public:
    using ProcAddressFn = GlEs3Driver::ProcAddressFn;

    IntelGlEs3Context() noexcept = default;
    ~IntelGlEs3Context() noexcept override;

    IntelGlEs3Context(const IntelGlEs3Context&) = delete;
    IntelGlEs3Context& operator=(const IntelGlEs3Context&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages, IntelGpuDevice& gpu) noexcept;
    void shutdown() noexcept;

    void make_current() noexcept;
    [[nodiscard]] static IntelGlEs3Context* current() noexcept;
    [[nodiscard]] static void* get_proc_address(const char* name) noexcept;
    [[nodiscard]] static ProcAddressFn get_proc_address_fn() noexcept {
        return &IntelGlEs3Context::get_proc_address;
    }

    // GlEs3Driver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::Intel; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return "intel-eu-gles3"; }
    [[nodiscard]] bool gles_is_initialized() const noexcept override { return m_initialized; }
    void gles_make_current() noexcept override { make_current(); }
    [[nodiscard]] void* resolve_proc(const char* proc_name) const noexcept override {
        return get_proc_address(proc_name);
    }
    [[nodiscard]] ProcAddressFn gles_proc_address_fn() const noexcept override {
        return &IntelGlEs3Context::get_proc_address;
    }
    void gles_flush() noexcept override;
    void gles_swap_buffers() noexcept override;
    void gles_set_vsync(bool enabled) noexcept override { m_vsync = enabled; }
    [[nodiscard]] Error resize_default_framebuffer(u32 old_res_id, u32 new_w, u32 new_h) noexcept override;

    // Host test inspection helpers
    [[nodiscard]] usize last_batch_dword_count() const noexcept;
    [[nodiscard]] u32 draw_submit_count() const noexcept;

    struct Impl;

private:
    UniquePtr<Impl> m_impl{};
    bool m_initialized = false;
    bool m_vsync = true;
};

} // namespace keel::bare
