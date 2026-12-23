#pragma once

#include "keel/array.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/memory.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

// ELF64 kernel modules use System V AMD64 ABI on x86_64 even when the UEFI kernel uses ms_abi.
#if defined(KEEL_FREESTANDING) && (defined(__x86_64__) || defined(_M_X64))
#define KEEL_BARE_KMOD_ABI __attribute__((sysv_abi))
#else
#define KEEL_BARE_KMOD_ABI
#endif

namespace keel::bare {

inline constexpr usize kKmodSigTrailerBytes = 88u;
inline constexpr u32 kKmodSigAlgEd25519 = 1u;
inline constexpr u32 kKmodMaxTrustedKeys = 8u;
inline constexpr u32 kKmodFlagGlobal = 1u << 0;

using KmodEd25519VerifyFn = bool (*)(const StaticArray<u8, 32>& pub_key,
                                     ByteRef message,
                                     const StaticArray<u8, 64>& signature) noexcept;

using KmodEd25519SignFn = void (*)(const StaticArray<u8, 32>& secret_seed,
                                   ByteRef message,
                                   StaticArray<u8, 64>& out_signature) noexcept;

struct KmodHandle {
    u64 id = 0u;
    void* opaque = nullptr;
};

struct KmodVmLayout {
    u64 head_guard_va = 0u;
    u64 load_base_va = 0u;
    u64 text_va = 0u;
    u64 rodata_va = 0u;
    u64 data_va = 0u;
    u64 tail_guard_va = 0u;
    usize mapped_pages = 0u;
};

// Portable keyring and KMODSIG1 trailer verification/signing API (works on Host and Bare-Metal).
void kmod_set_ed25519_verifier(KmodEd25519VerifyFn verify_fn) noexcept;
[[nodiscard]] Error kmod_add_trusted_key(u32 key_id, const StaticArray<u8, 32>& pub_key) noexcept;
void kmod_clear_trusted_keys() noexcept;
[[nodiscard]] Result<ByteRef> kmod_verify_signed_image(ByteRef signed_blob) noexcept;
[[nodiscard]] Result<Array<u8>> kmod_sign_image_with(ByteRef raw_elf,
                                                     u32 key_id,
                                                     KmodEd25519SignFn sign_fn,
                                                     const StaticArray<u8, 32>& secret_seed,
                                                     Allocator* alloc = nullptr);

// Kernel symbol registry (shared portable API).
[[nodiscard]] Error kmod_register_symbol(StringRef name, void* addr) noexcept;
[[nodiscard]] void* kmod_find_kernel_symbol(StringRef name) noexcept;

#if defined(KEEL_FREESTANDING)
// Initializes the kernel module loader and registers built-in KEEL_BARE_KMOD_ABI runtime exports.
void kmod_init(PageBitmapAllocator& pages) noexcept;

// Verifies Ed25519 signature, maps into KernelVM with Guard Pages + strict W^X + RELRO, runs DT_INIT_ARRAY.
[[nodiscard]] Result<void*> kmod_load_from_bytes(ByteRef signed_blob,
                                                 StringRef logical_path,
                                                 u32 flags = 0u) noexcept;
[[nodiscard]] Result<void*> kmod_load_file(StringRef path, u32 flags = 0u) noexcept;
[[nodiscard]] void* kmod_lookup_symbol(void* handle, StringRef name) noexcept;
[[nodiscard]] Result<String> kmod_path_from_address(const void* addr, Allocator* alloc = nullptr);
[[nodiscard]] KmodVmLayout kmod_query_layout(const void* handle) noexcept;
void kmod_unload(void* handle) noexcept;
[[nodiscard]] usize kmod_loaded_count() noexcept;
#endif

} // namespace keel::bare
