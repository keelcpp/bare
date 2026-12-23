#pragma once

#include "keel/bare/block_device.h"
#include "keel/bare/dma.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/sync.h"

namespace keel::bare {

// PCIe NVMe 1.4 block device driver using Admin + I/O Submission/Completion Queue pair 1.
class NvmeDevice final : public BlockDevice {
public:
    NvmeDevice() noexcept = default;
    ~NvmeDevice() noexcept override;

    NvmeDevice(const NvmeDevice&) = delete;
    NvmeDevice& operator=(const NvmeDevice&) = delete;
    NvmeDevice(NvmeDevice&&) = delete;
    NvmeDevice& operator=(const NvmeDevice&&) = delete;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif

    [[nodiscard]] u32 block_size() const noexcept override { return m_block_size; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

    void shutdown() noexcept;

private:
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] u32 reg32(usize off) const noexcept;
    void write_reg32(usize off, u32 val) const noexcept;
    void write_reg64(usize off, u64 val) const noexcept;
    [[nodiscard]] Error wait_ready(bool expect_ready) const noexcept;
    [[nodiscard]] Error submit_cmd_locked(bool is_admin, const void* sqe_64, u32* out_dw0 = nullptr) noexcept;
    void encode_prps(u64 data_phys, usize byte_len, u64& prp1, u64& prp2) noexcept;

    Mutex m_mu{};
    u8* m_bar0 = nullptr;
    u32 m_doorbell_stride = 4u;
    u32 m_nsid = 1u;
    u32 m_block_size = 512u;
    u64 m_block_count = 0u;
    u16 m_queue_depth = 16u;
    bool m_initialized = false;

    u16 m_asq_tail = 0u;
    u16 m_acq_head = 0u;
    u8 m_acq_phase = 1u;
    u16 m_admin_cid = 1u;

    u16 m_iosq_tail = 0u;
    u16 m_iocq_head = 0u;
    u8 m_iocq_phase = 1u;
    u16 m_io_cid = 1u;

    DmaBuffer m_dma{};
#else
    u32 m_block_size = 512u;
    u64 m_block_count = 0u;
#endif
};

} // namespace keel::bare
