#include "keel/bare/vfs.h"
#include "keel/fs.h"
#include "keel/small_array.h"

namespace keel::bare {

namespace {

[[nodiscard]] PathBuf normalize_mount_point(StringRef mp) noexcept {
    PathBuf norm = path_normalize_buf(mp);
    if (norm.empty() || norm == ".") {
        norm.assign("/");
        return norm;
    }
    if (norm[0] != '/') {
        PathBuf rooted;
        rooted.push_back('/');
        rooted.append(norm.as_ref());
        norm = keel::move(rooted);
    }
    while (norm.size() > 1u && norm.back() == '/') {
        norm.pop_back();
    }
    return norm;
}

[[nodiscard]] bool is_strict_prefix_path(StringRef prefix, StringRef full) noexcept {
    if (prefix == "/") {
        return full.size() > 1u && full[0] == '/';
    }
    if (full.size() <= prefix.size()) return false;
    return full.substr(0u, prefix.size()) == prefix && full[prefix.size()] == '/';
}

} // namespace

Vfs& kernel_vfs() noexcept {
    alignas(Vfs) static u8 s_storage[sizeof(Vfs)];
    static Vfs* s_vfs = ::new (static_cast<void*>(s_storage)) Vfs();
    return *s_vfs;
}

PathBuf Vfs::resolve_path(StringRef raw_path, Allocator* alloc) const {
    if (raw_path.empty()) {
        LockGuard<Mutex> lk(m_mu);
        return PathBuf(m_cwd.as_ref(), alloc);
    }
    if (raw_path[0] == '/' || raw_path[0] == '\\') {
        PathBuf out = path_normalize_buf(raw_path, alloc);
        if (out.empty() || out == ".") out.assign("/");
        while (out.size() > 1u && out.back() == '/') out.pop_back();
        return out;
    }
    PathBuf joined(alloc);
    {
        LockGuard<Mutex> lk(m_mu);
        path_join_into(m_cwd.as_ref(), raw_path, joined);
    }
    PathBuf out = path_normalize_buf(joined.as_ref(), alloc);
    if (out.empty() || out == ".") out.assign("/");
    while (out.size() > 1u && out.back() == '/') out.pop_back();
    return out;
}

bool Vfs::resolve_mount_locked(StringRef abs_norm, u32& out_mount_idx, PathBuf& out_rel) const noexcept {
    usize best_len = 0u;
    bool found = false;
    u32 best_idx = 0u;

    for (u32 i = 0u; i < as<u32>(kMaxMounts); ++i) {
        if (!m_mounts[i].active) continue;
        const StringRef mp = m_mounts[i].point.as_ref();
        const bool match = (abs_norm == mp) || is_strict_prefix_path(mp, abs_norm);
        if (match && mp.size() >= best_len) {
            best_len = mp.size();
            best_idx = i;
            found = true;
        }
    }
    if (!found) return false;

    out_mount_idx = best_idx;
    const StringRef mp = m_mounts[best_idx].point.as_ref();
    if (mp == "/") {
        out_rel.assign(abs_norm);
    } else if (abs_norm.size() == mp.size()) {
        out_rel.assign("/");
    } else {
        out_rel.assign(abs_norm.substr(mp.size()));
    }
    if (out_rel.empty()) {
        out_rel.assign("/");
    }
    return true;
}

bool Vfs::is_synthetic_dir_locked(StringRef abs_norm) const noexcept {
    for (u32 i = 0u; i < as<u32>(kMaxMounts); ++i) {
        if (!m_mounts[i].active) continue;
        if (is_strict_prefix_path(abs_norm, m_mounts[i].point.as_ref())) {
            return true;
        }
    }
    return false;
}

bool Vfs::has_open_handles_on_mount_locked(u32 mount_idx) const noexcept {
    for (usize i = 0u; i < kMaxOpenFiles; ++i) {
        if (m_open[i].active && m_open[i].mount_idx == mount_idx) {
            return true;
        }
    }
    return false;
}

Filesystem* Vfs::pin_mount_locked(u32 mount_idx) noexcept {
    if (mount_idx >= kMaxMounts) return nullptr;
    MountSlot& ms = m_mounts[mount_idx];
    if (!ms.active || ms.unmounting) return nullptr;
    Filesystem* f = ms.fs();
    if (!f) return nullptr;
    ++ms.active_ops;
    return f;
}

void Vfs::unpin_mount(u32 mount_idx) noexcept {
    if (mount_idx >= kMaxMounts) return;
    LockGuard<Mutex> lk(m_mu);
    MountSlot& ms = m_mounts[mount_idx];
    if (ms.active_ops > 0u) {
        --ms.active_ops;
        if (ms.active_ops == 0u) {
            m_lock_cv.notify_all();
        }
    }
}

void Vfs::unpin_handle_and_mount(usize slot_idx, u32 mount_idx) noexcept {
    LockGuard<Mutex> lk(m_mu);
    bool notify = false;
    if (slot_idx < kMaxOpenFiles && m_open[slot_idx].active_ops > 0u) {
        --m_open[slot_idx].active_ops;
        if (m_open[slot_idx].active_ops == 0u) notify = true;
    }
    if (mount_idx < kMaxMounts && m_mounts[mount_idx].active_ops > 0u) {
        --m_mounts[mount_idx].active_ops;
        if (m_mounts[mount_idx].active_ops == 0u) notify = true;
    }
    if (notify) {
        m_lock_cv.notify_all();
    }
}

Error Vfs::mount(StringRef mount_point, UniquePtr<Filesystem> fs) noexcept {
    if (!fs) return Error{ErrorCode::InvalidArgument, 0};
    const PathBuf norm = normalize_mount_point(mount_point);
    if (norm.size() >= 64u) return Error{ErrorCode::InvalidArgument, 0};

    LockGuard<Mutex> lk(m_mu);
    for (usize i = 0u; i < kMaxMounts; ++i) {
        if (m_mounts[i].active && m_mounts[i].point.as_ref() == norm.as_ref()) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
    }
    for (usize i = 0u; i < kMaxMounts; ++i) {
        if (!m_mounts[i].active) {
            m_mounts[i].active = true;
            m_mounts[i].point.assign(norm.as_ref());
            m_mounts[i].borrowed = nullptr;
            m_mounts[i].owned = keel::move(fs);
            return Error::ok();
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error Vfs::mount_borrowed(StringRef mount_point, Filesystem& fs) noexcept {
    const PathBuf norm = normalize_mount_point(mount_point);
    if (norm.size() >= 64u) return Error{ErrorCode::InvalidArgument, 0};

    LockGuard<Mutex> lk(m_mu);
    for (usize i = 0u; i < kMaxMounts; ++i) {
        if (m_mounts[i].active && m_mounts[i].point.as_ref() == norm.as_ref()) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
    }
    for (usize i = 0u; i < kMaxMounts; ++i) {
        if (!m_mounts[i].active) {
            m_mounts[i].active = true;
            m_mounts[i].point.assign(norm.as_ref());
            m_mounts[i].borrowed = &fs;
            m_mounts[i].owned.reset();
            return Error::ok();
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error Vfs::unmount(StringRef mount_point) noexcept {
    const PathBuf norm = normalize_mount_point(mount_point);
    UniquePtr<Filesystem> drop_owned;
    Filesystem* fs_to_sync = nullptr;
    u32 found_idx = as<u32>(kMaxMounts);
    {
        LockGuard<Mutex> lk(m_mu);
        for (u32 i = 0u; i < as<u32>(kMaxMounts); ++i) {
            if (m_mounts[i].active && m_mounts[i].point.as_ref() == norm.as_ref()) {
                if (m_mounts[i].unmounting || has_open_handles_on_mount_locked(i) || m_mounts[i].active_ops > 0u) {
                    return Error{ErrorCode::WouldBlock, 0};
                }
                m_mounts[i].unmounting = true;
                ++m_mounts[i].active_ops;
                fs_to_sync = m_mounts[i].fs();
                found_idx = i;
                break;
            }
        }
    }
    if (found_idx == as<u32>(kMaxMounts)) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (fs_to_sync) {
        keel::discard(fs_to_sync->sync());
    }
    {
        LockGuard<Mutex> lk(m_mu);
        MountSlot& ms = m_mounts[found_idx];
        drop_owned = keel::move(ms.owned);
        ms.borrowed = nullptr;
        ms.point.clear();
        ms.active_ops = 0u;
        ms.unmounting = false;
        ms.active = false;
        m_lock_cv.notify_all();
    }
    // `drop_owned` destroyed outside `m_mu`.
    return Error::ok();
}

void Vfs::clear_mounts() noexcept {
    struct PendingClose {
        u32 mount_idx = 0u;
        i64 fs_handle = -1;
        Filesystem* fs = nullptr;
    };
    SmallArray<PendingClose, 16> pending_closes;
    SmallArray<UniquePtr<Filesystem>, 8> drop_mounts;
    SmallArray<Filesystem*, 8> sync_mounts;

    {
        LockGuard<Mutex> lk(m_mu);
        for (usize i = 0u; i < kMaxMounts; ++i) {
            if (m_mounts[i].active) {
                m_mounts[i].unmounting = true;
            }
        }
        for (usize i = 0u; i < kMaxOpenFiles; ++i) {
            if (m_open[i].active) {
                m_open[i].closing = true;
            }
        }
        for (;;) {
            bool busy = false;
            for (usize i = 0u; i < kMaxOpenFiles; ++i) {
                if (m_open[i].active_ops > 0u) {
                    busy = true;
                    break;
                }
            }
            if (!busy) {
                for (usize i = 0u; i < kMaxMounts; ++i) {
                    if (m_mounts[i].active_ops > 0u) {
                        busy = true;
                        break;
                    }
                }
            }
            if (!busy) break;
            m_lock_cv.wait(m_mu);
        }
        for (usize i = 0u; i < kMaxOpenFiles; ++i) {
            if (m_open[i].active) {
                const u32 midx = m_open[i].mount_idx;
                Filesystem* f = (midx < kMaxMounts && m_mounts[midx].active) ? m_mounts[midx].fs() : nullptr;
                if (f) {
                    pending_closes.push_back(PendingClose{midx, m_open[i].fs_handle, f});
                }
                m_open[i] = OpenSlot{};
            }
            m_locks[i] = LockEntry{};
        }
        for (usize i = 0u; i < kMaxMounts; ++i) {
            if (m_mounts[i].active) {
                if (Filesystem* f = m_mounts[i].fs()) {
                    sync_mounts.push_back(f);
                }
            }
        }
        m_cwd.assign("/");
        m_lock_cv.notify_all();
    }

    for (usize i = 0u; i < pending_closes.size(); ++i) {
        keel::discard(pending_closes[i].fs->close_file(pending_closes[i].fs_handle));
    }
    for (usize i = 0u; i < sync_mounts.size(); ++i) {
        keel::discard(sync_mounts[i]->sync());
    }

    {
        LockGuard<Mutex> lk(m_mu);
        for (usize i = 0u; i < kMaxMounts; ++i) {
            if (m_mounts[i].active) {
                if (m_mounts[i].owned) {
                    drop_mounts.push_back(keel::move(m_mounts[i].owned));
                }
                m_mounts[i] = MountSlot{};
            }
        }
        m_lock_cv.notify_all();
    }
}

Error Vfs::sync_all() noexcept {
    Error first_err = Error::ok();
    for (u32 i = 0u; i < as<u32>(kMaxMounts); ++i) {
        Filesystem* fs = nullptr;
        {
            LockGuard<Mutex> lk(m_mu);
            fs = pin_mount_locked(i);
        }
        if (!fs) continue;
        const Error e = fs->sync();
        unpin_mount(i);
        if (e.is_err() && first_err.is_ok()) {
            first_err = e;
        }
    }
    return first_err;
}

Result<String> Vfs::current_dir(Allocator* alloc) const {
    LockGuard<Mutex> lk(m_mu);
    return String::from(m_cwd.as_ref(), alloc);
}

Error Vfs::set_current_dir(StringRef path) noexcept {
    const PathBuf abs = resolve_path(path);
    if (abs.size() >= 256u) return Error{ErrorCode::InvalidArgument, 0};
    const auto st = stat(abs.as_ref());
    if (st.is_err()) return st.error();
    if (!st.value().is_dir) return Error{ErrorCode::InvalidArgument, 0};
    LockGuard<Mutex> lk(m_mu);
    m_cwd.assign(abs.as_ref());
    return Error::ok();
}

Result<FsNodeInfo> Vfs::stat(StringRef path) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (resolve_mount_locked(abs.as_ref(), midx, rel)) {
            fs = pin_mount_locked(midx);
            if (!fs) return Error{ErrorCode::NotFound, 0};
        } else if (is_synthetic_dir_locked(abs.as_ref())) {
            FsNodeInfo info{};
            info.inode_id = hash_bytes(abs.data(), abs.size());
            info.is_dir = true;
            return info;
        } else {
            return Error{ErrorCode::NotFound, 0};
        }
    }
    auto res = fs->stat(rel.as_ref());
    unpin_mount(midx);
    return res;
}

Result<FsSpaceInfo> Vfs::disk_space(StringRef path) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs.as_ref(), midx, rel)) {
            return Error{ErrorCode::NotFound, 0};
        }
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::NotFound, 0};
    }
    auto res = fs->disk_space();
    unpin_mount(midx);
    return res;
}

