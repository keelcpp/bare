#pragma once

#include "keel/array.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/fs.h"
#include "keel/function_ref.h"
#include "keel/io.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/smart_ptr.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

struct FsNodeInfo {
    u64 inode_id = 0u;
    u64 size = 0u;
    i64 mtime_ns = 0;
    bool is_dir = false;
    bool is_file = false;
};

struct FsDirItem {
    StringRef name{};
    bool is_dir = false;
    bool is_file = false;
    u64 size = 0u;
    i64 mtime_ns = 0;
};

struct FsSpaceInfo {
    u64 total_bytes = 0u;
    u64 free_bytes = 0u;
    u64 available_bytes = 0u;
};

struct FsOpenFlags {
    bool read = false;
    bool write = false;
    bool create = false;
    bool truncate = false;
    bool append = false;
    bool exclusive = false;

    [[nodiscard]] static constexpr FsOpenFlags from_file_mode(FileMode mode) noexcept {
        switch (mode) {
        case FileMode::Read:
            return FsOpenFlags{.read = true};
        case FileMode::Write:
            return FsOpenFlags{.write = true, .create = true, .truncate = true};
        case FileMode::Append:
            return FsOpenFlags{.write = true, .create = true, .append = true};
        case FileMode::ReadWrite:
            return FsOpenFlags{.read = true, .write = true, .create = true};
        }
        return FsOpenFlags{.read = true};
    }
};

// Abstract mounted filesystem interface implemented by Fat32Filesystem and ExfatFilesystem.
// Paths passed to Filesystem methods are normalized and relative to the mount root (e.g. "/" or "/dir/file").
class Filesystem {
public:
    virtual ~Filesystem() noexcept = default;

    [[nodiscard]] virtual StringRef fs_name() const noexcept = 0;

    [[nodiscard]] virtual Result<FsNodeInfo> stat(StringRef rel_path) noexcept = 0;
    [[nodiscard]] virtual Result<FsSpaceInfo> disk_space() noexcept = 0;
    [[nodiscard]] virtual Error read_dir(StringRef rel_path, FunctionRef<bool(const FsDirItem&)> cb) noexcept = 0;

    [[nodiscard]] virtual Error create_dir(StringRef rel_path) noexcept = 0;
    [[nodiscard]] virtual Error remove(StringRef rel_path) noexcept = 0;
    [[nodiscard]] virtual Error rename(StringRef from_rel, StringRef to_rel) noexcept = 0;
    [[nodiscard]] virtual Error set_mtime_ns(StringRef rel_path, i64 mtime_ns) noexcept = 0;

    // Opens a file and returns an opaque filesystem handle (>= 1) plus its initial FsNodeInfo.
    [[nodiscard]] virtual Result<i64> open_file(StringRef rel_path,
                                                FsOpenFlags flags,
                                                FsNodeInfo& out_info) noexcept = 0;
    [[nodiscard]] virtual Error close_file(i64 fs_handle) noexcept = 0;
    [[nodiscard]] virtual Result<usize> pread_file(i64 fs_handle, u64 offset, MutByteRef dst) noexcept = 0;
    [[nodiscard]] virtual Result<usize> pwrite_file(i64 fs_handle, u64 offset, ByteRef src) noexcept = 0;
    [[nodiscard]] virtual Result<usize> append_file(i64 fs_handle, ByteRef src, u64& out_new_end) noexcept = 0;
    [[nodiscard]] virtual Result<u64> file_size(i64 fs_handle) noexcept = 0;
    [[nodiscard]] virtual Error resize_file(i64 fs_handle, u64 new_size) noexcept = 0;
    [[nodiscard]] virtual Error flush_file(i64 fs_handle) noexcept = 0;

    [[nodiscard]] virtual Error sync() noexcept = 0;
};

// Thread-safe Virtual File System with longest-prefix mount table, synthetic ancestor directories,
// open file descriptor table, working directory tracking, and advisory Shared/Exclusive file locking.
class Vfs {
public:
    static constexpr usize kMaxMounts = 16u;
    static constexpr usize kMaxOpenFiles = 64u;

    Vfs() noexcept = default;
    ~Vfs() noexcept = default;

    Vfs(const Vfs&) = delete;
    Vfs& operator=(const Vfs&) = delete;
    Vfs(Vfs&&) = delete;
    Vfs& operator=(Vfs&&) = delete;

    [[nodiscard]] Error mount(StringRef mount_point, UniquePtr<Filesystem> fs) noexcept;
    [[nodiscard]] Error mount_borrowed(StringRef mount_point, Filesystem& fs) noexcept;
    [[nodiscard]] Error unmount(StringRef mount_point) noexcept;
    void clear_mounts() noexcept;
    [[nodiscard]] Error sync_all() noexcept;

