#include "net_stack_internal.h"

namespace keel::bare {

namespace detail {

namespace {

void ring_write(Array<u8>& buf, usize start_pos, ByteRef data) noexcept {
    const usize cap = buf.size();
    if (cap == 0u || data.empty()) return;
    usize pos = start_pos % cap;
    const usize first = ((cap - pos) < data.size()) ? (cap - pos) : data.size();
    mem_copy(buf.data() + pos, data.data(), first);
    if (first < data.size()) {
        mem_copy(buf.data(), data.data() + first, data.size() - first);
    }
}

void ring_read(const Array<u8>& buf, usize start_pos, MutByteRef dst) noexcept {
    const usize cap = buf.size();
    if (cap == 0u || dst.empty()) return;
    usize pos = start_pos % cap;
    const usize first = ((cap - pos) < dst.size()) ? (cap - pos) : dst.size();
    mem_copy(dst.data(), buf.data() + pos, first);
    if (first < dst.size()) {
        mem_copy(dst.data() + first, buf.data(), dst.size() - first);
    }
}

void insert_ooo_interval(StaticArray<TcpOooSeg, kMaxTcpOooSegs>& ooo, u32 seq, u32 len) noexcept {
    if (len == 0u) return;
    u32 start = seq;
    u32 end = seq + len;

    // Merge overlapping or adjacent intervals.
    bool merged = true;
    while (merged) {
        merged = false;
        for (usize i = 0u; i < ooo.size(); ++i) {
            if (!ooo[i].active) continue;
            const u32 s = ooo[i].seq;
            const u32 e = s + ooo[i].len;
            if (seq_le(s, end) && seq_ge(e, start)) {
                if (seq_lt(s, start)) start = s;
                if (seq_gt(e, end)) end = e;
                ooo[i].active = false;
                merged = true;
            }
        }
    }

    for (usize i = 0u; i < ooo.size(); ++i) {
        if (!ooo[i].active) {
            ooo[i] = TcpOooSeg{true, start, end - start};
            return;
        }
    }
}

[[nodiscard]] u32 tcp_next_tx_seq(const TcpConnSlot& c) noexcept {
    u32 seq = c.iss;
    if (c.syn_sent) ++seq;
    seq += c.snd_nxt_data;
    if (c.fin_sent) ++seq;
    return seq;
}

[[nodiscard]] u32 tcp_una_seq(const TcpConnSlot& c) noexcept {
    u32 seq = c.iss;
    if (c.syn_acked) ++seq;
    seq += c.snd_una_data;
    if (c.fin_acked) ++seq;
    return seq;
}

} // namespace

usize NetStackState::alloc_tcp_conn_locked() noexcept {
    for (usize i = 0u; i < tcp_conns.size(); ++i) {
        TcpConnSlot& c = tcp_conns[i];
        if (!c.active) {
            const u16 next_gen = as<u16>(((c.gen + 1u) & 0xFFu) ? ((c.gen + 1u) & 0xFFu) : 1u);
            Array<u8> keep_rx = keel::move(c.rx_buf);
            Array<u8> keep_tx = keel::move(c.tx_buf);
            c = TcpConnSlot{};
            c.rx_buf = keel::move(keep_rx);
            c.tx_buf = keel::move(keep_tx);
            if (c.rx_buf.empty()) {
                c.rx_buf = Array<u8>(alloc);
                c.rx_buf.resize(kTcpBufBytes, u8{0});
            }
            if (c.tx_buf.empty()) {
                c.tx_buf = Array<u8>(alloc);
                c.tx_buf.resize(kTcpBufBytes, u8{0});
            }
            c.active = true;
            c.gen = next_gen;
            c.iss = net_random_u32();
            if (c.iss == 0u) c.iss = 0x12345678u;
            c.rto_ms = 200u;
            return i;
        }
    }
    return tcp_conns.size();
}

void NetStackState::release_tcp_conn_locked(TcpConnSlot& c) noexcept {
    c.active = false;
    c.app_owned = false;
    c.closed_by_app = false;
    c.state = TcpState::Closed;
    c.rto_armed = false;
    c.persist_armed = false;
    c.orphan_deadline_ms = 0u;
    c.time_wait_deadline_ms = 0u;
    c.rx_len = 0u;
    c.tx_len = 0u;
    for (usize i = 0u; i < c.ooo.size(); ++i) {
        c.ooo[i].active = false;
    }
    event_cv.notify_all();
}

u32 NetStackState::tcp_rcv_wnd_locked(const TcpConnSlot& c) const noexcept {
    const usize cap = c.rx_buf.size();
    return (c.rx_len < cap) ? as<u32>(cap - c.rx_len) : 0u;
}

void NetStackState::tcp_send_raw_locked(NetEndpoint src,
                                        NetEndpoint dst,
                                        u32 seq,
                                        u32 ack,
                                        u8 flags,
                                        u16 wnd,
                                        bool with_mss,
                                        TxFrameBatch& tx) noexcept {
    u8 seg[24]{};
    const usize hdr_len = with_mss ? 24u : 20u;
    w_be16(seg + 0u, src.port);
    w_be16(seg + 2u, dst.port);
    w_be32(seg + 4u, seq);
    w_be32(seg + 8u, ack);
    seg[12] = as<u8>((hdr_len / 4u) << 4);
    seg[13] = flags;
    w_be16(seg + 14u, wnd);
    w_be16(seg + 16u, 0u);
    w_be16(seg + 18u, 0u);
    if (with_mss) {
        seg[20] = 2u; // MSS option kind
        seg[21] = 4u; // length
        w_be16(seg + 22u, as<u16>(kDefaultMss));
    }
    w_be16(seg + 16u, l4_ipv4_checksum(src.ip, dst.ip, kIpProtoTcp, seg, hdr_len));
    send_ipv4_locked(src.ip, dst.ip, kIpProtoTcp, ByteRef(seg, hdr_len), tx);
}

void NetStackState::tcp_send_seg_locked(TcpConnSlot& c,
                                        u32 seq,
                                        u8 flags,
                                        ByteRef payload,
                                        bool with_mss,
                                        TxFrameBatch& tx) noexcept {
    u8 seg[kMaxIpv4PacketBytes - 20u]{};
    const usize hdr_len = with_mss ? 24u : 20u;
    if (hdr_len + payload.size() > sizeof(seg)) return;

    w_be16(seg + 0u, c.local.port);
    w_be16(seg + 2u, c.remote.port);
    w_be32(seg + 4u, seq);
    w_be32(seg + 8u, c.rcv_nxt);
    seg[12] = as<u8>((hdr_len / 4u) << 4);
    seg[13] = flags;
    const u32 wnd = tcp_rcv_wnd_locked(c);
    w_be16(seg + 14u, as<u16>((wnd > 65535u) ? 65535u : wnd));
    w_be16(seg + 16u, 0u);
    w_be16(seg + 18u, 0u);
    if (with_mss) {
        seg[20] = 2u;
        seg[21] = 4u;
        w_be16(seg + 22u, as<u16>(kDefaultMss));
    }
    if (!payload.empty()) {
        mem_copy(seg + hdr_len, payload.data(), payload.size());
    }
    const usize seg_len = hdr_len + payload.size();
    w_be16(seg + 16u, l4_ipv4_checksum(c.local.ip, c.remote.ip, kIpProtoTcp, seg, seg_len));
    send_ipv4_locked(c.local.ip, c.remote.ip, kIpProtoTcp, ByteRef(seg, seg_len), tx);
}

void NetStackState::tcp_flush_tx_locked(TcpConnSlot& c, u64 now_ms, TxFrameBatch& tx) noexcept {
    if (c.state != TcpState::Established && c.state != TcpState::CloseWait &&
        c.state != TcpState::FinWait1 && c.state != TcpState::LastAck &&
        c.state != TcpState::Closing) {
        return;
    }

    const u32 inflight = c.snd_nxt_data - c.snd_una_data;
    u32 unsent = (as<u32>(c.tx_len) > inflight) ? (as<u32>(c.tx_len) - inflight) : 0u;
    const u32 avail_wnd = (c.peer_wnd > inflight) ? (c.peer_wnd - inflight) : 0u;
    u32 budget = (unsent < avail_wnd) ? unsent : avail_wnd;
    const u32 mss = (c.peer_mss >= 64u) ? as<u32>(c.peer_mss) : as<u32>(kDefaultMss);

    u8 chunk[kDefaultMss]{};
    while (budget > 0u && tx_count + 2u < tx_queue.size()) {
        const u32 take = (budget < mss) ? budget : mss;
        const usize buf_off = (c.tx_read_pos + as<usize>(c.snd_nxt_data - c.snd_una_data)) % c.tx_buf.size();
        ring_read(c.tx_buf, buf_off, MutByteRef(chunk, take));
        const u32 seq = c.iss + 1u + c.snd_nxt_data;
        const u8 flags = (take == budget) ? as<u8>(kTcpAck | kTcpPsh) : kTcpAck;
        tcp_send_seg_locked(c, seq, flags, ByteRef(chunk, take), false, tx);
        if (!c.rtt_measuring) {
            c.rtt_measuring = true;
            c.rtt_sample_ms = now_ms;
            c.rtt_sample_seq = seq + take;
            c.seg_retransmitted = false;
        }
        c.snd_nxt_data += take;
        budget -= take;
        if (!c.rto_armed) {
            c.rto_armed = true;
            c.rto_deadline_ms = now_ms + c.rto_ms;
        }
    }

    if (c.tx_len > 0u && (c.snd_nxt_data - c.snd_una_data) == 0u && c.peer_wnd == 0u &&
        (c.state == TcpState::Established || c.state == TcpState::CloseWait)) {
        if (!c.persist_armed) {
            c.persist_armed = true;
            c.persist_backoff_ms = (c.rto_ms >= 50u) ? c.rto_ms : 200u;
            c.persist_deadline_ms = now_ms + c.persist_backoff_ms;
        }
    }

    const u32 rem_unsent = (as<u32>(c.tx_len) > (c.snd_nxt_data - c.snd_una_data))
                               ? (as<u32>(c.tx_len) - (c.snd_nxt_data - c.snd_una_data))
                               : 0u;
    if (rem_unsent == 0u && c.fin_pending && !c.fin_sent) {
        const u32 fin_seq = c.iss + 1u + c.snd_nxt_data;
        tcp_send_seg_locked(c, fin_seq, as<u8>(kTcpFin | kTcpAck), ByteRef{}, false, tx);
        c.fin_sent = true;
        if (!c.rto_armed) {
            c.rto_armed = true;
            c.rto_deadline_ms = now_ms + c.rto_ms;
        }
    }
}

void NetStackState::tcp_retransmit_one_locked(TcpConnSlot& c, u64 now_ms, TxFrameBatch& tx) noexcept {
    c.seg_retransmitted = true;
    if (c.state == TcpState::SynSent) {
        tcp_send_seg_locked(c, c.iss, kTcpSyn, ByteRef{}, true, tx);
    } else if (c.state == TcpState::SynRcvd) {
        tcp_send_seg_locked(c, c.iss, as<u8>(kTcpSyn | kTcpAck), ByteRef{}, true, tx);
    } else if (c.tx_len > 0u) {
        const u32 mss = (c.peer_mss >= 64u) ? as<u32>(c.peer_mss) : as<u32>(kDefaultMss);
        const u32 inflight = c.snd_nxt_data - c.snd_una_data;
        u32 take = (inflight > 0u) ? inflight : as<u32>(c.tx_len);
        if (take > mss) take = mss;
        if (take > as<u32>(c.tx_len)) take = as<u32>(c.tx_len);
        u8 chunk[kDefaultMss]{};
        ring_read(c.tx_buf, c.tx_read_pos, MutByteRef(chunk, take));
        tcp_send_seg_locked(c, c.iss + 1u + c.snd_una_data, as<u8>(kTcpAck | kTcpPsh),
                            ByteRef(chunk, take), false, tx);
    } else if (c.fin_sent && !c.fin_acked) {
        tcp_send_seg_locked(c, c.iss + 1u + c.snd_nxt_data, as<u8>(kTcpFin | kTcpAck), ByteRef{}, false, tx);
    }
    c.rto_armed = true;
    c.rto_deadline_ms = now_ms + c.rto_ms;
}

void NetStackState::tcp_run_timers_locked(u64 now_ms, TxFrameBatch& tx) noexcept {
    for (usize i = 0u; i < tcp_conns.size(); ++i) {
        TcpConnSlot& c = tcp_conns[i];
        if (!c.active) continue;

        if (c.state == TcpState::TimeWait) {
            if (now_ms >= c.time_wait_deadline_ms) {
                release_tcp_conn_locked(c);
            }
            continue;
        }

        if (c.closed_by_app && c.orphan_deadline_ms != 0u && now_ms >= c.orphan_deadline_ms) {
            release_tcp_conn_locked(c);
            continue;
        }

        if (c.persist_armed && now_ms >= c.persist_deadline_ms) {
            if (c.tx_len == 0u || c.peer_wnd > 0u || (c.snd_nxt_data - c.snd_una_data) > 0u ||
                (c.state != TcpState::Established && c.state != TcpState::CloseWait)) {
                c.persist_armed = false;
            } else {
                const u8 zwp = 0u;
                tcp_send_seg_locked(c, tcp_una_seq(c) - 1u, kTcpAck, ByteRef(&zwp, 1u), false, tx);
                c.persist_backoff_ms = (c.persist_backoff_ms < 2000u) ? (c.persist_backoff_ms * 2u) : 2000u;
                c.persist_deadline_ms = now_ms + c.persist_backoff_ms;
            }
        }

        if (c.rto_armed && now_ms >= c.rto_deadline_ms) {
            if (c.rtx_count >= 8u) {
                c.reset_error = true;
                c.state = TcpState::Closed;
                c.rto_armed = false;
                if (!c.app_owned || c.closed_by_app) {
                    release_tcp_conn_locked(c);
                } else {
                    event_cv.notify_all();
                }
                continue;
            }
            ++c.rtx_count;
            c.rto_ms = (c.rto_ms < 2000u) ? (c.rto_ms * 2u) : 4000u;
            tcp_retransmit_one_locked(c, now_ms, tx);
        }
    }
}

void NetStackState::handle_tcp_locked(NetIpv4 src, NetIpv4 dst, ByteRef seg, TxFrameBatch& tx) noexcept {
    if (seg.size() < 20u) return;
    const usize thl = as<usize>(seg[12] >> 4) * 4u;
    if (thl < 20u || thl > seg.size()) return;
    if (l4_ipv4_checksum(src, dst, kIpProtoTcp, seg.data(), seg.size()) != 0u) return;

    const u16 src_port = r_be16(seg.data() + 0u);
    const u16 dst_port = r_be16(seg.data() + 2u);
    const u32 seg_seq = r_be32(seg.data() + 4u);
    const u32 seg_ack = r_be32(seg.data() + 8u);
    const u8 flags = seg[13];
    const u32 seg_wnd = as<u32>(r_be16(seg.data() + 14u));
    const ByteRef payload(seg.data() + thl, seg.size() - thl);

    u16 seg_mss = as<u16>(kDefaultMss);
    if (thl > 20u) {
        usize opt = 20u;
        while (opt < thl) {
            const u8 kind = seg[opt];
            if (kind == 0u) break;
            if (kind == 1u) { ++opt; continue; }
            if (opt + 1u >= thl) break;
            const usize olen = as<usize>(seg[opt + 1u]);
            if (olen < 2u || opt + olen > thl) break;
            if (kind == 2u && olen == 4u) {
                const u16 m = r_be16(seg.data() + opt + 2u);
                if (m >= 64u && m <= as<u16>(kDefaultMss)) {
                    seg_mss = m;
                }
            }
            opt += olen;
        }
    }

    const u64 now_ms = net_now_ms();
    const NetEndpoint remote_ep{src, src_port};
    const NetEndpoint local_ep{dst, dst_port};

    // 1. Find existing matching TCP connection.
    usize ci = tcp_conns.size();
    for (usize i = 0u; i < tcp_conns.size(); ++i) {
        const TcpConnSlot& c = tcp_conns[i];
        if (!c.active) continue;
        if (c.local.port == dst_port && c.remote == remote_ep &&
            (c.local.ip == dst || c.local.ip.is_unspecified())) {
            ci = i;
            break;
        }
    }

    // 2. If no connection matches, check listening sockets for SYN.
    if (ci == tcp_conns.size()) {
        if ((flags & kTcpRst) != 0u) return;
        if ((flags & kTcpSyn) != 0u && (flags & kTcpAck) == 0u) {
            for (usize li = 0u; li < tcp_listeners.size(); ++li) {
                const TcpListenerSlot& l = tcp_listeners[li];
                if (!l.active || l.bind_port != dst_port) continue;
                if (!l.bind_ip.is_unspecified() && l.bind_ip != dst) continue;
                if (l.accept_count >= l.backlog) {
                    tcp_send_raw_locked(local_ep, remote_ep, 0u, seg_seq + 1u,
                                        as<u8>(kTcpRst | kTcpAck), 0u, false, tx);
                    return;
                }
                const usize new_idx = alloc_tcp_conn_locked();
                if (new_idx == tcp_conns.size()) {
                    tcp_send_raw_locked(local_ep, remote_ep, 0u, seg_seq + 1u,
                                        as<u8>(kTcpRst | kTcpAck), 0u, false, tx);
                    return;
                }
                TcpConnSlot& nc = tcp_conns[new_idx];
                nc.listener_idx = as<u32>(li);
                nc.state = TcpState::SynRcvd;
                nc.local = local_ep;
                nc.remote = remote_ep;
                nc.irs = seg_seq;
                nc.rcv_nxt = seg_seq + 1u;
                nc.peer_wnd = seg_wnd;
                nc.peer_mss = seg_mss;
                nc.syn_sent = true;
                nc.rto_armed = true;
                nc.rto_deadline_ms = now_ms + nc.rto_ms;
                tcp_send_seg_locked(nc, nc.iss, as<u8>(kTcpSyn | kTcpAck), ByteRef{}, true, tx);
                return;
            }
        }
        // Unmatched non-RST segment -> reply RST.
        if ((flags & kTcpAck) != 0u) {
            tcp_send_raw_locked(local_ep, remote_ep, seg_ack, 0u, kTcpRst, 0u, false, tx);
        } else {
            const u32 r_ack = seg_seq + as<u32>(payload.size()) + (((flags & kTcpSyn) != 0u) ? 1u : 0u) +
                              (((flags & kTcpFin) != 0u) ? 1u : 0u);
            tcp_send_raw_locked(local_ep, remote_ep, 0u, r_ack, as<u8>(kTcpRst | kTcpAck), 0u, false, tx);
        }
        return;
    }

    TcpConnSlot& c = tcp_conns[ci];

    // 3. Handle RST.
    if ((flags & kTcpRst) != 0u) {
        c.reset_error = true;
        c.state = TcpState::Closed;
        c.rto_armed = false;
        if (!c.app_owned || c.closed_by_app) {
            release_tcp_conn_locked(c);
        } else {
            event_cv.notify_all();
        }
        return;
    }

    // 4. SynSent (active open).
    if (c.state == TcpState::SynSent) {
        if ((flags & kTcpSyn) != 0u && (flags & kTcpAck) != 0u && seg_ack == c.iss + 1u) {
            c.syn_acked = true;
            c.irs = seg_seq;
            c.rcv_nxt = seg_seq + 1u;
            c.peer_wnd = seg_wnd;
            c.peer_mss = seg_mss;
            c.state = TcpState::Established;
            c.rto_armed = false;
            c.rtx_count = 0u;
            c.rto_ms = 200u;
            tcp_send_seg_locked(c, c.iss + 1u, kTcpAck, ByteRef{}, false, tx);
            event_cv.notify_all();
        }
        return;
    }

    // 5. Process ACK advancement.
    if ((flags & kTcpAck) != 0u) {
        const u32 una_seq = tcp_una_seq(c);
        const u32 nxt_seq = tcp_next_tx_seq(c);

        if (c.state == TcpState::SynRcvd) {
            if (seg_ack == c.iss + 1u) {
                c.syn_acked = true;
                c.peer_wnd = seg_wnd;
                c.state = TcpState::Established;
                c.rto_armed = false;
                c.rtx_count = 0u;
                c.rto_ms = 200u;
                if (c.listener_idx < tcp_listeners.size()) {
                    TcpListenerSlot& l = tcp_listeners[c.listener_idx];
                    if (l.active && l.accept_count < l.backlog) {
                        const u64 h = make_handle(HandleKind::TcpConn, c.gen, as<u32>(ci));
                        l.accept_queue[l.accept_tail] = h;
                        l.accept_tail = (l.accept_tail + 1u) % kMaxTcpBacklog;
                        ++l.accept_count;
                        event_cv.notify_all();
                    } else {
                        tcp_send_seg_locked(c, tcp_next_tx_seq(c), kTcpRst, ByteRef{}, false, tx);
                        release_tcp_conn_locked(c);
                        return;
                    }
                }
            } else {
                return;
            }
        } else {
            c.peer_wnd = seg_wnd;
            if (c.peer_wnd > 0u) {
                c.persist_armed = false;
            }
            if (seq_gt(seg_ack, una_seq) && seq_le(seg_ack, nxt_seq)) {
                u32 adv = seg_ack - una_seq;
                if (c.tx_len > 0u) {
                    const u32 data_adv = (adv < as<u32>(c.tx_len)) ? adv : as<u32>(c.tx_len);
                    c.tx_read_pos = (c.tx_read_pos + as<usize>(data_adv)) % c.tx_buf.size();
                    c.tx_len -= as<usize>(data_adv);
                    c.snd_una_data += data_adv;
                    adv -= data_adv;
                }
                if (adv > 0u && c.fin_sent && !c.fin_acked) {
                    c.fin_acked = true;
                    if (c.state == TcpState::FinWait1) {
                        c.state = TcpState::FinWait2;
                    } else if (c.state == TcpState::Closing) {
                        c.state = TcpState::TimeWait;
                        c.time_wait_deadline_ms = now_ms + as<u64>(cfg.time_wait_ms);
                    } else if (c.state == TcpState::LastAck) {
                        c.state = TcpState::Closed;
                        release_tcp_conn_locked(c);
                        return;
                    }
                }
                // RTT sample update (Jacobson/Karels).
                if (c.rtt_measuring && seq_ge(seg_ack, c.rtt_sample_seq)) {
                    if (!c.seg_retransmitted) {
                        const u32 sample = as<u32>(now_ms - c.rtt_sample_ms);
                        if (c.srtt_ms == 0u) {
                            c.srtt_ms = (sample == 0u) ? 1u : sample;
                            c.rttvar_ms = (sample / 2u) + 1u;
                        } else {
                            const i32 err = as<i32>(sample) - as<i32>(c.srtt_ms);
                            const u32 abs_err = as<u32>((err < 0) ? -err : err);
                            c.rttvar_ms = (3u * c.rttvar_ms + abs_err) / 4u;
                            c.srtt_ms = (7u * c.srtt_ms + sample) / 8u;
                        }
                        u64 rto = as<u64>(c.srtt_ms) + as<u64>(c.rttvar_ms) * 4ULL;
                        if (rto < 50u) rto = 50u;
                        if (rto > 2000u) rto = 2000u;
                        c.rto_ms = rto;
                    }
                    c.rtt_measuring = false;
                }
                c.dup_ack_count = 0u;
                c.last_ack_seen = seg_ack;
                c.rtx_count = 0u;
                if (tcp_una_seq(c) == tcp_next_tx_seq(c)) {
                    c.rto_armed = false;
                } else {
                    c.rto_armed = true;
                    c.rto_deadline_ms = now_ms + c.rto_ms;
                }
                event_cv.notify_all();
            } else if (seg_ack == una_seq && payload.empty() && (flags & (kTcpSyn | kTcpFin)) == 0u &&
                       tcp_una_seq(c) != tcp_next_tx_seq(c)) {
                ++c.dup_ack_count;
                if (c.dup_ack_count == 3u) {
                    tcp_retransmit_one_locked(c, now_ms, tx);
                }
            }
        }
    }

    // 6. Process incoming payload and FIN within receive window.
    bool send_ack = false;
    const u32 rcv_wnd = tcp_rcv_wnd_locked(c);
    const u32 win_end = c.rcv_nxt + rcv_wnd;

    if (!payload.empty()) {
        if (seq_gt(seg_seq, c.rcv_nxt)) {
            // Out-of-order segment: buffer directly in rx_buf if inside window.
            if (seq_lt(seg_seq, win_end)) {
                const u32 rel_off = seg_seq - c.rcv_nxt;
                const u32 avail = rcv_wnd - rel_off;
                const u32 keep_len = (as<u32>(payload.size()) < avail) ? as<u32>(payload.size()) : avail;
                if (keep_len > 0u) {
                    ring_write(c.rx_buf, (c.rx_write_pos + as<usize>(rel_off)) % c.rx_buf.size(),
                               ByteRef(payload.data(), keep_len));
                    insert_ooo_interval(c.ooo, seg_seq, keep_len);
                    if ((flags & kTcpFin) != 0u && keep_len == as<u32>(payload.size())) {
                        c.fin_seq_valid = true;
                        c.fin_seq = seg_seq + keep_len;
                    }
                }
            }
            send_ack = true; // Duplicate ACK triggers Fast Retransmit on sender.
        } else {
            // Overlaps or starts at rcv_nxt.
            const u32 skip = c.rcv_nxt - seg_seq;
            if (skip < as<u32>(payload.size())) {
                const u32 new_len = as<u32>(payload.size()) - skip;
                const u32 take = (new_len < rcv_wnd) ? new_len : rcv_wnd;
                if (take > 0u) {
                    ring_write(c.rx_buf, c.rx_write_pos, ByteRef(payload.data() + skip, take));
                    c.rx_write_pos = (c.rx_write_pos + as<usize>(take)) % c.rx_buf.size();
                    c.rx_len += as<usize>(take);
                    c.rcv_nxt += take;
                    send_ack = true;

                    // Drain contiguous out-of-order intervals now touching rcv_nxt.
                    bool advanced = true;
                    while (advanced) {
                        advanced = false;
                        for (usize oi = 0u; oi < c.ooo.size(); ++oi) {
                            if (!c.ooo[oi].active) continue;
                            const u32 s = c.ooo[oi].seq;
                            const u32 e = s + c.ooo[oi].len;
                            if (seq_le(s, c.rcv_nxt)) {
                                if (seq_gt(e, c.rcv_nxt)) {
                                    const u32 gain = e - c.rcv_nxt;
                                    c.rx_write_pos = (c.rx_write_pos + as<usize>(gain)) % c.rx_buf.size();
                                    c.rx_len += as<usize>(gain);
                                    c.rcv_nxt += gain;
                                }
                                c.ooo[oi].active = false;
                                advanced = true;
                            }
                        }
                    }
                    event_cv.notify_all();
                } else {
                    send_ack = true; // Reply to zero-window probe with current advertised window.
                }
                if ((flags & kTcpFin) != 0u && take == new_len) {
                    c.fin_seq_valid = true;
                    c.fin_seq = seg_seq + as<u32>(payload.size());
                }
            } else {
                send_ack = true; // Pure duplicate packet
            }
        }
    } else if ((flags & kTcpFin) != 0u) {
        if (seg_seq == c.rcv_nxt) {
            c.fin_seq_valid = true;
            c.fin_seq = seg_seq;
        } else if (seq_gt(seg_seq, c.rcv_nxt) && seq_lt(seg_seq, win_end)) {
            c.fin_seq_valid = true;
            c.fin_seq = seg_seq;
            send_ack = true;
        }
    }

    if (c.fin_seq_valid && c.rcv_nxt == c.fin_seq && !c.peer_fin_received) {
        c.peer_fin_received = true;
        ++c.rcv_nxt;
        send_ack = true;
        if (c.state == TcpState::Established) {
            c.state = TcpState::CloseWait;
        } else if (c.state == TcpState::FinWait1) {
            c.state = c.fin_acked ? TcpState::TimeWait : TcpState::Closing;
            if (c.state == TcpState::TimeWait) {
                c.time_wait_deadline_ms = now_ms + as<u64>(cfg.time_wait_ms);
            }
        } else if (c.state == TcpState::FinWait2) {
            c.state = TcpState::TimeWait;
            c.time_wait_deadline_ms = now_ms + as<u64>(cfg.time_wait_ms);
        }
        event_cv.notify_all();
    }

    // Attempt to push any queued TX bytes before emitting standalone ACK.
    const u32 old_nxt = c.snd_nxt_data;
    const bool old_fin_sent = c.fin_sent;
    tcp_flush_tx_locked(c, now_ms, tx);
    if (send_ack && c.snd_nxt_data == old_nxt && c.fin_sent == old_fin_sent) {
        tcp_send_seg_locked(c, tcp_next_tx_seq(c), kTcpAck, ByteRef{}, false, tx);
    }

    if (c.closed_by_app && c.state == TcpState::TimeWait) {
        // Let timer expire cleanly.
    }
}

NetPollEvents NetStackState::tcp_conn_events_locked(const TcpConnSlot& c) const noexcept {
    NetPollEvents ev = NetPollEvents::None;
    if (c.reset_error) {
        ev |= NetPollEvents::Error | NetPollEvents::Hangup | NetPollEvents::Readable;
        return ev;
    }
    if (c.rx_len > 0u || c.peer_fin_received || c.read_shutdown) {
        ev |= NetPollEvents::Readable;
    }
    if (c.peer_fin_received) {
        ev |= NetPollEvents::Hangup;
    }
    if (c.state == TcpState::Established || c.state == TcpState::CloseWait) {
        if (c.tx_len < c.tx_buf.size()) {
            ev |= NetPollEvents::Writable;
        }
    }
    return ev;
}

NetPollEvents NetStackState::tcp_listener_events_locked(const TcpListenerSlot& l) const noexcept {
    return (l.accept_count > 0u) ? NetPollEvents::Readable : NetPollEvents::None;
}

} // namespace detail

// ============================================================================
// TCP Public API
// ============================================================================

Result<u64> NetStack::tcp_listen(NetIpv4 bind_ip, u16 bind_port, u32 backlog) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;
    LockGuard<Mutex> lk(s.mu);

