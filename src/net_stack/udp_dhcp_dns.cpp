#include "net_stack_internal.h"

namespace keel::bare {

namespace detail {

NetPollEvents NetStackState::udp_events_locked(const UdpSocketSlot& u) const noexcept {
    NetPollEvents ev = NetPollEvents::Writable;
    if (u.count > 0u) {
        ev |= NetPollEvents::Readable;
    }
    return ev;
}

void NetStackState::handle_udp_locked(NetIpv4 src, NetIpv4 dst, ByteRef udp, TxFrameBatch&) noexcept {
    if (udp.size() < 8u) return;
    const u16 src_port = r_be16(udp.data() + 0u);
    const u16 dst_port = r_be16(udp.data() + 2u);
    const usize udp_len = as<usize>(r_be16(udp.data() + 4u));
    if (udp_len < 8u || udp_len > udp.size()) return;
    const u16 rx_csum = r_be16(udp.data() + 6u);
    if (rx_csum != 0u) {
        if (l4_ipv4_checksum(src, dst, kIpProtoUdp, udp.data(), udp_len) != 0u) {
            return;
        }
    }

    const usize payload_len = udp_len - 8u;
    if (payload_len > kMaxUdpPayload) return;
    const u8* payload = udp.data() + 8u;

    // Match exact (dst_ip, dst_port) first, then wildcard (0.0.0.0, dst_port).
    usize hit = udp_sockets.size();
    for (usize i = 0u; i < udp_sockets.size(); ++i) {
        const UdpSocketSlot& u = udp_sockets[i];
        if (!u.active || u.local_port != dst_port) continue;
        if (u.local_ip == dst) {
            hit = i;
            break;
        }
        if (u.local_ip.is_unspecified() && hit == udp_sockets.size()) {
            hit = i;
        }
    }
    if (hit == udp_sockets.size()) return;

    UdpSocketSlot& u = udp_sockets[hit];
    if (u.count >= u.rx_queue.size()) return; // Drop on full socket queue.
    UdpDatagram& dg = u.rx_queue[u.tail];
    dg.src = NetEndpoint{src, src_port};
    dg.length = payload_len;
    if (payload_len > 0u) {
        mem_copy(dg.data.data(), payload, payload_len);
    }
    u.tail = (u.tail + 1u) % u.rx_queue.size();
    ++u.count;
    event_cv.notify_all();
}

namespace {

// DHCPv4 constants
constexpr u32 kDhcpMagicCookie = 0x63825363u;
constexpr usize kDhcpFixedLen = 240u;

struct DhcpParsed {
    u8 msg_type = 0u;
    NetIpv4 yiaddr{};
    NetIpv4 netmask{};
    NetIpv4 gateway{};
    NetIpv4 dns{};
    NetIpv4 server_id{};
    bool has_server_id = false;
};

[[nodiscard]] bool parse_dhcp_packet(ByteRef pkt, u32 expected_xid, const MacAddr& our_mac, DhcpParsed& out) noexcept {
    out = DhcpParsed{};
    if (pkt.size() < kDhcpFixedLen) return false;
    if (pkt[0] != 2u || pkt[1] != 1u || pkt[2] != 6u) return false; // BOOTREPLY, Ethernet, hlen=6
    if (r_be32(pkt.data() + 4u) != expected_xid) return false;
    if (mem_cmp(pkt.data() + 28u, our_mac.data(), 6u) != 0) return false;
    if (r_be32(pkt.data() + 236u) != kDhcpMagicCookie) return false;

    out.yiaddr = NetIpv4(pkt[16], pkt[17], pkt[18], pkt[19]);

    usize pos = kDhcpFixedLen;
    while (pos < pkt.size()) {
        const u8 opt = pkt[pos++];
        if (opt == 0u) continue;    // Pad
        if (opt == 255u) break;     // End
        if (pos >= pkt.size()) break;
        const usize len = as<usize>(pkt[pos++]);
        if (len > pkt.size() - pos) break;
        const u8* val = pkt.data() + pos;
        if (opt == 53u && len >= 1u) {
            out.msg_type = val[0];
        } else if (opt == 1u && len >= 4u) {
            out.netmask = NetIpv4(val[0], val[1], val[2], val[3]);
        } else if (opt == 3u && len >= 4u) {
            out.gateway = NetIpv4(val[0], val[1], val[2], val[3]);
        } else if (opt == 6u && len >= 4u) {
            out.dns = NetIpv4(val[0], val[1], val[2], val[3]);
        } else if (opt == 54u && len >= 4u) {
            out.server_id = NetIpv4(val[0], val[1], val[2], val[3]);
            out.has_server_id = true;
        }
        pos += len;
    }
    return out.msg_type != 0u;
}

[[nodiscard]] usize build_dhcp_packet(u8* buf, usize cap, u32 xid, const MacAddr& our_mac,
                                      u8 msg_type, NetIpv4 req_ip, NetIpv4 server_id, bool has_server_id) noexcept {
    if (cap < 300u) return 0u;
    mem_zero(buf, 300u);
    buf[0] = 1u; // BOOTREQUEST
    buf[1] = 1u; // Ethernet
    buf[2] = 6u; // Hardware len
    buf[3] = 0u;
    w_be32(buf + 4u, xid);
    w_be16(buf + 10u, 0x8000u); // Broadcast flag
    mem_copy(buf + 28u, our_mac.data(), 6u);
    w_be32(buf + 236u, kDhcpMagicCookie);

    usize pos = 240u;
    buf[pos++] = 53u; buf[pos++] = 1u; buf[pos++] = msg_type;
    if (msg_type == 3u) {
        // Requested IP Address (option 50)
        buf[pos++] = 50u; buf[pos++] = 4u;
        mem_copy(buf + pos, req_ip.octets.data(), 4u);
        pos += 4u;
        if (has_server_id) {
            buf[pos++] = 54u; buf[pos++] = 4u;
            mem_copy(buf + pos, server_id.octets.data(), 4u);
            pos += 4u;
        }
    }
    // Parameter Request List: Subnet Mask (1), Router (3), DNS (6)
    buf[pos++] = 55u; buf[pos++] = 3u; buf[pos++] = 1u; buf[pos++] = 3u; buf[pos++] = 6u;
    buf[pos++] = 255u; // End
    return (pos < 300u) ? 300u : pos;
}

// Skips a DNS domain name with RFC 1035 compression pointer loop protection (max 16 hops).
[[nodiscard]] bool dns_skip_name(ByteRef pkt, usize& pos) noexcept {
    if (pos >= pkt.size()) return false;
    usize cur = pos;
    usize end_pos = 0u;
    bool jumped = false;
    for (u32 hops = 0u; hops < 16u; ++hops) {
        if (cur >= pkt.size()) return false;
        const u8 len = pkt[cur];
        if (len == 0u) {
            if (!jumped) end_pos = cur + 1u;
            pos = end_pos;
            return true;
        }
        if ((len & 0xC0u) == 0xC0u) {
            if (cur + 1u >= pkt.size()) return false;
            const usize ptr = as<usize>(((as<u16>(len & 0x3Fu)) << 8) | as<u16>(pkt[cur + 1u]));
            if (ptr >= pkt.size() || ptr == cur) return false;
            if (!jumped) {
                end_pos = cur + 2u;
                jumped = true;
            }
            cur = ptr;
            continue;
        }
        if ((len & 0xC0u) != 0u) return false;
        if (cur + 1u + as<usize>(len) > pkt.size()) return false;
        cur += 1u + as<usize>(len);
    }
    return false; // Compression loop exceeded max hops
}

[[nodiscard]] usize encode_dns_query(StringRef hostname, u16 txid, u8* out, usize cap) noexcept {
    if (hostname.empty() || hostname.size() > 253u || cap < 512u) return 0u;
    if (hostname.back() == '.') {
        hostname = hostname.substr(0u, hostname.size() - 1u);
        if (hostname.empty() || hostname.back() == '.') return 0u;
    }
    mem_zero(out, 12u);
    w_be16(out + 0u, txid);
    w_be16(out + 2u, 0x0100u); // RD = 1
    w_be16(out + 4u, 1u);      // QDCOUNT = 1

    usize pos = 12u;
    usize i = 0u;
    while (i < hostname.size()) {
        if (hostname[i] == '.') return 0u;
        const usize start = i;
        while (i < hostname.size() && hostname[i] != '.') ++i;
        const usize label_len = i - start;
        if (label_len == 0u || label_len > 63u || pos + 1u + label_len + 5u > cap) {
            return 0u;
        }
        out[pos++] = as<u8>(label_len);
        mem_copy(out + pos, hostname.data() + start, label_len);
        pos += label_len;
        if (i < hostname.size()) {
            ++i; // Skip single separating dot.
            if (i == hostname.size()) return 0u;
        }
    }
    out[pos++] = 0u;
    w_be16(out + pos, 1u); pos += 2u; // QTYPE = A
    w_be16(out + pos, 1u); pos += 2u; // QCLASS = IN
    return pos;
}

} // namespace

} // namespace detail

// ============================================================================
// UDP Public API
// ============================================================================

Result<u64> NetStack::udp_open(NetIpv4 bind_ip, u16 bind_port) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;
    LockGuard<Mutex> lk(s.mu);

