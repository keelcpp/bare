#include "keel/arena.h"
#include "keel/atomic.h"
#include "keel/bare/sched.h"
#include "keel/bare/vfs.h"
#include "keel/format.h"
#include "keel/fs.h"
#include "keel/io.h"
#include "keel/small_array.h"
#include "keel/time.h"
#include "keel/utf8.h"

namespace keel {

namespace {

constexpr bool is_sep_ch(char c) noexcept { return c == '/' || c == '\\'; }

constexpr usize strip_trailing_seps_impl(StringRef path) noexcept {
    usize n = path.size();
    while (n > 1u && is_sep_ch(path[n - 1u])) {
        if (n == 3u && path[1u] == ':') break;
        --n;
    }
    return n;
}

template <typename StrT>
void path_normalize_into_impl(StringRef path, StrT& out) {
    const char* cur = out.data();
    const usize cur_len = out.size();
    if (cur && path.data() >= cur && path.data() <= cur + cur_len) {
        PathBuf tmp(out.allocator());
        path_normalize_into_impl(path, tmp);
        out.assign(tmp.as_ref());
        return;
    }
    out.clear();
    if (path.empty()) {
        out.append(".");
        return;
    }

    ArenaTemp scratch = get_scratch(out.allocator());
    SmallArray<StringRef, 32> parts(scratch.allocator());

    StringRef prefix{};
    usize i = 0u;
    bool rooted = false;
    bool unc = false;

    if (path.size() >= 2u && is_ascii_alpha(path[0u]) && path[1u] == ':') {
        prefix = path.substr(0u, 2u);
        i = 2u;
        if (i < path.size() && is_sep_ch(path[i])) {
            rooted = true;
            ++i;
        }
    } else if (path.size() >= 3u && is_sep_ch(path[0u]) && is_sep_ch(path[1u]) && !is_sep_ch(path[2u])) {
        unc = true;
        rooted = true;
        i = 2u;
    } else if (is_sep_ch(path[0u])) {
        rooted = true;
        i = 1u;
    }

    while (i < path.size()) {
        while (i < path.size() && is_sep_ch(path[i])) ++i;
        if (i >= path.size()) break;
        const usize start = i;
        while (i < path.size() && !is_sep_ch(path[i])) ++i;
        const StringRef seg = path.substr(start, i - start);
        if (seg == ".") continue;
        if (seg == "..") {
            if (!parts.empty() && parts[parts.size() - 1u] != "..") {
                parts.pop_back();
            } else if (!rooted) {
                parts.push_back(seg);
            }
        } else {
            parts.push_back(seg);
        }
    }

    if (!prefix.empty()) out.append(prefix);
    if (unc) {
        out.append("//");
    } else if (rooted) {
        out.push_back('/');
    }
    for (usize k = 0u; k < parts.size(); ++k) {
        if (k > 0u) out.push_back('/');
        out.append(parts[k]);
    }
    if (out.empty()) out.append(".");
}

[[nodiscard]] bool is_reserved_dos_name(StringRef name) noexcept {
    StringRef stem = name;
    const usize dot = stem.find('.');
    if (dot != kInvalidIndex) stem = stem.substr(0u, dot);
    while (!stem.empty() && stem.back() == ' ') {
        stem = stem.substr(0u, stem.size() - 1u);
    }
    if (stem.size() == 3u) {
        return ascii_equals_ignore_case(stem, "CON") ||
               ascii_equals_ignore_case(stem, "PRN") ||
               ascii_equals_ignore_case(stem, "AUX") ||
               ascii_equals_ignore_case(stem, "NUL");
    }
    if (stem.size() == 4u && stem[3u] >= '1' && stem[3u] <= '9') {
        const StringRef pfx = stem.substr(0u, 3u);
        return ascii_equals_ignore_case(pfx, "COM") || ascii_equals_ignore_case(pfx, "LPT");
    }
    return false;
}

[[nodiscard]] String strip_trailing_slash_alloc(StringRef norm, Allocator* alloc) {
    const usize n = strip_trailing_seps_impl(norm);
    return String::from(norm.substr(0u, n), alloc);
}

[[nodiscard]] bool is_strict_subpath_norm(StringRef dir_norm, StringRef target_norm) noexcept {
    const usize dn = strip_trailing_seps_impl(dir_norm);
    const usize tn = strip_trailing_seps_impl(target_norm);
    const StringRef d = dir_norm.substr(0u, dn);
    const StringRef t = target_norm.substr(0u, tn);
    if (d.empty() || t.size() <= d.size()) return false;
    if (t.substr(0u, d.size()) != d) return false;
    return (d.back() == '/') || (t[d.size()] == '/');
}

constinit Atomic<u64> g_temp_seq{0u};

} // namespace

// ============================================================================
// <keel/io.h> — File, FileReader, BufferedFileWriter
// ============================================================================

File file_from_native_handle_internal(i64 handle) noexcept { return File(handle); }

File::~File() noexcept { keel::discard(close()); }

File::File(File&& other) noexcept : m_handle(other.m_handle), m_sticky_error(other.m_sticky_error) {
    other.m_handle = kInvalidHandle;
    other.m_sticky_error = Error::ok();
}

File& File::operator=(File&& other) noexcept {
    if (this != &other) {
        keel::discard(close());
        m_handle = other.m_handle;
        m_sticky_error = other.m_sticky_error;
        other.m_handle = kInvalidHandle;
        other.m_sticky_error = Error::ok();
    }
    return *this;
}

Result<File> File::open(StringRef path, FileMode mode) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    auto res = bare::kernel_vfs().open(path, bare::FsOpenFlags::from_file_mode(mode));
    if (res.is_err()) return res.error();
    return File(res.value());
}

