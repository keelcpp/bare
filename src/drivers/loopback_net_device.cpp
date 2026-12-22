#include "keel/bare/net_device.h"
#include "keel/memory.h"

namespace keel::bare {

Error LoopbackNetDevice::send_frame(ByteRef frame) noexcept {
    if (frame.empty() || frame.size() > kMaxFrameBytes) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (m_count >= kQueueCapacity) {
        return Error{ErrorCode::WouldBlock, 0};
    }
    FrameSlot& slot = m_queue[m_tail];
    slot.length = frame.size();
    mem_copy(slot.bytes.data(), frame.data(), frame.size());
    m_tail = (m_tail + 1u) % kQueueCapacity;
    ++m_count;
    return Error::ok();
}

usize LoopbackNetDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    usize delivered = 0u;
    while (m_count > 0u) {
        FrameSlot& slot = m_queue[m_head];
        const ByteRef view(slot.bytes.data(), slot.length);
        m_head = (m_head + 1u) % kQueueCapacity;
        --m_count;
        if (on_frame) {
            on_frame(view);
        }
        ++delivered;
    }
    return delivered;
}

void LoopbackNetDevice::clear() noexcept {
    m_head = 0u;
    m_tail = 0u;
    m_count = 0u;
}

} // namespace keel::bare
