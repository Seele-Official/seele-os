// Host C++26 Node-API addon (`seele_fs_napi.node`).
//
// Exposes pure in-memory filesystem primitives over JS Uint8Array/Buffer slices
// backed directly by kernel `fs::FatFs` + `fs::Namespace`. Mounted volumes are
// returned as GC-finalized `Napi::External` handles; deterministic disposal
// (`using` / `Disposable`) is layered on top in TypeScript.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "napi_reflect.h"
#include "dev/block_device.h"
#include "fs/fatfs/fatfs.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "uapi/syscall.h"
#include "util/path.h"
#include "util/result.h"

namespace {

constexpr uint32_t BLOCK_SIZE = 512;
constexpr std::size_t IO_CHUNK_BYTES = 64U * 1024U;
constexpr std::size_t READDIR_BATCH = 32;
constexpr std::size_t MAX_VOLUME_LABEL_LEN = 11;

template <typename T>
[[nodiscard]] T unwrap(Result<T> result, std::string_view op) {
    if(!result) {
        throw std::runtime_error(std::format("{} failed (errno={})", op, result.error()));
    }
    return std::move(*result);
}

void unwrap(Result<void> result, std::string_view op) {
    if(!result) {
        throw std::runtime_error(std::format("{} failed (errno={})", op, result.error()));
    }
}

void check_block_span(std::span<const std::byte> bytes) {
    if(bytes.empty() || (bytes.size() % BLOCK_SIZE) != 0) {
        throw std::out_of_range(
            std::format("buffer: must be a non-empty multiple of {} bytes", BLOCK_SIZE));
    }
}

[[nodiscard]] fs::FatFormatType parse_fat_type(std::string_view fs_type) {
    if(fs_type == "fat") {
        return fs::FatFormatType::Auto;
    }
    if(fs_type == "fat16") {
        return fs::FatFormatType::Fat;
    }
    if(fs_type == "fat32") {
        return fs::FatFormatType::Fat32;
    }
    throw std::invalid_argument(std::format("fsType: unsupported filesystem '{}'", fs_type));
}

void check_abs_path(std::string_view path) {
    if(!PathView{path}.is_absolute()) {
        throw std::invalid_argument("path: must be an absolute path");
    }
}

[[nodiscard]] fs::Mode parse_mode(std::optional<double> raw, fs::Mode fallback) {
    if(!raw) {
        return fallback;
    }
    constexpr double MAX_PERM = static_cast<double>(std::to_underlying(fs::Mode::PermMask));
    if(!std::isfinite(*raw) || std::floor(*raw) != *raw || *raw < 0.0 || *raw > MAX_PERM) {
        throw std::out_of_range("mode: expected integer permission bits in [0, 0o777]");
    }
    return fs::Mode{static_cast<uint32_t>(*raw)};
}

class SpanBlockDevice final : public dev::BlockDevice {
public:
    explicit SpanBlockDevice(std::span<std::byte> bytes) noexcept :
        m_bytes(bytes), m_info{.block_size = BLOCK_SIZE,
                               .block_count = bytes.size() / BLOCK_SIZE,
                               .read_only = false,
                               .supports_flush = false} {}

    void rebind(std::span<std::byte> bytes) noexcept {
        m_bytes = bytes;
    }

    [[nodiscard]] std::size_t byte_size() const noexcept {
        return m_bytes.size();
    }

