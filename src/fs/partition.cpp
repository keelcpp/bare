#include "keel/bare/partition.h"
#include "keel/array.h"
#include "keel/bare/crc32.h"
#include "keel/memory.h"
#include "keel/small_array.h"
#include "keel/utf8.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8));
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8) |
           (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] u64 read_le64(const u8* p) noexcept {
    return as<u64>(read_le32(p)) | (as<u64>(read_le32(p + 4u)) << 32);
}

void write_le16(u8* p, u16 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
}

void write_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

void write_le64(u8* p, u64 v) noexcept {
    write_le32(p, as<u32>(v & 0xFFFFFFFFULL));
    write_le32(p + 4u, as<u32>(v >> 32));
}

[[nodiscard]] bool is_all_zero(const u8* p, usize n) noexcept {
    for (usize i = 0u; i < n; ++i) {
        if (p[i] != 0u) return false;
    }
    return true;
}

void decode_utf16le_name(const u8* src, usize max_units, FixedString<72>& out) noexcept {
    out.clear();
    usize i = 0u;
    while (i < max_units) {
        const u16 cu = read_le16(src + i * 2u);
        ++i;
        if (cu == 0u) break;
        u32 cp = cu;
        if (cu >= 0xD800u && cu <= 0xDBFFu && i < max_units) {
            const u16 lo = read_le16(src + i * 2u);
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                ++i;
                cp = 0x10000u + ((as<u32>(cu - 0xD800u) << 10) | as<u32>(lo - 0xDC00u));
            } else {
                cp = kReplacementChar;
            }
        } else if (cu >= 0xDC00u && cu <= 0xDFFFu) {
            cp = kReplacementChar;
        }
        char utf8_buf[4]{};
        const usize n = utf8_encode(cp, MutStringRef(utf8_buf, sizeof(utf8_buf)));
        if (n == 0u || !out.try_append(StringRef(utf8_buf, n))) {
            break;
        }
    }
}

void encode_utf16le_name(StringRef name, u8* dst, usize max_units) noexcept {
    mem_zero(dst, max_units * 2u);
    usize pos = 0u;
    usize out_idx = 0u;
    while (pos < name.size() && out_idx < max_units) {
        const u32 cp = utf8_decode_next(name, pos);
        if (cp <= 0xFFFFu) {
            write_le16(dst + out_idx * 2u, as<u16>(cp));
            ++out_idx;
        } else if (out_idx + 1u < max_units) {
            const u32 adj = cp - 0x10000u;
            write_le16(dst + out_idx * 2u, as<u16>(0xD800u + (adj >> 10)));
            write_le16(dst + (out_idx + 1u) * 2u, as<u16>(0xDC00u + (adj & 0x3FFu)));
            out_idx += 2u;
        } else {
            break;
        }
    }
}

[[nodiscard]] bool try_parse_gpt_header(BlockDevice& dev, u64 header_lba, PartitionTable& out) noexcept {
    const u32 bs = dev.block_size();
    const u64 total_blocks = dev.block_count();
    if (bs < 512u || header_lba >= total_blocks) return false;

    SmallArray<u8, 512> hdr_buf;
    hdr_buf.resize(bs, u8{0});
    u8* hdr = hdr_buf.data();
    if (dev.read_blocks(header_lba, MutByteRef(hdr, bs)).is_err()) {
        return false;
    }

    const StringRef sig(reinterpret_cast<const char*>(hdr), 8u);
    if (sig != "EFI PART") return false;

    const u32 hdr_size = read_le32(hdr + 12u);
    if (hdr_size < 92u || hdr_size > bs) return false;
    const u32 stored_hdr_crc = read_le32(hdr + 16u);
    u8 hdr_copy[128]{};
    const usize check_len = (hdr_size <= sizeof(hdr_copy)) ? as<usize>(hdr_size) : sizeof(hdr_copy);
    if (hdr_size <= sizeof(hdr_copy)) {
        mem_copy(hdr_copy, hdr, check_len);
        write_le32(hdr_copy + 16u, 0u);
        if (crc32_ieee(ByteRef(hdr_copy, check_len)) != stored_hdr_crc) {
            return false;
        }
    } else {
        Array<u8> tmp_buf;
        tmp_buf.resize(hdr_size, u8{0});
        u8* tmp = tmp_buf.data();
        mem_copy(tmp, hdr, hdr_size);
        write_le32(tmp + 16u, 0u);
        if (crc32_ieee(ByteRef(tmp, hdr_size)) != stored_hdr_crc) {
            return false;
        }
    }

    const u64 first_usable = read_le64(hdr + 40u);
    const u64 last_usable = read_le64(hdr + 48u);
    const u64 entries_lba = read_le64(hdr + 72u);
    const u32 num_entries = read_le32(hdr + 80u);
    const u32 entry_size = read_le32(hdr + 84u);
    const u32 entries_crc = read_le32(hdr + 88u);

    if (num_entries == 0u || num_entries > 4096u || entry_size < 128u || entry_size > 1024u) {
        return false;
    }
    const u64 table_bytes = as<u64>(num_entries) * as<u64>(entry_size);
    const u64 table_blocks = (table_bytes + as<u64>(bs) - 1u) / as<u64>(bs);
    if (entries_lba >= total_blocks || table_blocks > total_blocks - entries_lba) {
        return false;
    }
    if (first_usable > last_usable || last_usable >= total_blocks) {
        return false;
    }

    const usize read_bytes = as<usize>(table_blocks) * as<usize>(bs);
    Array<u8> table_arr;
    table_arr.resize(read_bytes, u8{0});
    u8* table_buf = table_arr.data();
    if (dev.read_blocks(entries_lba, MutByteRef(table_buf, read_bytes)).is_err()) {
        return false;
    }
    if (crc32_ieee(ByteRef(table_buf, as<usize>(table_bytes))) != entries_crc) {
        return false;
    }

    out.scheme = PartitionScheme::Gpt;
    out.count = 0u;
    for (u32 i = 0u; i < num_entries && out.count < PartitionTable::kMaxPartitions; ++i) {
        const u8* e = table_buf + as<usize>(i) * as<usize>(entry_size);
        if (is_all_zero(e, 16u)) continue;
        const u64 p_first = read_le64(e + 32u);
        const u64 p_last = read_le64(e + 40u);
        if (p_first < first_usable || p_last < p_first || p_last > last_usable || p_last >= total_blocks) {
            continue;
        }
        PartitionEntry pe{};
        pe.index = i;
        pe.scheme = PartitionScheme::Gpt;
        pe.first_lba = p_first;
        pe.block_count = (p_last - p_first) + 1u;
        mem_copy(pe.type_guid.data(), e + 0u, 16u);
        mem_copy(pe.unique_guid.data(), e + 16u, 16u);
        decode_utf16le_name(e + 56u, 36u, pe.name);
        out.entries[out.count++] = pe;
    }
    return true;
}

} // namespace

