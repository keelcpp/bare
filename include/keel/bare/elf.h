#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/function_ref.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"

namespace keel::bare {

// Standard ELF64 constants (little-endian).
inline constexpr u8  kElfClass64        = 2u;
inline constexpr u8  kElfData2Lsb       = 1u;
inline constexpr u16 kElfTypeExec       = 2u;
inline constexpr u16 kElfTypeDyn        = 3u;
inline constexpr u16 kElfMachineX86_64    = 62u;
inline constexpr u16 kElfMachineAArch64   = 183u;
inline constexpr u16 kElfMachineRiscv     = 243u;
inline constexpr u16 kElfMachineLoongArch = 258u;

inline constexpr u32 kPtNull     = 0u;
inline constexpr u32 kPtLoad     = 1u;
inline constexpr u32 kPtDynamic  = 2u;
inline constexpr u32 kPtPhdr     = 6u;
inline constexpr u32 kPtGnuRelro = 0x6474E552u;
inline constexpr u32 kPtGnuStack = 0x6474E551u;

inline constexpr u32 kPfX = 1u << 0;
inline constexpr u32 kPfW = 1u << 1;
inline constexpr u32 kPfR = 1u << 2;

inline constexpr i64 kDtNull         = 0;
inline constexpr i64 kDtNeeded       = 1;
inline constexpr i64 kDtPltRelSz     = 2;
inline constexpr i64 kDtHash         = 4;
inline constexpr i64 kDtStrTab       = 5;
inline constexpr i64 kDtSymTab       = 6;
inline constexpr i64 kDtRela         = 7;
inline constexpr i64 kDtRelaSz       = 8;
inline constexpr i64 kDtRelaEnt      = 9;
inline constexpr i64 kDtStrSz        = 10;
inline constexpr i64 kDtSymEnt       = 11;
inline constexpr i64 kDtPltRel       = 20;
inline constexpr i64 kDtJmpRel       = 23;
inline constexpr i64 kDtInitArray    = 25;
inline constexpr i64 kDtFiniArray    = 26;
inline constexpr i64 kDtInitArraySz  = 27;
inline constexpr i64 kDtFiniArraySz  = 28;
inline constexpr i64 kDtGnuHash      = 0x6FFFFEF5LL;

inline constexpr u8  kStbLocal  = 0u;
inline constexpr u8  kStbGlobal = 1u;
inline constexpr u8  kStbWeak   = 2u;
inline constexpr u16 kShnUndef  = 0u;

// x86_64 relocation types
inline constexpr u32 kRX86_64None     = 0u;
inline constexpr u32 kRX86_64_64      = 1u;
inline constexpr u32 kRX86_64GlobDat  = 6u;
inline constexpr u32 kRX86_64JumpSlot = 7u;
inline constexpr u32 kRX86_64Relative = 8u;

// AArch64 relocation types
inline constexpr u32 kRAArch64None     = 0u;
inline constexpr u32 kRAArch64Abs64    = 257u;
inline constexpr u32 kRAArch64GlobDat  = 1025u;
inline constexpr u32 kRAArch64JumpSlot = 1026u;
inline constexpr u32 kRAArch64Relative = 1027u;

// RISC-V relocation types
inline constexpr u32 kRRiscvNone     = 0u;
inline constexpr u32 kRRiscv64       = 2u;
inline constexpr u32 kRRiscvRelative = 3u;
inline constexpr u32 kRRiscvJumpSlot = 5u;

// LoongArch relocation types
inline constexpr u32 kRLarchNone     = 0u;
inline constexpr u32 kRLarch64       = 2u;
inline constexpr u32 kRLarchRelative = 3u;
inline constexpr u32 kRLarchJumpSlot = 5u;

inline constexpr usize kElfMaxLoadSegments = 16u;

struct Elf64Ehdr {
    u8  e_ident[16];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
};
static_assert(sizeof(Elf64Ehdr) == 64u, "Elf64Ehdr must be 64 bytes");

struct Elf64Phdr {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
};
static_assert(sizeof(Elf64Phdr) == 56u, "Elf64Phdr must be 56 bytes");

struct Elf64Dyn {
    i64 d_tag;
    u64 d_val;
};
static_assert(sizeof(Elf64Dyn) == 16u, "Elf64Dyn must be 16 bytes");

struct Elf64Sym {
    u32 st_name;
    u8  st_info;
    u8  st_other;
    u16 st_shndx;
    u64 st_value;
    u64 st_size;
};
static_assert(sizeof(Elf64Sym) == 24u, "Elf64Sym must be 24 bytes");

struct Elf64Rela {
    u64 r_offset;
    u64 r_info;
    i64 r_addend;
};
static_assert(sizeof(Elf64Rela) == 24u, "Elf64Rela must be 24 bytes");

struct Elf64LoadSegment {
    u64 vaddr = 0u;
    u64 memsz = 0u;
    u64 file_offset = 0u;
    u64 filesz = 0u;
    u32 flags = 0u;
    u64 align = 0u;
};

struct Elf64ParsedImage {
    u16 type = 0u;
    u16 machine = 0u;
    u64 entry_vaddr = 0u;

