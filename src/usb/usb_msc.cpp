#include "keel/bare/usb_msc.h"
#include "keel/bare/irq.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

void write_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8) |
           (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] u32 read_be32(const u8* p) noexcept {
    return (as<u32>(p[0]) << 24) |
           (as<u32>(p[1]) << 16) |
           (as<u32>(p[2]) << 8) |
           as<u32>(p[3]);
}

[[nodiscard]] u64 read_be64(const u8* p) noexcept {
    return (as<u64>(read_be32(p)) << 32) | as<u64>(read_be32(p + 4u));
}

void write_be16(u8* p, u16 v) noexcept {
    p[0] = as<u8>((v >> 8) & 0xFFu);
    p[1] = as<u8>(v & 0xFFu);
}

void write_be32(u8* p, u32 v) noexcept {
    p[0] = as<u8>((v >> 24) & 0xFFu);
    p[1] = as<u8>((v >> 16) & 0xFFu);
    p[2] = as<u8>((v >> 8) & 0xFFu);
    p[3] = as<u8>(v & 0xFFu);
}

void write_be64(u8* p, u64 v) noexcept {
    write_be32(p + 0u, as<u32>(v >> 32));
    write_be32(p + 4u, as<u32>(v & 0xFFFFFFFFULL));
}

} // namespace

void encode_scsi_rw10_cdb(bool is_write, u32 lba, u16 blocks, u8 out10[10]) noexcept {
    mem_zero(out10, 10u);
    out10[0] = is_write ? 0x2Au : 0x28u; // WRITE(10) / READ(10)
    write_be32(out10 + 2u, lba);
    write_be16(out10 + 7u, blocks);
}

void encode_scsi_rw16_cdb(bool is_write, u64 lba, u32 blocks, u8 out16[16]) noexcept {
    mem_zero(out16, 16u);
    out16[0] = is_write ? 0x8Au : 0x88u; // WRITE(16) / READ(16)
    write_be64(out16 + 2u, lba);
    write_be32(out16 + 10u, blocks);
}

