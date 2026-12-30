// Freestanding UndefinedBehaviorSanitizer (UBSan) runtime for GCC 16 (RV64GC).
//
// Kernel code is compiled with `-fsanitize=undefined -fno-sanitize=vptr
// -fno-sanitize-recover=all`; this translation unit is compiled with
// `-fno-sanitize=undefined` so handlers never instrument themselves. Every
// handler is lock-free, heap-free, and safe before `vm::enable()`, and routes
// straight to `debug::vpanic()` (which also participates in `KTEST_EXPECT_PANIC`
// when `SEELE_TESTS == 1`).

#include <cstdint>
#include <string_view>

#include "diag/panic.h"
#include "util/format.h"

namespace {

// GCC/LLVM UBSan ABI structs (LP64).
struct source_location {
    const char* filename;
    uint32_t line;
    uint32_t column;
};

struct type_descriptor {
    uint16_t type_kind;
    uint16_t type_info;
    char type_name[1];
};

using value_handle = uintptr_t;

struct type_mismatch_data_v1 {
    source_location location;
    const type_descriptor* type;
    unsigned char log_alignment;
    unsigned char type_check_kind;
};

struct overflow_data {
    source_location location;
    const type_descriptor* type;
};

struct pointer_overflow_data {
    source_location location;
};

struct shift_out_of_bounds_data {
    source_location location;
    const type_descriptor* lhs_type;
    const type_descriptor* rhs_type;
};

struct out_of_bounds_data {
    source_location location;
    const type_descriptor* array_type;
    const type_descriptor* index_type;
};

struct invalid_value_data {
    source_location location;
    const type_descriptor* type;
};

struct unreachable_data {
    source_location location;
};

struct nonnull_arg_data {
    source_location location;
    source_location attr_location;
    int arg_index;
};

struct nonnull_return_data {
    source_location attr_location;
};

struct vla_bound_data {
    source_location location;
    const type_descriptor* type;
};

struct invalid_builtin_data {
    source_location location;
    unsigned char kind;
};

struct alignment_assumption_data {
    source_location location;
    source_location assumption_location;
    const type_descriptor* type;
};

struct float_cast_overflow_data {
    source_location location;
    const type_descriptor* from_type;
    const type_descriptor* to_type;
};

struct implicit_conversion_data {
    source_location location;
    const type_descriptor* from_type;
    const type_descriptor* to_type;
    unsigned char kind;
};

static_assert(sizeof(source_location) == 16);
static_assert(sizeof(type_mismatch_data_v1) == 32);
static_assert(sizeof(overflow_data) == 24);
static_assert(sizeof(nonnull_arg_data) == 40);
static_assert(sizeof(invalid_builtin_data) == 24);
static_assert(sizeof(float_cast_overflow_data) == 32);

[[nodiscard]] std::string_view type_check_kind_name(unsigned char kind) noexcept {
    switch(kind) {
        case 0: return "load of";
        case 1: return "store to";
        case 2: return "reference binding to";
        case 3: return "member access within";
        case 4: return "member call on";
        case 5: return "constructor call on";
        case 6: return "downcast of";
        case 7: return "downcast of";
        case 8: return "upcast of";
        case 9: return "cast to virtual base of";
        case 10: return "nonnull binding to";
        case 11: return "dynamic operation on";
        default: return "access to";
    }
}

template <typename... Args>
[[noreturn]] void report(const source_location& loc,
                         format_string<Args...> fmt,
                         Args&&... args) noexcept {
    debug::vpanic(loc.filename,
                  loc.line,
                  loc.column,
                  nullptr,
                  fmt.get(),
                  ::make_format_args(args...));
}

[[noreturn]] void handle_overflow(std::string_view kind,
                                  const overflow_data* data,
                                  value_handle lhs,
                                  value_handle rhs) noexcept {
    report(data->location,
           "ubsan: {}: type={} lhs={:#x} rhs={:#x}",
           kind,
           data->type->type_name,
           lhs,
           rhs);
}

[[noreturn]] void handle_type_mismatch(const type_mismatch_data_v1* data,
                                       value_handle pointer) noexcept {
    const char* type_name = data->type->type_name;
    const std::string_view check = type_check_kind_name(data->type_check_kind);
    const uintptr_t alignment =
        data->log_alignment < 64 ? (uintptr_t{1} << data->log_alignment) : 0;

    if(pointer == 0) {
        report(data->location, "ubsan: null pointer: {} null pointer of type {}", check, type_name);
    }
    if(alignment > 1 && (pointer & (alignment - 1)) != 0) {
        report(
            data->location,
            "ubsan: misaligned address: {} misaligned address {:#x} for type {} (requires {} byte alignment)",
            check,
            pointer,
            type_name,
            alignment);
    }
    report(data->location,
           "ubsan: insufficient object size: {} address {:#x} with insufficient space for type {}",
           check,
           pointer,
           type_name);
}

}  // namespace

