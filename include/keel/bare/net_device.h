#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/function_ref.h"
#include "keel/ref.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

using MacAddr = StaticArray<u8, 6>;

// Architecture-independent L2 Ethernet device interface implemented by LoopbackNetDevice, virtio-net, e1000e, RTL8168/8125, igc, GENET v5, and USB CDC-ECM/NCM.
class NetDevice {
public:
    virtual ~NetDevice() noexcept = default;

    [[nodiscard]] virtual MacAddr mac_addr() const noexcept = 0;
    [[nodiscard]] virtual u32 mtu() const noexcept { return 1500u; }
    [[nodiscard]] virtual bool is_link_up() const noexcept { return true; }
    [[nodiscard]] virtual StringRef driver_name() const noexcept { return "net"; }

    // Transmits a single raw Ethernet II frame.
    [[nodiscard]] virtual Error send_frame(ByteRef frame) noexcept = 0;

    // Drains received Ethernet II frames, invoking `on_frame` for each frame. Returns count delivered.
    [[nodiscard]] virtual usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept = 0;
};

// Fixed-capacity zero-allocation loopback NIC for deterministic protocol testing on host and bare metal.
class LoopbackNetDevice final : public NetDevice {
public:
    static constexpr usize kMaxFrameBytes = 1536u;
    static constexpr usize kQueueCapacity = 8u;

    explicit constexpr LoopbackNetDevice(
        MacAddr mac = MacAddr{u8{0x02}, u8{0x4B}, u8{0x45}, u8{0x45}, u8{0x4C}, u8{0x01}}
    ) noexcept
        : m_mac(mac) {}

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

    [[nodiscard]] usize queued_frames() const noexcept { return m_count; }
    void clear() noexcept;

private:
    struct FrameSlot {
        usize length = 0u;
        StaticArray<u8, kMaxFrameBytes> bytes{};
    };

    MacAddr m_mac{};
    usize m_head = 0u;
    usize m_tail = 0u;
    usize m_count = 0u;
    StaticArray<FrameSlot, kQueueCapacity> m_queue{};
};

} // namespace keel::bare
