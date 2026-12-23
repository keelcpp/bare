#include "keel/bare/net_stack.h"
#include "keel/net/addr.h"
#include "keel/net/poll.h"
#include "keel/net/tcp.h"
#include "keel/net/tls.h"
#include "net_internal.h"
#include "keel/number.h"
#include "keel/small_array.h"

namespace keel::net {

namespace detail {

Error ensure_net_initialized() noexcept { return Error::ok(); }
Error map_socket_os_error(i32 os_err) noexcept { return Error{ErrorCode::IoError, os_err}; }

const TlsBackendVtable* openssl_tls_backend() noexcept { return nullptr; }
const TlsBackendVtable* schannel_tls_backend() noexcept { return nullptr; }
const TlsBackendVtable* apple_tls_backend() noexcept { return nullptr; }

} // namespace detail

namespace {

[[nodiscard]] constexpr i32 hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return as<i32>(c - '0');
    if (c >= 'a' && c <= 'f') return as<i32>(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return as<i32>(c - 'A') + 10;
    return -1;
}

[[nodiscard]] usize write_char(MutStringRef buf, usize pos, char c) noexcept {
    if (pos < buf.size()) buf[pos] = c;
    return pos + 1u;
}

[[nodiscard]] usize write_u16_dec(MutStringRef buf, usize pos, u16 val) noexcept {
    char tmp[8]{};
    const usize n = format_u64(as<u64>(val), tmp, sizeof(tmp));
    for (usize i = 0u; i < n; ++i) pos = write_char(buf, pos, tmp[i]);
    return pos;
}

[[nodiscard]] usize write_u16_hex(MutStringRef buf, usize pos, u16 val) noexcept {
    char tmp[8]{};
    const usize n = format_u64(as<u64>(val), 16, false, tmp, sizeof(tmp));
    for (usize i = 0u; i < n; ++i) pos = write_char(buf, pos, tmp[i]);
    return pos;
}

[[nodiscard]] constexpr bare::NetIpv4 to_bare_v4(Ipv4Addr ip) noexcept {
    return bare::NetIpv4(ip.octets[0], ip.octets[1], ip.octets[2], ip.octets[3]);
}

[[nodiscard]] constexpr Ipv4Addr from_bare_v4(bare::NetIpv4 ip) noexcept {
    return Ipv4Addr(ip.octets[0], ip.octets[1], ip.octets[2], ip.octets[3]);
}

[[nodiscard]] constexpr bare::NetPollEvents to_bare_events(PollEvents ev) noexcept {
    bare::NetPollEvents out = bare::NetPollEvents::None;
    if (has_event(ev, PollEvents::Readable)) out |= bare::NetPollEvents::Readable;
    if (has_event(ev, PollEvents::Writable)) out |= bare::NetPollEvents::Writable;
    if (has_event(ev, PollEvents::Error)) out |= bare::NetPollEvents::Error;
    if (has_event(ev, PollEvents::Hangup)) out |= bare::NetPollEvents::Hangup;
    return out;
}

[[nodiscard]] constexpr PollEvents from_bare_events(bare::NetPollEvents ev) noexcept {
    PollEvents out = PollEvents::None;
    if (bare::has_net_event(ev, bare::NetPollEvents::Readable)) out |= PollEvents::Readable;
    if (bare::has_net_event(ev, bare::NetPollEvents::Writable)) out |= PollEvents::Writable;
    if (bare::has_net_event(ev, bare::NetPollEvents::Error)) out |= PollEvents::Error;
    if (bare::has_net_event(ev, bare::NetPollEvents::Hangup)) out |= PollEvents::Hangup;
    return out;
}

[[nodiscard]] constexpr bool eq_ascii_icase(StringRef a, StringRef b) noexcept {
    if (a.size() != b.size()) return false;
    for (usize i = 0u; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? as<char>(a[i] + ('a' - 'A')) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? as<char>(b[i] + ('a' - 'A')) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

} // namespace

// ============================================================================
// <keel/net/addr.h> — Pure IPv4 / IPv6 / SocketAddr & DNS resolve_host
// ============================================================================

Result<Ipv4Addr, ParseError> Ipv4Addr::parse(StringRef text) noexcept {
    if (text.empty()) return ParseError{ErrorCode::InvalidData, 0};
    Ipv4Addr out{};
    usize pos = 0u;
    for (usize part = 0u; part < 4u; ++part) {
        if (pos >= text.size()) return ParseError{ErrorCode::InvalidData, pos};
        const usize start = pos;
        u32 accum = 0u;
        usize digits = 0u;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            accum = accum * 10u + as<u32>(text[pos] - '0');
            ++digits;
            ++pos;
            if (digits > 3u || accum > 255u) return ParseError{ErrorCode::InvalidData, start};
        }
        if (digits == 0u || (digits > 1u && text[start] == '0')) {
            return ParseError{ErrorCode::InvalidData, start};
        }
        out.octets[part] = as<u8>(accum);
        if (part < 3u) {
            if (pos >= text.size() || text[pos] != '.') return ParseError{ErrorCode::InvalidData, pos};
            ++pos;
        }
    }
    if (pos != text.size()) return ParseError{ErrorCode::InvalidData, pos};
    return out;
}

usize Ipv4Addr::format_to(MutStringRef buf) const noexcept {
    usize pos = 0u;
    for (usize i = 0u; i < 4u; ++i) {
        if (i > 0u) pos = write_char(buf, pos, '.');
        pos = write_u16_dec(buf, pos, octets[i]);
    }
    return pos;
}

FixedString<16> Ipv4Addr::to_string() const noexcept {
    FixedString<16> out{};
    const usize n = format_to(MutStringRef(out.inline_buffer(), out.capacity()));
    out.set_inline_size(n);
    return out;
}

Result<Ipv6Addr, ParseError> Ipv6Addr::parse(StringRef text) noexcept {
    if (text.size() < 2u) return ParseError{ErrorCode::InvalidData, 0};
    u16 head[8]{};
    usize head_len = 0u;
    u16 tail[8]{};
    usize tail_len = 0u;
    bool seen_double_colon = false;
    usize pos = 0u;

    if (text[0] == ':') {
        if (text[1] != ':') return ParseError{ErrorCode::InvalidData, 0};
        seen_double_colon = true;
        pos = 2u;
        if (pos == text.size()) return Ipv6Addr{};
    }

    while (pos < text.size()) {
        if (text[pos] == ':') {
            if (seen_double_colon) return ParseError{ErrorCode::InvalidData, pos};
            seen_double_colon = true;
            ++pos;
            if (pos == text.size()) break;
            continue;
        }
        const usize start = pos;
        u32 val = 0u;
        usize digits = 0u;
        while (pos < text.size()) {
            const i32 h = hex_val(text[pos]);
            if (h < 0) break;
            val = (val << 4) | as<u32>(h);
            ++digits;
            ++pos;
            if (digits > 4u) return ParseError{ErrorCode::InvalidData, start};
        }
        if (pos < text.size() && text[pos] == '.') {
            auto v4_res = Ipv4Addr::parse(text.substr(start));
            if (v4_res.is_err()) return ParseError{ErrorCode::InvalidData, start};
            const Ipv4Addr v4 = v4_res.value();
            const u16 w0 = as<u16>((as<u16>(v4.octets[0]) << 8) | as<u16>(v4.octets[1]));
            const u16 w1 = as<u16>((as<u16>(v4.octets[2]) << 8) | as<u16>(v4.octets[3]));
            if (head_len + tail_len + 2u > 8u) return ParseError{ErrorCode::InvalidData, start};
            if (seen_double_colon) {
                tail[tail_len++] = w0;
                tail[tail_len++] = w1;
            } else {
                head[head_len++] = w0;
                head[head_len++] = w1;
            }
            pos = text.size();
            break;
        }
        if (digits == 0u) return ParseError{ErrorCode::InvalidData, start};
        if (head_len + tail_len >= 8u) return ParseError{ErrorCode::InvalidData, start};
        if (seen_double_colon) {
            tail[tail_len++] = as<u16>(val);
        } else {
            head[head_len++] = as<u16>(val);
        }
        if (pos == text.size()) break;
        if (text[pos] != ':') return ParseError{ErrorCode::InvalidData, pos};
        ++pos;
        if (pos == text.size()) return ParseError{ErrorCode::InvalidData, pos};
        if (text[pos] == ':') {
            if (seen_double_colon) return ParseError{ErrorCode::InvalidData, pos};
            seen_double_colon = true;
            ++pos;
            if (pos == text.size()) break;
        }
    }

    if (seen_double_colon) {
        if (head_len + tail_len >= 8u) return ParseError{ErrorCode::InvalidData, 0};
    } else if (head_len != 8u) {
        return ParseError{ErrorCode::InvalidData, text.size()};
    }

    u16 words[8]{};
    for (usize i = 0u; i < head_len; ++i) words[i] = head[i];
    for (usize i = 0u; i < tail_len; ++i) words[8u - tail_len + i] = tail[i];

    Ipv6Addr out{};
    for (usize i = 0u; i < 8u; ++i) {
        out.octets[i * 2u] = as<u8>((words[i] >> 8) & 0xFFu);
        out.octets[i * 2u + 1u] = as<u8>(words[i] & 0xFFu);
    }
    return out;
}

usize Ipv6Addr::format_to(MutStringRef buf) const noexcept {
    u16 words[8]{};
    for (usize i = 0u; i < 8u; ++i) {
        words[i] = as<u16>((as<u16>(octets[i * 2u]) << 8) | as<u16>(octets[i * 2u + 1u]));
    }
    usize best_start = 8u;
    usize best_len = 0u;
    usize cur_start = 0u;
    usize cur_len = 0u;
    for (usize i = 0u; i < 8u; ++i) {
        if (words[i] == 0u) {
            if (cur_len == 0u) cur_start = i;
            ++cur_len;
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
        } else {
            cur_len = 0u;
        }
    }
    if (best_len < 2u) best_start = 8u;

    usize pos = 0u;
    usize i = 0u;
    while (i < 8u) {
        if (i == best_start) {
            pos = write_char(buf, pos, ':');
            pos = write_char(buf, pos, ':');
            i += best_len;
            continue;
        }
        if (i > 0u && i != best_start + best_len) {
            pos = write_char(buf, pos, ':');
        }
        pos = write_u16_hex(buf, pos, words[i]);
        ++i;
    }
    return pos;
}

FixedString<48> Ipv6Addr::to_string() const noexcept {
    FixedString<48> out{};
    const usize n = format_to(MutStringRef(out.inline_buffer(), out.capacity()));
    out.set_inline_size(n);
    return out;
}

Result<IpAddr, ParseError> IpAddr::parse(StringRef text) noexcept {
    if (text.empty()) return ParseError{ErrorCode::InvalidData, 0};
    auto v4 = Ipv4Addr::parse(text);
    if (v4.is_ok()) return IpAddr(v4.value());
    auto v6 = Ipv6Addr::parse(text);
    if (v6.is_ok()) return IpAddr(v6.value());
    return ParseError{ErrorCode::InvalidData, 0};
}

usize IpAddr::format_to(MutStringRef buf) const noexcept {
    return is_v4() ? as_v4().format_to(buf) : as_v6().format_to(buf);
}

FixedString<64> IpAddr::to_string() const noexcept {
    FixedString<64> out{};
    const usize n = format_to(MutStringRef(out.inline_buffer(), out.capacity()));
    out.set_inline_size(n);
    return out;
}

Result<SocketAddr, ParseError> SocketAddr::parse(StringRef text) noexcept {
    if (text.empty()) return ParseError{ErrorCode::InvalidData, 0};
    if (text[0] == '[') {
        const usize close_b = text.find(']');
        if (close_b == kInvalidIndex || close_b + 2u >= text.size() || text[close_b + 1u] != ':') {
            return ParseError{ErrorCode::InvalidData, 0};
        }
        auto v6 = Ipv6Addr::parse(text.substr(1u, close_b - 1u));
        if (v6.is_err()) return v6.error();
        auto p = parse_u64(text.substr(close_b + 2u), 10);
        if (p.is_err() || p.value() > 65535ULL) return ParseError{ErrorCode::InvalidData, close_b + 2u};
        return SocketAddr(v6.value(), as<u16>(p.value()));
    }
    const usize colon = text.rfind(':');
    if (colon == kInvalidIndex) return ParseError{ErrorCode::InvalidData, 0};
    auto v4 = Ipv4Addr::parse(text.substr(0u, colon));
    if (v4.is_err()) return v4.error();
    auto p = parse_u64(text.substr(colon + 1u), 10);
    if (p.is_err() || p.value() > 65535ULL) return ParseError{ErrorCode::InvalidData, colon + 1u};
    return SocketAddr(v4.value(), as<u16>(p.value()));
}

usize SocketAddr::format_to(MutStringRef buf) const noexcept {
    usize pos = 0u;
    if (ip.is_v6()) {
        pos = write_char(buf, pos, '[');
        const MutStringRef rem = (pos < buf.size()) ? MutStringRef(buf.data() + pos, buf.size() - pos) : MutStringRef{};
        pos += ip.as_v6().format_to(rem);
        pos = write_char(buf, pos, ']');
    } else {
        const MutStringRef rem = (pos < buf.size()) ? MutStringRef(buf.data() + pos, buf.size() - pos) : MutStringRef{};
        pos += ip.as_v4().format_to(rem);
    }
    pos = write_char(buf, pos, ':');
    return write_u16_dec(buf, pos, port);
}

FixedString<72> SocketAddr::to_string() const noexcept {
    FixedString<72> out{};
    const usize n = format_to(MutStringRef(out.inline_buffer(), out.capacity()));
    out.set_inline_size(n);
    return out;
}

Result<SmallArray<SocketAddr, 4>> resolve_host(StringRef host,
                                               u16 port,
                                               ResolveFamily family,
                                               Allocator* alloc) {
    if (host.empty()) return Error{ErrorCode::InvalidArgument, 0};
    StringRef clean = host;
    if (clean.size() >= 2u && clean.front() == '[' && clean.back() == ']') {
        clean = clean.substr(1u, clean.size() - 2u);
    }

    SmallArray<SocketAddr, 4> out(alloc);
    auto lit = IpAddr::parse(clean);
    if (lit.is_ok()) {
        const IpAddr ip = lit.value();
        if (family == ResolveFamily::Ipv4Only && !ip.is_v4()) return Error{ErrorCode::NotFound, 0};
        if (family == ResolveFamily::Ipv6Only && !ip.is_v6()) return Error{ErrorCode::NotFound, 0};
        out.push_back(SocketAddr(ip, port));
        return out;
    }

    if (family == ResolveFamily::Ipv6Only) {
        return Error{ErrorCode::NotFound, 0};
    }

    if (eq_ascii_icase(clean, "localhost")) {
        out.push_back(SocketAddr(Ipv4Addr::loopback(), port));
        return out;
    }

    SmallArray<bare::NetIpv4, 4> resolved(alloc);
    const Error e = bare::kernel_net_stack().dns_resolve_a(clean, 5000u, resolved);
    if (e.is_err()) return e;
    for (usize i = 0u; i < resolved.size(); ++i) {
        out.push_back(SocketAddr(from_bare_v4(resolved[i]), port));
    }
    if (out.empty()) return Error{ErrorCode::NotFound, 0};
    return out;
}

// ============================================================================
// <keel/net/poll.h> — WakePipe & poll_sockets
// ============================================================================

Result<WakePipe> WakePipe::create() noexcept {
    u64 rh = bare::kInvalidNetHandle;
    u64 wh = bare::kInvalidNetHandle;
    const Error e = bare::kernel_net_stack().wake_pipe_create(rh, wh);
    if (e.is_err()) return e;
    return WakePipe(rh, wh);
}

Error WakePipe::notify() const noexcept {
    if (m_write_handle == kInvalidSocket) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_net_stack().wake_pipe_notify(m_write_handle);
}

void WakePipe::drain() const noexcept {
    if (m_read_handle != kInvalidSocket) {
        bare::kernel_net_stack().wake_pipe_drain(m_read_handle);
    }
}

void WakePipe::close() noexcept {
    if (m_read_handle != kInvalidSocket) {
        keel::discard(bare::kernel_net_stack().wake_pipe_close(m_read_handle));
        m_read_handle = kInvalidSocket;
        m_write_handle = kInvalidSocket;
    }
}

Result<u32> poll_sockets(MutArrayRef<PollItem> items,
                         u64 timeout_ms,
                         const Atomic<bool>* cancel_flag) noexcept {
    SmallArray<bare::NetPollItem, 16> bare_items;
    bare_items.resize(items.size());
    for (usize i = 0u; i < items.size(); ++i) {
        bare_items[i].handle = items[i].socket;
        bare_items[i].requested = to_bare_events(items[i].requested);
        bare_items[i].revents = bare::NetPollEvents::None;
    }
    auto res = bare::kernel_net_stack().poll(
        MutArrayRef<bare::NetPollItem>(bare_items.data(), bare_items.size()),
        timeout_ms,
        cancel_flag
    );
    if (res.is_err()) return res.error();
    for (usize i = 0u; i < items.size(); ++i) {
        items[i].revents = from_bare_events(bare_items[i].revents);
    }
    return res.value();
}

// ============================================================================
// <keel/net/tcp.h> — TcpStream & TcpListener
// ============================================================================

Result<TcpStream> TcpStream::connect(SocketAddr remote, const TcpOptions& opts) noexcept {
    if (!remote.ip.is_v4()) return Error{ErrorCode::NotSupported, 0};
    bare::NetIpv4 local_ip = bare::NetIpv4::any();
    u16 local_port = 0u;
    if (opts.local_bind.has_value()) {
        if (!opts.local_bind->ip.is_v4()) return Error{ErrorCode::NotSupported, 0};
        local_ip = to_bare_v4(opts.local_bind->ip.as_v4());
        local_port = opts.local_bind->port;
    }
    auto res = bare::kernel_net_stack().tcp_connect(
        bare::NetEndpoint{to_bare_v4(remote.ip.as_v4()), remote.port},
        local_ip,
        local_port,
        opts.connect_timeout_ms,
        opts.cancel_flag,
        opts.nodelay
    );
    if (res.is_err()) return res.error();
    return TcpStream(res.value(), opts.io_timeout_ms, opts.cancel_flag);
}

Result<TcpStream> TcpStream::connect_host(StringRef host, u16 port, const TcpOptions& opts) {
    auto addrs_res = resolve_host(host, port, opts.family);
    if (addrs_res.is_err()) return addrs_res.error();
    const auto& addrs = addrs_res.value();
    Error last_err{ErrorCode::NotFound, 0};
    for (usize i = 0u; i < addrs.size(); ++i) {
        auto r = connect(addrs[i], opts);
        if (r.is_ok()) return r;
        last_err = r.error();
    }
    return last_err;
}

Result<usize> TcpStream::read(MutByteRef buf) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_net_stack().tcp_read(m_handle, buf, m_io_timeout_ms, m_cancel_flag);
}

Error TcpStream::read_exact(MutByteRef buf) noexcept {
    usize done = 0u;
    while (done < buf.size()) {
        auto r = read(buf.slice(done));
        if (r.is_err()) return r.error();
        if (r.value() == 0u) return Error{ErrorCode::EndOfFile, 0};
        done += r.value();
    }
    return Error::ok();
}

Result<usize> TcpStream::write(ByteRef data) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_net_stack().tcp_write(m_handle, data, m_io_timeout_ms, m_cancel_flag);
}