bool Vfs::same_file(StringRef a, StringRef b) noexcept {
    const PathBuf abs_a = resolve_path(a);
    const PathBuf abs_b = resolve_path(b);
    u32 ma = 0u;
    u32 mb = 0u;
    PathBuf rel_a;
    PathBuf rel_b;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        const bool ok_a = resolve_mount_locked(abs_a.as_ref(), ma, rel_a);
        const bool ok_b = resolve_mount_locked(abs_b.as_ref(), mb, rel_b);
        if (!ok_a && !ok_b) {
            return is_synthetic_dir_locked(abs_a.as_ref()) && (abs_a.as_ref() == abs_b.as_ref());
        }
        if (!ok_a || !ok_b || ma != mb) return false;
        fs = pin_mount_locked(ma);
        if (!fs) return false;
    }
    const auto sa = fs->stat(rel_a.as_ref());
    const auto sb = fs->stat(rel_b.as_ref());
    unpin_mount(ma);
    return sa.is_ok() && sb.is_ok() && sa.value().inode_id == sb.value().inode_id;
}

Error Vfs::read_dir(StringRef path, FunctionRef<bool(const FsDirItem&)> cb) noexcept {
    if (!cb) return Error::ok();
    const PathBuf abs = resolve_path(path);
    SmallArray<FixedString<64>, 8> synth_names;

    struct OwnedDirEntry {
        String name;
        bool is_dir = false;
        bool is_file = false;
        u64 size = 0u;
        i64 mtime_ns = 0;
    };
    Array<OwnedDirEntry> entries;

    u32 midx = 0u;
    PathBuf rel;
    bool has_mount = false;
    Filesystem* fs = nullptr;

    {
        LockGuard<Mutex> lk(m_mu);
        has_mount = resolve_mount_locked(abs.as_ref(), midx, rel);
        if (has_mount) {
            fs = pin_mount_locked(midx);
        }
        // Collect immediate child mount-point names under `abs` so synthetic parents list mounts.
        for (u32 i = 0u; i < as<u32>(kMaxMounts); ++i) {
            if (!m_mounts[i].active) continue;
            const StringRef mp = m_mounts[i].point.as_ref();
            if (!is_strict_prefix_path(abs.as_ref(), mp)) continue;
            const usize start = (abs.as_ref() == "/") ? 1u : (abs.size() + 1u);
            const StringRef rest = mp.substr(start);
            const usize slash = rest.find('/');
            const StringRef child = (slash == kInvalidIndex) ? rest : rest.substr(0u, slash);
            if (child.empty()) continue;
            bool dup = false;
            for (usize k = 0u; k < synth_names.size(); ++k) {
                if (synth_names[k].as_ref() == child) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                FixedString<64> name_buf{};
                name_buf.assign(child);
                synth_names.push_back(name_buf);
            }
        }
        if (!has_mount && synth_names.empty()) {
            return Error{ErrorCode::NotFound, 0};
        }
    }

    if (fs) {
        const Error e = fs->read_dir(rel.as_ref(), [&](const FsDirItem& item) -> bool {
            // Skip real entry if shadowed by a synthetic child mount name.
            bool shadowed = false;
            for (usize k = 0u; k < synth_names.size(); ++k) {
                if (synth_names[k].as_ref() == item.name) {
                    shadowed = true;
                    break;
                }
            }
            if (!shadowed) {
                OwnedDirEntry oe{};
                oe.name = String::from(item.name);
                oe.is_dir = item.is_dir;
                oe.is_file = item.is_file;
                oe.size = item.size;
                oe.mtime_ns = item.mtime_ns;
                entries.push_back(keel::move(oe));
            }
            return true;
        });
        unpin_mount(midx);
        if (e.is_err() && synth_names.empty()) {
            return e;
        }
    }

    for (usize k = 0u; k < synth_names.size(); ++k) {
        OwnedDirEntry oe{};
        oe.name = String::from(synth_names[k].as_ref());
        oe.is_dir = true;
        entries.push_back(keel::move(oe));
    }

    // Invoke user callback with zero VFS locks or mount pins held so callbacks can freely call fs_stat/File::open.
    for (usize i = 0u; i < entries.size(); ++i) {
        FsDirItem item{};
        item.name = entries[i].name.as_ref();
        item.is_dir = entries[i].is_dir;
        item.is_file = entries[i].is_file;
        item.size = entries[i].size;
        item.mtime_ns = entries[i].mtime_ns;
        if (!cb(item)) break;
    }
    return Error::ok();
}

