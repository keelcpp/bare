#include "keel/bare/block_device.h"

namespace keel::bare {

Error RamBlockDevice::init(MutByteRef storage, u32 block_size) noexcept {
    if (block_size == 0u || (block_size & (block_size - 1u)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (storage.data() == nullptr || storage.size() == 0u || (storage.size() % as<usize>(block_size)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_storage = storage;
    m_block_size = block_size;
    m_block_count = as<u64>(storage.size() / as<usize>(block_size));
    return Error::ok();
}

Error RamBlockDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    if (m_block_size == 0u || m_storage.data() == nullptr) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (dst.empty()) {
        return Error::ok();
    }
    if ((dst.size() % as<usize>(m_block_size)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(dst.size() / as<usize>(m_block_size));
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize byte_offset = as<usize>(lba) * as<usize>(m_block_size);
    mem_copy(dst.data(), m_storage.data() + byte_offset, dst.size());
    return Error::ok();
}

Error RamBlockDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    if (m_block_size == 0u || m_storage.data() == nullptr) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (src.empty()) {
        return Error::ok();
    }
    if ((src.size() % as<usize>(m_block_size)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(src.size() / as<usize>(m_block_size));
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize byte_offset = as<usize>(lba) * as<usize>(m_block_size);
    mem_copy(m_storage.data() + byte_offset, src.data(), src.size());
    return Error::ok();
}

} // namespace keel::bare
