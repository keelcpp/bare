#include "net_stack_internal.h"
#include "keel/bare/random.h"
#include "keel/time.h"

namespace keel::bare {

namespace detail {

u32 checksum_add(u32 sum, const u8* data, usize len) noexcept {
    usize i = 0u;
    while (i + 1u < len) {
        sum += (as<u32>(data[i]) << 8) | as<u32>(data[i + 1u]);
        i += 2u;
    }
    if (i < len) {
        sum += as<u32>(data[i]) << 8;
    }
    return sum;
}

u16 checksum_finish(u32 sum) noexcept {
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return as<u16>(~sum & 0xFFFFu);
}

u16 ipv4_header_checksum(const u8* hdr, usize hdr_len) noexcept {
    return checksum_finish(checksum_add(0u, hdr, hdr_len));
}

u16 l4_ipv4_checksum(NetIpv4 src, NetIpv4 dst, u8 proto, const u8* seg, usize seg_len) noexcept {
    u8 pseudo[12]{};
    pseudo[0] = src.octets[0];
    pseudo[1] = src.octets[1];
    pseudo[2] = src.octets[2];
    pseudo[3] = src.octets[3];
    pseudo[4] = dst.octets[0];
    pseudo[5] = dst.octets[1];
    pseudo[6] = dst.octets[2];
    pseudo[7] = dst.octets[3];
    pseudo[8] = 0u;
    pseudo[9] = proto;
    w_be16(pseudo + 10u, as<u16>(seg_len));
    u32 sum = checksum_add(0u, pseudo, sizeof(pseudo));
    sum = checksum_add(sum, seg, seg_len);
    return checksum_finish(sum);
}

u64 net_now_ns() noexcept {
    const i64 t = monotonic_ns();
    return (t > 0) ? as<u64>(t) : 0u;
}

u64 net_now_ms() noexcept {
    return net_now_ns() / 1000000ULL;
}

u32 net_random_u32() noexcept {
    u32 v = 0u;
    if (hw_random_bytes(MutByteRef(reinterpret_cast<u8*>(&v), sizeof(v))).is_ok() && v != 0u) {
        return v;
    }
    // Fallback deterministic mixer if RNG unavailable.
    return as<u32>((net_now_ns() * 2654435761ULL) ^ 0xA5A55A5Au);
}

namespace {

[[nodiscard]] bool mac_equal(const MacAddr& a, const MacAddr& b) noexcept {
    for (usize i = 0u; i < 6u; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

[[nodiscard]] bool mac_is_broadcast(const MacAddr& a) noexcept {
    for (usize i = 0u; i < 6u; ++i) {
        if (a[i] != 0xFFu) return false;
    }
    return true;
}

constexpr MacAddr kBroadcastMac{u8{0xFF}, u8{0xFF}, u8{0xFF}, u8{0xFF}, u8{0xFF}, u8{0xFF}};
constexpr MacAddr kZeroMac{u8{0}, u8{0}, u8{0}, u8{0}, u8{0}, u8{0}};

} // namespace

void TxFrameBatch::push(ByteRef raw) noexcept {
    if (state) state->enqueue_tx_locked(raw);
}

void TxFrameBatch::flush() noexcept {
    if (state) state->flush_tx();
}

void NetStackState::enqueue_tx_locked(ByteRef raw) noexcept {
    if (raw.size() < 14u || raw.size() > kMaxEthFrameBytes) return;
    if (tx_count >= tx_queue.size()) return;
    TxFrame& f = tx_queue[tx_tail];
    f.length = raw.size();
    mem_copy(f.bytes.data(), raw.data(), raw.size());
    tx_tail = (tx_tail + 1u) % tx_queue.size();
    ++tx_count;
}

void NetStackState::flush_tx() noexcept {
    if (!dev) return;
    LockGuard<Mutex> flk(tx_flush_mu);
    u8 raw[kMaxEthFrameBytes]{};
    for (;;) {
        usize len = 0u;
        {
            LockGuard<Mutex> lk(mu);
            if (tx_count == 0u) break;
            TxFrame& f = tx_queue[tx_head];
            len = f.length;
            mem_copy(raw, f.bytes.data(), len);
            tx_head = (tx_head + 1u) % tx_queue.size();
            --tx_count;
        }
        if (len >= 14u) {
            keel::discard(dev->send_frame(ByteRef(raw, len)));
        }
    }
}

void NetStackState::clear_arp_locked() noexcept {
    for (usize i = 0u; i < arp_cache.size(); ++i) {
        arp_cache[i].valid = false;
    }
    for (usize i = 0u; i < arp_pending.size(); ++i) {
        arp_pending[i].active = false;
    }
}

u16 NetStackState::alloc_ephemeral_port_locked() noexcept {
    for (u32 attempt = 0u; attempt < 16384u; ++attempt) {
        u16 cand = next_ephemeral_port++;
        if (next_ephemeral_port < 49152u) next_ephemeral_port = 49152u;
        bool used = false;
        for (usize i = 0u; i < udp_sockets.size(); ++i) {
            if (udp_sockets[i].active && udp_sockets[i].local_port == cand) {
                used = true;
                break;
            }
        }
        if (!used) {
            for (usize i = 0u; i < tcp_listeners.size(); ++i) {
                if (tcp_listeners[i].active && tcp_listeners[i].bind_port == cand) {
                    used = true;
                    break;
                }
            }
        }
        if (!used) {
            for (usize i = 0u; i < tcp_conns.size(); ++i) {
                if (tcp_conns[i].active && tcp_conns[i].local.port == cand) {
                    used = true;
                    break;
                }
            }
        }
        if (!used) return cand;
    }
    return 49152u;
}

NetIpv4 NetStackState::pick_source_ip_locked(NetIpv4 dst) const noexcept {
    if (dst.is_loopback()) return NetIpv4::loopback();
    if (!cfg.local_ip.is_unspecified()) return cfg.local_ip;
    return NetIpv4::any();
}

bool NetStackState::is_local_or_loopback_locked(NetIpv4 dst) const noexcept {
    if (dst.is_loopback()) return true;
    if (!cfg.local_ip.is_unspecified() && dst == cfg.local_ip) return true;
    return false;
}

NetIpv4 NetStackState::resolve_next_hop_locked(NetIpv4 dst) const noexcept {
    if (dst.is_broadcast() || dst.is_loopback()) return dst;
    const u32 mask = cfg.netmask.to_u32_host();
    if (mask != 0u && !cfg.local_ip.is_unspecified()) {
        if ((dst.to_u32_host() & mask) == (cfg.local_ip.to_u32_host() & mask)) {
            return dst;
        }
        if (!cfg.gateway.is_unspecified()) {
            return cfg.gateway;
        }
    }
    return dst;
}

void NetStackState::emit_arp_frame_locked(u16 oper,
                                          const MacAddr& target_mac,
                                          NetIpv4 target_ip,
                                          NetIpv4 sender_ip,
                                          TxFrameBatch& tx) noexcept {
    u8 frame[42]{};
    const MacAddr& eth_dst = (oper == 1u) ? kBroadcastMac : target_mac;
    mem_copy(frame + 0u, eth_dst.data(), 6u);
    mem_copy(frame + 6u, mac.data(), 6u);
    w_be16(frame + 12u, kEtherTypeArp);

    u8* arp = frame + 14u;
    w_be16(arp + 0u, 1u);             // HTYPE = Ethernet
    w_be16(arp + 2u, kEtherTypeIpv4); // PTYPE = IPv4
    arp[4] = 6u;                      // HLEN
    arp[5] = 4u;                      // PLEN
    w_be16(arp + 6u, oper);
    mem_copy(arp + 8u, mac.data(), 6u);
    mem_copy(arp + 14u, sender_ip.octets.data(), 4u);
    const MacAddr& tha = (oper == 1u) ? kZeroMac : target_mac;
    mem_copy(arp + 18u, tha.data(), 6u);
    mem_copy(arp + 24u, target_ip.octets.data(), 4u);

    tx.push(ByteRef(frame, sizeof(frame)));
}

void NetStackState::arp_learn_locked(NetIpv4 ip, const MacAddr& learned_mac, u64 now_ms, TxFrameBatch& tx) noexcept {
    if (ip.is_unspecified() || ip.is_broadcast() || ip.is_loopback()) return;
    usize slot = arp_cache.size();
    usize oldest = 0u;
    u64 oldest_ms = Limits<u64>::kMax;
    for (usize i = 0u; i < arp_cache.size(); ++i) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            slot = i;
            break;
        }
        if (!arp_cache[i].valid && slot == arp_cache.size()) {
            slot = i;
        }
        if (arp_cache[i].valid && arp_cache[i].updated_ms < oldest_ms) {
            oldest_ms = arp_cache[i].updated_ms;
            oldest = i;
        }
    }
    if (slot == arp_cache.size()) slot = oldest;
    arp_cache[slot] = ArpEntry{true, ip, learned_mac, now_ms};

