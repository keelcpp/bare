#include "keel/bare/random.h"
#include "keel/os_random.h"

namespace keel::bare {

Error hw_random_bytes(MutByteRef out) noexcept {
    if (out.empty()) return Error::ok();
    return keel::os_random_bytes(out);
}

} // namespace keel::bare