Error Vfs::create_dir(StringRef path) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs.as_ref(), midx, rel)) {
            return Error{ErrorCode::NotFound, 0};
        }
        if (rel.as_ref() == "/") return Error{ErrorCode::AlreadyExists, 0};
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::NotFound, 0};
    }
    const Error e = fs->create_dir(rel.as_ref());
    unpin_mount(midx);
    return e;
}

Error Vfs::remove(StringRef path) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs.as_ref(), midx, rel)) {
            return Error{ErrorCode::NotFound, 0};
        }
        if (rel.as_ref() == "/") return Error{ErrorCode::PermissionDenied, 0};
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::NotFound, 0};
    }
    const Error e = fs->remove(rel.as_ref());
    unpin_mount(midx);
    return e;
}

Error Vfs::rename(StringRef from, StringRef to) noexcept {
    const PathBuf abs_from = resolve_path(from);
    const PathBuf abs_to = resolve_path(to);
    if (abs_from.as_ref() != abs_to.as_ref() && is_strict_prefix_path(abs_from.as_ref(), abs_to.as_ref())) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u32 mf = 0u;
    u32 mt = 0u;
    PathBuf rel_from;
    PathBuf rel_to;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs_from.as_ref(), mf, rel_from) ||
            !resolve_mount_locked(abs_to.as_ref(), mt, rel_to)) {
            return Error{ErrorCode::NotFound, 0};
        }
        if (mf != mt) {
            return Error{ErrorCode::NotSupported, 0}; // Caller (fs_move) falls back to copy+remove.
        }
        if (rel_from.as_ref() == "/" || rel_to.as_ref() == "/") {
            return Error{ErrorCode::PermissionDenied, 0};
        }
        fs = pin_mount_locked(mf);
        if (!fs) return Error{ErrorCode::NotFound, 0};
    }
    const Error e = fs->rename(rel_from.as_ref(), rel_to.as_ref());
    unpin_mount(mf);
    return e;
}

