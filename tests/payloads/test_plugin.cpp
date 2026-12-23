#include "keel/bare/kmod.h"
#include "keel/core.h"

extern "C" {
KEEL_BARE_KMOD_ABI void kmod_console_write(const char* ptr, keel::usize len) noexcept;
KEEL_BARE_KMOD_ABI void* kmod_alloc(keel::usize size, keel::usize align) noexcept;
KEEL_BARE_KMOD_ABI void kmod_free(void* ptr, keel::usize size, keel::usize align) noexcept;
KEEL_BARE_KMOD_ABI keel::u64 kmod_monotonic_ns() noexcept;
}

namespace {

using EventCallback = void (KEEL_BARE_KMOD_ABI*)(keel::u32 code) noexcept;

keel::u32 g_ctor_count = 0u;
keel::u32 g_call_count = 0u;
bool g_cxa_dtor_ran = false;
EventCallback g_fini_cb = nullptr;

// Non-trivial global C++ constructor/destructor probe executed via DT_INIT_ARRAY / __cxa_atexit.
struct PluginLifecycleProbe {
    keel::u32 token = 0u;
    PluginLifecycleProbe() noexcept {
        token = 0x4B4D4F44u; // "KMOD"
        ++g_ctor_count;
    }
    ~PluginLifecycleProbe() noexcept {
        g_cxa_dtor_ran = true;
    }
};

PluginLifecycleProbe g_probe{};

// DT_FINI_ARRAY hook runs AFTER __cxa_atexit destructors on unload.
__attribute__((destructor)) void plugin_fini_hook() noexcept {
    if (g_cxa_dtor_ran && g_fini_cb) {
        g_fini_cb(0xF101u);
    }
}

// Constant array of function pointers forces a .data.rel.ro / PT_GNU_RELRO section.
using MagicFn = keel::u32 (KEEL_BARE_KMOD_ABI*)() noexcept;
KEEL_BARE_KMOD_ABI keel::u32 helper_magic() noexcept { return 0x4B4D4F44u; }
extern "C" const MagicFn kRelroMagicTable[1] = {&helper_magic};

} // namespace

extern "C" {

KEEL_BARE_KMOD_ABI void kmod_set_fini_callback(EventCallback cb) noexcept {
    g_fini_cb = cb;
}

KEEL_BARE_KMOD_ABI keel::u32 kmod_plugin_magic() noexcept {
    ++g_call_count;
    if (g_ctor_count == 0u || g_probe.token != 0x4B4D4F44u) {
        return 0u;
    }
    return kRelroMagicTable[0]();
}

KEEL_BARE_KMOD_ABI keel::u32 kmod_ctor_count() noexcept {
    return g_ctor_count;
}

KEEL_BARE_KMOD_ABI keel::u32 kmod_transform_buffer(keel::u8* buf, keel::usize len) noexcept {
    ++g_call_count;
    void* tmp = kmod_alloc(len > 0u ? len : 16u, 16u);
    if (!tmp) return 0u;
    auto* tbytes = static_cast<keel::u8*>(tmp);
    keel::u32 checksum = 0u;
    for (keel::usize i = 0u; i < len; ++i) {
        const keel::u8 v = keel::as<keel::u8>(buf[i] ^ 0x5Au);
        tbytes[i] = v;
        buf[i] = v;
        checksum = keel::as<keel::u32>(checksum * 33u + v);
    }
    kmod_free(tmp, len > 0u ? len : 16u, 16u);
    const keel::u64 now_ns = kmod_monotonic_ns();
    if (now_ns == 0u) return 0u;
    static constexpr char kMsg[] = "[KMOD] transform ok\n";
    kmod_console_write(kMsg, sizeof(kMsg) - 1u);
    return checksum;
}

} // extern "C"
