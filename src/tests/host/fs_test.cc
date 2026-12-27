#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "dev/char_device.h"
#include "fs/chan.h"
#include "fs/devfs.h"
#include "fs/filesystem.h"
#include "fs/memfs.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/path.h"
#include "fs/types.h"
#include "uapi/syscall.h"
#include "util/assert.h"
#include "util/result.h"
#include <gtest/gtest.h>

namespace {

using namespace fs;

std::string read_all(OpenFile& file) {
    std::string result;
    std::array<std::byte, 128> buf{};
    for(;;) {
        auto n = file.read(buf);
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
    auto n = file.pread(offset,
                        std::span<std::byte>{reinterpret_cast<std::byte*>(out.data()), out.size()});
    EXPECT_TRUE(n.has_value());
    out.resize(n ? *n : 0);
    return out;
}

std::vector<std::string> list_names(const Namespace& ns, std::string_view path) {
    auto dir = ns.open(path, OpenMode::Read);
    EXPECT_TRUE(dir.has_value()) << path;
    if(!dir) {
        return {};
    }
    std::vector<std::string> names;
    std::array<dir_entry, 2> batch{};
    for(;;) {
        auto n = (*dir)->read_dir(batch);
        EXPECT_TRUE(n.has_value());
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

// Synthetic Plan 9 control/status device filesystem backed by a fixed slot
// table with zero heap allocation per fid.
class StaticCtlFs final : public Filesystem {
public:
    ~StaticCtlFs() noexcept override = default;

    static RefPtr<StaticCtlFs> make() {
        return RefPtr<StaticCtlFs>::adopt(new StaticCtlFs());
    }

    int64_t value() const noexcept {
        std::lock_guard guard{m_mutex};
        return m_value;
    }

    std::size_t active_fids() const noexcept {
        std::lock_guard guard{m_mutex};
        std::size_t count = 0;
        for(const Slot& slot: m_slots) {
            if(slot.in_use) {
                ++count;
            }
        }
        return count;
    }

    Result<attach_result> attach() noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = alloc_slot_locked(NODE_ROOT);
        if(slot == nullptr) {
            return std::unexpected(uapi::err::NOMEM);
        }
        return attach_result{.token = slot->token, .root_qid = qid_for(NODE_ROOT)};
    }

    Result<FidToken> clone(FidToken token) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* src = find_slot_locked(token);
        if(src == nullptr) {
            return std::unexpected(uapi::err::BADF);
        }
        if(src->is_open) {
            return std::unexpected(uapi::err::INVAL);
        }
        Slot* dst = alloc_slot_locked(src->node);
        if(dst == nullptr) {
            return std::unexpected(uapi::err::NOMEM);
        }
        return dst->token;
    }

    Result<qid> walk_one(FidToken token, std::string_view name) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr) {
            return std::unexpected(uapi::err::BADF);
        }
        if(slot->is_open) {
            return std::unexpected(uapi::err::INVAL);
        }
        if(slot->node != NODE_ROOT) {
            return std::unexpected(uapi::err::NOTDIR);
        }
        if(name == "ctl") {
            slot->node = NODE_CTL;
            return qid_for(NODE_CTL);
        }
        if(name == "status") {
            slot->node = NODE_STATUS;
            return qid_for(NODE_STATUS);
        }
        return std::unexpected(uapi::err::NOENT);
    }

    Result<qid> open(FidToken token, OpenMode mode) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr) {
            return std::unexpected(uapi::err::BADF);
        }
        if(slot->is_open) {
            return std::unexpected(uapi::err::INVAL);
        }
        if(slot->node == NODE_ROOT && (can_write(mode) || has_flag(mode, OpenMode::Trunc) ||
                                       has_flag(mode, OpenMode::Append))) {
            return std::unexpected(uapi::err::ISDIR);
        }
        if(slot->node == NODE_STATUS && can_write(mode)) {
            return std::unexpected(uapi::err::ROFS);
        }
        slot->is_open = true;
        slot->mode = mode;
        return qid_for(slot->node);
    }

    Result<qid> create(FidToken, std::string_view, OpenMode, Mode) noexcept override {
        return std::unexpected(uapi::err::ROFS);
    }

    Result<std::size_t> read(FidToken token,
                             uint64_t offset,
                             std::span<std::byte> out) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr || !slot->is_open || !can_read(slot->mode)) {
            return std::unexpected(uapi::err::BADF);
        }
        if(slot->node == NODE_ROOT) {
            return std::unexpected(uapi::err::ISDIR);
        }
        if(slot->node == NODE_CTL) {
            return 0;
        }
        std::array<char, 64> text{};
        const int len = std::snprintf(text.data(),
                                      text.size(),
                                      "count=%lld\n",
                                      static_cast<long long>(m_value));
        if(len <= 0) {
            return std::unexpected(uapi::err::IO);
        }
        const std::size_t total = static_cast<std::size_t>(len);
        if(offset >= total) {
            return 0;
        }
        const std::size_t n = std::min(out.size(), total - static_cast<std::size_t>(offset));
        std::memcpy(out.data(), text.data() + offset, n);
        return n;
    }

    Result<std::size_t> write(FidToken token,
                              uint64_t,
                              std::span<const std::byte> data) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr || !slot->is_open || !can_write(slot->mode)) {
            return std::unexpected(uapi::err::BADF);
        }
        if(slot->node == NODE_ROOT) {
            return std::unexpected(uapi::err::ISDIR);
        }
        if(slot->node == NODE_STATUS) {
            return std::unexpected(uapi::err::ROFS);
        }
        std::string_view cmd{reinterpret_cast<const char*>(data.data()), data.size()};
        while(!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) {
            cmd.remove_suffix(1);
        }
        if(cmd == "inc") {
            ++m_value;
            return data.size();
        }
        if(cmd == "reset") {
            m_value = 0;
            return data.size();
        }
        if(cmd.starts_with("set ")) {
            std::string_view num = cmd.substr(4);
            int64_t parsed = 0;
            auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), parsed);
            if(ec != std::errc{} || ptr != num.data() + num.size()) {
                return std::unexpected(uapi::err::INVAL);
            }
            m_value = parsed;
            return data.size();
        }
        return std::unexpected(uapi::err::INVAL);
    }

    Result<std::size_t> read_dir(FidToken token,
                                 uint64_t offset,
                                 std::span<dir_entry> out) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr || !slot->is_open || !can_read(slot->mode)) {
            return std::unexpected(uapi::err::BADF);
        }
        if(slot->node != NODE_ROOT) {
            return std::unexpected(uapi::err::NOTDIR);
        }
        const std::array<uint64_t, 2> children = {NODE_CTL, NODE_STATUS};
        if(offset >= children.size()) {
            return 0;
        }
        std::size_t written = 0;
        for(std::size_t i = static_cast<std::size_t>(offset);
            i < children.size() && written < out.size();
            ++i) {
            out[written++] = stat_for_locked(children[i]);
        }
        return written;
    }

    Result<stat_info> stat(FidToken token) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        if(slot == nullptr) {
            return std::unexpected(uapi::err::BADF);
        }
        return stat_for_locked(slot->node);
    }

    Result<void> wstat(FidToken, const stat_update&) noexcept override {
        return std::unexpected(uapi::err::ROFS);
    }

    Result<void> remove(FidToken) noexcept override {
        return std::unexpected(uapi::err::ROFS);
    }

    void clunk(FidToken token) noexcept override {
        std::lock_guard guard{m_mutex};
        Slot* slot = find_slot_locked(token);
        SEELE_ASSERT(slot != nullptr, "StaticCtlFs::clunk() unknown fid");
        slot->in_use = false;
        slot->is_open = false;
    }

