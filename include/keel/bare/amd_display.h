#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

enum class AmdDisplayArch : u8 {
    Unknown = 0,
    Dce11 = 1,
    Dce12 = 2,
    Dcn1_0 = 3,
    Dcn2_0 = 4,
    Dcn2_1 = 5,
    Dcn3_0 = 6,
    Dcn3_1 = 7,
    Dcn3_5 = 8,
};

inline constexpr u32 kAmdIpdsSignature = 0x53445049u; // "IPDS"

struct AmdIpDiscoveryInfo {
    AmdDisplayArch arch = AmdDisplayArch::Unknown;
    u8 dcn_major = 0u;
    u8 dcn_minor = 0u;
    u8 dcn_rev = 0u;
    u32 dce_base_dword_off[6]{};
    usize segment_count = 0u;
    bool from_ipds_table = false;
    StringRef name{};
};

/// Parses an AMD binary `IP_DISCOVERY` table (`"IPDS"` signature `0x53445049u`).
[[nodiscard]] Result<AmdIpDiscoveryInfo> parse_amd_ip_discovery(ByteRef blob) noexcept;

/// Classifies known AMD Radeon / Ryzen iGPU PCI device IDs (Polaris through Strix Point).
[[nodiscard]] Optional<AmdIpDiscoveryInfo> classify_amd_gpu_pci_id(u16 vendor_id,
                                                                   u16 device_id) noexcept;

/// Zero-blob AMD DCE 11/12 & DCN 1.0-3.5 `DisplayDriver` (atomic VSync page flip + 64x64 cursor).
class AmdDisplayDevice final : public DisplayDriver {
public:
    static constexpr u32 kMaxScanouts = 3u;
    static constexpr u32 kCursorSize = 64u;

    AmdDisplayDevice() noexcept = default;
    ~AmdDisplayDevice() noexcept override { shutdown(); }

    AmdDisplayDevice(const AmdDisplayDevice&) = delete;
    AmdDisplayDevice& operator=(const AmdDisplayDevice&) = delete;

    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages,
                                 PcieBus& bus,
                                 const PcieDeviceInfo& dev,
                                 u32 scanout_buffers = 2u) noexcept;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& mmio,
                                  MutByteRef visible_vram,
                                  u64 vram_phys_base,
                                  u16 device_id,
                                  ByteRef ip_discovery_blob = {},
                                  u32 scanout_buffers = 2u) noexcept;

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_dcn() const noexcept {
        return m_info.arch >= AmdDisplayArch::Dcn1_0;
    }
    [[nodiscard]] const AmdIpDiscoveryInfo& discovery_info() const noexcept { return m_info; }
    [[nodiscard]] u32 active_pipe() const noexcept { return m_pipe; }
    [[nodiscard]] u32 scanout_count() const noexcept override { return m_scanout_count; }
    [[nodiscard]] u32 active_scanout_index() const noexcept override { return m_active_buf; }
    [[nodiscard]] u32 back_scanout_index() const noexcept override {
        return (m_scanout_count > 1u) ? ((m_active_buf + 1u) % m_scanout_count) : 0u;
    }
    [[nodiscard]] MutByteRef scanout_bytes(u32 buffer_index) noexcept override {
        return (buffer_index < m_scanout_count) ? m_scanout_ref[buffer_index] : MutByteRef{};
    }
    [[nodiscard]] ByteRef scanout_bytes(u32 buffer_index) const noexcept override {
        if (buffer_index >= m_scanout_count) return {};
        const auto& r = m_scanout_ref[buffer_index];
        return ByteRef(r.data(), r.size());
    }
    [[nodiscard]] Error flip_scanout(u32 buffer_index, bool wait_vsync = true) noexcept override;
    [[nodiscard]] u64 scanout_phys(u32 idx) const noexcept {
        return (idx < m_scanout_count) ? m_scanout_phys[idx] : 0u;
    }
    [[nodiscard]] u64 scanout_gpu_addr(u32 idx) const noexcept {
        return (idx < m_scanout_count) ? m_scanout_gpu_addr[idx] : 0u;
    }

    [[nodiscard]] Error flip_next_buffer(bool wait_vsync = true) noexcept;

    // DisplayDriver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::Amd; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return m_info.name; }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{!m_cursor_ref.empty() && m_cursor_phys != 0u, m_scanout_count >= 2u, true, false, false, 7680u, 4320u};
    }
    [[nodiscard]] u32 display_width() const noexcept override { return m_fb.width; }
    [[nodiscard]] u32 display_height() const noexcept override { return m_fb.height; }
    [[nodiscard]] const FramebufferInfo& display_fb_info() const noexcept override { return m_fb; }
    [[nodiscard]] MutByteRef display_scanout_bytes() noexcept override {
        if (m_scanout_count == 0u) return {};
        return m_scanout_ref[back_scanout_index()];
    }
    [[nodiscard]] ByteRef display_scanout_bytes() const noexcept override {
        if (m_scanout_count == 0u) return {};
        const auto& r = m_scanout_ref[back_scanout_index()];
        return ByteRef(r.data(), r.size());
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
    [[nodiscard]] u8 display_backlight_percent() const noexcept override { return m_backlight_pct; }
    [[nodiscard]] Error display_set_backlight_percent(u8 percent) noexcept override;

private:
    bool m_initialized = false;
    AmdIpDiscoveryInfo m_info{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped_mmio = nullptr;
    usize m_mapped_mmio_bytes = 0u;
    u8* m_mapped_vram = nullptr;
    usize m_mapped_vram_bytes = 0u;
    u32 m_pipe = 0u;
    u32 m_dcn_base = 0u;

    FramebufferInfo m_fb{};
    u32 m_scanout_count = 0u;
    u32 m_active_buf = 0u;
    DmaBuffer m_scanout_dma[kMaxScanouts]{};
    MutByteRef m_scanout_ref[kMaxScanouts]{};
    u64 m_scanout_phys[kMaxScanouts]{};
    u64 m_scanout_gpu_addr[kMaxScanouts]{};

    DmaBuffer m_cursor_dma{};
    MutByteRef m_cursor_ref{};
    u64 m_cursor_phys = 0u;
    u64 m_cursor_gpu_addr = 0u;
    u32 m_cursor_hot_x = 0u;
    u32 m_cursor_hot_y = 0u;
    bool m_cursor_uploaded = false;
    u8 m_backlight_pct = 100u;
    mutable Mutex m_display_mu{};
};

} // namespace keel::bare
