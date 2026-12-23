#pragma once

#include "keel/array.h"
#include "keel/bare/block_device.h"
#include "keel/bare/vfs.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/result.h"
#include "keel/smart_ptr.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

// Pure freestanding exFAT filesystem driver with:
// - Main + Backup VBR 11-sector checksum validation & recovery
// - Allocation Bitmap (0x81) & Up-case Table (0x82, compressed or raw) with checksum verification
// - File (0x85) + Stream Extension (0xC0) + File Name (0xC1) entry sets with SetChecksum & NameHash
// - `NoFatChain` contiguous fast-path with automatic materialization into FAT chain on fragmentation
class ExfatFilesystem final : public Filesystem {
public:
    ExfatFilesystem() noexcept = default;
    ~ExfatFilesystem() noexcept override = default;

    [[nodiscard]] static Error mkfs(BlockDevice& dev,
                                    StringRef volume_label = "KEELEXFAT",
                                    u32 sectors_per_cluster = 0u) noexcept;

    [[nodiscard]] static Result<UniquePtr<ExfatFilesystem>> mount(BlockDevice& dev,
                                                                  Allocator* alloc = nullptr) noexcept;

    [[nodiscard]] StringRef fs_name() const noexcept override { return "exfat"; }

    [[nodiscard]] Result<FsNodeInfo> stat(StringRef rel_path) noexcept override;
    [[nodiscard]] Result<FsSpaceInfo> disk_space() noexcept override;
    [[nodiscard]] Error read_dir(StringRef rel_path, FunctionRef<bool(const FsDirItem&)> cb) noexcept override;

    [[nodiscard]] Error create_dir(StringRef rel_path) noexcept override;
    [[nodiscard]] Error remove(StringRef rel_path) noexcept override;
    [[nodiscard]] Error rename(StringRef from_rel, StringRef to_rel) noexcept override;
    [[nodiscard]] Error set_mtime_ns(StringRef rel_path, i64 mtime_ns) noexcept override;

    [[nodiscard]] Result<i64> open_file(StringRef rel_path,
                                        FsOpenFlags flags,
                                        FsNodeInfo& out_info) noexcept override;
    [[nodiscard]] Error close_file(i64 fs_handle) noexcept override;
    [[nodiscard]] Result<usize> pread_file(i64 fs_handle, u64 offset, MutByteRef dst) noexcept override;
    [[nodiscard]] Result<usize> pwrite_file(i64 fs_handle, u64 offset, ByteRef src) noexcept override;
    [[nodiscard]] Result<usize> append_file(i64 fs_handle, ByteRef src, u64& out_new_end) noexcept override;
    [[nodiscard]] Result<u64> file_size(i64 fs_handle) noexcept override;
    [[nodiscard]] Error resize_file(i64 fs_handle, u64 new_size) noexcept override;
    [[nodiscard]] Error flush_file(i64 fs_handle) noexcept override;
    [[nodiscard]] Error sync() noexcept override;

private:
    static constexpr usize kMaxOpenNodes = 64u;
    static constexpr usize kMaxHandles = 64u;

    struct FoundEntry {
        u32 dir_cluster = 0u;
        bool dir_no_fat_chain = false;
        u64 dir_data_len = 0u;
        u32 set_start_index = 0u; // Index of 0x85 entry
        u32 total_slots = 0u;     // 1 + SecondaryCount (0x85 + 0xC0 + 0xC1...)
        u32 first_cluster = 0u;
        u64 data_length = 0u;
        u64 valid_data_length = 0u;
        u16 file_attrs = 0u;
        u8 stream_flags = 0u; // bit 1 = NoFatChain
        u32 modify_ts = 0u;
        FixedString<256> name{};
    };

    struct OpenNode {
        bool active = false;
        u32 ref_count = 0u;
        u32 dir_cluster = 0u;
        bool dir_no_fat_chain = false;
        u64 dir_data_len = 0u;
        u32 set_start_index = 0u;
        u32 total_slots = 0u;
        u32 first_cluster = 0u;
        u64 data_length = 0u;
        u64 valid_data_length = 0u;
        u8 stream_flags = 0u;
        i64 mtime_ns = 0;
        bool dirty = false;
    };

    struct OpenHandle {
        bool active = false;
        bool readable = false;
        bool writable = false;
        u32 node_idx = 0u;
    };

    [[nodiscard]] u32 sector_bytes() const noexcept { return u32{1u} << m_bytes_per_sector_shift; }
    [[nodiscard]] u32 cluster_bytes() const noexcept {
        return u32{1u} << (m_bytes_per_sector_shift + m_sectors_per_cluster_shift);
    }
    [[nodiscard]] u32 entries_per_cluster() const noexcept { return cluster_bytes() / 32u; }
    [[nodiscard]] u64 cluster_byte_offset(u32 cluster) const noexcept;
    [[nodiscard]] u64 make_inode_id(u32 dir_cluster, u32 set_start_index) const noexcept;