    // Flush any queued IPv4 packets waiting for this next-hop IP.
    for (usize i = 0u; i < arp_pending.size(); ++i) {
        ArpPendingSlot& p = arp_pending[i];
        if (p.active && p.next_hop == ip) {
            u8 frame[kMaxEthFrameBytes]{};
            if (p.ip_len + 14u <= sizeof(frame)) {
                mem_copy(frame + 0u, learned_mac.data(), 6u);
                mem_copy(frame + 6u, mac.data(), 6u);
                w_be16(frame + 12u, kEtherTypeIpv4);
                mem_copy(frame + 14u, p.ip_pkt.data(), p.ip_len);
                tx.push(ByteRef(frame, 14u + p.ip_len));
            }
            p.active = false;
        }
    }
}

void NetStackState::send_ipv4_locked(NetIpv4 src, NetIpv4 dst, u8 proto, ByteRef payload, TxFrameBatch& tx) noexcept {
    if (payload.size() > kMaxIpv4PacketBytes - 20u) return;
    if (src.is_unspecified() && is_local_or_loopback_locked(dst)) {
        src = dst;
    }

    u8 ip_pkt[kMaxIpv4PacketBytes]{};
    const usize total_len = 20u + payload.size();
    ip_pkt[0] = 0x45u; // IPv4, IHL=5 (20 bytes)
    ip_pkt[1] = 0u;
    w_be16(ip_pkt + 2u, as<u16>(total_len));
    w_be16(ip_pkt + 4u, ip_id_seq++);
    w_be16(ip_pkt + 6u, 0x4000u); // Don't Fragment
    ip_pkt[8] = 64u;              // TTL
    ip_pkt[9] = proto;
    w_be16(ip_pkt + 10u, 0u);
    mem_copy(ip_pkt + 12u, src.octets.data(), 4u);
    mem_copy(ip_pkt + 16u, dst.octets.data(), 4u);
    w_be16(ip_pkt + 10u, ipv4_header_checksum(ip_pkt, 20u));
    if (!payload.empty()) {
        mem_copy(ip_pkt + 20u, payload.data(), payload.size());
    }

    // Route loopback and local-IP hairpin packets internally without touching wire.
    if (is_local_or_loopback_locked(dst)) {
        if (lo_count < loopback_queue.size()) {
            LoopbackPacket& lp = loopback_queue[lo_tail];
            lp.length = total_len;
            mem_copy(lp.bytes.data(), ip_pkt, total_len);
            lo_tail = (lo_tail + 1u) % loopback_queue.size();
            ++lo_count;
            event_cv.notify_all();
        }
        return;
    }

    // Broadcast destinations transmit immediately.
    const u32 mask = cfg.netmask.to_u32_host();
    const bool is_subnet_bcast = (mask != 0u && !cfg.local_ip.is_unspecified() &&
                                  (dst.to_u32_host() == ((cfg.local_ip.to_u32_host() & mask) | ~mask)));
    if (dst.is_broadcast() || is_subnet_bcast) {
        u8 frame[kMaxEthFrameBytes]{};
        mem_copy(frame + 0u, kBroadcastMac.data(), 6u);
        mem_copy(frame + 6u, mac.data(), 6u);
        w_be16(frame + 12u, kEtherTypeIpv4);
        mem_copy(frame + 14u, ip_pkt, total_len);
        tx.push(ByteRef(frame, 14u + total_len));
        return;
    }

    const NetIpv4 next_hop = resolve_next_hop_locked(dst);
    const u64 now_ms = net_now_ms();
    for (usize i = 0u; i < arp_cache.size(); ++i) {
        if (arp_cache[i].valid && arp_cache[i].ip == next_hop) {
            if (now_ms < arp_cache[i].updated_ms + kArpCacheTtlMs) {
                u8 frame[kMaxEthFrameBytes]{};
                mem_copy(frame + 0u, arp_cache[i].mac.data(), 6u);
                mem_copy(frame + 6u, mac.data(), 6u);
                w_be16(frame + 12u, kEtherTypeIpv4);
                mem_copy(frame + 14u, ip_pkt, total_len);
                tx.push(ByteRef(frame, 14u + total_len));
                return;
            }
            arp_cache[i].valid = false;
        }
    }

    // Cache miss: queue packet in ARP pending buffer (evicting oldest) and suppress duplicate WHO-HAS storms.
    bool request_inflight = false;
    u64 inflight_last_tx_ms = now_ms;
    usize slot = arp_pending.size();
    usize oldest = 0u;
    u64 oldest_ms = Limits<u64>::kMax;
    for (usize i = 0u; i < arp_pending.size(); ++i) {
        if (arp_pending[i].active && arp_pending[i].next_hop == next_hop &&
            now_ms < arp_pending[i].last_tx_ms + 250ULL) {
            request_inflight = true;
            inflight_last_tx_ms = arp_pending[i].last_tx_ms;
        }
        if (!arp_pending[i].active) {
            if (slot == arp_pending.size()) slot = i;
            continue;
        }
        if (arp_pending[i].created_ms < oldest_ms) {
            oldest_ms = arp_pending[i].created_ms;
            oldest = i;
        }
    }
    if (slot == arp_pending.size()) slot = oldest;
    ArpPendingSlot& p = arp_pending[slot];
    p.active = true;
    p.next_hop = next_hop;
    p.created_ms = now_ms;
    p.last_tx_ms = request_inflight ? inflight_last_tx_ms : now_ms;
    p.retries = 0u;
    p.ip_len = total_len;
    mem_copy(p.ip_pkt.data(), ip_pkt, total_len);

    if (!request_inflight) {
        emit_arp_frame_locked(1u, kZeroMac, next_hop, cfg.local_ip, tx);
    }
}

void NetStackState::handle_arp_locked(ByteRef arp, TxFrameBatch& tx) noexcept {
    if (arp.size() < 28u) return;
    const u16 htype = r_be16(arp.data() + 0u);
    const u16 ptype = r_be16(arp.data() + 2u);
    if (htype != 1u || ptype != kEtherTypeIpv4 || arp[4] != 6u || arp[5] != 4u) return;
    const u16 oper = r_be16(arp.data() + 6u);
    MacAddr sha{};
    mem_copy(sha.data(), arp.data() + 8u, 6u);
    const NetIpv4 spa(arp[14], arp[15], arp[16], arp[17]);
    const NetIpv4 tpa(arp[24], arp[25], arp[26], arp[27]);

    // Ignore our own reflected frames.
    if (mac_equal(sha, mac)) return;

    const u64 now_ms = net_now_ms();
    // Learn sender mapping on both ARP Request and Reply (RFC 826).
    arp_learn_locked(spa, sha, now_ms, tx);

    if (oper == 1u && !cfg.local_ip.is_unspecified() && tpa == cfg.local_ip) {
        emit_arp_frame_locked(2u, sha, spa, cfg.local_ip, tx);
    }
}

void NetStackState::handle_icmp_locked(NetIpv4 src, NetIpv4 dst, ByteRef icmp, TxFrameBatch& tx) noexcept {
    if (icmp.size() < 8u) return;
    if (checksum_finish(checksum_add(0u, icmp.data(), icmp.size())) != 0u) return;
    const u8 type = icmp[0];
    const u8 code = icmp[1];
    if (code != 0u) return;
    const u16 id = r_be16(icmp.data() + 4u);
    const u16 seq = r_be16(icmp.data() + 6u);

    if (type == 8u) {
        // Echo Request -> Echo Reply
        u8 reply[kMaxIpv4PacketBytes]{};
        if (icmp.size() > sizeof(reply)) return;
        mem_copy(reply, icmp.data(), icmp.size());
        reply[0] = 0u; // Echo Reply
        w_be16(reply + 2u, 0u);
        w_be16(reply + 2u, checksum_finish(checksum_add(0u, reply, icmp.size())));
        const NetIpv4 resp_src = dst.is_broadcast() ? cfg.local_ip : dst;
        send_ipv4_locked(resp_src, src, kIpProtoIcmp, ByteRef(reply, icmp.size()), tx);
    } else if (type == 0u) {
        // Echo Reply -> wake matching waiter
        const u64 now = net_now_ns();
        for (usize i = 0u; i < ping_waiters.size(); ++i) {
            PingWaiter& w = ping_waiters[i];
            if (w.active && !w.replied && w.id == id && w.seq == seq) {
                w.replied = true;
                w.rtt_us = (now >= w.sent_ns) ? ((now - w.sent_ns) / 1000ULL) : 0u;
                event_cv.notify_all();
                break;
            }
        }
    }
}

void NetStackState::handle_ipv4_locked(ByteRef pkt, TxFrameBatch& tx) noexcept {
    if (pkt.size() < 20u) return;
    const u8 ver = pkt[0] >> 4;
    const usize ihl = as<usize>(pkt[0] & 0x0Fu) * 4u;
    if (ver != 4u || ihl < 20u || ihl > pkt.size()) return;
    const usize total_len = as<usize>(r_be16(pkt.data() + 2u));
    if (total_len < ihl || total_len > pkt.size()) return;
    if (ipv4_header_checksum(pkt.data(), ihl) != 0u) return;

    // Ignore fragmented packets (MF or non-zero fragment offset).
    const u16 frag = r_be16(pkt.data() + 6u);
    if ((frag & 0x3FFFu) != 0u) return;

    const u8 proto = pkt[9];
    const NetIpv4 src(pkt[12], pkt[13], pkt[14], pkt[15]);
    const NetIpv4 dst(pkt[16], pkt[17], pkt[18], pkt[19]);
    const ByteRef l4(pkt.data() + ihl, total_len - ihl);

    // Accept local IP, loopback, broadcast, subnet broadcast, and unicast DHCP replies on port 68 while unconfigured.
    const u32 mask = cfg.netmask.to_u32_host();
    const bool is_subnet_bcast = (mask != 0u && !cfg.local_ip.is_unspecified() &&
                                  (dst.to_u32_host() == ((cfg.local_ip.to_u32_host() & mask) | ~mask)));
    const bool is_dhcp_rx = cfg.local_ip.is_unspecified() && proto == kIpProtoUdp &&
                            l4.size() >= 8u && r_be16(l4.data() + 2u) == 68u;
    const bool for_us = dst.is_broadcast() || is_subnet_bcast || dst.is_loopback() ||
                        (!cfg.local_ip.is_unspecified() && dst == cfg.local_ip) || is_dhcp_rx;
    if (!for_us) return;

    if (proto == kIpProtoIcmp) {
        handle_icmp_locked(src, dst, l4, tx);
    } else if (proto == kIpProtoUdp) {
        handle_udp_locked(src, dst, l4, tx);
    } else if (proto == kIpProtoTcp) {
        handle_tcp_locked(src, dst, l4, tx);
    }
}

void NetStackState::handle_eth_frame_locked(ByteRef frame, TxFrameBatch& tx) noexcept {
    if (frame.size() < 14u) return;
    MacAddr dst_mac{};
    mem_copy(dst_mac.data(), frame.data() + 0u, 6u);
    if (!mac_equal(dst_mac, mac) && !mac_is_broadcast(dst_mac)) {
        return;
    }
    const u16 ethertype = r_be16(frame.data() + 12u);
    const ByteRef payload(frame.data() + 14u, frame.size() - 14u);
    if (ethertype == kEtherTypeArp) {
        handle_arp_locked(payload, tx);
    } else if (ethertype == kEtherTypeIpv4) {
        handle_ipv4_locked(payload, tx);
    }
}

void NetStackState::drain_loopback_locked(TxFrameBatch& tx) noexcept {
    for (u32 iter = 0u; iter < 64u && lo_count > 0u; ++iter) {
        LoopbackPacket pkt = loopback_queue[lo_head];
        lo_head = (lo_head + 1u) % loopback_queue.size();
        --lo_count;
        handle_ipv4_locked(ByteRef(pkt.bytes.data(), pkt.length), tx);
    }
}

void NetStackState::run_timers_locked(u64 now_ms, TxFrameBatch& tx) noexcept {
    // Expire stale ARP cache entries.
    for (usize i = 0u; i < arp_cache.size(); ++i) {
        if (arp_cache[i].valid && now_ms >= arp_cache[i].updated_ms + kArpCacheTtlMs) {
            arp_cache[i].valid = false;
        }
    }
    // Deduplicate ARP WHO-HAS retries per next_hop.
    for (usize i = 0u; i < arp_pending.size(); ++i) {
        ArpPendingSlot& p = arp_pending[i];
        if (!p.active) continue;
        if (now_ms >= p.last_tx_ms + 250ULL) {
            if (p.retries >= 5u) {
                p.active = false;
            } else {
                const NetIpv4 nh = p.next_hop;
                emit_arp_frame_locked(1u, kZeroMac, nh, cfg.local_ip, tx);
                for (usize j = 0u; j < arp_pending.size(); ++j) {
                    ArpPendingSlot& q = arp_pending[j];
                    if (q.active && q.next_hop == nh) {
                        if (q.retries >= 5u) {
                            q.active = false;
                        } else {
                            ++q.retries;
                            q.last_tx_ms = now_ms;
                        }
                    }
                }
            }
        }
    }
    tcp_run_timers_locked(now_ms, tx);
}

} // namespace detail

// ============================================================================
// VirtualSwitchPort & VirtualEthernetSwitch
// ============================================================================

Error VirtualSwitchPort::send_frame(ByteRef frame) noexcept {
    if (frame.empty() || frame.size() > kMaxFrameBytes) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    VirtualEthernetSwitch* sw = nullptr;
    usize pidx = 0u;
    {
        LockGuard<Mutex> lk(m_mu);
        sw = m_switch;
        pidx = m_port_idx;
    }
    if (!sw) return Error{ErrorCode::InvalidArgument, 0};
    sw->forward_from(pidx, frame);
    return Error::ok();
}

void VirtualSwitchPort::enqueue_rx(ByteRef frame) noexcept {
    if (frame.empty() || frame.size() > kMaxFrameBytes) return;
    LockGuard<Mutex> lk(m_mu);
    if (m_count >= kQueueCapacity) return;
    FrameSlot& slot = m_rx[m_tail];
    slot.length = frame.size();
    mem_copy(slot.bytes.data(), frame.data(), frame.size());
    m_tail = (m_tail + 1u) % kQueueCapacity;
    ++m_count;
}

usize VirtualSwitchPort::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    usize delivered = 0u;
    u8 pkt[kMaxFrameBytes]{};
    for (usize step = 0u; step < kQueueCapacity; ++step) {
        usize len = 0u;
        {
            LockGuard<Mutex> lk(m_mu);
            if (m_count == 0u) break;
            FrameSlot& slot = m_rx[m_head];
            len = slot.length;
            mem_copy(pkt, slot.bytes.data(), len);
            m_head = (m_head + 1u) % kQueueCapacity;
            --m_count;
        }
        if (on_frame) {
            on_frame(ByteRef(pkt, len));
        }
        ++delivered;
    }
    return delivered;
}

