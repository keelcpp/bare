#pragma once

#include "keel/array.h"
#include "keel/bare/net_stack.h"
#include "keel/memory.h"
#include "keel/static_array.h"
#include "keel/sync.h"
#include "keel/thread.h"

namespace keel::bare::detail {

inline constexpr usize kMaxEthFrameBytes = 1536u;
inline constexpr usize kMaxIpv4PacketBytes = 1500u;
inline constexpr usize kDefaultMss = 1460u;

inline constexpr u16 kEtherTypeArp = 0x0806u;
inline constexpr u16 kEtherTypeIpv4 = 0x0800u;

inline constexpr u8 kIpProtoIcmp = 1u;
inline constexpr u8 kIpProtoTcp = 6u;
inline constexpr u8 kIpProtoUdp = 17u;

inline constexpr u8 kTcpFin = 0x01u;
inline constexpr u8 kTcpSyn = 0x02u;
inline constexpr u8 kTcpRst = 0x04u;
inline constexpr u8 kTcpPsh = 0x08u;
inline constexpr u8 kTcpAck = 0x10u;

inline constexpr usize kArpCacheSize = 16u;
inline constexpr usize kArpPendingSize = 8u;
inline constexpr usize kLoopbackQueueSize = 32u;
inline constexpr usize kPingWaiterSize = 8u;
inline constexpr usize kTxQueueSize = 64u;
inline constexpr usize kRxBatchSize = 32u;
inline constexpr u64 kArpCacheTtlMs = 120000ULL;
inline constexpr u64 kTcpOrphanTimeoutMs = 5000ULL;

inline constexpr usize kMaxUdpSockets = 16u;
inline constexpr usize kUdpRxQueueSize = 16u;
inline constexpr usize kMaxUdpPayload = 1472u;

inline constexpr usize kMaxTcpListeners = 16u;
inline constexpr usize kMaxTcpConns = 32u;
inline constexpr usize kTcpBufBytes = 32768u;
inline constexpr usize kMaxTcpOooSegs = 8u;
inline constexpr usize kMaxTcpBacklog = 16u;

inline constexpr usize kMaxWakePipes = 16u;

// Handle encoding (never equals kInvalidNetHandle):
//   bits [31:24] = HandleKind
//   bits [23:16] = generation (8-bit, incremented on reuse)
//   bits [15:0]  = slot index
enum class HandleKind : u8 {
    Udp = 1u,
    TcpListener = 2u,
    TcpConn = 3u,
    WakeRead = 4u,
    WakeWrite = 5u,
};

[[nodiscard]] constexpr u64 make_handle(HandleKind kind, u16 gen, u32 idx) noexcept {
    return (as<u64>(to_underlying(kind)) << 24) |
           (as<u64>(gen & 0xFFu) << 16) |
           as<u64>(idx & 0xFFFFu);
}

[[nodiscard]] constexpr HandleKind handle_kind(u64 h) noexcept {
    return from_underlying<HandleKind>(as<u8>((h >> 24) & 0xFFu));
}

[[nodiscard]] constexpr u16 handle_gen(u64 h) noexcept {
    return as<u16>((h >> 16) & 0xFFu);
}

[[nodiscard]] constexpr usize handle_index(u64 h) noexcept {
    return as<usize>(h & 0xFFFFu);
}

// Big-endian integer helpers.
[[nodiscard]] constexpr u16 r_be16(const u8* p) noexcept {
    return as<u16>((as<u16>(p[0]) << 8) | as<u16>(p[1]));
}

[[nodiscard]] constexpr u32 r_be32(const u8* p) noexcept {
    return (as<u32>(p[0]) << 24) |
           (as<u32>(p[1]) << 16) |
           (as<u32>(p[2]) << 8) |
           as<u32>(p[3]);
}

constexpr void w_be16(u8* p, u16 v) noexcept {
    p[0] = as<u8>((v >> 8) & 0xFFu);
    p[1] = as<u8>(v & 0xFFu);
}

constexpr void w_be32(u8* p, u32 v) noexcept {
    p[0] = as<u8>((v >> 24) & 0xFFu);
    p[1] = as<u8>((v >> 16) & 0xFFu);
    p[2] = as<u8>((v >> 8) & 0xFFu);
    p[3] = as<u8>(v & 0xFFu);
}

// Modular 32-bit TCP sequence comparisons.
[[nodiscard]] constexpr bool seq_lt(u32 a, u32 b) noexcept { return as<i32>(a - b) < 0; }
[[nodiscard]] constexpr bool seq_le(u32 a, u32 b) noexcept { return as<i32>(a - b) <= 0; }
[[nodiscard]] constexpr bool seq_gt(u32 a, u32 b) noexcept { return as<i32>(a - b) > 0; }
[[nodiscard]] constexpr bool seq_ge(u32 a, u32 b) noexcept { return as<i32>(a - b) >= 0; }

// RFC 1071 Internet checksum helpers.
[[nodiscard]] u32 checksum_add(u32 sum, const u8* data, usize len) noexcept;
[[nodiscard]] u16 checksum_finish(u32 sum) noexcept;
[[nodiscard]] u16 ipv4_header_checksum(const u8* hdr, usize hdr_len) noexcept;
[[nodiscard]] u16 l4_ipv4_checksum(NetIpv4 src, NetIpv4 dst, u8 proto, const u8* seg, usize seg_len) noexcept;

[[nodiscard]] u64 net_now_ns() noexcept;
[[nodiscard]] u64 net_now_ms() noexcept;
[[nodiscard]] u32 net_random_u32() noexcept;

struct TxFrame {
    usize length = 0u;
    StaticArray<u8, kMaxEthFrameBytes> bytes{};
};

struct NetStackState;

// Zero-allocation wrapper that stages outgoing Ethernet frames inside NetStackState's
// pre-allocated TX ring and flushes them strictly outside NetStackState::mu.
struct TxFrameBatch {
    NetStackState* state = nullptr;