    [[nodiscard]] u16 upcase_unit(u16 cu) const noexcept;
    [[nodiscard]] u16 compute_name_hash(const u16* utf16_units, usize len) const noexcept;
    [[nodiscard]] bool names_equal_ci(StringRef a, StringRef b) const noexcept;

    [[nodiscard]] Result<u32> read_fat_entry(u32 cluster) noexcept;
    [[nodiscard]] Error write_fat_entry(u32 cluster, u32 value) noexcept;

    [[nodiscard]] bool bitmap_get(u32 cluster) const noexcept;
    void bitmap_set(u32 cluster, bool used) noexcept;
    [[nodiscard]] u32 count_free_clusters() const noexcept;
    [[nodiscard]] Error flush_bitmap() noexcept;
    [[nodiscard]] Result<u32> alloc_cluster(u32 hint_contiguous) noexcept;
    [[nodiscard]] Error free_chain(u32 first_cluster, u64 data_len, bool no_fat_chain) noexcept;
    [[nodiscard]] Error materialize_fat_chain(u32 first_cluster, u32 cluster_count) noexcept;
    [[nodiscard]] Result<u32> cluster_at_index(u32 first_cluster,
                                               bool no_fat_chain,
                                               u64 data_len,
                                               u32 index) noexcept;
    [[nodiscard]] Error ensure_cluster_count(u32& first_cluster,
                                             u8& stream_flags,
                                             u64 cur_data_len,
                                             u32 want_clusters) noexcept;
    [[nodiscard]] Error zero_cluster(u32 cluster) noexcept;
    [[nodiscard]] Error zero_file_range(OpenNode& node, u64 start_off, u64 byte_len) noexcept;
    [[nodiscard]] Result<bool> is_cluster_in_dir_path(StringRef dir_rel_path, u32 forbidden_cluster) noexcept;

    [[nodiscard]] Error close_file_locked(i64 fs_handle) noexcept;
    [[nodiscard]] Result<usize> pwrite_file_locked(i64 fs_handle, u64 offset, ByteRef src) noexcept;
    [[nodiscard]] Error resize_file_locked(i64 fs_handle, u64 new_size) noexcept;

    [[nodiscard]] Error read_dir_slot(u32 dir_cluster, bool nfc, u64 dir_len, u32 idx, u8 out_32[32]) noexcept;
    [[nodiscard]] Error write_dir_slot(u32 dir_cluster, bool nfc, u64 dir_len, u32 idx, const u8 in_32[32]) noexcept;
    [[nodiscard]] Error scan_dir(u32 dir_cluster, bool nfc, u64 dir_len,
                                 FunctionRef<bool(const FoundEntry&)> cb) noexcept;
    [[nodiscard]] Result<FoundEntry> find_child(u32 dir_cluster, bool nfc, u64 dir_len, StringRef name) noexcept;
    [[nodiscard]] Result<FoundEntry> resolve_path(StringRef rel_path) noexcept;
    [[nodiscard]] Error resolve_parent(StringRef rel_path,
                                       FoundEntry& out_parent,
                                       StringRef& out_name) noexcept;
    [[nodiscard]] Error find_or_grow_dir_slots(FoundEntry& parent, u32 needed, u32& out_start_idx) noexcept;
    [[nodiscard]] Error update_parent_dir_size(const FoundEntry& parent, u64 new_len, u8 new_flags) noexcept;
    [[nodiscard]] Error write_entry_set(u32 dir_cluster, bool nfc, u64 dir_len, u32 start_idx,
                                        StringRef name, u16 attrs, u8 stream_flags,
                                        u32 first_cluster, u64 data_len, u32 modify_ts,
                                        FoundEntry& out_entry) noexcept;
    [[nodiscard]] Error delete_entry_set(const FoundEntry& ent) noexcept;
    [[nodiscard]] Error sync_node_metadata(OpenNode& node) noexcept;
    [[nodiscard]] bool is_entry_open(u32 dir_cluster, u32 set_start_index) const noexcept;
    [[nodiscard]] OpenNode* find_open_node(u32 dir_cluster, u32 set_start_index) noexcept;
    [[nodiscard]] bool is_dir_empty(const FoundEntry& dir) noexcept;

    mutable Mutex m_mu{};
    BlockDevice* m_dev = nullptr;
    Allocator* m_alloc = nullptr;
    u8 m_bytes_per_sector_shift = 9u;
    u8 m_sectors_per_cluster_shift = 3u;
    u32 m_fat_offset_sectors = 0u;
    u32 m_fat_length_sectors = 0u;
    u32 m_cluster_heap_offset_sectors = 0u;
    u32 m_cluster_count = 0u;
    u32 m_root_cluster = 4u;
    u32 m_bitmap_first_cluster = 2u;
    u64 m_bitmap_length = 0u;
    u32 m_next_free_hint = 2u;

    Array<u8> m_bitmap{};
    bool m_bitmap_dirty = false;
    Array<u16> m_upcase{};

    StaticArray<OpenNode, kMaxOpenNodes> m_nodes{};
    StaticArray<OpenHandle, kMaxHandles> m_handles{};
};

} // namespace keel::bare