Error TcpStream::write_all(ByteRef data) noexcept {
    usize done = 0u;
    while (done < data.size()) {
        auto r = write(data.slice(done));
        if (r.is_err()) return r.error();
        if (r.value() == 0u) return Error{ErrorCode::IoError, 0};
        done += r.value();
    }
    return Error::ok();
}

Error TcpStream::shutdown(ShutdownMode mode) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    bare::NetShutdownMode bm = bare::NetShutdownMode::Both;
    if (mode == ShutdownMode::Read) bm = bare::NetShutdownMode::Read;
    else if (mode == ShutdownMode::Write) bm = bare::NetShutdownMode::Write;
    return bare::kernel_net_stack().tcp_shutdown(m_handle, bm);
}

Error TcpStream::set_nodelay(bool enabled) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    return bare::kernel_net_stack().tcp_set_nodelay(m_handle, enabled);
}

Result<SocketAddr> TcpStream::local_addr() const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::kernel_net_stack().tcp_local_addr(m_handle);
    if (r.is_err()) return r.error();
    return SocketAddr(from_bare_v4(r.value().ip), r.value().port);
}

Result<SocketAddr> TcpStream::peer_addr() const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::kernel_net_stack().tcp_peer_addr(m_handle);
    if (r.is_err()) return r.error();
    return SocketAddr(from_bare_v4(r.value().ip), r.value().port);
}