void VirtualSwitchPort::clear_rx() noexcept {
    LockGuard<Mutex> lk(m_mu);
    m_head = 0u;
    m_tail = 0u;
    m_count = 0u;
}

Error VirtualEthernetSwitch::attach_port(VirtualSwitchPort& port, MacAddr mac) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (m_port_count >= kMaxPorts) return Error{ErrorCode::OutOfRange, 0};
    const usize idx = m_port_count++;
    m_ports[idx] = &port;
    port.attach(this, idx, mac);
    return Error::ok();
}

void VirtualEthernetSwitch::drop_next_matching_tcp_data(u32 nth_data_frame) noexcept {
    LockGuard<Mutex> lk(m_mu);
    m_drop_nth = nth_data_frame;
}

void VirtualEthernetSwitch::delay_next_matching_tcp_data(u32 nth_data_frame, u32 release_after_frames) noexcept {
    LockGuard<Mutex> lk(m_mu);
    m_delay_nth = nth_data_frame;
    m_delay_release_after = release_after_frames;
}

void VirtualEthernetSwitch::drop_next_pure_tcp_ack() noexcept {
    LockGuard<Mutex> lk(m_mu);
    m_drop_next_pure_ack = true;
}

void VirtualEthernetSwitch::reset_fault_injection() noexcept {
    LockGuard<Mutex> lk(m_mu);
    m_tcp_data_seen = 0u;
    m_drop_nth = 0u;
    m_delay_nth = 0u;
    m_delay_release_after = 0u;
    m_drop_next_pure_ack = false;
    m_delayed.active = false;
}