    u16 port = bind_port;
    if (port == 0u) {
        port = s.alloc_ephemeral_port_locked();
    } else {
        for (usize i = 0u; i < s.udp_sockets.size(); ++i) {
            if (s.udp_sockets[i].active && s.udp_sockets[i].local_port == port &&
                (s.udp_sockets[i].local_ip == bind_ip || s.udp_sockets[i].local_ip.is_unspecified() ||
                 bind_ip.is_unspecified())) {
                return Error{ErrorCode::AlreadyExists, 0};
            }
        }
    }

    for (usize i = 0u; i < s.udp_sockets.size(); ++i) {
        detail::UdpSocketSlot& u = s.udp_sockets[i];
        if (!u.active) {
            u.active = true;
            u.gen = as<u16>((u.gen + 1u) & 0xFFu);
            if (u.gen == 0u) u.gen = 1u;
            u.local_ip = bind_ip;
            u.local_port = port;
            u.head = 0u;
            u.tail = 0u;
            u.count = 0u;
            if (u.rx_queue.empty()) {
                u.rx_queue = Array<detail::UdpDatagram>(s.alloc);
                u.rx_queue.resize(detail::kUdpRxQueueSize);
            }
            return detail::make_handle(detail::HandleKind::Udp, u.gen, as<u32>(i));
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error NetStack::udp_send_to(u64 handle, NetEndpoint dst, ByteRef payload) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    if (detail::handle_kind(handle) != detail::HandleKind::Udp) return Error{ErrorCode::InvalidArgument, 0};
    if (payload.size() > detail::kMaxUdpPayload) return Error{ErrorCode::InvalidArgument, 0};

    detail::NetStackState& s = *m_state;
    detail::TxFrameBatch tx(s);
    {
        LockGuard<Mutex> lk(s.mu);
        const usize idx = detail::handle_index(handle);
        if (idx >= s.udp_sockets.size()) return Error{ErrorCode::InvalidArgument, 0};
        const detail::UdpSocketSlot& u = s.udp_sockets[idx];
        if (!u.active || u.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};

        const NetIpv4 src_ip = u.local_ip.is_unspecified() ? s.pick_source_ip_locked(dst.ip) : u.local_ip;
        u8 seg[8u + detail::kMaxUdpPayload]{};
        const usize seg_len = 8u + payload.size();
        detail::w_be16(seg + 0u, u.local_port);
        detail::w_be16(seg + 2u, dst.port);
        detail::w_be16(seg + 4u, as<u16>(seg_len));
        detail::w_be16(seg + 6u, 0u);
        if (!payload.empty()) {
            mem_copy(seg + 8u, payload.data(), payload.size());
        }
        const u16 csum = detail::l4_ipv4_checksum(src_ip, dst.ip, detail::kIpProtoUdp, seg, seg_len);
        detail::w_be16(seg + 6u, (csum == 0u) ? 0xFFFFu : csum);
        s.send_ipv4_locked(src_ip, dst.ip, detail::kIpProtoUdp, ByteRef(seg, seg_len), tx);
    }
    tx.flush_to(*s.dev);
    return Error::ok();
}

Result<usize> NetStack::udp_recv_from(u64 handle,
                                      MutByteRef dst,
                                      NetEndpoint& out_src,
                                      u64 timeout_ms) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    if (detail::handle_kind(handle) != detail::HandleKind::Udp) return Error{ErrorCode::InvalidArgument, 0};

    detail::NetStackState& s = *m_state;
    const u64 start_ms = detail::net_now_ms();
    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (start_ms + timeout_ms);

    for (;;) {
        step();
        UniqueLock<Mutex> lk(s.mu);
        const usize idx = detail::handle_index(handle);
        if (idx >= s.udp_sockets.size()) return Error{ErrorCode::InvalidArgument, 0};
        detail::UdpSocketSlot& u = s.udp_sockets[idx];
        if (!u.active || u.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};

        if (u.count > 0u) {
            const detail::UdpDatagram& dg = u.rx_queue[u.head];
            out_src = dg.src;
            const usize copy_len = (dg.length < dst.size()) ? dg.length : dst.size();
            if (copy_len > 0u) {
                mem_copy(dst.data(), dg.data.data(), copy_len);
            }
            u.head = (u.head + 1u) % u.rx_queue.size();
            --u.count;
            return copy_len;
        }
        if (timeout_ms == 0u) {
            return Error{ErrorCode::WouldBlock, 0};
        }
        const u64 now = detail::net_now_ms();
        if (!infinite && now >= deadline_ms) {
            return Error{ErrorCode::TimedOut, 0};
        }
        const u64 rem = infinite ? 5u : (deadline_ms - now);
        const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
        keel::discard(s.event_cv.wait_for_ms(lk, slice));
    }
}

Result<NetEndpoint> NetStack::udp_local_addr(u64 handle) const noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::Udp) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(handle);
    if (idx >= m_state->udp_sockets.size()) return Error{ErrorCode::InvalidArgument, 0};
    const detail::UdpSocketSlot& u = m_state->udp_sockets[idx];
    if (!u.active || u.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
    return NetEndpoint{u.local_ip, u.local_port};
}

