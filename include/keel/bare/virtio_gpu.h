#pragma once

#include "keel/array.h"
#include "keel/atomic.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/sync.h"
#include "keel/bare/dma.h"
#include "keel/bare/edid.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"

namespace keel::bare {

constexpr u32 kVirtioGpuDeviceId = 16u;
constexpr u16 kVirtioGpuPciVendorId = 0x1AF4u;
constexpr u16 kVirtioGpuPciDeviceId = 0x1050u;

constexpr u32 kVirtioGpuFeatureVirgl = 1u << 0;
constexpr u32 kVirtioGpuFeatureEdid = 1u << 1;

constexpr u32 kVirtioGpuFlagFence = 1u << 0;

constexpr u32 kVirtioGpuCapsetVirgl = 1u;
constexpr u32 kVirtioGpuCapsetVirgl2 = 2u;

// 2D commands
constexpr u32 kVirtioGpuCmdGetDisplayInfo = 0x0100u;
constexpr u32 kVirtioGpuCmdResourceCreate2d = 0x0101u;
constexpr u32 kVirtioGpuCmdResourceUnref = 0x0102u;
constexpr u32 kVirtioGpuCmdSetScanout = 0x0103u;
constexpr u32 kVirtioGpuCmdResourceFlush = 0x0104u;
constexpr u32 kVirtioGpuCmdTransferToHost2d = 0x0105u;
constexpr u32 kVirtioGpuCmdResourceAttachBacking = 0x0106u;
constexpr u32 kVirtioGpuCmdResourceDetachBacking = 0x0107u;
constexpr u32 kVirtioGpuCmdGetCapsetInfo = 0x0108u;
constexpr u32 kVirtioGpuCmdGetCapset = 0x0109u;
constexpr u32 kVirtioGpuCmdGetEdid = 0x010Au;

constexpr u32 kVirtioGpuEventDisplay = 1u << 0;

// 3D (VirGL) commands
constexpr u32 kVirtioGpuCmdCtxCreate = 0x0200u;
constexpr u32 kVirtioGpuCmdCtxDestroy = 0x0201u;
constexpr u32 kVirtioGpuCmdCtxAttachResource = 0x0202u;
constexpr u32 kVirtioGpuCmdCtxDetachResource = 0x0203u;
constexpr u32 kVirtioGpuCmdResourceCreate3d = 0x0204u;
constexpr u32 kVirtioGpuCmdTransferToHost3d = 0x0205u;
constexpr u32 kVirtioGpuCmdTransferFromHost3d = 0x0206u;
constexpr u32 kVirtioGpuCmdSubmit3d = 0x0207u;

// Cursor commands (cursorq)
constexpr u32 kVirtioGpuCmdUpdateCursor = 0x0300u;
constexpr u32 kVirtioGpuCmdMoveCursor = 0x0301u;

// Responses
constexpr u32 kVirtioGpuRespOkNodata = 0x1100u;
constexpr u32 kVirtioGpuRespOkDisplayInfo = 0x1101u;
constexpr u32 kVirtioGpuRespOkCapsetInfo = 0x1102u;
constexpr u32 kVirtioGpuRespOkCapset = 0x1103u;
constexpr u32 kVirtioGpuRespOkEdid = 0x1104u;

// Formats
constexpr u32 kVirtioGpuFormatB8G8R8A8Unorm = 1u;
constexpr u32 kVirtioGpuFormatB8G8R8X8Unorm = 2u;
constexpr u32 kVirtioGpuFormatR8G8B8A8Unorm = 67u;
constexpr u32 kVirtioGpuFormatR8G8B8X8Unorm = 134u;

constexpr usize kVirtioGpuMaxScanouts = 16u;
constexpr u32 kVirtioGpuCursorSize = 64u;

struct VirtioGpuCtrlHdr {
    u32 type = 0u;
    u32 flags = 0u;
    u64 fence_id = 0u;
    u32 ctx_id = 0u;
    u8 ring_idx = 0u;
    u8 padding[3]{};
};
static_assert(sizeof(VirtioGpuCtrlHdr) == 24u, "VirtioGpuCtrlHdr must be 24 bytes");

struct VirtioGpuRect {
    u32 x = 0u;
    u32 y = 0u;
    u32 width = 0u;
    u32 height = 0u;
};
static_assert(sizeof(VirtioGpuRect) == 16u, "VirtioGpuRect must be 16 bytes");

struct VirtioGpuBox {
    u32 x = 0u;
    u32 y = 0u;
    u32 z = 0u;
    u32 w = 0u;
    u32 h = 0u;
    u32 d = 0u;
};
static_assert(sizeof(VirtioGpuBox) == 24u, "VirtioGpuBox must be 24 bytes");

struct VirtioGpuDisplayOne {
    VirtioGpuRect r{};
    u32 enabled = 0u;
    u32 flags = 0u;
};
static_assert(sizeof(VirtioGpuDisplayOne) == 24u, "VirtioGpuDisplayOne must be 24 bytes");

struct VirtioGpuRespDisplayInfo {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuDisplayOne pmodes[kVirtioGpuMaxScanouts]{};
};
static_assert(sizeof(VirtioGpuRespDisplayInfo) == 408u, "VirtioGpuRespDisplayInfo must be 408 bytes");

struct VirtioGpuResourceCreate2d {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 format = 0u;
    u32 width = 0u;
    u32 height = 0u;
};
static_assert(sizeof(VirtioGpuResourceCreate2d) == 40u, "VirtioGpuResourceCreate2d must be 40 bytes");

struct VirtioGpuResourceUnref {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuResourceUnref) == 32u, "VirtioGpuResourceUnref must be 32 bytes");

