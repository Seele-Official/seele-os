#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "diag/console.h"
#include "mm/addr.h"
#include "util/format.h"
#include "util/static_str.h"
#include <gtest/gtest.h>

namespace format_test_types {

struct Point {
    int x = 0;
    int y = 0;
};

struct TaggedLabel {
    std::string_view name{};
};

}  // namespace format_test_types

template <>
struct formatter<format_test_types::Point> {
    bool compact = false;
    bool hex = false;

    constexpr bool parse(std::string_view spec) noexcept {
        if(spec.empty()) {
            compact = false;
            hex = false;
            return true;
        }
        if(spec == "compact") {
            compact = true;
            hex = false;
            return true;
        }
        if(spec == "x") {
            compact = false;
            hex = true;
            return true;
        }
        return false;
    }

    constexpr void format(const format_test_types::Point& p, FormatSink& out) const noexcept {
        if(compact) {
            format_to(out, "{},{}", p.x, p.y);
        } else if(hex) {
            format_to(out, "({:#x}, {:#x})", p.x, p.y);
        } else {
            format_to(out, "({}, {})", p.x, p.y);
        }
    }
};

// Inherits from a built-in formatter specialization; must still dispatch
// through `format_handle` instead of being misclassified as built-in.
template <>
struct formatter<format_test_types::TaggedLabel> : formatter<std::string_view> {
    constexpr void format(const format_test_types::TaggedLabel& label,
                          FormatSink& out) const noexcept {
        out.write("[");
        formatter<std::string_view>::format(label.name, out);
        out.write("]");
    }
};

namespace {

class StringSink final : public FormatSink {
public:
    void write(std::string_view text) noexcept override {
        output.append(text.data(), text.size());
    }

