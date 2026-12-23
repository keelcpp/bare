#include "keel/bare/elf.h"
#include "keel/bare/arch.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 read_u16_le(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8u));
}

[[nodiscard]] u32 read_u32_le(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8u) |
           (as<u32>(p[2]) << 16u) |
           (as<u32>(p[3]) << 24u);
}

[[nodiscard]] u64 read_u64_le(const u8* p) noexcept {
    return as<u64>(read_u32_le(p)) | (as<u64>(read_u32_le(p + 4u)) << 32u);
}

[[nodiscard]] i64 read_i64_le(const u8* p) noexcept {
    return bit_cast<i64>(read_u64_le(p));
}

[[nodiscard]] bool read_file_slice(ByteRef elf, u64 offset, usize len, const u8*& out_ptr) noexcept {
    if (offset > as<u64>(elf.size()) || as<u64>(len) > as<u64>(elf.size()) - offset) {
        return false;
    }
    out_ptr = elf.data() + as<usize>(offset);
    return true;
}

[[nodiscard]] bool vaddr_to_file_offset(const Elf64ParsedImage& img, u64 vaddr, usize len, u64& out_off) noexcept {
    for (usize i = 0u; i < img.segment_count; ++i) {
        const Elf64LoadSegment& seg = img.segments[i];
        if (vaddr >= seg.vaddr && vaddr < seg.vaddr + seg.filesz) {
            const u64 rel = vaddr - seg.vaddr;
            if (as<u64>(len) <= seg.filesz - rel) {
                out_off = seg.file_offset + rel;
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] usize count_syms_from_hash(const Elf64ParsedImage& img, ByteRef elf) noexcept {
    if (img.hash_vaddr != 0u) {
        u64 off = 0u;
        const u8* p = nullptr;
        if (vaddr_to_file_offset(img, img.hash_vaddr, 8u, off) && read_file_slice(elf, off, 8u, p)) {
            const u32 nchain = read_u32_le(p + 4u);
            return as<usize>(nchain);
        }
    }
    if (img.gnu_hash_vaddr != 0u) {
        u64 off = 0u;
        const u8* hdr = nullptr;
        if (!vaddr_to_file_offset(img, img.gnu_hash_vaddr, 16u, off) || !read_file_slice(elf, off, 16u, hdr)) {
            return 0u;
        }
        const u32 nbuckets = read_u32_le(hdr + 0u);
        const u32 symoffset = read_u32_le(hdr + 4u);
        const u32 bloom_size = read_u32_le(hdr + 8u);
        if (nbuckets == 0u) return as<usize>(symoffset);
        const u64 buckets_va = img.gnu_hash_vaddr + 16u + as<u64>(bloom_size) * 8u;
        const u64 buckets_bytes = as<u64>(nbuckets) * 4u;
        if (buckets_bytes > as<u64>(elf.size())) return 0u;
        u64 b_off = 0u;
        const u8* b_ptr = nullptr;
        if (!vaddr_to_file_offset(img, buckets_va, as<usize>(buckets_bytes), b_off) ||
            !read_file_slice(elf, b_off, as<usize>(buckets_bytes), b_ptr)) {
            return 0u;
        }
        u32 max_sym = 0u;
        for (u32 i = 0u; i < nbuckets; ++i) {
            const u32 val = read_u32_le(b_ptr + as<usize>(i) * 4u);
            if (val > max_sym) max_sym = val;
        }
        if (max_sym < symoffset) return as<usize>(symoffset);
        const u64 chain_va = buckets_va + buckets_bytes + as<u64>(max_sym - symoffset) * 4u;
        u32 idx = max_sym;
        for (u32 step = 0u; step < 65536u; ++step) {
            u64 c_off = 0u;
            const u8* c_ptr = nullptr;
            const u64 cur_va = chain_va + as<u64>(step) * 4u;
            if (!vaddr_to_file_offset(img, cur_va, 4u, c_off) || !read_file_slice(elf, c_off, 4u, c_ptr)) {
                break;
            }
            const u32 h = read_u32_le(c_ptr);
            ++idx;
            if ((h & 1u) != 0u) return as<usize>(idx);
        }
    }
    return 0u;
}

[[nodiscard]] bool cstr_eq_bounded(const char* sym_name, usize max_len, StringRef target) noexcept {
    if (!sym_name) return false;
    usize len = 0u;
    while (len < max_len && sym_name[len] != '\0') {
        ++len;
    }
    if (len == max_len) return false;
    return StringRef(sym_name, len) == target;
}

[[nodiscard]] bool resolve_sym_addr(const Elf64ParsedImage& img,
                                    u64 load_bias,
                                    u32 sym_idx,
                                    ElfVaddrResolver map_vaddr,
                                    ElfSymbolResolver resolve_external,
                                    u64& out_addr) noexcept {
    if (sym_idx == 0u) {
        out_addr = 0u;
        return true;
    }
    if (img.symtab_vaddr == 0u || img.strtab_vaddr == 0u || img.strtab_size == 0u) {
        return false;
    }
    if (img.sym_count > 0u && as<usize>(sym_idx) >= img.sym_count) {
        return false;
    }
    const u64 sym_va = img.symtab_vaddr + as<u64>(sym_idx) * sizeof(Elf64Sym);
    u8* sym_ptr = map_vaddr(sym_va, sizeof(Elf64Sym));
    if (!sym_ptr) return false;

    const u32 st_name = read_u32_le(sym_ptr + 0u);
    const u8 st_info = sym_ptr[4];
    const u16 st_shndx = read_u16_le(sym_ptr + 6u);
    const u64 st_value = read_u64_le(sym_ptr + 8u);
    const u8 bind = as<u8>(st_info >> 4u);

    if (st_shndx != kShnUndef) {
        out_addr = load_bias + st_value;
        return true;
    }
    if (as<u64>(st_name) >= img.strtab_size) return false;
    const usize max_name = as<usize>(img.strtab_size - as<u64>(st_name));
    u8* str_ptr = map_vaddr(img.strtab_vaddr + as<u64>(st_name), 1u);
    if (!str_ptr) return false;
    const char* name_c = reinterpret_cast<const char*>(str_ptr);
    usize nlen = 0u;
    while (nlen < max_name && name_c[nlen] != '\0') ++nlen;
    if (nlen == max_name) return false;

    void* ext = resolve_external(StringRef(name_c, nlen));
    if (ext) {
        out_addr = reinterpret_cast<u64>(ext);
        return true;
    }
    if (bind == kStbWeak) {
        out_addr = 0u;
        return true;
    }
    return false;
}

[[nodiscard]] Error apply_rela_table(const Elf64ParsedImage& img,
                                     u64 load_bias,
                                     u64 table_vaddr,
                                     u64 table_size,
                                     ElfVaddrResolver map_vaddr,
                                     ElfSymbolResolver resolve_external) noexcept {
    if (table_vaddr == 0u || table_size == 0u) return Error::ok();
    if ((table_size % sizeof(Elf64Rela)) != 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const usize count = as<usize>(table_size / sizeof(Elf64Rela));
    for (usize i = 0u; i < count; ++i) {
        u8* rp = map_vaddr(table_vaddr + as<u64>(i) * sizeof(Elf64Rela), sizeof(Elf64Rela));
        if (!rp) return Error{ErrorCode::InvalidData, 0};
        const u64 r_offset = read_u64_le(rp + 0u);
        const u64 r_info = read_u64_le(rp + 8u);
        const i64 r_addend = read_i64_le(rp + 16u);
        const u32 r_type = as<u32>(r_info & 0xFFFFFFFFULL);
        const u32 sym_idx = as<u32>(r_info >> 32u);

        u8* target = map_vaddr(r_offset, sizeof(u64));
        if (!target) return Error{ErrorCode::InvalidData, 0};

        u64 val = 0u;
        bool write_val = true;
        if (img.machine == kElfMachineX86_64) {
            switch (r_type) {
            case kRX86_64None:
                write_val = false;
                break;
            case kRX86_64Relative:
                val = as<u64>(as<i64>(load_bias) + r_addend);
                break;
            case kRX86_64_64:
            case kRX86_64GlobDat:
            case kRX86_64JumpSlot: {
                u64 sym_addr = 0u;
                if (!resolve_sym_addr(img, load_bias, sym_idx, map_vaddr, resolve_external, sym_addr)) {
                    return Error{ErrorCode::NotFound, as<i32>(sym_idx)};
                }
                val = (r_type == kRX86_64_64) ? as<u64>(as<i64>(sym_addr) + r_addend) : sym_addr;
                break;
            }
            default:
                return Error{ErrorCode::NotSupported, as<i32>(r_type)};
            }
        } else if (img.machine == kElfMachineAArch64) {
            switch (r_type) {
            case kRAArch64None:
                write_val = false;
                break;
            case kRAArch64Relative:
                val = as<u64>(as<i64>(load_bias) + r_addend);
                break;
            case kRAArch64Abs64:
            case kRAArch64GlobDat:
            case kRAArch64JumpSlot: {
                u64 sym_addr = 0u;
                if (!resolve_sym_addr(img, load_bias, sym_idx, map_vaddr, resolve_external, sym_addr)) {
                    return Error{ErrorCode::NotFound, as<i32>(sym_idx)};
                }
                val = (r_type == kRAArch64Abs64) ? as<u64>(as<i64>(sym_addr) + r_addend) : sym_addr;
                break;
            }
            default:
                return Error{ErrorCode::NotSupported, as<i32>(r_type)};
            }
        } else if (img.machine == kElfMachineRiscv) {
            switch (r_type) {
            case kRRiscvNone:
                write_val = false;
                break;
            case kRRiscvRelative:
                val = as<u64>(as<i64>(load_bias) + r_addend);
                break;
            case kRRiscv64:
            case kRRiscvJumpSlot: {
                u64 sym_addr = 0u;
                if (!resolve_sym_addr(img, load_bias, sym_idx, map_vaddr, resolve_external, sym_addr)) {
                    return Error{ErrorCode::NotFound, as<i32>(sym_idx)};
                }
                val = (r_type == kRRiscv64)
                          ? as<u64>(as<i64>(sym_addr) + r_addend)
                          : (sym_addr != 0u ? as<u64>(as<i64>(sym_addr) + r_addend) : 0u);
                break;
            }
            default:
                return Error{ErrorCode::NotSupported, as<i32>(r_type)};
            }
        } else if (img.machine == kElfMachineLoongArch) {
            switch (r_type) {
            case kRLarchNone:
                write_val = false;
                break;
            case kRLarchRelative:
                val = as<u64>(as<i64>(load_bias) + r_addend);
                break;
            case kRLarch64:
            case kRLarchJumpSlot: {
                u64 sym_addr = 0u;
                if (!resolve_sym_addr(img, load_bias, sym_idx, map_vaddr, resolve_external, sym_addr)) {
                    return Error{ErrorCode::NotFound, as<i32>(sym_idx)};
                }
                val = (r_type == kRLarch64)
                          ? as<u64>(as<i64>(sym_addr) + r_addend)
                          : (sym_addr != 0u ? as<u64>(as<i64>(sym_addr) + r_addend) : 0u);
                break;
            }
            default:
                return Error{ErrorCode::NotSupported, as<i32>(r_type)};
            }
        } else {
            return Error{ErrorCode::NotSupported, 0};
        }

        if (write_val) {
            mem_copy(target, &val, sizeof(u64));
        }
    }
    return Error::ok();
}

} // namespace

Result<Elf64ParsedImage> parse_elf64_image(ByteRef elf_bytes, u16 expected_machine) noexcept {
    if (elf_bytes.size() < sizeof(Elf64Ehdr)) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u8* e = elf_bytes.data();
    if (e[0] != 0x7Fu || e[1] != 'E' || e[2] != 'L' || e[3] != 'F' ||
        e[4] != kElfClass64 || e[5] != kElfData2Lsb || e[6] != 1u) {
        return Error{ErrorCode::InvalidData, 0};
    }

    Elf64ParsedImage img{};
    img.type = read_u16_le(e + 16u);
    img.machine = read_u16_le(e + 18u);
    const u32 version = read_u32_le(e + 20u);
    img.entry_vaddr = read_u64_le(e + 24u);
    const u64 phoff = read_u64_le(e + 32u);
    const u16 ehsize = read_u16_le(e + 52u);
    const u16 phentsize = read_u16_le(e + 54u);
    const u16 phnum = read_u16_le(e + 56u);

    if (version != 1u || ehsize < sizeof(Elf64Ehdr) || phentsize < sizeof(Elf64Phdr) || phnum == 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    if (img.type != kElfTypeDyn && img.type != kElfTypeExec) {
        return Error{ErrorCode::NotSupported, 0};
    }
    if (expected_machine != 0u && img.machine != expected_machine) {
        return Error{ErrorCode::NotSupported, 0};
    }
    if (img.machine != kElfMachineX86_64 &&
        img.machine != kElfMachineAArch64 &&
        img.machine != kElfMachineRiscv &&
        img.machine != kElfMachineLoongArch) {
        return Error{ErrorCode::NotSupported, 0};
    }
    if (phoff > as<u64>(elf_bytes.size())) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u64 ph_table_bytes = as<u64>(phnum) * as<u64>(phentsize);
    if (ph_table_bytes > as<u64>(elf_bytes.size()) - phoff) {
        return Error{ErrorCode::InvalidData, 0};
    }

    u64 min_va = Limits<u64>::kMax;
    u64 max_va = 0u;
    for (u16 i = 0u; i < phnum; ++i) {
        const u8* p = elf_bytes.data() + as<usize>(phoff + as<u64>(i) * as<u64>(phentsize));
        const u32 p_type = read_u32_le(p + 0u);
        const u32 p_flags = read_u32_le(p + 4u);
        const u64 p_offset = read_u64_le(p + 8u);
        const u64 p_vaddr = read_u64_le(p + 16u);
        const u64 p_filesz = read_u64_le(p + 32u);
        const u64 p_memsz = read_u64_le(p + 40u);
        const u64 p_align = read_u64_le(p + 48u);

        if (p_type == kPtGnuStack) {
            if ((p_flags & kPfX) != 0u) {
                return Error{ErrorCode::VerificationFailed, 0};
            }
            continue;
        }
        if (p_type == kPtGnuRelro) {
            if (p_memsz > 0u) {
                if (p_memsz > Limits<u64>::kMax - p_vaddr) return Error{ErrorCode::Overflow, 0};
                img.has_relro = true;
                img.relro_vaddr = p_vaddr;
                img.relro_memsz = p_memsz;
            }
            continue;
        }
        if (p_type == kPtDynamic) {
            if (p_memsz == 0u || p_memsz > Limits<u64>::kMax - p_vaddr) {
                return Error{ErrorCode::InvalidData, 0};
            }
            img.has_dynamic = true;
            img.dynamic_vaddr = p_vaddr;
            img.dynamic_memsz = p_memsz;
            continue;
        }
        if (p_type != kPtLoad) continue;

        // Enforce strict W^X invariant at the segment level.
        if ((p_flags & kPfW) != 0u && (p_flags & kPfX) != 0u) {
            return Error{ErrorCode::InvalidData, 0};
        }
        if (p_filesz > p_memsz) {
            return Error{ErrorCode::InvalidData, 0};
        }
        if (p_memsz > Limits<u64>::kMax - p_vaddr) {
            return Error{ErrorCode::Overflow, 0};
        }
        if (p_offset > as<u64>(elf_bytes.size()) || p_filesz > as<u64>(elf_bytes.size()) - p_offset) {
            return Error{ErrorCode::InvalidData, 0};
        }
        if (img.segment_count >= kElfMaxLoadSegments) {
            return Error{ErrorCode::Overflow, 0};
        }
        if (p_memsz == 0u) continue;

        const u64 seg_start_pg = align_down_page_u64(p_vaddr);
        const u64 seg_end_raw = p_vaddr + p_memsz;
        const u64 seg_end_pg = align_up_page_u64(seg_end_raw);
        if (seg_end_pg <= seg_start_pg) return Error{ErrorCode::Overflow, 0};

        // Reject overlapping 4 KiB pages with conflicting W and X permissions.
        for (usize j = 0u; j < img.segment_count; ++j) {
            const Elf64LoadSegment& prev = img.segments[j];
            const u64 ps = align_down_page_u64(prev.vaddr);
            const u64 pe = align_up_page_u64(prev.vaddr + prev.memsz);
            if (seg_start_pg < pe && ps < seg_end_pg) {
                const bool combined_w = ((p_flags | prev.flags) & kPfW) != 0u;
                const bool combined_x = ((p_flags | prev.flags) & kPfX) != 0u;
                if (combined_w && combined_x) {
                    return Error{ErrorCode::InvalidData, 0};
                }
            }
        }

        img.segments[img.segment_count++] = Elf64LoadSegment{
            p_vaddr, p_memsz, p_offset, p_filesz, p_flags, p_align
        };
        if (seg_start_pg < min_va) min_va = seg_start_pg;
        if (seg_end_pg > max_va) max_va = seg_end_pg;
    }

    if (img.segment_count == 0u || max_va <= min_va) {
        return Error{ErrorCode::InvalidData, 0};
    }
    img.vaddr_min_page = min_va;
    img.vaddr_max_page = max_va;
    const u64 span_bytes = max_va - min_va;
    if (span_bytes > as<u64>(64u * 1024u * 1024u)) {
        return Error{ErrorCode::Overflow, 0};
    }
    img.span_pages = as<usize>(span_bytes / as<u64>(kPageSize));

    // Parse PT_DYNAMIC table directly from file bytes.
    if (img.has_dynamic) {
        if ((img.dynamic_memsz % sizeof(Elf64Dyn)) != 0u) {
            return Error{ErrorCode::InvalidData, 0};
        }
        u64 dyn_off = 0u;
        const u8* dyn_ptr = nullptr;
        if (!vaddr_to_file_offset(img, img.dynamic_vaddr, as<usize>(img.dynamic_memsz), dyn_off) ||
            !read_file_slice(elf_bytes, dyn_off, as<usize>(img.dynamic_memsz), dyn_ptr)) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const usize dyn_count = as<usize>(img.dynamic_memsz / sizeof(Elf64Dyn));
        for (usize i = 0u; i < dyn_count; ++i) {
            const i64 tag = read_i64_le(dyn_ptr + i * sizeof(Elf64Dyn));
            const u64 val = read_u64_le(dyn_ptr + i * sizeof(Elf64Dyn) + 8u);
            if (tag == kDtNull) break;
            switch (tag) {
            case kDtSymTab: img.symtab_vaddr = val; break;
            case kDtStrTab: img.strtab_vaddr = val; break;
            case kDtStrSz: img.strtab_size = val; break;
            case kDtRela: img.rela_vaddr = val; break;
            case kDtRelaSz: img.rela_size = val; break;
            case kDtJmpRel: img.jmprel_vaddr = val; break;
            case kDtPltRelSz: img.jmprel_size = val; break;
            case kDtInitArray: img.init_array_vaddr = val; break;
            case kDtInitArraySz: img.init_array_size = val; break;
            case kDtFiniArray: img.fini_array_vaddr = val; break;
            case kDtFiniArraySz: img.fini_array_size = val; break;
            case kDtHash: img.hash_vaddr = val; break;
            case kDtGnuHash: img.gnu_hash_vaddr = val; break;
            case kDtRelaEnt:
                if (val != sizeof(Elf64Rela)) return Error{ErrorCode::InvalidData, 0};
                break;
            case kDtSymEnt:
                if (val != sizeof(Elf64Sym)) return Error{ErrorCode::InvalidData, 0};
                break;
            case kDtPltRel:
                if (val != as<u64>(kDtRela)) return Error{ErrorCode::NotSupported, 0};
                break;
            default:
                break;
            }
        }
        img.sym_count = count_syms_from_hash(img, elf_bytes);
    }

    return img;
}

Error apply_elf64_relocations(const Elf64ParsedImage& img,
                              u64 load_bias,
                              ElfVaddrResolver map_vaddr,
                              ElfSymbolResolver resolve_external) noexcept {
    const Error e1 = apply_rela_table(img, load_bias, img.rela_vaddr, img.rela_size, map_vaddr, resolve_external);
    if (e1.is_err()) return e1;
    return apply_rela_table(img, load_bias, img.jmprel_vaddr, img.jmprel_size, map_vaddr, resolve_external);
}

void* lookup_elf64_export_symbol(const Elf64ParsedImage& img,
                                 u64 load_bias,
                                 StringRef name,
                                 ElfVaddrResolver map_vaddr) noexcept {
    if (name.empty() || img.symtab_vaddr == 0u || img.strtab_vaddr == 0u || img.strtab_size == 0u) {
        return nullptr;
    }
    const usize limit = (img.sym_count > 0u) ? img.sym_count : 4096u;
    for (usize i = 1u; i < limit; ++i) {
        u8* sp = map_vaddr(img.symtab_vaddr + as<u64>(i) * sizeof(Elf64Sym), sizeof(Elf64Sym));
        if (!sp) break;
        const u32 st_name = read_u32_le(sp + 0u);
        const u8 st_info = sp[4];
        const u16 st_shndx = read_u16_le(sp + 6u);
        const u64 st_value = read_u64_le(sp + 8u);
        const u8 bind = as<u8>(st_info >> 4u);
        if (st_shndx == kShnUndef || (bind != kStbGlobal && bind != kStbWeak)) {
            continue;
        }
        if (as<u64>(st_name) >= img.strtab_size) continue;
        const usize max_n = as<usize>(img.strtab_size - as<u64>(st_name));
        u8* np = map_vaddr(img.strtab_vaddr + as<u64>(st_name), 1u);
        if (!np) continue;
        if (cstr_eq_bounded(reinterpret_cast<const char*>(np), max_n, name)) {
            return reinterpret_cast<void*>(as<usize>(load_bias + st_value));
        }
    }
    return nullptr;
}

} // namespace keel::bare