struct VirtioGpuSetScanout {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuRect r{};
    u32 scanout_id = 0u;
    u32 resource_id = 0u;
};
static_assert(sizeof(VirtioGpuSetScanout) == 48u, "VirtioGpuSetScanout must be 48 bytes");

struct VirtioGpuResourceFlush {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuRect r{};
    u32 resource_id = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuResourceFlush) == 48u, "VirtioGpuResourceFlush must be 48 bytes");

struct VirtioGpuTransferToHost2d {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuRect r{};
    u64 offset = 0u;
    u32 resource_id = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuTransferToHost2d) == 56u, "VirtioGpuTransferToHost2d must be 56 bytes");

struct VirtioGpuMemEntry {
    u64 addr = 0u;
    u32 length = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuMemEntry) == 16u, "VirtioGpuMemEntry must be 16 bytes");

struct VirtioGpuResourceAttachBacking {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 nr_entries = 0u;
};
static_assert(sizeof(VirtioGpuResourceAttachBacking) == 32u, "VirtioGpuResourceAttachBacking must be 32 bytes");

struct VirtioGpuResourceDetachBacking {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuResourceDetachBacking) == 32u, "VirtioGpuResourceDetachBacking must be 32 bytes");

struct VirtioGpuCursorPos {
    u32 scanout_id = 0u;
    u32 x = 0u;
    u32 y = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuCursorPos) == 16u, "VirtioGpuCursorPos must be 16 bytes");

struct VirtioGpuUpdateCursor {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuCursorPos pos{};
    u32 resource_id = 0u;
    u32 hot_x = 0u;
    u32 hot_y = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuUpdateCursor) == 56u, "VirtioGpuUpdateCursor must be 56 bytes");

struct VirtioGpuGetCapsetInfo {
    VirtioGpuCtrlHdr hdr{};
    u32 capset_index = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuGetCapsetInfo) == 32u, "VirtioGpuGetCapsetInfo must be 32 bytes");