Error Vfs::set_mtime_ns(StringRef path, i64 mtime_ns) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs.as_ref(), midx, rel)) {
            return Error{ErrorCode::NotFound, 0};
        }
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::NotFound, 0};
    }
    const Error e = fs->set_mtime_ns(rel.as_ref(), mtime_ns);
    unpin_mount(midx);
    return e;
}

Result<i64> Vfs::open(StringRef path, FsOpenFlags flags) noexcept {
    const PathBuf abs = resolve_path(path);
    u32 midx = 0u;
    PathBuf rel;
    Filesystem* fs = nullptr;
    usize slot_idx = kMaxOpenFiles;
    {
        LockGuard<Mutex> lk(m_mu);
        if (!resolve_mount_locked(abs.as_ref(), midx, rel)) {
            return Error{ErrorCode::NotFound, 0};
        }
        for (usize i = 0u; i < kMaxOpenFiles; ++i) {
            if (!m_open[i].active) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx == kMaxOpenFiles) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::NotFound, 0};
        // Reserve slot while open_file runs outside m_mu.
        OpenSlot& slot = m_open[slot_idx];
        slot = OpenSlot{};
        slot.active = true;
        slot.closing = true;
        slot.active_ops = 1u;
        slot.mount_idx = midx;
    }

    FsNodeInfo info{};
    auto fh_res = fs->open_file(rel.as_ref(), flags, info);

    {
        LockGuard<Mutex> lk(m_mu);
        if (midx < kMaxMounts && m_mounts[midx].active_ops > 0u) {
            --m_mounts[midx].active_ops;
        }
        if (fh_res.is_err()) {
            m_open[slot_idx] = OpenSlot{};
            m_lock_cv.notify_all();
            return fh_res.error();
        }
        OpenSlot& slot = m_open[slot_idx];
        slot.active = true;
        slot.closing = false;
        slot.active_ops = 0u;
        slot.mount_idx = midx;
        slot.fs_handle = fh_res.value();
        slot.inode_id = info.inode_id;
        slot.cursor = flags.append ? info.size : 0u;
        slot.flags = flags;
        slot.has_lock = false;
        slot.lock_mode = FileLockMode::Shared;
        m_lock_cv.notify_all();
    }
    return as<i64>(slot_idx + 1u);
}

