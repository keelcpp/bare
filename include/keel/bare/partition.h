#pragma once

#include "keel/bare/block_device.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

enum class PartitionScheme : u8 {
    None = 0,
    Mbr = 1,
    Gpt = 2,
};

struct PartitionEntry {
    u32 index = 0u;
    PartitionScheme scheme = PartitionScheme::None;
    u64 first_lba = 0u;
    u64 block_count = 0u;
    u8 mbr_type = 0u;
    StaticArray<u8, 16> type_guid{};
    StaticArray<u8, 16> unique_guid{};
    FixedString<72> name{};
};

struct PartitionTable {
    static constexpr usize kMaxPartitions = 16u;

    PartitionScheme scheme = PartitionScheme::None;
    StaticArray<PartitionEntry, kMaxPartitions> entries{};
    usize count = 0u;
};

// Well-known GPT Microsoft Basic Data partition type GUID (EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, mixed-endian).
inline constexpr StaticArray<u8, 16> kGptBasicDataTypeGuid = {
    0xA2u, 0xA0u, 0xD0u, 0xEBu, 0xE5u, 0xB9u, 0x33u, 0x44u,
    0x87u, 0xC0u, 0x68u, 0xB6u, 0xB7u, 0x26u, 0x99u, 0xC7u,
};

// Well-known GPT EFI System Partition type GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B, mixed-endian).
inline constexpr StaticArray<u8, 16> kGptEfiSystemTypeGuid = {
    0x28u, 0x73u, 0x2Au, 0xC1u, 0x1Fu, 0xF8u, 0xD2u, 0x11u,
    0xBAu, 0x4Bu, 0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu,
};

// Parses GPT (with automatic backup header recovery on LBA 1 corruption) or legacy MBR partition tables.
[[nodiscard]] Result<PartitionTable> parse_partitions(BlockDevice& dev) noexcept;

// Writes a Protective MBR + Primary GPT + Backup GPT with a single partition spanning [first_lba, backup_table - 1].
[[nodiscard]] Error format_gpt_single_partition(BlockDevice& dev,
                                                StringRef part_name,
                                                const StaticArray<u8, 16>& type_guid,
                                                const StaticArray<u8, 16>& unique_guid,
                                                u64 first_lba = 64u) noexcept;

// Bounds-checked BlockDevice slice mapped to a partition [first_lba, first_lba + block_count).
class PartitionBlockDevice final : public BlockDevice {
public:
    constexpr PartitionBlockDevice() noexcept = default;

    [[nodiscard]] Error init(BlockDevice& parent, u64 first_lba, u64 block_count) noexcept;
    void reset() noexcept {
        m_parent = nullptr;
        m_first_lba = 0u;
        m_block_count = 0u;
    }

    [[nodiscard]] u32 block_size() const noexcept override { return m_parent ? m_parent->block_size() : 0u; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

private:
    BlockDevice* m_parent = nullptr;
    u64 m_first_lba = 0u;
    u64 m_block_count = 0u;
};

} // namespace keel::bare