private:
    static constexpr FidToken INVALID_TOKEN{};
    static constexpr uint64_t NODE_ROOT = 1;
    static constexpr uint64_t NODE_CTL = 2;
    static constexpr uint64_t NODE_STATUS = 3;
    static constexpr std::size_t MAX_SLOTS = 64;

    struct Slot {
        bool in_use = false;
        bool is_open = false;
        FidToken token = INVALID_TOKEN;
        uint64_t node = NODE_ROOT;
        OpenMode mode = OpenMode::Read;
    };

    static qid qid_for(uint64_t node) noexcept {
        return qid{
            .path = node,
            .version = 0,
            .type = (node == NODE_ROOT) ? QidType::Dir : QidType::File,
        };
    }

    stat_info stat_for_locked(uint64_t node) const noexcept {
        stat_info info;
        info.id = qid_for(node);
        if(node == NODE_ROOT) {
            info.mode = Mode::Dir | Mode::DefaultDir;
            info.name = NameBuf{"/"};
        } else if(node == NODE_CTL) {
            info.mode = static_cast<Mode>(0644U);
            info.name = NameBuf{"ctl"};
        } else {
            info.mode = static_cast<Mode>(0444U);
            info.name = NameBuf{"status"};
            std::array<char, 64> text{};
            const int len = std::snprintf(text.data(),
                                          text.size(),
                                          "count=%lld\n",
                                          static_cast<long long>(m_value));
            info.length = len > 0 ? static_cast<uint64_t>(len) : 0;
        }
        return info;
    }

    Slot* find_slot_locked(FidToken token) noexcept {
        if(token == INVALID_TOKEN) {
            return nullptr;
        }
        for(Slot& slot: m_slots) {
            if(slot.in_use && slot.token == token) {
                return &slot;
            }
        }
        return nullptr;
    }

    Slot* alloc_slot_locked(uint64_t node) noexcept {
        for(Slot& slot: m_slots) {
            if(!slot.in_use) {
                slot.in_use = true;
                slot.is_open = false;
                slot.token = FidToken::from(m_next_fid++);
                slot.node = node;
                slot.mode = OpenMode::Read;
                return &slot;
            }
        }
        return nullptr;
    }

    mutable std::mutex m_mutex{};
    std::array<Slot, MAX_SLOTS> m_slots{};
    uint64_t m_next_fid = 1;
    int64_t m_value = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// Path utilities
// ---------------------------------------------------------------------------

TEST(FsPathTest, NormalizeBasicAndDotDot) {
    EXPECT_EQ(normalize_path("/", "/")->view(), "/");
    EXPECT_EQ(normalize_path("/", "///a//b/./c/")->view(), "/a/b/c");
    EXPECT_EQ(normalize_path("/a/b", "c/d")->view(), "/a/b/c/d");
    EXPECT_EQ(normalize_path("/a/b", "../x")->view(), "/a/x");
    EXPECT_EQ(normalize_path("/a/b", "../../../../z")->view(), "/z");
    EXPECT_EQ(normalize_path("/a/b", "/abs/./path/..")->view(), "/abs");
    EXPECT_EQ(normalize_path("/a", ".")->view(), "/a");
    EXPECT_EQ(normalize_path("/", "..")->view(), "/");
}

TEST(FsPathTest, NormalizeErrorsAndLimits) {
    EXPECT_EQ(normalize_path("/", "").error(), uapi::err::INVAL);

    std::string nul_path = "/a";
    nul_path.push_back('\0');
    nul_path.push_back('b');
    EXPECT_EQ(normalize_path("/", nul_path).error(), uapi::err::INVAL);

    const std::string long_name(NAME_MAX + 1, 'x');
    EXPECT_EQ(normalize_path("/", "/" + long_name).error(), uapi::err::NAMETOOLONG);

    std::string long_path = "/";
    while(long_path.size() <= PATH_MAX + 1) {
        long_path.append("abcdefg/");
    }
    EXPECT_EQ(normalize_path("/", long_path).error(), uapi::err::NAMETOOLONG);
}

TEST(FsPathTest, SplitAndDotDotDetection) {
    auto s1 = split_parent_and_name("/foo");
    ASSERT_TRUE(s1.has_value());
    EXPECT_EQ(s1->parent, "/");
    EXPECT_EQ(s1->name, "foo");

    auto s2 = split_parent_and_name("/a/b/c");
    ASSERT_TRUE(s2.has_value());
    EXPECT_EQ(s2->parent, "/a/b");
    EXPECT_EQ(s2->name, "c");

    EXPECT_EQ(split_parent_and_name("/").error(), uapi::err::INVAL);

    EXPECT_FALSE(has_dotdot_component("a/..b/c"));
    EXPECT_FALSE(has_dotdot_component("foo.."));
    EXPECT_TRUE(has_dotdot_component(".."));
    EXPECT_TRUE(has_dotdot_component("a/../b"));
    EXPECT_TRUE(has_dotdot_component("a/b/.."));
}

// ---------------------------------------------------------------------------
// MemFs
// ---------------------------------------------------------------------------

TEST(FsMemFsTest, ReadWriteSeekPreadPwriteMultiChunk) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    auto file = (*ns)->create("/data.bin", OpenMode::ReadWrite, Mode::DefaultFile);
    ASSERT_TRUE(file.has_value());

    std::string payload;
    payload.reserve(2000);
    for(std::size_t i = 0; i < 2000; ++i) {
        payload.push_back(static_cast<char>('A' + (i % 26)));
    }
    auto nw = write_str(**file, payload);
    ASSERT_TRUE(nw.has_value());
    EXPECT_EQ(*nw, payload.size());
    EXPECT_EQ((*file)->tell(), 2000ULL);

    EXPECT_EQ(*(*file)->seek(0, SeekWhence::Set), 0ULL);
    EXPECT_EQ(read_all(**file), payload);

    EXPECT_EQ((*file)->seek(-1, SeekWhence::Set).error(), uapi::err::INVAL);
    EXPECT_EQ(*(*file)->seek(-10, SeekWhence::End), 1990ULL);
    EXPECT_EQ(*(*file)->seek(5, SeekWhence::Cur), 1995ULL);
    EXPECT_EQ((*file)->seek(-2000, SeekWhence::Cur).error(), uapi::err::INVAL);
    ASSERT_TRUE((*file)->seek(INT64_MAX, SeekWhence::End).has_value());
    EXPECT_EQ((*file)->seek(INT64_MAX, SeekWhence::Cur).error(), uapi::err::INVAL);
    EXPECT_EQ((*file)->seek(0, SeekWhence::Set), 0ULL);

    // Positional read/write must not disturb cursor.
    EXPECT_EQ(*pwrite_str(**file, 10, "HELLO"), 5ULL);
    EXPECT_EQ((*file)->tell(), 0ULL);
    EXPECT_EQ(pread_str(**file, 10, 5), "HELLO");
    EXPECT_EQ((*file)->tell(), 0ULL);

    // Sparse write past EOF zero-fills the gap.
    EXPECT_EQ(*pwrite_str(**file, 2100, "END"), 3ULL);
    const std::string gap = pread_str(**file, 2000, 100);
    EXPECT_EQ(gap.size(), 100ULL);
    EXPECT_TRUE(std::all_of(gap.begin(), gap.end(), [](char ch) { return ch == '\0'; }));
    EXPECT_EQ(pread_str(**file, 2100, 3), "END");
}

TEST(FsMemFsTest, TruncAppendAndRemoveOnClose) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    {
        auto f = (*ns)->create("/log", OpenMode::ReadWrite, Mode::DefaultFile);
        ASSERT_TRUE(f.has_value());
        EXPECT_EQ(*write_str(**f, "initial"), 7ULL);
        auto st = (*f)->stat();
        ASSERT_TRUE(st.has_value());
        const uint32_t v0 = st->id.version;

        auto tr = (*ns)->open("/log", OpenMode::ReadWrite | OpenMode::Trunc);
        ASSERT_TRUE(tr.has_value());
        auto st2 = (*tr)->stat();
        ASSERT_TRUE(st2.has_value());
        EXPECT_EQ(st2->length, 0ULL);
        EXPECT_GT(st2->id.version, v0);
    }

    // Two independent Append handles never overwrite each other.
    {
        auto a = (*ns)->open("/log", OpenMode::Write | OpenMode::Append);
        auto b = (*ns)->open("/log", OpenMode::Write | OpenMode::Append);
        ASSERT_TRUE(a.has_value());
        ASSERT_TRUE(b.has_value());
        EXPECT_EQ(*write_str(**a, "AAA"), 3ULL);
        EXPECT_EQ((*a)->tell(), 3ULL);
        EXPECT_EQ(*write_str(**b, "BBBB"), 4ULL);
        EXPECT_EQ((*b)->tell(), 7ULL);
        EXPECT_EQ(*write_str(**a, "CC"), 2ULL);
        EXPECT_EQ((*a)->tell(), 9ULL);
    }
    auto rd = (*ns)->open("/log", OpenMode::Read);
    ASSERT_TRUE(rd.has_value());
    EXPECT_EQ(read_all(**rd), "AAABBBBCC");

    // ORCLOSE removes the file only when the last handle drops.
    {
        auto tmp =
            (*ns)->create("/tmp", OpenMode::ReadWrite | OpenMode::RemoveOnClose, Mode::DefaultFile);
        ASSERT_TRUE(tmp.has_value());
        EXPECT_EQ(*write_str(**tmp, "ephemeral"), 9ULL);
        EXPECT_TRUE((*ns)->stat("/tmp").has_value());
        RefPtr<OpenFile> extra = *tmp;
        tmp->reset();
        EXPECT_TRUE((*ns)->stat("/tmp").has_value());
    }
    EXPECT_EQ((*ns)->stat("/tmp").error(), uapi::err::NOENT);
}