extern "C" {

    [[noreturn]] void __ubsan_handle_type_mismatch_v1(type_mismatch_data_v1* data,
                                                      value_handle pointer) {
        handle_type_mismatch(data, pointer);
    }

    [[noreturn]] void __ubsan_handle_type_mismatch_v1_abort(type_mismatch_data_v1* data,
                                                            value_handle pointer) {
        handle_type_mismatch(data, pointer);
    }

    [[noreturn]] void __ubsan_handle_add_overflow(overflow_data* data,
                                                  value_handle lhs,
                                                  value_handle rhs) {
        handle_overflow("add overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_add_overflow_abort(overflow_data* data,
                                                        value_handle lhs,
                                                        value_handle rhs) {
        handle_overflow("add overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_sub_overflow(overflow_data* data,
                                                  value_handle lhs,
                                                  value_handle rhs) {
        handle_overflow("sub overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_sub_overflow_abort(overflow_data* data,
                                                        value_handle lhs,
                                                        value_handle rhs) {
        handle_overflow("sub overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_mul_overflow(overflow_data* data,
                                                  value_handle lhs,
                                                  value_handle rhs) {
        handle_overflow("mul overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_mul_overflow_abort(overflow_data* data,
                                                        value_handle lhs,
                                                        value_handle rhs) {
        handle_overflow("mul overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_negate_overflow(overflow_data* data, value_handle old_val) {
        report(data->location,
               "ubsan: negate overflow: type={} value={:#x}",
               data->type->type_name,
               old_val);
    }

    [[noreturn]] void __ubsan_handle_negate_overflow_abort(overflow_data* data,
                                                           value_handle old_val) {
        __ubsan_handle_negate_overflow(data, old_val);
    }

    [[noreturn]] void __ubsan_handle_divrem_overflow(overflow_data* data,
                                                     value_handle lhs,
                                                     value_handle rhs) {
        handle_overflow("divrem overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_divrem_overflow_abort(overflow_data* data,
                                                           value_handle lhs,
                                                           value_handle rhs) {
        handle_overflow("divrem overflow", data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_shift_out_of_bounds(shift_out_of_bounds_data* data,
                                                         value_handle lhs,
                                                         value_handle rhs) {
        report(data->location,
               "ubsan: shift out of bounds: lhs_type={} lhs={:#x} rhs_type={} rhs={:#x}",
               data->lhs_type->type_name,
               lhs,
               data->rhs_type->type_name,
               rhs);
    }

    [[noreturn]] void __ubsan_handle_shift_out_of_bounds_abort(shift_out_of_bounds_data* data,
                                                               value_handle lhs,
                                                               value_handle rhs) {
        __ubsan_handle_shift_out_of_bounds(data, lhs, rhs);
    }

    [[noreturn]] void __ubsan_handle_out_of_bounds(out_of_bounds_data* data, value_handle index) {
        report(data->location,
               "ubsan: out of bounds: array_type={} index_type={} index={:#x}",
               data->array_type->type_name,
               data->index_type->type_name,
               index);
    }

    [[noreturn]] void __ubsan_handle_out_of_bounds_abort(out_of_bounds_data* data,
                                                         value_handle index) {
        __ubsan_handle_out_of_bounds(data, index);
    }

    [[noreturn]] void __ubsan_handle_pointer_overflow(pointer_overflow_data* data,
                                                      value_handle base,
                                                      value_handle result) {
        report(data->location, "ubsan: pointer overflow: base={:#x} result={:#x}", base, result);
    }

    [[noreturn]] void __ubsan_handle_pointer_overflow_abort(pointer_overflow_data* data,
                                                            value_handle base,
                                                            value_handle result) {
        __ubsan_handle_pointer_overflow(data, base, result);
    }

    [[noreturn]] void __ubsan_handle_load_invalid_value(invalid_value_data* data,
                                                        value_handle val) {
        report(data->location,
               "ubsan: load invalid value: type={} value={:#x}",
               data->type->type_name,
               val);
    }

    [[noreturn]] void __ubsan_handle_load_invalid_value_abort(invalid_value_data* data,
                                                              value_handle val) {
        __ubsan_handle_load_invalid_value(data, val);
    }

    [[noreturn]] void __ubsan_handle_builtin_unreachable(unreachable_data* data) {
        report(data->location, "ubsan: builtin unreachable");
    }

    [[noreturn]] void __ubsan_handle_missing_return(unreachable_data* data) {
        report(data->location, "ubsan: missing return");
    }

    [[noreturn]] void __ubsan_handle_nonnull_arg(nonnull_arg_data* data) {
        report(data->location, "ubsan: nonnull arg: arg_index={}", data->arg_index);
    }

    [[noreturn]] void __ubsan_handle_nonnull_arg_abort(nonnull_arg_data* data) {
        __ubsan_handle_nonnull_arg(data);
    }

    [[noreturn]] void __ubsan_handle_nonnull_return_v1(nonnull_return_data* /*data*/,
                                                       source_location* loc) {
        report(*loc, "ubsan: nonnull return");
    }

    [[noreturn]] void __ubsan_handle_nonnull_return_v1_abort(nonnull_return_data* /*data*/,
                                                             source_location* loc) {
        report(*loc, "ubsan: nonnull return");
    }

    [[noreturn]] void __ubsan_handle_vla_bound_not_positive(vla_bound_data* data,
                                                            value_handle bound) {
        report(data->location,
               "ubsan: vla bound not positive: type={} bound={:#x}",
               data->type->type_name,
               bound);
    }

    [[noreturn]] void __ubsan_handle_vla_bound_not_positive_abort(vla_bound_data* data,
                                                                  value_handle bound) {
        __ubsan_handle_vla_bound_not_positive(data, bound);
    }

    [[noreturn]] void __ubsan_handle_invalid_builtin(invalid_builtin_data* data) {
        report(data->location,
               "ubsan: invalid builtin: kind={}",
               static_cast<unsigned>(data->kind));
    }

    [[noreturn]] void __ubsan_handle_invalid_builtin_abort(invalid_builtin_data* data) {
        __ubsan_handle_invalid_builtin(data);
    }

    [[noreturn]] void __ubsan_handle_alignment_assumption(alignment_assumption_data* data,
                                                          value_handle pointer,
                                                          value_handle alignment,
                                                          value_handle offset) {
        report(data->location,
               "ubsan: alignment assumption: type={} ptr={:#x} align={} offset={:#x}",
               data->type->type_name,
               pointer,
               alignment,
               offset);
    }

    [[noreturn]] void __ubsan_handle_alignment_assumption_abort(alignment_assumption_data* data,
                                                                value_handle pointer,
                                                                value_handle alignment,
                                                                value_handle offset) {
        __ubsan_handle_alignment_assumption(data, pointer, alignment, offset);
    }

    [[noreturn]] void __ubsan_handle_float_cast_overflow(float_cast_overflow_data* data,
                                                         value_handle from) {
        report(data->location,
               "ubsan: float cast overflow: from_type={} to_type={} from={:#x}",
               data->from_type->type_name,
               data->to_type->type_name,
               from);
    }

    [[noreturn]] void __ubsan_handle_float_cast_overflow_abort(float_cast_overflow_data* data,
                                                               value_handle from) {
        __ubsan_handle_float_cast_overflow(data, from);
    }

    [[noreturn]] void __ubsan_handle_implicit_conversion(implicit_conversion_data* data,
                                                         value_handle src,
                                                         value_handle dst) {
        report(data->location,
               "ubsan: implicit conversion: from_type={} to_type={} src={:#x} dst={:#x} kind={}",
               data->from_type->type_name,
               data->to_type->type_name,
               src,
               dst,
               static_cast<unsigned>(data->kind));
    }

    [[noreturn]] void __ubsan_handle_implicit_conversion_abort(implicit_conversion_data* data,
                                                               value_handle src,
                                                               value_handle dst) {
        __ubsan_handle_implicit_conversion(data, src, dst);
    }

}  // extern "C"
