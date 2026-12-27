#include "fs/devfs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

namespace {

constexpr uint8_t SLOT_IN_USE = 0x80U;
constexpr uint8_t SLOT_OPEN = 0x04U;
constexpr uint8_t SLOT_MODE_MASK = static_cast<uint8_t>(OpenMode::AccessMask | OpenMode::Trunc |
                                                        OpenMode::Append | OpenMode::RemoveOnClose);

static_assert((SLOT_MODE_MASK & (SLOT_IN_USE | SLOT_OPEN)) == 0U,
              "DevFs slot control bits must not collide with OpenMode bits");
static_assert(DevFs::MAX_FIDS <= 0x10000U, "DevFs::MAX_FIDS must fit in 16-bit fid index");

[[nodiscard]] constexpr bool is_slot_in_use(uint8_t flags) noexcept {
    return (flags & SLOT_IN_USE) != 0U;
}

[[nodiscard]] constexpr bool is_slot_open(uint8_t flags) noexcept {
    return (flags & SLOT_OPEN) != 0U;
}

[[nodiscard]] constexpr OpenMode slot_open_mode(uint8_t flags) noexcept {
    return static_cast<OpenMode>(flags & SLOT_MODE_MASK);
}

struct fid_token {
    uint16_t index = 0;
    uint16_t gen = 0;
    uint32_t reserved = 0;
};

static_assert(sizeof(fid_token) == FidToken::SIZE);
static_assert(std::has_unique_object_representations_v<fid_token>);

[[nodiscard]] constexpr FidToken encode_token(std::size_t index, uint16_t gen) noexcept {
    return FidToken::from(fid_token{
        .index = static_cast<uint16_t>(index),
        .gen = gen,
        .reserved = 0U,
    });
}

[[nodiscard]] constexpr std::optional<fid_token> decode_token(FidToken token) noexcept {
    const fid_token decoded = token.as<fid_token>();
    if(decoded.reserved != 0U || decoded.index >= DevFs::MAX_FIDS || decoded.gen == 0U) {
        return std::nullopt;
    }
    return decoded;
}

}  // namespace

DevFs::DevFs(dev::CharDevice* console) noexcept : m_console(console) {}

DevFs::~DevFs() noexcept {
    for(const fid_slot& slot: m_slots) {
        SEELE_ASSERT(!is_slot_in_use(slot.flags), "DevFs destroyed with active fids");
    }
}

RefPtr<DevFs> DevFs::make(dev::CharDevice* console) noexcept {
    return RefPtr<DevFs>::adopt(new DevFs(console));
}

DevFs::fid_slot* DevFs::find_slot_locked(FidToken token) noexcept {
    const std::optional<fid_token> decoded = decode_token(token);
    if(!decoded.has_value()) {
        return nullptr;
    }
    fid_slot& slot = m_slots[decoded->index];
    if(!is_slot_in_use(slot.flags) || slot.gen != decoded->gen) {
        return nullptr;
    }
    return &slot;
}

Result<FidToken> DevFs::alloc_slot_locked(Node node) noexcept {
    for(std::size_t i = 0; i < MAX_FIDS; ++i) {
        fid_slot& slot = m_slots[i];
        if(!is_slot_in_use(slot.flags)) {
            if(++slot.gen == 0U) {
                slot.gen = 1U;
            }
            slot.node = static_cast<uint8_t>(node);
            slot.flags = SLOT_IN_USE;
            return encode_token(i, slot.gen);
        }
    }
    return std::unexpected(uapi::err::NOMEM);
}

qid DevFs::qid_for(Node node) noexcept {
    return qid{
        .path = static_cast<uint64_t>(node),
        .version = 0,
        .type = (node == Node::Root) ? QidType::Dir : QidType::Stream,
    };
}

stat_info DevFs::stat_for(Node node) noexcept {
    stat_info info;
    info.id = qid_for(node);
    switch(node) {
        case Node::Root:
            info.mode = Mode::Dir | Mode::DefaultDir;
            info.name = NameBuf{"/"};
            break;
        case Node::Console:
            info.mode = static_cast<Mode>(0666U);
            info.name = NameBuf{"console"};
            break;
        case Node::Null:
            info.mode = static_cast<Mode>(0666U);
            info.name = NameBuf{"null"};
            break;
        case Node::Zero:
            info.mode = static_cast<Mode>(0666U);
            info.name = NameBuf{"zero"};
            break;
    }
    return info;
}

Result<attach_result> DevFs::attach() noexcept {
    LockGuard guard{m_lock};
    const FidToken token = SEELE_TRY(alloc_slot_locked(Node::Root));
    return attach_result{.token = token, .root_qid = qid_for(Node::Root)};
}

Result<FidToken> DevFs::clone(FidToken token) noexcept {
    LockGuard guard{m_lock};
    const fid_slot* src = find_slot_locked(token);
    if(src == nullptr) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_slot_open(src->flags)) {
        return std::unexpected(uapi::err::INVAL);
    }
    return alloc_slot_locked(static_cast<Node>(src->node));
}