    const u16 port = (bind_port == 0u) ? s.alloc_ephemeral_port_locked() : bind_port;
    for (usize i = 0u; i < s.tcp_listeners.size(); ++i) {
        if (s.tcp_listeners[i].active && s.tcp_listeners[i].bind_port == port &&
            (s.tcp_listeners[i].bind_ip == bind_ip || s.tcp_listeners[i].bind_ip.is_unspecified() ||
             bind_ip.is_unspecified())) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
    }

    for (usize i = 0u; i < s.tcp_listeners.size(); ++i) {
        detail::TcpListenerSlot& l = s.tcp_listeners[i];
        if (!l.active) {
            l.active = true;
            l.gen = as<u16>(((l.gen + 1u) & 0xFFu) ? ((l.gen + 1u) & 0xFFu) : 1u);
            l.bind_ip = bind_ip;
            l.bind_port = port;
            l.backlog = (backlog == 0u || backlog > as<u32>(detail::kMaxTcpBacklog))
                            ? as<u32>(detail::kMaxTcpBacklog)
                            : backlog;
            l.accept_head = 0u;
            l.accept_tail = 0u;
            l.accept_count = 0u;
            return detail::make_handle(detail::HandleKind::TcpListener, l.gen, as<u32>(i));
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Result<u64> NetStack::tcp_accept(u64 listener_handle,
                                 u64 timeout_ms,
                                 u64 wake_read_handle,
                                 const Atomic<bool>* cancel_flag) noexcept {
    if (!m_state || detail::handle_kind(listener_handle) != detail::HandleKind::TcpListener) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    detail::NetStackState& s = *m_state;
    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (detail::net_now_ms() + timeout_ms);

    for (;;) {
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            return Error{ErrorCode::Cancelled, 0};
        }
        step();
        UniqueLock<Mutex> lk(s.mu);
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            return Error{ErrorCode::Cancelled, 0};
        }
        if (wake_read_handle != kInvalidNetHandle &&
            detail::handle_kind(wake_read_handle) == detail::HandleKind::WakeRead) {
            const usize widx = detail::handle_index(wake_read_handle);
            if (widx < s.wake_pipes.size() && s.wake_pipes[widx].active &&
                s.wake_pipes[widx].gen == detail::handle_gen(wake_read_handle) &&
                s.wake_pipes[widx].signaled) {
                return Error{ErrorCode::Cancelled, 0};
            }
        }
        const usize li = detail::handle_index(listener_handle);
        if (li >= s.tcp_listeners.size()) return Error{ErrorCode::InvalidArgument, 0};
        detail::TcpListenerSlot& l = s.tcp_listeners[li];
        if (!l.active || l.gen != detail::handle_gen(listener_handle)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        if (l.accept_count > 0u) {
            const u64 conn_h = l.accept_queue[l.accept_head];
            l.accept_head = (l.accept_head + 1u) % detail::kMaxTcpBacklog;
            --l.accept_count;
            const usize ci = detail::handle_index(conn_h);
            if (ci < s.tcp_conns.size() && s.tcp_conns[ci].active &&
                s.tcp_conns[ci].gen == detail::handle_gen(conn_h)) {
                s.tcp_conns[ci].app_owned = true;
                s.tcp_conns[ci].listener_idx = 0xFFFFFFFFu;
                return conn_h;
            }
            continue;
        }
        if (timeout_ms == 0u) return Error{ErrorCode::WouldBlock, 0};
        const u64 now = detail::net_now_ms();
        if (!infinite && now >= deadline_ms) return Error{ErrorCode::TimedOut, 0};
        const u64 rem = infinite ? 5u : (deadline_ms - now);
        const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
        keel::discard(s.event_cv.wait_for_ms(lk, slice));
    }
}

Result<u64> NetStack::tcp_connect(NetEndpoint remote,
                                  NetIpv4 local_ip,
                                  u16 local_port,
                                  u64 timeout_ms,
                                  const Atomic<bool>* cancel_flag,
                                  bool nodelay) noexcept {
    if (!m_state || remote.port == 0u) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;
    u64 conn_h = kInvalidNetHandle;
    usize ci = 0u;
    detail::TxFrameBatch tx(s);
    {
        LockGuard<Mutex> lk(s.mu);
        ci = s.alloc_tcp_conn_locked();
        if (ci == s.tcp_conns.size()) return Error{ErrorCode::OutOfRange, 0};
        detail::TcpConnSlot& c = s.tcp_conns[ci];
        c.app_owned = true;
        c.nodelay = nodelay;
        c.local.ip = local_ip.is_unspecified() ? s.pick_source_ip_locked(remote.ip) : local_ip;
        c.local.port = (local_port == 0u) ? s.alloc_ephemeral_port_locked() : local_port;
        c.remote = remote;
        c.state = detail::TcpState::SynSent;
        c.syn_sent = true;
        c.rto_armed = true;
        c.rto_deadline_ms = detail::net_now_ms() + c.rto_ms;
        s.tcp_send_seg_locked(c, c.iss, detail::kTcpSyn, ByteRef{}, true, tx);
        conn_h = detail::make_handle(detail::HandleKind::TcpConn, c.gen, as<u32>(ci));
    }
    tx.flush_to(*s.dev);

    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (detail::net_now_ms() + timeout_ms);
    for (;;) {
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            keel::discard(tcp_close(conn_h));
            return Error{ErrorCode::Cancelled, 0};
        }
        step();
        UniqueLock<Mutex> lk(s.mu);
        detail::TcpConnSlot& c = s.tcp_conns[ci];
        if (!c.active || c.gen != detail::handle_gen(conn_h)) {
            return Error{ErrorCode::IoError, 0};
        }
        if (c.reset_error) {
            s.release_tcp_conn_locked(c);
            return Error{ErrorCode::IoError, 0};
        }
        if (c.state == detail::TcpState::Established || c.state == detail::TcpState::CloseWait) {
            return conn_h;
        }
        const u64 now = detail::net_now_ms();
        if (!infinite && now >= deadline_ms) {
            s.release_tcp_conn_locked(c);
            return Error{ErrorCode::TimedOut, 0};
        }
        const u64 rem = infinite ? 5u : (deadline_ms - now);
        const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
        keel::discard(s.event_cv.wait_for_ms(lk, slice));
    }
}

Result<usize> NetStack::tcp_read(u64 handle,
                                 MutByteRef dst,
                                 u64 timeout_ms,
                                 const Atomic<bool>* cancel_flag) noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::TcpConn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (dst.empty()) return usize{0};