Error Vfs::close(i64 handle) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
        slot.closing = true;
        m_lock_cv.wait(m_mu, [&]() noexcept { return m_open[slot_idx].active_ops == 0u; });
        if (slot.has_lock) {
            release_lock_locked(handle);
        }
        midx = slot.mount_idx;
        fh = slot.fs_handle;
        if (midx < kMaxMounts && m_mounts[midx].active) {
            fs = m_mounts[midx].fs();
            if (fs) {
                ++m_mounts[midx].active_ops;
            }
        }
        slot = OpenSlot{};
        m_lock_cv.notify_all();
    }

    Error err = Error::ok();
    if (fs) {
        err = fs->close_file(fh);
        unpin_mount(midx);
    }
    return err;
}

Result<usize> Vfs::read(i64 handle, MutByteRef dst) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    u64 cur = 0u;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing || !slot.flags.read) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
        cur = slot.cursor;
    }

    auto res = fs->pread_file(fh, cur, dst);
    {
        LockGuard<Mutex> lk(m_mu);
        if (res.is_ok() && m_open[slot_idx].active) {
            m_open[slot_idx].cursor += as<u64>(res.value());
        }
        bool notify = false;
        if (m_open[slot_idx].active_ops > 0u) {
            --m_open[slot_idx].active_ops;
            if (m_open[slot_idx].active_ops == 0u) notify = true;
        }
        if (midx < kMaxMounts && m_mounts[midx].active_ops > 0u) {
            --m_mounts[midx].active_ops;
            if (m_mounts[midx].active_ops == 0u) notify = true;
        }
        if (notify) m_lock_cv.notify_all();
    }
    return res;
}