TEST(FsMemFsTest, DirectoryOpsWstatAtomicityAndOpenUnlink) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/dir").has_value());
    for(const char* name: {"e1", "e2", "e3", "e4", "e5"}) {
        ASSERT_TRUE((*ns)
                        ->create(std::string{"/dir/"} + name, OpenMode::Write, Mode::DefaultFile)
                        .has_value());
    }
    EXPECT_EQ(list_names(**ns, "/dir"), (std::vector<std::string>{"e1", "e2", "e3", "e4", "e5"}));

    EXPECT_EQ((*ns)->remove("/dir").error(), uapi::err::NOTEMPTY);
    EXPECT_EQ((*ns)->remove("/").error(), uapi::err::BUSY);

    // Same-dir rename & shrink/regrow zeroing.
    auto f = (*ns)->open("/dir/e1", OpenMode::ReadWrite);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(*write_str(**f, "0123456789"), 10ULL);

    stat_update upd;
    upd.name = NameBuf{"renamed"};
    upd.length = 4ULL;
    upd.mtime = 1234ULL;
    upd.mode = static_cast<Mode>(0600U);
    ASSERT_TRUE((*ns)->wstat("/dir/e1", upd).has_value());

    auto st = (*ns)->stat("/dir/renamed");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->length, 4ULL);
    EXPECT_EQ(st->mtime, 1234ULL);
    EXPECT_EQ(perm_bits(st->mode), static_cast<Mode>(0600U));

    // Regrowing must expose zeroes, not stale "456789".
    stat_update grow;
    grow.length = 10ULL;
    ASSERT_TRUE((*ns)->wstat("/dir/renamed", grow).has_value());
    EXPECT_EQ(pread_str(**f, 0, 10), std::string("0123\0\0\0\0\0\0", 10));

    // Collision & atomic rollback on invalid mode flip.
    stat_update collide;
    collide.name = NameBuf{"e2"};
    EXPECT_EQ((*ns)->wstat("/dir/renamed", collide).error(), uapi::err::EXIST);

    stat_update bad;
    bad.name = NameBuf{"should_not_apply"};
    bad.mode = Mode::Dir | Mode::DefaultDir;
    EXPECT_EQ((*ns)->wstat("/dir/renamed", bad).error(), uapi::err::INVAL);
    EXPECT_TRUE((*ns)->stat("/dir/renamed").has_value());
    EXPECT_EQ((*ns)->stat("/dir/should_not_apply").error(), uapi::err::NOENT);

    // Resizing a dir fails with ISDIR; renaming root fails with INVAL.
    stat_update dir_resize;
    dir_resize.length = 0ULL;
    EXPECT_EQ((*ns)->wstat("/dir", dir_resize).error(), uapi::err::ISDIR);
    stat_update root_rename;
    root_rename.name = NameBuf{"newroot"};
    EXPECT_EQ((*ns)->wstat("/", root_rename).error(), uapi::err::INVAL);

    // Open-then-remove stays readable/writable until closed.
    ASSERT_TRUE((*ns)->remove("/dir/renamed").has_value());
    EXPECT_EQ((*ns)->stat("/dir/renamed").error(), uapi::err::NOENT);
    EXPECT_EQ(*pwrite_str(**f, 0, "LIVE"), 4ULL);
    EXPECT_EQ(pread_str(**f, 0, 4), "LIVE");

    // Access mode errors.
    auto ro = (*ns)->open("/dir/e2", OpenMode::Read);
    ASSERT_TRUE(ro.has_value());
    EXPECT_EQ(write_str(**ro, "x").error(), uapi::err::BADF);
    EXPECT_EQ((*ro)->read_dir({}).error(), uapi::err::NOTDIR);
    auto wo = (*ns)->open("/dir/e2", OpenMode::Write);
    ASSERT_TRUE(wo.has_value());
    std::array<std::byte, 4> tmp_buf{};
    EXPECT_EQ((*wo)->read(tmp_buf).error(), uapi::err::BADF);
    EXPECT_EQ((*wo)->read_dir({}).error(), uapi::err::BADF);
    EXPECT_EQ((*ns)->open("/dir", OpenMode::Write).error(), uapi::err::ISDIR);
    auto dir_ro = (*ns)->open("/dir", OpenMode::Read);
    ASSERT_TRUE(dir_ro.has_value());
    EXPECT_EQ((*dir_ro)->read(tmp_buf).error(), uapi::err::ISDIR);
    EXPECT_EQ((*dir_ro)->write(tmp_buf).error(), uapi::err::BADF);
    EXPECT_EQ((*ns)->create("/dir/e2/sub", OpenMode::Read, Mode::DefaultFile).error(),
              uapi::err::NOTDIR);
    EXPECT_EQ((*ns)->create("/dir/e2", OpenMode::Read, Mode::DefaultFile).error(),
              uapi::err::EXIST);
}

// ---------------------------------------------------------------------------
// Namespace: symmetric root, nested mounts, bind, lexical .., detach, clone
// ---------------------------------------------------------------------------