struct VirtioGpuRespCapsetInfo {
    VirtioGpuCtrlHdr hdr{};
    u32 capset_id = 0u;
    u32 capset_max_version = 0u;
    u32 capset_max_size = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuRespCapsetInfo) == 40u, "VirtioGpuRespCapsetInfo must be 40 bytes");

struct VirtioGpuGetCapset {
    VirtioGpuCtrlHdr hdr{};
    u32 capset_id = 0u;
    u32 capset_version = 0u;
};
static_assert(sizeof(VirtioGpuGetCapset) == 32u, "VirtioGpuGetCapset must be 32 bytes");

struct VirtioGpuCtxCreate {
    VirtioGpuCtrlHdr hdr{};
    u32 nlen = 0u;
    u32 context_init = 0u;
    char debug_name[64]{};
};
static_assert(sizeof(VirtioGpuCtxCreate) == 96u, "VirtioGpuCtxCreate must be 96 bytes");

struct VirtioGpuCtxDestroy {
    VirtioGpuCtrlHdr hdr{};
};
static_assert(sizeof(VirtioGpuCtxDestroy) == 24u, "VirtioGpuCtxDestroy must be 24 bytes");

struct VirtioGpuCtxResource {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuCtxResource) == 32u, "VirtioGpuCtxResource must be 32 bytes");

struct VirtioGpuResourceCreate3d {
    VirtioGpuCtrlHdr hdr{};
    u32 resource_id = 0u;
    u32 target = 0u;
    u32 format = 0u;
    u32 bind = 0u;
    u32 width = 0u;
    u32 height = 0u;
    u32 depth = 0u;
    u32 array_size = 0u;
    u32 last_level = 0u;
    u32 nr_samples = 0u;
    u32 flags = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuResourceCreate3d) == 72u, "VirtioGpuResourceCreate3d must be 72 bytes");

struct VirtioGpuTransferHost3d {
    VirtioGpuCtrlHdr hdr{};
    VirtioGpuBox box{};
    u64 offset = 0u;
    u32 resource_id = 0u;
    u32 level = 0u;
    u32 stride = 0u;
    u32 layer_stride = 0u;
};
static_assert(sizeof(VirtioGpuTransferHost3d) == 72u, "VirtioGpuTransferHost3d must be 72 bytes");

struct VirtioGpuCmdSubmit {
    VirtioGpuCtrlHdr hdr{};
    u32 size = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuCmdSubmit) == 32u, "VirtioGpuCmdSubmit must be 32 bytes");

struct VirtioGpuCmdGetEdid {
    VirtioGpuCtrlHdr hdr{};
    u32 scanout = 0u;
    u32 padding = 0u;
};
static_assert(sizeof(VirtioGpuCmdGetEdid) == 32u, "VirtioGpuCmdGetEdid must be 32 bytes");

struct VirtioGpuRespEdid {
    VirtioGpuCtrlHdr hdr{};
    u32 size = 0u;
    u32 padding = 0u;
    u8 edid[1024]{};
};
static_assert(sizeof(VirtioGpuRespEdid) == 1056u, "VirtioGpuRespEdid must be 1056 bytes");

class VirtioGpuDevice final : public DisplayDriver {
public:
    VirtioGpuDevice() noexcept = default;
    ~VirtioGpuDevice() noexcept override;

