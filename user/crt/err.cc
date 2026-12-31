#include "crt/err.h"

#include "uapi/syscall.h"

namespace user {

std::string_view err_text(int64_t err) noexcept {
    switch(err) {
        case uapi::err::PERM: return "permission denied";
        case uapi::err::NOENT: return "no such file or directory";
        case uapi::err::SRCH: return "no such process";
        case uapi::err::INTR: return "interrupted";
        case uapi::err::IO: return "I/O error";
        case uapi::err::TOOBIG: return "argument list too long";
        case uapi::err::NOEXEC: return "exec format error";
        case uapi::err::BADF: return "bad file descriptor";
        case uapi::err::NOMEM: return "out of memory";
        case uapi::err::ACCES: return "access denied";
        case uapi::err::FAULT: return "bad address";
        case uapi::err::BUSY: return "resource busy";
        case uapi::err::EXIST: return "already exists";
        case uapi::err::XDEV: return "cross-directory rename not supported";
        case uapi::err::NODEV: return "no such device";
        case uapi::err::NOTDIR: return "not a directory";
        case uapi::err::ISDIR: return "is a directory";
        case uapi::err::INVAL: return "invalid argument";
        case uapi::err::MFILE: return "too many open files";
        case uapi::err::NOSPC: return "no space left";
        case uapi::err::SPIPE: return "illegal seek on stream";
        case uapi::err::ROFS: return "read-only filesystem";
        case uapi::err::RANGE: return "buffer too small";
        case uapi::err::NAMETOOLONG: return "path too long";
        case uapi::err::NOTEMPTY: return "directory not empty";
        case uapi::err::NOTSUP: return "not supported";
        default: return "unknown error";
    }
}

}  // namespace user