Result<usize> Vfs::pread(i64 handle, u64 offset, MutByteRef dst) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing || !slot.flags.read) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    auto res = fs->pread_file(fh, offset, dst);
    unpin_handle_and_mount(slot_idx, midx);
    return res;
}

Result<usize> Vfs::write(i64 handle, ByteRef src) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    u64 cur = 0u;
    bool is_append = false;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing || !slot.flags.write) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
        cur = slot.cursor;
        is_append = slot.flags.append;
    }

    u64 new_end = cur;
    Result<usize> res = is_append ? fs->append_file(fh, src, new_end) : fs->pwrite_file(fh, cur, src);
    {
        LockGuard<Mutex> lk(m_mu);
        if (res.is_ok() && m_open[slot_idx].active) {
            m_open[slot_idx].cursor = is_append ? new_end : (cur + as<u64>(res.value()));
        }
        bool notify = false;
        if (m_open[slot_idx].active_ops > 0u) {
            --m_open[slot_idx].active_ops;
            if (m_open[slot_idx].active_ops == 0u) notify = true;
        }
        if (midx < kMaxMounts && m_mounts[midx].active_ops > 0u) {
            --m_mounts[midx].active_ops;
            if (m_mounts[midx].active_ops == 0u) notify = true;
        }
        if (notify) m_lock_cv.notify_all();
    }
    return res;
}