    VirtioGpuDevice(const VirtioGpuDevice&) = delete;
    VirtioGpuDevice& operator=(const VirtioGpuDevice&) = delete;
    VirtioGpuDevice(VirtioGpuDevice&&) = delete;
    VirtioGpuDevice& operator=(VirtioGpuDevice&&) = delete;

    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages,
                                 PcieBus& bus,
                                 const PcieDeviceInfo& dev,
                                 u32 pref_width = 1280u,
                                 u32 pref_height = 800u,
                                 bool force_pref_size = false,
                                 u32 pref_dpi = 0u) noexcept;
    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages,
                                  u64 mmio_phys,
                                  u32 pref_width = 1280u,
                                  u32 pref_height = 800u,
                                  bool force_pref_size = false,
                                  u32 pref_dpi = 0u) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool has_virgl() const noexcept { return m_has_virgl; }
    [[nodiscard]] bool has_virgl2() const noexcept { return m_capset_id == kVirtioGpuCapsetVirgl2; }
    [[nodiscard]] bool has_edid() const noexcept { return m_has_edid; }
    [[nodiscard]] bool has_display_event() const noexcept;
    /// Polls `VIRTIO_GPU_EVENT_DISPLAY`, queries `GET_DISPLAY_INFO` (+ `GET_EDID`), and if the host
    /// window dimensions changed, allocates a new scanout resource + DMA backing and switches scanout 0.
    /// When `defer_old_res_unref` is true (active VirGL 3D context), returns the previous scanout resource ID
    /// in `out_old_scanout_res_id` so `VirglGlEs3Context::resize_fbo0` can detach & unref it cleanly.
    [[nodiscard]] bool poll_display_resize(PageBitmapAllocator& pages,
                                           bool defer_old_res_unref,
                                           u32& out_old_scanout_res_id) noexcept;
    [[nodiscard]] u32 virgl_capset_id() const noexcept { return m_capset_id; }
    [[nodiscard]] u32 virgl_capset_version() const noexcept { return m_capset_version; }
    [[nodiscard]] u32 virgl_glsl_level() const noexcept;
    [[nodiscard]] ByteRef virgl_caps_bytes() const noexcept { return m_virgl_caps.as_ref(); }

    [[nodiscard]] u32 width() const noexcept { return m_width; }
    [[nodiscard]] u32 height() const noexcept { return m_height; }
    [[nodiscard]] const FramebufferInfo& framebuffer_info() const noexcept { return m_fb_info; }
    using DisplayDriver::scanout_bytes;
    [[nodiscard]] MutByteRef scanout_bytes() noexcept { return m_scanout_ref; }
    [[nodiscard]] ByteRef scanout_bytes() const noexcept { return ByteRef(m_scanout_ref.data(), m_scanout_ref.size()); }
    [[nodiscard]] u32 scanout_resource_id() const noexcept { return m_scanout_res_id; }
    [[nodiscard]] u32 scanout_format() const noexcept { return m_scanout_format; }
    [[nodiscard]] bool is_scanout_3d() const noexcept { return m_scanout_is_3d; }
    [[nodiscard]] u64 ctrl_cmd_count() const noexcept {
        return m_ctrl_cmd_count.load(MemoryOrder::Relaxed);
    }

    // 2D presentation & hardware cursor
    void flush_2d_rect(u32 x, u32 y, u32 w, u32 h) noexcept;
    void flush_2d_full() noexcept;
    [[nodiscard]] Error readback_scanout_to_dma(u32 ctx_id) noexcept;
    void set_cursor_image(const u32* bgra64x64, u32 hot_x, u32 hot_y, u32 x, u32 y, bool visible) noexcept;
    void move_cursor(u32 x, u32 y, bool visible = true) noexcept;

    // DisplayDriver HAL overrides
    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::VirtioGpu; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return m_has_virgl ? "virtio-gpu-virgl" : "virtio-gpu-2d"; }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{m_has_hw_cursor, false, false, m_has_edid, m_has_virgl, 4096u, 4096u};
    }
    [[nodiscard]] u32 display_width() const noexcept override { return m_width; }
    [[nodiscard]] u32 display_height() const noexcept override { return m_height; }
    [[nodiscard]] const FramebufferInfo& display_fb_info() const noexcept override { return m_fb_info; }
    [[nodiscard]] MutByteRef display_scanout_bytes() noexcept override { return m_scanout_ref; }
    [[nodiscard]] ByteRef display_scanout_bytes() const noexcept override {
        return ByteRef(m_scanout_ref.data(), m_scanout_ref.size());
    }
    void display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept override { flush_2d_rect(x, y, w, h); }
    void display_flush_full() noexcept override { flush_2d_full(); }
    void display_set_cursor_image(const u32* bgra64x64,
                                  u32 hot_x,
                                  u32 hot_y,
                                  u32 x,
                                  u32 y,
                                  bool visible) noexcept override {
        set_cursor_image(bgra64x64, hot_x, hot_y, x, y, visible);
    }
    void display_move_cursor(u32 x, u32 y, bool visible = true) noexcept override {
        move_cursor(x, y, visible);
    }
    [[nodiscard]] bool read_edid(EdidInfo& out) const noexcept override {
        if (!m_cached_edid_valid) return false;
        out = m_cached_edid;
        return true;
    }
    [[nodiscard]] bool poll_resize(PageBitmapAllocator& pages,
                                   bool defer_old_res_unref,
                                   u32& out_old_res_id) noexcept override {
        return poll_display_resize(pages, defer_old_res_unref, out_old_res_id);
    }

    // 3D VirGL primitives
    [[nodiscard]] u32 alloc_resource_id() noexcept {
        return m_next_res_id.fetch_add(1u, MemoryOrder::Relaxed);
    }
    [[nodiscard]] Error resource_unref(u32 res_id) noexcept;
    [[nodiscard]] Error resource_attach_backing(u32 res_id, ArrayRef<VirtioGpuMemEntry> entries) noexcept;
    [[nodiscard]] Error resource_detach_backing(u32 res_id) noexcept;
    [[nodiscard]] Error set_scanout(u32 scanout_id, u32 res_id, u32 x, u32 y, u32 w, u32 h) noexcept;
    [[nodiscard]] Error resource_flush(u32 res_id, u32 x, u32 y, u32 w, u32 h) noexcept;
    [[nodiscard]] Error ctx_create(u32 ctx_id, StringRef debug_name) noexcept;
    [[nodiscard]] Error ctx_destroy(u32 ctx_id) noexcept;
    [[nodiscard]] Error ctx_attach_resource(u32 ctx_id, u32 res_id) noexcept;
    [[nodiscard]] Error ctx_detach_resource(u32 ctx_id, u32 res_id) noexcept;
    [[nodiscard]] Error resource_create_3d(const VirtioGpuResourceCreate3d& cmd) noexcept;
    [[nodiscard]] Error transfer_to_host_3d(u32 ctx_id,
                                            u32 res_id,
                                            u32 level,
                                            const VirtioGpuBox& box,
                                            u64 offset,
                                            u32 stride = 0u,
                                            u32 layer_stride = 0u) noexcept;
    [[nodiscard]] Error transfer_from_host_3d(u32 ctx_id,
                                              u32 res_id,
                                              u32 level,
                                              const VirtioGpuBox& box,
                                              u64 offset,
                                              u32 stride = 0u,
                                              u32 layer_stride = 0u) noexcept;
    [[nodiscard]] Error submit_3d(u32 ctx_id, ArrayRef<u32> dwords) noexcept;

