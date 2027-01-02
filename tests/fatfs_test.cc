#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fs/devfs.h"
#include "fs/fatfs/fatfs.h"
#include "fs/memfs.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "io/block_device.h"
#include "io/char_device.h"
#include "uapi/syscall.h"
#include "util/path.h"
#include <gtest/gtest.h>

namespace {

using namespace fs;

class RamBlockDevice final : public io::BlockDevice {
public:
    RamBlockDevice(uint32_t block_size,
                   uint64_t block_count,
                   bool read_only = false,
                   bool supports_flush = true) :
        m_info{.block_size = block_size,
               .block_count = block_count,
               .read_only = read_only,
               .supports_flush = supports_flush},
        m_data(block_size * block_count) {}

    [[nodiscard]] const io::block_info& info() const noexcept override {
        return m_info;
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override {
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(out.data(), m_data.data() + off, out.size());
        return {};
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override {
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(m_data.data() + off, data.data(), data.size());
        return {};
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        return {};
    }

private:
    io::block_info m_info{};
    std::vector<std::byte> m_data{};
};

class FakeCharDevice final : public io::CharDevice {
public:
    ~FakeCharDevice() noexcept = default;

    [[nodiscard]] Result<std::size_t> read(std::span<char> out) noexcept override {
        constexpr std::string_view MSG = "tty-ok";
        const std::size_t n = std::min(out.size(), MSG.size());
        std::memcpy(out.data(), MSG.data(), n);
        return n;
    }

    [[nodiscard]] Result<std::size_t> write(std::span<const char> data) noexcept override {
        m_written.append(data.data(), data.size());
        return data.size();
    }

    [[nodiscard]] std::string_view written() const noexcept {
        return m_written;
    }

private:
    std::string m_written{};
};

std::string read_all(OpenFile& file) {
    std::string result;
    std::array<std::byte, 512> buf{};
    for(;;) {
        const auto n = file.read(buf);
        EXPECT_TRUE(n.has_value()) << (n ? 0 : n.error());
        if(!n || *n == 0) {
            break;
        }
        result.append(reinterpret_cast<const char*>(buf.data()), *n);
    }
    return result;
}

Result<std::size_t> write_str(OpenFile& file, std::string_view text) {
    const auto* ptr = reinterpret_cast<const std::byte*>(text.data());
    return file.write(std::span<const std::byte>{ptr, text.size()});
}

Result<std::size_t> pwrite_str(OpenFile& file, uint64_t offset, std::string_view text) {
    const auto* ptr = reinterpret_cast<const std::byte*>(text.data());
    return file.pwrite(offset, std::span<const std::byte>{ptr, text.size()});
}

std::string pread_str(OpenFile& file, uint64_t offset, std::size_t len) {
    std::string out(len, '\0');
    const auto n =
        file.pread(offset,
                   std::span<std::byte>{reinterpret_cast<std::byte*>(out.data()), out.size()});
    EXPECT_TRUE(n.has_value()) << (n ? 0 : n.error());
    out.resize(n ? *n : 0);
    return out;
}

std::vector<std::string> list_names(const Namespace& ns, PathView path) {
    auto dir = ns.open(path, OpenMode::Read);
    EXPECT_TRUE(dir.has_value()) << path.view();
    if(!dir) {
        return {};
    }
    std::vector<std::string> names;
    std::array<dir_entry, 2> batch{};
    for(;;) {
        const auto n = (*dir)->read_dir(batch);
        EXPECT_TRUE(n.has_value()) << (n ? 0 : n.error());
        if(!n || *n == 0) {
            break;
        }
        for(std::size_t i = 0; i < *n; ++i) {
            names.emplace_back(batch[i].name.view());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

TEST(FatFsTest, DualPartitionSlicesSimultaneousMountAndIsolation) {
    // 8 MiB disk with two disjoint slices: Part 1 (2 MiB) and Part 2 (4 MiB).
    RamBlockDevice disk{512, 16384};
    auto esp_part = io::PartitionBlockDevice::make(disk, 2048, 4096);
    auto root_part = io::PartitionBlockDevice::make(disk, 6144, 8192);
    ASSERT_TRUE(esp_part.has_value());
    ASSERT_TRUE(root_part.has_value());

    ASSERT_TRUE(
        FatFs::format(*esp_part, {.type = FatFormatType::Auto, .label = "EFI"}).has_value());
    ASSERT_TRUE(FatFs::format(*root_part, {.type = FatFormatType::Auto, .label = "SEELE_ROOT"})
                    .has_value());

    auto esp_fs = FatFs::mount(*esp_part);
    auto root_fs = FatFs::mount(*root_part);
    ASSERT_TRUE(esp_fs.has_value()) << esp_fs.error();
    ASSERT_TRUE(root_fs.has_value()) << root_fs.error();

    auto esp_ns = Namespace::make(*esp_fs);
    auto root_ns = Namespace::make(*root_fs);
    ASSERT_TRUE(esp_ns.has_value());
    ASSERT_TRUE(root_ns.has_value());

    ASSERT_TRUE((*esp_ns)->mkdir("/EFI").has_value());
    ASSERT_TRUE((*esp_ns)->mkdir("/EFI/BOOT").has_value());
    {
        auto loader =
            (*esp_ns)->create("/EFI/BOOT/boot.bin", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(loader.has_value()) << loader.error();
        ASSERT_TRUE(write_str(**loader, "BOOT-STAGE-STUB").has_value());
    }

    ASSERT_TRUE((*root_ns)->mkdir("/bin").has_value());
    {
        auto sh = (*root_ns)->create("/bin/shell", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(sh.has_value()) << sh.error();
        ASSERT_TRUE(write_str(**sh, "ELF-SHELL-BINARY").has_value());
    }

    // Verify both volumes remain completely isolated.
    EXPECT_EQ((*esp_ns)->stat("/bin").error(), uapi::err::NOENT);
    EXPECT_EQ((*root_ns)->stat("/EFI").error(), uapi::err::NOENT);

    auto read_loader = (*esp_ns)->open("/EFI/BOOT/boot.bin", OpenMode::Read);
    ASSERT_TRUE(read_loader.has_value());
    EXPECT_EQ(read_all(**read_loader), "BOOT-STAGE-STUB");

    auto read_sh = (*root_ns)->open("/bin/shell", OpenMode::Read);
    ASSERT_TRUE(read_sh.has_value());
    EXPECT_EQ(read_all(**read_sh), "ELF-SHELL-BINARY");
}

TEST(FatFsTest, StrictFat32FormatAndPersistence) {
    // 36 MiB disk satisfies Microsoft's > 65525 cluster requirement for strict FAT32.
    RamBlockDevice disk{512, 36ULL * 2048};
    ASSERT_TRUE(
        FatFs::format(disk, {.type = FatFormatType::Fat32, .label = "SEELE32"}).has_value());

    {
        auto fs = FatFs::mount(disk);
        ASSERT_TRUE(fs.has_value()) << fs.error();
        auto ns = Namespace::make(*fs);
        ASSERT_TRUE(ns.has_value());

        auto f = (*ns)->create("/fat32_hello_world.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(write_str(**f, "fat32-verified").has_value());
    }

    // Remount and confirm data persisted on the FAT32 volume.
    auto fs2 = FatFs::mount(disk);
    ASSERT_TRUE(fs2.has_value()) << fs2.error();
    auto ns2 = Namespace::make(*fs2);
    ASSERT_TRUE(ns2.has_value());
    auto f2 = (*ns2)->open("/fat32_hello_world.txt", OpenMode::Read);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(read_all(**f2), "fat32-verified");
}

TEST(FatFsTest, LongFilenamesNestedDirsLargeClusterIoAndSparsePwrite) {
    RamBlockDevice disk{512, 4096};  // 2 MiB
    ASSERT_TRUE(FatFs::format(disk).has_value());
    auto fat = FatFs::mount(disk);
    ASSERT_TRUE(fat.has_value());
    auto ns = Namespace::make(*fat);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/alpha").has_value());
    ASSERT_TRUE((*ns)->mkdir("/alpha/nested_long_directory_name").has_value());

    constexpr PathView LFN_PATH =
        "/alpha/nested_long_directory_name/very_long_filename_exceeding_8_3_format.bin";

    // Write 24 KiB (> multiple clusters) with a deterministic pattern.
    std::vector<std::byte> payload(24 * 1024);
    for(std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>((i * 73 + 19) & 0xFFU);
    }

    {
        auto f = (*ns)->create(LFN_PATH, OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value()) << f.error();
        const auto written = (*f)->write(payload);
        ASSERT_TRUE(written.has_value());
        EXPECT_EQ(*written, payload.size());

        // Verify pread at arbitrary non-sector-aligned offset across cluster boundaries.
        std::array<std::byte, 4099> slice{};
        const auto n = (*f)->pread(7001, slice);
        ASSERT_TRUE(n.has_value());
        ASSERT_EQ(*n, slice.size());
        EXPECT_EQ(std::memcmp(slice.data(), payload.data() + 7001, slice.size()), 0);
    }

    // Re-open and verify entire 24 KiB payload.
    {
        auto f = (*ns)->open(LFN_PATH, OpenMode::Read);
        ASSERT_TRUE(f.has_value());
        const auto st = (*f)->stat();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->length, payload.size());
        EXPECT_EQ(st->name, "very_long_filename_exceeding_8_3_format.bin");

        std::vector<std::byte> readback(payload.size());
        std::size_t got = 0;
        while(got < readback.size()) {
            const auto n =
                (*f)->read(std::span<std::byte>{readback.data() + got, readback.size() - got});
            ASSERT_TRUE(n.has_value());
            ASSERT_GT(*n, 0u);
            got += *n;
        }
        EXPECT_EQ(readback, payload);
    }

    // Sparse pwrite past EOF must zero-fill the gap.
    {
        auto f = (*ns)->create("/alpha/sparse.dat", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(write_str(**f, "HEAD").has_value());
        ASSERT_TRUE(pwrite_str(**f, 1024, "TAIL").has_value());

        EXPECT_EQ(pread_str(**f, 0, 4), "HEAD");
        const std::string gap = pread_str(**f, 4, 1020);
        EXPECT_EQ(gap.size(), 1020u);
        EXPECT_TRUE(std::all_of(gap.begin(), gap.end(), [](char c) { return c == '\0'; }));
        EXPECT_EQ(pread_str(**f, 1024, 4), "TAIL");
    }

    // Verify paginated read_dir returns expected entries.
    EXPECT_EQ(list_names(**ns, "/alpha"),
              (std::vector<std::string>{"nested_long_directory_name", "sparse.dat"}));
}

TEST(FatFsTest, OpenModesTruncAppendRemoveOnCloseAndErrorCodes) {
    RamBlockDevice disk{512, 4096};
    ASSERT_TRUE(FatFs::format(disk).has_value());
    auto fat = FatFs::mount(disk);
    ASSERT_TRUE(fat.has_value());
    auto ns = Namespace::make(*fat);
    ASSERT_TRUE(ns.has_value());

    // Create initial file and verify duplicate create fails with EXIST.
    {
        auto f = (*ns)->create("/log.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(write_str(**f, "initial-content").has_value());
    }
    EXPECT_EQ((*ns)->create("/log.txt", OpenMode::ReadWrite, Mode::DefaultFile).error(),
              uapi::err::EXIST);

    // OpenMode::Append writes at EOF even when pwrite offset is 0.
    {
        auto f = (*ns)->open("/log.txt", OpenMode::ReadWrite | OpenMode::Append);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(pwrite_str(**f, 0, "-appended").has_value());
        EXPECT_EQ(pread_str(**f, 0, 64), "initial-content-appended");
    }

    // OpenMode::Trunc clears the file to 0 bytes.
    {
        auto f = (*ns)->open("/log.txt", OpenMode::ReadWrite | OpenMode::Trunc);
        ASSERT_TRUE(f.has_value());
        const auto st = (*f)->stat();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->length, 0u);
        ASSERT_TRUE(write_str(**f, "fresh").has_value());
    }
    {
        auto f = (*ns)->open("/log.txt", OpenMode::Read);
        ASSERT_TRUE(f.has_value());
        EXPECT_EQ(read_all(**f), "fresh");
    }

    // OpenMode::RemoveOnClose deletes the file when the OpenFile handle closes.
    {
        auto tmp = (*ns)->create("/ephemeral.tmp",
                                 OpenMode::ReadWrite | OpenMode::RemoveOnClose,
                                 Mode::DefaultFile);
        ASSERT_TRUE(tmp.has_value());
        ASSERT_TRUE(write_str(**tmp, "gone-on-close").has_value());
        EXPECT_TRUE((*ns)->stat("/ephemeral.tmp").has_value());
    }
    EXPECT_EQ((*ns)->stat("/ephemeral.tmp").error(), uapi::err::NOENT);

    // Directory/file error-code checks.
    ASSERT_TRUE((*ns)->mkdir("/dir").has_value());
    EXPECT_EQ((*ns)->open("/dir", OpenMode::Write).error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->open("/dir", OpenMode::ReadWrite).error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->open("/missing", OpenMode::Read).error(), uapi::err::NOENT);
    EXPECT_EQ((*ns)->stat("/log.txt/child").error(), uapi::err::NOTDIR);
    {
        auto d = (*ns)->open("/dir", OpenMode::Read);
        ASSERT_TRUE(d.has_value());
        std::array<std::byte, 8> buf{};
        EXPECT_EQ((*d)->read(buf).error(), uapi::err::ISDIR);
    }
    {
        auto f = (*ns)->open("/log.txt", OpenMode::Read);
        ASSERT_TRUE(f.has_value());
        std::array<dir_entry, 2> ents{};
        EXPECT_EQ((*f)->read_dir(ents).error(), uapi::err::NOTDIR);
    }
}

TEST(FatFsTest, WstatTruncateRenameReadOnlyToggleAndRemove) {
    RamBlockDevice disk{512, 4096};
    ASSERT_TRUE(FatFs::format(disk).has_value());
    auto fat = FatFs::mount(disk);
    ASSERT_TRUE(fat.has_value());
    auto ns = Namespace::make(*fat);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/work").has_value());
    {
        auto f = (*ns)->create("/work/data.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(write_str(**f, "0123456789").has_value());

        // Shrink via OpenFile::wstat.
        ASSERT_TRUE((*f)->wstat(stat_update{.length = 4}).has_value());
        EXPECT_EQ(pread_str(**f, 0, 16), "0123");

        // Zero-extend via OpenFile::wstat.
        ASSERT_TRUE((*f)->wstat(stat_update{.length = 8}).has_value());
        const std::string extended = pread_str(**f, 0, 16);
        ASSERT_EQ(extended.size(), 8u);
        EXPECT_EQ(extended.substr(0, 4), "0123");
        EXPECT_EQ(extended.substr(4, 4), std::string(4, '\0'));
    }

    // Same-directory rename via Namespace::wstat.
    ASSERT_TRUE(
        (*ns)->wstat("/work/data.txt", stat_update{.name = NameBuf{"renamed.txt"}}).has_value());
    EXPECT_EQ((*ns)->stat("/work/data.txt").error(), uapi::err::NOENT);
    const auto renamed_st = (*ns)->stat("/work/renamed.txt");
    ASSERT_TRUE(renamed_st.has_value());
    EXPECT_EQ(renamed_st->name, "renamed.txt");
    EXPECT_EQ(renamed_st->length, 8u);

    // Rename collision must fail with EXIST without modifying the source.
    {
        auto other = (*ns)->create("/work/other.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(other.has_value());
    }
    EXPECT_EQ((*ns)->wstat("/work/renamed.txt", stat_update{.name = NameBuf{"other.txt"}}).error(),
              uapi::err::EXIST);
    EXPECT_TRUE((*ns)->stat("/work/renamed.txt").has_value());

    // Read-only attribute toggle via wstat.
    ASSERT_TRUE((*ns)->wstat("/work/renamed.txt", stat_update{.mode = Mode{0444U}}).has_value());
    const auto ro_st = (*ns)->stat("/work/renamed.txt");
    ASSERT_TRUE(ro_st.has_value());
    EXPECT_EQ(static_cast<uint32_t>(perm_bits(ro_st->mode)) & 0222U, 0U);
    EXPECT_EQ((*ns)->open("/work/renamed.txt", OpenMode::Write).error(), uapi::err::ACCES);
    EXPECT_TRUE((*ns)->open("/work/renamed.txt", OpenMode::Read).has_value());

    // Restore writable mode via wstat.
    ASSERT_TRUE(
        (*ns)->wstat("/work/renamed.txt", stat_update{.mode = Mode::DefaultFile}).has_value());
    EXPECT_TRUE((*ns)->open("/work/renamed.txt", OpenMode::ReadWrite).has_value());

    // Cannot remove non-empty directory or root.
    EXPECT_EQ((*ns)->remove("/work").error(), uapi::err::NOTEMPTY);
    EXPECT_EQ((*ns)->remove("/").error(), uapi::err::BUSY);

    // Removing all children allows removing the directory.
    ASSERT_TRUE((*ns)->remove("/work/renamed.txt").has_value());
    ASSERT_TRUE((*ns)->remove("/work/other.txt").has_value());
    ASSERT_TRUE((*ns)->remove("/work").has_value());
    EXPECT_EQ((*ns)->stat("/work").error(), uapi::err::NOENT);
}

TEST(FatFsTest, NamespaceMountPointsOnDistinctEmptyFatDirectories) {
    // Regression test for FAT empty directories sharing start cluster 0:
    // `/dev`, `/tmp`, and `/boot` MUST receive distinct, stable `qid.path` values
    // so `fs::Namespace` mountpoints never collide.
    RamBlockDevice root_disk{512, 4096};
    RamBlockDevice boot_disk{512, 4096};
    ASSERT_TRUE(FatFs::format(root_disk, {.label = "ROOT"}).has_value());
    ASSERT_TRUE(FatFs::format(boot_disk, {.label = "BOOT"}).has_value());

    auto root_fs = FatFs::mount(root_disk);
    auto boot_fs = FatFs::mount(boot_disk);
    ASSERT_TRUE(root_fs.has_value());
    ASSERT_TRUE(boot_fs.has_value());

    auto ns = Namespace::make(*root_fs);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/dev").has_value());
    ASSERT_TRUE((*ns)->mkdir("/tmp").has_value());
    ASSERT_TRUE((*ns)->mkdir("/boot").has_value());

    const auto root_st = (*ns)->stat("/");
    const auto dev_st1 = (*ns)->stat("/dev");
    const auto dev_st2 = (*ns)->stat("/DEV");  // FAT case-insensitive lookup
    const auto tmp_st = (*ns)->stat("/tmp");
    const auto boot_st = (*ns)->stat("/boot");
    ASSERT_TRUE(root_st && dev_st1 && dev_st2 && tmp_st && boot_st);

    // Every empty directory has a distinct qid.path, and repeated walks agree.
    EXPECT_EQ(root_st->id.path, 1u);
    EXPECT_EQ(dev_st1->id.path, dev_st2->id.path);
    EXPECT_NE(dev_st1->id.path, root_st->id.path);
    EXPECT_NE(tmp_st->id.path, root_st->id.path);
    EXPECT_NE(boot_st->id.path, root_st->id.path);
    EXPECT_NE(dev_st1->id.path, tmp_st->id.path);
    EXPECT_NE(dev_st1->id.path, boot_st->id.path);
    EXPECT_NE(tmp_st->id.path, boot_st->id.path);

    // Mount DevFs -> /dev, MemFs -> /tmp, and second FatFs -> /boot.
    FakeCharDevice fake_tty{};
    auto devfs = DevFs::make(&fake_tty);
    auto tmpfs = MemFs::make();

    ASSERT_TRUE((*ns)->mount("/dev", devfs).has_value());
    ASSERT_TRUE((*ns)->mount("/tmp", tmpfs).has_value());
    ASSERT_TRUE((*ns)->mount("/boot", *boot_fs).has_value());

    // Populate and verify all four mounted trees independently.
    {
        auto root_file = (*ns)->create("/root.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(root_file.has_value());
        ASSERT_TRUE(write_str(**root_file, "on-root-fat").has_value());
    }
    {
        auto tty = (*ns)->open("/dev/console", OpenMode::ReadWrite);
        ASSERT_TRUE(tty.has_value());
        ASSERT_TRUE(write_str(**tty, "ping").has_value());
        EXPECT_EQ(fake_tty.written(), "ping");
        std::array<std::byte, 16> buf{};
        const auto n = (*tty)->read(buf);
        ASSERT_TRUE(n.has_value());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), *n), "tty-ok");
    }
    {
        auto tmp_file = (*ns)->create("/tmp/scratch.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(tmp_file.has_value());
        ASSERT_TRUE(write_str(**tmp_file, "on-memfs").has_value());
    }
    {
        ASSERT_TRUE((*ns)->mkdir("/boot/EFI").has_value());
        auto kern = (*ns)->create("/boot/kernel.elf", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(kern.has_value());
        ASSERT_TRUE(write_str(**kern, "ELF64-KERNEL").has_value());
    }

    auto rf = (*ns)->open("/root.txt", OpenMode::Read);
    auto tf = (*ns)->open("/tmp/scratch.txt", OpenMode::Read);
    auto bf = (*ns)->open("/boot/kernel.elf", OpenMode::Read);
    ASSERT_TRUE(rf && tf && bf);
    EXPECT_EQ(read_all(**rf), "on-root-fat");
    EXPECT_EQ(read_all(**tf), "on-memfs");
    EXPECT_EQ(read_all(**bf), "ELF64-KERNEL");

    // Cross-tree isolation: `/tmp` file is not in `/boot` or `/dev`.
    EXPECT_EQ((*ns)->stat("/boot/scratch.txt").error(), uapi::err::NOENT);
    EXPECT_EQ((*ns)->stat("/tmp/kernel.elf").error(), uapi::err::NOENT);
}

TEST(FatFsTest, PersistenceAcrossUnmountAndRemount) {
    RamBlockDevice disk{512, 8192};
    auto part = io::PartitionBlockDevice::make(disk, 2048, 8000 - 2048 + 1);
    ASSERT_TRUE(part.has_value());
    ASSERT_TRUE(FatFs::format(*part, {.label = "PERSIST"}).has_value());

    std::string large_text;
    large_text.reserve(20000);
    for(int i = 0; i < 2000; ++i) {
        large_text.append("0123456789");
    }

    // Session 1: write, rename, truncate, delete, then completely drop Namespace & FatFs.
    {
        auto fat = FatFs::mount(*part);
        ASSERT_TRUE(fat.has_value());
        auto ns = Namespace::make(*fat);
        ASSERT_TRUE(ns.has_value());

        ASSERT_TRUE((*ns)->mkdir("/etc").has_value());
        ASSERT_TRUE((*ns)->mkdir("/empty_dir").has_value());

        {
            auto f =
                (*ns)->create("/etc/long_config_file.conf", OpenMode::ReadWrite, Mode::DefaultFile);
            ASSERT_TRUE(f.has_value());
            ASSERT_TRUE(write_str(**f, large_text).has_value());
        }
        {
            auto f = (*ns)->create("/etc/old.txt", OpenMode::ReadWrite, Mode::DefaultFile);
            ASSERT_TRUE(f.has_value());
            ASSERT_TRUE(write_str(**f, "keep-me-12345").has_value());
        }
        ASSERT_TRUE(
            (*ns)
                ->wstat("/etc/old.txt", stat_update{.name = NameBuf{"final.txt"}, .length = 7})
                .has_value());
        {
            auto doomed = (*ns)->create("/etc/doomed.txt", OpenMode::ReadWrite, Mode::DefaultFile);
            ASSERT_TRUE(doomed.has_value());
            ASSERT_TRUE(write_str(**doomed, "delete-me").has_value());
        }
        ASSERT_TRUE((*ns)->remove("/etc/doomed.txt").has_value());
    }

    // Session 2: fresh FatFs::mount() on the same partition must read everything back.
    {
        auto fat = FatFs::mount(*part);
        ASSERT_TRUE(fat.has_value());
        auto ns = Namespace::make(*fat);
        ASSERT_TRUE(ns.has_value());

        EXPECT_EQ(list_names(**ns, "/"), (std::vector<std::string>{"empty_dir", "etc"}));
        EXPECT_EQ(list_names(**ns, "/etc"),
                  (std::vector<std::string>{"final.txt", "long_config_file.conf"}));
        EXPECT_EQ((*ns)->stat("/etc/doomed.txt").error(), uapi::err::NOENT);

        auto cfg = (*ns)->open("/etc/long_config_file.conf", OpenMode::Read);
        ASSERT_TRUE(cfg.has_value());
        EXPECT_EQ(read_all(**cfg), large_text);

        auto fin = (*ns)->open("/etc/final.txt", OpenMode::Read);
        ASSERT_TRUE(fin.has_value());
        EXPECT_EQ(read_all(**fin), "keep-me");
    }

    // Session 3: read-only partition view allows reads and rejects all writes with ROFS.
    {
        auto ro_part = io::PartitionBlockDevice::make(disk, 2048, 8000 - 2048 + 1, true);
        ASSERT_TRUE(ro_part.has_value());
        EXPECT_EQ(FatFs::format(*ro_part).error(), uapi::err::ROFS);

        auto fat = FatFs::mount(*ro_part);
        ASSERT_TRUE(fat.has_value());
        auto ns = Namespace::make(*fat);
        ASSERT_TRUE(ns.has_value());

        auto fin = (*ns)->open("/etc/final.txt", OpenMode::Read);
        ASSERT_TRUE(fin.has_value());
        EXPECT_EQ(read_all(**fin), "keep-me");

        EXPECT_EQ((*ns)->open("/etc/final.txt", OpenMode::Write).error(), uapi::err::ROFS);
        EXPECT_EQ((*ns)->create("/ro_fail.txt", OpenMode::ReadWrite, Mode::DefaultFile).error(),
                  uapi::err::ROFS);
        EXPECT_EQ((*ns)->wstat("/etc/final.txt", stat_update{.length = 1}).error(),
                  uapi::err::ROFS);
        EXPECT_EQ((*ns)->remove("/etc/final.txt").error(), uapi::err::ROFS);
    }
}

TEST(FatFsTest, NativeFatBusyConflictRulesAndConcurrentReaders) {
    static_assert(FatFs::make_qid("/", true).path == 1u);
    static_assert(FatFs::make_qid("/dev", true).path == FatFs::make_qid("/DEV", true).path);
    static_assert(FatFs::make_qid("/dev", true).path >= 2u);
    static_assert(FatFs::make_qid("/dev", true).path != FatFs::make_qid("/tmp", true).path);
    static_assert(FatFs::make_qid("/dev", true).path != FatFs::make_qid("/boot", true).path);

    RamBlockDevice disk{512, 4096};
    ASSERT_TRUE(FatFs::format(disk).has_value());
    auto fat = FatFs::mount(disk);
    ASSERT_TRUE(fat.has_value());
    auto ns = Namespace::make(*fat);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/sub").has_value());
    {
        auto f = (*ns)->create("/sub/note.txt", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        ASSERT_TRUE(write_str(**f, "hello-fat").has_value());
    }

    // Multiple concurrent read-only opens succeed; conflicting mutations return BUSY.
    {
        auto r1 = (*ns)->open("/sub/note.txt", OpenMode::Read);
        auto r2 = (*ns)->open("/SUB/NOTE.TXT", OpenMode::Read);
        ASSERT_TRUE(r1.has_value());
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(read_all(**r1), "hello-fat");
        EXPECT_EQ(read_all(**r2), "hello-fat");

        EXPECT_EQ((*ns)->open("/sub/note.txt", OpenMode::Write).error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->create("/sub/note.txt", OpenMode::ReadWrite, Mode::DefaultFile).error(),
                  uapi::err::EXIST);
        EXPECT_EQ((*ns)->open("/SUB/NOTE.TXT", OpenMode::ReadWrite).error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->open("/sub/note.txt", OpenMode::Read | OpenMode::Trunc).error(),
                  uapi::err::BUSY);
        EXPECT_EQ((*ns)->remove("/sub/note.txt").error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->remove("/sub").error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->wstat("/sub/note.txt", stat_update{.name = NameBuf{"x.txt"}}).error(),
                  uapi::err::BUSY);
        EXPECT_EQ((*ns)->wstat("/sub", stat_update{.name = NameBuf{"sub2"}}).error(),
                  uapi::err::BUSY);
        EXPECT_EQ((*ns)->wstat("/sub/note.txt", stat_update{.length = 2}).error(), uapi::err::BUSY);
        EXPECT_EQ((*r1)->wstat(stat_update{.name = NameBuf{"x.txt"}}).error(), uapi::err::BUSY);
        EXPECT_EQ((*r1)->wstat(stat_update{.length = 2}).error(), uapi::err::BUSY);
    }

    // Single read-only handle cannot truncate via wstat (BADF) or rename (BUSY).
    {
        auto r1 = (*ns)->open("/sub/note.txt", OpenMode::Read);
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ((*r1)->wstat(stat_update{.length = 2}).error(), uapi::err::BADF);
        EXPECT_EQ((*r1)->wstat(stat_update{.name = NameBuf{"x.txt"}}).error(), uapi::err::BUSY);
    }

    // Active writable open blocks even read-only opens and cross-handle mutations.
    {
        auto w = (*ns)->open("/sub/note.txt", OpenMode::ReadWrite);
        ASSERT_TRUE(w.has_value());
        EXPECT_EQ((*ns)->open("/sub/note.txt", OpenMode::Read).error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->create("/sub/note.txt", OpenMode::ReadWrite, Mode::DefaultFile).error(),
                  uapi::err::EXIST);
        EXPECT_EQ((*ns)->open("/SUB/NOTE.TXT", OpenMode::Write).error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->remove("/sub/note.txt").error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->wstat("/sub/note.txt", stat_update{.length = 3}).error(), uapi::err::BUSY);
        EXPECT_EQ((*ns)->wstat("/sub/note.txt", stat_update{.name = NameBuf{"y.txt"}}).error(),
                  uapi::err::BUSY);
        EXPECT_EQ((*w)->wstat(stat_update{.name = NameBuf{"y.txt"}}).error(), uapi::err::BUSY);
        // Self-truncate on the writable handle itself is allowed.
        ASSERT_TRUE((*w)->wstat(stat_update{.length = 5}).has_value());
        EXPECT_EQ(pread_str(**w, 0, 16), "hello");
    }

    // Once closed, renaming parent updates unopened fids and remove succeeds.
    auto unopened_dir = (*ns)->walk("/sub");
    ASSERT_TRUE(unopened_dir.has_value());
    ASSERT_TRUE((*ns)->wstat("/sub", stat_update{.name = NameBuf{"sub2"}}).has_value());
    EXPECT_EQ((*ns)->stat("/sub").error(), uapi::err::NOENT);
    const auto walked_st = (*unopened_dir)->stat();
    ASSERT_TRUE(walked_st.has_value());
    EXPECT_EQ(walked_st->name, "sub2");
    unopened_dir->reset();
    auto r = (*ns)->open("/sub2/note.txt", OpenMode::Read);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(read_all(**r), "hello");
    r->reset();
    ASSERT_TRUE((*ns)->remove("/sub2/note.txt").has_value());
    ASSERT_TRUE((*ns)->remove("/sub2").has_value());
}

}  // namespace
