#include "dev/power.h"
#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"

namespace uapi::abi {

extern "C" int64_t sys_shutdown(uint16_t code) noexcept {
    if(!dev::can_poweroff()) {
        return uapi::err::NODEV;
    }
    dev::poweroff(code);
}

}  // namespace uapi::abi
