#include "keel/bare/exfat.h"
#include "keel/bare/block_cache.h"
#include "keel/calendar.h"
#include "keel/fs.h"
#include "keel/memory.h"
#include "keel/small_array.h"
#include "keel/time.h"
#include "keel/utf8.h"

namespace keel::bare {

namespace {

constexpr u8 kEntryBitmap = 0x81u;
constexpr u8 kEntryUpcase = 0x82u;
constexpr u8 kEntryLabel = 0x83u;
constexpr u8 kEntryFile = 0x85u;
constexpr u8 kEntryStream = 0xC0u;
constexpr u8 kEntryName = 0xC1u;

constexpr u16 kAttrDirectory = 0x0010u;
constexpr u16 kAttrArchive = 0x0020u;

constexpr u8 kFlagAllocPossible = 0x01u;
constexpr u8 kFlagNoFatChain = 0x02u;

constexpr u32 kExfatFatEoc = 0xFFFFFFFFu;

[[nodiscard]] u16 r_le16(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8));
}

[[nodiscard]] u32 r_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
}

[[nodiscard]] u64 r_le64(const u8* p) noexcept {
    return as<u64>(r_le32(p)) | (as<u64>(r_le32(p + 4u)) << 32);
}

void w_le16(u8* p, u16 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
}

void w_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

void w_le64(u8* p, u64 v) noexcept {
    w_le32(p, as<u32>(v & 0xFFFFFFFFULL));
    w_le32(p + 4u, as<u32>(v >> 32));
}

[[nodiscard]] u8 log2_pow2(u32 v) noexcept {
    u8 s = 0u;
    while ((u32{1u} << s) < v && s < 31u) ++s;
    return s;
}

[[nodiscard]] u32 vbr_checksum(const u8* sectors_0_to_10, usize sec_bytes) noexcept {
    u32 sum = 0u;
    const usize total = 11u * sec_bytes;
    for (usize i = 0u; i < total; ++i) {
        if (i == 106u || i == 107u || i == 112u) continue;
        sum = (((sum & 1u) != 0u) ? 0x80000000u : 0u) + (sum >> 1) + as<u32>(sectors_0_to_10[i]);
    }
    return sum;
}

[[nodiscard]] u32 table_checksum32(ByteRef data) noexcept {
    u32 sum = 0u;
    for (usize i = 0u; i < data.size(); ++i) {
        sum = (((sum & 1u) != 0u) ? 0x80000000u : 0u) + (sum >> 1) + as<u32>(data[i]);
    }
    return sum;
}

[[nodiscard]] u16 entry_set_checksum16(const u8* set_data, usize set_bytes) noexcept {
    u16 sum = 0u;
    for (usize i = 0u; i < set_bytes; ++i) {
        if (i == 2u || i == 3u) continue;
        sum = as<u16>((((sum & 1u) != 0u) ? 0x8000u : 0u) + (sum >> 1) + as<u32>(set_data[i]));
    }
    return sum;
}

[[nodiscard]] bool encode_utf16_filename(StringRef name, u16 (&out)[256], usize& out_len) noexcept {
    if (!path_validate_filename(name).empty()) {
        return false;
    }
    usize pos = 0u;
    usize n = 0u;
    while (pos < name.size()) {
        const u32 cp = utf8_decode_next(name, pos);
        if (cp <= 0xFFFFu) {
            if (n >= 255u) return false;
            out[n++] = as<u16>(cp);
        } else {
            if (n + 1u >= 255u) return false;
            const u32 adj = cp - 0x10000u;
            out[n++] = as<u16>(0xD800u + (adj >> 10));
            out[n++] = as<u16>(0xDC00u + (adj & 0x3FFu));
        }
    }
    if (n == 0u) return false;
    out[n] = 0u;
    out_len = n;
    return true;
}

void utf16_to_utf8(const u16* units, usize count, FixedString<256>& out) noexcept {
    out.clear();
    usize i = 0u;
    while (i < count) {
        const u16 cu = units[i++];
        if (cu == 0u) break;
        u32 cp = cu;
        if (cu >= 0xD800u && cu <= 0xDBFFu && i < count) {
            const u16 lo = units[i];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                ++i;
                cp = 0x10000u + ((as<u32>(cu - 0xD800u) << 10) | as<u32>(lo - 0xDC00u));
            } else {
                cp = kReplacementChar;
            }
        } else if (cu >= 0xDC00u && cu <= 0xDFFFu) {
            cp = kReplacementChar;
        }
        char buf[4]{};
        const usize w = utf8_encode(cp, MutStringRef(buf, sizeof(buf)));
        if (w == 0u || !out.try_append(StringRef(buf, w))) {
            break;
        }
    }
}

[[nodiscard]] u32 encode_exfat_ts(i64 mtime_ns) noexcept {
    constexpr i64 kNsPerSec = 1000000000LL;
    constexpr i64 kSecPerDay = 86400LL;
    i64 sec = mtime_ns / kNsPerSec;
    if (sec < 315532800LL) sec = 315532800LL;
    const i64 days = sec / kSecPerDay;
    const i64 day_sec = sec % kSecPerDay;
    i64 year = 1980;
    i32 month = 1;
    i32 day = 1;
    civil_from_days(days, year, month, day);
    if (year < 1980) year = 1980;
    if (year > 2107) year = 2107;
    const u32 hour = as<u32>(day_sec / 3600LL);
    const u32 minute = as<u32>((day_sec % 3600LL) / 60LL);
    const u32 second2 = as<u32>((day_sec % 60LL) / 2LL);
    return (as<u32>(year - 1980) << 25) | (as<u32>(month) << 21) | (as<u32>(day) << 16) |
           (hour << 11) | (minute << 5) | second2;
}

[[nodiscard]] i64 decode_exfat_ts(u32 ts) noexcept {
    const i64 year = 1980 + as<i64>((ts >> 25) & 0x7Fu);
    const i32 month = as<i32>((ts >> 21) & 0x0Fu);
    const i32 day = as<i32>((ts >> 16) & 0x1Fu);
    const i64 hour = as<i64>((ts >> 11) & 0x1Fu);
    const i64 minute = as<i64>((ts >> 5) & 0x3Fu);
    const i64 sec = as<i64>(ts & 0x1Fu) * 2LL;
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;
    const i64 days = days_from_civil(year, month, day);
    return (days * 86400LL + hour * 3600LL + minute * 60LL + sec) * 1000000000LL;
}

// Builds a compact spec-compliant compressed exFAT Up-case Table (ASCII + Latin-1 + Greek + Cyrillic).
void build_compressed_upcase(Array<u8>& out) noexcept {
    out.clear();
    auto emit_u16 = [&](u16 v) noexcept {
        out.push_back(as<u8>(v & 0xFFu));
        out.push_back(as<u8>(v >> 8));
    };
    u32 cp = 0u;
    while (cp <= 0x04FFu) {
        const u32 up = utf8_to_upper(cp);
        if (up == cp) {
            u32 run = 1u;
            while (cp + run <= 0x04FFu && utf8_to_upper(cp + run) == (cp + run) && run < 0xFFFFu) {
                ++run;
            }
            if (run >= 3u) {
                emit_u16(0xFFFFu);
                emit_u16(as<u16>(run));
                cp += run;
                continue;
            }
        }
        emit_u16(as<u16>(up));
        ++cp;
    }
}

[[nodiscard]] bool validate_vbr_region(BlockDevice& dev, u64 start_lba, u32 sec_bytes,
                                       u8* scratch_11, u32& out_fat_off, u32& out_fat_len,
                                       u32& out_heap_off, u32& out_cluster_cnt, u32& out_root_clus,
                                       u8& out_bps_shift, u8& out_spc_shift) noexcept {
    if (dev.read_blocks(start_lba, MutByteRef(scratch_11, 11u * sec_bytes)).is_err()) {
        return false;
    }
    if (StringRef(reinterpret_cast<const char*>(scratch_11 + 3u), 8u) != "EXFAT   ") {
        return false;
    }
    // MustBeZero[53] at bytes 11..63.
    for (usize i = 11u; i < 64u; ++i) {
        if (scratch_11[i] != 0u) return false;
    }
    if (scratch_11[510] != 0x55u || scratch_11[511] != 0xAAu) {
        return false;
    }

    const u8 bps_shift = scratch_11[108];
    const u8 spc_shift = scratch_11[109];
    if (bps_shift < 9u || bps_shift > 12u || (u32{1u} << bps_shift) != sec_bytes) {
        return false;
    }
    if (bps_shift + spc_shift > 25u) {
        return false;
    }

    // Sector 11 holds repeated 32-bit VBR checksum.
    u8 sec11[4]{};
    if (block_read_bytes(dev, (start_lba + 11u) * as<u64>(sec_bytes), MutByteRef(sec11, 4u)).is_err()) {
        return false;
    }
    if (r_le32(sec11) != vbr_checksum(scratch_11, sec_bytes)) {
        return false;
    }

    const u32 fat_off = r_le32(scratch_11 + 80u);
    const u32 fat_len = r_le32(scratch_11 + 84u);
    const u32 heap_off = r_le32(scratch_11 + 88u);
    const u32 clus_cnt = r_le32(scratch_11 + 92u);
    const u32 root_clus = r_le32(scratch_11 + 96u);
    if (fat_off < 24u || fat_len == 0u || heap_off < fat_off + fat_len || clus_cnt < 4u ||
        root_clus < 2u || root_clus >= clus_cnt + 2u) {
        return false;
    }

    out_fat_off = fat_off;
    out_fat_len = fat_len;
    out_heap_off = heap_off;
    out_cluster_cnt = clus_cnt;
    out_root_clus = root_clus;
    out_bps_shift = bps_shift;
    out_spc_shift = spc_shift;
    return true;
}

} // namespace

