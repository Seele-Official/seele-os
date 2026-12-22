#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

#include "util/format.h"

namespace format_detail {

// The longest digit string a uint64_t can produce: 64 binary digits. Width
// padding is emitted separately, so the stack buffer never has to hold it.
constexpr size_t MAX_DIGITS = 64;

// Small stack chunk used when emitting repeated padding characters.
constexpr size_t PAD_CHUNK = 32;

// Wraps a FormatSink to count every byte emitted during one vformat_to() call.
// Inherits FormatSink so custom formatters calling format_to(out, ...) recurse
// into the same byte counter.
class CountingSink final : public FormatSink {
public:
    constexpr explicit CountingSink(FormatSink& sink) noexcept : m_sink(sink) {}

    constexpr void write(std::string_view text) noexcept override {
        if(text.empty()) {
            return;
        }
        m_sink.write(text);
        m_count += text.size();
    }

    [[nodiscard]] constexpr size_t count() const noexcept {
        return m_count;
    }

private:
    FormatSink& m_sink;
    size_t m_count = 0;
};

// Bounded buffer sink for vformat_to(std::span<char>, ...). Copies at most
// `m_out.size()` bytes without NUL termination and drops any overflow.
class BufferSink final : public FormatSink {
public:
    constexpr explicit BufferSink(std::span<char> out) noexcept : m_out(out) {}

    constexpr void write(std::string_view text) noexcept override {
        const size_t remaining = m_out.size() - m_written;
        const size_t to_copy = text.size() < remaining ? text.size() : remaining;
        for(size_t i = 0; i < to_copy; ++i) {
            m_out[m_written + i] = text[i];
        }
        m_written += to_copy;
    }

    [[nodiscard]] constexpr size_t written() const noexcept {
        return m_written;
    }

private:
    std::span<char> m_out;
    size_t m_written = 0;
};

inline constexpr void write_repeat(FormatSink& out, char fill, size_t count) noexcept {
    if(count == 0) {
        return;
    }
    char block[PAD_CHUNK]{};
    const size_t block_size = count < PAD_CHUNK ? count : PAD_CHUNK;
    for(size_t i = 0; i < block_size; ++i) {
        block[i] = fill;
    }
    while(count != 0) {
        const size_t step = count < PAD_CHUNK ? count : PAD_CHUNK;
        out.write(std::string_view{block, step});
        count -= step;
    }
}

// Emit a formatted payload of `content_size` bytes with `spec`'s alignment,
// fill, and width, falling back to `default_align` when `spec.align` is None.
template <typename EmitFn>
constexpr void write_aligned(FormatSink& out,
                             const format_spec& spec,
                             format_spec::Align default_align,
                             size_t content_size,
                             EmitFn&& emit_content) noexcept {
    const size_t padding = spec.width > content_size ? spec.width - content_size : 0;
    if(padding == 0) {
        emit_content();
        return;
    }

    const format_spec::Align align =
        spec.align == format_spec::Align::None ? default_align : spec.align;
    switch(align) {
        case format_spec::Align::Left:
        case format_spec::Align::None:
            emit_content();
            write_repeat(out, spec.fill, padding);
            break;
        case format_spec::Align::Right:
            write_repeat(out, spec.fill, padding);
            emit_content();
            break;
        case format_spec::Align::Center: {
            const size_t left_pad = padding / 2;
            write_repeat(out, spec.fill, left_pad);
            emit_content();
            write_repeat(out, spec.fill, padding - left_pad);
            break;
        }
    }
}

inline constexpr void
    write_text(std::string_view text, const format_spec& spec, FormatSink& out) noexcept {
    write_aligned(out, spec, format_spec::Align::Left, text.size(), [&] { out.write(text); });
}

// Write `magnitude` with the base, sign, prefix, alignment and padding the spec
// asks for. Width counts both sign and base prefix, matching std::format:
// "{:#06x}" on 0x1f writes "0x001f" (6 columns).
inline constexpr void write_integer(uint64_t magnitude,
                                    bool negative,
                                    const format_spec& spec,
                                    bool is_pointer,
                                    FormatSink& out) noexcept {
    constexpr char LOWER_DIGITS[] = "0123456789abcdef";
    constexpr char UPPER_DIGITS[] = "0123456789ABCDEF";
    const char* digits = spec_uppercase(spec) ? UPPER_DIGITS : LOWER_DIGITS;
    const unsigned base = spec_base(spec);
    const uint64_t original_magnitude = magnitude;

    char text[MAX_DIGITS]{};
    size_t pos = MAX_DIGITS;
    do {
        text[--pos] = digits[magnitude % base];
        magnitude /= base;
    } while(magnitude != 0);
    const std::string_view digit_view{text + pos, MAX_DIGITS - pos};

    std::string_view sign_str{};
    if(!is_pointer) {
        if(negative) {
            sign_str = "-";
        } else if(spec.sign == format_spec::Sign::Plus) {
            sign_str = "+";
        } else if(spec.sign == format_spec::Sign::Space) {
            sign_str = " ";
        }
    }

    std::string_view alt_str{};
    if(is_pointer) {
        alt_str = spec_prefix(spec);
    } else if(spec.alternate) {
        if(spec.type != format_spec::Type::Octal || original_magnitude != 0) {
            alt_str = spec_prefix(spec);
        }
    }

    const size_t used = sign_str.size() + alt_str.size() + digit_view.size();
    const auto emit_number = [&] {
        out.write(sign_str);
        out.write(alt_str);
        out.write(digit_view);
    };

    if(spec.align != format_spec::Align::None || !spec.zero_pad) {
        // Explicit alignment overrides '0' zero-padding; with neither, integers
        // right-align with spaces, matching std::format.
        write_aligned(out, spec, format_spec::Align::Right, used, emit_number);
        return;
    }

    const size_t padding = spec.width > used ? spec.width - used : 0;
    out.write(sign_str);
    out.write(alt_str);
    write_repeat(out, '0', padding);
    out.write(digit_view);
}

inline constexpr void
    write_signed(int64_t value, const format_spec& spec, FormatSink& out) noexcept {
    // Negating INT64_MIN overflows, so compute magnitude via unsigned two's complement.
    const uint64_t magnitude =
        value < 0 ? ~static_cast<uint64_t>(value) + 1 : static_cast<uint64_t>(value);
    write_integer(magnitude, value < 0, spec, false, out);
}

inline constexpr void
    write_pointer(const void* value, const format_spec& spec, FormatSink& out) noexcept {
    format_spec ptr_spec = spec;
    if(ptr_spec.type != format_spec::Type::UpperPointer) {
        ptr_spec.type = format_spec::Type::Pointer;
    }
    if consteval {
        if(value == nullptr) {
            write_integer(0, false, ptr_spec, true, out);
        } else {
            error_non_null_pointer_in_consteval();
        }
    } else {
        write_integer(reinterpret_cast<uintptr_t>(value), false, ptr_spec, true, out);
    }
}

// Format one built-in captured argument according to the parsed placeholder
// spec. Returns `false` when the spec is incompatible with the held runtime
// argument kind.
inline constexpr bool
    write_builtin_arg(const format_arg& arg, const format_spec& spec, FormatSink& out) noexcept {
    return std::visit(
        [&spec, &out](const auto& value) -> bool {
            using value_type = std::remove_cvref_t<decltype(value)>;
            if constexpr(std::is_same_v<value_type, std::string_view>) {
                if(!spec_valid_for(ArgKind::String, spec)) {
                    return false;
                }
                write_text(value, spec, out);
                return true;
            } else if constexpr(std::is_same_v<value_type, bool>) {
                if(!spec_valid_for(ArgKind::Bool, spec)) {
                    return false;
                }
                write_text(value ? "true" : "false", spec, out);
                return true;
            } else if constexpr(std::is_same_v<value_type, char>) {
                if(!spec_valid_for(ArgKind::Char, spec)) {
                    return false;
                }
                if(is_integer_type(spec.type)) {
                    if constexpr(std::is_signed_v<char>) {
                        write_signed(static_cast<int64_t>(value), spec, out);
                    } else {
                        write_integer(static_cast<uint64_t>(value), false, spec, false, out);
                    }
                } else {
                    write_text(std::string_view{&value, 1}, spec, out);
                }
                return true;
            } else if constexpr(std::is_same_v<value_type, const void*>) {
                if(!spec_valid_for(ArgKind::Pointer, spec)) {
                    return false;
                }
                write_pointer(value, spec, out);
                return true;
            } else if constexpr(std::is_same_v<value_type, int64_t>) {
                if(!spec_valid_for(ArgKind::Integer, spec)) {
                    return false;
                }
                write_signed(value, spec, out);
                return true;
            } else if constexpr(std::is_same_v<value_type, uint64_t>) {
                if(!spec_valid_for(ArgKind::Integer, spec)) {
                    return false;
                }
                write_integer(value, false, spec, false, out);
                return true;
            } else {
                return false;
            }
        },
        arg);
}

}  // namespace format_detail