    std::string output;
};

TEST(FormatTest, PlaceholderGrammar) {
    using format_detail::ArgKind;
    using format_detail::format_spec;
    using format_detail::parse_placeholder;
    using format_detail::spec_base;
    using format_detail::spec_prefix;
    using format_detail::spec_uppercase;
    using format_detail::spec_valid_for;

    const auto plain = parse_placeholder("");
    ASSERT_TRUE(plain.has_value());
    EXPECT_FALSE(plain->specified);
    EXPECT_EQ(spec_base(*plain), 10u);

    const auto hex = parse_placeholder(":#018x");
    ASSERT_TRUE(hex.has_value());
    EXPECT_TRUE(hex->specified);
    EXPECT_TRUE(hex->alternate);
    EXPECT_TRUE(hex->zero_pad);
    EXPECT_EQ(hex->width, uint8_t{18});
    EXPECT_EQ(spec_base(*hex), 16u);
    EXPECT_FALSE(spec_uppercase(*hex));
    EXPECT_EQ(std::string_view{spec_prefix(*hex)}, "0x");

    const auto upper_bin = parse_placeholder(":#255B");
    ASSERT_TRUE(upper_bin.has_value());
    EXPECT_TRUE(spec_uppercase(*upper_bin));
    EXPECT_EQ(spec_base(*upper_bin), 2u);
    EXPECT_EQ(std::string_view{spec_prefix(*upper_bin)}, "0B");

    const auto octal = parse_placeholder(":#o");
    ASSERT_TRUE(octal.has_value());
    EXPECT_EQ(spec_base(*octal), 8u);
    EXPECT_EQ(std::string_view{spec_prefix(*octal)}, "0");

    const auto ptr = parse_placeholder(":018p");
    ASSERT_TRUE(ptr.has_value());
    EXPECT_EQ(ptr->type, format_spec::Type::Pointer);
    EXPECT_TRUE(ptr->zero_pad);
    EXPECT_EQ(ptr->width, uint8_t{18});
    EXPECT_EQ(std::string_view{spec_prefix(*ptr)}, "0x");

    const auto upper_ptr = parse_placeholder(":P");
    ASSERT_TRUE(upper_ptr.has_value());
    EXPECT_TRUE(spec_uppercase(*upper_ptr));
    EXPECT_EQ(std::string_view{spec_prefix(*upper_ptr)}, "0X");

    const auto aligned = parse_placeholder(":*^12s");
    ASSERT_TRUE(aligned.has_value());
    EXPECT_EQ(aligned->fill, '*');
    EXPECT_EQ(aligned->align, format_spec::Align::Center);
    EXPECT_EQ(aligned->width, uint8_t{12});
    EXPECT_EQ(aligned->type, format_spec::Type::String);

    const auto signed_hex = parse_placeholder(":+#08x");
    ASSERT_TRUE(signed_hex.has_value());
    EXPECT_EQ(signed_hex->sign, format_spec::Sign::Plus);
    EXPECT_TRUE(signed_hex->alternate);
    EXPECT_TRUE(signed_hex->zero_pad);

    // Type-dependent spec compatibility checks.
    EXPECT_TRUE(spec_valid_for(ArgKind::String, *aligned));
    EXPECT_FALSE(spec_valid_for(ArgKind::String, *hex));
    EXPECT_FALSE(spec_valid_for(ArgKind::Bool, *parse_placeholder(":08")));
    EXPECT_FALSE(spec_valid_for(ArgKind::String, *parse_placeholder(":+")));
    EXPECT_TRUE(spec_valid_for(ArgKind::Char, *parse_placeholder(":c")));
    EXPECT_TRUE(spec_valid_for(ArgKind::Char, *hex));
    EXPECT_FALSE(spec_valid_for(ArgKind::Char, *parse_placeholder(":08")));
    EXPECT_TRUE(spec_valid_for(ArgKind::Integer, *signed_hex));
    EXPECT_FALSE(spec_valid_for(ArgKind::Integer, *ptr));
    EXPECT_TRUE(spec_valid_for(ArgKind::Pointer, *ptr));
    EXPECT_TRUE(spec_valid_for(ArgKind::Pointer, *parse_placeholder(":018")));
    EXPECT_FALSE(spec_valid_for(ArgKind::Pointer, *parse_placeholder(":+")));

    // Public formattable concept coverage.
    struct Unformattable {};

    static_assert(formattable<int>);
    static_assert(formattable<uint8_t>);
    static_assert(formattable<char>);
    static_assert(formattable<bool>);
    static_assert(formattable<const char*>);
    static_assert(formattable<std::string_view>);
    static_assert(formattable<void*>);
    static_assert(formattable<const void*>);
    static_assert(formattable<std::nullptr_t>);
    static_assert(!formattable<int*>);
    static_assert(!formattable<Unformattable>);

    // Rejected placeholder bodies.
    EXPECT_FALSE(parse_placeholder(":").has_value());
    EXPECT_FALSE(parse_placeholder("08x").has_value());
    EXPECT_FALSE(parse_placeholder(":#").has_value());
    EXPECT_FALSE(parse_placeholder(":#d").has_value());
    EXPECT_FALSE(parse_placeholder(":#p").has_value());
    EXPECT_FALSE(parse_placeholder(":+s").has_value());
    EXPECT_FALSE(parse_placeholder(":+p").has_value());
    EXPECT_FALSE(parse_placeholder(":08s").has_value());
    EXPECT_FALSE(parse_placeholder(":08c").has_value());
    EXPECT_FALSE(parse_placeholder(":{<5").has_value());
    EXPECT_FALSE(parse_placeholder(":256x").has_value());
    EXPECT_FALSE(parse_placeholder(":00x").has_value());
    EXPECT_FALSE(parse_placeholder(":00001x").has_value());
    EXPECT_FALSE(parse_placeholder(":1234x").has_value());
    EXPECT_FALSE(parse_placeholder(":x8").has_value());
    EXPECT_FALSE(parse_placeholder(":q").has_value());
}

template <StaticString Value>
struct StaticStringTag {
    static constexpr StaticString value = Value;
};

TEST(FormatTest, StaticStringAndBasename) {
    // Structural view backed by canonicalized static NUL-terminated storage.
    constexpr StaticString empty{};
    static_assert(empty.empty());
    static_assert(empty.size() == 0);
    static_assert(empty.data()[0] == '\0');
    static_assert(empty == "");
    static_assert("" == empty);
    static_assert(empty == StaticString{""});

    constexpr StaticString csr{"sstatus"};
    static_assert(csr.size() == 7);
    static_assert(!csr.empty());
    static_assert(csr.view() == "sstatus");
    static_assert(csr.c_str() == csr.data());
    static_assert(csr.data()[csr.size()] == '\0');
    static_assert(csr[0] == 's' && csr[6] == 's');
    static_assert(csr == StaticString{"sstatus"});
    static_assert(csr != StaticString{"mstatus"});
    static_assert(csr == std::string_view{"sstatus"});
    static_assert(std::string_view{"sstatus"} == csr);
    static_assert(csr == "sstatus");
    static_assert("sstatus" == csr);
    static_assert(csr != "mstatus");

    // NTTP usage and pointer canonicalization via std::define_static_string.
    constexpr auto joined = StaticString{"csrr "} + StaticString{"%0, "} + "sstatus";
    static_assert(joined == "csrr %0, sstatus");
    static_assert(joined.data()[joined.size()] == '\0');
    EXPECT_EQ(joined.view(), "csrr %0, sstatus");

    constexpr auto prefixed = "csrr " + StaticString{"%0, sstatus"};
    static_assert(prefixed == joined);
    static_assert(std::is_same_v<StaticStringTag<StaticString{"sstatus"}>,
                                 StaticStringTag<StaticString{"ssta"} + "tus">>);

    // format_staticstr reuses util/format.h grammar, validation, and engine.
    constexpr auto built =
        format_staticstr("csrrs %0, {}, {}", StaticString{"sstatus"}, StaticString{"a0"});
    static_assert(built == "csrrs %0, sstatus, a0");
    static_assert(built.data()[built.size()] == '\0');
    EXPECT_EQ(std::string_view{built}, "csrrs %0, sstatus, a0");

    constexpr auto plain = format_staticstr("nop");
    static_assert(plain == "nop");
    EXPECT_EQ(std::string_view{plain}, "nop");

    constexpr auto with_empty = format_staticstr("a{}b", StaticString{""});
    static_assert(with_empty == "ab");
    EXPECT_EQ(std::string_view{with_empty}, "ab");

    constexpr auto formatted = format_staticstr("{{{}|{}|{}|{:#06x}|{:*>6}|{}|{}|{:p}}}",
                                                std::string_view{"ok"},
                                                -7,
                                                42u,
                                                0x1fu,
                                                "hi",
                                                true,
                                                'Z',
                                                nullptr);
    static_assert(formatted == "{ok|-7|42|0x001f|****hi|true|Z|0x0}");
    EXPECT_EQ(formatted.view(), "{ok|-7|42|0x001f|****hi|true|Z|0x0}");

    constexpr auto fmt_empty = format_staticstr("");
    static_assert(fmt_empty.empty());
    static_assert(fmt_empty.data()[0] == '\0');

    EXPECT_EQ(console::file_basename("src/kernel/mm/vm.cc"), "vm.cc");
    EXPECT_EQ(console::file_basename("vm.cc"), "vm.cc");
    EXPECT_EQ(console::file_basename("dir/"), "");
}

TEST(FormatTest, ConsoleLogLevelFilter) {
    using console::Level;

    static_assert(console::MIN_LOG_LEVEL == console::LOG_LEVEL_DEBUG);
    static_assert(console::level_enabled(Level::Debug));
    static_assert(console::level_enabled(Level::Err));

    // DEBUG threshold enables every severity.
    static_assert(console::level_enabled(Level::Debug, console::LOG_LEVEL_DEBUG));
    static_assert(console::level_enabled(Level::Info, console::LOG_LEVEL_DEBUG));
    static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_DEBUG));
    static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_DEBUG));

    // INFO threshold drops Debug only.
    static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_INFO));
    static_assert(console::level_enabled(Level::Info, console::LOG_LEVEL_INFO));
    static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_INFO));
    static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_INFO));

    // WARN threshold keeps Warn and Err.
    static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_WARN));
    static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_WARN));
    static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_WARN));
    static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_WARN));

    // ERROR threshold keeps Err only.
    static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_ERR));
    static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_ERR));
    static_assert(!console::level_enabled(Level::Warn, console::LOG_LEVEL_ERR));
    static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_ERR));

    // OFF disables every log level.
    static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_OFF));
    static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_OFF));
    static_assert(!console::level_enabled(Level::Warn, console::LOG_LEVEL_OFF));
    static_assert(!console::level_enabled(Level::Err, console::LOG_LEVEL_OFF));

    EXPECT_TRUE(console::level_enabled(Level::Info, console::LOG_LEVEL_INFO));
    EXPECT_FALSE(console::level_enabled(Level::Debug, console::LOG_LEVEL_INFO));
    EXPECT_FALSE(console::level_enabled(Level::Err, console::LOG_LEVEL_OFF));
}