TEST(FsNamespaceTest, NestedMountsCtlFsAndRootReplacement) {
    auto root_fs = MemFs::make();
    auto mnt_fs = MemFs::make();
    auto deep_fs = MemFs::make();
    auto overlay_root = MemFs::make();
    auto ctl_fs = StaticCtlFs::make();

    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    ASSERT_TRUE((*ns)->mkdir("/mnt").has_value());
    ASSERT_TRUE((*ns)->create("/mnt/hidden", OpenMode::Write, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->create("/orig", OpenMode::Write, Mode::DefaultFile).has_value());

    ASSERT_TRUE((*ns)->mount("/mnt", mnt_fs).has_value());
    // MREPL hides underlying /mnt/hidden.
    EXPECT_EQ((*ns)->stat("/mnt/hidden").error(), uapi::err::NOENT);
    ASSERT_TRUE((*ns)->mkdir("/mnt/dev").has_value());
    ASSERT_TRUE((*ns)->mkdir("/mnt/sub").has_value());
    ASSERT_TRUE((*ns)->mount("/mnt/dev", ctl_fs).has_value());

    // Interact with CtlFs through the namespace.
    EXPECT_EQ(list_names(**ns, "/mnt/dev"), (std::vector<std::string>{"ctl", "status"}));
    {
        auto ctl = (*ns)->open("/mnt/dev/ctl", OpenMode::Write);
        ASSERT_TRUE(ctl.has_value());
        EXPECT_TRUE(write_str(**ctl, "inc\n").has_value());
        EXPECT_TRUE(write_str(**ctl, "set 42").has_value());
        EXPECT_EQ(write_str(**ctl, "bogus").error(), uapi::err::INVAL);
        auto st = (*ns)->open("/mnt/dev/status", OpenMode::Read);
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(read_all(**st), "count=42\n");
    }
    EXPECT_EQ(ctl_fs->value(), 42);

    ASSERT_TRUE((*ns)->mkdir("/mnt/sub/deep").has_value());
    ASSERT_TRUE((*ns)->mount("/mnt/sub/deep", deep_fs).has_value());
    ASSERT_TRUE(
        (*ns)->create("/mnt/sub/deep/leaf", OpenMode::ReadWrite, Mode::DefaultFile).has_value());

    // Lexical .. crosses intermediate mounts cleanly.
    auto deep_chan = (*ns)->walk("/mnt/sub/deep");
    ASSERT_TRUE(deep_chan.has_value());
    auto back_to_ctl = (*ns)->walk(**deep_chan, "../../dev/status");
    ASSERT_TRUE(back_to_ctl.has_value());
    EXPECT_EQ((*back_to_ctl)->path(), "/mnt/dev/status");
    auto status_file = (*back_to_ctl)->open(OpenMode::Read);
    ASSERT_TRUE(status_file.has_value());
    EXPECT_EQ(read_all(**status_file), "count=42\n");

    auto back_to_orig = (*ns)->walk(**deep_chan, "../../../orig");
    ASSERT_TRUE(back_to_orig.has_value());
    EXPECT_EQ((*back_to_orig)->path(), "/orig");

    // Unmount rejects parents with nested child mounts.
    EXPECT_EQ((*ns)->unmount("/mnt").error(), uapi::err::BUSY);
    EXPECT_EQ((*ns)->unmount("/mnt/hidden").error(), uapi::err::NOENT);
    EXPECT_EQ((*ns)->unmount("/orig").error(), uapi::err::INVAL);

    // Detach semantics: open handle & forward walks inside detached FS still work.
    auto detached_base = (*ns)->walk("/mnt/sub/deep");
    auto detached_file = (*ns)->open("/mnt/sub/deep/leaf", OpenMode::ReadWrite);
    ASSERT_TRUE(detached_base.has_value());
    ASSERT_TRUE(detached_file.has_value());
    ASSERT_TRUE((*ns)->unmount("/mnt/sub/deep").has_value());
    EXPECT_EQ((*ns)->stat("/mnt/sub/deep/leaf").error(), uapi::err::NOENT);
    EXPECT_EQ(*write_str(**detached_file, "still-alive"), 11ULL);
    EXPECT_EQ(pread_str(**detached_file, 0, 11), "still-alive");
    auto fwd = (*ns)->walk(**detached_base, "leaf");
    ASSERT_TRUE(fwd.has_value());
    auto fwd_open = (*fwd)->open(OpenMode::Read);
    ASSERT_TRUE(fwd_open.has_value());
    EXPECT_EQ(read_all(**fwd_open), "still-alive");

    // Unmount remaining children before parent.
    EXPECT_EQ((*ns)->unmount("/mnt").error(), uapi::err::BUSY);
    ASSERT_TRUE((*ns)->unmount("/mnt/dev").has_value());
    // Existing handles keep StaticCtlFs fids alive until closed.
    EXPECT_EQ(ctl_fs->active_fids(), 2ULL);
    back_to_ctl->reset();
    status_file->reset();
    // All StaticCtlFs fids are clunked once unmounted and handles dropped.
    EXPECT_EQ(ctl_fs->active_fids(), 0ULL);
    ASSERT_TRUE((*ns)->unmount("/mnt").has_value());
    EXPECT_TRUE((*ns)->stat("/mnt/hidden").has_value());

    // Mount and unmount over "/" symmetrically.
    ASSERT_TRUE((*ns)->create("/top", OpenMode::Write, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->mount("/", overlay_root).has_value());
    EXPECT_EQ((*ns)->stat("/orig").error(), uapi::err::NOENT);
    ASSERT_TRUE((*ns)->create("/overlay_file", OpenMode::Write, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->unmount("/").has_value());
    EXPECT_TRUE((*ns)->stat("/orig").has_value());
    EXPECT_EQ((*ns)->stat("/overlay_file").error(), uapi::err::NOENT);
    EXPECT_EQ((*ns)->unmount("/").error(), uapi::err::INVAL);
}

TEST(FsNamespaceTest, StackedMountsBindAndCloneIsolation) {
    auto root_fs = MemFs::make();
    auto layer1 = MemFs::make();
    auto layer2 = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    // Unsupported mount flags.
    EXPECT_EQ((*ns)->mount("/", layer1, MountFlags::Before).error(), uapi::err::NOTSUP);
    EXPECT_EQ((*ns)->mount("/", layer1, MountFlags::After).error(), uapi::err::NOTSUP);
    EXPECT_EQ((*ns)->mount("/", layer1, MountFlags::Create).error(), uapi::err::NOTSUP);

    // Stacked mounts at /mnt unwind LIFO.
    ASSERT_TRUE((*ns)->mkdir("/mnt").has_value());
    ASSERT_TRUE((*ns)->mount("/mnt", layer1).has_value());
    ASSERT_TRUE((*ns)->create("/mnt/from1", OpenMode::Write, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->mount("/mnt", layer2).has_value());
    ASSERT_TRUE((*ns)->create("/mnt/from2", OpenMode::Write, Mode::DefaultFile).has_value());
    EXPECT_TRUE((*ns)->stat("/mnt/from2").has_value());
    EXPECT_EQ((*ns)->stat("/mnt/from1").error(), uapi::err::NOENT);

    // Relative unmount(".") on a mount point chan works.
    auto mnt_chan = (*ns)->walk("/mnt");
    ASSERT_TRUE(mnt_chan.has_value());
    ASSERT_TRUE((*ns)->unmount(**mnt_chan, ".").has_value());
    EXPECT_TRUE((*ns)->stat("/mnt/from1").has_value());
    ASSERT_TRUE((*ns)->unmount("/mnt").has_value());

    // Dir & file bind, type mismatches, cycle rejection.
    ASSERT_TRUE((*ns)->mkdir("/src").has_value());
    ASSERT_TRUE((*ns)->mkdir("/dst").has_value());
    ASSERT_TRUE((*ns)->create("/src/hello", OpenMode::ReadWrite, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->create("/f1", OpenMode::ReadWrite, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->create("/f2", OpenMode::ReadWrite, Mode::DefaultFile).has_value());

    EXPECT_EQ((*ns)->bind("/f1", "/dst").error(), uapi::err::NOTDIR);
    EXPECT_EQ((*ns)->bind("/src", "/f2").error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->bind("/src", "/src").error(), uapi::err::INVAL);

    ASSERT_TRUE((*ns)->bind("/src", "/dst").has_value());
    EXPECT_TRUE((*ns)->stat("/dst/hello").has_value());
    EXPECT_EQ((*ns)->bind("/dst", "/src").error(), uapi::err::INVAL);

    // Nested mount under a bound path blocks unmounting the bind with BUSY.
    ASSERT_TRUE((*ns)->mkdir("/dst/sub").has_value());
    ASSERT_TRUE((*ns)->mount("/dst/sub", layer2).has_value());
    EXPECT_EQ((*ns)->unmount("/dst").error(), uapi::err::BUSY);
    ASSERT_TRUE((*ns)->unmount("/dst/sub").has_value());

    // Unrelated mount on same backing FS must not block unmounting a bind.
    ASSERT_TRUE((*ns)->mkdir("/other").has_value());
    ASSERT_TRUE((*ns)->mount("/other", layer1).has_value());
    ASSERT_TRUE((*ns)->unmount("/dst").has_value());
    ASSERT_TRUE((*ns)->unmount("/other").has_value());

    // File-to-file bind.
    {
        auto f1 = (*ns)->open("/f1", OpenMode::Write);
        ASSERT_TRUE(f1.has_value());
        EXPECT_EQ(*write_str(**f1, "bound-file"), 10ULL);
    }
    ASSERT_TRUE((*ns)->bind("/f1", "/f2").has_value());
    auto f2 = (*ns)->open("/f2", OpenMode::Read);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(read_all(**f2), "bound-file");
    ASSERT_TRUE((*ns)->unmount("/f2").has_value());

    // Clone isolation: mounts/unmounts do not bleed across namespaces.
    ASSERT_TRUE((*ns)->mount("/mnt", layer1).has_value());
    auto cloned = (*ns)->clone();
    ASSERT_TRUE(cloned->unmount("/mnt").has_value());
    EXPECT_EQ(cloned->stat("/mnt/from1").error(), uapi::err::NOENT);
    EXPECT_TRUE((*ns)->stat("/mnt/from1").has_value());

    ASSERT_TRUE(cloned->mount("/dst", layer2).has_value());
    EXPECT_TRUE(cloned->stat("/dst/from2").has_value());
    EXPECT_EQ((*ns)->stat("/dst/from2").error(), uapi::err::NOENT);
}

TEST(FsOwnedFidTest, LifecycleMoveAndImmediateReset) {
    auto ctl_fs = StaticCtlFs::make();
    const uint64_t base_refs = ctl_fs->ref_count();

    // Default empty handle must not retain `ctl_fs`.
    {
        OwnedFid empty{};
        EXPECT_FALSE(static_cast<bool>(empty));
        EXPECT_EQ(empty.fs(), nullptr);
        EXPECT_EQ(ctl_fs->ref_count(), base_refs);
        EXPECT_EQ(ctl_fs->active_fids(), 0ULL);
    }

    // Move construction, move assignment replacement, and immediate reset.
    auto a1 = ctl_fs->attach();
    auto a2 = ctl_fs->attach();
    ASSERT_TRUE(a1.has_value());
    ASSERT_TRUE(a2.has_value());

    OwnedFid f1{ctl_fs, a1->token};
    OwnedFid f2{ctl_fs, a2->token};
    EXPECT_EQ(ctl_fs->active_fids(), 2ULL);
    EXPECT_EQ(ctl_fs->ref_count(), base_refs + 2);

    OwnedFid moved = std::move(f1);
    EXPECT_FALSE(static_cast<bool>(f1));
    EXPECT_EQ(f1.fs(), nullptr);
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(moved.token(), a1->token);
    EXPECT_EQ(ctl_fs->active_fids(), 2ULL);
    EXPECT_EQ(ctl_fs->ref_count(), base_refs + 2);

    // Replacing `f2` must clunk `a2->token` and drop its ref immediately.
    f2 = std::move(moved);
    EXPECT_FALSE(static_cast<bool>(moved));
    EXPECT_EQ(f2.token(), a1->token);
    EXPECT_EQ(ctl_fs->active_fids(), 1ULL);
    EXPECT_EQ(ctl_fs->ref_count(), base_refs + 1);

    // Explicit reset() clunks and drops `RefPtr<Filesystem>` immediately.
    f2.reset();
    EXPECT_FALSE(static_cast<bool>(f2));
    EXPECT_EQ(f2.fs(), nullptr);
    EXPECT_EQ(ctl_fs->active_fids(), 0ULL);
    EXPECT_EQ(ctl_fs->ref_count(), base_refs);
}

TEST(FsNamespaceTest, ReviewRegressionFixes) {
    // 1. Self-mount cycle rejection.
    auto root_fs = MemFs::make();
    auto layer1 = MemFs::make();
    auto layer2 = MemFs::make();
    auto sub_fs = MemFs::make();
    ASSERT_TRUE(root_fs && layer1 && layer2 && sub_fs);

    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());
    EXPECT_EQ((*ns)->mount("/", root_fs).error(), uapi::err::INVAL);

    ASSERT_TRUE((*ns)->mkdir("/mnt").has_value());
    ASSERT_TRUE((*ns)->mount("/mnt", layer1).has_value());
    EXPECT_EQ((*ns)->mount("/mnt", layer1).error(), uapi::err::INVAL);

    // 2. Stacked mount over a dir with a child mount must not deadlock unmount.
    ASSERT_TRUE((*ns)->mkdir("/mnt/sub").has_value());
    ASSERT_TRUE((*ns)->mount("/mnt/sub", sub_fs).has_value());
    ASSERT_TRUE((*ns)->mount("/mnt", layer2).has_value());
    ASSERT_TRUE((*ns)->unmount("/mnt").has_value());
    EXPECT_EQ((*ns)->unmount("/mnt").error(), uapi::err::BUSY);
    ASSERT_TRUE((*ns)->unmount("/mnt/sub").has_value());
    ASSERT_TRUE((*ns)->unmount("/mnt").has_value());

    // 3. bind("/a", "/b") then mount("/a", fs1): unmount("/b") detaches /b, not /a.
    ASSERT_TRUE((*ns)->mkdir("/a").has_value());
    ASSERT_TRUE((*ns)->mkdir("/b").has_value());
    ASSERT_TRUE((*ns)->create("/a/in_a", OpenMode::Write, Mode::DefaultFile).has_value());
    ASSERT_TRUE((*ns)->bind("/a", "/b").has_value());
    ASSERT_TRUE((*ns)->mount("/a", layer1).has_value());
    ASSERT_TRUE((*ns)->create("/a/in_layer1", OpenMode::Write, Mode::DefaultFile).has_value());

    ASSERT_TRUE((*ns)->unmount("/b").has_value());
    EXPECT_TRUE((*ns)->stat("/a/in_layer1").has_value());
    EXPECT_EQ((*ns)->stat("/b/in_layer1").error(), uapi::err::NOENT);
    ASSERT_TRUE((*ns)->unmount("/a").has_value());
    EXPECT_TRUE((*ns)->stat("/a/in_a").has_value());

    // 4. Invalid OpenMode access value (Write | ReadWrite == 3) and unknown bits.
    const OpenMode bad_access = OpenMode::Write | OpenMode::ReadWrite;
    const OpenMode bad_bits = static_cast<OpenMode>(0x1000U);
    EXPECT_EQ((*ns)->open("/a/in_a", bad_access).error(), uapi::err::INVAL);
    EXPECT_EQ((*ns)->open("/a/in_a", bad_bits).error(), uapi::err::INVAL);
    EXPECT_EQ((*ns)->create("/a/bad1", bad_access, Mode::DefaultFile).error(), uapi::err::INVAL);
    EXPECT_EQ((*ns)->create("/a/bad2", bad_bits, Mode::DefaultFile).error(), uapi::err::INVAL);
}

TEST(FsMemFsTest, DeepTreeIterativeTeardown) {
    auto mem = MemFs::make();
    auto att = mem->attach();
    ASSERT_TRUE(att.has_value());
    OwnedFid fid{mem, att->token};
    for(int depth = 0; depth < 64; ++depth) {
        auto next_qid = mem->create(fid.token(), "d", OpenMode::Read, Mode::Dir | Mode::DefaultDir);
        ASSERT_TRUE(next_qid.has_value()) << depth;
        // Clone parent? create() transitions fid in place to opened dir; walk a fresh fid.
        fid.reset();
        auto fresh = mem->attach();
        ASSERT_TRUE(fresh.has_value());
        fid = OwnedFid{mem, fresh->token};
        for(int j = 0; j <= depth; ++j) {
            auto w = mem->walk_one(fid.token(), "d");
            ASSERT_TRUE(w.has_value()) << j;
        }
    }
    fid.reset();
    // Dropping `mem` runs iterative `destroy_subtree()` cleanly.
    mem.reset();
}

TEST(FsConcurrencyTest, ConcurrentOperationsAcrossThreads) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());
    ASSERT_TRUE((*ns)->mkdir("/work").has_value());
    ASSERT_TRUE((*ns)->create("/work/shared", OpenMode::ReadWrite, Mode::DefaultFile).has_value());

    constexpr int THREADS = 4;
    constexpr int ITERS = 80;
    std::vector<std::thread> workers;
    workers.reserve(THREADS);

    for(int t = 0; t < THREADS; ++t) {
        workers.emplace_back([&, t]() {
            for(int i = 0; i < ITERS; ++i) {
                const std::string path = "/work/t" + std::to_string(t) + "_" + std::to_string(i);
                auto f = (*ns)->create(path, OpenMode::ReadWrite, Mode::DefaultFile);
                if(f) {
                    (void)write_str(**f, "payload");
                    EXPECT_EQ((*f)->seek(0, SeekWhence::Set), 0ULL);
                    EXPECT_EQ(read_all(**f), "payload");
                }
                (void)(*ns)->remove(path);

                auto app = (*ns)->open("/work/shared", OpenMode::Write | OpenMode::Append);
                if(app) {
                    (void)write_str(**app, "x");
                }

                auto copy = (*ns)->clone();
                auto sub_fs = MemFs::make();
                const std::string mp = "/work/m" + std::to_string(t);
                (void)copy->mkdir(mp);
                if(copy->mount(mp, sub_fs)) {
                    (void)copy->stat(mp);
                    (void)copy->unmount(mp);
                }
                (void)copy->remove(mp);
            }
        });
    }
    for(auto& w: workers) {
        w.join();
    }

    auto st = (*ns)->stat("/work/shared");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->length, static_cast<uint64_t>(THREADS * ITERS));
}

TEST(FsTest, MemFsSortedReadDirAndRenameReindex) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());
    ASSERT_TRUE((*ns)->mkdir("/sort").has_value());

    // Create entries out of lexicographical order.
    for(std::string_view name: {"/sort/z", "/sort/a", "/sort/m", "/sort/b"}) {
        ASSERT_TRUE((*ns)->create(name, OpenMode::ReadWrite, Mode::DefaultFile).has_value());
    }

    auto read_raw_order = [&]() -> std::vector<std::string> {
        auto dir = (*ns)->open("/sort", OpenMode::Read);
        EXPECT_TRUE(dir.has_value());
        std::vector<std::string> names;
        std::array<dir_entry, 2> batch{};
        for(;;) {
            auto n = (*dir)->read_dir(batch);
            EXPECT_TRUE(n.has_value());
            if(!n || *n == 0) {
                break;
            }
            for(std::size_t i = 0; i < *n; ++i) {
                names.emplace_back(batch[i].name.view());
            }
        }
        return names;
    };

    EXPECT_EQ(read_raw_order(), (std::vector<std::string>{"a", "b", "m", "z"}));

    // Rename "z" -> "aa" and verify tree re-indexing (old key gone, new order).
    stat_update rename_z{};
    rename_z.name = NameBuf{"aa"};
    ASSERT_TRUE((*ns)->wstat("/sort/z", rename_z).has_value());
    EXPECT_EQ((*ns)->stat("/sort/z").error(), uapi::err::NOENT);
    EXPECT_TRUE((*ns)->stat("/sort/aa").has_value());
    EXPECT_EQ(read_raw_order(), (std::vector<std::string>{"a", "aa", "b", "m"}));

    // Renaming to the same name must succeed and keep order intact.
    stat_update rename_same{};
    rename_same.name = NameBuf{"m"};
    ASSERT_TRUE((*ns)->wstat("/sort/m", rename_same).has_value());
    EXPECT_EQ(read_raw_order(), (std::vector<std::string>{"a", "aa", "b", "m"}));
}

