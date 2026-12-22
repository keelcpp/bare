#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/memory.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

// Architecture-independent block storage interface implemented by RamBlockDevice, virtio-blk, NVMe, EMMC2, and USB MSC.
class BlockDevice {
public:
    virtual ~BlockDevice() noexcept = default;

    [[nodiscard]] virtual u32 block_size() const noexcept = 0;
    [[nodiscard]] virtual u64 block_count() const noexcept = 0;

    // Reads whole blocks starting at logical block address `lba`. `dst.size()` must be a multiple of `block_size()`.
    [[nodiscard]] virtual Error read_blocks(u64 lba, MutByteRef dst) noexcept = 0;

    // Writes whole blocks starting at logical block address `lba`. `src.size()` must be a multiple of `block_size()`.
    [[nodiscard]] virtual Error write_blocks(u64 lba, ByteRef src) noexcept = 0;

    [[nodiscard]] virtual Error flush() noexcept { return Error::ok(); }
};

// In-memory BlockDevice useful for host testing, initrd/ramdisk images, and early bring-up.
class RamBlockDevice final : public BlockDevice {
public:
    RamBlockDevice() noexcept = default;

    // Initializes over caller-owned storage (`storage.size()` must be divisible by `block_size`).
    [[nodiscard]] Error init(MutByteRef storage, u32 block_size = 512u) noexcept;

    [[nodiscard]] u32 block_size() const noexcept override { return m_block_size; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override { return Error::ok(); }

private:
    MutByteRef m_storage{};
    u32 m_block_size = 0u;
    u64 m_block_count = 0u;
};

} // namespace keel::bare