Result<PartitionTable> parse_partitions(BlockDevice& dev) noexcept {
    const u32 bs = dev.block_size();
    const u64 total_blocks = dev.block_count();
    if (bs < 512u || total_blocks < 2u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    PartitionTable out{};
    // 1. Try Primary GPT header at LBA 1.
    if (try_parse_gpt_header(dev, 1u, out)) {
        return out;
    }
    // 2. Fallback: Backup GPT header at last LBA (recovers from primary header corruption).
    if (total_blocks > 2u && try_parse_gpt_header(dev, total_blocks - 1u, out)) {
        return out;
    }

    // 3. Fallback: legacy MBR at LBA 0.
    SmallArray<u8, 512> mbr_buf;
    mbr_buf.resize(bs, u8{0});
    u8* mbr = mbr_buf.data();
    const Error r_err = dev.read_blocks(0u, MutByteRef(mbr, bs));
    if (r_err.is_err()) return r_err;

    if (mbr[510] != 0x55u || mbr[511] != 0xAAu) {
        return out; // PartitionScheme::None
    }

    for (u32 i = 0u; i < 4u; ++i) {
        const u8* e = mbr + 446u + as<usize>(i) * 16u;
        const u8 ptype = e[4];
        const u32 start_lba = read_le32(e + 8u);
        const u32 count = read_le32(e + 12u);
        if (ptype == 0x00u || ptype == 0xEEu || count == 0u) {
            continue;
        }
        if (as<u64>(start_lba) >= total_blocks || as<u64>(count) > total_blocks - as<u64>(start_lba)) {
            continue;
        }
        PartitionEntry pe{};
        pe.index = i;
        pe.scheme = PartitionScheme::Mbr;
        pe.first_lba = as<u64>(start_lba);
        pe.block_count = as<u64>(count);
        pe.mbr_type = ptype;
        out.entries[out.count++] = pe;
    }
    if (out.count > 0u) {
        out.scheme = PartitionScheme::Mbr;
    }
    return out;
}

Error format_gpt_single_partition(BlockDevice& dev,
                                  StringRef part_name,
                                  const StaticArray<u8, 16>& type_guid,
                                  const StaticArray<u8, 16>& unique_guid,
                                  u64 first_lba) noexcept {
    const u32 bs = dev.block_size();
    const u64 total_blocks = dev.block_count();
    if (bs < 512u || (bs % 512u) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    constexpr u32 kNumEntries = 128u;
    constexpr u32 kEntrySize = 128u;
    const u32 table_bytes = kNumEntries * kEntrySize; // 16384 B
    const u64 table_blocks = (as<u64>(table_bytes) + as<u64>(bs) - 1u) / as<u64>(bs);
    const u64 min_first = 2u + table_blocks;
    const u64 eff_first = (first_lba < min_first) ? min_first : first_lba;
    if (total_blocks <= eff_first + table_blocks + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u64 backup_hdr_lba = total_blocks - 1u;
    const u64 backup_table_lba = backup_hdr_lba - table_blocks;
    const u64 last_usable = backup_table_lba - 1u;
    if (eff_first > last_usable) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const usize table_buf_bytes = as<usize>(table_blocks) * as<usize>(bs);
    SmallArray<u8, 512> blk_buf;
    blk_buf.resize(bs, u8{0});
    Array<u8> table_arr;
    table_arr.resize(table_buf_bytes, u8{0});
    u8* blk = blk_buf.data();
    u8* table = table_arr.data();

    // 1. Protective MBR (LBA 0).
    mem_zero(blk, bs);
    u8* pmbr = blk + 446u;
    pmbr[1] = 0x00u; pmbr[2] = 0x02u; pmbr[3] = 0x00u;
    pmbr[4] = 0xEEu; // Protective GPT
    pmbr[5] = 0xFFu; pmbr[6] = 0xFFu; pmbr[7] = 0xFFu;
    write_le32(pmbr + 8u, 1u);
    const u64 mbr_secs = (total_blocks - 1u > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : (total_blocks - 1u);
    write_le32(pmbr + 12u, as<u32>(mbr_secs));
    blk[510] = 0x55u;
    blk[511] = 0xAAu;
    Error err = dev.write_blocks(0u, ByteRef(blk, bs));
    if (err.is_err()) return err;

    // 2. Partition entry array (128 entries x 128 bytes).
    mem_zero(table, table_buf_bytes);
    mem_copy(table + 0u, type_guid.data(), 16u);
    mem_copy(table + 16u, unique_guid.data(), 16u);
    write_le64(table + 32u, eff_first);
    write_le64(table + 40u, last_usable);
    encode_utf16le_name(part_name, table + 56u, 36u);
    const u32 entries_crc = crc32_ieee(ByteRef(table, table_bytes));

    err = dev.write_blocks(2u, ByteRef(table, table_buf_bytes));
    if (err.is_err()) return err;
    err = dev.write_blocks(backup_table_lba, ByteRef(table, table_buf_bytes));
    if (err.is_err()) return err;

    // Deterministic disk GUID derived from unique_guid with byte 0 flipped.
    StaticArray<u8, 16> disk_guid = unique_guid;
    disk_guid[0] = as<u8>(disk_guid[0] ^ 0xA5u);

    auto write_hdr = [&](u64 my_lba, u64 alt_lba, u64 tbl_lba) noexcept -> Error {
        mem_zero(blk, bs);
        mem_copy(blk, "EFI PART", 8u);
        write_le32(blk + 8u, 0x00010000u); // Revision 1.0
        write_le32(blk + 12u, 92u);
        write_le32(blk + 16u, 0u);
        write_le32(blk + 20u, 0u);
        write_le64(blk + 24u, my_lba);
        write_le64(blk + 32u, alt_lba);
        write_le64(blk + 40u, min_first);
        write_le64(blk + 48u, last_usable);
        mem_copy(blk + 56u, disk_guid.data(), 16u);
        write_le64(blk + 72u, tbl_lba);
        write_le32(blk + 80u, kNumEntries);
        write_le32(blk + 84u, kEntrySize);
        write_le32(blk + 88u, entries_crc);
        const u32 hdr_crc = crc32_ieee(ByteRef(blk, 92u));
        write_le32(blk + 16u, hdr_crc);
        return dev.write_blocks(my_lba, ByteRef(blk, bs));
    };

    err = write_hdr(1u, backup_hdr_lba, 2u);
    if (err.is_err()) return err;
    err = write_hdr(backup_hdr_lba, 1u, backup_table_lba);
    if (err.is_err()) return err;
    return dev.flush();
}

Error PartitionBlockDevice::init(BlockDevice& parent, u64 first_lba, u64 block_count) noexcept {
    if (parent.block_size() == 0u || block_count == 0u ||
        first_lba >= parent.block_count() || block_count > parent.block_count() - first_lba) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_parent = &parent;
    m_first_lba = first_lba;
    m_block_count = block_count;
    return Error::ok();
}

Error PartitionBlockDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    if (!m_parent) return Error{ErrorCode::InvalidArgument, 0};
    if (dst.empty()) return Error::ok();
    const u32 bs = m_parent->block_size();
    if ((dst.size() % bs) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(dst.size() / bs);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    return m_parent->read_blocks(m_first_lba + lba, dst);
}

Error PartitionBlockDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    if (!m_parent) return Error{ErrorCode::InvalidArgument, 0};
    if (src.empty()) return Error::ok();
    const u32 bs = m_parent->block_size();
    if ((src.size() % bs) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(src.size() / bs);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    return m_parent->write_blocks(m_first_lba + lba, src);
}

Error PartitionBlockDevice::flush() noexcept {
    if (!m_parent) return Error{ErrorCode::InvalidArgument, 0};
    return m_parent->flush();
}

} // namespace keel::bare