namespace {

class MockCharDevice final : public dev::CharDevice {
public:
    void set_read_input(std::string input) {
        std::lock_guard guard{m_mutex};
        m_input = std::move(input);
    }

    void set_block_read(bool block) {
        {
            std::lock_guard guard{m_mutex};
            m_block_read = block;
        }
        m_cv.notify_all();
    }

    void wait_until_read_entered() {
        std::unique_lock lock{m_mutex};
        m_cv.wait(lock, [&]() { return m_read_entered; });
    }

    std::string written_output() const {
        std::lock_guard guard{m_mutex};
        return m_output;
    }

    Result<std::size_t> read(std::span<char> buffer) noexcept override {
        if(buffer.empty()) {
            return 0;
        }
        std::unique_lock lock{m_mutex};
        m_read_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [&]() { return !m_block_read; });
        const std::size_t n = std::min(buffer.size(), m_input.size());
        if(n > 0) {
            std::memcpy(buffer.data(), m_input.data(), n);
            m_input.erase(0, n);
        }
        return n;
    }

    Result<std::size_t> write(std::span<const char> data) noexcept override {
        std::lock_guard guard{m_mutex};
        m_output.append(data.data(), data.size());
        return data.size();
    }

private:
    mutable std::mutex m_mutex{};
    std::condition_variable m_cv{};
    std::string m_input{};
    std::string m_output{};
    bool m_block_read = false;
    bool m_read_entered = false;
};

}  // namespace