    explicit TxFrameBatch(NetStackState& st) noexcept : state(&st) {}

    void push(ByteRef raw) noexcept;
    void flush() noexcept;
    void flush_to(NetDevice&) noexcept { flush(); }
};

struct ArpEntry {
    bool valid = false;
    NetIpv4 ip{};
    MacAddr mac{};
    u64 updated_ms = 0u;
};

struct ArpPendingSlot {
    bool active = false;
    NetIpv4 next_hop{};
    u64 created_ms = 0u;
    u64 last_tx_ms = 0u;
    u32 retries = 0u;
    usize ip_len = 0u;
    StaticArray<u8, kMaxIpv4PacketBytes> ip_pkt{};
};

struct LoopbackPacket {
    usize length = 0u;
    StaticArray<u8, kMaxIpv4PacketBytes> bytes{};
};

struct PingWaiter {
    bool active = false;
    bool replied = false;
    u16 id = 0u;
    u16 seq = 0u;
    u64 sent_ns = 0u;
    u64 rtt_us = 0u;
};

struct UdpDatagram {
    NetEndpoint src{};
    usize length = 0u;
    StaticArray<u8, kMaxUdpPayload> data{};
};

struct UdpSocketSlot {
    bool active = false;
    u16 gen = 1u;
    NetIpv4 local_ip{};
    u16 local_port = 0u;
    usize head = 0u;
    usize tail = 0u;
    usize count = 0u;
    Array<UdpDatagram> rx_queue{};
};

enum class TcpState : u8 {
    Closed = 0u,
    SynSent = 1u,
    SynRcvd = 2u,
    Established = 3u,
    FinWait1 = 4u,
    FinWait2 = 5u,
    Closing = 6u,
    CloseWait = 7u,
    LastAck = 8u,
    TimeWait = 9u,
};

struct TcpOooSeg {
    bool active = false;
    u32 seq = 0u;
    u32 len = 0u;
};

struct TcpListenerSlot {
    bool active = false;
    u16 gen = 1u;
    NetIpv4 bind_ip{};
    u16 bind_port = 0u;
    u32 backlog = kMaxTcpBacklog;
    usize accept_head = 0u;
    usize accept_tail = 0u;
    usize accept_count = 0u;
    StaticArray<u64, kMaxTcpBacklog> accept_queue{};
};

struct TcpConnSlot {
    bool active = false;
    bool app_owned = false; // false while sitting in listener accept_queue or SynRcvd
    bool closed_by_app = false;
    bool nodelay = true;
    u16 gen = 1u;
    u32 listener_idx = 0xFFFFFFFFu;
    TcpState state = TcpState::Closed;