Error ExfatFilesystem::mkfs(BlockDevice& dev, StringRef volume_label, u32 sectors_per_cluster) noexcept {
    const u32 bs = dev.block_size();
    const u64 total_blocks = dev.block_count();
    if (bs < 512u || bs > 4096u || (bs & (bs - 1u)) != 0u || total_blocks < 128u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const u8 bps_shift = log2_pow2(bs);
    u32 spc = sectors_per_cluster;
    if (spc == 0u) {
        const u64 total_bytes = total_blocks * as<u64>(bs);
        if (total_bytes <= 256ULL * 1024ULL * 1024ULL) {
            spc = 4096u / bs; // 4 KiB clusters
            if (spc == 0u) spc = 1u;
        } else {
            spc = 32768u / bs;
            if (spc == 0u) spc = 8u;
        }
    }
    if ((spc & (spc - 1u)) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u8 spc_shift = log2_pow2(spc);
    const u32 cb = bs * spc;

    const u32 fat_off = 24u;
    const u32 est_clusters = as<u32>((total_blocks - fat_off) / spc);
    u32 fat_len = (est_clusters * 4u + bs - 1u) / bs;
    if (fat_len == 0u) fat_len = 1u;
    const u32 heap_off = ((fat_off + fat_len) + (spc - 1u)) & ~(spc - 1u);
    if (total_blocks <= as<u64>(heap_off) + as<u64>(spc) * 4u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u32 clus_cnt = as<u32>((total_blocks - heap_off) / spc);
    const u32 bitmap_bytes = (clus_cnt + 7u) / 8u;
    const u32 bitmap_clusters = (bitmap_bytes + cb - 1u) / cb;

    Array<u8> upcase_bytes;
    build_compressed_upcase(upcase_bytes);
    const u32 upcase_csum = table_checksum32(ByteRef(upcase_bytes.data(), upcase_bytes.size()));
    const u32 upcase_clusters = (as<u32>(upcase_bytes.size()) + cb - 1u) / cb;

    const u32 bitmap_start = 2u;
    const u32 upcase_start = bitmap_start + bitmap_clusters;
    const u32 root_clus = upcase_start + upcase_clusters;
    if (root_clus >= clus_cnt + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    // 1. Build 11-sector VBR + sector 11 checksum.
    const usize vbr_bytes = 11u * as<usize>(bs);
    Array<u8> vbr_arr;
    vbr_arr.resize(vbr_bytes, u8{0});
    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(bs, u8{0});
    u8* vbr = vbr_arr.data();
    u8* sec = sec_buf.data();

    vbr[0] = 0xEBu; vbr[1] = 0x76u; vbr[2] = 0x90u;
    mem_copy(vbr + 3u, "EXFAT   ", 8u);
    w_le64(vbr + 64u, 0u);
    w_le64(vbr + 72u, total_blocks);
    w_le32(vbr + 80u, fat_off);
    w_le32(vbr + 84u, fat_len);
    w_le32(vbr + 88u, heap_off);
    w_le32(vbr + 92u, clus_cnt);
    w_le32(vbr + 96u, root_clus);
    w_le32(vbr + 100u, 0x45584654u);
    w_le16(vbr + 104u, 0x0100u); // Revision 1.0
    w_le16(vbr + 106u, 0u);      // VolumeFlags
    vbr[108] = bps_shift;
    vbr[109] = spc_shift;
    vbr[110] = 1u;               // NumberOfFats
    vbr[111] = 0x80u;            // DriveSelect
    vbr[112] = 0u;               // PercentInUse
    vbr[510] = 0x55u;
    vbr[511] = 0xAAu;

    for (u32 s = 1u; s <= 8u; ++s) {
        vbr[as<usize>(s) * as<usize>(bs) + 510u] = 0x55u;
        vbr[as<usize>(s) * as<usize>(bs) + 511u] = 0xAAu;
    }

    const u32 csum = vbr_checksum(vbr, bs);
    // Write Main VBR (0..11) and Backup VBR (12..23).
    Error err = dev.write_blocks(0u, ByteRef(vbr, vbr_bytes));
    if (err.is_err()) return err;
    err = dev.write_blocks(12u, ByteRef(vbr, vbr_bytes));
    if (err.is_err()) return err;

    for (usize i = 0u; i < as<usize>(bs); i += 4u) {
        w_le32(sec + i, csum);
    }
    err = dev.write_blocks(11u, ByteRef(sec, bs));
    if (err.is_err()) return err;
    err = dev.write_blocks(23u, ByteRef(sec, bs));
    if (err.is_err()) return err;

    // 2. Zero FAT and write reserved + chain entries for bitmap, upcase, and root.
    mem_zero(sec, bs);
    for (u32 s = 0u; s < fat_len; ++s) {
        err = dev.write_blocks(fat_off + s, ByteRef(sec, bs));
        if (err.is_err()) return err;
    }
    auto set_fat = [&](u32 clus, u32 val) noexcept -> Error {
        u8 raw[4]{};
        w_le32(raw, val);
        return block_write_bytes(dev, as<u64>(fat_off) * as<u64>(bs) + as<u64>(clus) * 4u, ByteRef(raw, 4u));
    };
    err = set_fat(0u, 0xFFFFFFF8u);
    if (err.is_err()) return err;
    err = set_fat(1u, kExfatFatEoc);
    if (err.is_err()) return err;
    for (u32 i = 0u; i < bitmap_clusters; ++i) {
        const u32 cur = bitmap_start + i;
        err = set_fat(cur, (i + 1u < bitmap_clusters) ? (cur + 1u) : kExfatFatEoc);
        if (err.is_err()) return err;
    }
    for (u32 i = 0u; i < upcase_clusters; ++i) {
        const u32 cur = upcase_start + i;
        err = set_fat(cur, (i + 1u < upcase_clusters) ? (cur + 1u) : kExfatFatEoc);
        if (err.is_err()) return err;
    }
    err = set_fat(root_clus, kExfatFatEoc);
    if (err.is_err()) return err;

    // 3. Write Allocation Bitmap marking clusters [bitmap_start .. root_clus] as used.
    auto clus_off = [&](u32 clus) noexcept -> u64 {
        return (as<u64>(heap_off) + as<u64>(clus - 2u) * as<u64>(spc)) * as<u64>(bs);
    };
    const u32 total_bm_bytes = bitmap_clusters * cb;
    Array<u8> bm_arr;
    bm_arr.resize(total_bm_bytes, u8{0});
    u8* bm_buf = bm_arr.data();
    for (u32 c = bitmap_start; c <= root_clus; ++c) {
        const u32 bit = c - 2u;
        bm_buf[bit >> 3] |= as<u8>(1u << (bit & 7u));
    }
    err = block_write_bytes(dev, clus_off(bitmap_start), ByteRef(bm_buf, total_bm_bytes));
    if (err.is_err()) return err;

    // 4. Write Up-case Table.
    const u32 total_up_bytes = upcase_clusters * cb;
    Array<u8> up_arr;
    up_arr.resize(total_up_bytes, u8{0});
    u8* up_buf = up_arr.data();
    mem_copy(up_buf, upcase_bytes.data(), upcase_bytes.size());
    err = block_write_bytes(dev, clus_off(upcase_start), ByteRef(up_buf, total_up_bytes));
    if (err.is_err()) return err;

    // 5. Write Root Directory: Bitmap (0x81), Up-case (0x82), and Volume Label (0x83).
    Array<u8> root_arr;
    root_arr.resize(cb, u8{0});
    u8* root_buf = root_arr.data();

    // 0x81 Allocation Bitmap
    u8* e0 = root_buf + 0u;
    e0[0] = kEntryBitmap;
    e0[1] = 0u;
    w_le32(e0 + 20u, bitmap_start);
    w_le64(e0 + 24u, bitmap_bytes);

    // 0x82 Up-case Table
    u8* e1 = root_buf + 32u;
    e1[0] = kEntryUpcase;
    w_le32(e1 + 4u, upcase_csum);
    w_le32(e1 + 20u, upcase_start);
    w_le64(e1 + 24u, as<u64>(upcase_bytes.size()));

    // 0x83 Volume Label
    if (!volume_label.empty()) {
        u8* e2 = root_buf + 64u;
        e2[0] = kEntryLabel;
        u16 lbl[11]{};
        usize lbl_len = 0u;
        usize pos = 0u;
        while (pos < volume_label.size() && lbl_len < 11u) {
            const u32 cp = utf8_decode_next(volume_label, pos);
            if (cp <= 0xFFFFu) {
                lbl[lbl_len++] = as<u16>(cp);
            } else if (lbl_len + 1u < 11u) {
                const u32 adj = cp - 0x10000u;
                lbl[lbl_len++] = as<u16>(0xD800u + (adj >> 10));
                lbl[lbl_len++] = as<u16>(0xDC00u + (adj & 0x3FFu));
            } else {
                break;
            }
        }
        e2[1] = as<u8>(lbl_len);
        for (usize i = 0u; i < lbl_len; ++i) {
            w_le16(e2 + 2u + i * 2u, lbl[i]);
        }
    }

    err = block_write_bytes(dev, clus_off(root_clus), ByteRef(root_buf, cb));
    if (err.is_err()) return err;
    return dev.flush();
}

Result<UniquePtr<ExfatFilesystem>> ExfatFilesystem::mount(BlockDevice& dev, Allocator* alloc) noexcept {
    const u32 bs = dev.block_size();
    if (bs < 512u || bs > 4096u || (bs & (bs - 1u)) != 0u || dev.block_count() < 64u) {
        return Error{ErrorCode::InvalidData, 0};
    }

    Allocator* out_alloc = alloc ? alloc : default_allocator();
    Array<u8> vbr_arr(out_alloc);
    vbr_arr.resize(11u * as<usize>(bs), u8{0});
    u8* vbr_buf = vbr_arr.data();

    u32 fat_off = 0u, fat_len = 0u, heap_off = 0u, clus_cnt = 0u, root_clus = 0u;
    u8 bps_shift = 0u, spc_shift = 0u;

    // Validate Main VBR (0..11), falling back to Backup VBR (12..23) on corruption.
    bool ok = validate_vbr_region(dev, 0u, bs, vbr_buf, fat_off, fat_len, heap_off,
                                  clus_cnt, root_clus, bps_shift, spc_shift);
    if (!ok) {
        ok = validate_vbr_region(dev, 12u, bs, vbr_buf, fat_off, fat_len, heap_off,
                                 clus_cnt, root_clus, bps_shift, spc_shift);
    }
    if (!ok) {
        return Error{ErrorCode::InvalidData, 0};
    }

    auto fs = make_unique_in<ExfatFilesystem>(out_alloc);
    fs->m_dev = &dev;
    fs->m_alloc = out_alloc;
    fs->m_bytes_per_sector_shift = bps_shift;
    fs->m_sectors_per_cluster_shift = spc_shift;
    fs->m_fat_offset_sectors = fat_off;
    fs->m_fat_length_sectors = fat_len;
    fs->m_cluster_heap_offset_sectors = heap_off;
    fs->m_cluster_count = clus_cnt;
    fs->m_root_cluster = root_clus;

    // Locate Allocation Bitmap (0x81) and Up-case Table (0x82) in root directory.
    u32 upcase_first = 0u;
    u64 upcase_len = 0u;
    u32 upcase_expected_csum = 0u;

    const u32 cb = fs->cluster_bytes();
    const u32 epc = cb / 32u;
    u32 cur = root_clus;
    for (u32 step = 0u; cur >= 2u && cur < clus_cnt + 2u && step < clus_cnt; ++step) {
        const u64 base = fs->cluster_byte_offset(cur);
        for (u32 s = 0u; s < epc; ++s) {
            u8 raw[32]{};
            const Error re = block_read_bytes(dev, base + as<u64>(s) * 32u, MutByteRef(raw, 32u));
            if (re.is_err()) return re;
            if (raw[0] == 0x00u) {
                cur = kExfatFatEoc;
                break;
            }
            if (raw[0] == kEntryBitmap && (raw[1] & 1u) == 0u) {
                fs->m_bitmap_first_cluster = r_le32(raw + 20u);
                fs->m_bitmap_length = r_le64(raw + 24u);
            } else if (raw[0] == kEntryUpcase) {
                upcase_expected_csum = r_le32(raw + 4u);
                upcase_first = r_le32(raw + 20u);
                upcase_len = r_le64(raw + 24u);
            }
        }
        if (cur >= 0xFFFFFFF8u) break;
        auto nr = fs->read_fat_entry(cur);
        if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) break;
        cur = nr.value();
    }

    if (fs->m_bitmap_first_cluster < 2u || fs->m_bitmap_length == 0u ||
        fs->m_bitmap_length > 16ULL * 1024ULL * 1024ULL) {
        return Error{ErrorCode::InvalidData, 0};
    }

    // Load Allocation Bitmap into memory.
    fs->m_bitmap = Array<u8>(out_alloc);
    fs->m_bitmap.resize(as<usize>(fs->m_bitmap_length), u8{0});
    u64 rem = fs->m_bitmap_length;
    usize off = 0u;
    cur = fs->m_bitmap_first_cluster;
    while (rem > 0u && cur >= 2u && cur < clus_cnt + 2u) {
        const usize take = (rem < as<u64>(cb)) ? as<usize>(rem) : as<usize>(cb);
        const Error re = block_read_bytes(dev, fs->cluster_byte_offset(cur),
                                          MutByteRef(fs->m_bitmap.data() + off, take));
        if (re.is_err()) return re;
        off += take;
        rem -= as<u64>(take);
        if (rem > 0u) {
            auto nr = fs->read_fat_entry(cur);
            if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) {
                cur = cur + 1u; // Bitmap may be contiguous (NoFatChain)
            } else {
                cur = nr.value();
            }
        }
    }

    // Load and verify Up-case Table (supports both compressed 0xFFFF skip runs and raw tables).
    if (upcase_first >= 2u && upcase_len > 0u && upcase_len <= 256ULL * 1024ULL) {
        Array<u8> raw_up(out_alloc);
        raw_up.resize(as<usize>(upcase_len), u8{0});
        u64 urem = upcase_len;
        usize uoff = 0u;
        cur = upcase_first;
        while (urem > 0u && cur >= 2u && cur < clus_cnt + 2u) {
            const usize take = (urem < as<u64>(cb)) ? as<usize>(urem) : as<usize>(cb);
            const Error re = block_read_bytes(dev, fs->cluster_byte_offset(cur),
                                              MutByteRef(raw_up.data() + uoff, take));
            if (re.is_err()) return re;
            uoff += take;
            urem -= as<u64>(take);
            if (urem > 0u) {
                auto nr = fs->read_fat_entry(cur);
                if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) {
                    cur = cur + 1u;
                } else {
                    cur = nr.value();
                }
            }
        }
        if (table_checksum32(ByteRef(raw_up.data(), raw_up.size())) != upcase_expected_csum) {
            return Error{ErrorCode::InvalidData, 0};
        }
        fs->m_upcase = Array<u16>(out_alloc);
        fs->m_upcase.reserve(2048u);
        usize p = 0u;
        u32 cp = 0u;
        while (p + 2u <= raw_up.size() && cp <= 0xFFFFu) {
            const u16 v = r_le16(raw_up.data() + p);
            p += 2u;
            if (v == 0xFFFFu && p + 2u <= raw_up.size()) {
                const u16 skip = r_le16(raw_up.data() + p);
                p += 2u;
                for (u16 k = 0u; k < skip && cp <= 0xFFFFu; ++k, ++cp) {
                    fs->m_upcase.push_back(as<u16>(cp));
                }
            } else {
                fs->m_upcase.push_back(v);
                ++cp;
            }
        }
    }

    return fs;
}

u64 ExfatFilesystem::cluster_byte_offset(u32 cluster) const noexcept {
    const u64 sec = as<u64>(m_cluster_heap_offset_sectors) +
                    as<u64>(cluster - 2u) * (u64{1} << m_sectors_per_cluster_shift);
    return sec * as<u64>(sector_bytes());
}

u64 ExfatFilesystem::make_inode_id(u32 dir_cluster, u32 set_start_index) const noexcept {
    return (as<u64>(dir_cluster) << 32) | as<u64>(set_start_index);
}

u16 ExfatFilesystem::upcase_unit(u16 cu) const noexcept {
    if (as<usize>(cu) < m_upcase.size()) {
        return m_upcase[cu];
    }
    return as<u16>(utf8_to_upper(cu));
}

u16 ExfatFilesystem::compute_name_hash(const u16* utf16_units, usize len) const noexcept {
    u16 hash = 0u;
    for (usize i = 0u; i < len; ++i) {
        const u16 uc = upcase_unit(utf16_units[i]);
        hash = as<u16>((((hash & 1u) != 0u) ? 0x8000u : 0u) + (hash >> 1) + (uc & 0xFFu));
        hash = as<u16>((((hash & 1u) != 0u) ? 0x8000u : 0u) + (hash >> 1) + (uc >> 8));
    }
    return hash;
}

bool ExfatFilesystem::names_equal_ci(StringRef a, StringRef b) const noexcept {
    u16 ua[256]{};
    u16 ub[256]{};
    usize la = 0u;
    usize lb = 0u;
    auto decode_ci = [](StringRef s, u16 (&out)[256], usize& len) noexcept -> bool {
        usize pos = 0u;
        len = 0u;
        while (pos < s.size()) {
            const u32 cp = utf8_decode_next(s, pos);
            if (cp <= 0xFFFFu) {
                if (len >= 255u) return false;
                out[len++] = as<u16>(cp);
            } else {
                if (len + 1u >= 255u) return false;
                const u32 adj = cp - 0x10000u;
                out[len++] = as<u16>(0xD800u + (adj >> 10));
                out[len++] = as<u16>(0xDC00u + (adj & 0x3FFu));
            }
        }
        return true;
    };
    if (!decode_ci(a, ua, la) || !decode_ci(b, ub, lb) || la != lb) return false;
    for (usize i = 0u; i < la; ++i) {
        if (upcase_unit(ua[i]) != upcase_unit(ub[i])) return false;
    }
    return true;
}

Result<u32> ExfatFilesystem::read_fat_entry(u32 cluster) noexcept {
    if (cluster < 2u || cluster >= m_cluster_count + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    u8 raw[4]{};
    const u64 off = as<u64>(m_fat_offset_sectors) * as<u64>(sector_bytes()) + as<u64>(cluster) * 4u;
    const Error e = block_read_bytes(*m_dev, off, MutByteRef(raw, 4u));
    if (e.is_err()) return e;
    return r_le32(raw);
}

Error ExfatFilesystem::write_fat_entry(u32 cluster, u32 value) noexcept {
    if (cluster < 2u || cluster >= m_cluster_count + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    u8 raw[4]{};
    w_le32(raw, value);
    const u64 off = as<u64>(m_fat_offset_sectors) * as<u64>(sector_bytes()) + as<u64>(cluster) * 4u;
    return block_write_bytes(*m_dev, off, ByteRef(raw, 4u));
}

bool ExfatFilesystem::bitmap_get(u32 cluster) const noexcept {
    if (cluster < 2u || cluster >= m_cluster_count + 2u) return true;
    const u32 bit = cluster - 2u;
    const usize byte_idx = as<usize>(bit >> 3);
    if (byte_idx >= m_bitmap.size()) return true;
    return (m_bitmap[byte_idx] & as<u8>(1u << (bit & 7u))) != 0u;
}

void ExfatFilesystem::bitmap_set(u32 cluster, bool used) noexcept {
    if (cluster < 2u || cluster >= m_cluster_count + 2u) return;
    const u32 bit = cluster - 2u;
    const usize byte_idx = as<usize>(bit >> 3);
    if (byte_idx >= m_bitmap.size()) return;
    const u8 mask = as<u8>(1u << (bit & 7u));
    if (used) {
        m_bitmap[byte_idx] |= mask;
    } else {
        m_bitmap[byte_idx] &= as<u8>(~mask);
    }
    m_bitmap_dirty = true;
}

u32 ExfatFilesystem::count_free_clusters() const noexcept {
    u32 free_clus = 0u;
    for (u32 c = 2u; c < m_cluster_count + 2u; ++c) {
        if (!bitmap_get(c)) ++free_clus;
    }
    return free_clus;
}

Error ExfatFilesystem::flush_bitmap() noexcept {
    if (!m_bitmap_dirty || m_bitmap.empty()) return Error::ok();
    const u32 cb = cluster_bytes();
    u64 rem = as<u64>(m_bitmap.size());
    usize off = 0u;
    u32 cur = m_bitmap_first_cluster;
    while (rem > 0u && cur >= 2u && cur < m_cluster_count + 2u) {
        const usize take = (rem < as<u64>(cb)) ? as<usize>(rem) : as<usize>(cb);
        const Error e = block_write_bytes(*m_dev, cluster_byte_offset(cur),
                                          ByteRef(m_bitmap.data() + off, take));
        if (e.is_err()) return e;
        off += take;
        rem -= as<u64>(take);
        if (rem > 0u) {
            auto nr = read_fat_entry(cur);
            if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) {
                cur = cur + 1u;
            } else {
                cur = nr.value();
            }
        }
    }
    m_bitmap_dirty = false;
    return Error::ok();
}

Result<u32> ExfatFilesystem::alloc_cluster(u32 hint_contiguous) noexcept {
    const u32 max_c = m_cluster_count + 2u;
    if (hint_contiguous >= 2u && hint_contiguous < max_c && !bitmap_get(hint_contiguous)) {
        bitmap_set(hint_contiguous, true);
        return hint_contiguous;
    }
    for (u32 step = 0u; step < m_cluster_count; ++step) {
        u32 cand = m_next_free_hint + step;
        if (cand >= max_c) cand = 2u + (cand - max_c);
        if (!bitmap_get(cand)) {
            bitmap_set(cand, true);
            m_next_free_hint = (cand + 1u < max_c) ? (cand + 1u) : 2u;
            return cand;
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error ExfatFilesystem::free_chain(u32 first_cluster, u64 data_len, bool no_fat_chain) noexcept {
    if (first_cluster < 2u || data_len == 0u) return Error::ok();
    const u32 cb = cluster_bytes();
    const u32 count = as<u32>((data_len + as<u64>(cb) - 1u) / as<u64>(cb));
    if (no_fat_chain) {
        for (u32 i = 0u; i < count; ++i) {
            bitmap_set(first_cluster + i, false);
        }
        return Error::ok();
    }
    u32 cur = first_cluster;
    for (u32 i = 0u; cur >= 2u && cur < m_cluster_count + 2u && i < m_cluster_count; ++i) {
        auto nr = read_fat_entry(cur);
        if (nr.is_err()) return nr.error();
        bitmap_set(cur, false);
        keel::discard(write_fat_entry(cur, 0u));
        const u32 next = nr.value();
        if (next >= 0xFFFFFFF8u || next < 2u) break;
        cur = next;
    }
    return Error::ok();
}

Error ExfatFilesystem::materialize_fat_chain(u32 first_cluster, u32 cluster_count) noexcept {
    for (u32 i = 0u; i < cluster_count; ++i) {
        const u32 cur = first_cluster + i;
        const u32 next = (i + 1u < cluster_count) ? (cur + 1u) : kExfatFatEoc;
        const Error e = write_fat_entry(cur, next);
        if (e.is_err()) return e;
    }
    return Error::ok();
}

Result<u32> ExfatFilesystem::cluster_at_index(u32 first_cluster,
                                              bool no_fat_chain,
                                              u64 data_len,
                                              u32 index) noexcept {
    if (first_cluster < 2u) return Error{ErrorCode::EndOfFile, 0};
    if (no_fat_chain) {
        const u32 cb = cluster_bytes();
        const u32 max_cnt = as<u32>((data_len + as<u64>(cb) - 1u) / as<u64>(cb));
        if (index >= max_cnt) return Error{ErrorCode::EndOfFile, 0};
        return first_cluster + index;
    }
    u32 cur = first_cluster;
    for (u32 i = 0u; i < index; ++i) {
        if (i >= m_cluster_count) return Error{ErrorCode::InvalidData, 0};
        auto nr = read_fat_entry(cur);
        if (nr.is_err()) return nr.error();
        const u32 next = nr.value();
        if (next >= 0xFFFFFFF8u || next < 2u) return Error{ErrorCode::EndOfFile, 0};
        cur = next;
    }
    return cur;
}

Error ExfatFilesystem::ensure_cluster_count(u32& first_cluster,
                                            u8& stream_flags,
                                            u64 cur_data_len,
                                            u32 want_clusters) noexcept {
    if (want_clusters == 0u) return Error::ok();
    const u32 cb = cluster_bytes();
    u32 have_clusters = 0u;
    if (first_cluster >= 2u) {
        have_clusters = (cur_data_len > 0u)
                            ? as<u32>((cur_data_len + as<u64>(cb) - 1u) / as<u64>(cb))
                            : 1u;
    }

    if (want_clusters <= have_clusters) return Error::ok();

    const u32 need_new = want_clusters - have_clusters;
    if (count_free_clusters() < need_new) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    if (first_cluster < 2u) {
        auto a_res = alloc_cluster(0u);
        if (a_res.is_err()) return a_res.error();
        first_cluster = a_res.value();
        stream_flags = kFlagAllocPossible | kFlagNoFatChain;
        const Error ze = zero_cluster(first_cluster);
        if (ze.is_err()) return ze;
        have_clusters = 1u;
    }

    if (want_clusters <= have_clusters) return Error::ok();

    bool nfc = (stream_flags & kFlagNoFatChain) != 0u;
    u32 tail = nfc ? (first_cluster + have_clusters - 1u) : first_cluster;
    if (!nfc) {
        auto t_res = cluster_at_index(first_cluster, false, cur_data_len, have_clusters - 1u);
        if (t_res.is_err()) return t_res.error();
        tail = t_res.value();
    }

    while (have_clusters < want_clusters) {
        const u32 next_contig = tail + 1u;
        if (nfc && next_contig < m_cluster_count + 2u && !bitmap_get(next_contig)) {
            // Stay in fast zero-FAT-overhead NoFatChain mode!
            bitmap_set(next_contig, true);
            const Error ze = zero_cluster(next_contig);
            if (ze.is_err()) return ze;
            tail = next_contig;
            ++have_clusters;
            continue;
        }
        if (nfc) {
            // Contiguous run blocked by a neighbor cluster: materialize into FAT chain cleanly.
            const Error me = materialize_fat_chain(first_cluster, have_clusters);
            if (me.is_err()) return me;
            nfc = false;
            stream_flags &= as<u8>(~kFlagNoFatChain);
        }
        auto a_res = alloc_cluster(next_contig);
        if (a_res.is_err()) return a_res.error();
        const u32 added = a_res.value();
        const Error ze = zero_cluster(added);
        if (ze.is_err()) return ze;
        Error we = write_fat_entry(tail, added);
        if (we.is_err()) return we;
        we = write_fat_entry(added, kExfatFatEoc);
        if (we.is_err()) return we;
        tail = added;
        ++have_clusters;
    }
    return Error::ok();
}

Error ExfatFilesystem::zero_cluster(u32 cluster) noexcept {
    const u32 cb = cluster_bytes();
    const u32 sb = sector_bytes();
    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(sb, u8{0});
    u8* sec = sec_buf.data();
    const u64 base = cluster_byte_offset(cluster);
    for (u32 off = 0u; off < cb; off += sb) {
        const Error e = block_write_bytes(*m_dev, base + off, ByteRef(sec, sb));
        if (e.is_err()) return e;
    }
    return Error::ok();
}

Error ExfatFilesystem::zero_file_range(OpenNode& node, u64 start_off, u64 byte_len) noexcept {
    if (byte_len == 0u || node.first_cluster < 2u) return Error::ok();
    const u32 cb = cluster_bytes();
    const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;
    const u32 start_cidx = as<u32>(start_off / as<u64>(cb));
    auto c_res = cluster_at_index(node.first_cluster, nfc, node.data_length, start_cidx);
    if (c_res.is_err()) return c_res.error();
    u32 cur_clus = c_res.value();

    const u32 chunk_cap = (cb < 4096u) ? cb : 4096u;
    SmallArray<u8, 512> z_buf;
    z_buf.resize(chunk_cap, u8{0});
    mem_zero(z_buf.data(), chunk_cap);

    u64 done = 0u;
    while (done < byte_len) {
        const u64 pos = start_off + done;
        const u32 in_clus = as<u32>(pos % as<u64>(cb));
        const u32 avail = cb - in_clus;
        u64 rem = byte_len - done;
        u32 take = (rem < as<u64>(avail)) ? as<u32>(rem) : avail;
        if (take > chunk_cap) take = chunk_cap;

        const Error we = block_write_bytes(*m_dev, cluster_byte_offset(cur_clus) + in_clus,
                                           ByteRef(z_buf.data(), take));
        if (we.is_err()) return we;
        done += as<u64>(take);
        if (done < byte_len && (pos + as<u64>(take)) % as<u64>(cb) == 0u) {
            if (nfc) {
                ++cur_clus;
            } else {
                auto nr = read_fat_entry(cur_clus);
                if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) {
                    return Error{ErrorCode::IoError, 0};
                }
                cur_clus = nr.value();
            }
        }
    }
    return Error::ok();
}

Result<bool> ExfatFilesystem::is_cluster_in_dir_path(StringRef dir_rel_path, u32 forbidden_cluster) noexcept {
    if (forbidden_cluster < 2u) return false;
    PathBuf norm = path_normalize_buf(dir_rel_path);
    if (m_root_cluster == forbidden_cluster) return true;
    if (norm.empty() || norm == "." || norm == "/") return false;

    StringRef cur = norm.as_ref();
    if (!cur.empty() && cur[0] == '/') cur = cur.substr(1u);
    while (!cur.empty() && cur.back() == '/') cur = cur.substr(0u, cur.size() - 1u);

    FoundEntry node{};
    node.first_cluster = m_root_cluster;
    node.file_attrs = kAttrDirectory;
    node.stream_flags = kFlagAllocPossible;
    node.data_length = 0u;

    while (!cur.empty()) {
        const usize slash = cur.find('/');
        const StringRef seg = (slash == kInvalidIndex) ? cur : cur.substr(0u, slash);
        cur = (slash == kInvalidIndex) ? StringRef{} : cur.substr(slash + 1u);
        if (seg.empty()) continue;
        const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;
        auto child_res = find_child(node.first_cluster, nfc, node.data_length, seg);
        if (child_res.is_err()) return child_res.error();
        node = child_res.value();
        if ((node.file_attrs & kAttrDirectory) == 0u) return false;
        if (node.first_cluster == forbidden_cluster) return true;
    }
    return false;
}

Error ExfatFilesystem::read_dir_slot(u32 dir_cluster, bool nfc, u64 dir_len, u32 idx, u8 out_32[32]) noexcept {
    const u32 epc = entries_per_cluster();
    const u32 cidx = idx / epc;
    const u32 slot = idx % epc;
    auto c_res = cluster_at_index(dir_cluster, nfc, dir_len, cidx);
    if (c_res.is_err()) return c_res.error();
    return block_read_bytes(*m_dev, cluster_byte_offset(c_res.value()) + as<u64>(slot) * 32u,
                            MutByteRef(out_32, 32u));
}

Error ExfatFilesystem::write_dir_slot(u32 dir_cluster, bool nfc, u64 dir_len, u32 idx, const u8 in_32[32]) noexcept {
    const u32 epc = entries_per_cluster();
    const u32 cidx = idx / epc;
    const u32 slot = idx % epc;
    auto c_res = cluster_at_index(dir_cluster, nfc, dir_len, cidx);
    if (c_res.is_err()) return c_res.error();
    return block_write_bytes(*m_dev, cluster_byte_offset(c_res.value()) + as<u64>(slot) * 32u,
                             ByteRef(in_32, 32u));
}

Error ExfatFilesystem::scan_dir(u32 dir_cluster, bool nfc, u64 dir_len,
                                FunctionRef<bool(const FoundEntry&)> cb) noexcept {
    const u32 cb_bytes = cluster_bytes();
    const u32 total_slots = (dir_len > 0u)
                                ? as<u32>(dir_len / 32u)
                                : as<u32>(m_cluster_count * (cb_bytes / 32u));
    u32 idx = 0u;
    while (idx < total_slots) {
        u8 raw0[32]{};
        const Error re = read_dir_slot(dir_cluster, nfc, dir_len, idx, raw0);
        if (re.is_err()) {
            if (re.code == ErrorCode::EndOfFile) return Error::ok();
            return re;
        }
        if (raw0[0] == 0x00u) return Error::ok();
        if (raw0[0] != kEntryFile) {
            ++idx;
            continue;
        }
        const u32 sec_cnt = raw0[1];
        if (sec_cnt < 2u || sec_cnt > 18u || idx + 1u + sec_cnt > total_slots) {
            ++idx;
            continue;
        }

        u8 raw_stream[32]{};
        if (read_dir_slot(dir_cluster, nfc, dir_len, idx + 1u, raw_stream).is_err() ||
            raw_stream[0] != kEntryStream) {
            ++idx;
            continue;
        }

        const u8 name_len = raw_stream[3];
        u16 name_units[256]{};
        usize gathered = 0u;
        bool set_ok = true;
        for (u32 k = 2u; k <= sec_cnt; ++k) {
            u8 raw_name[32]{};
            if (read_dir_slot(dir_cluster, nfc, dir_len, idx + k, raw_name).is_err() ||
                raw_name[0] != kEntryName) {
                set_ok = false;
                break;
            }
            for (usize u = 0u; u < 15u && gathered < name_len && gathered < 255u; ++u) {
                name_units[gathered++] = r_le16(raw_name + 2u + u * 2u);
            }
        }
        if (!set_ok) {
            ++idx;
            continue;
        }

        FoundEntry ent{};
        ent.dir_cluster = dir_cluster;
        ent.dir_no_fat_chain = nfc;
        ent.dir_data_len = dir_len;
        ent.set_start_index = idx;
        ent.total_slots = 1u + sec_cnt;
        ent.file_attrs = r_le16(raw0 + 4u);
        ent.modify_ts = r_le32(raw0 + 12u);
        ent.stream_flags = raw_stream[1];
        ent.valid_data_length = r_le64(raw_stream + 8u);
        ent.first_cluster = r_le32(raw_stream + 20u);
        ent.data_length = r_le64(raw_stream + 24u);
        utf16_to_utf8(name_units, gathered, ent.name);

        idx += ent.total_slots;
        if (!cb(ent)) return Error::ok();
    }
    return Error::ok();
}

Result<ExfatFilesystem::FoundEntry> ExfatFilesystem::find_child(u32 dir_cluster, bool nfc,
                                                                u64 dir_len, StringRef name) noexcept {
    FoundEntry hit{};
    bool found = false;
    const Error e = scan_dir(dir_cluster, nfc, dir_len, [&](const FoundEntry& ent) -> bool {
        if (names_equal_ci(ent.name.as_ref(), name)) {
            hit = ent;
            found = true;
            return false;
        }
        return true;
    });
    if (e.is_err()) return e;
    if (!found) return Error{ErrorCode::NotFound, 0};
    return hit;
}

Result<ExfatFilesystem::FoundEntry> ExfatFilesystem::resolve_path(StringRef rel_path) noexcept {
    PathBuf norm = path_normalize_buf(rel_path);
    if (norm.empty() || norm == "." || norm == "/") {
        FoundEntry root{};
        root.first_cluster = m_root_cluster;
        root.file_attrs = kAttrDirectory;
        root.stream_flags = kFlagAllocPossible;
        root.data_length = 0u; // Walk root via FAT chain
        root.name.assign("/");
        return root;
    }

    StringRef cur = norm.as_ref();
    if (!cur.empty() && cur[0] == '/') cur = cur.substr(1u);
    while (!cur.empty() && cur.back() == '/') cur = cur.substr(0u, cur.size() - 1u);

    FoundEntry node{};
    node.first_cluster = m_root_cluster;
    node.file_attrs = kAttrDirectory;
    node.stream_flags = kFlagAllocPossible;
    node.data_length = 0u;

    while (!cur.empty()) {
        if ((node.file_attrs & kAttrDirectory) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        const usize slash = cur.find('/');
        const StringRef seg = (slash == kInvalidIndex) ? cur : cur.substr(0u, slash);
        cur = (slash == kInvalidIndex) ? StringRef{} : cur.substr(slash + 1u);
        if (seg.empty()) continue;
        const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;
        auto child_res = find_child(node.first_cluster, nfc, node.data_length, seg);
        if (child_res.is_err()) return child_res.error();
        node = child_res.value();
    }
    return node;
}

Error ExfatFilesystem::resolve_parent(StringRef rel_path,
                                      FoundEntry& out_parent,
                                      StringRef& out_name) noexcept {
    const StringRef base = path_basename(rel_path);
    if (base.empty() || base == "/" || base == "." || base == "..") {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    StringRef dir = path_dirname(rel_path);
    if (dir == ".") dir = "/";
    auto p_res = resolve_path(dir);
    if (p_res.is_err()) return p_res.error();
    if ((p_res.value().file_attrs & kAttrDirectory) == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    out_parent = p_res.value();
    out_name = base;
    return Error::ok();
}

Error ExfatFilesystem::update_parent_dir_size(const FoundEntry& parent, u64 new_len, u8 new_flags) noexcept {
    if (parent.dir_cluster == 0u) return Error::ok(); // Root dir
    u8 raw[32]{};
    Error e = read_dir_slot(parent.dir_cluster, parent.dir_no_fat_chain, parent.dir_data_len,
                            parent.set_start_index + 1u, raw);
    if (e.is_err()) return e;
    raw[1] = new_flags;
    w_le64(raw + 8u, new_len);
    w_le64(raw + 24u, new_len);
    e = write_dir_slot(parent.dir_cluster, parent.dir_no_fat_chain, parent.dir_data_len,
                       parent.set_start_index + 1u, raw);
    if (e.is_err()) return e;

    const u32 set_bytes = parent.total_slots * 32u;
    SmallArray<u8, 256> set_arr;
    set_arr.resize(set_bytes, u8{0});
    u8* set_buf = set_arr.data();
    for (u32 k = 0u; k < parent.total_slots; ++k) {
        e = read_dir_slot(parent.dir_cluster, parent.dir_no_fat_chain, parent.dir_data_len,
                          parent.set_start_index + k, set_buf + k * 32u);
        if (e.is_err()) return e;
    }
    const u16 csum = entry_set_checksum16(set_buf, set_bytes);
    w_le16(set_buf + 2u, csum);
    return write_dir_slot(parent.dir_cluster, parent.dir_no_fat_chain, parent.dir_data_len,
                          parent.set_start_index, set_buf);
}

Error ExfatFilesystem::find_or_grow_dir_slots(FoundEntry& parent, u32 needed, u32& out_start_idx) noexcept {
    const u32 cb = cluster_bytes();
    const u32 epc = cb / 32u;
    const bool is_root = (parent.dir_cluster == 0u);
    const bool nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;

    u32 max_slots = is_root ? (m_cluster_count * epc) : as<u32>(parent.data_length / 32u);
    u32 run_start = 0u;
    u32 run_len = 0u;
    u32 scanned_slots = 0u;

    for (u32 idx = 0u; idx < max_slots; ++idx) {
        u8 raw[32]{};
        const Error re = read_dir_slot(parent.first_cluster, nfc, parent.data_length, idx, raw);
        if (re.is_err()) {
            if (re.code == ErrorCode::EndOfFile) break;
            return re;
        }
        scanned_slots = idx + 1u;
        if (raw[0] == 0x00u || (raw[0] & 0x80u) == 0u) {
            if (run_len == 0u) run_start = idx;
            ++run_len;
            if (run_len >= needed) {
                out_start_idx = run_start;
                return Error::ok();
            }
        } else {
            run_len = 0u;
        }
    }

    // Grow directory by one or more clusters.
    const u32 cur_clusters = (scanned_slots + epc - 1u) / epc;
    const u32 start_out = (run_len > 0u) ? run_start : scanned_slots;
    const u32 total_needed_slots = start_out + needed;
    const u32 want_clusters = (total_needed_slots + epc - 1u) / epc;

    Error e = ensure_cluster_count(parent.first_cluster, parent.stream_flags,
                                   is_root ? (as<u64>(cur_clusters) * as<u64>(cb)) : parent.data_length,
                                   want_clusters);
    if (e.is_err()) return e;
    const bool new_nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;
    const u64 new_len = as<u64>(want_clusters) * as<u64>(cb);
    if (!is_root) {
        parent.data_length = new_len;
        e = update_parent_dir_size(parent, new_len, parent.stream_flags);
        if (e.is_err()) return e;
        // Keep all already-open sibling nodes coherent with parent directory growth/fragmentation!
        for (usize i = 0u; i < kMaxOpenNodes; ++i) {
            if (m_nodes[i].active && m_nodes[i].dir_cluster == parent.first_cluster) {
                m_nodes[i].dir_no_fat_chain = new_nfc;
                m_nodes[i].dir_data_len = new_len;
            }
        }
    }
    out_start_idx = start_out;
    return Error::ok();
}

Error ExfatFilesystem::write_entry_set(u32 dir_cluster, bool nfc, u64 dir_len, u32 start_idx,
                                       StringRef name, u16 attrs, u8 stream_flags,
                                       u32 first_cluster, u64 data_len, u32 modify_ts,
                                       FoundEntry& out_entry) noexcept {
    u16 utf16_units[256]{};
    usize name_len = 0u;
    if (!encode_utf16_filename(name, utf16_units, name_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 name_entries = as<u32>((name_len + 14u) / 15u);
    const u32 total_slots = 2u + name_entries;
    const usize set_bytes = as<usize>(total_slots) * 32u;

    SmallArray<u8, 256> set_arr;
    set_arr.resize(set_bytes, u8{0});
    u8* set_buf = set_arr.data();

    // 0x85 File Entry
    u8* f = set_buf + 0u;
    f[0] = kEntryFile;
    f[1] = as<u8>(1u + name_entries);
    w_le16(f + 4u, attrs);
    w_le32(f + 8u, modify_ts);
    w_le32(f + 12u, modify_ts);
    w_le32(f + 16u, modify_ts);

    // 0xC0 Stream Extension
    u8* st = set_buf + 32u;
    st[0] = kEntryStream;
    st[1] = stream_flags;
    st[3] = as<u8>(name_len);
    w_le16(st + 4u, compute_name_hash(utf16_units, name_len));
    w_le64(st + 8u, data_len);
    w_le32(st + 20u, first_cluster);
    w_le64(st + 24u, data_len);

    // 0xC1 File Name Entries
    for (u32 i = 0u; i < name_entries; ++i) {
        u8* nm = set_buf + as<usize>(2u + i) * 32u;
        nm[0] = kEntryName;
        nm[1] = 0u;
        const usize base = as<usize>(i) * 15u;
        for (usize u = 0u; u < 15u && base + u < name_len; ++u) {
            w_le16(nm + 2u + u * 2u, utf16_units[base + u]);
        }
    }

    const u16 csum = entry_set_checksum16(set_buf, set_bytes);
    w_le16(f + 2u, csum);

    for (u32 k = 0u; k < total_slots; ++k) {
        const Error we = write_dir_slot(dir_cluster, nfc, dir_len, start_idx + k, set_buf + k * 32u);
        if (we.is_err()) return we;
    }

    out_entry.dir_cluster = dir_cluster;
    out_entry.dir_no_fat_chain = nfc;
    out_entry.dir_data_len = dir_len;
    out_entry.set_start_index = start_idx;
    out_entry.total_slots = total_slots;
    out_entry.first_cluster = first_cluster;
    out_entry.data_length = data_len;
    out_entry.valid_data_length = data_len;
    out_entry.file_attrs = attrs;
    out_entry.stream_flags = stream_flags;
    out_entry.modify_ts = modify_ts;
    out_entry.name.assign(name);
    return Error::ok();
}

Error ExfatFilesystem::delete_entry_set(const FoundEntry& ent) noexcept {
    u8 raw[32]{};
    for (u32 k = 0u; k < ent.total_slots; ++k) {
        const Error re = read_dir_slot(ent.dir_cluster, ent.dir_no_fat_chain, ent.dir_data_len,
                                       ent.set_start_index + k, raw);
        if (re.is_err()) return re;
        raw[0] &= 0x7Fu; // Clear InUse bit
        const Error we = write_dir_slot(ent.dir_cluster, ent.dir_no_fat_chain, ent.dir_data_len,
                                        ent.set_start_index + k, raw);
        if (we.is_err()) return we;
    }
    return Error::ok();
}

Error ExfatFilesystem::sync_node_metadata(OpenNode& node) noexcept {
    if (!node.dirty) return Error::ok();
    const u32 set_bytes = node.total_slots * 32u;
    SmallArray<u8, 256> set_arr;
    set_arr.resize(set_bytes, u8{0});
    u8* set_buf = set_arr.data();

    for (u32 k = 0u; k < node.total_slots; ++k) {
        const Error re = read_dir_slot(node.dir_cluster, node.dir_no_fat_chain, node.dir_data_len,
                                       node.set_start_index + k, set_buf + k * 32u);
        if (re.is_err()) return re;
    }

    const u32 ts = encode_exfat_ts(node.mtime_ns);
    w_le32(set_buf + 12u, ts);
    u8* st = set_buf + 32u;
    st[1] = node.stream_flags;
    const u64 vdl = (node.valid_data_length <= node.data_length) ? node.valid_data_length : node.data_length;
    w_le64(st + 8u, vdl);
    w_le32(st + 20u, node.first_cluster);
    w_le64(st + 24u, node.data_length);
    w_le16(set_buf + 2u, entry_set_checksum16(set_buf, set_bytes));

    Error e = write_dir_slot(node.dir_cluster, node.dir_no_fat_chain, node.dir_data_len,
                             node.set_start_index, set_buf);
    if (e.is_err()) return e;
    e = write_dir_slot(node.dir_cluster, node.dir_no_fat_chain, node.dir_data_len,
                       node.set_start_index + 1u, st);
    if (e.is_ok()) node.dirty = false;
    return e;
}

bool ExfatFilesystem::is_entry_open(u32 dir_cluster, u32 set_start_index) const noexcept {
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == dir_cluster &&
            m_nodes[i].set_start_index == set_start_index) {
            return true;
        }
    }
    return false;
}

ExfatFilesystem::OpenNode* ExfatFilesystem::find_open_node(u32 dir_cluster, u32 set_start_index) noexcept {
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == dir_cluster &&
            m_nodes[i].set_start_index == set_start_index) {
            return &m_nodes[i];
        }
    }
    return nullptr;
}

bool ExfatFilesystem::is_dir_empty(const FoundEntry& dir) noexcept {
    bool any = false;
    const bool nfc = (dir.stream_flags & kFlagNoFatChain) != 0u;
    keel::discard(scan_dir(dir.first_cluster, nfc, dir.data_length, [&](const FoundEntry&) -> bool {
        any = true;
        return false;
    }));
    return !any;
}

Result<FsNodeInfo> ExfatFilesystem::stat(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& e = res.value();
    FsNodeInfo info{};
    info.is_dir = (e.file_attrs & kAttrDirectory) != 0u;
    info.is_file = !info.is_dir;
    info.inode_id = info.is_dir ? as<u64>(e.first_cluster) : make_inode_id(e.dir_cluster, e.set_start_index);
    if (info.is_dir) {
        info.size = 0u;
        info.mtime_ns = decode_exfat_ts(e.modify_ts);
    } else if (OpenNode* on = find_open_node(e.dir_cluster, e.set_start_index)) {
        info.size = on->data_length;
        info.mtime_ns = on->mtime_ns;
    } else {
        info.size = e.data_length;
        info.mtime_ns = decode_exfat_ts(e.modify_ts);
    }
    return info;
}

Result<FsSpaceInfo> ExfatFilesystem::disk_space() noexcept {
    LockGuard<Mutex> lk(m_mu);
    const u32 free_clus = count_free_clusters();
    const u64 cb = as<u64>(cluster_bytes());
    return FsSpaceInfo{
        as<u64>(m_cluster_count) * cb,
        as<u64>(free_clus) * cb,
        as<u64>(free_clus) * cb,
    };
}

Error ExfatFilesystem::read_dir(StringRef rel_path, FunctionRef<bool(const FsDirItem&)> cb) noexcept {
    struct OwnedDirItem {
        String name;
        bool is_dir = false;
        bool is_file = false;
        u64 size = 0u;
        i64 mtime_ns = 0;
    };
    SmallArray<OwnedDirItem, 16> items;
    {
        LockGuard<Mutex> lk(m_mu);
        auto res = resolve_path(rel_path);
        if (res.is_err()) return res.error();
        const FoundEntry& dir = res.value();
        if ((dir.file_attrs & kAttrDirectory) == 0u) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const bool nfc = (dir.stream_flags & kFlagNoFatChain) != 0u;
        const Error se = scan_dir(dir.first_cluster, nfc, dir.data_length, [&](const FoundEntry& e) -> bool {
            OwnedDirItem item{};
            item.name = String::from(e.name.as_ref());
            item.is_dir = (e.file_attrs & kAttrDirectory) != 0u;
            item.is_file = !item.is_dir;
            if (item.is_dir) {
                item.size = 0u;
                item.mtime_ns = decode_exfat_ts(e.modify_ts);
            } else if (OpenNode* on = find_open_node(e.dir_cluster, e.set_start_index)) {
                item.size = on->data_length;
                item.mtime_ns = on->mtime_ns;
            } else {
                item.size = e.data_length;
                item.mtime_ns = decode_exfat_ts(e.modify_ts);
            }
            items.push_back(keel::move(item));
            return true;
        });
        if (se.is_err()) return se;
    }

    if (!cb) return Error::ok();
    for (usize i = 0u; i < items.size(); ++i) {
        FsDirItem item{};
        item.name = items[i].name.as_ref();
        item.is_dir = items[i].is_dir;
        item.is_file = items[i].is_file;
        item.size = items[i].size;
        item.mtime_ns = items[i].mtime_ns;
        if (!cb(item)) break;
    }
    return Error::ok();
}

Error ExfatFilesystem::create_dir(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    FoundEntry parent{};
    StringRef name{};
    Error err = resolve_parent(rel_path, parent, name);
    if (err.is_err()) return err;
    u16 utf16_units[256]{};
    usize name_len = 0u;
    if (!encode_utf16_filename(name, utf16_units, name_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const bool p_nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;
    if (find_child(parent.first_cluster, p_nfc, parent.data_length, name).is_ok()) {
        return Error{ErrorCode::AlreadyExists, 0};
    }

    auto clus_res = alloc_cluster(0u);
    if (clus_res.is_err()) return clus_res.error();
    const u32 new_clus = clus_res.value();
    err = zero_cluster(new_clus);
    if (err.is_err()) {
        bitmap_set(new_clus, false);
        return err;
    }

    const u32 needed = 2u + as<u32>((name_len + 14u) / 15u);
    u32 start_idx = 0u;
    err = find_or_grow_dir_slots(parent, needed, start_idx);
    if (err.is_err()) {
        bitmap_set(new_clus, false);
        return err;
    }

    FoundEntry created{};
    const bool new_p_nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;
    err = write_entry_set(parent.first_cluster, new_p_nfc, parent.data_length, start_idx,
                          name, kAttrDirectory, kFlagAllocPossible | kFlagNoFatChain,
                          new_clus, as<u64>(cluster_bytes()), encode_exfat_ts(wall_clock_ns()), created);
    if (err.is_err()) {
        bitmap_set(new_clus, false);
        return err;
    }
    return flush_bitmap();
}

Error ExfatFilesystem::remove(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& ent = res.value();
    if (ent.dir_cluster == 0u) return Error{ErrorCode::PermissionDenied, 0};
    if ((ent.file_attrs & kAttrDirectory) != 0u) {
        if (!is_dir_empty(ent)) return Error{ErrorCode::InvalidArgument, 0};
    } else if (is_entry_open(ent.dir_cluster, ent.set_start_index)) {
        return Error{ErrorCode::WouldBlock, 0};
    }

    Error err = delete_entry_set(ent);
    if (err.is_err()) return err;
    const bool nfc = (ent.stream_flags & kFlagNoFatChain) != 0u;
    err = free_chain(ent.first_cluster, ent.data_length, nfc);
    if (err.is_err()) return err;
    return flush_bitmap();
}

Error ExfatFilesystem::rename(StringRef from_rel, StringRef to_rel) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto src_res = resolve_path(from_rel);
    if (src_res.is_err()) return src_res.error();
    const FoundEntry src = src_res.value();
    if (src.dir_cluster == 0u) return Error{ErrorCode::PermissionDenied, 0};

    FoundEntry dst_parent{};
    StringRef dst_name{};
    Error err = resolve_parent(to_rel, dst_parent, dst_name);
    if (err.is_err()) return err;
    u16 utf16_units[256]{};
    usize name_len = 0u;
    if (!encode_utf16_filename(dst_name, utf16_units, name_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    if ((src.file_attrs & kAttrDirectory) != 0u && src.first_cluster >= 2u) {
        StringRef dst_dir = path_dirname(to_rel);
        if (dst_dir == ".") dst_dir = "/";
        auto cyc_res = is_cluster_in_dir_path(dst_dir, src.first_cluster);
        if (cyc_res.is_err()) return cyc_res.error();
        if (cyc_res.value()) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    }

    const bool p_nfc = (dst_parent.stream_flags & kFlagNoFatChain) != 0u;
    auto ex_res = find_child(dst_parent.first_cluster, p_nfc, dst_parent.data_length, dst_name);
    if (ex_res.is_ok()) {
        const FoundEntry& ex = ex_res.value();
        if (ex.dir_cluster == src.dir_cluster && ex.set_start_index == src.set_start_index) {
            return Error::ok();
        }
        if ((ex.file_attrs & kAttrDirectory) != 0u || is_entry_open(ex.dir_cluster, ex.set_start_index)) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        err = delete_entry_set(ex);
        if (err.is_err()) return err;
        err = free_chain(ex.first_cluster, ex.data_length, (ex.stream_flags & kFlagNoFatChain) != 0u);
        if (err.is_err()) return err;
    }

    OpenNode* on = find_open_node(src.dir_cluster, src.set_start_index);
    const u32 live_clus = on ? on->first_cluster : src.first_cluster;
    const u64 live_len = on ? on->data_length : src.data_length;
    const u8 live_flags = on ? on->stream_flags : src.stream_flags;

    const u32 needed = 2u + as<u32>((name_len + 14u) / 15u);
    u32 start_idx = 0u;
    err = find_or_grow_dir_slots(dst_parent, needed, start_idx);
    if (err.is_err()) return err;

    FoundEntry created{};
    const bool new_p_nfc = (dst_parent.stream_flags & kFlagNoFatChain) != 0u;
    err = write_entry_set(dst_parent.first_cluster, new_p_nfc, dst_parent.data_length, start_idx,
                          dst_name, src.file_attrs, live_flags, live_clus, live_len,
                          src.modify_ts, created);
    if (err.is_err()) return err;
    err = delete_entry_set(src);
    if (err.is_err()) return err;

    if (on) {
        on->dir_cluster = created.dir_cluster;
        on->dir_no_fat_chain = created.dir_no_fat_chain;
        on->dir_data_len = created.dir_data_len;
        on->set_start_index = created.set_start_index;
        on->total_slots = created.total_slots;
        on->dirty = false;
    }
    return flush_bitmap();
}

Error ExfatFilesystem::set_mtime_ns(StringRef rel_path, i64 mtime_ns) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& e = res.value();
    if (e.dir_cluster == 0u) return Error::ok();
    if (OpenNode* on = find_open_node(e.dir_cluster, e.set_start_index)) {
        on->mtime_ns = mtime_ns;
        on->dirty = true;
        return sync_node_metadata(*on);
    }
    OpenNode tmp{};
    tmp.dir_cluster = e.dir_cluster;
    tmp.dir_no_fat_chain = e.dir_no_fat_chain;
    tmp.dir_data_len = e.dir_data_len;
    tmp.set_start_index = e.set_start_index;
    tmp.total_slots = e.total_slots;
    tmp.first_cluster = e.first_cluster;
    tmp.data_length = e.data_length;
    tmp.valid_data_length = (e.valid_data_length <= e.data_length) ? e.valid_data_length : e.data_length;
    tmp.stream_flags = e.stream_flags;
    tmp.mtime_ns = mtime_ns;
    tmp.dirty = true;
    return sync_node_metadata(tmp);
}

Result<i64> ExfatFilesystem::open_file(StringRef rel_path, FsOpenFlags flags, FsNodeInfo& out_info) noexcept {
    if (!flags.read && !flags.write) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if ((flags.create || flags.truncate || flags.append) && !flags.write) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    FoundEntry parent{};
    StringRef name{};
    Error err = resolve_parent(rel_path, parent, name);
    if (err.is_err()) return err;

    const bool p_nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;
    FoundEntry ent{};
    auto find_res = find_child(parent.first_cluster, p_nfc, parent.data_length, name);
    if (find_res.is_ok()) {
        if (flags.exclusive && flags.create) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        ent = find_res.value();
        if ((ent.file_attrs & kAttrDirectory) != 0u) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    } else if (find_res.error().code == ErrorCode::NotFound && flags.create) {
        u16 utf16_units[256]{};
        usize name_len = 0u;
        if (!encode_utf16_filename(name, utf16_units, name_len)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const u32 needed = 2u + as<u32>((name_len + 14u) / 15u);
        u32 start_idx = 0u;
        err = find_or_grow_dir_slots(parent, needed, start_idx);
        if (err.is_err()) return err;
        const bool new_p_nfc = (parent.stream_flags & kFlagNoFatChain) != 0u;
        err = write_entry_set(parent.first_cluster, new_p_nfc, parent.data_length, start_idx,
                              name, kAttrArchive, kFlagAllocPossible | kFlagNoFatChain,
                              0u, 0u, encode_exfat_ts(wall_clock_ns()), ent);
        if (err.is_err()) return err;
    } else {
        return find_res.error();
    }

    u32 node_idx = as<u32>(kMaxOpenNodes);
    for (u32 i = 0u; i < as<u32>(kMaxOpenNodes); ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == ent.dir_cluster &&
            m_nodes[i].set_start_index == ent.set_start_index) {
            node_idx = i;
            break;
        }
    }
    if (node_idx == as<u32>(kMaxOpenNodes)) {
        for (u32 i = 0u; i < as<u32>(kMaxOpenNodes); ++i) {
            if (!m_nodes[i].active) {
                node_idx = i;
                m_nodes[i] = OpenNode{};
                m_nodes[i].active = true;
                m_nodes[i].dir_cluster = ent.dir_cluster;
                m_nodes[i].dir_no_fat_chain = ent.dir_no_fat_chain;
                m_nodes[i].dir_data_len = ent.dir_data_len;
                m_nodes[i].set_start_index = ent.set_start_index;
                m_nodes[i].total_slots = ent.total_slots;
                m_nodes[i].first_cluster = ent.first_cluster;
                m_nodes[i].data_length = ent.data_length;
                m_nodes[i].valid_data_length =
                    (ent.valid_data_length <= ent.data_length) ? ent.valid_data_length : ent.data_length;
                m_nodes[i].stream_flags = ent.stream_flags;
                m_nodes[i].mtime_ns = decode_exfat_ts(ent.modify_ts);
                break;
            }
        }
    }
    if (node_idx == as<u32>(kMaxOpenNodes)) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    u32 h_idx = as<u32>(kMaxHandles);
    for (u32 i = 0u; i < as<u32>(kMaxHandles); ++i) {
        if (!m_handles[i].active) {
            h_idx = i;
            break;
        }
    }
    if (h_idx == as<u32>(kMaxHandles)) {
        if (m_nodes[node_idx].ref_count == 0u) m_nodes[node_idx].active = false;
        return Error{ErrorCode::OutOfRange, 0};
    }

    OpenNode& node = m_nodes[node_idx];
    ++node.ref_count;
    m_handles[h_idx] = OpenHandle{true, flags.read, flags.write, node_idx};

    if (flags.truncate && flags.write && node.data_length > 0u) {
        const Error tr_err = resize_file_locked(as<i64>(h_idx + 1u), 0u);
        if (tr_err.is_err()) {
            keel::discard(close_file_locked(as<i64>(h_idx + 1u)));
            return tr_err;
        }
    }

    out_info.inode_id = make_inode_id(node.dir_cluster, node.set_start_index);
    out_info.size = node.data_length;
    out_info.mtime_ns = node.mtime_ns;
    out_info.is_file = true;
    out_info.is_dir = false;
    return as<i64>(h_idx + 1u);
}

Error ExfatFilesystem::close_file_locked(i64 fs_handle) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];
    h = OpenHandle{};
    Error err = sync_node_metadata(node);
    const Error bm_err = flush_bitmap();
    if (err.is_ok() && bm_err.is_err()) err = bm_err;
    if (node.ref_count > 0u) --node.ref_count;
    if (node.ref_count == 0u) node = OpenNode{};
    return err;
}

Error ExfatFilesystem::close_file(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return close_file_locked(fs_handle);
}

Result<usize> ExfatFilesystem::pread_file(i64 fs_handle, u64 offset, MutByteRef dst) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.readable) return Error{ErrorCode::InvalidArgument, 0};
    const OpenNode& node = m_nodes[h.node_idx];
    if (dst.empty() || offset >= node.data_length) {
        return usize{0};
    }

    const u64 rem_file = node.data_length - offset;
    const usize want = (as<u64>(dst.size()) < rem_file) ? dst.size() : as<usize>(rem_file);
    if (node.first_cluster < 2u || offset >= node.valid_data_length) {
        mem_zero(dst.data(), want);
        return want;
    }

    const u64 rem_valid = node.valid_data_length - offset;
    const usize phys_want = (as<u64>(want) < rem_valid) ? want : as<usize>(rem_valid);

    const u32 cb = cluster_bytes();
    const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;
    usize done = 0u;
    u32 cur_cidx = as<u32>(offset / as<u64>(cb));
    auto c_res = cluster_at_index(node.first_cluster, nfc, node.data_length, cur_cidx);
    if (c_res.is_err()) return c_res.error();
    u32 cur_clus = c_res.value();

    while (done < phys_want) {
        const u64 pos = offset + as<u64>(done);
        const u32 in_clus = as<u32>(pos % as<u64>(cb));
        const u32 avail = cb - in_clus;
        const usize take = ((phys_want - done) < as<usize>(avail)) ? (phys_want - done) : as<usize>(avail);

        const Error re = block_read_bytes(*m_dev, cluster_byte_offset(cur_clus) + in_clus,
                                          MutByteRef(dst.data() + done, take));
        if (re.is_err()) return re;
        done += take;
        if (done < phys_want) {
            if (nfc) {
                ++cur_clus;
            } else {
                auto nr = read_fat_entry(cur_clus);
                if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) break;
                cur_clus = nr.value();
            }
        }
    }
    if (done < want && done == phys_want) {
        mem_zero(dst.data() + done, want - done);
        return want;
    }
    return done;
}

Result<usize> ExfatFilesystem::pwrite_file_locked(i64 fs_handle, u64 offset, ByteRef src) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];
    if (src.empty()) return usize{0};
    if (as<u64>(src.size()) > Limits<u64>::kMax - offset) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u32 cb = cluster_bytes();
    const u64 new_end = offset + as<u64>(src.size());
    const u32 want_clusters = as<u32>((new_end + as<u64>(cb) - 1u) / as<u64>(cb));
    const Error ge = ensure_cluster_count(node.first_cluster, node.stream_flags, node.data_length, want_clusters);
    if (ge.is_err()) return ge;

    if (new_end > node.data_length) {
        node.data_length = new_end;
    }

    if (offset > node.valid_data_length) {
        const Error ze = zero_file_range(node, node.valid_data_length, offset - node.valid_data_length);
        if (ze.is_err()) return ze;
    }

    const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;
    const u32 start_cidx = as<u32>(offset / as<u64>(cb));
    auto c_res = cluster_at_index(node.first_cluster, nfc, node.data_length, start_cidx);
    if (c_res.is_err()) return c_res.error();
    u32 cur_clus = c_res.value();

    usize done = 0u;
    while (done < src.size()) {
        const u64 pos = offset + as<u64>(done);
        const u32 in_clus = as<u32>(pos % as<u64>(cb));
        const u32 avail = cb - in_clus;
        const usize take = ((src.size() - done) < as<usize>(avail)) ? (src.size() - done) : as<usize>(avail);

        const Error we = block_write_bytes(*m_dev, cluster_byte_offset(cur_clus) + in_clus,
                                           ByteRef(src.data() + done, take));
        if (we.is_err()) return we;
        done += take;
        if (done < src.size()) {
            if (nfc) {
                ++cur_clus;
            } else {
                auto nr = read_fat_entry(cur_clus);
                if (nr.is_err() || nr.value() >= 0xFFFFFFF8u || nr.value() < 2u) {
                    return Error{ErrorCode::IoError, 0};
                }
                cur_clus = nr.value();
            }
        }
    }

    if (new_end > node.valid_data_length) {
        node.valid_data_length = new_end;
    }
    node.mtime_ns = wall_clock_ns();
    node.dirty = true;
    return done;
}

