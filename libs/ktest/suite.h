#pragma once

// Kernel-independent KTest v2 suite reflection and descriptor generation.
//
// Reflects a user-defined `Suite` struct via C++26 `<meta>`, validates all
// KTest annotations at compile time, and builds static `test_case` /
// `suite_desc` descriptors without runtime allocation or global constructors.
//
// Fixture lifecycle:
//   - Static methods (`[[= ktest::test]]` or `[[= ktest::smp]]`): invoked
//     directly with `fixture_host == nullptr` and `fixture == nullptr`.
//   - Non-static methods (`[[= ktest::test]]` or `[[= ktest::smp]]`):
//     `fixture_host` uses inversion of control so hart 0 constructs
//     `Suite inst{}` on its stack (capped at `MAX_FIXTURE_BYTES`), runs
//     optional `set_up()`, arms an RAII `tear_down()` guard, and invokes
//     `run_body(&inst, ctx)`. The runner decides inside `run_body` whether
//     `set_up()` aborted or skipped before invoking `run(&inst)` (on hart 0
//     for single-hart cases, or across all harts for SMP cases), then
//     `tear_down()` and `~Suite()` run automatically with zero heap
//     allocation.

#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ktest/annotations.h"
#include "util/enum.h"

namespace ktest {

// Maximum allowed size (in bytes) of a non-static suite fixture constructed on
// hart 0's kernel stack.
inline constexpr size_t MAX_FIXTURE_BYTES = 2048;

enum class[[= enum_format{}]] CaseKind : uint8_t {
    Single = 0,
    Smp = 1,
};

// Runtime-agnostic descriptor for one reflected test case.
// Aligned to 16 bytes with size a multiple of 16 so contiguous arrays placed in
// custom linker sections never accumulate hidden inter-object padding.
struct alignas(16) test_case {
    const char* suite = nullptr;
    const char* name = nullptr;
    void (*run)(void* fixture) = nullptr;
    void (*fixture_host)(void (*run_body)(void* fixture, void* ctx), void* ctx) = nullptr;
    const char* disabled_reason = nullptr;
    const char* tags[MAX_TAGS]{};
    uint32_t timeout_ms = 0;
    LeakKind allow_leak = LeakKind::None;
    uint16_t min_harts = 1;
    uint8_t tag_count = 0;
    CaseKind kind = CaseKind::Single;
};

static_assert(alignof(test_case) == 16);
static_assert(sizeof(test_case) % 16 == 0);
static_assert(std::is_standard_layout_v<test_case>);
static_assert(std::is_trivially_copyable_v<test_case>);

// Descriptor for one reflected test suite pointing at its static `test_case`
// array. Aligned to 16 bytes for safe linker-section iteration.
struct alignas(16) suite_desc {
    const char* name = nullptr;
    const test_case* cases = nullptr;
    size_t count = 0;
};

static_assert(alignof(suite_desc) == 16);
static_assert(sizeof(suite_desc) % 16 == 0);
static_assert(std::is_standard_layout_v<suite_desc>);
static_assert(std::is_trivially_copyable_v<suite_desc>);

namespace suite_detail {

template <typename Suite>
concept has_set_up = requires(Suite& s) { s.set_up(); };

template <typename Suite>
concept has_tear_down = requires(Suite& s) { s.tear_down(); };

template <typename Suite>
class TearDownGuard {
public:
    explicit TearDownGuard(Suite& inst) noexcept : m_inst(inst) {}

    ~TearDownGuard() {
        if constexpr(has_tear_down<Suite>) {
            m_inst.tear_down();
        }
    }