Result<qid> DevFs::walk_one(FidToken token, std::string_view name) noexcept {
    LockGuard guard{m_lock};
    fid_slot* slot = find_slot_locked(token);
    if(slot == nullptr) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_slot_open(slot->flags)) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(static_cast<Node>(slot->node) != Node::Root) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    if(!is_valid_name(name)) {
        return std::unexpected(uapi::err::INVAL);
    }

    Node target{};
    if(name == "console") {
        target = Node::Console;
    } else if(name == "null") {
        target = Node::Null;
    } else if(name == "zero") {
        target = Node::Zero;
    } else {
        return std::unexpected(uapi::err::NOENT);
    }

    slot->node = static_cast<uint8_t>(target);
    return qid_for(target);
}

Result<qid> DevFs::open(FidToken token, OpenMode mode) noexcept {
    if(!is_valid_open_mode(mode)) {
        return std::unexpected(uapi::err::INVAL);
    }
    LockGuard guard{m_lock};
    fid_slot* slot = find_slot_locked(token);
    if(slot == nullptr) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_slot_open(slot->flags)) {
        return std::unexpected(uapi::err::INVAL);
    }
    const Node node = static_cast<Node>(slot->node);
    if(node == Node::Root) {
        if(can_write(mode) || has_flag(mode, OpenMode::Trunc) || has_flag(mode, OpenMode::Append)) {
            return std::unexpected(uapi::err::ISDIR);
        }
    }
    slot->flags = SLOT_IN_USE | SLOT_OPEN | static_cast<uint8_t>(mode);
    return qid_for(node);
}

Result<qid> DevFs::create(FidToken, std::string_view, OpenMode, Mode) noexcept {
    return std::unexpected(uapi::err::ROFS);
}

Result<std::size_t> DevFs::read(FidToken token, uint64_t, std::span<std::byte> out) noexcept {
    Node node{};
    dev::CharDevice* console = nullptr;
    {
        LockGuard guard{m_lock};
        const fid_slot* slot = find_slot_locked(token);
        if(slot == nullptr || !is_slot_open(slot->flags) ||
           !can_read(slot_open_mode(slot->flags))) {
            return std::unexpected(uapi::err::BADF);
        }
        node = static_cast<Node>(slot->node);
        console = m_console;
    }

    switch(node) {
        case Node::Root: return std::unexpected(uapi::err::ISDIR);
        case Node::Null: return 0;
        case Node::Zero:
            if(!out.empty()) {
                std::fill(out.begin(), out.end(), std::byte{0});
            }
            return out.size();
        case Node::Console:
            if(console == nullptr) {
                return std::unexpected(uapi::err::NODEV);
            }
            return console->read(std::span<char>{reinterpret_cast<char*>(out.data()), out.size()});
    }
    return std::unexpected(uapi::err::BADF);
}

Result<std::size_t> DevFs::write(FidToken token,
                                 uint64_t,
                                 std::span<const std::byte> data) noexcept {
    Node node{};
    dev::CharDevice* console = nullptr;
    {
        LockGuard guard{m_lock};
        const fid_slot* slot = find_slot_locked(token);
        if(slot == nullptr || !is_slot_open(slot->flags) ||
           !can_write(slot_open_mode(slot->flags))) {
            return std::unexpected(uapi::err::BADF);
        }
        node = static_cast<Node>(slot->node);
        console = m_console;
    }

    switch(node) {
        case Node::Root: return std::unexpected(uapi::err::ISDIR);
        case Node::Null:
        case Node::Zero: return data.size();
        case Node::Console:
            if(console == nullptr) {
                return std::unexpected(uapi::err::NODEV);
            }
            return console->write(
                std::span<const char>{reinterpret_cast<const char*>(data.data()), data.size()});
    }
    return std::unexpected(uapi::err::BADF);
}

Result<std::size_t> DevFs::read_dir(FidToken token,
                                    uint64_t offset,
                                    std::span<dir_entry> out) noexcept {
    LockGuard guard{m_lock};
    const fid_slot* slot = find_slot_locked(token);
    if(slot == nullptr || !is_slot_open(slot->flags) || !can_read(slot_open_mode(slot->flags))) {
        return std::unexpected(uapi::err::BADF);
    }
    if(static_cast<Node>(slot->node) != Node::Root) {
        return std::unexpected(uapi::err::NOTDIR);
    }

    static constexpr std::array<Node, 3> CHILDREN = {Node::Console, Node::Null, Node::Zero};
    if(out.empty() || offset >= CHILDREN.size()) {
        return 0;
    }

    std::size_t count = 0;
    for(std::size_t i = static_cast<std::size_t>(offset); i < CHILDREN.size() && count < out.size();
        ++i) {
        out[count++] = stat_for(CHILDREN[i]);
    }
    return count;
}

Result<stat_info> DevFs::stat(FidToken token) noexcept {
    LockGuard guard{m_lock};
    const fid_slot* slot = find_slot_locked(token);
    if(slot == nullptr) {
        return std::unexpected(uapi::err::BADF);
    }
    return stat_for(static_cast<Node>(slot->node));
}

Result<void> DevFs::wstat(FidToken, const stat_update&) noexcept {
    return std::unexpected(uapi::err::ROFS);
}

Result<void> DevFs::remove(FidToken) noexcept {
    return std::unexpected(uapi::err::ROFS);
}

void DevFs::clunk(FidToken token) noexcept {
    LockGuard guard{m_lock};
    fid_slot* slot = find_slot_locked(token);
    SEELE_ASSERT(slot != nullptr, "DevFs::clunk() invalid, unknown, or double-clunked fid");
    slot->flags = 0U;
    slot->node = 0U;
}

}  // namespace fs