    [[nodiscard]] const dev::block_info& info() const noexcept override {
        return m_info;
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override {
        std::ranges::copy(m_bytes.subspan(static_cast<std::size_t>(lba) * BLOCK_SIZE, out.size()),
                          out.begin());
        return {};
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override {
        std::ranges::copy(
            data,
            m_bytes.subspan(static_cast<std::size_t>(lba) * BLOCK_SIZE, data.size()).begin());
        return {};
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        return {};
    }

private:
    std::span<std::byte> m_bytes{};
    dev::block_info m_info{};
};

class MountedVolume final {
public:
    MountedVolume(Napi::Reference<Napi::Uint8Array> buffer_ref, std::span<std::byte> bytes) noexcept
        : m_buffer_ref(std::move(buffer_ref)), m_blk(bytes) {}

    MountedVolume(const MountedVolume&) = delete;
    MountedVolume& operator= (const MountedVolume&) = delete;

    [[nodiscard]] static std::unique_ptr<MountedVolume> create(Napi::Uint8Array u8,
                                                               std::span<std::byte> bytes) {
        auto vol = std::make_unique<MountedVolume>(Napi::Persistent(u8), bytes);
        auto mounted = unwrap(fs::FatFs::mount(vol->m_blk), "mountVolume");
        vol->m_ns = unwrap(fs::Namespace::make(std::move(mounted)), "mountVolume");
        return vol;
    }

    [[nodiscard]] fs::Namespace& ns() {
        Napi::Uint8Array u8 = m_buffer_ref.Value();
        if(u8.IsEmpty() ||
           napi_bridge::is_detached_array_buffer(m_buffer_ref.Env(), u8.ArrayBuffer())) {
            throw std::runtime_error("volume backing buffer is detached");
        }
        if(u8.ElementLength() != m_blk.byte_size()) {
            throw std::runtime_error("volume backing buffer size changed");
        }
        m_blk.rebind({reinterpret_cast<std::byte*>(u8.Data()), u8.ElementLength()});
        return *m_ns;
    }

private:
    // Reverse destruction order: unmount `m_ns` before destroying `m_blk`, and
    // keep the JS backing buffer pinned in `m_buffer_ref` until both are gone.
    Napi::Reference<Napi::Uint8Array> m_buffer_ref{};
    SpanBlockDevice m_blk;
    RefPtr<fs::Namespace> m_ns{};
};

// Boxed pointer held inside `Napi::External<volume_box>` so explicit unmount
// resets `vol` immediately while GC finalization safely frees the box later.
struct volume_box {
    std::unique_ptr<MountedVolume> vol{};
};

[[nodiscard]] fs::Namespace& require_ns(volume_box* box) {
    if(!box->vol) {
        throw std::runtime_error("volume handle is closed");
    }
    return box->vol->ns();
}

// Reflected verbatim into `{ name, isDir, size, mode, mtime }`.
struct js_stat_info {
    std::string name;
    bool isDir = false;
    uint64_t size = 0;
    uint32_t mode = 0;
    uint64_t mtime = 0;
};

[[nodiscard]] js_stat_info to_js_stat_info(const fs::stat_info& info) {
    return {
        .name = std::string{info.name.view()},
        .isDir = fs::is_dir(info.id),
        .size = info.length,
        .mode = std::to_underlying(fs::perm_bits(info.mode)),
        .mtime = info.mtime,
    };
}

}  // namespace

namespace napi_bridge {

template <>
struct Bridge<volume_box*> {
    static volume_box* as(Arg arg) {
        if(!arg.value.IsExternal()) {
            arg.type_error("expected volume handle");
        }
        return arg.value.As<Napi::External<volume_box>>().Data();
    }
};

}  // namespace napi_bridge

namespace {

class FsModule final {
public:
    static void formatVolume(std::span<std::byte> buffer,
                             std::string fsType,
                             std::optional<std::string> label) {
        check_block_span(buffer);
        const fs::FatFormatType type = parse_fat_type(fsType);
        if(label && label->size() > MAX_VOLUME_LABEL_LEN) {
            throw std::out_of_range(
                std::format("label: exceeds {} characters", MAX_VOLUME_LABEL_LEN));
        }
        SpanBlockDevice blk{buffer};
        unwrap(fs::FatFs::format(blk, {.type = type, .label = label.value_or("")}), "formatVolume");
    }