    detail::NetStackState& s = *m_state;
    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (detail::net_now_ms() + timeout_ms);

    for (;;) {
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            return Error{ErrorCode::Cancelled, 0};
        }
        step();
        detail::TxFrameBatch tx(s);
        bool send_win_ack = false;
        usize copied = 0u;
        bool got_result = false;
        Result<usize> result = usize{0};
        {
            UniqueLock<Mutex> lk(s.mu);
            const usize ci = detail::handle_index(handle);
            if (ci >= s.tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
            detail::TcpConnSlot& c = s.tcp_conns[ci];
            if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
            if (c.read_shutdown) return usize{0};

            if (c.rx_len > 0u) {
                const u32 old_wnd = s.tcp_rcv_wnd_locked(c);
                copied = (c.rx_len < dst.size()) ? c.rx_len : dst.size();
                detail::ring_read(c.rx_buf, c.rx_read_pos, MutByteRef(dst.data(), copied));
                c.rx_read_pos = (c.rx_read_pos + copied) % c.rx_buf.size();
                c.rx_len -= copied;
                const u32 new_wnd = s.tcp_rcv_wnd_locked(c);
                const u32 half_buf = as<u32>(c.rx_buf.size() / 2u);
                const bool wnd_reopened = (old_wnd == 0u && new_wnd > 0u) ||
                                          (old_wnd < as<u32>(detail::kDefaultMss) && new_wnd >= as<u32>(detail::kDefaultMss)) ||
                                          (old_wnd < half_buf && new_wnd >= half_buf);
                if (wnd_reopened &&
                    (c.state == detail::TcpState::Established || c.state == detail::TcpState::FinWait1 ||
                     c.state == detail::TcpState::FinWait2)) {
                    s.tcp_send_seg_locked(c, detail::tcp_next_tx_seq(c), detail::kTcpAck, ByteRef{}, false, tx);
                    send_win_ack = true;
                }
                result = copied;
                got_result = true;
            } else if (c.peer_fin_received || c.state == detail::TcpState::TimeWait) {
                return usize{0};
            } else if (c.reset_error) {
                return Error{ErrorCode::IoError, 0};
            } else if (timeout_ms == 0u) {
                return Error{ErrorCode::WouldBlock, 0};
            } else {
                const u64 now = detail::net_now_ms();
                if (!infinite && now >= deadline_ms) {
                    return Error{ErrorCode::TimedOut, 0};
                }
                const u64 rem = infinite ? 5u : (deadline_ms - now);
                const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
                keel::discard(s.event_cv.wait_for_ms(lk, slice));
            }
        }
        if (send_win_ack) {
            tx.flush_to(*s.dev);
        }
        if (got_result) return result;
    }
}

