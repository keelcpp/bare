#pragma once

#include "keel/array.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"

namespace keel::bare {

struct PcieBdf {
    u8 bus = 0u;
    u8 device = 0u;
    u8 function = 0u;

    [[nodiscard]] constexpr bool operator==(const PcieBdf&) const noexcept = default;
};

struct PcieBar {
    u64 phys_addr = 0u;
    u64 pci_bus_addr = 0u;
    u64 size = 0u;
    bool is_mmio = false;
    bool is_64bit = false;
    bool prefetchable = false;
};

struct PcieDeviceInfo {
    PcieBdf bdf{};
    u16 vendor_id = 0u;
    u16 device_id = 0u;
    u8 class_code = 0u;
    u8 subclass = 0u;
    u8 prog_if = 0u;
    u8 revision = 0u;
    u8 header_type = 0u;
    u8 irq_line = 0u;
    u8 cap_ptr = 0u;
    StaticArray<PcieBar, 6> bars{};
};

inline constexpr u8 kPciCapIdMsi  = 0x05u;
inline constexpr u8 kPciCapIdMsix = 0x11u;

struct PcieMsiHandle {
    PcieBdf bdf{};
    u32 irq_num = 0u;
    u8 cap_id = 0u;     // kPciCapIdMsi or kPciCapIdMsix
    u8 cap_offset = 0u;
    bool active = false;
    void* msix_table_virt = nullptr;
    usize msix_map_bytes = 0u;
    usize msix_entry_off = 0u;
};

struct PcieConfigOps {
    void* ctx = nullptr;
    u32 (*read32)(void* ctx, PcieBdf bdf, u16 aligned_reg) noexcept = nullptr;
    void (*write32)(void* ctx, PcieBdf bdf, u16 aligned_reg, u32 val) noexcept = nullptr;

    [[nodiscard]] static PcieConfigOps from_ecam(void* ecam_virt_base, u8 bus_start) noexcept;
};

// Portable PCIe ECAM configuration space scanner, BAR size prober, and MMIO aperture allocator.
class PcieBus {
public:
    static constexpr usize kMaxDevices = 256u;

    constexpr PcieBus() noexcept = default;
    PcieBus(const PcieBus&) = delete;
    PcieBus& operator=(const PcieBus&) = delete;
    PcieBus(PcieBus&&) = delete;
    PcieBus& operator=(PcieBus&&) = delete;

    [[nodiscard]] Error init(PcieConfigOps ops,
                             u8 bus_start,
                             u8 bus_end,
                             PcieAperture mmio32 = {},
                             PcieAperture mmio64 = {}) noexcept;

    [[nodiscard]] Error init_ecam(void* ecam_virt_base,
                                  u8 bus_start,
                                  u8 bus_end,
                                  PcieAperture mmio32 = {},
                                  PcieAperture mmio64 = {}) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept {
        return m_ops.read32 != nullptr && m_ops.write32 != nullptr;
    }

    [[nodiscard]] u8 read_cfg8(PcieBdf bdf, u16 reg) const noexcept;
    [[nodiscard]] u16 read_cfg16(PcieBdf bdf, u16 reg) const noexcept;
    [[nodiscard]] u32 read_cfg32(PcieBdf bdf, u16 reg) const noexcept;
    void write_cfg16(PcieBdf bdf, u16 reg, u16 val) const noexcept;
    void write_cfg32(PcieBdf bdf, u16 reg, u32 val) const noexcept;

    [[nodiscard]] Result<usize> enumerate() noexcept;
    void reset() noexcept;

    void enable_bus_master_mmio(PcieBdf bdf) const noexcept;

    [[nodiscard]] u8 find_capability(PcieBdf bdf, u8 target_cap_id) const noexcept;
    [[nodiscard]] Error enable_msi_or_msix(const PcieDeviceInfo& dev,
                                           IrqHandlerFn handler,
                                           void* ctx,
                                           u32 target_cpu,
                                           PcieMsiHandle& out_handle) noexcept;
    void disable_msi_or_msix(PcieMsiHandle& handle) noexcept;

    [[nodiscard]] ArrayRef<PcieDeviceInfo> devices() const noexcept {
        return ArrayRef<PcieDeviceInfo>(m_devices.data(), m_devices.size());
    }

    [[nodiscard]] const PcieDeviceInfo* find_by_class(u8 cls,
                                                      u8 sub,
                                                      u8 prog_if,
                                                      usize index = 0u) const noexcept;

    [[nodiscard]] const PcieDeviceInfo* find_by_vendor(u16 vendor_id,
                                                       Optional<u16> device_id = kNullOpt,
                                                       usize index = 0u) const noexcept;

private:
    struct EcamCtx {
        u8* base = nullptr;
        u8 bus_start = 0u;
    };

    void reserve_preassigned_bar(u64 bus_addr, u64 size) noexcept;
    [[nodiscard]] u64 allocate_bar(u64 size, bool allow_64bit, bool& used_64) noexcept;
    [[nodiscard]] u64 translate_bus_to_phys(u64 bus_addr, bool is_64bit) const noexcept;

    EcamCtx m_ecam_ctx{};
    PcieConfigOps m_ops{};
    u8 m_bus_start = 0u;
    u8 m_bus_end = 0u;
    PcieAperture m_mmio32{};
    PcieAperture m_mmio64{};
    u64 m_mmio32_cursor = 0u;
    u64 m_mmio64_cursor = 0u;
    Array<PcieDeviceInfo> m_devices{};
};

} // namespace keel::bare