Error encode_msc_cbw(u32 tag,
                     u32 data_len,
                     bool dir_in,
                     u8 lun,
                     ByteRef cdb,
                     MutByteRef out31) noexcept {
    if (out31.size() < 31u || !out31.data() || cdb.empty() || cdb.size() > 16u || !cdb.data()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    mem_zero(out31.data(), 31u);
    write_le32(out31.data() + 0u, kMscCbwSignature);
    write_le32(out31.data() + 4u, tag);
    write_le32(out31.data() + 8u, data_len);
    out31[12] = dir_in ? 0x80u : 0x00u;
    out31[13] = lun & 0x0Fu;
    out31[14] = as<u8>(cdb.size());
    mem_copy(out31.data() + 15u, cdb.data(), cdb.size());
    return Error::ok();
}

Error decode_msc_csw(ByteRef in13, u32 expected_tag, MscCsw& out) noexcept {
    if (in13.size() < 13u || !in13.data()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u32 sig = read_le32(in13.data() + 0u);
    const u32 tag = read_le32(in13.data() + 4u);
    if (sig != kMscCswSignature || tag != expected_tag) {
        return Error{ErrorCode::InvalidData, 0};
    }
    out.tag = tag;
    out.data_residue = read_le32(in13.data() + 8u);
    out.status = in13[12];
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)

void UsbMscDevice::recover_endpoint_stall(u8 ep_addr) noexcept {
    if (!m_bus || !m_xhci) return;
    keel::discard(m_bus->clear_endpoint_halt(m_slot_id, ep_addr));
    keel::discard(m_xhci->reset_halted_endpoint(m_slot_id, ep_addr));
}

Error UsbMscDevice::scsi_command(ByteRef cdb,
                                 bool dir_in,
                                 MutByteRef data_in,
                                 ByteRef data_out,
                                 MscCsw& out_csw) noexcept {
    if (!m_xhci) return Error{ErrorCode::InvalidArgument, 0};
    const u32 tag = m_next_tag++;
    if (m_next_tag == 0u) m_next_tag = 1u;

    const u32 data_len = dir_in ? as<u32>(data_in.size()) : as<u32>(data_out.size());
    u8 cbw[31]{};
    const Error enc_err = encode_msc_cbw(tag, data_len, dir_in, m_lun, cdb, MutByteRef(cbw, sizeof(cbw)));
    if (enc_err.is_err()) return enc_err;

    auto w_cbw = m_xhci->bulk_transfer(m_slot_id, m_ep_out, {}, ByteRef(cbw, sizeof(cbw)), 2000u);
    if (w_cbw.is_err()) {
        if (w_cbw.error().os_error == as<i32>(kXhciCcStall)) {
            recover_endpoint_stall(m_ep_out);
        }
        return w_cbw.error();
    }

    if (data_len > 0u) {
        auto dr = dir_in
                      ? m_xhci->bulk_transfer(m_slot_id, m_ep_in, data_in, {}, 5000u)
                      : m_xhci->bulk_transfer(m_slot_id, m_ep_out, {}, data_out, 5000u);
        if (dr.is_err()) {
            if (dr.error().os_error == as<i32>(kXhciCcStall)) {
                recover_endpoint_stall(dir_in ? m_ep_in : m_ep_out);
            } else {
                return dr.error();
            }
        }
    }

    u8 csw_raw[13]{};
    auto r_csw = m_xhci->bulk_transfer(m_slot_id, m_ep_in, MutByteRef(csw_raw, sizeof(csw_raw)), {}, 2000u);
    if (r_csw.is_err()) {
        if (r_csw.error().os_error == as<i32>(kXhciCcStall)) {
            recover_endpoint_stall(m_ep_in);
            r_csw = m_xhci->bulk_transfer(m_slot_id, m_ep_in, MutByteRef(csw_raw, sizeof(csw_raw)), {}, 2000u);
        }
        if (r_csw.is_err()) return r_csw.error();
    }
    return decode_msc_csw(ByteRef(csw_raw, r_csw.value()), tag, out_csw);
}

Error UsbMscDevice::init(UsbBus& bus, const UsbDeviceRecord& dev) noexcept {
    LockGuard<Mutex> lk(m_io_mu);
    shutdown_locked();
    XhciController* xhci = bus.controller();
    if (!xhci) return Error{ErrorCode::InvalidArgument, 0};

    const UsbInterfaceAltInfo* msc = dev.active_config.find_class_alt(0x08u, 0x06u, 0x50u);
    if (!msc) {
        return Error{ErrorCode::NotFound, 0};
    }
    const UsbEndpointInfo* ep_in = msc->find_endpoint(UsbEndpointType::Bulk, true);
    const UsbEndpointInfo* ep_out = msc->find_endpoint(UsbEndpointType::Bulk, false);
    if (!ep_in || !ep_out) {
        return Error{ErrorCode::NotFound, 0};
    }

    const XhciEndpointConfig eps[2] = {
        {ep_in->addr, UsbEndpointType::Bulk, ep_in->max_packet_size, 0u, ep_in->max_burst, 0u, 0u},
        {ep_out->addr, UsbEndpointType::Bulk, ep_out->max_packet_size, 0u, ep_out->max_burst, 0u, 0u},
    };
    const Error cfg_err = xhci->configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(eps, 2u));
    if (cfg_err.is_err()) {
        return cfg_err;
    }

    m_bus = &bus;
    m_xhci = xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep_in->addr;
    m_ep_out = ep_out->addr;
    m_lun = 0u;

    // 1. SCSI INQUIRY (0x12).
    {
        const u8 cdb[6] = {0x12u, 0u, 0u, 0u, 36u, 0u};
        u8 inq[36]{};
        MscCsw csw{};
        const Error e = scsi_command(ByteRef(cdb, sizeof(cdb)), true, MutByteRef(inq, sizeof(inq)), {}, csw);
        if (e.is_err() || csw.status != 0u) {
            shutdown_locked();
            return e.is_err() ? e : Error{ErrorCode::IoError, as<i32>(csw.status)};
        }
    }

    // 2. SCSI TEST UNIT READY (0x00) + REQUEST SENSE (0x03) retry loop.
    for (u32 attempt = 0u; attempt < 5u; ++attempt) {
        const u8 tur[6] = {0x00u, 0u, 0u, 0u, 0u, 0u};
        MscCsw csw{};
        if (scsi_command(ByteRef(tur, sizeof(tur)), true, {}, {}, csw).is_ok() && csw.status == 0u) {
            break;
        }
        const u8 sense_cdb[6] = {0x03u, 0u, 0u, 0u, 18u, 0u};
        u8 sense[18]{};
        MscCsw scsw{};
        keel::discard(scsi_command(ByteRef(sense_cdb, sizeof(sense_cdb)), true, MutByteRef(sense, sizeof(sense)), {}, scsw));
        sleep_us(5000u);
    }

    // 3. SCSI READ CAPACITY(10) (0x25) with READ CAPACITY(16) fallback.
    u8 cap10[8]{};
    const u8 rc10[10] = {0x25u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    MscCsw csw{};
    Error rce = scsi_command(ByteRef(rc10, sizeof(rc10)), true, MutByteRef(cap10, sizeof(cap10)), {}, csw);
    if (rce.is_err() || csw.status != 0u) {
        // Retry once after REQUEST SENSE clears Unit Attention.
        const u8 sense_cdb[6] = {0x03u, 0u, 0u, 0u, 18u, 0u};
        u8 sense[18]{};
        MscCsw scsw{};
        keel::discard(scsi_command(ByteRef(sense_cdb, sizeof(sense_cdb)), true, MutByteRef(sense, sizeof(sense)), {}, scsw));
        rce = scsi_command(ByteRef(rc10, sizeof(rc10)), true, MutByteRef(cap10, sizeof(cap10)), {}, csw);
    }
    if (rce.is_err() || csw.status != 0u) {
        shutdown_locked();
        return rce.is_err() ? rce : Error{ErrorCode::IoError, as<i32>(csw.status)};
    }

    const u32 last_lba32 = read_be32(cap10 + 0u);
    m_block_size = read_be32(cap10 + 4u);
    if (last_lba32 == Limits<u32>::kMax) {
        u8 rc16[16]{};
        rc16[0] = 0x9Eu; // SERVICE ACTION IN(16)
        rc16[1] = 0x10u; // READ CAPACITY(16)
        write_be32(rc16 + 10u, 32u);
        u8 cap16[32]{};
        MscCsw csw16{};
        const Error e16 = scsi_command(ByteRef(rc16, sizeof(rc16)), true, MutByteRef(cap16, sizeof(cap16)), {}, csw16);
        if (e16.is_err() || csw16.status != 0u) {
            shutdown_locked();
            return e16.is_err() ? e16 : Error{ErrorCode::IoError, as<i32>(csw16.status)};
        }
        m_block_count = read_be64(cap16 + 0u) + 1u;
        m_block_size = read_be32(cap16 + 8u);
    } else {
        m_block_count = as<u64>(last_lba32) + 1u;
    }

    if (m_block_size == 0u || m_block_count == 0u) {
        shutdown_locked();
        return Error{ErrorCode::InvalidData, 0};
    }
    m_initialized = true;
    return Error::ok();
}

void UsbMscDevice::shutdown_locked() noexcept {
    m_bus = nullptr;
    m_xhci = nullptr;
    m_slot_id = 0u;
    m_ep_in = 0u;
    m_ep_out = 0u;
    m_block_size = 0u;
    m_block_count = 0u;
    m_initialized = false;
}

void UsbMscDevice::shutdown() noexcept {
    LockGuard<Mutex> lk(m_io_mu);
    shutdown_locked();
}

Error UsbMscDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    LockGuard<Mutex> lk(m_io_mu);
    if (!m_initialized || dst.empty() || (dst.size() % as<usize>(m_block_size)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(dst.size() / as<usize>(m_block_size));
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    usize off = 0u;
    u64 cur_lba = lba;
    u64 rem_blocks = blocks;
    while (rem_blocks > 0u) {
        const u16 chunk = (rem_blocks > 32u) ? 32u : as<u16>(rem_blocks); // 16 KiB chunks at 512B/block
        const usize chunk_bytes = as<usize>(chunk) * as<usize>(m_block_size);
        MscCsw csw{};
        Error e = Error::ok();
        if (cur_lba > as<u64>(Limits<u32>::kMax) ||
            as<u64>(chunk) > (0x100000000ULL - (cur_lba & 0xFFFFFFFFULL))) {
            u8 cdb16[16]{};
            encode_scsi_rw16_cdb(false, cur_lba, as<u32>(chunk), cdb16);
            e = scsi_command(ByteRef(cdb16, sizeof(cdb16)), true,
                             MutByteRef(dst.data() + off, chunk_bytes), {}, csw);
        } else {
            u8 cdb10[10]{};
            encode_scsi_rw10_cdb(false, as<u32>(cur_lba), chunk, cdb10);
            e = scsi_command(ByteRef(cdb10, sizeof(cdb10)), true,
                             MutByteRef(dst.data() + off, chunk_bytes), {}, csw);
        }
        if (e.is_err() || csw.status != 0u) {
            return e.is_err() ? e : Error{ErrorCode::IoError, as<i32>(csw.status)};
        }
        cur_lba += as<u64>(chunk);
        rem_blocks -= as<u64>(chunk);
        off += chunk_bytes;
    }
    return Error::ok();
}

Error UsbMscDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    LockGuard<Mutex> lk(m_io_mu);
    if (!m_initialized || src.empty() || (src.size() % as<usize>(m_block_size)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(src.size() / as<usize>(m_block_size));
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    usize off = 0u;
    u64 cur_lba = lba;
    u64 rem_blocks = blocks;
    while (rem_blocks > 0u) {
        const u16 chunk = (rem_blocks > 32u) ? 32u : as<u16>(rem_blocks);
        const usize chunk_bytes = as<usize>(chunk) * as<usize>(m_block_size);
        MscCsw csw{};
        Error e = Error::ok();
        if (cur_lba > as<u64>(Limits<u32>::kMax) ||
            as<u64>(chunk) > (0x100000000ULL - (cur_lba & 0xFFFFFFFFULL))) {
            u8 cdb16[16]{};
            encode_scsi_rw16_cdb(true, cur_lba, as<u32>(chunk), cdb16);
            e = scsi_command(ByteRef(cdb16, sizeof(cdb16)), false,
                             {}, ByteRef(src.data() + off, chunk_bytes), csw);
        } else {
            u8 cdb10[10]{};
            encode_scsi_rw10_cdb(true, as<u32>(cur_lba), chunk, cdb10);
            e = scsi_command(ByteRef(cdb10, sizeof(cdb10)), false,
                             {}, ByteRef(src.data() + off, chunk_bytes), csw);
        }
        if (e.is_err() || csw.status != 0u) {
            return e.is_err() ? e : Error{ErrorCode::IoError, as<i32>(csw.status)};
        }
        cur_lba += as<u64>(chunk);
        rem_blocks -= as<u64>(chunk);
        off += chunk_bytes;
    }
    return Error::ok();
}

Error UsbMscDevice::flush() noexcept {
    LockGuard<Mutex> lk(m_io_mu);
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    u8 cdb[10]{};
    cdb[0] = 0x35u; // SYNCHRONIZE CACHE(10)
    MscCsw csw{};
    const Error e = scsi_command(ByteRef(cdb, sizeof(cdb)), false, {}, {}, csw);
    if (e.is_ok() && csw.status == 0u) {
        return Error::ok();
    }
    // Some emulated USB drives omit SYNCHRONIZE CACHE(10); clear sense and treat as no-op.
    const u8 sense_cdb[6] = {0x03u, 0u, 0u, 0u, 18u, 0u};
    u8 sense[18]{};
    MscCsw scsw{};
    keel::discard(scsi_command(ByteRef(sense_cdb, sizeof(sense_cdb)), true, MutByteRef(sense, sizeof(sense)), {}, scsw));
    return Error::ok();
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