Result<usize> NetStack::tcp_write(u64 handle,
                                  ByteRef src,
                                  u64 timeout_ms,
                                  const Atomic<bool>* cancel_flag) noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::TcpConn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (src.empty()) return usize{0};

    detail::NetStackState& s = *m_state;
    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (detail::net_now_ms() + timeout_ms);

    for (;;) {
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            return Error{ErrorCode::Cancelled, 0};
        }
        step();
        detail::TxFrameBatch tx(s);
        usize queued = 0u;
        {
            UniqueLock<Mutex> lk(s.mu);
            const usize ci = detail::handle_index(handle);
            if (ci >= s.tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
            detail::TcpConnSlot& c = s.tcp_conns[ci];
            if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
            if (c.reset_error) return Error{ErrorCode::IoError, 0};
            if (c.fin_pending || c.fin_sent ||
                (c.state != detail::TcpState::Established && c.state != detail::TcpState::CloseWait)) {
                return Error{ErrorCode::IoError, 0};
            }

            const usize avail = c.tx_buf.size() - c.tx_len;
            if (avail > 0u) {
                queued = (src.size() < avail) ? src.size() : avail;
                const usize wpos = (c.tx_read_pos + c.tx_len) % c.tx_buf.size();
                detail::ring_write(c.tx_buf, wpos, ByteRef(src.data(), queued));
                c.tx_len += queued;
                s.tcp_flush_tx_locked(c, detail::net_now_ms(), tx);
            } else if (timeout_ms == 0u) {
                return Error{ErrorCode::WouldBlock, 0};
            } else {
                const u64 now = detail::net_now_ms();
                if (!infinite && now >= deadline_ms) {
                    return Error{ErrorCode::TimedOut, 0};
                }
                const u64 rem = infinite ? 5u : (deadline_ms - now);
                const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
                keel::discard(s.event_cv.wait_for_ms(lk, slice));
                continue;
            }
        }
        tx.flush_to(*s.dev);
        return queued;
    }
}