void VirtualEthernetSwitch::forward_from(usize src_port_idx, ByteRef frame) noexcept {
    auto is_tcp_data_frame = [](ByteRef f) noexcept -> bool {
        if (f.size() < 54u) return false;
        if (detail::r_be16(f.data() + 12u) != detail::kEtherTypeIpv4) return false;
        const u8* ip = f.data() + 14u;
        const usize ihl = as<usize>(ip[0] & 0x0Fu) * 4u;
        if (ip[9] != detail::kIpProtoTcp || 14u + ihl + 20u > f.size()) return false;
        const u16 ip_tot = detail::r_be16(ip + 2u);
        const u8* tcp = ip + ihl;
        const usize thl = as<usize>(tcp[12] >> 4) * 4u;
        return as<usize>(ip_tot) > ihl + thl;
    };
    auto is_pure_tcp_ack = [](ByteRef f) noexcept -> bool {
        if (f.size() < 54u) return false;
        if (detail::r_be16(f.data() + 12u) != detail::kEtherTypeIpv4) return false;
        const u8* ip = f.data() + 14u;
        const usize ihl = as<usize>(ip[0] & 0x0Fu) * 4u;
        if (ip[9] != detail::kIpProtoTcp || 14u + ihl + 20u > f.size()) return false;
        const u16 ip_tot = detail::r_be16(ip + 2u);
        const u8* tcp = ip + ihl;
        const usize thl = as<usize>(tcp[12] >> 4) * 4u;
        return as<usize>(ip_tot) == ihl + thl && tcp[13] == detail::kTcpAck;
    };

    StaticArray<VirtualSwitchPort*, kMaxPorts> targets{};
    usize target_cnt = 0u;
    bool deliver_current = true;
    bool release_delayed = false;
    usize delayed_src = 0u;
    usize delayed_len = 0u;
    StaticArray<u8, VirtualSwitchPort::kMaxFrameBytes> delayed_copy{};

    {
        LockGuard<Mutex> lk(m_mu);
        if (m_drop_next_pure_ack && is_pure_tcp_ack(frame)) {
            m_drop_next_pure_ack = false;
            deliver_current = false;
        } else if (is_tcp_data_frame(frame)) {
            ++m_tcp_data_seen;
            if (m_drop_nth != 0u && m_tcp_data_seen == m_drop_nth) {
                m_drop_nth = 0u;
                deliver_current = false;
            } else if (m_delay_nth != 0u && m_tcp_data_seen == m_delay_nth && !m_delayed.active) {
                m_delay_nth = 0u;
                m_delayed.active = true;
                m_delayed.src_port_idx = src_port_idx;
                m_delayed.countdown = m_delay_release_after;
                m_delayed.length = frame.size();
                mem_copy(m_delayed.bytes.data(), frame.data(), frame.size());
                deliver_current = false;
            }
        }
        if (m_delayed.active && deliver_current) {
            if (m_delayed.countdown == 0u) {
                release_delayed = true;
                delayed_src = m_delayed.src_port_idx;
                delayed_len = m_delayed.length;
                mem_copy(delayed_copy.data(), m_delayed.bytes.data(), delayed_len);
                m_delayed.active = false;
            } else {
                --m_delayed.countdown;
            }
        }
        for (usize i = 0u; i < m_port_count; ++i) {
            if (m_ports[i]) targets[target_cnt++] = m_ports[i];
        }
    }

    if (deliver_current) {
        for (usize i = 0u; i < target_cnt; ++i) {
            if (i != src_port_idx) {
                targets[i]->enqueue_rx(frame);
            }
        }
    }
    if (release_delayed) {
        const ByteRef df(delayed_copy.data(), delayed_len);
        for (usize i = 0u; i < target_cnt; ++i) {
            if (i != delayed_src) {
                targets[i]->enqueue_rx(df);
            }
        }
    }
}

