// Lightweight background test process: yields until terminated via `kill`.

#include <cstdint>

#include "crt/io.h"
#include "crt/syscall.h"

int main(int argc, char** argv) {
    user::println("[spin] running (pid={} tid={})", user::sys::getpid(), user::sys::gettid());
    if(argc > 1) {
        for(int i = 0; i < argc; ++i) {
            user::println("[spin] argv[{}]={}", i, argv[i] != nullptr ? argv[i] : "(null)");
        }
    }
    while(true) {
        user::sys::yield();
    }
}