TEST(FsDevFsTest, TreeLayoutDevicesAndErrors) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());
    ASSERT_TRUE((*ns)->mkdir("/dev").has_value());

    // 1. DevFs with null console returns NODEV on /dev/console I/O.
    auto null_devfs = DevFs::make(nullptr);
    ASSERT_TRUE((*ns)->mount("/dev", null_devfs).has_value());

    // Verify exact directory listing order ("console", "null", "zero").
    {
        auto dev_dir = (*ns)->open("/dev", OpenMode::Read);
        ASSERT_TRUE(dev_dir.has_value());
        std::array<dir_entry, 8> entries{};
        auto n = (*dev_dir)->read_dir(entries);
        ASSERT_TRUE(n.has_value());
        ASSERT_EQ(*n, 3ULL);
        EXPECT_EQ(entries[0].name.view(), "console");
        EXPECT_EQ(entries[1].name.view(), "null");
        EXPECT_EQ(entries[2].name.view(), "zero");
        for(std::size_t i = 0; i < 3; ++i) {
            EXPECT_TRUE(is_stream(entries[i].id));
            EXPECT_FALSE(is_dir(entries[i].id));
            EXPECT_EQ(perm_bits(entries[i].mode), static_cast<Mode>(0666U));
        }
    }

    {
        auto con = (*ns)->open("/dev/console", OpenMode::ReadWrite);
        ASSERT_TRUE(con.has_value());
        EXPECT_TRUE((*con)->is_stream());
        std::array<std::byte, 8> buf{};
        EXPECT_EQ((*con)->read(buf).error(), uapi::err::NODEV);
        EXPECT_EQ(write_str(**con, "hi").error(), uapi::err::NODEV);
    }

    // 2. /dev/null and /dev/zero semantics + Trunc/Append no-op on open.
    {
        auto devnull =
            (*ns)->open("/dev/null", OpenMode::ReadWrite | OpenMode::Trunc | OpenMode::Append);
        ASSERT_TRUE(devnull.has_value());
        EXPECT_TRUE((*devnull)->is_stream());
        std::array<std::byte, 16> buf{};
        EXPECT_EQ(*(*devnull)->read(buf), 0ULL);
        EXPECT_EQ(*write_str(**devnull, "discarded"), 9ULL);

        auto devzero =
            (*ns)->open("/dev/zero", OpenMode::ReadWrite | OpenMode::Trunc | OpenMode::Append);
        ASSERT_TRUE(devzero.has_value());
        EXPECT_TRUE((*devzero)->is_stream());
        std::fill(buf.begin(), buf.end(), std::byte{0xAA});
        EXPECT_EQ(*(*devzero)->read(buf), buf.size());
        EXPECT_TRUE(
            std::all_of(buf.begin(), buf.end(), [](std::byte b) { return b == std::byte{0}; }));
        EXPECT_EQ(*write_str(**devzero, "ignored"), 7ULL);
    }

    // 3. ROFS and directory/path error semantics.
    EXPECT_EQ((*ns)->open("/dev", OpenMode::Write).error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->open("/dev", OpenMode::Read | OpenMode::Trunc).error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->open("/dev", OpenMode::Read | OpenMode::Append).error(), uapi::err::ISDIR);
    EXPECT_EQ((*ns)->create("/dev/newfile", OpenMode::Write, Mode::DefaultFile).error(),
              uapi::err::ROFS);
    EXPECT_EQ((*ns)->remove("/dev/null").error(), uapi::err::ROFS);
    EXPECT_EQ((*ns)->wstat("/dev/null", stat_update{.mtime = 123ULL}).error(), uapi::err::ROFS);
    EXPECT_EQ((*ns)->stat("/dev/missing").error(), uapi::err::NOENT);
    EXPECT_EQ((*ns)->stat("/dev/null/child").error(), uapi::err::NOTDIR);

    // 4. Mount DevFs backed by a mock CharDevice.
    MockCharDevice mock_uart;
    mock_uart.set_read_input("hello-uart");
    auto live_devfs = DevFs::make(&mock_uart);
    ASSERT_TRUE((*ns)->unmount("/dev").has_value());
    ASSERT_TRUE((*ns)->mount("/dev", live_devfs).has_value());

    {
        auto con = (*ns)->open("/dev/console", OpenMode::ReadWrite | OpenMode::Trunc);
        ASSERT_TRUE(con.has_value());
        EXPECT_EQ(*write_str(**con, "out-bytes"), 9ULL);
        EXPECT_EQ(mock_uart.written_output(), "out-bytes");
        EXPECT_EQ(read_all(**con), "hello-uart");
    }
}

