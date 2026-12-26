#pragma once

#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/ps2_kbd.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_hid.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/static_array.h"
#include "keel/string.h"

#if defined(KEEL_FREESTANDING)
#include "keel/bare/amd_display.h"
#include "keel/bare/block_cache.h"
#include "keel/bare/e1000.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/intel_gpu.h"
#include "keel/bare/nvme.h"
#include "keel/bare/partition.h"
#include "keel/bare/pcie.h"
#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/bare/rpi_gpu.h"
#include "keel/bare/virgl_gles3.h"
#include "keel/bare/virtio_blk.h"
#include "keel/bare/virtio_gpu.h"
#include "keel/bare/virtio_net.h"
#include "keel/bare/xhci.h"
#include "keel/bare/usb_msc.h"
#include "keel/bare/usb_net.h"
#include "keel/smart_ptr.h"
#endif

namespace keel::bare {

struct SystemSessionConfig {
    bool map_framebuffer = true;
    bool prefer_virtio_gpu = true;
    bool init_3d_gles3 = false;
    bool init_input = true;
    bool mount_data_vfs = true;
    bool format_blank_data_disk = true;
    bool init_network = false;
    u32 dhcp_timeout_ms = 4000u;
};

struct UsbSessionHotplugSummary {
    usize added = 0u;
    usize removed = 0u;
};

#if defined(KEEL_FREESTANDING)

class SystemSession {
public:
    static constexpr usize kMaxXhciSlots = 4u;
    static constexpr usize kMaxKeyboardsPerBus = 4u;
    static constexpr usize kMaxPointersPerBus = 4u;

    SystemSession() noexcept = default;
    ~SystemSession() noexcept { shutdown(); }

    SystemSession(const SystemSession&) = delete;
    SystemSession& operator=(const SystemSession&) = delete;
    SystemSession(SystemSession&&) = delete;
    SystemSession& operator=(SystemSession&&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& phys_pages,
                             const FramebufferInfo* fb,
                             const SystemSessionConfig& cfg = {}) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] PageBitmapAllocator* pages() const noexcept { return m_pages; }

    [[nodiscard]] bool has_framebuffer() const noexcept { return m_has_fb; }
    [[nodiscard]] const FramebufferInfo& framebuffer_info() const noexcept { return m_fb; }
    [[nodiscard]] MutByteRef vram_wc() const noexcept { return m_vram_wc; }

    [[nodiscard]] bool has_virtio_gpu() const noexcept { return m_vgpu.is_initialized(); }
    [[nodiscard]] VirtioGpuDevice& virtio_gpu() noexcept { return m_vgpu; }
    [[nodiscard]] const VirtioGpuDevice& virtio_gpu() const noexcept { return m_vgpu; }
    [[nodiscard]] DisplayDriver* display_driver() noexcept { return m_active_display; }
    [[nodiscard]] const DisplayDriver* display_driver() const noexcept { return m_active_display; }
    [[nodiscard]] GlEs3Driver* gles3_driver() noexcept { return m_active_gles3; }
    [[nodiscard]] const GlEs3Driver* gles3_driver() const noexcept { return m_active_gles3; }
    [[nodiscard]] Error ensure_gles3_driver(u32 ctx_id = 1u) noexcept;
    void release_gles3_driver() noexcept;
    [[nodiscard]] ByteRef active_scanout_bytes() const noexcept;
    [[nodiscard]] Error flip_display(bool wait_vsync = true) noexcept;
    [[nodiscard]] StringRef active_gpu_name() const noexcept { return m_gpu_name.as_ref(); }
    [[nodiscard]] bool poll_display_resize(bool defer_old_res_unref, u32& out_old_scanout_res_id) noexcept;

    UsbSessionHotplugSummary poll_usb_hotplug() noexcept;
    [[nodiscard]] usize poll_usb_keyboards(MutArrayRef<UsbKeyEvent> out_events) noexcept;
    [[nodiscard]] usize poll_usb_pointers(MutArrayRef<UsbPointerEvent> out_events) noexcept;
    [[nodiscard]] Ps2Keyboard& ps2_keyboard() noexcept { return m_ps2_kbd; }
    [[nodiscard]] const Ps2Keyboard& ps2_keyboard() const noexcept { return m_ps2_kbd; }