    TearDownGuard(const TearDownGuard&) = delete;
    TearDownGuard& operator= (const TearDownGuard&) = delete;

private:
    Suite& m_inst;
};

template <std::meta::info Fn>
void run_static(void*) {
    [:Fn:]();
}

template <typename Suite>
void run_fixture_host(void (*run_body)(void* fixture, void* ctx), void* ctx) {
    Suite inst{};
    if constexpr(has_set_up<Suite>) {
        inst.set_up();
    }
    TearDownGuard<Suite> guard{inst};
    run_body(&inst, ctx);
}

template <typename Suite, std::meta::info Fn>
void run_member(void* fixture) {
    auto* inst = static_cast<Suite*>(fixture);
    inst->[:Fn:]();
}

// Compare two NUL-terminated static strings without comparing pointers against
// `nullptr` (avoids GCC 16 consteval restrictions on `define_static_string`).
consteval bool cstr_equal(const char* lhs, const char* rhs) noexcept {
    while(*lhs != '\0' && *rhs != '\0') {
        if(*lhs != *rhs) {
            return false;
        }
        ++lhs;
        ++rhs;
    }
    return *lhs == *rhs;
}

template <typename Suite>
consteval const char* suite_name_cstr() noexcept {
    constexpr auto anns =
        std::define_static_array(std::meta::annotations_of_with_type(^^Suite, ^^suite));
    static_assert(anns.size() <= 1, "ktest: at most one ktest::suite annotation allowed per suite");
    if constexpr(anns.size() == 1) {
        constexpr suite s = std::meta::extract<suite>(anns[0]);
        return std::define_static_string(s.view());
    } else {
        return std::define_static_string(std::meta::identifier_of(^^Suite));
    }
}

template <typename Suite>
consteval std::vector<std::meta::info> collect_test_fns() {
    std::vector<std::meta::info> fns;
    for(std::meta::info m: std::meta::members_of(^^Suite, std::meta::access_context::current())) {
        if(!std::meta::is_function(m) || std::meta::is_special_member_function(m)) {
            continue;
        }
        const auto test_anns = std::meta::annotations_of_with_type(m, ^^test_tag);
        const auto smp_anns = std::meta::annotations_of_with_type(m, ^^smp_tag);
        if(!test_anns.empty() || !smp_anns.empty()) {
            fns.push_back(m);
        }
    }
    return fns;
}

template <typename Suite>
inline constexpr auto SUITE_FNS = std::define_static_array(collect_test_fns<Suite>());

template <typename Suite, std::meta::info Fn>
consteval test_case make_test_case() noexcept {
    constexpr auto test_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^test_tag));
    constexpr auto smp_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^smp_tag));

    constexpr bool is_test = !test_anns.empty();
    constexpr bool is_smp = !smp_anns.empty();

    static_assert(test_anns.size() <= 1, "ktest: duplicate ktest::test annotation");
    static_assert(smp_anns.size() <= 1, "ktest: duplicate ktest::smp annotation");
    static_assert(!(is_test && is_smp),
                  "ktest: a test method cannot have both ktest::test and ktest::smp");
    static_assert(std::meta::is_void_type(std::meta::return_type_of(Fn)),
                  "ktest: test method must return void");
    static_assert(std::meta::parameters_of(Fn).empty(),
                  "ktest: test method must take no parameters");

    constexpr auto name_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^name));
    static_assert(name_anns.size() <= 1, "ktest: at most one ktest::name annotation allowed");

    constexpr auto min_harts_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^min_harts));
    static_assert(min_harts_anns.size() <= 1,
                  "ktest: at most one ktest::min_harts annotation allowed");

    constexpr auto timeout_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^timeout_ms));
    static_assert(timeout_anns.size() <= 1,
                  "ktest: at most one ktest::timeout_ms annotation allowed");

    constexpr auto leak_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^allow_leak));
    static_assert(leak_anns.size() <= 1, "ktest: at most one ktest::allow_leak annotation allowed");

    constexpr auto disabled_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^disabled));
    static_assert(disabled_anns.size() <= 1,
                  "ktest: at most one ktest::disabled annotation allowed");

    constexpr auto tag_anns =
        std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^tag));
    static_assert(tag_anns.size() <= MAX_TAGS,
                  "ktest: number of ktest::tag annotations exceeds MAX_TAGS");

    test_case tc{};
    tc.suite = suite_name_cstr<Suite>();

    if constexpr(name_anns.size() == 1) {
        constexpr name n = std::meta::extract<name>(name_anns[0]);
        tc.name = std::define_static_string(n.view());
    } else {
        tc.name = std::define_static_string(std::meta::identifier_of(Fn));
    }

    tc.kind = is_smp ? CaseKind::Smp : CaseKind::Single;

    if constexpr(std::meta::is_static_member(Fn)) {
        static_assert(
            !(has_set_up<Suite> || has_tear_down<Suite>),
            "ktest: static test method skips set_up()/tear_down(); make it non-static or move it to a stateless suite");
        tc.run = &run_static<Fn>;
        tc.fixture_host = nullptr;
    } else {
        static_assert(std::is_default_constructible_v<Suite>,
                      "ktest: suite with non-static test methods must be default-constructible");
        static_assert(
            sizeof(Suite) <= MAX_FIXTURE_BYTES,
            "ktest: suite fixture exceeds MAX_FIXTURE_BYTES (allocated on hart 0 kernel stack); move large buffers to .bss or split suite");
        tc.run = &run_member<Suite, Fn>;
        tc.fixture_host = &run_fixture_host<Suite>;
    }

    if constexpr(min_harts_anns.size() == 1) {
        static_assert(is_smp, "ktest::min_harts is only valid on ktest::smp tests");
        constexpr min_harts mh = std::meta::extract<min_harts>(min_harts_anns[0]);
        static_assert(mh.count >= 1, "ktest::min_harts count must be >= 1");
        tc.min_harts = mh.count;
    } else {
        tc.min_harts = 1;
    }

    if constexpr(timeout_anns.size() == 1) {
        tc.timeout_ms = std::meta::extract<timeout_ms>(timeout_anns[0]).value;
    }

    if constexpr(leak_anns.size() == 1) {
        tc.allow_leak = std::meta::extract<allow_leak>(leak_anns[0]).mask;
    }

    if constexpr(disabled_anns.size() == 1) {
        constexpr disabled d = std::meta::extract<disabled>(disabled_anns[0]);
        tc.disabled_reason = std::define_static_string(d.view());
    }

    tc.tag_count = static_cast<uint8_t>(tag_anns.size());
    for(size_t i = 0; i < tag_anns.size(); ++i) {
        const tag t = std::meta::extract<tag>(tag_anns[i]);
        tc.tags[i] = std::define_static_string(t.view());
    }

    return tc;
}