private:
    enum class Transport : u8 {
        None = 0,
        MmioV1,
        MmioV2,
        PciModern,
    };

    [[nodiscard]] Error setup_display_and_caps_locked(PageBitmapAllocator& pages,
                                                      u32 pref_width,
                                                      u32 pref_height,
                                                      bool force_pref_size,
                                                      u32 pref_dpi) noexcept;
    [[nodiscard]] bool query_edid_locked(EdidInfo& out_edid) noexcept;
    void clear_display_event_locked() noexcept;
    [[nodiscard]] Error ctrl_cmd_locked(const void* req,
                                        usize req_len,
                                        const void* extra,
                                        usize extra_len,
                                        void* resp,
                                        usize resp_len,
                                        bool with_fence,
                                        u32* out_resp_type = nullptr) noexcept;
    void notify_ctrl_locked() noexcept;
    void notify_cursor_locked() noexcept;
    void post_cursor_cmd_locked(const VirtioGpuUpdateCursor& cmd) noexcept;
    void unmap_mmio_locked() noexcept;

    [[nodiscard]] static constexpr u64 pack_cursor(u32 x, u32 y, bool visible) noexcept {
        return (as<u64>(x & 0xFFFFu) << 32u) |
               (as<u64>(y & 0xFFFFu) << 16u) |
               (visible ? 1ULL : 0ULL);
    }
    [[nodiscard]] static constexpr u32 unpack_cursor_x(u64 p) noexcept { return as<u32>((p >> 32u) & 0xFFFFu); }
    [[nodiscard]] static constexpr u32 unpack_cursor_y(u64 p) noexcept { return as<u32>((p >> 16u) & 0xFFFFu); }
    [[nodiscard]] static constexpr bool unpack_cursor_vis(u64 p) noexcept { return (p & 1ULL) != 0u; }

    Mutex m_ctrl_mu{};
    Mutex m_cursor_mu{};

    Transport m_transport = Transport::None;
    bool m_initialized = false;

    u8* m_mmio_base = nullptr;
    usize m_mmio_len = 0u;
    u8* m_pci_common = nullptr;
    usize m_pci_common_len = 0u;
    u8* m_pci_notify = nullptr;
    usize m_pci_notify_len = 0u;
    u32 m_pci_notify_mult = 0u;
    u16 m_ctrl_notify_off = 0u;
    u16 m_cursor_notify_off = 0u;
    u8* m_pci_isr = nullptr;
    usize m_pci_isr_len = 0u;
    u8* m_pci_device = nullptr;
    usize m_pci_device_len = 0u;

