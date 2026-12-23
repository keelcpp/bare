#pragma once

#include "keel/bare/block_device.h"
#include "keel/bare/dma.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/sync.h"

namespace keel::bare {

// VirtIO Block Device driver supporting both Virtio-MMIO (v1 & v2) and Modern Virtio-PCI.
class VirtioBlkDevice final : public BlockDevice {
public:
    VirtioBlkDevice() noexcept = default;
    ~VirtioBlkDevice() noexcept override;

    VirtioBlkDevice(const VirtioBlkDevice&) = delete;
    VirtioBlkDevice& operator=(const VirtioBlkDevice&) = delete;
    VirtioBlkDevice(VirtioBlkDevice&&) = delete;
    VirtioBlkDevice& operator=(VirtioBlkDevice&&) = delete;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, u64 mmio_phys) noexcept;
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif

    [[nodiscard]] u32 block_size() const noexcept override { return 512u; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

    void shutdown() noexcept;

private:
#if defined(KEEL_FREESTANDING)
    enum class Transport : u8 {
        None = 0,
        MmioV1 = 1,
        MmioV2 = 2,
        PciModern = 3,
    };

    [[nodiscard]] Error submit_req_locked(u32 req_type, u64 sector, u8* data_buf, usize data_len) noexcept;
    void notify_queue_locked() noexcept;

    Mutex m_mu{};
    Transport m_transport = Transport::None;
    u64 m_block_count = 0u;
    bool m_supports_flush = false;
    u16 m_queue_size = 16u;
    u16 m_avail_idx = 0u;
    u16 m_last_used_idx = 0u;

    // Transport register pointers.
    u8* m_mmio_base = nullptr;
    u8* m_pci_common = nullptr;
    u8* m_pci_notify = nullptr;
    u8* m_pci_isr = nullptr;
    u8* m_pci_device = nullptr;
    usize m_pci_notify_len = 0u;
    u32 m_pci_notify_mult = 0u;
    u16 m_pci_queue_notify_off = 0u;

    DmaBuffer m_dma{};
#else
    u64 m_block_count = 0u;
#endif
};

} // namespace keel::bare