Result<usize> Vfs::pwrite(i64 handle, u64 offset, ByteRef src) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing || !slot.flags.write) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    auto res = fs->pwrite_file(fh, offset, src);
    unpin_handle_and_mount(slot_idx, midx);
    return res;
}

Result<i64> Vfs::seek(i64 handle, i64 offset, SeekOrigin origin) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    if (origin != SeekOrigin::End) {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
        const i64 base = (origin == SeekOrigin::Begin) ? 0 : as<i64>(slot.cursor);
        if ((offset > 0 && base > Limits<i64>::kMax - offset) ||
            (offset < 0 && base < -offset)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const i64 next = base + offset;
        if (next < 0) return Error{ErrorCode::InvalidArgument, 0};
        slot.cursor = as<u64>(next);
        return next;
    }

    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    auto sz_res = fs->file_size(fh);
    {
        LockGuard<Mutex> lk(m_mu);
        Result<i64> out = Error{ErrorCode::InvalidArgument, 0};
        if (sz_res.is_err()) {
            out = sz_res.error();
        } else if (m_open[slot_idx].active) {
            const i64 base = as<i64>(sz_res.value());
            if ((offset > 0 && base > Limits<i64>::kMax - offset) ||
                (offset < 0 && base < -offset)) {
                out = Error{ErrorCode::InvalidArgument, 0};
            } else {
                const i64 next = base + offset;
                if (next < 0) {
                    out = Error{ErrorCode::InvalidArgument, 0};
                } else {
                    m_open[slot_idx].cursor = as<u64>(next);
                    out = next;
                }
            }
        }
        bool notify = false;
        if (m_open[slot_idx].active_ops > 0u) {
            --m_open[slot_idx].active_ops;
            if (m_open[slot_idx].active_ops == 0u) notify = true;
        }
        if (midx < kMaxMounts && m_mounts[midx].active_ops > 0u) {
            --m_mounts[midx].active_ops;
            if (m_mounts[midx].active_ops == 0u) notify = true;
        }
        if (notify) m_lock_cv.notify_all();
        return out;
    }
}

Result<i64> Vfs::tell(i64 handle) const noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    const OpenSlot& slot = m_open[as<usize>(handle - 1)];
    if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
    return as<i64>(slot.cursor);
}

Result<u64> Vfs::size(i64 handle) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    auto res = fs->file_size(fh);
    unpin_handle_and_mount(slot_idx, midx);
    return res;
}

Error Vfs::resize(i64 handle, u64 new_size) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing || !slot.flags.write) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    const Error e = fs->resize_file(fh, new_size);
    unpin_handle_and_mount(slot_idx, midx);
    return e;
}

