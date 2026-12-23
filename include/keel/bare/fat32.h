#pragma once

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

// Pure freestanding FAT32 filesystem driver with full VFAT LFN (UTF-16LE <-> UTF-8 + surrogate pairs),
// mirrored FAT updates, FSInfo free-cluster hint, cycle-safe cluster walks, and coherent open-file tracking.
class Fat32Filesystem final : public Filesystem {
public:
    Fat32Filesystem() noexcept = default;
    ~Fat32Filesystem() noexcept override = default;

    [[nodiscard]] static Error mkfs(BlockDevice& dev,
                                    StringRef volume_label = "KEELBOOT",
                                    u32 sectors_per_cluster = 0u) noexcept;

    [[nodiscard]] static Result<UniquePtr<Fat32Filesystem>> mount(BlockDevice& dev,
                                                                  Allocator* alloc = nullptr) noexcept;

    [[nodiscard]] StringRef fs_name() const noexcept override { return "fat32"; }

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

    struct DirEntryLoc {
        u32 dir_cluster = 0u;
        u32 entry_index = 0u; // Index of the 32-byte short entry within `dir_cluster`'s chain.
    };

    struct FoundEntry {
        DirEntryLoc loc{};
        u32 lfn_start_index = 0u;
        u32 lfn_slot_count = 0u;
        u32 first_cluster = 0u;
        u32 size = 0u;
        u8 attr = 0u;
        u16 wrt_time = 0u;
        u16 wrt_date = 0u;
        FixedString<256> name{};
    };

    struct OpenNode {
        bool active = false;
        u32 ref_count = 0u;
        u32 dir_cluster = 0u;
        u32 entry_index = 0u;
        u32 first_cluster = 0u;
        u32 size = 0u;
        i64 mtime_ns = 0;
        bool dirty = false;
    };

    struct OpenHandle {
        bool active = false;
        bool readable = false;
        bool writable = false;
        u32 node_idx = 0u;
    };

    [[nodiscard]] u64 cluster_byte_offset(u32 cluster) const noexcept;
    [[nodiscard]] u32 cluster_bytes() const noexcept { return m_bytes_per_sector * m_sectors_per_cluster; }
    [[nodiscard]] u32 entries_per_cluster() const noexcept { return cluster_bytes() / 32u; }
    [[nodiscard]] u64 make_inode_id(u32 dir_cluster, u32 entry_index) const noexcept;

    [[nodiscard]] Result<u32> read_fat_entry(u32 cluster) noexcept;
    [[nodiscard]] Error write_fat_entry(u32 cluster, u32 value) noexcept;
    [[nodiscard]] Error write_fsinfo() noexcept;
    [[nodiscard]] Result<u32> alloc_cluster(u32 prev_cluster) noexcept;
    [[nodiscard]] Error free_chain(u32 start_cluster) noexcept;
    [[nodiscard]] Result<u32> cluster_at_index(u32 start_cluster, u32 index, bool extend) noexcept;
    [[nodiscard]] Error zero_cluster(u32 cluster) noexcept;
    [[nodiscard]] Error zero_file_range(OpenNode& node, u32 start_off, u32 byte_len) noexcept;
    [[nodiscard]] Result<bool> is_cluster_in_dir_path(StringRef dir_rel_path, u32 forbidden_cluster) noexcept;

    [[nodiscard]] Error close_file_locked(i64 fs_handle) noexcept;
    [[nodiscard]] Result<usize> pwrite_file_locked(i64 fs_handle, u64 offset, ByteRef src) noexcept;
    [[nodiscard]] Error resize_file_locked(i64 fs_handle, u64 new_size) noexcept;

    [[nodiscard]] Error read_dir_slot(u32 dir_cluster, u32 entry_index, u8 out_32[32]) noexcept;
    [[nodiscard]] Error write_dir_slot(u32 dir_cluster, u32 entry_index, const u8 in_32[32]) noexcept;
    [[nodiscard]] Error scan_dir(u32 dir_cluster, FunctionRef<bool(const FoundEntry&)> cb) noexcept;
    [[nodiscard]] Result<FoundEntry> find_child(u32 dir_cluster, StringRef name) noexcept;
    [[nodiscard]] Result<FoundEntry> resolve_path(StringRef rel_path) noexcept;
    [[nodiscard]] Error resolve_parent(StringRef rel_path, u32& out_parent_cluster, StringRef& out_name) noexcept;
    [[nodiscard]] Result<u32> find_free_dir_slots(u32 dir_cluster, u32 needed) noexcept;
    [[nodiscard]] Error create_entry(u32 parent_cluster,
                                     StringRef name,
                                     u8 attr,
                                     u32 first_cluster,
                                     u32 size,
                                     FoundEntry& out_entry) noexcept;
    [[nodiscard]] Error delete_entry_slots(const FoundEntry& ent) noexcept;
    [[nodiscard]] Error sync_node_metadata(OpenNode& node) noexcept;
    [[nodiscard]] bool is_entry_open(u32 dir_cluster, u32 entry_index) const noexcept;
    [[nodiscard]] OpenNode* find_open_node(u32 dir_cluster, u32 entry_index) noexcept;
    [[nodiscard]] bool is_dir_empty(u32 dir_cluster) noexcept;

    mutable Mutex m_mu{};
    BlockDevice* m_dev = nullptr;
    u32 m_bytes_per_sector = 512u;
    u32 m_sectors_per_cluster = 1u;
    u32 m_reserved_sectors = 0u;
    u32 m_num_fats = 2u;
    u32 m_fat_size_sectors = 0u;
    u32 m_total_sectors = 0u;
    u32 m_first_data_sector = 0u;
    u32 m_total_clusters = 0u;
    u32 m_root_cluster = 2u;
    u32 m_fsinfo_sector = 1u;
    u32 m_next_free_hint = 2u;
    u32 m_free_cluster_count = 0xFFFFFFFFu;
    bool m_fsinfo_dirty = false;

    StaticArray<OpenNode, kMaxOpenNodes> m_nodes{};
    StaticArray<OpenHandle, kMaxHandles> m_handles{};
};

} // namespace keel::bare