#if defined(KEEL_FREESTANDING)
    DmaBuffer m_ctrl_dma{};
#endif
    u16 m_ctrl_avail_idx = 0u;
    u16 m_ctrl_last_used = 0u;
    u64 m_next_fence_id = 1u;

#if defined(KEEL_FREESTANDING)
    DmaBuffer m_cursor_dma{};
#endif
    u16 m_cursor_avail_idx = 0u;
    u16 m_cursor_last_used = 0u;
#if defined(KEEL_FREESTANDING)
    DmaBuffer m_cursor_img_dma{};

    DmaBuffer m_scanout_dma{};
#endif
    MutByteRef m_scanout_ref{};
    FramebufferInfo m_fb_info{};
    u32 m_width = 0u;
    u32 m_height = 0u;
    u32 m_scanout_res_id = 1u;
    u32 m_cursor_res_id = 2u;
    u32 m_scanout_format = kVirtioGpuFormatB8G8R8X8Unorm;
    bool m_scanout_is_3d = false;
    u32 m_scanout_3d_ctx_id = 0u;

#if defined(KEEL_FREESTANDING)
    DmaBuffer m_submit_dma{};
#endif
    bool m_has_virgl = false;
    bool m_has_edid = false;
    bool m_has_hw_cursor = false;
    bool m_ctrl_wedged = false;
    bool m_cursor_wedged = false;
    bool m_cached_edid_valid = false;
    EdidInfo m_cached_edid{};
    PageBitmapAllocator* m_pages = nullptr;
    u32 m_dpi_hint = 0u;
    u32 m_capset_id = 0u;
    u32 m_capset_version = 0u;
    Array<u8> m_virgl_caps{};

    Atomic<u32> m_next_res_id{100u};
    Atomic<u64> m_ctrl_cmd_count{0u};
    Atomic<u64> m_desired_cursor_packed{0u};
    Atomic<bool> m_cursor_move_pending{false};
    u32 m_cursor_hot_x = 0u;
    u32 m_cursor_hot_y = 0u;
    Atomic<bool> m_cursor_img_uploaded{false};
};

} // namespace keel::bare