    NetEndpoint local{};
    NetEndpoint remote{};

    // Sequence & flag state
    u32 iss = 0u;
    u32 irs = 0u;
    u32 snd_una_data = 0u; // first unacked data byte relative to iss+1
    u32 snd_nxt_data = 0u; // next data byte to send relative to iss+1
    u32 peer_wnd = 32768u;
    u16 peer_mss = as<u16>(kDefaultMss);

    bool syn_sent = false;
    bool syn_acked = false;
    bool fin_pending = false;
    bool fin_sent = false;
    bool fin_acked = false;
    bool peer_fin_received = false;
    bool fin_seq_valid = false;
    u32 fin_seq = 0u;
    bool read_shutdown = false;
    bool reset_error = false;

    u32 rcv_nxt = 0u; // next expected peer seq

    // Circular RX/TX buffers
    Array<u8> rx_buf{};
    usize rx_read_pos = 0u;
    usize rx_write_pos = 0u; // corresponds to rcv_nxt
    usize rx_len = 0u;
    StaticArray<TcpOooSeg, kMaxTcpOooSegs> ooo{};

    Array<u8> tx_buf{};
    usize tx_read_pos = 0u; // corresponds to snd_una_data
    usize tx_len = 0u;      // unacked + unsent data bytes

    // Timers & congestion/retransmission
    u64 rto_ms = 200u;
    u64 rto_deadline_ms = 0u;
    bool rto_armed = false;
    u32 rtx_count = 0u;
    u32 dup_ack_count = 0u;
    u32 last_ack_seen = 0u;
    bool seg_retransmitted = false;
    u64 rtt_sample_ms = 0u;
    u32 rtt_sample_seq = 0u;
    bool rtt_measuring = false;
    u32 srtt_ms = 0u;
    u32 rttvar_ms = 0u;
    bool persist_armed = false;
    u64 persist_deadline_ms = 0u;
    u64 persist_backoff_ms = 200u;
    u64 orphan_deadline_ms = 0u;
    u64 time_wait_deadline_ms = 0u;
};

struct WakePipeSlot {
    bool active = false;
    u16 gen = 1u;
    bool signaled = false;
};

struct NetStackState {
    Allocator* alloc = nullptr;
    NetDevice* dev = nullptr;
    MacAddr mac{};
    NetInterfaceConfig cfg{};

    // Lock hierarchy:
    //   - `mu` is ALWAYS a leaf lock.
    //   - `rx_poll_mu` serializes dev->poll_rx() + rx_scratch processing (acquires `mu` inside).
    //   - `tx_flush_mu` serializes popping from tx_queue + dev->send_frame() (acquires `mu` briefly per frame).
    //   - `rx_poll_mu` and `tx_flush_mu` are NEVER nested.
    mutable Mutex mu{};
    Mutex rx_poll_mu{};
    Mutex tx_flush_mu{};
    CondVar event_cv{};

    Atomic<bool> worker_stop{false};
    Atomic<bool> worker_running{false};
    Thread worker_thread{};

    u16 ip_id_seq = 1u;
    u16 next_ephemeral_port = 49152u;
    u16 ping_id_seq = 0x4B45u;

    StaticArray<ArpEntry, kArpCacheSize> arp_cache{};
    Array<ArpPendingSlot> arp_pending{};
    Array<LoopbackPacket> loopback_queue{};
    usize lo_head = 0u;
    usize lo_tail = 0u;
    usize lo_count = 0u;
    Array<TxFrame> rx_scratch{};
    usize rx_scratch_count = 0u;
    Array<TxFrame> tx_queue{};
    usize tx_head = 0u;
    usize tx_tail = 0u;
    usize tx_count = 0u;
    StaticArray<PingWaiter, kPingWaiterSize> ping_waiters{};

    Array<UdpSocketSlot> udp_sockets{};
    Array<TcpListenerSlot> tcp_listeners{};
    Array<TcpConnSlot> tcp_conns{};
    StaticArray<WakePipeSlot, kMaxWakePipes> wake_pipes{};