template <typename Suite, size_t... Is>
consteval std::array<test_case, sizeof...(Is)>
    build_suite_cases(std::index_sequence<Is...>) noexcept {
    return std::array<test_case, sizeof...(Is)>{
        make_test_case<Suite, SUITE_FNS<Suite>[Is]>()...,
    };
}

template <size_t N>
consteval bool has_unique_case_names(const std::array<test_case, N>& cases) noexcept {
    for(size_t i = 0; i < N; ++i) {
        for(size_t j = i + 1; j < N; ++j) {
            if(cstr_equal(cases[i].name, cases[j].name)) {
                return false;
            }
        }
    }
    return true;
}

struct suite_validation {
    bool has_orphaned_annotation = false;
    bool has_invalid_set_up = false;
    bool has_invalid_tear_down = false;
    bool has_misspelled_hook = false;
};

template <typename Suite>
consteval suite_validation validate_suite_members() {
    suite_validation res{};
    for(std::meta::info m: std::meta::members_of(^^Suite, std::meta::access_context::current())) {
        if(!std::meta::is_function(m) || std::meta::is_special_member_function(m)) {
            continue;
        }

        const bool is_case = !std::meta::annotations_of_with_type(m, ^^test_tag).empty() ||
                             !std::meta::annotations_of_with_type(m, ^^smp_tag).empty();

        if(!is_case) {
            const bool has_case_modifier =
                !std::meta::annotations_of_with_type(m, ^^name).empty() ||
                !std::meta::annotations_of_with_type(m, ^^min_harts).empty() ||
                !std::meta::annotations_of_with_type(m, ^^timeout_ms).empty() ||
                !std::meta::annotations_of_with_type(m, ^^allow_leak).empty() ||
                !std::meta::annotations_of_with_type(m, ^^disabled).empty() ||
                !std::meta::annotations_of_with_type(m, ^^tag).empty();
            if(has_case_modifier) {
                res.has_orphaned_annotation = true;
            }
        }

        if(std::meta::has_identifier(m)) {
            const std::string_view id = std::meta::identifier_of(m);
            if(id == "set_up") {
                if constexpr(!has_set_up<Suite>) {
                    res.has_invalid_set_up = true;
                }
            } else if(id == "tear_down") {
                if constexpr(!has_tear_down<Suite>) {
                    res.has_invalid_tear_down = true;
                }
            } else if(!is_case &&
                      (id == "setup" || id == "SetUp" || id == "teardown" || id == "TearDown")) {
                res.has_misspelled_hook = true;
            }
        }
    }
    return res;
}

template <typename Suite>
consteval auto make_suite_cases() noexcept {
    constexpr suite_validation validation = validate_suite_members<Suite>();
    static_assert(
        !validation.has_orphaned_annotation,
        "ktest: member function has ktest modifier annotation(s) without ktest::test or ktest::smp");
    static_assert(!validation.has_invalid_set_up,
                  "ktest: set_up() must be callable with no arguments (void set_up())");
    static_assert(!validation.has_invalid_tear_down,
                  "ktest: tear_down() must be callable with no arguments (void tear_down())");
    static_assert(
        !validation.has_misspelled_hook,
        "ktest: misspelled lifecycle hook (setup/SetUp/teardown/TearDown); use set_up() / tear_down()");

    static_assert(!SUITE_FNS<Suite>.empty(), "ktest: suite must contain at least one test case");
    constexpr auto cases =
        build_suite_cases<Suite>(std::make_index_sequence<SUITE_FNS<Suite>.size()>{});
    static_assert(has_unique_case_names(cases), "ktest: duplicate test case name within suite");
    return cases;
}

}  // namespace suite_detail

// Reflected static array of `test_case` descriptors for `Suite`.
template <typename Suite>
inline constexpr auto SUITE_CASES = suite_detail::make_suite_cases<Suite>();

// Reflected metadata bundle for a KTest suite type.
template <typename Suite>
struct SuiteMeta {
    static constexpr const char* NAME = suite_detail::suite_name_cstr<Suite>();
    static constexpr size_t COUNT = SUITE_CASES<Suite>.size();
    static constexpr const std::array<test_case, COUNT>& CASES = SUITE_CASES<Suite>;
};

// Build a `suite_desc` referencing `SUITE_CASES<Suite>` for registration in a
// linker section or host test harness.
template <typename Suite>
[[nodiscard]] consteval suite_desc make_suite_desc() noexcept {
    return suite_desc{
        .name = SuiteMeta<Suite>::NAME,
        .cases = SUITE_CASES<Suite>.data(),
        .count = SuiteMeta<Suite>::COUNT,
    };
}

}  // namespace ktest