Result<usize> ExfatFilesystem::pwrite_file(i64 fs_handle, u64 offset, ByteRef src) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return pwrite_file_locked(fs_handle, offset, src);
}

Result<usize> ExfatFilesystem::append_file(i64 fs_handle, ByteRef src, u64& out_new_end) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    const u64 start = m_nodes[h.node_idx].data_length;
    auto res = pwrite_file_locked(fs_handle, start, src);
    if (res.is_ok()) {
        out_new_end = m_nodes[h.node_idx].data_length;
    }
    return res;
}

Result<u64> ExfatFilesystem::file_size(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    return m_nodes[h.node_idx].data_length;
}

Error ExfatFilesystem::resize_file_locked(i64 fs_handle, u64 new_size) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];

    const u32 cb = cluster_bytes();
    const bool nfc = (node.stream_flags & kFlagNoFatChain) != 0u;

    if (new_size == 0u) {
        if (node.first_cluster >= 2u) {
            const Error fe = free_chain(node.first_cluster, node.data_length, nfc);
            if (fe.is_err()) return fe;
            node.first_cluster = 0u;
            node.stream_flags = kFlagAllocPossible | kFlagNoFatChain;
        }
        node.data_length = 0u;
        node.valid_data_length = 0u;
    } else if (new_size > node.data_length) {
        const u32 want_clusters = as<u32>((new_size + as<u64>(cb) - 1u) / as<u64>(cb));
        const Error ge = ensure_cluster_count(node.first_cluster, node.stream_flags, node.data_length, want_clusters);
        if (ge.is_err()) return ge;
        const u64 old_valid = node.valid_data_length;
        node.data_length = new_size;
        if (new_size > old_valid) {
            const Error ze = zero_file_range(node, old_valid, new_size - old_valid);
            if (ze.is_err()) return ze;
        }
        node.valid_data_length = new_size;
    } else if (new_size < node.data_length && node.first_cluster >= 2u) {
        const u32 keep_cnt = as<u32>((new_size + as<u64>(cb) - 1u) / as<u64>(cb));
        const u32 old_cnt = as<u32>((node.data_length + as<u64>(cb) - 1u) / as<u64>(cb));
        if (keep_cnt < old_cnt) {
            if (nfc) {
                for (u32 i = keep_cnt; i < old_cnt; ++i) {
                    bitmap_set(node.first_cluster + i, false);
                }
            } else {
                auto lr = cluster_at_index(node.first_cluster, false, node.data_length, keep_cnt - 1u);
                if (lr.is_ok()) {
                    const u32 last = lr.value();
                    auto nr = read_fat_entry(last);
                    if (nr.is_ok() && nr.value() >= 2u && nr.value() < 0xFFFFFFF8u) {
                        keel::discard(write_fat_entry(last, kExfatFatEoc));
                        keel::discard(free_chain(nr.value(), node.data_length, false));
                    }
                }
            }
        }
        node.data_length = new_size;
        if (node.valid_data_length > new_size) {
            node.valid_data_length = new_size;
        }
    } else {
        node.data_length = new_size;
        if (node.valid_data_length > new_size) {
            node.valid_data_length = new_size;
        }
    }

    node.mtime_ns = wall_clock_ns();
    node.dirty = true;
    const Error se = sync_node_metadata(node);
    if (se.is_err()) return se;
    return flush_bitmap();
}

Error ExfatFilesystem::resize_file(i64 fs_handle, u64 new_size) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return resize_file_locked(fs_handle, new_size);
}

Error ExfatFilesystem::flush_file(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    Error e = sync_node_metadata(m_nodes[h.node_idx]);
    if (e.is_err()) return e;
    e = flush_bitmap();
    if (e.is_err()) return e;
    return m_dev->flush();
}

Error ExfatFilesystem::sync() noexcept {
    LockGuard<Mutex> lk(m_mu);
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dirty) {
            const Error e = sync_node_metadata(m_nodes[i]);
            if (e.is_err()) return e;
        }
    }
    const Error bm_err = flush_bitmap();
    if (bm_err.is_err()) return bm_err;
    return m_dev ? m_dev->flush() : Error::ok();
}

} // namespace keel::bare