TEST(FormatTest, FormatToSink) {
    StringSink sink;
    const size_t n1 = format_to(sink,
                                "str={} bool={}/{} dec={} neg={} hex={:#06x} HEX={:#X} bin={:#08b}",
                                std::string_view{"ok"},
                                true,
                                false,
                                0,
                                -42,
                                0x1fu,
                                0xabu,
                                0b101u);
    EXPECT_EQ(n1, sink.output.size());
    EXPECT_EQ(sink.output, "str=ok bool=true/false dec=0 neg=-42 hex=0x001f HEX=0XAB bin=0b000101");

    // Signed 64-bit minimum, unsigned 64-bit maximum, padding, and multi-chunk
    // repeat (> PAD_CHUNK).
    sink.output.clear();
    const size_t n2 = format_to(sink,
                                "{}|{}|{:6d}|{:06d}|{:06x}|{:080x}",
                                std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<uint64_t>::max(),
                                7,
                                -42,
                                -0x1f,
                                0x1u);
    EXPECT_EQ(n2, sink.output.size());
    EXPECT_EQ(sink.output,
              "-9223372036854775808|18446744073709551615|     7|-00042|-0001f|" +
                  std::string(79, '0') + "1");

    // Sign and alternate form together match std::format.
    sink.output.clear();
    EXPECT_EQ(format_to(sink, "{:#07x}|{:+d}|{: d}|{:+#08x}", -0x1f, 42, 42, 0x1f), size_t{24});
    EXPECT_EQ(sink.output, "-0x001f|+42| 42|+0x0001f");
}