    [[nodiscard]] Result<String> current_dir(Allocator* alloc = nullptr) const;
    [[nodiscard]] Error set_current_dir(StringRef path) noexcept;
    [[nodiscard]] PathBuf resolve_path(StringRef raw_path, Allocator* alloc = nullptr) const;

    [[nodiscard]] Result<FsNodeInfo> stat(StringRef path) noexcept;
    [[nodiscard]] Result<FsSpaceInfo> disk_space(StringRef path) noexcept;
    [[nodiscard]] bool same_file(StringRef a, StringRef b) noexcept;
    [[nodiscard]] Error read_dir(StringRef path, FunctionRef<bool(const FsDirItem&)> cb) noexcept;

    [[nodiscard]] Error create_dir(StringRef path) noexcept;
    [[nodiscard]] Error remove(StringRef path) noexcept;
    [[nodiscard]] Error rename(StringRef from, StringRef to) noexcept;
    [[nodiscard]] Error set_mtime_ns(StringRef path, i64 mtime_ns) noexcept;

    [[nodiscard]] Result<i64> open(StringRef path, FsOpenFlags flags) noexcept;
    [[nodiscard]] Error close(i64 handle) noexcept;
    [[nodiscard]] Result<usize> read(i64 handle, MutByteRef dst) noexcept;
    [[nodiscard]] Result<usize> pread(i64 handle, u64 offset, MutByteRef dst) noexcept;
    [[nodiscard]] Result<usize> write(i64 handle, ByteRef src) noexcept;
    [[nodiscard]] Result<usize> pwrite(i64 handle, u64 offset, ByteRef src) noexcept;
    [[nodiscard]] Result<i64> seek(i64 handle, i64 offset, SeekOrigin origin) noexcept;
    [[nodiscard]] Result<i64> tell(i64 handle) const noexcept;
    [[nodiscard]] Result<u64> size(i64 handle) noexcept;
    [[nodiscard]] Error resize(i64 handle, u64 new_size) noexcept;
    [[nodiscard]] Error flush(i64 handle) noexcept;

    [[nodiscard]] Error lock_file(i64 handle, FileLockMode mode, bool non_blocking) noexcept;
    [[nodiscard]] Error unlock_file(i64 handle) noexcept;

private:
    struct MountSlot {
        bool active = false;
        bool unmounting = false;
        u32 active_ops = 0u;
        FixedString<64> point{};
        Filesystem* borrowed = nullptr;
        UniquePtr<Filesystem> owned{};

        [[nodiscard]] Filesystem* fs() const noexcept { return owned ? owned.get() : borrowed; }
    };

    struct OpenSlot {
        bool active = false;
        bool closing = false;
        u32 active_ops = 0u;
        u32 mount_idx = 0u;
        i64 fs_handle = -1;
        u64 inode_id = 0u;
        u64 cursor = 0u;
        FsOpenFlags flags{};
        bool has_lock = false;
        FileLockMode lock_mode = FileLockMode::Shared;
    };

    struct LockEntry {
        bool active = false;
        u32 mount_idx = 0u;
        u64 inode_id = 0u;
        u32 readers = 0u;
        i64 excl_owner = -1;
    };

    [[nodiscard]] bool resolve_mount_locked(StringRef abs_norm, u32& out_mount_idx, PathBuf& out_rel) const noexcept;
    [[nodiscard]] bool is_synthetic_dir_locked(StringRef abs_norm) const noexcept;
    [[nodiscard]] bool has_open_handles_on_mount_locked(u32 mount_idx) const noexcept;
    [[nodiscard]] Filesystem* pin_mount_locked(u32 mount_idx) noexcept;
    void unpin_mount(u32 mount_idx) noexcept;
    void unpin_handle_and_mount(usize slot_idx, u32 mount_idx) noexcept;
    void release_lock_locked(i64 handle) noexcept;
    [[nodiscard]] LockEntry* find_or_create_lock_locked(u32 mount_idx, u64 inode_id) noexcept;
    [[nodiscard]] bool can_acquire_lock_locked(const LockEntry& e, i64 handle, FileLockMode mode) const noexcept;

    mutable Mutex m_mu{};
    CondVar m_lock_cv{};
    FixedString<256> m_cwd{"/"};
    StaticArray<MountSlot, kMaxMounts> m_mounts{};
    StaticArray<OpenSlot, kMaxOpenFiles> m_open{};
    StaticArray<LockEntry, kMaxOpenFiles> m_locks{};
};

// Global kernel VFS backing `<keel/io.h>` and `<keel/fs.h>` in freestanding mode.
[[nodiscard]] Vfs& kernel_vfs() noexcept;

} // namespace keel::bare