inline constexpr size_t
    vformat_to(FormatSink& sink, std::string_view fmt, format_args args) noexcept {
    format_detail::CountingSink out{sink};

    struct RenderHandler {
        format_detail::CountingSink& out;
        format_args args;
        size_t next = 0;

        constexpr void on_text(std::string_view text) noexcept {
            out.write(text);
        }

        constexpr void on_unmatched_left() noexcept {
            out.putc('{');
        }

        constexpr void on_unmatched_right() noexcept {
            out.putc('}');
        }

        constexpr void on_placeholder(std::string_view raw, std::string_view body) noexcept {
            std::string_view spec_text{};
            if(!body.empty()) {
                if(body.front() != ':' || body.size() == 1) {
                    // Keep text rejected by the grammar so a malformed runtime
                    // format string stays readable even when no arguments remain.
                    out.write(raw);
                    ++next;
                    return;
                }
                spec_text = body;
                spec_text.remove_prefix(1);
            }

            if(next < args.size()) {
                const format_arg& arg = args[next];
                if(const auto* handle = std::get_if<format_detail::format_handle>(&arg)) {
                    if(!handle->format(handle->obj, spec_text, out)) {
                        out.write(raw);
                    }
                } else {
                    const std::optional<format_detail::format_spec> spec =
                        format_detail::parse_placeholder(body);
                    if(!spec.has_value() || !format_detail::write_builtin_arg(arg, *spec, out)) {
                        out.write(raw);
                    }
                }
            }
            ++next;
        }
    };

    RenderHandler handler{out, args};
    format_detail::scan_format(fmt, handler);
    return out.count();
}

inline constexpr size_t
    vformat_to(std::span<char> out, std::string_view fmt, format_args args) noexcept {
    format_detail::BufferSink sink{out};
    (void)vformat_to(sink, fmt, args);
    return sink.written();
}