TEST(FormatTest, CommonFormatExtensions) {
    StringSink sink;

    // Brace escaping: "{{" -> '{', "}}" -> '}', "{{{}}}" -> "{val}".
    EXPECT_EQ(format_to(sink, "{{key={{{}}}}} -> {}", 7, "ok"), size_t{15});
    EXPECT_EQ(sink.output, "{key={7}} -> ok");

    // Char formatting vs uint8_t/int8_t integer formatting.
    sink.output.clear();
    const uint8_t u8 = 65;
    const int8_t i8 = -5;
    EXPECT_EQ(format_to(sink, "{}|{:c}|{:#04x}|{}|{}", 'A', 'Z', 'A', u8, i8), size_t{14});
    EXPECT_EQ(sink.output, "A|Z|0x41|65|-5");

    // Pointers: void*, const void*, nullptr_t, {:p}, {:P}, {:018p}.
    sink.output.clear();
    void* raw_ptr = reinterpret_cast<void*>(uintptr_t{0x8020'0000});
    const void* const_ptr = reinterpret_cast<const void*>(uintptr_t{0x1a2b});
    const size_t ptr_n = format_to(sink,
                                   "{}|{:p}|{:P}|{:018p}|{:>8p}",
                                   nullptr,
                                   raw_ptr,
                                   const_ptr,
                                   raw_ptr,
                                   const_ptr);
    EXPECT_EQ(ptr_n, sink.output.size());
    EXPECT_EQ(sink.output, "0x0|0x80200000|0X1A2B|0x0000000080200000|  0x1a2b");

    // Octal including alternate form on zero and non-zero.
    sink.output.clear();
    EXPECT_EQ(format_to(sink, "{:o}|{:#o}|{:#o}", 0, 0, 10), size_t{7});
    EXPECT_EQ(sink.output, "0|0|012");

    // Fill and alignment for strings, bools, chars, and integers (including
    // explicit alignment overriding '0' zero-padding).
    sink.output.clear();
    const size_t align_n =
        format_to(sink,
                  "{:6}|{:>6}|{:^6}|{:-^7s}|{:*>5d}|{:<5d}|{:^5}|{:>6}|{:<06x}|{:*>06x}",
                  "hi",
                  "hi",
                  "hi",
                  "ok",
                  42,
                  42,
                  'X',
                  true,
                  0x1fu,
                  0x1fu);
    EXPECT_EQ(align_n, sink.output.size());
    EXPECT_EQ(sink.output, "hi    |    hi|  hi  |--ok---|***42|42   |  X  |  true|1f    |****1f");
}

TEST(FormatTest, VFormatToRuntimeEdgeCases) {
    StringSink sink;
    EXPECT_EQ(vformat_to(sink, "", format_args{}), size_t{0});
    EXPECT_EQ(sink.output, "");

    // Lone right brace, unclosed left brace, nested left brace before a valid
    // placeholder, and invalid placeholder body with no arguments.
    EXPECT_EQ(vformat_to(sink, "abc } def {g", format_args{}), size_t{12});
    EXPECT_EQ(sink.output, "abc } def {g");
    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "abc {def }g", format_args{}), size_t{11});
    EXPECT_EQ(sink.output, "abc {def }g");
    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "a {b {}", make_format_args(7)), size_t{6});
    EXPECT_EQ(sink.output, "a {b 7");

    // Escaped braces in runtime strings.
    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "{{{}}}", make_format_args("x")), size_t{3});
    EXPECT_EQ(sink.output, "{x}");

    // Malformed placeholder bodies are preserved literally when an arg exists.
    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "a {:z} b {foo} c {}", make_format_args(1, 2, 3)), size_t{18});
    EXPECT_EQ(sink.output, "a {:z} b {foo} c 3");

    // Missing arguments emit nothing for trailing placeholders; extra arguments
    // are ignored.
    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "[{}][{}][{}]", make_format_args("only")), size_t{10});
    EXPECT_EQ(sink.output, "[only][][]");

    sink.output.clear();
    EXPECT_EQ(vformat_to(sink, "{}", make_format_args(10, 20)), size_t{2});
    EXPECT_EQ(sink.output, "10");
}