    explicit NetStackState(Allocator* a) noexcept
        : alloc(a),
          arp_pending(a),
          loopback_queue(a),
          rx_scratch(a),
          tx_queue(a),
          udp_sockets(a),
          tcp_listeners(a),
          tcp_conns(a) {
        arp_pending.resize(kArpPendingSize);
        loopback_queue.resize(kLoopbackQueueSize);
        rx_scratch.resize(kRxBatchSize);
        tx_queue.resize(kTxQueueSize);
        udp_sockets.resize(kMaxUdpSockets);
        tcp_listeners.resize(kMaxTcpListeners);
        tcp_conns.resize(kMaxTcpConns);
    }

    void enqueue_tx_locked(ByteRef raw) noexcept;
    void flush_tx() noexcept;
    void clear_arp_locked() noexcept;

    [[nodiscard]] u16 alloc_ephemeral_port_locked() noexcept;
    [[nodiscard]] NetIpv4 pick_source_ip_locked(NetIpv4 dst) const noexcept;
    [[nodiscard]] bool is_local_or_loopback_locked(NetIpv4 dst) const noexcept;
    [[nodiscard]] NetIpv4 resolve_next_hop_locked(NetIpv4 dst) const noexcept;

    void arp_learn_locked(NetIpv4 ip, const MacAddr& mac, u64 now_ms, TxFrameBatch& tx) noexcept;
    void emit_arp_frame_locked(u16 oper, const MacAddr& target_mac, NetIpv4 target_ip,
                               NetIpv4 sender_ip, TxFrameBatch& tx) noexcept;
    void send_ipv4_locked(NetIpv4 src, NetIpv4 dst, u8 proto, ByteRef payload, TxFrameBatch& tx) noexcept;

    void handle_eth_frame_locked(ByteRef frame, TxFrameBatch& tx) noexcept;
    void handle_arp_locked(ByteRef arp, TxFrameBatch& tx) noexcept;
    void handle_ipv4_locked(ByteRef pkt, TxFrameBatch& tx) noexcept;
    void handle_icmp_locked(NetIpv4 src, NetIpv4 dst, ByteRef icmp, TxFrameBatch& tx) noexcept;
    void handle_udp_locked(NetIpv4 src, NetIpv4 dst, ByteRef udp, TxFrameBatch& tx) noexcept;
    void handle_tcp_locked(NetIpv4 src, NetIpv4 dst, ByteRef seg, TxFrameBatch& tx) noexcept;

    void drain_loopback_locked(TxFrameBatch& tx) noexcept;
    void run_timers_locked(u64 now_ms, TxFrameBatch& tx) noexcept;

    // TCP helpers (implemented in tcp.cpp)
    [[nodiscard]] usize alloc_tcp_conn_locked() noexcept;
    void release_tcp_conn_locked(TcpConnSlot& c) noexcept;
    [[nodiscard]] u32 tcp_rcv_wnd_locked(const TcpConnSlot& c) const noexcept;
    void tcp_send_raw_locked(NetEndpoint src, NetEndpoint dst, u32 seq, u32 ack,
                             u8 flags, u16 wnd, bool with_mss, TxFrameBatch& tx) noexcept;
    void tcp_send_seg_locked(TcpConnSlot& c, u32 seq, u8 flags, ByteRef payload,
                             bool with_mss, TxFrameBatch& tx) noexcept;
    void tcp_flush_tx_locked(TcpConnSlot& c, u64 now_ms, TxFrameBatch& tx) noexcept;
    void tcp_retransmit_one_locked(TcpConnSlot& c, u64 now_ms, TxFrameBatch& tx) noexcept;
    void tcp_run_timers_locked(u64 now_ms, TxFrameBatch& tx) noexcept;
    [[nodiscard]] NetPollEvents tcp_conn_events_locked(const TcpConnSlot& c) const noexcept;
    [[nodiscard]] NetPollEvents tcp_listener_events_locked(const TcpListenerSlot& l) const noexcept;
    [[nodiscard]] NetPollEvents udp_events_locked(const UdpSocketSlot& u) const noexcept;
};

} // namespace keel::bare::detail