    [[nodiscard]] static Napi::External<volume_box> mountVolume(Napi::Env env,
                                                                Napi::Uint8Array buffer,
                                                                std::string fsType) {
        const std::span<std::byte> bytes{reinterpret_cast<std::byte*>(buffer.Data()),
                                         buffer.ElementLength()};
        check_block_span(bytes);
        (void)parse_fat_type(fsType);
        auto box = std::make_unique<volume_box>(MountedVolume::create(buffer, bytes));
        auto ext = Napi::External<volume_box>::New(env, box.get(), [](Napi::Env, volume_box* b) {
            delete b;
        });
        box.release();
        return ext;
    }

    static void unmountVolume(volume_box* handle) {
        handle->vol.reset();
    }

    static void mkdir(volume_box* handle, std::string path, std::optional<double> mode) {
        check_abs_path(path);
        unwrap(require_ns(handle).mkdir(path, parse_mode(mode, fs::Mode::DefaultDir)), "mkdir");
    }

    static void writeFile(volume_box* handle,
                          std::string path,
                          std::span<const std::byte> data,
                          std::optional<double> mode) {
        check_abs_path(path);
        constexpr fs::OpenMode WRITE_TRUNC = fs::OpenMode::Write | fs::OpenMode::Trunc;
        const fs::Mode perm = parse_mode(mode, fs::Mode::DefaultFile);
        fs::Namespace& ns = require_ns(handle);

        auto file = ns.create(path, WRITE_TRUNC, perm);
        if(!file && file.error() == uapi::err::EXIST) {
            file = ns.open(path, WRITE_TRUNC);
        }
        auto opened = unwrap(std::move(file), "writeFile");
        while(!data.empty()) {
            const std::size_t n = unwrap(opened->write(data), "writeFile");
            if(n == 0) {
                throw std::runtime_error(std::format("writeFile failed (errno={})", uapi::err::IO));
            }
            data = data.subspan(n);
        }
    }

    [[nodiscard]] static std::vector<std::byte> readFile(volume_box* handle, std::string path) {
        check_abs_path(path);
        auto file = unwrap(require_ns(handle).open(path, fs::OpenMode::Read), "readFile");
        if(fs::is_dir(file->qid_info())) {
            throw std::runtime_error(std::format("readFile failed (errno={})", uapi::err::ISDIR));
        }
        std::vector<std::byte> out;
        std::vector<std::byte> chunk(IO_CHUNK_BYTES);
        while(const std::size_t n = unwrap(file->read(chunk), "readFile")) {
            out.append_range(std::span{chunk}.first(n));
        }
        return out;
    }

    [[nodiscard]] static std::vector<js_stat_info> readdir(volume_box* handle, std::string path) {
        check_abs_path(path);
        auto dir = unwrap(require_ns(handle).open(path, fs::OpenMode::Read), "readdir");
        if(!fs::is_dir(dir->qid_info())) {
            throw std::runtime_error(std::format("readdir failed (errno={})", uapi::err::NOTDIR));
        }
        std::vector<js_stat_info> entries;
        std::array<fs::dir_entry, READDIR_BATCH> batch{};
        while(const std::size_t n = unwrap(dir->read_dir(batch), "readdir")) {
            entries.append_range(std::span{batch}.first(n) |
                                 std::views::transform(to_js_stat_info));
        }
        return entries;
    }

    [[nodiscard]] static js_stat_info stat(volume_box* handle, std::string path) {
        check_abs_path(path);
        return to_js_stat_info(unwrap(require_ns(handle).stat(path), "stat"));
    }

    static void remove(volume_box* handle, std::string path) {
        check_abs_path(path);
        unwrap(require_ns(handle).remove(path), "remove");
    }
};

Napi::Object init_addon(Napi::Env env, Napi::Object exports) {
    napi_bridge::export_static<FsModule>(env, exports);
    return exports;
}

}  // namespace

NODE_API_MODULE(NODE_GYP_MODULE_NAME, init_addon)