    usize segment_count = 0u;
    StaticArray<Elf64LoadSegment, kElfMaxLoadSegments> segments{};

    u64 vaddr_min_page = 0u;
    u64 vaddr_max_page = 0u;
    usize span_pages = 0u;

    bool has_relro = false;
    u64 relro_vaddr = 0u;
    u64 relro_memsz = 0u;

    bool has_dynamic = false;
    u64 dynamic_vaddr = 0u;
    u64 dynamic_memsz = 0u;

    u64 symtab_vaddr = 0u;
    u64 strtab_vaddr = 0u;
    u64 strtab_size = 0u;
    u64 rela_vaddr = 0u;
    u64 rela_size = 0u;
    u64 jmprel_vaddr = 0u;
    u64 jmprel_size = 0u;
    u64 init_array_vaddr = 0u;
    u64 init_array_size = 0u;
    u64 fini_array_vaddr = 0u;
    u64 fini_array_size = 0u;
    usize sym_count = 0u;
    u64 hash_vaddr = 0u;
    u64 gnu_hash_vaddr = 0u;
};

[[nodiscard]] constexpr u16 current_elf_machine() noexcept {
#if defined(__aarch64__) || defined(_M_ARM64)
    return kElfMachineAArch64;
#elif defined(__riscv) && (__riscv_xlen == 64)
    return kElfMachineRiscv;
#elif defined(__loongarch64)
    return kElfMachineLoongArch;
#else
    return kElfMachineX86_64;
#endif
}

// Strict ELF64 parser & security validator (enforces W^X, non-executable stack, bounds, overflow checks).
[[nodiscard]] Result<Elf64ParsedImage> parse_elf64_image(ByteRef elf_bytes, u16 expected_machine) noexcept;

// Resolves a relocation target offset inside a parsed image to a runtime pointer via `vaddr_to_ptr`.
using ElfVaddrResolver = FunctionRef<u8*(u64 rel_vaddr, usize len)>;
using ElfSymbolResolver = FunctionRef<void*(StringRef name)>;

// Applies all DT_RELA and DT_JMPREL relocations to a loaded ELF64 image mapped at `load_bias`.
[[nodiscard]] Error apply_elf64_relocations(const Elf64ParsedImage& img,
                                            u64 load_bias,
                                            ElfVaddrResolver map_vaddr,
                                            ElfSymbolResolver resolve_external) noexcept;

// Looks up an exported (defined, GLOBAL or WEAK) symbol by exact name in a loaded ELF64 image.
[[nodiscard]] void* lookup_elf64_export_symbol(const Elf64ParsedImage& img,
                                               u64 load_bias,
                                               StringRef name,
                                               ElfVaddrResolver map_vaddr) noexcept;

} // namespace keel::bare