TEST(FsDevFsTest, HeapFreeFidExhaustionAndGenerationReuse) {
    auto devfs = DevFs::make(nullptr);
    auto root = devfs->attach();
    ASSERT_TRUE(root.has_value());

    std::vector<OwnedFid> fids;
    fids.reserve(DevFs::MAX_FIDS);
    fids.emplace_back(devfs, root->token);

    for(std::size_t i = 1; i < DevFs::MAX_FIDS; ++i) {
        auto cloned = devfs->clone(fids.front().token());
        ASSERT_TRUE(cloned.has_value()) << i;
        fids.emplace_back(devfs, *cloned);
    }

    // Slot table is full: both clone() and attach() must return NOMEM.
    EXPECT_EQ(devfs->clone(fids.front().token()).error(), uapi::err::NOMEM);
    EXPECT_EQ(devfs->attach().error(), uapi::err::NOMEM);

    // Release one fid and verify stale FidToken is rejected while slot is reused
    // with a fresh generation.
    const FidToken stale_token = fids.back().token();
    fids.pop_back();
    EXPECT_EQ(devfs->stat(stale_token).error(), uapi::err::BADF);

    auto reallocated = devfs->clone(fids.front().token());
    ASSERT_TRUE(reallocated.has_value());
    EXPECT_NE(*reallocated, stale_token);
    EXPECT_EQ(devfs->stat(stale_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->open(stale_token, OpenMode::Read).error(), uapi::err::BADF);

    fids.emplace_back(devfs, *reallocated);
    EXPECT_TRUE(devfs->stat(fids.back().token()).has_value());
    EXPECT_EQ(devfs->clone(fids.front().token()).error(), uapi::err::NOMEM);
}

TEST(FsOpenFileStreamTest, SeekPreadPwriteReturnSpipeAndConcurrentReadWrite) {
    MockCharDevice mock_uart;
    mock_uart.set_read_input("pong");
    mock_uart.set_block_read(true);

    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());
    ASSERT_TRUE((*ns)->mkdir("/dev").has_value());
    ASSERT_TRUE((*ns)->mount("/dev", DevFs::make(&mock_uart)).has_value());

    auto reg = (*ns)->create("/reg.txt", OpenMode::ReadWrite, Mode::DefaultFile);
    ASSERT_TRUE(reg.has_value());
    EXPECT_FALSE((*reg)->is_stream());

    auto con = (*ns)->open("/dev/console", OpenMode::ReadWrite);
    ASSERT_TRUE(con.has_value());
    EXPECT_TRUE((*con)->is_stream());

    // Stream OpenFile rejects seek, pread, and pwrite with SPIPE.
    EXPECT_EQ((*con)->seek(0, SeekWhence::Set).error(), uapi::err::SPIPE);
    EXPECT_EQ((*con)->seek(0, SeekWhence::Cur).error(), uapi::err::SPIPE);
    EXPECT_EQ((*con)->seek(0, SeekWhence::End).error(), uapi::err::SPIPE);
    std::array<std::byte, 4> buf{};
    EXPECT_EQ((*con)->pread(0, buf).error(), uapi::err::SPIPE);
    EXPECT_EQ(pwrite_str(**con, 0, "ab").error(), uapi::err::SPIPE);

    // Concurrent read + write on the SAME stream OpenFile must not deadlock on
    // OpenFile::m_lock or DevFs::m_lock.
    std::string read_result;
    std::thread reader([&]() { read_result = read_all(**con); });

    mock_uart.wait_until_read_entered();
    EXPECT_EQ(*write_str(**con, "ping"), 4ULL);
    EXPECT_EQ(mock_uart.written_output(), "ping");

    mock_uart.set_block_read(false);
    reader.join();
    EXPECT_EQ(read_result, "pong");
}

TEST(FsOwnedFidTest, AllowsAllZeroFidToken) {
    class ZeroFidFs final : public Filesystem {
    public:
        static RefPtr<ZeroFidFs> make() noexcept {
            return RefPtr<ZeroFidFs>::adopt(new ZeroFidFs());
        }

        std::size_t clunk_count() const noexcept {
            return m_clunk_count;
        }

        Result<attach_result> attach() noexcept override {
            return attach_result{.token = FidToken::from(uint64_t{0}), .root_qid = qid{.path = 1}};
        }

        Result<FidToken> clone(FidToken) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<qid> walk_one(FidToken, std::string_view) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<qid> open(FidToken, OpenMode) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<qid> create(FidToken, std::string_view, OpenMode, Mode) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<std::size_t> read(FidToken, uint64_t, std::span<std::byte>) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<std::size_t> write(FidToken,
                                  uint64_t,
                                  std::span<const std::byte>) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<std::size_t> read_dir(FidToken, uint64_t, std::span<dir_entry>) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<stat_info> stat(FidToken) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<void> wstat(FidToken, const stat_update&) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        Result<void> remove(FidToken) noexcept override {
            return std::unexpected(uapi::err::NOSYS);
        }

        void clunk(FidToken token) noexcept override {
            EXPECT_EQ(token, FidToken::from(uint64_t{0}));
            ++m_clunk_count;
        }

    private:
        std::size_t m_clunk_count = 0;
    };

    auto zero_fs = ZeroFidFs::make();
    auto att = zero_fs->attach();
    ASSERT_TRUE(att.has_value());
    EXPECT_EQ(att->token, FidToken::from(uint64_t{0}));

    OwnedFid owned{zero_fs, att->token};
    EXPECT_TRUE(static_cast<bool>(owned));
    EXPECT_EQ(owned.token(), FidToken::from(uint64_t{0}));

    OwnedFid moved = std::move(owned);
    EXPECT_FALSE(static_cast<bool>(owned));
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(moved.token(), FidToken::from(uint64_t{0}));
    EXPECT_EQ(zero_fs->clunk_count(), 0ULL);

    moved.reset();
    EXPECT_FALSE(static_cast<bool>(moved));
    EXPECT_EQ(zero_fs->clunk_count(), 1ULL);
}

TEST(FsOwnedFidTest, AssertsOnNullFilesystemAndInvalidClunk) {
    auto devfs = DevFs::make(nullptr);
    auto memfs = MemFs::make();
    auto other_memfs = MemFs::make();
    const FidToken corrupt_token = FidToken::from(uint64_t{(1ULL << 32) | (1ULL << 16)});

    auto live_dev_att = devfs->attach();
    ASSERT_TRUE(live_dev_att.has_value());
    OwnedFid live_dev{devfs, live_dev_att->token};
    const FidToken corrupt_live_dev =
        FidToken::from(live_dev.token().as<uint64_t>() | (1ULL << 32));

    auto foreign_mem_att = other_memfs->attach();
    ASSERT_TRUE(foreign_mem_att.has_value());
    OwnedFid foreign_mem{other_memfs, foreign_mem_att->token};

    EXPECT_DEATH((void)OwnedFid(nullptr, FidToken{}), "non-null Filesystem");
    EXPECT_DEATH((void)OwnedFid{}.token(), "empty handle");
    EXPECT_DEATH((void)OwnedFid{}.clone(), "empty handle");
    EXPECT_DEATH(devfs->clunk(FidToken{}), "invalid, unknown, or double-clunked fid");
    EXPECT_DEATH(devfs->clunk(corrupt_token), "invalid, unknown, or double-clunked fid");
    EXPECT_DEATH(devfs->clunk(corrupt_live_dev), "invalid, unknown, or double-clunked fid");
    EXPECT_DEATH(memfs->clunk(FidToken{}), "null fid token");
    EXPECT_DEATH(memfs->clunk(foreign_mem.token()), "foreign or unlinked fid");
}

namespace {

template <typename T>
concept can_fid_token_from = requires(T value) { FidToken::from(value); };

template <typename T>
concept can_fid_token_as = requires(const FidToken token) { token.as<T>(); };

}  // namespace