TEST(FormatTest, FormatToSpanBuffer) {
    // Larger buffer: exact written count, trailing sentinel bytes untouched.
    std::array<char, 32> buf{};
    buf.fill('\x7f');
    const size_t n = format_to(buf, "hart {} @ {:#x}", 3, 0x8020'0000ull);
    ASSERT_EQ(n, size_t{19});
    EXPECT_EQ(std::string_view(buf.data(), n), "hart 3 @ 0x80200000");
    EXPECT_EQ(buf[n], '\x7f');

    // Exact fit.
    char exact[5]{};
    const size_t exact_n = format_to(exact, "hello");
    EXPECT_EQ(exact_n, size_t{5});
    EXPECT_EQ(std::string_view(exact, exact_n), "hello");

    // Truncation clamps to span size without overflowing.
    char small[8]{};
    const size_t small_n = format_to(small, "hello world {}", 12345);
    EXPECT_EQ(small_n, size_t{8});
    EXPECT_EQ(std::string_view(small, small_n), "hello wo");

    // Empty span and runtime vformat_to(span, ...) overload.
    EXPECT_EQ(format_to(std::span<char>{}, "dropped {}", 42), size_t{0});
    char runtime_buf[6]{};
    const size_t runtime_n =
        vformat_to(std::span<char>{runtime_buf}, "v={}", make_format_args(999999));
    EXPECT_EQ(runtime_n, size_t{6});
    EXPECT_EQ(std::string_view(runtime_buf, runtime_n), "v=9999");
}

TEST(FormatTest, CustomFormatterAndRecursion) {
    using format_test_types::Point;
    using format_test_types::TaggedLabel;

    struct Unformattable {};

    static_assert(formattable<Point>);
    static_assert(formattable<TaggedLabel>);
    static_assert(!formattable<Unformattable>);
    static_assert(!format_detail::uses_builtin_formatter<Point>);
    static_assert(!format_detail::uses_builtin_formatter<TaggedLabel>);

    const Point p{3, 16};
    const TaggedLabel tag{"tag"};

    StringSink sink;
    const size_t n = format_to(sink, "{}|{:compact}|{:x}|{:*^7s}", p, p, p, tag);
    EXPECT_EQ(n, sink.output.size());
    EXPECT_EQ(sink.output, "(3, 16)|3,16|(0x3, 0x10)|[**tag**]");

    // Truncation into bounded span buffer with custom formatter.
    char small[5]{};
    const size_t small_n = format_to(small, "{}", p);
    EXPECT_EQ(small_n, size_t{5});
    EXPECT_EQ(std::string_view(small, small_n), "(3, 1");

    // Runtime vformat_to preserves raw placeholder when custom parse() rejects spec.
    sink.output.clear();
    const size_t rt_n = vformat_to(sink, "a {:bad} b {:compact}", make_format_args(p, p));
    EXPECT_EQ(rt_n, sink.output.size());
    EXPECT_EQ(sink.output, "a {:bad} b 3,16");

    // Compile-time consteval formatting via format_staticstr.
    constexpr auto built = format_staticstr("{}|{:compact}|{:x}|{}",
                                            Point{1, 10},
                                            Point{2, 3},
                                            Point{0xa, 0xb},
                                            TaggedLabel{"ok"});
    static_assert(built == "(1, 10)|2,3|(0xa, 0xb)|[ok]");
    EXPECT_EQ(built.view(), "(1, 10)|2,3|(0xa, 0xb)|[ok]");
}

TEST(FormatTest, AddressFormatters) {
    static_assert(formattable<Paddr>);
    static_assert(formattable<Vaddr>);

    const Paddr pa = paddr(0x8020'0000ull);
    const Vaddr va = vaddr(0xffff'ffc0'0000'1000ull);

    StringSink sink;
    const size_t n = format_to(sink, "{}|{:#x}|{:018X}|{:d}|{}", pa, pa, pa, paddr(42), va);
    EXPECT_EQ(n, sink.output.size());
    EXPECT_EQ(sink.output,
              "0x0000000080200000|0x80200000|000000000080200000|42|0xffffffc000001000");

    constexpr auto built = format_staticstr("pa={} va={:#x}", paddr(0x1000), vaddr(0x2000));
    static_assert(built == "pa=0x0000000000001000 va=0x2000");
    EXPECT_EQ(built.view(), "pa=0x0000000000001000 va=0x2000");
}

}  // namespace