Error NetStack::tcp_shutdown(u64 handle, NetShutdownMode mode) noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::TcpConn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    detail::NetStackState& s = *m_state;
    detail::TxFrameBatch tx(s);
    {
        LockGuard<Mutex> lk(s.mu);
        const usize ci = detail::handle_index(handle);
        if (ci >= s.tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
        detail::TcpConnSlot& c = s.tcp_conns[ci];
        if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};

        if (mode == NetShutdownMode::Read || mode == NetShutdownMode::Both) {
            c.read_shutdown = true;
            s.event_cv.notify_all();
        }
        if ((mode == NetShutdownMode::Write || mode == NetShutdownMode::Both) && !c.fin_pending) {
            c.fin_pending = true;
            if (c.state == detail::TcpState::Established) {
                c.state = detail::TcpState::FinWait1;
            } else if (c.state == detail::TcpState::CloseWait) {
                c.state = detail::TcpState::LastAck;
            }
            s.tcp_flush_tx_locked(c, detail::net_now_ms(), tx);
        }
    }
    tx.flush_to(*s.dev);
    return Error::ok();
}

Error NetStack::tcp_set_nodelay(u64 handle, bool enabled) noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::TcpConn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize ci = detail::handle_index(handle);
    if (ci >= m_state->tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
    detail::TcpConnSlot& c = m_state->tcp_conns[ci];
    if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
    c.nodelay = enabled;
    return Error::ok();
}