Error Vfs::flush(i64 handle) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize slot_idx = as<usize>(handle - 1);
    u32 midx = 0u;
    i64 fh = -1;
    Filesystem* fs = nullptr;
    {
        LockGuard<Mutex> lk(m_mu);
        OpenSlot& slot = m_open[slot_idx];
        if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
        midx = slot.mount_idx;
        fs = pin_mount_locked(midx);
        if (!fs) return Error{ErrorCode::IoError, 0};
        ++slot.active_ops;
        fh = slot.fs_handle;
    }
    const Error e = fs->flush_file(fh);
    unpin_handle_and_mount(slot_idx, midx);
    return e;
}

Vfs::LockEntry* Vfs::find_or_create_lock_locked(u32 mount_idx, u64 inode_id) noexcept {
    LockEntry* free_slot = nullptr;
    for (usize i = 0u; i < kMaxOpenFiles; ++i) {
        if (m_locks[i].active && m_locks[i].mount_idx == mount_idx && m_locks[i].inode_id == inode_id) {
            return &m_locks[i];
        }
        if (!m_locks[i].active && !free_slot) {
            free_slot = &m_locks[i];
        }
    }
    if (free_slot) {
        free_slot->active = true;
        free_slot->mount_idx = mount_idx;
        free_slot->inode_id = inode_id;
        free_slot->readers = 0u;
        free_slot->excl_owner = -1;
    }
    return free_slot;
}

bool Vfs::can_acquire_lock_locked(const LockEntry& e, i64 handle, FileLockMode mode) const noexcept {
    if (mode == FileLockMode::Shared) {
        return e.excl_owner == -1 || e.excl_owner == handle;
    }
    return (e.excl_owner == -1 && e.readers == 0u) || e.excl_owner == handle;
}

void Vfs::release_lock_locked(i64 handle) noexcept {
    OpenSlot& slot = m_open[as<usize>(handle - 1)];
    if (!slot.has_lock) return;
    for (usize i = 0u; i < kMaxOpenFiles; ++i) {
        LockEntry& e = m_locks[i];
        if (!e.active || e.mount_idx != slot.mount_idx || e.inode_id != slot.inode_id) continue;
        if (slot.lock_mode == FileLockMode::Exclusive && e.excl_owner == handle) {
            e.excl_owner = -1;
        } else if (slot.lock_mode == FileLockMode::Shared && e.readers > 0u) {
            --e.readers;
        }
        if (e.excl_owner == -1 && e.readers == 0u) {
            e.active = false;
        }
        break;
    }
    slot.has_lock = false;
    m_lock_cv.notify_all();
}

Error Vfs::lock_file(i64 handle, FileLockMode mode, bool non_blocking) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    OpenSlot& slot = m_open[as<usize>(handle - 1)];
    if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
    if (slot.has_lock) {
        if (slot.lock_mode == mode) return Error::ok();
        release_lock_locked(handle);
    }
    for (;;) {
        LockEntry* e = find_or_create_lock_locked(slot.mount_idx, slot.inode_id);
        if (!e) return Error{ErrorCode::OutOfRange, 0};
        if (can_acquire_lock_locked(*e, handle, mode)) {
            if (mode == FileLockMode::Exclusive) {
                e->excl_owner = handle;
            } else {
                ++e->readers;
            }
            slot.has_lock = true;
            slot.lock_mode = mode;
            return Error::ok();
        }
        if (non_blocking) {
            return Error{ErrorCode::WouldBlock, 0};
        }
        m_lock_cv.wait(m_mu);
    }
}

Error Vfs::unlock_file(i64 handle) noexcept {
    if (handle <= 0 || as<usize>(handle - 1) >= kMaxOpenFiles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    OpenSlot& slot = m_open[as<usize>(handle - 1)];
    if (!slot.active || slot.closing) return Error{ErrorCode::InvalidArgument, 0};
    release_lock_locked(handle);
    return Error::ok();
}

} // namespace keel::bare
