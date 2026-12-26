#pragma once

#include "keel/bare/block_device.h"
#include "keel/bare/dma.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

// ============================================================================
// Intel VMD (Volume Management Device) Private PCIe Domain Bridge
// ============================================================================
[[nodiscard]] bool is_intel_vmd_pci_id(u16 vendor_id, u16 device_id) noexcept;

class VmdPciDomain {
public:
    VmdPciDomain() noexcept = default;
    ~VmdPciDomain() noexcept { shutdown(); }

    VmdPciDomain(const VmdPciDomain&) = delete;
    VmdPciDomain& operator=(const VmdPciDomain&) = delete;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PcieBus& root_bus, const PcieDeviceInfo& vmd_dev) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_bus.is_initialized(); }
    [[nodiscard]] PcieBus& bus() noexcept { return m_bus; }
    [[nodiscard]] const PcieBus& bus() const noexcept { return m_bus; }

private:
    PcieBus m_bus{};
    u8* m_cfg_virt = nullptr;
    usize m_cfg_bytes = 0u;
};

// ============================================================================
// SATA AHCI 1.3 HBA BlockDevice (`PCI class 0x01, subclass 0x06, prog_if 0x01`)
// ============================================================================
class AhciDevice final : public BlockDevice {
public:
    AhciDevice() noexcept = default;
    ~AhciDevice() noexcept override { shutdown(); }

    AhciDevice(const AhciDevice&) = delete;
    AhciDevice& operator=(const AhciDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u32 min_port = 0u) noexcept;
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev, u32 min_port = 0u) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u32 active_port() const noexcept { return m_port; }
    [[nodiscard]] u32 block_size() const noexcept override { return 512u; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }
    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

private:
    [[nodiscard]] Error exec_fis_locked(u8 cmd, u64 lba, u16 sector_count, bool is_write, usize dma_bytes) noexcept;

    Mutex m_mu{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    u32 m_port = 0u;
    usize m_port_off = 0u;
    u64 m_block_count = 0u;
    bool m_initialized = false;
    DmaBuffer m_ctrl_dma{}; // Command list (1K) + FIS (256B) + Command table (1K)
    DmaBuffer m_data_dma{}; // 64 KiB bounce buffer
};

// ============================================================================
// PCI SDHCI v3/v4 SD / eMMC Card Reader (`PCI class 0x08, subclass 0x05`)
// ============================================================================
class SdhciBlockDevice final : public BlockDevice {
public:
    SdhciBlockDevice() noexcept = default;
    ~SdhciBlockDevice() noexcept override { shutdown(); }

    SdhciBlockDevice(const SdhciBlockDevice&) = delete;
    SdhciBlockDevice& operator=(const SdhciBlockDevice&) = delete;

    [[nodiscard]] Error init_mmio(GpuMmioIo& mmio) noexcept;
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_high_capacity() const noexcept { return m_is_sdhc; }
    [[nodiscard]] u32 block_size() const noexcept override { return 512u; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }
    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override { return Error::ok(); }

private:
    [[nodiscard]] Error send_cmd_locked(u8 cmd_idx,
                                        u32 arg,
                                        u16 xfer_mode,
                                        u16 cmd_flags,
                                        u32* out_resp0 = nullptr) noexcept;

    Mutex m_mu{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    u64 m_block_count = 0u;
    u16 m_rca = 0u;
    bool m_is_sdhc = false;
    bool m_initialized = false;
};

} // namespace keel::bare