// ============================================================================
// NetStack lifecycle, worker, static config, ICMP ping
// ============================================================================

NetStack& kernel_net_stack() noexcept {
    alignas(NetStack) static u8 s_storage[sizeof(NetStack)];
    static NetStack* s_stack = ::new (static_cast<void*>(s_storage)) NetStack();
    return *s_stack;
}

NetStack::~NetStack() noexcept {
    shutdown();
}

Error NetStack::init(NetDevice& dev, Allocator* alloc) noexcept {
    shutdown();
    Allocator* a = alloc ? alloc : default_allocator();
    auto state = make_unique_in<detail::NetStackState>(a, a);
    if (!state) return Error{ErrorCode::OutOfRange, 0};
    state->dev = &dev;
    state->mac = dev.mac_addr();
    state->ping_id_seq = as<u16>(detail::net_random_u32() & 0xFFFFu);
    if (state->ping_id_seq == 0u) state->ping_id_seq = 0x4B45u;
    m_state = keel::move(state);
    return Error::ok();
}

void NetStack::shutdown() noexcept {
    if (!m_state) return;
    stop_worker();
    m_state.reset();
}

Error NetStack::start_worker() noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    if (m_state->worker_running.load(MemoryOrder::Acquire)) {
        return Error::ok();
    }
    m_state->worker_stop.store(false, MemoryOrder::Release);
    m_state->worker_running.store(true, MemoryOrder::Release);
    NetStack* self = this;
    auto tr = Thread::spawn(
        [self]() {
            while (!self->m_state->worker_stop.load(MemoryOrder::Acquire)) {
                self->step();
                sleep_us(2000u);
            }
            self->m_state->worker_running.store(false, MemoryOrder::Release);
        },
        "net-worker",
        m_state->alloc
    );
    if (tr.is_err()) {
        m_state->worker_running.store(false, MemoryOrder::Release);
        return tr.error();
    }
    m_state->worker_thread = keel::move(tr.value());
    return Error::ok();
}

