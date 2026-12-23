#include "keel/bare/fat32.h"
#include "keel/bare/block_cache.h"
#include "keel/calendar.h"
#include "keel/fs.h"
#include "keel/memory.h"
#include "keel/small_array.h"
#include "keel/time.h"
#include "keel/utf8.h"

namespace keel::bare {

namespace {

constexpr u8 kAttrVolumeId = 0x08u;
constexpr u8 kAttrDirectory = 0x10u;
constexpr u8 kAttrArchive = 0x20u;
constexpr u8 kAttrLfn = 0x0Fu;

constexpr u32 kFatEoc = 0x0FFFFFFFu;
constexpr u32 kFatEocMin = 0x0FFFFFF8u;
constexpr u32 kFatMask = 0x0FFFFFFFu;
constexpr u32 kFatReservedMask = 0xF0000000u;

[[nodiscard]] u16 r_le16(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8));
}

[[nodiscard]] u32 r_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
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

[[nodiscard]] bool is_pow2_u32(u32 v) noexcept {
    return v > 0u && (v & (v - 1u)) == 0u;
}

[[nodiscard]] u8 lfn_checksum(const u8 short11[11]) noexcept {
    u8 sum = 0u;
    for (usize i = 0u; i < 11u; ++i) {
        sum = as<u8>((((sum & 1u) != 0u) ? 0x80u : 0u) + (sum >> 1) + short11[i]);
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

void extract_lfn_chunk(const u8 ent[32], u16 out13[13]) noexcept {
    static constexpr u8 kOffsets[13] = {1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u, 20u, 22u, 24u, 28u, 30u};
    for (usize i = 0u; i < 13u; ++i) {
        out13[i] = r_le16(ent + kOffsets[i]);
    }
}

void store_lfn_chunk(u8 ent[32], const u16* src, usize src_len, usize base_idx, u8 seq_byte, u8 checksum) noexcept {
    static constexpr u8 kOffsets[13] = {1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u, 20u, 22u, 24u, 28u, 30u};
    mem_zero(ent, 32u);
    ent[0] = seq_byte;
    ent[11] = kAttrLfn;
    ent[12] = 0u;
    ent[13] = checksum;
    w_le16(ent + 26u, 0u);
    bool ended = false;
    for (usize i = 0u; i < 13u; ++i) {
        const usize idx = base_idx + i;
        u16 val = 0xFFFFu;
        if (idx < src_len) {
            val = src[idx];
        } else if (!ended) {
            val = 0x0000u;
            ended = true;
        }
        w_le16(ent + kOffsets[i], val);
    }
}

void decode_short_name(const u8 raw11[11], u8 nt_res, FixedString<256>& out) noexcept {
    out.clear();
    const bool lower_base = (nt_res & 0x08u) != 0u;
    const bool lower_ext = (nt_res & 0x10u) != 0u;
    usize base_len = 8u;
    while (base_len > 0u && raw11[base_len - 1u] == ' ') --base_len;
    for (usize i = 0u; i < base_len; ++i) {
        char c = as<char>(raw11[i]);
        if (i == 0u && as<u8>(c) == 0x05u) c = as<char>(0xE5u);
        if (lower_base) c = to_ascii_lower(c);
        keel::discard(out.try_push_back(c));
    }
    usize ext_len = 3u;
    while (ext_len > 0u && raw11[8u + ext_len - 1u] == ' ') --ext_len;
    if (ext_len > 0u) {
        keel::discard(out.try_push_back('.'));
        for (usize i = 0u; i < ext_len; ++i) {
            char c = as<char>(raw11[8u + i]);
            if (lower_ext) c = to_ascii_lower(c);
            keel::discard(out.try_push_back(c));
        }
    }
}

[[nodiscard]] bool is_valid_sfn_char(u8 c) noexcept {
    if (c < 0x20u || c >= 0x80u) return false;
    switch (as<char>(c)) {
    case '"': case '*': case '+': case ',': case '.': case '/':
    case ':': case ';': case '<': case '=': case '>': case '?':
    case '[': case '\\': case ']': case '|': case ' ':
        return false;
    default:
        return true;
    }
}

[[nodiscard]] bool try_encode_exact_sfn(StringRef name, u8 out11[11]) noexcept {
    mem_set(out11, ' ', 11u);
    if (name.empty() || name.size() > 12u || name[0] == '.') return false;
    usize dot = kInvalidIndex;
    for (usize i = 0u; i < name.size(); ++i) {
        if (name[i] == '.') {
            if (dot != kInvalidIndex) return false;
            dot = i;
        }
    }
    const StringRef base = (dot == kInvalidIndex) ? name : name.substr(0u, dot);
    const StringRef ext = (dot == kInvalidIndex) ? StringRef{} : name.substr(dot + 1u);
    if (base.empty() || base.size() > 8u || ext.size() > 3u) return false;
    for (usize i = 0u; i < base.size(); ++i) {
        const u8 c = as<u8>(base[i]);
        if (!is_valid_sfn_char(c)) return false;
        out11[i] = as<u8>(to_ascii_upper(as<char>(c)));
        if (out11[i] != c) return false; // Preserve lowercase names via LFN for exact roundtrip.
    }
    for (usize i = 0u; i < ext.size(); ++i) {
        const u8 c = as<u8>(ext[i]);
        if (!is_valid_sfn_char(c)) return false;
        out11[8u + i] = as<u8>(to_ascii_upper(as<char>(c)));
        if (out11[8u + i] != c) return false;
    }
    return true;
}

void build_sfn_candidate(StringRef name, u32 tail_num, u8 out11[11]) noexcept {
    mem_set(out11, ' ', 11u);
    StringRef ext{};
    StringRef stem = name;
    const usize dot = name.rfind('.');
    if (dot != kInvalidIndex && dot > 0u) {
        stem = name.substr(0u, dot);
        ext = name.substr(dot + 1u);
    }

    char tail[8]{};
    usize tlen = 0u;
    if (tail_num > 0u) {
        char digits[8]{};
        usize dn = 0u;
        u32 v = tail_num;
        while (v > 0u && dn < sizeof(digits)) {
            digits[dn++] = as<char>('0' + (v % 10u));
            v /= 10u;
        }
        tail[tlen++] = '~';
        while (dn > 0u && tlen < sizeof(tail)) {
            tail[tlen++] = digits[--dn];
        }
    }

    const usize max_stem = (tlen < 8u) ? (8u - tlen) : 0u;
    usize si = 0u;
    for (usize i = 0u; i < stem.size() && si < max_stem; ++i) {
        const u8 c = as<u8>(stem[i]);
        if (c == ' ' || c == '.') continue;
        const u8 up = is_valid_sfn_char(c) ? as<u8>(to_ascii_upper(as<char>(c))) : as<u8>('_');
        out11[si++] = up;
    }
    if (si == 0u) out11[si++] = '_';
    for (usize i = 0u; i < tlen && si < 8u; ++i) {
        out11[si++] = as<u8>(tail[i]);
    }
    usize ei = 0u;
    for (usize i = 0u; i < ext.size() && ei < 3u; ++i) {
        const u8 c = as<u8>(ext[i]);
        if (c == ' ' || c == '.') continue;
        out11[8u + ei++] = is_valid_sfn_char(c) ? as<u8>(to_ascii_upper(as<char>(c))) : as<u8>('_');
    }
}

void encode_fat_datetime(i64 mtime_ns, u16& out_time, u16& out_date) noexcept {
    constexpr i64 kNsPerSec = 1000000000LL;
    constexpr i64 kSecPerDay = 86400LL;
    i64 sec = mtime_ns / kNsPerSec;
    if (sec < 315532800LL) sec = 315532800LL; // Clamp to 1980-01-01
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
    out_time = as<u16>((hour << 11) | (minute << 5) | second2);
    out_date = as<u16>((as<u32>(year - 1980) << 9) | (as<u32>(month) << 5) | as<u32>(day));
}

[[nodiscard]] i64 decode_fat_datetime(u16 ftime, u16 fdate) noexcept {
    const i64 year = 1980 + as<i64>((fdate >> 9) & 0x7Fu);
    const i32 month = as<i32>((fdate >> 5) & 0x0Fu);
    const i32 day = as<i32>(fdate & 0x1Fu);
    const i64 hour = as<i64>((ftime >> 11) & 0x1Fu);
    const i64 minute = as<i64>((ftime >> 5) & 0x3Fu);
    const i64 sec = as<i64>(ftime & 0x1Fu) * 2LL;
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;
    const i64 days = days_from_civil(year, month, day);
    return (days * 86400LL + hour * 3600LL + minute * 60LL + sec) * 1000000000LL;
}

[[nodiscard]] bool fat_names_equal_ci(StringRef a, StringRef b) noexcept {
    usize pa = 0u;
    usize pb = 0u;
    while (pa < a.size() && pb < b.size()) {
        const u32 ca = utf8_to_upper(utf8_decode_next(a, pa));
        const u32 cb = utf8_to_upper(utf8_decode_next(b, pb));
        if (ca != cb) return false;
    }
    return pa == a.size() && pb == b.size();
}

} // namespace

Error Fat32Filesystem::mkfs(BlockDevice& dev, StringRef volume_label, u32 sectors_per_cluster) noexcept {
    const u32 bs = dev.block_size();
    const u64 total_blocks = dev.block_count();
    if (bs < 512u || !is_pow2_u32(bs) || total_blocks > 0xFFFFFFFFULL) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const u32 total_sec = as<u32>(total_blocks);
    u32 spc = sectors_per_cluster;
    if (spc == 0u) {
        const u64 total_bytes = total_blocks * as<u64>(bs);
        // Pick cluster size so cluster count fits comfortably in FAT32 (> 65525 clusters when possible).
        if (total_bytes <= 64ULL * 1024ULL * 1024ULL) {
            spc = 1u;
        } else if (total_bytes <= 256ULL * 1024ULL * 1024ULL) {
            spc = 2u;
        } else if (total_bytes <= 1024ULL * 1024ULL * 1024ULL) {
            spc = 8u;
        } else {
            spc = 16u;
        }
    }
    if (!is_pow2_u32(spc) || spc > 128u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const u32 reserved = 32u;
    const u32 num_fats = 2u;
    if (total_sec <= reserved + 64u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    // Solve for fat_sz: data_secs = total_sec - reserved - num_fats * fat_sz
    // fat entries = (data_secs / spc) + 2; fat_sz = ceil(entries * 4 / bs)
    const u32 tmp1 = total_sec - reserved;
    const u32 entries_per_sec = bs / 4u;
    u32 fat_sz = (tmp1 + (num_fats + spc * entries_per_sec) - 1u) / (num_fats + spc * entries_per_sec);
    if (fat_sz == 0u) fat_sz = 1u;
    if (total_sec <= reserved + num_fats * fat_sz + spc * 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u32 first_data = reserved + num_fats * fat_sz;
    const u32 data_secs = total_sec - first_data;
    const u32 total_clusters = data_secs / spc;
    if (total_clusters < 16u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(bs, u8{0});
    u8* sec = sec_buf.data();

    // 1. Write Boot Sector (LBA 0) and Backup Boot Sector (LBA 6).
    mem_zero(sec, bs);
    sec[0] = 0xEBu; sec[1] = 0x58u; sec[2] = 0x90u;
    mem_copy(sec + 3u, "KEELFAT ", 8u);
    w_le16(sec + 11u, as<u16>(bs));
    sec[13] = as<u8>(spc);
    w_le16(sec + 14u, as<u16>(reserved));
    sec[16] = as<u8>(num_fats);
    w_le16(sec + 17u, 0u); // root_ent_cnt = 0 for FAT32
    w_le16(sec + 19u, 0u); // tot_sec16 = 0
    sec[21] = 0xF8u;       // media descriptor
    w_le16(sec + 22u, 0u); // fat_sz16 = 0
    w_le16(sec + 24u, 63u);
    w_le16(sec + 26u, 255u);
    w_le32(sec + 28u, 0u);
    w_le32(sec + 32u, total_sec);
    w_le32(sec + 36u, fat_sz);
    w_le16(sec + 40u, 0u);
    w_le16(sec + 42u, 0u);
    w_le32(sec + 44u, 2u); // root cluster = 2
    w_le16(sec + 48u, 1u); // FSInfo sector = 1
    w_le16(sec + 50u, 6u); // backup boot sector = 6
    sec[64] = 0x80u;
    sec[66] = 0x29u;
    w_le32(sec + 67u, 0x4B45454Cu);
    mem_set(sec + 71u, ' ', 11u);
    for (usize i = 0u; i < 11u && i < volume_label.size(); ++i) {
        sec[71u + i] = as<u8>(to_ascii_upper(volume_label[i]));
    }
    mem_copy(sec + 82u, "FAT32   ", 8u);
    sec[510] = 0x55u;
    sec[511] = 0xAAu;

    Error err = dev.write_blocks(0u, ByteRef(sec, bs));
    if (err.is_err()) return err;
    err = dev.write_blocks(6u, ByteRef(sec, bs));
    if (err.is_err()) return err;

    // 2. Write FSInfo (LBA 1 and Backup LBA 7).
    mem_zero(sec, bs);
    w_le32(sec + 0u, 0x41615252u);
    w_le32(sec + 484u, 0x61417272u);
    w_le32(sec + 488u, total_clusters - 1u);
    w_le32(sec + 492u, 3u); // next free hint
    w_le32(sec + 508u, 0xAA550000u);
    err = dev.write_blocks(1u, ByteRef(sec, bs));
    if (err.is_err()) return err;
    err = dev.write_blocks(7u, ByteRef(sec, bs));
    if (err.is_err()) return err;

    // 3. Zero FAT tables and initialize entries 0, 1, 2 (root dir).
    mem_zero(sec, bs);
    for (u32 f = 0u; f < num_fats; ++f) {
        const u32 fat_base = reserved + f * fat_sz;
        for (u32 s = 0u; s < fat_sz; ++s) {
            err = dev.write_blocks(fat_base + s, ByteRef(sec, bs));
            if (err.is_err()) return err;
        }
        w_le32(sec + 0u, 0x0FFFFFF8u);
        w_le32(sec + 4u, 0x0FFFFFFFu);
        w_le32(sec + 8u, kFatEoc);
        err = dev.write_blocks(fat_base, ByteRef(sec, bs));
        if (err.is_err()) return err;
        mem_zero(sec, bs);
    }

    // 4. Zero root directory cluster (cluster 2) and optional volume label entry.
    for (u32 s = 0u; s < spc; ++s) {
        if (s == 0u && !volume_label.empty()) {
            mem_zero(sec, bs);
            mem_set(sec, ' ', 11u);
            for (usize i = 0u; i < 11u && i < volume_label.size(); ++i) {
                sec[i] = as<u8>(to_ascii_upper(volume_label[i]));
            }
            sec[11] = kAttrVolumeId;
            err = dev.write_blocks(first_data + s, ByteRef(sec, bs));
            mem_zero(sec, bs);
        } else {
            err = dev.write_blocks(first_data + s, ByteRef(sec, bs));
        }
        if (err.is_err()) return err;
    }

    return dev.flush();
}

Result<UniquePtr<Fat32Filesystem>> Fat32Filesystem::mount(BlockDevice& dev, Allocator* alloc) noexcept {
    const u32 bs = dev.block_size();
    if (bs < 512u || !is_pow2_u32(bs) || dev.block_count() < 64u) {
        return Error{ErrorCode::InvalidData, 0};
    }

    Allocator* out_alloc = alloc ? alloc : default_allocator();
    SmallArray<u8, 512> bpb_buf(out_alloc);
    bpb_buf.resize(bs, u8{0});
    u8* bpb = bpb_buf.data();
    Error err = dev.read_blocks(0u, MutByteRef(bpb, bs));
    if (err.is_err()) return err;

    if (bpb[510] != 0x55u || bpb[511] != 0xAAu) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u32 bps = r_le16(bpb + 11u);
    const u32 spc = bpb[13];
    const u32 rsvd = r_le16(bpb + 14u);
    const u32 nfats = bpb[16];
    const u32 root_ent_cnt = r_le16(bpb + 17u);
    const u32 fat_sz16 = r_le16(bpb + 22u);
    const u32 tot_sec32 = r_le32(bpb + 32u);
    const u32 fat_sz32 = r_le32(bpb + 36u);
    const u32 root_clus = r_le32(bpb + 44u);
    const u32 fsinfo_sec = r_le16(bpb + 48u);

    if (bps != bs || !is_pow2_u32(spc) || spc > 128u || rsvd == 0u || nfats == 0u || nfats > 4u ||
        root_ent_cnt != 0u || fat_sz16 != 0u || fat_sz32 == 0u || root_clus < 2u || tot_sec32 == 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    if (as<u64>(tot_sec32) > dev.block_count()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u64 first_data64 = as<u64>(rsvd) + as<u64>(nfats) * as<u64>(fat_sz32);
    if (first_data64 >= as<u64>(tot_sec32)) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u32 first_data = as<u32>(first_data64);
    const u32 total_clusters = (tot_sec32 - first_data) / spc;
    if (root_clus >= total_clusters + 2u) {
        return Error{ErrorCode::InvalidData, 0};
    }

    auto fs = make_unique_in<Fat32Filesystem>(out_alloc);
    fs->m_dev = &dev;
    fs->m_bytes_per_sector = bps;
    fs->m_sectors_per_cluster = spc;
    fs->m_reserved_sectors = rsvd;
    fs->m_num_fats = nfats;
    fs->m_fat_size_sectors = fat_sz32;
    fs->m_total_sectors = tot_sec32;
    fs->m_first_data_sector = first_data;
    fs->m_total_clusters = total_clusters;
    fs->m_root_cluster = root_clus;
    fs->m_fsinfo_sector = fsinfo_sec;

    if (fsinfo_sec > 0u && fsinfo_sec < rsvd) {
        if (dev.read_blocks(fsinfo_sec, MutByteRef(bpb, bs)).is_ok()) {
            if (r_le32(bpb + 0u) == 0x41615252u && r_le32(bpb + 484u) == 0x61417272u) {
                fs->m_free_cluster_count = r_le32(bpb + 488u);
                const u32 hint = r_le32(bpb + 492u);
                if (hint >= 2u && hint < total_clusters + 2u) {
                    fs->m_next_free_hint = hint;
                }
            }
        }
    }
    return fs;
}

u64 Fat32Filesystem::cluster_byte_offset(u32 cluster) const noexcept {
    const u64 sec = as<u64>(m_first_data_sector) + as<u64>(cluster - 2u) * as<u64>(m_sectors_per_cluster);
    return sec * as<u64>(m_bytes_per_sector);
}

u64 Fat32Filesystem::make_inode_id(u32 dir_cluster, u32 entry_index) const noexcept {
    return (as<u64>(dir_cluster) << 32) | as<u64>(entry_index);
}

Result<u32> Fat32Filesystem::read_fat_entry(u32 cluster) noexcept {
    if (cluster < 2u || cluster >= m_total_clusters + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u64 byte_off = as<u64>(m_reserved_sectors) * as<u64>(m_bytes_per_sector) + as<u64>(cluster) * 4u;
    u8 raw[4]{};
    const Error e = block_read_bytes(*m_dev, byte_off, MutByteRef(raw, 4u));
    if (e.is_err()) return e;
    return r_le32(raw) & kFatMask;
}

Error Fat32Filesystem::write_fat_entry(u32 cluster, u32 value) noexcept {
    if (cluster < 2u || cluster >= m_total_clusters + 2u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u64 fat_stride = as<u64>(m_fat_size_sectors) * as<u64>(m_bytes_per_sector);
    const u64 entry_rel = as<u64>(cluster) * 4u;
    const u64 base0 = as<u64>(m_reserved_sectors) * as<u64>(m_bytes_per_sector) + entry_rel;

    u8 raw[4]{};
    Error e = block_read_bytes(*m_dev, base0, MutByteRef(raw, 4u));
    if (e.is_err()) return e;
    const u32 preserved = r_le32(raw) & kFatReservedMask;
    w_le32(raw, preserved | (value & kFatMask));

    for (u32 f = 0u; f < m_num_fats; ++f) {
        const u64 off = base0 + as<u64>(f) * fat_stride;
        e = block_write_bytes(*m_dev, off, ByteRef(raw, 4u));
        if (e.is_err()) return e;
    }
    return Error::ok();
}

Error Fat32Filesystem::write_fsinfo() noexcept {
    if (!m_fsinfo_dirty || m_fsinfo_sector == 0u || m_fsinfo_sector >= m_reserved_sectors) {
        return Error::ok();
    }
    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(m_bytes_per_sector, u8{0});
    u8* sec = sec_buf.data();
    Error e = m_dev->read_blocks(m_fsinfo_sector, MutByteRef(sec, m_bytes_per_sector));
    if (e.is_err()) return e;
    w_le32(sec + 0u, 0x41615252u);
    w_le32(sec + 484u, 0x61417272u);
    w_le32(sec + 488u, m_free_cluster_count);
    w_le32(sec + 492u, m_next_free_hint);
    w_le32(sec + 508u, 0xAA550000u);
    e = m_dev->write_blocks(m_fsinfo_sector, ByteRef(sec, m_bytes_per_sector));
    if (e.is_ok()) m_fsinfo_dirty = false;
    return e;
}

Error Fat32Filesystem::zero_cluster(u32 cluster) noexcept {
    const u32 cb = cluster_bytes();
    SmallArray<u8, 512> z_buf;
    z_buf.resize(m_bytes_per_sector, u8{0});
    u8* buf = z_buf.data();
    mem_zero(buf, m_bytes_per_sector);
    const u64 base = cluster_byte_offset(cluster);
    for (u32 off = 0u; off < cb; off += m_bytes_per_sector) {
        const Error e = block_write_bytes(*m_dev, base + off, ByteRef(buf, m_bytes_per_sector));
        if (e.is_err()) return e;
    }
    return Error::ok();
}

Error Fat32Filesystem::zero_file_range(OpenNode& node, u32 start_off, u32 byte_len) noexcept {
    if (byte_len == 0u) return Error::ok();
    const u32 cb = cluster_bytes();
    if (node.first_cluster < 2u) {
        auto a_res = alloc_cluster(0u);
        if (a_res.is_err()) return a_res.error();
        node.first_cluster = a_res.value();
        const Error ze = zero_cluster(node.first_cluster);
        if (ze.is_err()) return ze;
        node.dirty = true;
    }

    const u32 start_cidx = start_off / cb;
    auto c_res = cluster_at_index(node.first_cluster, start_cidx, true);
    if (c_res.is_err()) return c_res.error();
    u32 cur_clus = c_res.value();

    const u32 chunk_cap = (cb < 4096u) ? cb : 4096u;
    SmallArray<u8, 512> z_buf;
    z_buf.resize(chunk_cap, u8{0});
    mem_zero(z_buf.data(), chunk_cap);

    u32 done = 0u;
    while (done < byte_len) {
        const u32 pos = start_off + done;
        const u32 in_clus = pos % cb;
        const u32 avail = cb - in_clus;
        u32 take = ((byte_len - done) < avail) ? (byte_len - done) : avail;
        if (take > chunk_cap) take = chunk_cap;

        const Error we = block_write_bytes(*m_dev, cluster_byte_offset(cur_clus) + in_clus,
                                           ByteRef(z_buf.data(), take));
        if (we.is_err()) return we;
        done += take;
        if (done < byte_len && (pos + take) % cb == 0u) {
            auto nr = read_fat_entry(cur_clus);
            if (nr.is_err()) return nr.error();
            if (nr.value() >= kFatEocMin || nr.value() < 2u) {
                auto a_res = alloc_cluster(cur_clus);
                if (a_res.is_err()) return a_res.error();
                cur_clus = a_res.value();
            } else {
                cur_clus = nr.value();
            }
        }
    }
    return Error::ok();
}

Result<bool> Fat32Filesystem::is_cluster_in_dir_path(StringRef dir_rel_path, u32 forbidden_cluster) noexcept {
    if (forbidden_cluster < 2u) return false;
    PathBuf norm = path_normalize_buf(dir_rel_path);
    if (m_root_cluster == forbidden_cluster) return true;
    if (norm.empty() || norm == "." || norm == "/") return false;

    StringRef cur = norm.as_ref();
    if (!cur.empty() && cur[0] == '/') cur = cur.substr(1u);
    while (!cur.empty() && cur.back() == '/') cur = cur.substr(0u, cur.size() - 1u);

    u32 cur_cluster = m_root_cluster;
    while (!cur.empty()) {
        const usize slash = cur.find('/');
        const StringRef seg = (slash == kInvalidIndex) ? cur : cur.substr(0u, slash);
        cur = (slash == kInvalidIndex) ? StringRef{} : cur.substr(slash + 1u);
        if (seg.empty()) continue;
        auto child_res = find_child(cur_cluster, seg);
        if (child_res.is_err()) return child_res.error();
        const FoundEntry& ch = child_res.value();
        if ((ch.attr & kAttrDirectory) == 0u) return false;
        if (ch.first_cluster == forbidden_cluster) return true;
        cur_cluster = ch.first_cluster;
    }
    return false;
}

Result<u32> Fat32Filesystem::alloc_cluster(u32 prev_cluster) noexcept {
    const u32 max_cluster = m_total_clusters + 2u;
    for (u32 step = 0u; step < m_total_clusters; ++step) {
        u32 cand = m_next_free_hint + step;
        if (cand >= max_cluster) {
            cand = 2u + (cand - max_cluster);
        }
        auto val_res = read_fat_entry(cand);
        if (val_res.is_err()) return val_res.error();
        if (val_res.value() == 0u) {
            Error e = write_fat_entry(cand, kFatEoc);
            if (e.is_err()) return e;
            if (prev_cluster >= 2u) {
                e = write_fat_entry(prev_cluster, cand);
                if (e.is_err()) {
                    keel::discard(write_fat_entry(cand, 0u));
                    return e;
                }
            }
            m_next_free_hint = (cand + 1u < max_cluster) ? (cand + 1u) : 2u;
            if (m_free_cluster_count != 0xFFFFFFFFu && m_free_cluster_count > 0u) {
                --m_free_cluster_count;
            }
            m_fsinfo_dirty = true;
            return cand;
        }
    }
    return Error{ErrorCode::OutOfRange, 0};
}

Error Fat32Filesystem::free_chain(u32 start_cluster) noexcept {
    u32 cur = start_cluster;
    for (u32 steps = 0u; cur >= 2u && cur < m_total_clusters + 2u && steps < m_total_clusters; ++steps) {
        auto next_res = read_fat_entry(cur);
        if (next_res.is_err()) return next_res.error();
        const Error we = write_fat_entry(cur, 0u);
        if (we.is_err()) return we;
        if (m_free_cluster_count != 0xFFFFFFFFu) {
            ++m_free_cluster_count;
        }
        m_fsinfo_dirty = true;
        const u32 next = next_res.value();
        if (next >= kFatEocMin || next < 2u) break;
        cur = next;
    }
    return Error::ok();
}

Result<u32> Fat32Filesystem::cluster_at_index(u32 start_cluster, u32 index, bool extend) noexcept {
    if (start_cluster < 2u) {
        return Error{ErrorCode::EndOfFile, 0};
    }
    u32 cur = start_cluster;
    for (u32 i = 0u; i < index; ++i) {
        if (i >= m_total_clusters) {
            return Error{ErrorCode::InvalidData, 0}; // Cycle guard
        }
        auto next_res = read_fat_entry(cur);
        if (next_res.is_err()) return next_res.error();
        const u32 next = next_res.value();
        if (next >= kFatEocMin || next < 2u) {
            if (!extend) return Error{ErrorCode::EndOfFile, 0};
            auto a_res = alloc_cluster(cur);
            if (a_res.is_err()) return a_res.error();
            cur = a_res.value();
            const Error z_err = zero_cluster(cur);
            if (z_err.is_err()) return z_err;
        } else {
            cur = next;
        }
    }
    return cur;
}

Error Fat32Filesystem::read_dir_slot(u32 dir_cluster, u32 entry_index, u8 out_32[32]) noexcept {
    const u32 epc = entries_per_cluster();
    const u32 cidx = entry_index / epc;
    const u32 slot = entry_index % epc;
    auto c_res = cluster_at_index(dir_cluster, cidx, false);
    if (c_res.is_err()) return c_res.error();
    return block_read_bytes(*m_dev, cluster_byte_offset(c_res.value()) + as<u64>(slot) * 32u,
                            MutByteRef(out_32, 32u));
}

Error Fat32Filesystem::write_dir_slot(u32 dir_cluster, u32 entry_index, const u8 in_32[32]) noexcept {
    const u32 epc = entries_per_cluster();
    const u32 cidx = entry_index / epc;
    const u32 slot = entry_index % epc;
    auto c_res = cluster_at_index(dir_cluster, cidx, true);
    if (c_res.is_err()) return c_res.error();
    return block_write_bytes(*m_dev, cluster_byte_offset(c_res.value()) + as<u64>(slot) * 32u,
                             ByteRef(in_32, 32u));
}

Error Fat32Filesystem::scan_dir(u32 dir_cluster, FunctionRef<bool(const FoundEntry&)> cb) noexcept {
    u16 lfn_units[260]{};
    bool lfn_active = false;
    u8 lfn_csum = 0u;
    u32 lfn_start = 0u;
    u32 lfn_slots = 0u;
    u32 lfn_len = 0u;

    const u32 epc = entries_per_cluster();
    u32 cur_clus = dir_cluster;
    u32 clus_idx = 0u;

    while (cur_clus >= 2u && cur_clus < m_total_clusters + 2u && clus_idx < m_total_clusters) {
        const u64 clus_off = cluster_byte_offset(cur_clus);
        for (u32 s = 0u; s < epc; ++s) {
            u8 raw[32]{};
            const Error re = block_read_bytes(*m_dev, clus_off + as<u64>(s) * 32u, MutByteRef(raw, 32u));
            if (re.is_err()) return re;
            const u32 abs_idx = clus_idx * epc + s;
            if (raw[0] == 0x00u) {
                return Error::ok(); // End of directory
            }
            if (raw[0] == 0xE5u) {
                lfn_active = false;
                lfn_slots = 0u;
                continue;
            }
            const u8 attr = raw[11];
            if (attr == kAttrLfn) {
                const u8 ord = raw[0];
                const u8 seq = ord & 0x3Fu;
                if (seq == 0u || seq > 20u) {
                    lfn_active = false;
                    lfn_slots = 0u;
                    continue;
                }
                if ((ord & 0x40u) != 0u) {
                    mem_zero(lfn_units, sizeof(lfn_units));
                    lfn_active = true;
                    lfn_csum = raw[13];
                    lfn_start = abs_idx;
                    lfn_slots = 1u;
                    lfn_len = as<u32>(seq) * 13u;
                } else if (lfn_active && raw[13] == lfn_csum) {
                    ++lfn_slots;
                } else {
                    lfn_active = false;
                    lfn_slots = 0u;
                    continue;
                }
                u16 chunk[13]{};
                extract_lfn_chunk(raw, chunk);
                const usize base = as<usize>(seq - 1u) * 13u;
                for (usize k = 0u; k < 13u && base + k < 260u; ++k) {
                    lfn_units[base + k] = chunk[k];
                }
                continue;
            }

            if ((attr & kAttrVolumeId) != 0u) {
                lfn_active = false;
                lfn_slots = 0u;
                continue;
            }

            FoundEntry ent{};
            ent.loc = DirEntryLoc{dir_cluster, abs_idx};
            ent.attr = attr;
            ent.first_cluster = (as<u32>(r_le16(raw + 20u)) << 16) | as<u32>(r_le16(raw + 26u));
            ent.size = r_le32(raw + 28u);
            ent.wrt_time = r_le16(raw + 22u);
            ent.wrt_date = r_le16(raw + 24u);

            if (lfn_active && lfn_checksum(raw) == lfn_csum) {
                ent.lfn_start_index = lfn_start;
                ent.lfn_slot_count = lfn_slots;
                utf16_to_utf8(lfn_units, lfn_len, ent.name);
            } else {
                ent.lfn_start_index = abs_idx;
                ent.lfn_slot_count = 0u;
                decode_short_name(raw, raw[12], ent.name);
            }
            lfn_active = false;
            lfn_slots = 0u;

            if (ent.name.as_ref() == "." || ent.name.as_ref() == "..") {
                continue;
            }
            if (!cb(ent)) {
                return Error::ok();
            }
        }
        auto next_res = read_fat_entry(cur_clus);
        if (next_res.is_err()) return next_res.error();
        const u32 next = next_res.value();
        if (next >= kFatEocMin || next < 2u) break;
        cur_clus = next;
        ++clus_idx;
    }
    return Error::ok();
}

Result<Fat32Filesystem::FoundEntry> Fat32Filesystem::find_child(u32 dir_cluster, StringRef name) noexcept {
    FoundEntry hit{};
    bool found = false;
    const Error e = scan_dir(dir_cluster, [&](const FoundEntry& ent) -> bool {
        if (fat_names_equal_ci(ent.name.as_ref(), name)) {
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

Result<Fat32Filesystem::FoundEntry> Fat32Filesystem::resolve_path(StringRef rel_path) noexcept {
    PathBuf norm = path_normalize_buf(rel_path);
    if (norm.empty() || norm == "." || norm == "/") {
        FoundEntry root{};
        root.first_cluster = m_root_cluster;
        root.attr = kAttrDirectory;
        root.name.assign("/");
        return root;
    }
    StringRef cur = norm.as_ref();
    if (!cur.empty() && cur[0] == '/') cur = cur.substr(1u);
    while (!cur.empty() && cur.back() == '/') cur = cur.substr(0u, cur.size() - 1u);

    FoundEntry node{};
    node.first_cluster = m_root_cluster;
    node.attr = kAttrDirectory;
    while (!cur.empty()) {
        if ((node.attr & kAttrDirectory) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        const usize slash = cur.find('/');
        const StringRef seg = (slash == kInvalidIndex) ? cur : cur.substr(0u, slash);
        cur = (slash == kInvalidIndex) ? StringRef{} : cur.substr(slash + 1u);
        if (seg.empty()) continue;
        auto child_res = find_child(node.first_cluster, seg);
        if (child_res.is_err()) return child_res.error();
        node = child_res.value();
    }
    return node;
}

Error Fat32Filesystem::resolve_parent(StringRef rel_path,
                                      u32& out_parent_cluster,
                                      StringRef& out_name) noexcept {
    const StringRef base = path_basename(rel_path);
    if (base.empty() || base == "/" || base == "." || base == "..") {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    StringRef dir = path_dirname(rel_path);
    if (dir == ".") dir = "/";
    auto p_res = resolve_path(dir);
    if (p_res.is_err()) return p_res.error();
    if ((p_res.value().attr & kAttrDirectory) == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    out_parent_cluster = p_res.value().first_cluster;
    out_name = base;
    return Error::ok();
}

Result<u32> Fat32Filesystem::find_free_dir_slots(u32 dir_cluster, u32 needed) noexcept {
    const u32 epc = entries_per_cluster();
    u32 cur_clus = dir_cluster;
    u32 clus_idx = 0u;
    u32 run_start = 0u;
    u32 run_len = 0u;
    u32 total_slots = 0u;

    while (cur_clus >= 2u && cur_clus < m_total_clusters + 2u && clus_idx < m_total_clusters) {
        const u64 clus_off = cluster_byte_offset(cur_clus);
        for (u32 s = 0u; s < epc; ++s) {
            u8 raw[32]{};
            const Error re = block_read_bytes(*m_dev, clus_off + as<u64>(s) * 32u, MutByteRef(raw, 32u));
            if (re.is_err()) return re;
            const u32 abs_idx = clus_idx * epc + s;
            total_slots = abs_idx + 1u;
            if (raw[0] == 0x00u || raw[0] == 0xE5u) {
                if (run_len == 0u) run_start = abs_idx;
                ++run_len;
                if (run_len >= needed) {
                    return run_start;
                }
            } else {
                run_len = 0u;
            }
        }
        auto next_res = read_fat_entry(cur_clus);
        if (next_res.is_err()) return next_res.error();
        const u32 next = next_res.value();
        if (next >= kFatEocMin || next < 2u) {
            break;
        }
        cur_clus = next;
        ++clus_idx;
    }

    // Grow directory cluster chain until `needed` contiguous free slots exist.
    const u32 start_out = (run_len > 0u) ? run_start : total_slots;
    while (run_len < needed) {
        auto a_res = alloc_cluster(cur_clus);
        if (a_res.is_err()) return a_res.error();
        cur_clus = a_res.value();
        const Error ze = zero_cluster(cur_clus);
        if (ze.is_err()) return ze;
        run_len += epc;
    }
    return start_out;
}

Error Fat32Filesystem::create_entry(u32 parent_cluster,
                                    StringRef name,
                                    u8 attr,
                                    u32 first_cluster,
                                    u32 size,
                                    FoundEntry& out_entry) noexcept {
    if (name.empty() || name.size() > 255u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    u16 utf16_units[256]{};
    usize u16_len = 0u;
    if (!encode_utf16_filename(name, utf16_units, u16_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    u8 short11[11]{};
    bool need_lfn = !try_encode_exact_sfn(name, short11);

    auto sfn_exists = [&](const u8 cand11[11]) noexcept -> bool {
        bool exists = false;
        const u32 epc = entries_per_cluster();
        u32 c = parent_cluster;
        for (u32 ci = 0u; c >= 2u && c < m_total_clusters + 2u && ci < m_total_clusters && !exists; ++ci) {
            const u64 base = cluster_byte_offset(c);
            for (u32 s = 0u; s < epc; ++s) {
                u8 raw[32]{};
                if (block_read_bytes(*m_dev, base + as<u64>(s) * 32u, MutByteRef(raw, 32u)).is_err()) {
                    return false;
                }
                if (raw[0] == 0x00u) return false;
                if (raw[0] == 0xE5u || raw[11] == kAttrLfn) continue;
                if (mem_cmp(raw, cand11, 11u) == 0) {
                    exists = true;
                    break;
                }
            }
            auto nr = read_fat_entry(c);
            if (nr.is_err() || nr.value() >= kFatEocMin || nr.value() < 2u) break;
            c = nr.value();
        }
        return exists;
    };

    if (need_lfn || sfn_exists(short11)) {
        need_lfn = true;
        bool picked = false;
        for (u32 t = 1u; t <= 999999u; ++t) {
            build_sfn_candidate(name, t, short11);
            if (!sfn_exists(short11)) {
                picked = true;
                break;
            }
        }
        if (!picked) return Error{ErrorCode::AlreadyExists, 0};
    }

    const u32 lfn_slots = need_lfn ? as<u32>((u16_len + 12u) / 13u) : 0u;
    const u32 total_slots = lfn_slots + 1u;

    auto slot_res = find_free_dir_slots(parent_cluster, total_slots);
    if (slot_res.is_err()) return slot_res.error();
    const u32 start_idx = slot_res.value();

    const u8 csum = lfn_checksum(short11);
    for (u32 i = 0u; i < lfn_slots; ++i) {
        const u32 seq = lfn_slots - i;
        u8 seq_byte = as<u8>(seq);
        if (i == 0u) seq_byte |= 0x40u;
        u8 lfn_raw[32]{};
        store_lfn_chunk(lfn_raw, utf16_units, u16_len, as<usize>(seq - 1u) * 13u, seq_byte, csum);
        const Error we = write_dir_slot(parent_cluster, start_idx + i, lfn_raw);
        if (we.is_err()) return we;
    }

    u16 ft = 0u;
    u16 fd = 0u;
    encode_fat_datetime(wall_clock_ns(), ft, fd);

    u8 sfn_raw[32]{};
    mem_copy(sfn_raw, short11, 11u);
    sfn_raw[11] = attr;
    sfn_raw[12] = 0u;
    w_le16(sfn_raw + 14u, ft);
    w_le16(sfn_raw + 16u, fd);
    w_le16(sfn_raw + 18u, fd);
    w_le16(sfn_raw + 20u, as<u16>(first_cluster >> 16));
    w_le16(sfn_raw + 22u, ft);
    w_le16(sfn_raw + 24u, fd);
    w_le16(sfn_raw + 26u, as<u16>(first_cluster & 0xFFFFu));
    w_le32(sfn_raw + 28u, size);

    const u32 short_idx = start_idx + lfn_slots;
    const Error we = write_dir_slot(parent_cluster, short_idx, sfn_raw);
    if (we.is_err()) return we;

    out_entry.loc = DirEntryLoc{parent_cluster, short_idx};
    out_entry.lfn_start_index = start_idx;
    out_entry.lfn_slot_count = lfn_slots;
    out_entry.first_cluster = first_cluster;
    out_entry.size = size;
    out_entry.attr = attr;
    out_entry.wrt_time = ft;
    out_entry.wrt_date = fd;
    out_entry.name.assign(name);
    return Error::ok();
}

Error Fat32Filesystem::delete_entry_slots(const FoundEntry& ent) noexcept {
    u8 raw[32]{};
    for (u32 i = ent.lfn_start_index; i <= ent.loc.entry_index; ++i) {
        const Error re = read_dir_slot(ent.loc.dir_cluster, i, raw);
        if (re.is_err()) return re;
        raw[0] = 0xE5u;
        const Error we = write_dir_slot(ent.loc.dir_cluster, i, raw);
        if (we.is_err()) return we;
    }
    return Error::ok();
}

Error Fat32Filesystem::sync_node_metadata(OpenNode& node) noexcept {
    if (!node.dirty) return Error::ok();
    u8 raw[32]{};
    Error e = read_dir_slot(node.dir_cluster, node.entry_index, raw);
    if (e.is_err()) return e;
    u16 ft = 0u;
    u16 fd = 0u;
    encode_fat_datetime(node.mtime_ns, ft, fd);
    w_le16(raw + 20u, as<u16>(node.first_cluster >> 16));
    w_le16(raw + 26u, as<u16>(node.first_cluster & 0xFFFFu));
    w_le32(raw + 28u, node.size);
    w_le16(raw + 22u, ft);
    w_le16(raw + 24u, fd);
    e = write_dir_slot(node.dir_cluster, node.entry_index, raw);
    if (e.is_ok()) node.dirty = false;
    return e;
}

bool Fat32Filesystem::is_entry_open(u32 dir_cluster, u32 entry_index) const noexcept {
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == dir_cluster &&
            m_nodes[i].entry_index == entry_index) {
            return true;
        }
    }
    return false;
}

Fat32Filesystem::OpenNode* Fat32Filesystem::find_open_node(u32 dir_cluster, u32 entry_index) noexcept {
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == dir_cluster &&
            m_nodes[i].entry_index == entry_index) {
            return &m_nodes[i];
        }
    }
    return nullptr;
}

bool Fat32Filesystem::is_dir_empty(u32 dir_cluster) noexcept {
    bool any = false;
    keel::discard(scan_dir(dir_cluster, [&](const FoundEntry&) -> bool {
        any = true;
        return false;
    }));
    return !any;
}

Result<FsNodeInfo> Fat32Filesystem::stat(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& e = res.value();
    FsNodeInfo info{};
    info.is_dir = (e.attr & kAttrDirectory) != 0u;
    info.is_file = !info.is_dir;
    info.inode_id = info.is_dir ? as<u64>(e.first_cluster) : make_inode_id(e.loc.dir_cluster, e.loc.entry_index);
    if (info.is_dir) {
        info.size = 0u;
        info.mtime_ns = decode_fat_datetime(e.wrt_time, e.wrt_date);
    } else if (OpenNode* on = find_open_node(e.loc.dir_cluster, e.loc.entry_index)) {
        info.size = on->size;
        info.mtime_ns = on->mtime_ns;
    } else {
        info.size = e.size;
        info.mtime_ns = decode_fat_datetime(e.wrt_time, e.wrt_date);
    }
    return info;
}

Result<FsSpaceInfo> Fat32Filesystem::disk_space() noexcept {
    LockGuard<Mutex> lk(m_mu);
    u32 free_clus = m_free_cluster_count;
    if (free_clus == 0xFFFFFFFFu) {
        free_clus = 0u;
        for (u32 c = 2u; c < m_total_clusters + 2u; ++c) {
            auto v = read_fat_entry(c);
            if (v.is_err()) return v.error();
            if (v.value() == 0u) ++free_clus;
        }
        m_free_cluster_count = free_clus;
        m_fsinfo_dirty = true;
    }
    const u64 cb = as<u64>(cluster_bytes());
    return FsSpaceInfo{
        as<u64>(m_total_clusters) * cb,
        as<u64>(free_clus) * cb,
        as<u64>(free_clus) * cb,
    };
}

Error Fat32Filesystem::read_dir(StringRef rel_path, FunctionRef<bool(const FsDirItem&)> cb) noexcept {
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
        if ((res.value().attr & kAttrDirectory) == 0u) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const Error se = scan_dir(res.value().first_cluster, [&](const FoundEntry& e) -> bool {
            OwnedDirItem item{};
            item.name = String::from(e.name.as_ref());
            item.is_dir = (e.attr & kAttrDirectory) != 0u;
            item.is_file = !item.is_dir;
            if (item.is_dir) {
                item.size = 0u;
                item.mtime_ns = decode_fat_datetime(e.wrt_time, e.wrt_date);
            } else if (OpenNode* on = find_open_node(e.loc.dir_cluster, e.loc.entry_index)) {
                item.size = on->size;
                item.mtime_ns = on->mtime_ns;
            } else {
                item.size = e.size;
                item.mtime_ns = decode_fat_datetime(e.wrt_time, e.wrt_date);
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

Error Fat32Filesystem::create_dir(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    u32 parent_clus = 0u;
    StringRef name{};
    Error err = resolve_parent(rel_path, parent_clus, name);
    if (err.is_err()) return err;
    u16 name_u16[256]{};
    usize name_u16_len = 0u;
    if (!encode_utf16_filename(name, name_u16, name_u16_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (find_child(parent_clus, name).is_ok()) {
        return Error{ErrorCode::AlreadyExists, 0};
    }

    auto clus_res = alloc_cluster(0u);
    if (clus_res.is_err()) return clus_res.error();
    const u32 new_clus = clus_res.value();
    err = zero_cluster(new_clus);
    if (err.is_err()) {
        keel::discard(free_chain(new_clus));
        return err;
    }

    // Initialize "." and ".." entries.
    u16 ft = 0u;
    u16 fd = 0u;
    encode_fat_datetime(wall_clock_ns(), ft, fd);
    u8 dot[32]{};
    mem_set(dot, ' ', 11u);
    dot[0] = '.';
    dot[11] = kAttrDirectory;
    w_le16(dot + 20u, as<u16>(new_clus >> 16));
    w_le16(dot + 22u, ft);
    w_le16(dot + 24u, fd);
    w_le16(dot + 26u, as<u16>(new_clus & 0xFFFFu));
    err = write_dir_slot(new_clus, 0u, dot);
    if (err.is_err()) {
        keel::discard(free_chain(new_clus));
        return err;
    }

    u8 dotdot[32]{};
    mem_set(dotdot, ' ', 11u);
    dotdot[0] = '.';
    dotdot[1] = '.';
    dotdot[11] = kAttrDirectory;
    const u32 p_val = (parent_clus == m_root_cluster) ? 0u : parent_clus;
    w_le16(dotdot + 20u, as<u16>(p_val >> 16));
    w_le16(dotdot + 22u, ft);
    w_le16(dotdot + 24u, fd);
    w_le16(dotdot + 26u, as<u16>(p_val & 0xFFFFu));
    err = write_dir_slot(new_clus, 1u, dotdot);
    if (err.is_err()) {
        keel::discard(free_chain(new_clus));
        return err;
    }

    FoundEntry created{};
    err = create_entry(parent_clus, name, kAttrDirectory, new_clus, 0u, created);
    if (err.is_err()) {
        keel::discard(free_chain(new_clus));
        return err;
    }
    return write_fsinfo();
}

Error Fat32Filesystem::remove(StringRef rel_path) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& ent = res.value();
    if (ent.loc.dir_cluster == 0u) {
        return Error{ErrorCode::PermissionDenied, 0}; // Root dir
    }
    if ((ent.attr & kAttrDirectory) != 0u) {
        if (!is_dir_empty(ent.first_cluster)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    } else if (is_entry_open(ent.loc.dir_cluster, ent.loc.entry_index)) {
        return Error{ErrorCode::WouldBlock, 0};
    }

    Error err = delete_entry_slots(ent);
    if (err.is_err()) return err;
    if (ent.first_cluster >= 2u) {
        err = free_chain(ent.first_cluster);
        if (err.is_err()) return err;
    }
    return write_fsinfo();
}

Error Fat32Filesystem::rename(StringRef from_rel, StringRef to_rel) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto src_res = resolve_path(from_rel);
    if (src_res.is_err()) return src_res.error();
    const FoundEntry src = src_res.value();
    if (src.loc.dir_cluster == 0u) {
        return Error{ErrorCode::PermissionDenied, 0};
    }

    u32 dst_parent = 0u;
    StringRef dst_name{};
    Error err = resolve_parent(to_rel, dst_parent, dst_name);
    if (err.is_err()) return err;
    u16 dst_u16[256]{};
    usize dst_u16_len = 0u;
    if (!encode_utf16_filename(dst_name, dst_u16, dst_u16_len)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    if ((src.attr & kAttrDirectory) != 0u && src.first_cluster >= 2u) {
        StringRef dst_dir = path_dirname(to_rel);
        if (dst_dir == ".") dst_dir = "/";
        auto cyc_res = is_cluster_in_dir_path(dst_dir, src.first_cluster);
        if (cyc_res.is_err()) return cyc_res.error();
        if (cyc_res.value()) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    }

    // Remove existing file at destination if present and not the exact same entry.
    auto existing_res = find_child(dst_parent, dst_name);
    if (existing_res.is_ok()) {
        const FoundEntry& ex = existing_res.value();
        if (ex.loc.dir_cluster == src.loc.dir_cluster && ex.loc.entry_index == src.loc.entry_index) {
            return Error::ok();
        }
        if ((ex.attr & kAttrDirectory) != 0u || is_entry_open(ex.loc.dir_cluster, ex.loc.entry_index)) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        err = delete_entry_slots(ex);
        if (err.is_err()) return err;
        if (ex.first_cluster >= 2u) {
            err = free_chain(ex.first_cluster);
            if (err.is_err()) return err;
        }
    }

    // Flush any live open-node metadata before relocating the directory entry.
    OpenNode* on = find_open_node(src.loc.dir_cluster, src.loc.entry_index);
    const u32 live_clus = on ? on->first_cluster : src.first_cluster;
    const u32 live_size = on ? on->size : src.size;

    FoundEntry created{};
    err = create_entry(dst_parent, dst_name, src.attr, live_clus, live_size, created);
    if (err.is_err()) return err;

    // Update ".." when moving a directory across parents.
    if ((src.attr & kAttrDirectory) != 0u && dst_parent != src.loc.dir_cluster && live_clus >= 2u) {
        u8 dotdot[32]{};
        if (read_dir_slot(live_clus, 1u, dotdot).is_ok()) {
            const u32 p_val = (dst_parent == m_root_cluster) ? 0u : dst_parent;
            w_le16(dotdot + 20u, as<u16>(p_val >> 16));
            w_le16(dotdot + 26u, as<u16>(p_val & 0xFFFFu));
            keel::discard(write_dir_slot(live_clus, 1u, dotdot));
        }
    }

    err = delete_entry_slots(src);
    if (err.is_err()) return err;

    if (on) {
        on->dir_cluster = created.loc.dir_cluster;
        on->entry_index = created.loc.entry_index;
        on->dirty = false;
    }
    return write_fsinfo();
}

Error Fat32Filesystem::set_mtime_ns(StringRef rel_path, i64 mtime_ns) noexcept {
    LockGuard<Mutex> lk(m_mu);
    auto res = resolve_path(rel_path);
    if (res.is_err()) return res.error();
    const FoundEntry& e = res.value();
    if (e.loc.dir_cluster == 0u) return Error::ok();
    if (OpenNode* on = find_open_node(e.loc.dir_cluster, e.loc.entry_index)) {
        on->mtime_ns = mtime_ns;
        on->dirty = true;
        return sync_node_metadata(*on);
    }
    u8 raw[32]{};
    Error err = read_dir_slot(e.loc.dir_cluster, e.loc.entry_index, raw);
    if (err.is_err()) return err;
    u16 ft = 0u;
    u16 fd = 0u;
    encode_fat_datetime(mtime_ns, ft, fd);
    w_le16(raw + 22u, ft);
    w_le16(raw + 24u, fd);
    return write_dir_slot(e.loc.dir_cluster, e.loc.entry_index, raw);
}

Result<i64> Fat32Filesystem::open_file(StringRef rel_path, FsOpenFlags flags, FsNodeInfo& out_info) noexcept {
    if (!flags.read && !flags.write) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if ((flags.create || flags.truncate || flags.append) && !flags.write) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    u32 parent_clus = 0u;
    StringRef name{};
    Error err = resolve_parent(rel_path, parent_clus, name);
    if (err.is_err()) return err;

    FoundEntry ent{};
    auto find_res = find_child(parent_clus, name);
    if (find_res.is_ok()) {
        if (flags.exclusive && flags.create) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        ent = find_res.value();
        if ((ent.attr & kAttrDirectory) != 0u) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    } else if (find_res.error().code == ErrorCode::NotFound && flags.create) {
        u16 name_u16[256]{};
        usize name_u16_len = 0u;
        if (!encode_utf16_filename(name, name_u16, name_u16_len)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        err = create_entry(parent_clus, name, kAttrArchive, 0u, 0u, ent);
        if (err.is_err()) return err;
    } else {
        return find_res.error();
    }

    // Acquire or reuse coherent OpenNode.
    u32 node_idx = as<u32>(kMaxOpenNodes);
    for (u32 i = 0u; i < as<u32>(kMaxOpenNodes); ++i) {
        if (m_nodes[i].active && m_nodes[i].dir_cluster == ent.loc.dir_cluster &&
            m_nodes[i].entry_index == ent.loc.entry_index) {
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
                m_nodes[i].dir_cluster = ent.loc.dir_cluster;
                m_nodes[i].entry_index = ent.loc.entry_index;
                m_nodes[i].first_cluster = ent.first_cluster;
                m_nodes[i].size = ent.size;
                m_nodes[i].mtime_ns = decode_fat_datetime(ent.wrt_time, ent.wrt_date);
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

    if (flags.truncate && flags.write && node.size > 0u) {
        const Error tr_err = resize_file_locked(as<i64>(h_idx + 1u), 0u);
        if (tr_err.is_err()) {
            keel::discard(close_file_locked(as<i64>(h_idx + 1u)));
            return tr_err;
        }
    }

    out_info.inode_id = make_inode_id(node.dir_cluster, node.entry_index);
    out_info.size = node.size;
    out_info.mtime_ns = node.mtime_ns;
    out_info.is_file = true;
    out_info.is_dir = false;
    return as<i64>(h_idx + 1u);
}

Error Fat32Filesystem::close_file_locked(i64 fs_handle) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];
    h = OpenHandle{};
    Error err = sync_node_metadata(node);
    const Error fi_err = write_fsinfo();
    if (err.is_ok() && fi_err.is_err()) err = fi_err;
    if (node.ref_count > 0u) --node.ref_count;
    if (node.ref_count == 0u) {
        node = OpenNode{};
    }
    return err;
}

Error Fat32Filesystem::close_file(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return close_file_locked(fs_handle);
}

Result<usize> Fat32Filesystem::pread_file(i64 fs_handle, u64 offset, MutByteRef dst) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.readable) return Error{ErrorCode::InvalidArgument, 0};
    const OpenNode& node = m_nodes[h.node_idx];
    if (dst.empty() || offset >= as<u64>(node.size) || node.first_cluster < 2u) {
        return usize{0};
    }

    const u32 cb = cluster_bytes();
    const u64 rem_file = as<u64>(node.size) - offset;
    const usize want = (as<u64>(dst.size()) < rem_file) ? dst.size() : as<usize>(rem_file);

    usize done = 0u;
    u32 cur_cidx = as<u32>(offset / as<u64>(cb));
    auto c_res = cluster_at_index(node.first_cluster, cur_cidx, false);
    if (c_res.is_err()) return c_res.error();
    u32 cur_clus = c_res.value();

    while (done < want) {
        const u64 pos = offset + as<u64>(done);
        const u32 in_clus = as<u32>(pos % as<u64>(cb));
        const u32 avail = cb - in_clus;
        const usize take = ((want - done) < as<usize>(avail)) ? (want - done) : as<usize>(avail);

        const Error re = block_read_bytes(*m_dev, cluster_byte_offset(cur_clus) + in_clus,
                                          MutByteRef(dst.data() + done, take));
        if (re.is_err()) return re;
        done += take;
        if (done < want) {
            auto nr = read_fat_entry(cur_clus);
            if (nr.is_err()) return nr.error();
            if (nr.value() >= kFatEocMin || nr.value() < 2u) break;
            cur_clus = nr.value();
        }
    }
    return done;
}

Result<usize> Fat32Filesystem::pwrite_file_locked(i64 fs_handle, u64 offset, ByteRef src) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];
    if (src.empty()) return usize{0};
    if (offset > as<u64>(Limits<u32>::kMax) ||
        as<u64>(src.size()) > as<u64>(Limits<u32>::kMax) - offset) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u32 cb = cluster_bytes();
    if (node.first_cluster < 2u) {
        auto a_res = alloc_cluster(0u);
        if (a_res.is_err()) return a_res.error();
        node.first_cluster = a_res.value();
        const Error ze = zero_cluster(node.first_cluster);
        if (ze.is_err()) return ze;
        node.dirty = true;
    }

    if (offset > as<u64>(node.size)) {
        const Error ze = zero_file_range(node, node.size, as<u32>(offset) - node.size);
        if (ze.is_err()) return ze;
    }

    const u32 target_cidx = as<u32>(offset / as<u64>(cb));
    auto c_res = cluster_at_index(node.first_cluster, target_cidx, true);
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
            auto nr = read_fat_entry(cur_clus);
            if (nr.is_err()) return nr.error();
            if (nr.value() >= kFatEocMin || nr.value() < 2u) {
                auto a_res = alloc_cluster(cur_clus);
                if (a_res.is_err()) return a_res.error();
                cur_clus = a_res.value();
                if ((src.size() - done) < as<usize>(cb)) {
                    const Error ze = zero_cluster(cur_clus);
                    if (ze.is_err()) return ze;
                }
            } else {
                cur_clus = nr.value();
            }
        }
    }

    const u32 new_end = as<u32>(offset + as<u64>(done));
    if (new_end > node.size) {
        node.size = new_end;
    }
    node.mtime_ns = wall_clock_ns();
    node.dirty = true;
    return done;
}

Result<usize> Fat32Filesystem::pwrite_file(i64 fs_handle, u64 offset, ByteRef src) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return pwrite_file_locked(fs_handle, offset, src);
}

Result<usize> Fat32Filesystem::append_file(i64 fs_handle, ByteRef src, u64& out_new_end) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    const u64 start = as<u64>(m_nodes[h.node_idx].size);
    auto res = pwrite_file_locked(fs_handle, start, src);
    if (res.is_ok()) {
        out_new_end = as<u64>(m_nodes[h.node_idx].size);
    }
    return res;
}

Result<u64> Fat32Filesystem::file_size(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    return as<u64>(m_nodes[h.node_idx].size);
}

Error Fat32Filesystem::resize_file_locked(i64 fs_handle, u64 new_size) noexcept {
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (new_size > as<u64>(Limits<u32>::kMax)) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active || !h.writable) return Error{ErrorCode::InvalidArgument, 0};
    OpenNode& node = m_nodes[h.node_idx];

    const u32 target = as<u32>(new_size);
    const u32 cb = cluster_bytes();
    if (target == 0u) {
        if (node.first_cluster >= 2u) {
            const Error fe = free_chain(node.first_cluster);
            if (fe.is_err()) return fe;
            node.first_cluster = 0u;
        }
    } else if (target < node.size && node.first_cluster >= 2u) {
        const u32 keep_last_idx = (target - 1u) / cb;
        auto last_res = cluster_at_index(node.first_cluster, keep_last_idx, false);
        if (last_res.is_ok()) {
            const u32 last_clus = last_res.value();
            auto nr = read_fat_entry(last_clus);
            if (nr.is_ok() && nr.value() >= 2u && nr.value() < kFatEocMin) {
                keel::discard(write_fat_entry(last_clus, kFatEoc));
                keel::discard(free_chain(nr.value()));
            }
        }
    } else if (target > node.size) {
        const Error ze = zero_file_range(node, node.size, target - node.size);
        if (ze.is_err()) return ze;
    }

    node.size = target;
    node.mtime_ns = wall_clock_ns();
    node.dirty = true;
    return sync_node_metadata(node);
}

Error Fat32Filesystem::resize_file(i64 fs_handle, u64 new_size) noexcept {
    LockGuard<Mutex> lk(m_mu);
    return resize_file_locked(fs_handle, new_size);
}

Error Fat32Filesystem::flush_file(i64 fs_handle) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (fs_handle <= 0 || as<usize>(fs_handle - 1) >= kMaxHandles) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const OpenHandle& h = m_handles[as<usize>(fs_handle - 1)];
    if (!h.active) return Error{ErrorCode::InvalidArgument, 0};
    Error err = sync_node_metadata(m_nodes[h.node_idx]);
    if (err.is_err()) return err;
    err = write_fsinfo();
    if (err.is_err()) return err;
    return m_dev->flush();
}

Error Fat32Filesystem::sync() noexcept {
    LockGuard<Mutex> lk(m_mu);
    for (usize i = 0u; i < kMaxOpenNodes; ++i) {
        if (m_nodes[i].active && m_nodes[i].dirty) {
            const Error e = sync_node_metadata(m_nodes[i]);
            if (e.is_err()) return e;
        }
    }
    const Error fi_err = write_fsinfo();
    if (fi_err.is_err()) return fi_err;
    return m_dev ? m_dev->flush() : Error::ok();
}

} // namespace keel::bare