Error NetStack::udp_close(u64 handle) noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::Udp) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(handle);
    if (idx >= m_state->udp_sockets.size()) return Error{ErrorCode::InvalidArgument, 0};
    detail::UdpSocketSlot& u = m_state->udp_sockets[idx];
    if (!u.active || u.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
    u.active = false;
    u.local_port = 0u;
    u.head = 0u;
    u.tail = 0u;
    u.count = 0u;
    m_state->event_cv.notify_all();
    return Error::ok();
}

// ============================================================================
// DHCPv4 & DNS Client
// ============================================================================

Error NetStack::dhcp_configure(u64 timeout_ms) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    NetInterfaceConfig saved_cfg{};
    MacAddr our_mac{};
    {
        LockGuard<Mutex> lk(m_state->mu);
        saved_cfg = m_state->cfg;
        our_mac = m_state->mac;
        m_state->clear_arp_locked();
        m_state->cfg.local_ip = NetIpv4::any();
        m_state->cfg.netmask = NetIpv4::any();
        m_state->cfg.gateway = NetIpv4::any();
        m_state->cfg.dns_server = NetIpv4::any();
    }

    auto sock_r = udp_open(NetIpv4::any(), 68u);
    if (sock_r.is_err()) {
        LockGuard<Mutex> lk(m_state->mu);
        m_state->cfg = saved_cfg;
        return sock_r.error();
    }
    const u64 sock = sock_r.value();
    const u32 xid = detail::net_random_u32();
    const u64 deadline_ms = detail::net_now_ms() + timeout_ms;
    u64 last_tx_ms = 0u;
    bool got_offer = false;
    detail::DhcpParsed offer{};

    u8 pkt[576]{};
    u8 rx[1024]{};
    Error final_err = Error{ErrorCode::TimedOut, 0};

    while (detail::net_now_ms() < deadline_ms) {
        const u64 now = detail::net_now_ms();
        if (last_tx_ms == 0u || now >= last_tx_ms + 800ULL) {
            const u8 msg_type = got_offer ? 3u : 1u; // REQUEST or DISCOVER
            const usize plen = detail::build_dhcp_packet(pkt, sizeof(pkt), xid, our_mac, msg_type,
                                                         offer.yiaddr, offer.server_id, offer.has_server_id);
            keel::discard(udp_send_to(sock, NetEndpoint{NetIpv4::broadcast(), 67u}, ByteRef(pkt, plen)));
            last_tx_ms = now;
        }

        const u64 rem = (deadline_ms > detail::net_now_ms()) ? (deadline_ms - detail::net_now_ms()) : 0u;
        const u64 wait_ms = (rem < 100u) ? rem : 100u;
        NetEndpoint src{};
        auto rr = udp_recv_from(sock, MutByteRef(rx, sizeof(rx)), src, wait_ms);
        if (rr.is_ok()) {
            detail::DhcpParsed parsed{};
            if (detail::parse_dhcp_packet(ByteRef(rx, rr.value()), xid, our_mac, parsed)) {
                if (!got_offer && parsed.msg_type == 2u && !parsed.yiaddr.is_unspecified()) {
                    offer = parsed;
                    got_offer = true;
                    last_tx_ms = 0u; // Immediately send DHCPREQUEST.
                } else if (got_offer && parsed.msg_type == 5u && !parsed.yiaddr.is_unspecified()) {
                    NetInterfaceConfig applied{};
                    applied.local_ip = parsed.yiaddr;
                    applied.netmask = !parsed.netmask.is_unspecified() ? parsed.netmask
                                                                       : (!offer.netmask.is_unspecified()
                                                                              ? offer.netmask
                                                                              : NetIpv4(255u, 255u, 255u, 0u));
                    applied.gateway = !parsed.gateway.is_unspecified() ? parsed.gateway : offer.gateway;
                    applied.dns_server = !parsed.dns.is_unspecified() ? parsed.dns : offer.dns;
                    applied.time_wait_ms = saved_cfg.time_wait_ms;
                    configure_static(applied);
                    final_err = Error::ok();
                    break;
                } else if (parsed.msg_type == 6u) {
                    // DHCPNAK: restart discovery.
                    got_offer = false;
                    offer = detail::DhcpParsed{};
                    last_tx_ms = 0u;
                }
            }
        }
    }

    keel::discard(udp_close(sock));
    if (final_err.is_err()) {
        LockGuard<Mutex> lk(m_state->mu);
        m_state->cfg = saved_cfg;
    }
    return final_err;
}

