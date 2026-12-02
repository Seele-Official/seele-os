// Lightweight background test process: yields until terminated via `kill`.

#include <cstdint>

#include "crt/io.h"
#include "crt/syscall.h"

int main() {
    user::println("[spin] running (pid={} tid={})", user::sys::getpid(), user::sys::gettid());
    while(true) {
        user::sys::yield();
    }
}