void NetStack::stop_worker() noexcept {
    if (!m_state) return;
    if (m_state->worker_thread.joinable()) {
        m_state->worker_stop.store(true, MemoryOrder::Release);
        m_state->event_cv.notify_all();
        m_state->worker_thread.join();
    }
    m_state->worker_running.store(false, MemoryOrder::Release);
    m_state->worker_stop.store(false, MemoryOrder::Release);
}

void NetStack::step() noexcept {
    if (!m_state || !m_state->dev) return;
    detail::NetStackState& s = *m_state;
    detail::TxFrameBatch tx(s);

    // Serialize RX poll + protocol processing across SMP cores for strict FIFO ordering and 0 heap allocations.
    {
        LockGuard<Mutex> rxlk(s.rx_poll_mu);
        s.rx_scratch_count = 0u;
        keel::discard(s.dev->poll_rx([&](ByteRef frame) {
            if (frame.size() >= 14u && frame.size() <= detail::kMaxEthFrameBytes &&
                s.rx_scratch_count < s.rx_scratch.size()) {
                detail::TxFrame& slot = s.rx_scratch[s.rx_scratch_count++];
                slot.length = frame.size();
                mem_copy(slot.bytes.data(), frame.data(), frame.size());
            }
        }));

        {
            LockGuard<Mutex> lk(s.mu);
            for (usize i = 0u; i < s.rx_scratch_count; ++i) {
                s.handle_eth_frame_locked(ByteRef(s.rx_scratch[i].bytes.data(), s.rx_scratch[i].length), tx);
            }
            s.rx_scratch_count = 0u;
            s.drain_loopback_locked(tx);
            s.run_timers_locked(detail::net_now_ms(), tx);
            s.drain_loopback_locked(tx);
        }
    }

    // Transmit all staged Ethernet frames strictly outside s.mu and rx_poll_mu.
    s.flush_tx();
}