Result<NetEndpoint> NetStack::tcp_local_addr(u64 handle) const noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    LockGuard<Mutex> lk(m_state->mu);
    const detail::HandleKind kind = detail::handle_kind(handle);
    const usize idx = detail::handle_index(handle);
    if (kind == detail::HandleKind::TcpListener) {
        if (idx >= m_state->tcp_listeners.size()) return Error{ErrorCode::InvalidArgument, 0};
        const detail::TcpListenerSlot& l = m_state->tcp_listeners[idx];
        if (!l.active || l.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
        return NetEndpoint{l.bind_ip, l.bind_port};
    }
    if (kind == detail::HandleKind::TcpConn) {
        if (idx >= m_state->tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
        const detail::TcpConnSlot& c = m_state->tcp_conns[idx];
        if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
        return c.local;
    }
    return Error{ErrorCode::InvalidArgument, 0};
}

Result<NetEndpoint> NetStack::tcp_peer_addr(u64 handle) const noexcept {
    if (!m_state || detail::handle_kind(handle) != detail::HandleKind::TcpConn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(handle);
    if (idx >= m_state->tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
    const detail::TcpConnSlot& c = m_state->tcp_conns[idx];
    if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
    return c.remote;
}

Error NetStack::tcp_close(u64 handle) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;
    const detail::HandleKind kind = detail::handle_kind(handle);
    detail::TxFrameBatch tx(s);
    {
        LockGuard<Mutex> lk(s.mu);
        const usize idx = detail::handle_index(handle);
        if (kind == detail::HandleKind::TcpListener) {
            if (idx >= s.tcp_listeners.size()) return Error{ErrorCode::InvalidArgument, 0};
            detail::TcpListenerSlot& l = s.tcp_listeners[idx];
            if (!l.active || l.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
            while (l.accept_count > 0u) {
                const u64 ch = l.accept_queue[l.accept_head];
                l.accept_head = (l.accept_head + 1u) % detail::kMaxTcpBacklog;
                --l.accept_count;
                const usize ci = detail::handle_index(ch);
                if (ci < s.tcp_conns.size() && s.tcp_conns[ci].active &&
                    s.tcp_conns[ci].gen == detail::handle_gen(ch)) {
                    detail::TcpConnSlot& sc = s.tcp_conns[ci];
                    s.tcp_send_seg_locked(sc, detail::tcp_next_tx_seq(sc),
                                          as<u8>(detail::kTcpRst | detail::kTcpAck), ByteRef{}, false, tx);
                    s.release_tcp_conn_locked(sc);
                }
            }
            for (usize ci = 0u; ci < s.tcp_conns.size(); ++ci) {
                detail::TcpConnSlot& sc = s.tcp_conns[ci];
                if (sc.active && !sc.app_owned && sc.listener_idx == as<u32>(idx)) {
                    s.tcp_send_seg_locked(sc, detail::tcp_next_tx_seq(sc),
                                          as<u8>(detail::kTcpRst | detail::kTcpAck), ByteRef{}, false, tx);
                    s.release_tcp_conn_locked(sc);
                }
            }
            l.active = false;
            s.event_cv.notify_all();
        } else if (kind == detail::HandleKind::TcpConn) {
            if (idx >= s.tcp_conns.size()) return Error{ErrorCode::InvalidArgument, 0};
            detail::TcpConnSlot& c = s.tcp_conns[idx];
            if (!c.active || c.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
            const u64 now_ms = detail::net_now_ms();
            c.closed_by_app = true;
            c.read_shutdown = true;
            if (c.state == detail::TcpState::Closed || c.reset_error || c.state == detail::TcpState::SynSent) {
                s.release_tcp_conn_locked(c);
            } else if (c.state == detail::TcpState::SynRcvd || c.rx_len > 0u) {
                // RFC 9293 abortive close: unread RX data or half-open SynRcvd emits RST+ACK.
                s.tcp_send_seg_locked(c, detail::tcp_next_tx_seq(c),
                                      as<u8>(detail::kTcpRst | detail::kTcpAck), ByteRef{}, false, tx);
                s.release_tcp_conn_locked(c);
            } else if (c.state == detail::TcpState::Established) {
                c.fin_pending = true;
                c.state = detail::TcpState::FinWait1;
                c.orphan_deadline_ms = now_ms + detail::kTcpOrphanTimeoutMs;
                s.tcp_flush_tx_locked(c, now_ms, tx);
            } else if (c.state == detail::TcpState::CloseWait) {
                c.fin_pending = true;
                c.state = detail::TcpState::LastAck;
                c.orphan_deadline_ms = now_ms + detail::kTcpOrphanTimeoutMs;
                s.tcp_flush_tx_locked(c, now_ms, tx);
            } else if (c.state != detail::TcpState::TimeWait && c.orphan_deadline_ms == 0u) {
                c.orphan_deadline_ms = now_ms + detail::kTcpOrphanTimeoutMs;
            }
            s.event_cv.notify_all();
        } else {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    }
    tx.flush_to(*s.dev);
    return Error::ok();
}

// ============================================================================
// WakePipe & poll()
// ============================================================================

Error NetStack::wake_pipe_create(u64& out_read_handle, u64& out_write_handle) noexcept {
    out_read_handle = kInvalidNetHandle;
    out_write_handle = kInvalidNetHandle;
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    LockGuard<Mutex> lk(m_state->mu);
    for (usize i = 0u; i < m_state->wake_pipes.size(); ++i) {
        detail::WakePipeSlot& wp = m_state->wake_pipes[i];
        if (!wp.active) {
            wp.active = true;
            wp.gen = as<u16>(((wp.gen + 1u) & 0xFFu) ? ((wp.gen + 1u) & 0xFFu) : 1u);
            wp.signaled = false;
            out_read_handle = detail::make_handle(detail::HandleKind::WakeRead, wp.gen, as<u32>(i));
            out_write_handle = detail::make_handle(detail::HandleKind::WakeWrite, wp.gen, as<u32>(i));
            return Error::ok();
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error NetStack::wake_pipe_notify(u64 write_handle) noexcept {
    if (!m_state || detail::handle_kind(write_handle) != detail::HandleKind::WakeWrite) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(write_handle);
    if (idx >= m_state->wake_pipes.size()) return Error{ErrorCode::InvalidArgument, 0};
    detail::WakePipeSlot& wp = m_state->wake_pipes[idx];
    if (!wp.active || wp.gen != detail::handle_gen(write_handle)) return Error{ErrorCode::InvalidArgument, 0};
    wp.signaled = true;
    m_state->event_cv.notify_all();
    return Error::ok();
}

void NetStack::wake_pipe_drain(u64 read_handle) noexcept {
    if (!m_state || detail::handle_kind(read_handle) != detail::HandleKind::WakeRead) return;
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(read_handle);
    if (idx >= m_state->wake_pipes.size()) return;
    detail::WakePipeSlot& wp = m_state->wake_pipes[idx];
    if (!wp.active || wp.gen != detail::handle_gen(read_handle)) return;
    wp.signaled = false;
}

Error NetStack::wake_pipe_close(u64 handle) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    const detail::HandleKind kind = detail::handle_kind(handle);
    if (kind != detail::HandleKind::WakeRead && kind != detail::HandleKind::WakeWrite) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_state->mu);
    const usize idx = detail::handle_index(handle);
    if (idx >= m_state->wake_pipes.size()) return Error{ErrorCode::InvalidArgument, 0};
    detail::WakePipeSlot& wp = m_state->wake_pipes[idx];
    if (!wp.active || wp.gen != detail::handle_gen(handle)) return Error{ErrorCode::InvalidArgument, 0};
    wp.active = false;
    wp.signaled = false;
    m_state->event_cv.notify_all();
    return Error::ok();
}

Result<u32> NetStack::poll(MutArrayRef<NetPollItem> items,
                           u64 timeout_ms,
                           const Atomic<bool>* cancel_flag) noexcept {
    if (!m_state) return Error{ErrorCode::InvalidArgument, 0};
    detail::NetStackState& s = *m_state;
    const bool infinite = (timeout_ms == kNetInfiniteTimeoutMs);
    const u64 deadline_ms = infinite ? Limits<u64>::kMax : (detail::net_now_ms() + timeout_ms);

    for (;;) {
        if (cancel_flag && cancel_flag->load(MemoryOrder::Acquire)) {
            return Error{ErrorCode::Cancelled, 0};
        }
        step();
        UniqueLock<Mutex> lk(s.mu);
        u32 ready = 0u;
        for (usize i = 0u; i < items.size(); ++i) {
            NetPollItem& it = items[i];
            it.revents = NetPollEvents::None;
            if (it.handle == kInvalidNetHandle) continue;

            const detail::HandleKind kind = detail::handle_kind(it.handle);
            const usize idx = detail::handle_index(it.handle);
            const u16 gen = detail::handle_gen(it.handle);
            NetPollEvents avail = NetPollEvents::None;

            if (kind == detail::HandleKind::WakeRead) {
                if (idx < s.wake_pipes.size() && s.wake_pipes[idx].active && s.wake_pipes[idx].gen == gen) {
                    if (s.wake_pipes[idx].signaled) avail |= NetPollEvents::Readable;
                } else {
                    avail |= NetPollEvents::Error;
                }
            } else if (kind == detail::HandleKind::Udp) {
                if (idx < s.udp_sockets.size() && s.udp_sockets[idx].active && s.udp_sockets[idx].gen == gen) {
                    avail = s.udp_events_locked(s.udp_sockets[idx]);
                } else {
                    avail |= NetPollEvents::Error;
                }
            } else if (kind == detail::HandleKind::TcpListener) {
                if (idx < s.tcp_listeners.size() && s.tcp_listeners[idx].active && s.tcp_listeners[idx].gen == gen) {
                    avail = s.tcp_listener_events_locked(s.tcp_listeners[idx]);
                } else {
                    avail |= NetPollEvents::Error;
                }
            } else if (kind == detail::HandleKind::TcpConn) {
                if (idx < s.tcp_conns.size() && s.tcp_conns[idx].active && s.tcp_conns[idx].gen == gen) {
                    avail = s.tcp_conn_events_locked(s.tcp_conns[idx]);
                } else {
                    avail |= NetPollEvents::Error;
                }
            } else {
                avail |= NetPollEvents::Error;
            }

            const NetPollEvents mask = it.requested | NetPollEvents::Error | NetPollEvents::Hangup;
            it.revents = avail & mask;
            if (it.revents != NetPollEvents::None) {
                ++ready;
            }
        }
        if (ready > 0u || timeout_ms == 0u) {
            return ready;
        }
        const u64 now = detail::net_now_ms();
        if (!infinite && now >= deadline_ms) {
            return u32{0u};
        }
        const u64 rem = infinite ? 5u : (deadline_ms - now);
        const u64 slice = (rem < 2u) ? rem : (s.worker_running.load(MemoryOrder::Acquire) ? 5u : 1u);
        keel::discard(s.event_cv.wait_for_ms(lk, slice));
    }
}

} // namespace keel::bare