TEST(FsTypesTest, FidTokenOpaqueTokenRoundTrip) {
    struct packed_struct {
        uint16_t a = 0;
        uint16_t b = 0;
        uint32_t c = 0;
    };

    struct wide_struct {
        uint64_t lo = 0;
        uint64_t hi = 0;
    };

    struct padded_struct {
        uint8_t tag = 0;
        uint32_t value = 0;
    };

    using fn_ptr = void (*)();

    static_assert(sizeof(packed_struct) == FidToken::SIZE);
    static_assert(std::has_unique_object_representations_v<packed_struct>);
    static_assert(sizeof(wide_struct) == 16);
    static_assert(sizeof(padded_struct) == FidToken::SIZE);
    static_assert(!std::has_unique_object_representations_v<padded_struct>);

    static_assert(can_fid_token_from<uint64_t> && can_fid_token_as<uint64_t>);
    static_assert(can_fid_token_from<packed_struct> && can_fid_token_as<packed_struct>);
    static_assert(can_fid_token_from<int*> && can_fid_token_as<int*>);
    static_assert(can_fid_token_from<void*> && can_fid_token_as<void*>);

    // Sub-8-byte integers, >8-byte structs, padded structs, and function pointers must be rejected.
    static_assert(!can_fid_token_from<uint32_t> && !can_fid_token_as<uint32_t>);
    static_assert(!can_fid_token_from<uint16_t> && !can_fid_token_as<uint16_t>);
    static_assert(!can_fid_token_from<wide_struct> && !can_fid_token_as<wide_struct>);
    static_assert(!can_fid_token_from<padded_struct> && !can_fid_token_as<padded_struct>);
    static_assert(!can_fid_token_from<fn_ptr> && !can_fid_token_as<fn_ptr>);

    static_assert(FidToken::from(uint64_t{0x0123456789ABCDEFULL}).as<uint64_t>() ==
                  0x0123456789ABCDEFULL);
    static_assert(FidToken::from(uint64_t{0ULL}) == FidToken{});

    constexpr FidToken struct_token =
        FidToken::from(packed_struct{.a = 7U, .b = 42U, .c = 0xDEADBEEFU});
    static_assert(struct_token != FidToken{});
    static_assert(struct_token.as<packed_struct>().a == 7U);
    static_assert(struct_token.as<packed_struct>().b == 42U);
    static_assert(struct_token.as<packed_struct>().c == 0xDEADBEEFU);

    int target = 123;
    const FidToken int_ptr_token = FidToken::from(&target);
    EXPECT_NE(int_ptr_token, FidToken{});
    EXPECT_EQ(int_ptr_token.as<int*>(), &target);

    void* raw_ptr = &target;
    const FidToken void_ptr_token = FidToken::from(raw_ptr);
    EXPECT_EQ(void_ptr_token, int_ptr_token);
    EXPECT_EQ(void_ptr_token.as<void*>(), raw_ptr);
}

TEST(FsDevFsTest, FidGenerationWraparoundAndInvalidOpenedFidErrors) {
    auto devfs = DevFs::make(nullptr);

    // Cycle attach + clunk on slot 0 across the full 16-bit generation range
    // (0xFFFF -> 1, skipping 0 so live tokens never collide with FidToken{}).
    const FidToken zero_token{};
    FidToken first_token = zero_token;
    FidToken prev_token = zero_token;
    for(uint32_t iter = 1; iter <= 65536U; ++iter) {
        auto att = devfs->attach();
        ASSERT_TRUE(att.has_value()) << iter;
        const FidToken token = att->token;
        EXPECT_NE(token, zero_token);
        EXPECT_NE(token, prev_token);
        if(iter == 1U) {
            first_token = token;
        } else if(iter <= 65535U) {
            EXPECT_NE(token, first_token) << iter;
        } else {
            EXPECT_EQ(token, first_token);
        }
        devfs->clunk(token);
        prev_token = token;
    }
    EXPECT_EQ(devfs->stat(prev_token).error(), uapi::err::BADF);

    // Non-clunk error handling on unallocated, corrupted, out-of-bounds, and stale tokens.
    const FidToken corrupt_token = FidToken::from(uint64_t{(1ULL << 32) | (1ULL << 16)});
    const FidToken oob_index_token = FidToken::from(uint64_t{(1ULL << 16) | DevFs::MAX_FIDS});

    EXPECT_EQ(devfs->stat(zero_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->open(zero_token, OpenMode::Read).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->clone(zero_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->walk_one(zero_token, "null").error(), uapi::err::BADF);

    EXPECT_EQ(devfs->stat(corrupt_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->open(corrupt_token, OpenMode::Read).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->clone(corrupt_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->walk_one(corrupt_token, "null").error(), uapi::err::BADF);

    EXPECT_EQ(devfs->stat(oob_index_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->open(oob_index_token, OpenMode::Read).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->clone(oob_index_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->walk_one(oob_index_token, "null").error(), uapi::err::BADF);

    EXPECT_EQ(devfs->open(prev_token, OpenMode::Read).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->clone(prev_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->walk_one(prev_token, "null").error(), uapi::err::BADF);

    auto att = devfs->attach();
    ASSERT_TRUE(att.has_value());
    OwnedFid root{devfs, att->token};
    const FidToken corrupt_live_token = FidToken::from(root.token().as<uint64_t>() | (1ULL << 32));
    EXPECT_EQ(devfs->stat(corrupt_live_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->open(corrupt_live_token, OpenMode::Read).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->clone(corrupt_live_token).error(), uapi::err::BADF);
    EXPECT_EQ(devfs->walk_one(corrupt_live_token, "null").error(), uapi::err::BADF);

    EXPECT_EQ(devfs->walk_one(root.token(), "..").error(), uapi::err::INVAL);
    EXPECT_EQ(devfs->walk_one(root.token(), "").error(), uapi::err::INVAL);
    EXPECT_EQ(devfs->open(root.token(), static_cast<OpenMode>(0x3U)).error(), uapi::err::INVAL);

    ASSERT_TRUE(devfs->open(root.token(), OpenMode::Read).has_value());
    // Already-opened fid rejects repeat open(), clone(), and walk_one().
    EXPECT_EQ(devfs->open(root.token(), OpenMode::Read).error(), uapi::err::INVAL);
    EXPECT_EQ(devfs->clone(root.token()).error(), uapi::err::INVAL);
    EXPECT_EQ(devfs->walk_one(root.token(), "null").error(), uapi::err::INVAL);
}

TEST(FsOpenFileSeekTest, MaxOffsetCheckPreservesCursor) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    auto f = (*ns)->create("/seek_cap.bin", OpenMode::ReadWrite, Mode::DefaultFile);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(*write_str(**f, "0123456789"), 10ULL);
    ASSERT_EQ(*(*f)->seek(4, SeekWhence::Set), 4ULL);

    constexpr uint64_t MAX_OFF = 100ULL;
    // Set, Cur, and End exceeding max_offset must return INVAL and preserve tell() == 4.
    EXPECT_EQ((*f)->seek(101, SeekWhence::Set, MAX_OFF).error(), uapi::err::INVAL);
    EXPECT_EQ((*f)->tell(), 4ULL);
    EXPECT_EQ((*f)->seek(97, SeekWhence::Cur, MAX_OFF).error(), uapi::err::INVAL);
    EXPECT_EQ((*f)->tell(), 4ULL);
    EXPECT_EQ((*f)->seek(91, SeekWhence::End, MAX_OFF).error(), uapi::err::INVAL);
    EXPECT_EQ((*f)->tell(), 4ULL);

    // Exact max_offset succeeds.
    EXPECT_EQ(*(*f)->seek(100, SeekWhence::Set, MAX_OFF), 100ULL);
    EXPECT_EQ((*f)->tell(), 100ULL);
}

TEST(FsMemFsTest, MaxFileSizeEnforcedWithNospc) {
    auto root_fs = MemFs::make();
    auto ns = Namespace::make(root_fs);
    ASSERT_TRUE(ns.has_value());

    auto f = (*ns)->create("/cap.bin", OpenMode::ReadWrite, Mode::DefaultFile);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(*write_str(**f, "ok"), 2ULL);

    // wstat length > MemFs::MAX_FILE_SIZE -> NOSPC without mutating length.
    stat_update huge{};
    huge.length = MemFs::MAX_FILE_SIZE + 1;
    EXPECT_EQ((*f)->wstat(huge).error(), uapi::err::NOSPC);
    auto st = (*f)->stat();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->length, 2ULL);

    // pwrite crossing MemFs::MAX_FILE_SIZE -> NOSPC without mutating length.
    EXPECT_EQ(pwrite_str(**f, MemFs::MAX_FILE_SIZE, "x").error(), uapi::err::NOSPC);
    EXPECT_EQ(pwrite_str(**f, MemFs::MAX_FILE_SIZE - 1, "xy").error(), uapi::err::NOSPC);
    st = (*f)->stat();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->length, 2ULL);

    // Sequential write from seek offset at MemFs::MAX_FILE_SIZE -> NOSPC.
    ASSERT_EQ(*(*f)->seek(static_cast<int64_t>(MemFs::MAX_FILE_SIZE), SeekWhence::Set),
              MemFs::MAX_FILE_SIZE);
    EXPECT_EQ(write_str(**f, "z").error(), uapi::err::NOSPC);
    EXPECT_EQ((*f)->tell(), MemFs::MAX_FILE_SIZE);
    st = (*f)->stat();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->length, 2ULL);
}
