#pragma once

#include "keel/bare/block_device.h"
#include "keel/bare/usb.h"
#include "keel/bare/xhci.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/sync.h"

namespace keel::bare {

inline constexpr u32 kMscCbwSignature = 0x43425355u; // 'USBC'
inline constexpr u32 kMscCswSignature = 0x53425355u; // 'USBS'

struct MscCsw {
    u32 tag = 0u;
    u32 data_residue = 0u;
    u8 status = 0u; // 0 = Passed, 1 = Failed, 2 = Phase Error
};

// Encodes a 31-byte USB Mass Storage Bulk-Only Transport Command Block Wrapper (CBW).
[[nodiscard]] Error encode_msc_cbw(u32 tag,
                                   u32 data_len,
                                   bool dir_in,
                                   u8 lun,
                                   ByteRef cdb,
                                   MutByteRef out31) noexcept;

// Decodes and validates a 13-byte USB Mass Storage Command Status Wrapper (CSW).
[[nodiscard]] Error decode_msc_csw(ByteRef in13, u32 expected_tag, MscCsw& out) noexcept;

// Portable SCSI READ(10)/WRITE(10) and READ(16)/WRITE(16) CDB encoders.
void encode_scsi_rw10_cdb(bool is_write, u32 lba, u16 blocks, u8 out10[10]) noexcept;
void encode_scsi_rw16_cdb(bool is_write, u64 lba, u32 blocks, u8 out16[16]) noexcept;

#if defined(KEEL_FREESTANDING)

// USB Mass Storage (Class 0x08, SubClass 0x06 SCSI, Protocol 0x50 BOT) BlockDevice driver.
class UsbMscDevice final : public BlockDevice {
public:
    UsbMscDevice() noexcept = default;
    ~UsbMscDevice() noexcept override { shutdown(); }

    UsbMscDevice(const UsbMscDevice&) = delete;
    UsbMscDevice& operator=(const UsbMscDevice&) = delete;

    [[nodiscard]] Error init(UsbBus& bus, const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u32 block_size() const noexcept override { return m_block_size; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

private:
    [[nodiscard]] Error scsi_command(ByteRef cdb,
                                     bool dir_in,
                                     MutByteRef data_in,
                                     ByteRef data_out,
                                     MscCsw& out_csw) noexcept;
    void recover_endpoint_stall(u8 ep_addr) noexcept;
    void shutdown_locked() noexcept;

    Mutex m_io_mu{};
    UsbBus* m_bus = nullptr;
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u8 m_ep_out = 0u;
    u8 m_lun = 0u;
    u32 m_next_tag = 1u;
    u32 m_block_size = 0u;
    u64 m_block_count = 0u;
    bool m_initialized = false;
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