void NetStack::configure_static(const NetInterfaceConfig& cfg) noexcept {
    if (!m_state) return;
    detail::TxFrameBatch tx(*m_state);
    {
        LockGuard<Mutex> lk(m_state->mu);
        if (m_state->cfg.local_ip != cfg.local_ip ||
            m_state->cfg.netmask != cfg.netmask ||
            m_state->cfg.gateway != cfg.gateway) {
            m_state->clear_arp_locked();
        }
        m_state->cfg = cfg;
        if (!cfg.local_ip.is_unspecified()) {
            const MacAddr zero{u8{0}, u8{0}, u8{0}, u8{0}, u8{0}, u8{0}};
            m_state->emit_arp_frame_locked(1u, zero, cfg.local_ip, cfg.local_ip, tx);
        }
        m_state->event_cv.notify_all();
    }
    tx.flush_to(*m_state->dev);
}

NetInterfaceConfig NetStack::config() const noexcept {
    if (!m_state) return NetInterfaceConfig{};
    LockGuard<Mutex> lk(m_state->mu);
    return m_state->cfg;
}

void NetStack::set_dns_server(NetIpv4 dns) noexcept {
    if (!m_state) return;
    LockGuard<Mutex> lk(m_state->mu);
    m_state->cfg.dns_server = dns;
}