Result<usize> File::read(MutByteRef buf) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().read(m_handle, buf);
}

Result<usize> File::pread(u64 offset, MutByteRef buf) const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().pread(m_handle, offset, buf);
}

void File::write(ByteRef data) noexcept {
    if (m_sticky_error.is_err()) return;
    if (!is_open()) {
        m_sticky_error = Error{ErrorCode::InvalidArgument, 0};
        return;
    }
    if (data.empty()) return;
    auto res = bare::kernel_vfs().write(m_handle, data);
    if (res.is_err()) {
        m_sticky_error = res.error();
    }
}

Result<usize> File::pwrite(u64 offset, ByteRef data) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().pwrite(m_handle, offset, data);
}

Error File::lock(FileLockMode mode) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().lock_file(m_handle, mode, false);
}

Error File::try_lock(FileLockMode mode) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().lock_file(m_handle, mode, true);
}

Error File::unlock() noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().unlock_file(m_handle);
}

Error File::flush() noexcept {
    if (m_sticky_error.is_err()) return m_sticky_error;
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    const Error e = bare::kernel_vfs().flush(m_handle);
    if (e.is_err()) m_sticky_error = e;
    return e;
}

Result<i64> File::seek(i64 offset, SeekOrigin origin) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().seek(m_handle, offset, origin);
}

Result<i64> File::tell() const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().tell(m_handle);
}

Result<i64> File::size() const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    auto res = bare::kernel_vfs().size(m_handle);
    if (res.is_err()) return res.error();
    if (res.value() > as<u64>(Limits<i64>::kMax)) return Error{ErrorCode::OutOfRange, 0};
    return as<i64>(res.value());
}

Error File::resize(u64 new_size) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().resize(m_handle, new_size);
}

Error File::preallocate(u64 total_bytes) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    keel::unused(total_bytes);
    return Error::ok();
}

Error File::close() noexcept {
    const Error sticky = m_sticky_error;
    m_sticky_error = Error::ok();
    if (!is_open()) return sticky;
    const i64 h = m_handle;
    m_handle = kInvalidHandle;
    const Error cl_err = bare::kernel_vfs().close(h);
    return sticky.is_err() ? sticky : cl_err;
}

Result<FileReader> FileReader::open(StringRef path) noexcept {
    KEEL_TRY_ASSIGN(File file, File::open(path, FileMode::Read));
    KEEL_TRY_ASSIGN(i64 sz, file.size());
    if (sz < 0) return Error{ErrorCode::IoError, 0};
    return FileReader(keel::move(file), as<u64>(sz));
}

