#include "keel/dynlib.h"
#include "keel/bare/kmod.h"

#if defined(KEEL_FREESTANDING)

namespace keel {

Result<String> dynlib_path_from_address(const void* addr, Allocator* alloc) {
    return bare::kmod_path_from_address(addr, alloc);
}

Result<DynLib> DynLib::open(StringRef path, DynLibFlags flags) {
    const u32 kflags = has_flag(flags, DynLibFlags::Global) ? bare::kKmodFlagGlobal : 0u;
    auto res = bare::kmod_load_file(path, kflags);
    if (res.is_err()) {
        return res.error();
    }
    return DynLib(res.value());
}

void* DynLib::symbol_raw(StringRef name) const {
    if (!m_handle) return nullptr;
    return bare::kmod_lookup_symbol(m_handle, name);
}

void DynLib::close() noexcept {
    if (m_handle) {
        bare::kmod_unload(m_handle);
        m_handle = nullptr;
    }
}

} // namespace keel

#endif // KEEL_FREESTANDING
