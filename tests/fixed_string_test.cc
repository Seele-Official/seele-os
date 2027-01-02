#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>

#include "util/fixed_string.h"
#include <gtest/gtest.h>

namespace {

constexpr bool constexpr_roundtrip() noexcept {
    FixedString<8> s{"hi"};
    if(s.size() != 2 || s.capacity() != 8 || s.empty()) {
        return false;
    }
    if(s[0] != 'h' || s[1] != 'i' || s.c_str()[2] != '\0') {
        return false;
    }
    if(!s.append("!!")) {
        return false;
    }
    std::string_view sv = s;
    if(sv != "hi!!" || s != "hi!!") {
        return false;
    }
    s.truncate(2);
    s.pop_back();
    if(s != "h" || s.data()[1] != '\0') {
        return false;
    }
    if(!s.resize_and_overwrite(4, [](std::span<char> dst) constexpr noexcept -> std::size_t {
           dst[0] = 'o';
           dst[1] = 'k';
           return 2;
       })) {
        return false;
    }
    if(s != "ok" || s.c_str()[2] != '\0') {
        return false;
    }
    s.clear();
    return s.empty() && s.size() == 0 && s.c_str()[0] == '\0';
}

static_assert(constexpr_roundtrip());
static_assert(FixedString<4>::CAPACITY == 4);
static_assert(FixedString<4>{} == "");
static_assert(FixedString<4>{"ab"} == FixedString<4>{"ab"});
static_assert(FixedString<4>{"ab"} != FixedString<4>{"cd"});
static_assert(FixedString<4>{"ab"} != "abc");

TEST(FixedStringTest, DefaultAndExplicitConstruction) {
    FixedString<8> empty;
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ(empty.size(), std::size_t{0});
    EXPECT_EQ(empty.capacity(), std::size_t{8});
    EXPECT_EQ(empty.view(), "");
    EXPECT_EQ(std::strlen(empty.c_str()), std::size_t{0});
    EXPECT_EQ(empty.data(), empty.c_str());

    FixedString<8> hello{"hello"};
    EXPECT_FALSE(hello.empty());
    EXPECT_EQ(hello.size(), std::size_t{5});
    EXPECT_EQ(hello[0], 'h');
    EXPECT_EQ(hello[4], 'o');
    EXPECT_EQ(hello.c_str()[5], '\0');
    EXPECT_EQ(static_cast<std::string_view>(hello), "hello");
    EXPECT_EQ(hello, "hello");
    EXPECT_EQ(hello, FixedString<8>{"hello"});
    EXPECT_NE(hello, FixedString<8>{"world"});
}

TEST(FixedStringTest, AssignAppendPushBackAndOverflowPreservation) {
    FixedString<5> s;

    EXPECT_TRUE(s.assign("abc"));
    EXPECT_EQ(s, "abc");
    EXPECT_EQ(s.c_str()[3], '\0');

    // Overflowing assign leaves previous contents intact.
    EXPECT_FALSE(s.assign("abcdef"));
    EXPECT_EQ(s, "abc");
    EXPECT_EQ(s.size(), std::size_t{3});

    EXPECT_TRUE(s.append("d"));
    EXPECT_EQ(s, "abcd");

    // Overflowing append leaves previous contents intact.
    EXPECT_FALSE(s.append("ef"));
    EXPECT_EQ(s, "abcd");
    EXPECT_EQ(s.size(), std::size_t{4});

    EXPECT_TRUE(s.push_back('e'));
    EXPECT_EQ(s, "abcde");
    EXPECT_EQ(s.c_str()[5], '\0');

    EXPECT_FALSE(s.push_back('f'));
    EXPECT_EQ(s, "abcde");
    EXPECT_EQ(s.size(), std::size_t{5});
}

TEST(FixedStringTest, PopTruncateAndClearMaintainNul) {
    FixedString<8> s{"kernel"};
    s.pop_back();
    EXPECT_EQ(s, "kerne");
    EXPECT_EQ(s.c_str()[5], '\0');

    s.truncate(3);
    EXPECT_EQ(s, "ker");
    EXPECT_EQ(s.c_str()[3], '\0');

    // Truncating to current size is a valid no-op.
    s.truncate(3);
    EXPECT_EQ(s, "ker");

    s.clear();
    EXPECT_TRUE(s.empty());
    EXPECT_EQ(s.size(), std::size_t{0});
    EXPECT_EQ(s.c_str()[0], '\0');
}

TEST(FixedStringTest, ResizeAndOverwrite) {
    FixedString<6> s{"init"};

    EXPECT_TRUE(s.resize_and_overwrite(5, [](std::span<char> dst) noexcept -> std::size_t {
        EXPECT_EQ(dst.size(), std::size_t{5});
        std::memcpy(dst.data(), "hello", 5);
        return 5;
    }));
    EXPECT_EQ(s, "hello");
    EXPECT_EQ(s.c_str()[5], '\0');

    // Shorter returned length shrinks and NUL-terminates.
    EXPECT_TRUE(s.resize_and_overwrite(6, [](std::span<char> dst) noexcept -> std::size_t {
        dst[0] = 'a';
        dst[1] = 'b';
        return 2;
    }));
    EXPECT_EQ(s, "ab");
    EXPECT_EQ(s.c_str()[2], '\0');

    // Requesting more than capacity fails without invoking the callback or mutating `s`.
    bool invoked = false;
    EXPECT_FALSE(s.resize_and_overwrite(7, [&](std::span<char>) noexcept -> std::size_t {
        invoked = true;
        return 0;
    }));
    EXPECT_FALSE(invoked);
    EXPECT_EQ(s, "ab");
}

}  // namespace
