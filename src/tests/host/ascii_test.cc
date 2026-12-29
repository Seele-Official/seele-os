#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "util/ascii.h"
#include <gtest/gtest.h>

namespace {

// Concept constraints: standard signed/unsigned integer types only.
static_assert(ascii::integer<int8_t>);
static_assert(ascii::integer<uint8_t>);
static_assert(ascii::integer<int16_t>);
static_assert(ascii::integer<uint16_t>);
static_assert(ascii::integer<int32_t>);
static_assert(ascii::integer<uint32_t>);
static_assert(ascii::integer<int64_t>);
static_assert(ascii::integer<uint64_t>);
static_assert(ascii::integer<std::size_t>);
static_assert(ascii::integer<std::ptrdiff_t>);
static_assert(!ascii::integer<bool>);
static_assert(!ascii::integer<char>);
static_assert(!ascii::integer<char8_t>);
static_assert(!ascii::integer<char16_t>);
static_assert(!ascii::integer<char32_t>);
static_assert(!ascii::integer<wchar_t>);
static_assert(!ascii::integer<const int>);
static_assert(!ascii::integer<double>);

// Compile-time checks across all APIs.
static_assert(ascii::is_ascii('\0'));
static_assert(ascii::is_ascii('\x7f'));
static_assert(!ascii::is_ascii(static_cast<char>(0x80)));
static_assert(ascii::is_cntrl('\0') && ascii::is_cntrl('\x1f') && ascii::is_cntrl('\x7f'));
static_assert(!ascii::is_cntrl(' ') && !ascii::is_cntrl(static_cast<char>(0x80)));
static_assert(ascii::is_print(' ') && ascii::is_print('~') && !ascii::is_print('\x1f'));
static_assert(!ascii::is_graph(' ') && ascii::is_graph('!') && ascii::is_graph('~'));
static_assert(ascii::is_blank(' ') && ascii::is_blank('\t') && !ascii::is_blank('\n'));
static_assert(ascii::is_space(' ') && ascii::is_space('\t') && ascii::is_space('\n') &&
              ascii::is_space('\r') && ascii::is_space('\v') && ascii::is_space('\f'));
static_assert(ascii::is_digit('0') && ascii::is_digit('9') && !ascii::is_digit('a'));
static_assert(ascii::is_xdigit('0') && ascii::is_xdigit('a') && ascii::is_xdigit('F') &&
              !ascii::is_xdigit('g'));
static_assert(ascii::is_lower('a') && ascii::is_lower('z') && !ascii::is_lower('A'));
static_assert(ascii::is_upper('A') && ascii::is_upper('Z') && !ascii::is_upper('a'));
static_assert(ascii::is_alpha('m') && ascii::is_alpha('M') && !ascii::is_alpha('5'));
static_assert(ascii::is_alnum('5') && ascii::is_alnum('Q') && !ascii::is_alnum('_'));

static_assert(ascii::to_lower('A') == 'a');
static_assert(ascii::to_lower('Z') == 'z');
static_assert(ascii::to_lower('a') == 'a');
static_assert(ascii::to_lower('7') == '7');
static_assert(ascii::to_upper('a') == 'A');
static_assert(ascii::to_upper('z') == 'Z');
static_assert(ascii::to_upper('A') == 'A');
static_assert(ascii::to_upper('7') == '7');

static_assert(ascii::iequals("Hello_123", "hELLo_123"));
static_assert(!ascii::iequals("Hello", "Hell"));
static_assert(ascii::icompare("abc", "ABC") == 0);
static_assert(ascii::icompare("abc", "abd") < 0);
static_assert(ascii::icompare("abd", "ABC") > 0);
static_assert(ascii::icompare("ab", "abc") < 0);

static_assert(ascii::trim_left(" \t\nhello ") == "hello ");
static_assert(ascii::trim_right(" hello\r\n ") == " hello");
static_assert(ascii::trim(" \t\r\nhello world\v\f ") == "hello world");
static_assert(ascii::trim("   \t\n  ").empty());
static_assert(ascii::trim("").empty());

static_assert(ascii::digit_value('0') == 0);
static_assert(ascii::digit_value('9') == 9);
static_assert(!ascii::digit_value('a').has_value());
static_assert(ascii::hex_value('f') == 15);
static_assert(ascii::hex_value('A') == 10);
static_assert(!ascii::hex_value('g').has_value());
static_assert(ascii::digit_value('z', 36) == 35);
static_assert(ascii::digit_value('Z', 36) == 35);
static_assert(!ascii::digit_value('0', 1).has_value());
static_assert(!ascii::digit_value('0', 37).has_value());

static_assert(ascii::to_digit(0) == '0');
static_assert(ascii::to_digit(9) == '9');
static_assert(ascii::to_digit(10) == 'a');
static_assert(ascii::to_digit(15, true) == 'F');
static_assert(ascii::to_digit(35) == 'z');
static_assert(ascii::to_digit(35, true) == 'Z');
static_assert(ascii::to_digit(36) == '\0');

static_assert(ascii::parse_int<uint8_t>("255") == 255);
static_assert(!ascii::parse_int<uint8_t>("256").has_value());
static_assert(ascii::parse_int<uint8_t>("ff", 16) == 0xFF);
static_assert(ascii::parse_int<int8_t>("-128") == -128);
static_assert(ascii::parse_int<int8_t>("127") == 127);
static_assert(!ascii::parse_int<int8_t>("-129").has_value());
static_assert(!ascii::parse_int<int8_t>("128").has_value());
static_assert(ascii::parse_int<uint64_t>("18446744073709551615") ==
              std::numeric_limits<uint64_t>::max());
static_assert(ascii::parse_int<int64_t>("-9223372036854775808") ==
              std::numeric_limits<int64_t>::min());
static_assert(ascii::parse_int<int64_t>("9223372036854775807") ==
              std::numeric_limits<int64_t>::max());
static_assert(ascii::parse_int_prefix<uint8_t>("42px")->value == 42);
static_assert(ascii::parse_int_prefix<uint8_t>("42px")->consumed == 2);

TEST(AsciiTest, ClassificationAcrossAllByteValues) {
    for(int v = 0; v < 256; ++v) {
        const char ch = static_cast<char>(v);
        const bool is_ascii = v <= 0x7F;
        const bool is_cntrl = (v <= 0x1F) || (v == 0x7F);
        const bool is_print = (v >= 0x20) && (v <= 0x7E);
        const bool is_graph = (v >= 0x21) && (v <= 0x7E);
        const bool is_blank = (v == ' ') || (v == '\t');
        const bool is_space =
            (v == ' ') || (v == '\t') || (v == '\n') || (v == '\r') || (v == '\v') || (v == '\f');
        const bool is_digit = (v >= '0') && (v <= '9');
        const bool is_lower = (v >= 'a') && (v <= 'z');
        const bool is_upper = (v >= 'A') && (v <= 'Z');
        const bool is_alpha = is_lower || is_upper;
        const bool is_alnum = is_alpha || is_digit;
        const bool is_xdigit = is_digit || (v >= 'a' && v <= 'f') || (v >= 'A' && v <= 'F');

        EXPECT_EQ(ascii::is_ascii(ch), is_ascii) << "byte=" << v;
        EXPECT_EQ(ascii::is_cntrl(ch), is_cntrl) << "byte=" << v;
        EXPECT_EQ(ascii::is_print(ch), is_print) << "byte=" << v;
        EXPECT_EQ(ascii::is_graph(ch), is_graph) << "byte=" << v;
        EXPECT_EQ(ascii::is_blank(ch), is_blank) << "byte=" << v;
        EXPECT_EQ(ascii::is_space(ch), is_space) << "byte=" << v;
        EXPECT_EQ(ascii::is_digit(ch), is_digit) << "byte=" << v;
        EXPECT_EQ(ascii::is_lower(ch), is_lower) << "byte=" << v;
        EXPECT_EQ(ascii::is_upper(ch), is_upper) << "byte=" << v;
        EXPECT_EQ(ascii::is_alpha(ch), is_alpha) << "byte=" << v;
        EXPECT_EQ(ascii::is_alnum(ch), is_alnum) << "byte=" << v;
        EXPECT_EQ(ascii::is_xdigit(ch), is_xdigit) << "byte=" << v;
    }
}

TEST(AsciiTest, CaseConversionAndComparison) {
    for(int v = 0; v < 256; ++v) {
        const char ch = static_cast<char>(v);
        const char expected_lower =
            (v >= 'A' && v <= 'Z') ? static_cast<char>(v + ('a' - 'A')) : ch;
        const char expected_upper =
            (v >= 'a' && v <= 'z') ? static_cast<char>(v - ('a' - 'A')) : ch;
        EXPECT_EQ(ascii::to_lower(ch), expected_lower) << "byte=" << v;
        EXPECT_EQ(ascii::to_upper(ch), expected_upper) << "byte=" << v;
    }

    EXPECT_TRUE(ascii::iequals("", ""));
    EXPECT_TRUE(ascii::iequals("sstc", "SSTC"));
    EXPECT_TRUE(ascii::iequals("Fat32/File.Txt", "fat32/file.txt"));
    EXPECT_FALSE(ascii::iequals("abc", "abcd"));
    EXPECT_FALSE(ascii::iequals("abc", "abd"));

    EXPECT_EQ(ascii::icompare("", ""), 0);
    EXPECT_EQ(ascii::icompare("Alpha", "alpha"), 0);
    EXPECT_LT(ascii::icompare("alpha", "Beta"), 0);
    EXPECT_GT(ascii::icompare("Beta", "alpha"), 0);
    EXPECT_LT(ascii::icompare("ab", "abc"), 0);
    EXPECT_GT(ascii::icompare("abc", "ab"), 0);
    // Unsigned byte order: high bytes (> 0x7F) sort after ASCII.
    const char hi = static_cast<char>(0x80);
    EXPECT_GT(ascii::icompare(std::string_view{&hi, 1}, "z"), 0);
}

TEST(AsciiTest, TrimWhitespace) {
    EXPECT_EQ(ascii::trim(""), "");
    EXPECT_EQ(ascii::trim(" \t\r\n\v\f "), "");
    EXPECT_EQ(ascii::trim("abc"), "abc");
    EXPECT_EQ(ascii::trim_left("  \tabc  "), "abc  ");
    EXPECT_EQ(ascii::trim_right("  abc\r\n"), "  abc");
    EXPECT_EQ(ascii::trim(" \t a b \n "), "a b");
}

TEST(AsciiTest, DigitValueAndToDigit) {
    for(uint8_t d = 0; d < 36; ++d) {
        const char lo = ascii::to_digit(d, false);
        const char hi = ascii::to_digit(d, true);
        EXPECT_NE(lo, '\0');
        EXPECT_NE(hi, '\0');
        EXPECT_EQ(ascii::digit_value(lo, 36), d);
        EXPECT_EQ(ascii::digit_value(hi, 36), d);
        if(d < 16) {
            EXPECT_EQ(ascii::hex_value(lo), d);
            EXPECT_EQ(ascii::hex_value(hi), d);
        } else {
            EXPECT_FALSE(ascii::hex_value(lo).has_value());
            EXPECT_FALSE(ascii::hex_value(hi).has_value());
        }
    }

    EXPECT_EQ(ascii::to_digit(36, false), '\0');
    EXPECT_EQ(ascii::to_digit(255, true), '\0');
    EXPECT_FALSE(ascii::digit_value('0', 0).has_value());
    EXPECT_FALSE(ascii::digit_value('0', 1).has_value());
    EXPECT_FALSE(ascii::digit_value('0', 37).has_value());
    EXPECT_FALSE(ascii::digit_value('2', 2).has_value());
    EXPECT_FALSE(ascii::digit_value('8', 8).has_value());
    EXPECT_FALSE(ascii::digit_value('a', 10).has_value());
    EXPECT_FALSE(ascii::digit_value('/', 10).has_value());
    EXPECT_FALSE(ascii::digit_value(':', 10).has_value());
}

TEST(AsciiTest, ParseIntUnsignedAndSigned) {
    // Unsigned bounds & overflow.
    EXPECT_EQ(ascii::parse_int<uint8_t>("0"), 0);
    EXPECT_EQ(ascii::parse_int<uint8_t>("255"), 255);
    EXPECT_EQ(ascii::parse_int<uint8_t>("0000000000255"), 255);
    EXPECT_FALSE(ascii::parse_int<uint8_t>("256").has_value());
    EXPECT_FALSE(ascii::parse_int<uint8_t>("-0").has_value());
    EXPECT_FALSE(ascii::parse_int<uint8_t>("-1").has_value());
    EXPECT_FALSE(ascii::parse_int<uint8_t>("+1").has_value());

    EXPECT_EQ(ascii::parse_int<uint64_t>("0"), 0ULL);
    EXPECT_EQ(ascii::parse_int<uint64_t>("18446744073709551615"),
              std::numeric_limits<uint64_t>::max());
    EXPECT_FALSE(ascii::parse_int<uint64_t>("18446744073709551616").has_value());
    EXPECT_FALSE(ascii::parse_int<uint64_t>("999999999999999999999").has_value());

    // Signed bounds & overflow (including INT_MIN without UB).
    EXPECT_EQ(ascii::parse_int<int8_t>("0"), 0);
    EXPECT_EQ(ascii::parse_int<int8_t>("-0"), 0);
    EXPECT_EQ(ascii::parse_int<int8_t>("127"), 127);
    EXPECT_EQ(ascii::parse_int<int8_t>("-128"), -128);
    EXPECT_EQ(ascii::parse_int<int8_t>("-000000128"), -128);
    EXPECT_FALSE(ascii::parse_int<int8_t>("128").has_value());
    EXPECT_FALSE(ascii::parse_int<int8_t>("-129").has_value());

    EXPECT_EQ(ascii::parse_int<int64_t>("9223372036854775807"),
              std::numeric_limits<int64_t>::max());
    EXPECT_EQ(ascii::parse_int<int64_t>("-9223372036854775808"),
              std::numeric_limits<int64_t>::min());
    EXPECT_FALSE(ascii::parse_int<int64_t>("9223372036854775808").has_value());
    EXPECT_FALSE(ascii::parse_int<int64_t>("-9223372036854775809").has_value());

    // Non-decimal bases.
    EXPECT_EQ(ascii::parse_int<uint32_t>("101101", 2), 45U);
    EXPECT_EQ(ascii::parse_int<uint32_t>("755", 8), 0755U);
    EXPECT_EQ(ascii::parse_int<uint32_t>("deadBEEF", 16), 0xDEADBEEFU);
    EXPECT_EQ(ascii::parse_int<int32_t>("-ff", 16), -255);
    EXPECT_EQ(ascii::parse_int<uint32_t>("Zz", 36), 35U * 36U + 35U);
    EXPECT_FALSE(ascii::parse_int<uint32_t>("0x10", 16).has_value());
    EXPECT_FALSE(ascii::parse_int<uint32_t>("12 ", 10).has_value());
    EXPECT_FALSE(ascii::parse_int<uint32_t>(" 12", 10).has_value());
}

TEST(AsciiTest, ParseIntPrefixErrorsAndConsumption) {
    {
        const auto res = ascii::parse_int_prefix<uint32_t>("123abc");
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->value, 123U);
        EXPECT_EQ(res->consumed, std::size_t{3});
    }
    {
        const auto res = ascii::parse_int_prefix<int32_t>("-42,next");
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->value, -42);
        EXPECT_EQ(res->consumed, std::size_t{3});
    }
    {
        const auto res = ascii::parse_int_prefix<uint16_t>("1fG", 16);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->value, 0x1FU);
        EXPECT_EQ(res->consumed, std::size_t{2});
    }

    // Error classification.
    EXPECT_EQ(ascii::parse_int_prefix<uint32_t>("10", 1).error(), ascii::ParseError::InvalidBase);
    EXPECT_EQ(ascii::parse_int_prefix<uint32_t>("10", 37).error(), ascii::ParseError::InvalidBase);
    EXPECT_EQ(ascii::parse_int_prefix<uint32_t>("").error(), ascii::ParseError::Empty);
    EXPECT_EQ(ascii::parse_int_prefix<int32_t>("-").error(), ascii::ParseError::InvalidChar);
    EXPECT_EQ(ascii::parse_int_prefix<int32_t>("-x").error(), ascii::ParseError::InvalidChar);
    EXPECT_EQ(ascii::parse_int_prefix<int32_t>("+5").error(), ascii::ParseError::InvalidChar);
    EXPECT_EQ(ascii::parse_int_prefix<uint32_t>("-5").error(), ascii::ParseError::InvalidChar);
    EXPECT_EQ(ascii::parse_int_prefix<uint8_t>("256x").error(), ascii::ParseError::Overflow);
    EXPECT_EQ(ascii::parse_int_prefix<int8_t>("-129x").error(), ascii::ParseError::Overflow);
    EXPECT_EQ(ascii::parse_int_prefix<uint8_t>("99999d").error(), ascii::ParseError::Overflow);
}

}  // namespace