    [[nodiscard]] usize xhci_bus_count() const noexcept { return m_active_bus_count; }
    [[nodiscard]] ArrayRef<UsbBus*> xhci_buses() const noexcept {
        return ArrayRef<UsbBus*>(m_active_buses.data(), m_active_bus_count);
    }
    [[nodiscard]] u64 total_xhci_irqs() const noexcept;
    [[nodiscard]] usize pcie_device_count() const noexcept { return m_pci.devices().size(); }

    [[nodiscard]] bool is_data_mounted() const noexcept { return m_data_mounted; }
    [[nodiscard]] StringRef block_device_name() const noexcept { return m_blk_name.as_ref(); }

    [[nodiscard]] bool is_network_up() const noexcept { return m_net_up; }
    [[nodiscard]] StringRef nic_name() const noexcept { return m_nic_name.as_ref(); }
    [[nodiscard]] StringRef ip_string() const noexcept { return m_ip_str.as_ref(); }
    [[nodiscard]] StringRef mac_string() const noexcept { return m_mac_str.as_ref(); }

    struct XhciSlot {
        bool active = false;
        u16 vendor_id = 0u;
        u16 device_id = 0u;
        XhciController xhci{};
        UsbBus bus{};
        StaticArray<UsbHidKeyboard, kMaxKeyboardsPerBus> keyboards{};
        StaticArray<UsbHidPointer, kMaxPointersPerBus> pointers{};
    };

    [[nodiscard]] const StaticArray<XhciSlot, kMaxXhciSlots>& xhci_slots() const noexcept {
        return m_xhci_slots;
    }

private:
    void attach_hid_devices_for_slot(XhciSlot& slot) noexcept;
    void detach_unplugged_hid_for_slot(XhciSlot& slot) noexcept;

    bool m_initialized = false;
    PageBitmapAllocator* m_pages = nullptr;

    bool m_has_fb = false;
    FramebufferInfo m_fb{};
    void* m_fb_mapped = nullptr;
    usize m_fb_mapped_bytes = 0u;
    MutByteRef m_vram_wc{};
    VirtioGpuDevice m_vgpu{};
    UniquePtr<UefiGopDisplayDriver> m_gop_display{};
    UniquePtr<VirglGlEs3Context> m_virgl_ctx{};
    UniquePtr<IntelGpuDevice> m_intel_gpu{};
    UniquePtr<IntelGlEs3Context> m_intel_ctx{};
    UniquePtr<AmdDisplayDevice> m_amd_gpu{};
    UniquePtr<VcMailbox> m_rpi_mbox{};
    UniquePtr<RpiHvsDisplayDevice> m_rpi_hvs{};
    UniquePtr<V3dDevice> m_rpi_v3d{};
    UniquePtr<V3dGlEs3Context> m_v3d_ctx{};
    UniquePtr<RkVop2DisplayDevice> m_rk_vop2{};
    UniquePtr<MaliDevice> m_mali_gpu{};
    UniquePtr<MaliGlEs3Context> m_mali_ctx{};
    DisplayDriver* m_active_display = nullptr;
    GlEs3Driver* m_active_gles3 = nullptr;
    FixedString<48> m_gpu_name{};

    Ps2Keyboard m_ps2_kbd{};

    PcieBus m_pci{};
    bool m_pci_ok = false;
    void* m_ecam_virt = nullptr;
    usize m_ecam_bytes = 0u;

    StaticArray<XhciSlot, kMaxXhciSlots> m_xhci_slots{};
    StaticArray<UsbBus*, kMaxXhciSlots> m_active_buses{};
    usize m_active_bus_count = 0u;

    NvmeDevice m_nvme_dev{};
    VirtioBlkDevice m_vblk_dev{};
    UsbMscDevice m_usb_msc_dev{};
    PartitionBlockDevice m_data_part{};
    BlockCache m_data_cache{};
    bool m_data_mounted = false;
    FixedString<32> m_blk_name{};

    E1000Device m_e1000_dev{};
    VirtioNetDevice m_vnet_dev{};
    UsbCdcEcmDevice m_ecm_dev{};
    bool m_net_started = false;
    bool m_net_up = false;
    FixedString<32> m_nic_name{};
    FixedString<32> m_ip_str{};
    FixedString<32> m_mac_str{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