Result<usize> FileReader::read_at(u64 offset, MutByteRef buf) const noexcept {
    if (!m_file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    if (buf.empty() || offset >= m_size) return usize{0};
    const u64 rem_file = m_size - offset;
    const usize to_read = (as<u64>(buf.size()) < rem_file) ? buf.size() : as<usize>(rem_file);
    return m_file.pread(offset, MutByteRef(buf.data(), to_read));
}

BufferedFileWriter::~BufferedFileWriter() noexcept { keel::discard(close()); }

BufferedFileWriter::BufferedFileWriter(BufferedFileWriter&& other) noexcept
    : m_file(keel::move(other.m_file)),
      m_buf(keel::move(other.m_buf)),
      m_buffered(other.m_buffered),
      m_pos(other.m_pos) {
    other.m_buffered = 0u;
    other.m_pos = 0u;
}

BufferedFileWriter& BufferedFileWriter::operator=(BufferedFileWriter&& other) noexcept {
    if (this != &other) {
        keel::discard(close());
        m_file = keel::move(other.m_file);
        m_buf = keel::move(other.m_buf);
        m_buffered = other.m_buffered;
        m_pos = other.m_pos;
        other.m_buffered = 0u;
        other.m_pos = 0u;
    }
    return *this;
}

Result<BufferedFileWriter> BufferedFileWriter::open(StringRef path, usize buffer_bytes, Allocator* alloc) {
    KEEL_TRY_ASSIGN(File file, File::open(path, FileMode::Write));
    return from_file(keel::move(file), buffer_bytes, alloc);
}

Result<BufferedFileWriter> BufferedFileWriter::from_file(File&& file, usize buffer_bytes, Allocator* alloc) {
    if (!file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    KEEL_TRY_ASSIGN(i64 cur, file.tell());
    if (cur < 0) return Error{ErrorCode::IoError, 0};
    const usize cap = (buffer_bytes >= 4096u) ? buffer_bytes : usize{4096u};
    Array<u8> buf(cap, u8{0}, alloc);
    return BufferedFileWriter(keel::move(file), keel::move(buf), as<u64>(cur));
}

Error BufferedFileWriter::flush_buffer_only() noexcept {
    if (m_buffered == 0u) return m_file.sticky_error();
    if (!m_file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    m_file.write(ByteRef(m_buf.data(), m_buffered));
    m_buffered = 0u;
    return m_file.sticky_error();
}

Error BufferedFileWriter::write(ByteRef data) noexcept {
    if (!m_file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    if (m_file.sticky_error().is_err()) return m_file.sticky_error();
    if (data.empty()) return Error::ok();

    const usize cap = m_buf.size();
    if (data.size() <= cap - m_buffered) {
        mem_copy(m_buf.data() + m_buffered, data.data(), data.size());
        m_buffered += data.size();
        m_pos += as<u64>(data.size());
        return Error::ok();
    }

    KEEL_TRY(flush_buffer_only());
    if (data.size() >= cap) {
        m_file.write(data);
        if (m_file.sticky_error().is_err()) return m_file.sticky_error();
    } else {
        mem_copy(m_buf.data(), data.data(), data.size());
        m_buffered = data.size();
    }
    m_pos += as<u64>(data.size());
    return Error::ok();
}

Error BufferedFileWriter::write_at(u64 offset, ByteRef data) noexcept {
    if (!m_file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    if (data.empty()) return Error::ok();
    if (offset > m_pos || as<u64>(data.size()) > m_pos - offset) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    KEEL_TRY(flush_buffer_only());
    auto pw = m_file.pwrite(offset, data);
    if (pw.is_err()) return pw.error();
    auto sk = m_file.seek(as<i64>(m_pos), SeekOrigin::Begin);
    if (sk.is_err()) return sk.error();
    return Error::ok();
}

Error BufferedFileWriter::flush() noexcept {
    if (!m_file.is_open()) return Error{ErrorCode::InvalidArgument, 0};
    KEEL_TRY(flush_buffer_only());
    return m_file.flush();
}

Error BufferedFileWriter::close() noexcept {
    if (!m_file.is_open()) return Error::ok();
    const Error fl_err = flush_buffer_only();
    const Error cl_err = m_file.close();
    m_buffered = 0u;
    return fl_err.is_err() ? fl_err : cl_err;
}

// ============================================================================
// <keel/fs.h> — Pure path helpers
// ============================================================================

StringRef path_dirname(StringRef path) noexcept {
    if (path.empty()) return ".";
    const usize len = strip_trailing_seps_impl(path);
    const StringRef trimmed = path.substr(0u, len);
    usize last_sep = kInvalidIndex;
    for (usize i = trimmed.size(); i > 0u; --i) {
        if (is_sep_ch(trimmed[i - 1u])) {
            last_sep = i - 1u;
            break;
        }
    }
    if (last_sep == kInvalidIndex) return ".";
    if (last_sep == 0u) return trimmed.substr(0u, 1u);
    if (last_sep == 2u && trimmed[1u] == ':') return trimmed.substr(0u, 3u);
    while (last_sep > 1u && is_sep_ch(trimmed[last_sep - 1u])) --last_sep;
    return trimmed.substr(0u, last_sep);
}

StringRef path_basename(StringRef path) noexcept {
    if (path.empty()) return "";
    usize end = path.size();
    while (end > 0u && is_sep_ch(path[end - 1u])) --end;
    if (end == 0u) return path.substr(0u, 1u);
    usize start = end;
    while (start > 0u && !is_sep_ch(path[start - 1u])) --start;
    return path.substr(start, end - start);
}

StringRef path_extension(StringRef path) noexcept {
    const StringRef base = path_basename(path);
    if (base.empty() || base == "." || base == "..") return "";
    const usize dot = base.rfind('.');
    if (dot == kInvalidIndex || dot == 0u) return "";
    return base.substr(dot);
}

StringRef path_stem(StringRef path) noexcept {
    const StringRef base = path_basename(path);
    const StringRef ext = path_extension(base);
    return ext.empty() ? base : base.substr(0u, base.size() - ext.size());
}

bool path_is_absolute(StringRef path) noexcept {
    if (path.empty()) return false;
    if (is_sep_ch(path[0u])) return true;
    return path.size() >= 3u && is_ascii_alpha(path[0u]) && path[1u] == ':' && is_sep_ch(path[2u]);
}

void path_append(String& base, StringRef seg) {
    if (seg.empty()) {
        for (usize i = 0u; i < base.size(); ++i) {
            if (base[i] == '\\') base[i] = '/';
        }
        return;
    }
    const char* cur = base.data();
    if (cur && seg.data() >= cur && seg.data() <= cur + base.size()) {
        const usize off = as<usize>(seg.data() - cur);
        const usize len = seg.size();
        base.reserve(base.size() + 1u + len);
        seg = StringRef(base.data() + off, len);
    }
    if (base.empty() || path_is_absolute(seg)) {
        base.assign(seg);
    } else {
        base.reserve(base.size() + 1u + seg.size());
        if (!is_sep_ch(base.back())) base.push_back('/');
        usize start = 0u;
        while (start < seg.size() && is_sep_ch(seg[start])) ++start;
        base.append(seg.substr(start));
    }
    for (usize i = 0u; i < base.size(); ++i) {
        if (base[i] == '\\') base[i] = '/';
    }
}

void path_join_into(StringRef a, StringRef b, String& out) {
    const char* cur = out.data();
    const usize cur_len = out.size();
    const bool a_alias = cur && a.data() >= cur && a.data() <= cur + cur_len;
    const bool b_alias = cur && b.data() >= cur && b.data() <= cur + cur_len;
    if (a_alias || b_alias) {
        PathBuf tmp(out.allocator());
        path_join_into(a, b, tmp);
        out.assign(tmp.as_ref());
        return;
    }
    out.clear();
    if (b.empty()) {
        out.append(a);
    } else if (a.empty() || path_is_absolute(b)) {
        out.append(b);
    } else {
        out.reserve(a.size() + 1u + b.size());
        out.append(a);
        if (!is_sep_ch(a.back())) out.push_back('/');
        usize start = 0u;
        while (start < b.size() && is_sep_ch(b[start])) ++start;
        out.append(b.substr(start));
    }
    for (usize i = 0u; i < out.size(); ++i) {
        if (out[i] == '\\') out[i] = '/';
    }
}

PathBuf path_join_parts_buf(ArrayRef<StringRef> parts, Allocator* alloc) {
    PathBuf out(alloc);
    for (usize i = 0u; i < parts.size(); ++i) path_append(out, parts[i]);
    return out;
}

String path_join(StringRef a, StringRef b, Allocator* alloc) {
    String out(alloc);
    path_join_into(a, b, out);
    return out;
}

String path_join(StringRef a, StringRef b, StringRef c, Allocator* alloc) {
    const StringRef parts[3] = {a, b, c};
    return path_join_parts(ArrayRef<StringRef>(parts, 3u), alloc);
}

String path_join(StringRef a, StringRef b, StringRef c, StringRef d, Allocator* alloc) {
    const StringRef parts[4] = {a, b, c, d};
    return path_join_parts(ArrayRef<StringRef>(parts, 4u), alloc);
}

String path_join_parts(ArrayRef<StringRef> parts, Allocator* alloc) {
    String out(alloc);
    for (usize i = 0u; i < parts.size(); ++i) path_append(out, parts[i]);
    return out;
}

void path_normalize_into(StringRef path, String& out) { path_normalize_into_impl(path, out); }
void path_normalize_into(StringRef path, PathBuf& out) { path_normalize_into_impl(path, out); }

PathBuf path_normalize_buf(StringRef path, Allocator* alloc) {
    PathBuf out(alloc);
    path_normalize_into_impl(path, out);
    return out;
}

String path_normalize(StringRef path, Allocator* alloc) {
    String out(alloc);
    path_normalize_into_impl(path, out);
    return out;
}

StringRef path_validate_filename(StringRef name) noexcept {
    if (name.empty()) return "Name cannot be empty.";
    if (name == "." || name == "..") return "Name cannot be '.' or '..'.";
    if (name.back() == ' ' || name.back() == '.') return "Name cannot end with a space or dot.";
    for (usize i = 0u; i < name.size(); ++i) {
        if (as<u8>(name[i]) < 0x20u) return "Name contains invalid control characters.";
        switch (name[i]) {
        case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|':
            return "Name cannot contain / \\ : * ? \" < > |";
        default:
            break;
        }
    }
    if (is_reserved_dos_name(name)) return "Name is a reserved system device name.";
    return {};
}

String path_suggest_default_name(StringRef target_dir, StringRef base_stem, StringRef ext,
                                   bool always_number_first, Allocator* alloc) {
    String first = always_number_first ? format_alloc(alloc, "{}1{}", base_stem, ext)
                                       : format_alloc(alloc, "{}{}", base_stem, ext);
    if (target_dir.empty()) return first;
    PathBuf probe = path_join_buf(target_dir, first.as_ref());
    if (!fs_exists(probe.as_ref())) return first;
    for (u32 idx = 2u; idx <= 9999u; ++idx) {
        String cand = format_alloc(alloc, "{}{}{}", base_stem, idx, ext);
        path_join_into(target_dir, cand.as_ref(), probe);
        if (!fs_exists(probe.as_ref())) return cand;
    }
    return first;
}

String path_build_unique_copy(StringRef target_dir, StringRef entry_name, bool is_dir, Allocator* alloc) {
    String cand = path_normalize(path_join_buf(target_dir, entry_name).as_ref(), alloc);
    if (!fs_exists(cand.as_ref())) return cand;
    StringRef stem = entry_name;
    StringRef ext{};
    if (!is_dir) {
        ext = path_extension(entry_name);
        const StringRef parsed = path_stem(entry_name);
        if (!parsed.empty()) {
            stem = parsed;
        } else {
            ext = {};
        }
    }
    ArenaTemp scratch = get_scratch(alloc);
    String first_name = format_alloc(scratch.allocator(), "{}_copy{}", stem, ext);
    cand = path_normalize(path_join_buf(target_dir, first_name.as_ref()).as_ref(), alloc);
    if (!fs_exists(cand.as_ref())) return cand;
    for (u32 idx = 2u; idx <= 9999u; ++idx) {
        String next_name = format_alloc(scratch.allocator(), "{}_copy{}{}", stem, idx, ext);
        cand = path_normalize(path_join_buf(target_dir, next_name.as_ref()).as_ref(), alloc);
        if (!fs_exists(cand.as_ref())) return cand;
    }
    return cand;
}

// ============================================================================
// <keel/fs.h> — VFS-backed filesystem operations
// ============================================================================

bool fs_exists(StringRef path) noexcept {
    return !path.empty() && bare::kernel_vfs().stat(path).is_ok();
}

bool fs_is_dir(StringRef path) noexcept {
    const auto st = fs_stat(path);
    return st.is_ok() && st.value().is_dir;
}

bool fs_is_file(StringRef path) noexcept {
    const auto st = fs_stat(path);
    return st.is_ok() && st.value().is_file;
}

Result<FileStat> fs_stat(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    auto res = bare::kernel_vfs().stat(path);
    if (res.is_err()) return res.error();
    const auto& n = res.value();
    return FileStat{n.size, n.mtime_ns, n.is_dir, n.is_file};
}

Result<Array<u8>> fs_read_file(StringRef path, Allocator* alloc) {
    KEEL_TRY_ASSIGN(File f, File::open(path, FileMode::Read));
    KEEL_TRY_ASSIGN(i64 sz, f.size());
    if (sz < 0) return Error{ErrorCode::IoError, 0};
    Array<u8> buf(alloc);
    buf.resize(as<usize>(sz), u8{0});
    usize total = 0u;
    while (total < buf.size()) {
        KEEL_TRY_ASSIGN(usize n, f.read(MutByteRef(buf.data() + total, buf.size() - total)));
        if (n == 0u) break;
        total += n;
    }
    buf.resize(total);
    return buf;
}

Result<String> fs_read_text(StringRef path, Allocator* alloc) {
    KEEL_TRY_ASSIGN(File f, File::open(path, FileMode::Read));
    KEEL_TRY_ASSIGN(i64 sz, f.size());
    if (sz < 0) return Error{ErrorCode::IoError, 0};
    String text(alloc);
    text.resize(as<usize>(sz));
    usize total = 0u;
    while (total < text.size()) {
        KEEL_TRY_ASSIGN(usize n,
                        f.read(MutByteRef(reinterpret_cast<u8*>(text.data() + total), text.size() - total)));
        if (n == 0u) break;
        total += n;
    }
    text.resize(total);
    return text;
}

Error fs_write_file(StringRef path, ByteRef data) noexcept {
    KEEL_TRY_ASSIGN(File f, File::open(path, FileMode::Write));
    f.write(data);
    return f.close();
}

Error fs_write_text(StringRef path, StringRef text) noexcept {
    return fs_write_file(path, ByteRef(reinterpret_cast<const u8*>(text.data()), text.size()));
}

Error fs_write_file_atomic(StringRef path, ByteRef data) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    const StringRef dir = path_dirname(path);
    const StringRef base = path_basename(path);
    if (base.empty()) return Error{ErrorCode::InvalidArgument, 0};

    const u64 tid = bare::current_thread_id();
    const u64 seq = g_temp_seq.fetch_add(1u, MemoryOrder::Relaxed);
    String tmp_name = format_alloc(default_allocator(), ".{}.ktmp_{}_{}", base, tid, seq);
    PathBuf tmp_path = (dir == "." && path.find('/') == kInvalidIndex)
                           ? PathBuf(tmp_name.as_ref())
                           : path_join_buf(dir, tmp_name.as_ref());

    bare::FsOpenFlags flags{.write = true, .create = true, .exclusive = true};
    auto fh_res = bare::kernel_vfs().open(tmp_path.as_ref(), flags);
    if (fh_res.is_err()) return fh_res.error();
    const i64 fh = fh_res.value();

    Error err = Error::ok();
    if (!data.empty()) {
        auto wr = bare::kernel_vfs().write(fh, data);
        if (wr.is_err()) err = wr.error();
    }
    if (err.is_ok()) err = bare::kernel_vfs().flush(fh);
    const Error ce = bare::kernel_vfs().close(fh);
    if (err.is_ok()) err = ce;
    if (err.is_err()) {
        keel::discard(bare::kernel_vfs().remove(tmp_path.as_ref()));
        return err;
    }
    const Error re = bare::kernel_vfs().rename(tmp_path.as_ref(), path);
    if (re.is_err()) {
        keel::discard(bare::kernel_vfs().remove(tmp_path.as_ref()));
        return re;
    }
    return Error::ok();
}

Error fs_write_text_atomic(StringRef path, StringRef text) noexcept {
    return fs_write_file_atomic(path, ByteRef(reinterpret_cast<const u8*>(text.data()), text.size()));
}

Error fs_create_dir(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().create_dir(path);
}

Error fs_create_dirs(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    const PathBuf abs = bare::kernel_vfs().resolve_path(path);
    if (fs_is_dir(abs.as_ref())) return Error::ok();

    const StringRef s = abs.as_ref();
    usize pos = 1u;
    while (pos <= s.size()) {
        const usize next_slash = s.find('/', pos);
        const usize end = (next_slash == kInvalidIndex) ? s.size() : next_slash;
        const StringRef prefix = s.substr(0u, end);
        if (!prefix.empty() && !fs_exists(prefix)) {
            const Error ce = bare::kernel_vfs().create_dir(prefix);
            if (ce.is_err() && ce.code != ErrorCode::AlreadyExists) {
                return ce;
            }
        }
        if (next_slash == kInvalidIndex) break;
        pos = next_slash + 1u;
    }
    return Error::ok();
}

Error fs_remove(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().remove(path);
}

Error fs_remove_all(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    auto st = fs_stat(path);
    if (st.is_err()) {
        return (st.error().code == ErrorCode::NotFound) ? Error::ok() : st.error();
    }
    if (!st.value().is_dir) {
        return fs_remove(path);
    }

    struct WalkItem {
        String path;
        bool is_dir;
    };
    Array<WalkItem> items;
    const Error we = fs_read_dir(path, [&](const DirEntry& ent) -> bool {
        items.push_back(WalkItem{String::from(ent.full_path), ent.is_dir});
        return true;
    });
    if (we.is_err()) return we;

    for (usize i = 0u; i < items.size(); ++i) {
        const Error e = items[i].is_dir ? fs_remove_all(items[i].path.as_ref())
                                        : fs_remove(items[i].path.as_ref());
        if (e.is_err()) return e;
    }
    return fs_remove(path);
}

Error fs_rename(StringRef from, StringRef to) noexcept {
    if (from.empty() || to.empty()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().rename(from, to);
}

Error fs_copy_file(StringRef from, StringRef to) noexcept {
    if (from.empty() || to.empty()) return Error{ErrorCode::InvalidArgument, 0};
    KEEL_TRY_ASSIGN(File src, File::open(from, FileMode::Read));
    KEEL_TRY_ASSIGN(File dst, File::open(to, FileMode::Write));
    Array<u8> buf_arr;
    buf_arr.resize(4096u, u8{0});
    u8* buf = buf_arr.data();
    for (;;) {
        auto r = src.read(MutByteRef(buf, 4096u));
        if (r.is_err()) return r.error();
        if (r.value() == 0u) break;
        dst.write(ByteRef(buf, r.value()));
        if (dst.sticky_error().is_err()) return dst.sticky_error();
    }
    return dst.close();
}

Error fs_set_mtime_now(StringRef path) noexcept {
    if (path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_vfs().set_mtime_ns(path, wall_clock_ns());
}

Result<String> fs_current_dir(Allocator* alloc) {
    return bare::kernel_vfs().current_dir(alloc);
}

Error fs_set_current_dir(StringRef path) noexcept {
    return bare::kernel_vfs().set_current_dir(path);
}

Result<String> fs_temp_dir(Allocator* alloc) {
    return String::from("/tmp", alloc);
}

Result<String> fs_create_temp_dir(StringRef prefix, Allocator* alloc) {
    const u64 tid = bare::current_thread_id();
    for (u32 attempt = 0u; attempt < 64u; ++attempt) {
        const u64 seq = g_temp_seq.fetch_add(1u, MemoryOrder::Relaxed);
        String name = format_alloc(alloc, "/tmp/{}{}_{}", prefix, tid, seq);
        const Error e = bare::kernel_vfs().create_dir(name.as_ref());
        if (e.is_ok()) return name;
        if (e.code != ErrorCode::AlreadyExists) return e;
    }
    return Error{ErrorCode::AlreadyExists, 0};
}

Result<TempFile> fs_create_temp_file(StringRef prefix, Allocator* alloc) {
    const u64 tid = bare::current_thread_id();
    bare::FsOpenFlags flags{.read = true, .write = true, .create = true, .exclusive = true};
    for (u32 attempt = 0u; attempt < 64u; ++attempt) {
        const u64 seq = g_temp_seq.fetch_add(1u, MemoryOrder::Relaxed);
        String name = format_alloc(alloc, "/tmp/{}{}_{}", prefix, tid, seq);
        auto res = bare::kernel_vfs().open(name.as_ref(), flags);
        if (res.is_ok()) {
            return TempFile{file_from_native_handle_internal(res.value()), keel::move(name)};
        }
        if (res.error().code != ErrorCode::AlreadyExists) return res.error();
    }
    return Error{ErrorCode::AlreadyExists, 0};
}

Result<DiskSpace> fs_disk_space(StringRef path) noexcept {
    auto res = bare::kernel_vfs().disk_space(path);
    if (res.is_err()) return res.error();
    const auto& s = res.value();
    return DiskSpace{s.total_bytes, s.free_bytes, s.available_bytes};
}

bool fs_is_symlink(StringRef) noexcept { return false; }
Error fs_create_symlink(StringRef, StringRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Result<String> fs_read_symlink(StringRef, Allocator*) { return Error{ErrorCode::NotSupported, 0}; }

Result<String> fs_home_dir(Allocator* alloc) { return String::from("/", alloc); }
Result<String> fs_config_dir(Allocator* alloc) { return String::from("/etc", alloc); }
Result<String> fs_data_dir(Allocator* alloc) { return String::from("/data", alloc); }
Result<String> fs_cache_dir(Allocator* alloc) { return String::from("/tmp", alloc); }
Result<String> fs_exe_path(Allocator* alloc) { return String::from("/boot/kernel", alloc); }
Result<String> fs_exe_dir(Allocator* alloc) { return String::from("/boot", alloc); }

Result<String> fs_absolute(StringRef path, Allocator* alloc) {
    const PathBuf abs = bare::kernel_vfs().resolve_path(path, alloc);
    return String::from(abs.as_ref(), alloc);
}

Result<String> fs_realpath(StringRef path, Allocator* alloc) {
    const PathBuf abs = bare::kernel_vfs().resolve_path(path, alloc);
    if (!fs_exists(abs.as_ref())) return Error{ErrorCode::NotFound, 0};
    return String::from(abs.as_ref(), alloc);
}

Result<String> fs_weakly_canonical(StringRef raw_path, Allocator* alloc) {
    return fs_absolute(raw_path, alloc);
}

bool fs_is_strict_subpath(StringRef parent_dir, StringRef candidate_path) {
    if (parent_dir.empty() || candidate_path.empty()) return false;
    const PathBuf p = bare::kernel_vfs().resolve_path(parent_dir);
    const PathBuf c = bare::kernel_vfs().resolve_path(candidate_path);
    return is_strict_subpath_norm(p.as_ref(), c.as_ref());
}

bool fs_same_file(StringRef a, StringRef b) noexcept {
    return bare::kernel_vfs().same_file(a, b);
}

Error fs_read_dir(StringRef dir_path, FunctionRef<bool(const DirEntry&)> callback) {
    if (dir_path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    const PathBuf abs = bare::kernel_vfs().resolve_path(dir_path);
    return bare::kernel_vfs().read_dir(abs.as_ref(), [&](const bare::FsDirItem& item) -> bool {
        const PathBuf full = path_join_buf(abs.as_ref(), item.name);
        DirEntry out{};
        out.name = item.name;
        out.full_path = full.as_ref();
        out.is_dir = item.is_dir;
        out.is_file = item.is_file;
        return callback(out);
    });
}

Error fs_walk_dir(StringRef dir_path, FunctionRef<bool(const DirEntry&)> callback) {
    if (dir_path.empty()) return Error{ErrorCode::InvalidArgument, 0};
    struct DirFrame {
        String path;
    };
    Array<DirFrame> stack;
    const PathBuf start = bare::kernel_vfs().resolve_path(dir_path);
    if (!fs_is_dir(start.as_ref())) return Error{ErrorCode::NotFound, 0};
    stack.push_back(DirFrame{String::from(start.as_ref())});

    bool keep = true;
    while (!stack.empty() && keep) {
        String cur_dir = keel::move(stack.back().path);
        stack.pop_back();
        const Error e = fs_read_dir(cur_dir.as_ref(), [&](const DirEntry& ent) -> bool {
            if (!callback(ent)) {
                keep = false;
                return false;
            }
            if (ent.is_dir) {
                stack.push_back(DirFrame{String::from(ent.full_path)});
            }
            return true;
        });
        if (e.is_err()) return e;
    }
    return Error::ok();
}

Error fs_copy_tree(StringRef src_dir, StringRef dst_dir, CopyTreeOptions opts) {
    if (src_dir.empty() || dst_dir.empty()) return Error{ErrorCode::InvalidArgument, 0};
    if (!fs_exists(src_dir)) return Error{ErrorCode::NotFound, 0};
    if (!fs_is_dir(src_dir)) return Error{ErrorCode::InvalidArgument, 0};

    const String src_clean = strip_trailing_slash_alloc(
        bare::kernel_vfs().resolve_path(src_dir).as_ref(), default_allocator());
    const String dst_clean = strip_trailing_slash_alloc(
        bare::kernel_vfs().resolve_path(dst_dir).as_ref(), default_allocator());

    if (src_clean.as_ref() == dst_clean.as_ref() ||
        is_strict_subpath_norm(src_clean.as_ref(), dst_clean.as_ref())) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (!opts.overwrite_existing && fs_exists(dst_clean.as_ref())) {
        return Error{ErrorCode::AlreadyExists, 0};
    }

    struct ManifestItem {
        String rel_path;
        bool is_dir;
    };
    Array<ManifestItem> manifest;
    const usize prefix_len = (src_clean.back() == '/') ? src_clean.size() : (src_clean.size() + 1u);
    const Error we = fs_walk_dir(src_clean.as_ref(), [&](const DirEntry& ent) -> bool {
        const PathBuf norm = path_normalize_buf(ent.full_path);
        if (norm.size() > prefix_len) {
            manifest.push_back(ManifestItem{
                String::from(norm.as_ref().substr(prefix_len)),
                ent.is_dir,
            });
        }
        return true;
    });
    if (we.is_err()) return we;

    Error err = fs_create_dirs(dst_clean.as_ref());
    if (err.is_err()) return err;
    for (usize i = 0u; i < manifest.size(); ++i) {
        if (!manifest[i].is_dir) continue;
        const PathBuf d = path_join_buf(dst_clean.as_ref(), manifest[i].rel_path.as_ref());
        err = fs_create_dirs(d.as_ref());
        if (err.is_err()) return err;
    }
    for (usize i = 0u; i < manifest.size(); ++i) {
        if (manifest[i].is_dir) continue;
        const PathBuf s = path_join_buf(src_clean.as_ref(), manifest[i].rel_path.as_ref());
        const PathBuf d = path_join_buf(dst_clean.as_ref(), manifest[i].rel_path.as_ref());
        if (!opts.overwrite_existing && fs_exists(d.as_ref())) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        err = fs_copy_file(s.as_ref(), d.as_ref());
        if (err.is_err()) return err;
    }
    return Error::ok();
}

Error fs_move(StringRef from, StringRef to) {
    if (from.empty() || to.empty()) return Error{ErrorCode::InvalidArgument, 0};
    if (!fs_exists(from)) return Error{ErrorCode::NotFound, 0};

    const String src = strip_trailing_slash_alloc(
        bare::kernel_vfs().resolve_path(from).as_ref(), default_allocator());
    const String dst = strip_trailing_slash_alloc(
        bare::kernel_vfs().resolve_path(to).as_ref(), default_allocator());

    const bool src_is_dir = fs_is_dir(src.as_ref());
    if (fs_exists(dst.as_ref()) && !fs_same_file(src.as_ref(), dst.as_ref())) {
        return Error{ErrorCode::AlreadyExists, 0};
    }
    if (src_is_dir && is_strict_subpath_norm(src.as_ref(), dst.as_ref())) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const Error rn = fs_rename(src.as_ref(), dst.as_ref());
    if (rn.is_ok()) return Error::ok();

    const Error cp = src_is_dir ? fs_copy_tree(src.as_ref(), dst.as_ref(), CopyTreeOptions{.overwrite_existing = false})
                                : fs_copy_file(src.as_ref(), dst.as_ref());
    if (cp.is_err()) {
        if (cp.code != ErrorCode::AlreadyExists && fs_exists(dst.as_ref())) {
            keel::discard(src_is_dir ? fs_remove_all(dst.as_ref()) : fs_remove(dst.as_ref()));
        }
        return cp;
    }
    return src_is_dir ? fs_remove_all(src.as_ref()) : fs_remove(src.as_ref());
}

} // namespace keel