Error NetStack::ping(NetIpv4 dst, u16 seq, u64 timeout_ms, u64& out_rtt_us) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;

    usize waiter_idx = detail::kPingWaiterSize;
    u16 ping_id = 0u;
    detail::TxFrameBatch tx(s);
    {
        LockGuard<Mutex> lk(s.mu);
        for (usize i = 0u; i < s.ping_waiters.size(); ++i) {
            if (!s.ping_waiters[i].active) {
                waiter_idx = i;
                break;
            }
        }
        if (waiter_idx == detail::kPingWaiterSize) {
            return Error{ErrorCode::WouldBlock, 0};
        }
        ping_id = s.ping_id_seq++;
        if (s.ping_id_seq == 0u) s.ping_id_seq = 1u;
        s.ping_waiters[waiter_idx] = detail::PingWaiter{true, false, ping_id, seq, detail::net_now_ns(), 0u};

        u8 icmp[16]{};
        icmp[0] = 8u; // Echo Request
        icmp[1] = 0u;
        detail::w_be16(icmp + 4u, ping_id);
        detail::w_be16(icmp + 6u, seq);
        const char tag[8] = {'K', 'E', 'E', 'L', 'P', 'I', 'N', 'G'};
        mem_copy(icmp + 8u, tag, 8u);
        detail::w_be16(icmp + 2u, detail::checksum_finish(detail::checksum_add(0u, icmp, sizeof(icmp))));

        const NetIpv4 src = s.pick_source_ip_locked(dst);
        s.send_ipv4_locked(src, dst, detail::kIpProtoIcmp, ByteRef(icmp, sizeof(icmp)), tx);
    }
    tx.flush_to(*s.dev);

    const u64 deadline_ms = detail::net_now_ms() + timeout_ms;
    for (;;) {
        step();
        UniqueLock<Mutex> lk(s.mu);
        if (s.ping_waiters[waiter_idx].replied) {
            out_rtt_us = s.ping_waiters[waiter_idx].rtt_us;
            s.ping_waiters[waiter_idx] = detail::PingWaiter{};
            return Error::ok();
        }
        const u64 now = detail::net_now_ms();
        if (now >= deadline_ms) {
            s.ping_waiters[waiter_idx] = detail::PingWaiter{};
            return Error{ErrorCode::TimedOut, 0};
        }
        const u64 rem = deadline_ms - now;
        const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
        keel::discard(s.event_cv.wait_for_ms(lk, slice));
    }
}

} // namespace keel::bare