Error NetStack::dns_resolve_a(StringRef hostname,
                              u64 timeout_ms,
                              SmallArray<NetIpv4, 4>& out_addrs) noexcept {
    out_addrs.clear();
    if (!m_state || hostname.empty()) return Error{ErrorCode::InvalidArgument, 0};

    const NetIpv4 dns_srv = config().dns_server;
    if (dns_srv.is_unspecified()) {
        return Error{ErrorCode::NotFound, 0};
    }

    u8 query[512]{};
    const u16 txid = as<u16>(detail::net_random_u32() & 0xFFFFu);
    const usize qlen = detail::encode_dns_query(hostname, txid, query, sizeof(query));
    if (qlen == 0u) return Error{ErrorCode::InvalidArgument, 0};

    auto sock_r = udp_open(NetIpv4::any(), 0u);
    if (sock_r.is_err()) return sock_r.error();
    const u64 sock = sock_r.value();

    const u64 deadline_ms = detail::net_now_ms() + timeout_ms;
    u64 last_tx_ms = 0u;
    u8 rx[1024]{};
    Error res = Error{ErrorCode::TimedOut, 0};

    while (detail::net_now_ms() < deadline_ms) {
        const u64 now = detail::net_now_ms();
        if (last_tx_ms == 0u || now >= last_tx_ms + 500ULL) {
            keel::discard(udp_send_to(sock, NetEndpoint{dns_srv, 53u}, ByteRef(query, qlen)));
            last_tx_ms = now;
        }
        const u64 rem = (deadline_ms > detail::net_now_ms()) ? (deadline_ms - detail::net_now_ms()) : 0u;
        const u64 wait_ms = (rem < 100u) ? rem : 100u;
        NetEndpoint src{};
        auto rr = udp_recv_from(sock, MutByteRef(rx, sizeof(rx)), src, wait_ms);
        if (rr.is_err()) continue;

        const ByteRef pkt(rx, rr.value());
        if (pkt.size() < 12u) continue;
        if (detail::r_be16(pkt.data() + 0u) != txid) continue;
        const u16 flags = detail::r_be16(pkt.data() + 2u);
        if ((flags & 0x8000u) == 0u) continue; // Not a response
        if ((flags & 0x000Fu) != 0u) {
            res = Error{ErrorCode::NotFound, as<i32>(flags & 0x000Fu)};
            break;
        }
        const u16 qdcount = detail::r_be16(pkt.data() + 4u);
        const u16 ancount = detail::r_be16(pkt.data() + 6u);
        usize pos = 12u;
        bool parse_ok = true;
        for (u16 q = 0u; q < qdcount; ++q) {
            if (!detail::dns_skip_name(pkt, pos) || pos + 4u > pkt.size()) {
                parse_ok = false;
                break;
            }
            pos += 4u;
        }
        if (!parse_ok) {
            res = Error{ErrorCode::InvalidData, 0};
            break;
        }
        for (u16 a = 0u; a < ancount; ++a) {
            if (!detail::dns_skip_name(pkt, pos) || pos + 10u > pkt.size()) {
                res = Error{ErrorCode::InvalidData, 0};
                break;
            }
            const u16 rtype = detail::r_be16(pkt.data() + pos);
            const u16 rclass = detail::r_be16(pkt.data() + pos + 2u);
            const usize rdlen = as<usize>(detail::r_be16(pkt.data() + pos + 8u));
            pos += 10u;
            if (rdlen > pkt.size() - pos) {
                res = Error{ErrorCode::InvalidData, 0};
                break;
            }
            if (rtype == 1u && rclass == 1u && rdlen == 4u) {
                const NetIpv4 ip(pkt[pos], pkt[pos + 1u], pkt[pos + 2u], pkt[pos + 3u]);
                bool dup = false;
                for (usize k = 0u; k < out_addrs.size(); ++k) {
                    if (out_addrs[k] == ip) {
                        dup = true;
                        break;
                    }
                }
                if (!dup && out_addrs.size() < 4u) {
                    out_addrs.push_back(ip);
                }
            }
            // CNAME (type 5) simply advances past rdlen; next A records carry the resolved IPv4.
            pos += rdlen;
        }
        if (!out_addrs.empty()) {
            res = Error::ok();
            break;
        }
        if (res.code == ErrorCode::TimedOut) {
            res = Error{ErrorCode::NotFound, 0};
            break;
        }
    }

    keel::discard(udp_close(sock));
    return res;
}

} // namespace keel::bare