Error TcpStream::close() noexcept {
    if (!is_open()) return Error::ok();
    const u64 h = m_handle;
    m_handle = kInvalidSocket;
    return bare::kernel_net_stack().tcp_close(h);
}

Result<TcpListener> TcpListener::bind(SocketAddr local, const ListenOptions& opts) noexcept {
    if (!local.ip.is_v4()) return Error{ErrorCode::NotSupported, 0};
    const u32 backlog = (opts.backlog > 0) ? as<u32>(opts.backlog) : 16u;
    auto r = bare::kernel_net_stack().tcp_listen(to_bare_v4(local.ip.as_v4()), local.port, backlog);
    if (r.is_err()) return r.error();
    return TcpListener(r.value());
}

Result<TcpStream> TcpListener::accept(u64 timeout_ms,
                                      const WakePipe* wake,
                                      const Atomic<bool>* cancel_flag) noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    const u64 wake_h = (wake && wake->is_open()) ? wake->poll_handle() : bare::kInvalidNetHandle;
    auto r = bare::kernel_net_stack().tcp_accept(m_handle, timeout_ms, wake_h, cancel_flag);
    if (r.is_err()) return r.error();
    return TcpStream::from_native(r.value(), 30000u, cancel_flag);
}

Result<SocketAddr> TcpListener::local_addr() const noexcept {
    if (!is_open()) return Error{ErrorCode::InvalidArgument, 0};
    auto r = bare::kernel_net_stack().tcp_local_addr(m_handle);
    if (r.is_err()) return r.error();
    return SocketAddr(from_bare_v4(r.value().ip), r.value().port);
}

Error TcpListener::close() noexcept {
    if (!is_open()) return Error::ok();
    const u64 h = m_handle;
    m_handle = kInvalidSocket;
    return bare::kernel_net_stack().tcp_close(h);
}

} // namespace keel::net
