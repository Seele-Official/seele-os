#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ktest/annotations.h"
#include "ktest/filter.h"
#include "ktest/suite.h"
#include "ktest/value_format.h"
#include "uapi/err_name.h"
#include "util/enum.h"
#include "util/format.h"
#include "util/result.h"
#include <gtest/gtest.h>

namespace ktest_core_test_types {

class NonCopyableFormattable {
public:
    explicit NonCopyableFormattable(int v) noexcept : m_val(v) {}

    NonCopyableFormattable(const NonCopyableFormattable&) = delete;
    NonCopyableFormattable& operator= (const NonCopyableFormattable&) = delete;
    NonCopyableFormattable(NonCopyableFormattable&&) = delete;
    NonCopyableFormattable& operator= (NonCopyableFormattable&&) = delete;

    [[nodiscard]] int val() const noexcept {
        return m_val;
    }

private:
    int m_val;
};

}  // namespace ktest_core_test_types

template <>
struct formatter<ktest_core_test_types::NonCopyableFormattable> {
    constexpr bool parse(std::string_view spec) noexcept {
        return spec.empty();
    }

    constexpr void format(const ktest_core_test_types::NonCopyableFormattable& value,
                          FormatSink& out) const noexcept {
        (void)format_to(out, "NonCopyable({})", value.val());
    }
};

namespace {

class StringSink final : public FormatSink {
public:
    void write(std::string_view text) noexcept override {
        m_output.append(text.data(), text.size());
    }

    [[nodiscard]] const std::string& str() const noexcept {
        return m_output;
    }

    void clear() noexcept {
        m_output.clear();
    }

private:
    std::string m_output;
};

template <typename T>
std::string format_to_str(const T& value) {
    StringSink sink;
    ktest::format_value(value, sink);
    return sink.str();
}

// -----------------------------------------------------------------------------
// uapi::err_name tests
// -----------------------------------------------------------------------------

static_assert(uapi::err_name(uapi::err::PERM) == std::string_view{"PERM"});
static_assert(uapi::err_name(uapi::err::NOMEM) == std::string_view{"NOMEM"});
static_assert(uapi::err_name(uapi::err::NOTSUP) == std::string_view{"NOTSUP"});
static_assert(uapi::err_name(1) == std::nullopt);
static_assert(uapi::err_name(-9999) == std::nullopt);

TEST(KTestCoreTest, UapiErrName) {
    EXPECT_EQ(uapi::err_name(uapi::err::PERM), "PERM");
    EXPECT_EQ(uapi::err_name(uapi::err::NOENT), "NOENT");
    EXPECT_EQ(uapi::err_name(uapi::err::INVAL), "INVAL");
    EXPECT_EQ(uapi::err_name(uapi::err::NOSYS), "NOSYS");
    EXPECT_EQ(uapi::err_name(uapi::err::NAMETOOLONG), "NAMETOOLONG");
    EXPECT_EQ(uapi::err_name(uapi::err::NOTSUP), "NOTSUP");
    EXPECT_EQ(uapi::err_name(0), std::nullopt);
    EXPECT_EQ(uapi::err_name(42), std::nullopt);
    EXPECT_EQ(uapi::err_name(-12345), std::nullopt);
}

// -----------------------------------------------------------------------------
// Annotations & Suite reflection tests
// -----------------------------------------------------------------------------

static_assert(BitmaskEnum<ktest::LeakKind>);
static_assert(formattable<ktest::LeakKind>);
static_assert(has_flag(ktest::LeakKind::All, ktest::LeakKind::Pages));
static_assert(has_flag(ktest::LeakKind::Pages | ktest::LeakKind::Heap, ktest::LeakKind::Heap));
static_assert(!has_flag(ktest::LeakKind::Pages, ktest::LeakKind::Threads));
static_assert(ktest::MAX_FIXTURE_BYTES == 2048);

int g_static_runs = 0;
int g_static_smp_runs = 0;

struct NonDefaultConstructibleStaticSuite {
    NonDefaultConstructibleStaticSuite() = delete;

    static void ignored_helper() {
        g_static_runs += 1000;
    }

    template <typename T>
    static void ignored_template_helper(T) {}

    [[= ktest::test]] static void basic_static() {
        ++g_static_runs;
    }

    [[
        = ktest::smp,
        = ktest::min_harts{2},
        = ktest::timeout_ms{5000},
        = ktest::tag{"sync"},
        = ktest::tag{"stress"},
        = ktest::allow_leak{ktest::LeakKind::Pages | ktest::LeakKind::Heap}
    ]] static void smp_static() {
        ++g_static_smp_runs;
    }

    [[
        = ktest::test,
        = ktest::name{"renamed_disabled"},
        = ktest::disabled{"flaky on hw"},
        = ktest::allow_leak{}
    ]] static void orig_disabled() {}

    [[ = ktest::test, = ktest::disabled{} ]] static void default_disabled() {}
};

constexpr ktest::suite_desc STATIC_DESC =
    ktest::make_suite_desc<NonDefaultConstructibleStaticSuite>();
static_assert(STATIC_DESC.count == 4);
static_assert(std::string_view{STATIC_DESC.name} == "NonDefaultConstructibleStaticSuite");

std::vector<std::string> g_lifecycle_log;

struct[[= ktest::suite{"fixture_suite"}]] FixtureSuite {
    int counter = 0;
    int shared_sum = 0;

    FixtureSuite() {
        g_lifecycle_log.emplace_back("ctor");
    }

    ~FixtureSuite() {
        g_lifecycle_log.emplace_back("dtor");
    }

    void set_up() {
        counter = 10;
        g_lifecycle_log.emplace_back("set_up");
    }

    void tear_down() {
        g_lifecycle_log.emplace_back("tear_down:" + std::to_string(counter));
    }

    void helper_ignored() {
        counter = 999;
    }

    [[
        = ktest::test,
        = ktest::name{"early_return_case"},
        = ktest::tag{"unit"},
        = ktest::tag{"fast"},
        = ktest::tag{"fixture"},
        = ktest::tag{"max4"}
    ]] void test_early_return() {
        counter += 5;
        g_lifecycle_log.emplace_back("body_early:" + std::to_string(counter));
        if(counter == 15) {
            return;
        }
        g_lifecycle_log.emplace_back("unreachable");
    }

    [[= ktest::test]] void test_const_method() const {
        g_lifecycle_log.emplace_back("const_body:" + std::to_string(counter));
    }

    [[ = ktest::smp, = ktest::min_harts{4}, = ktest::tag{"smp_fixture"} ]] void test_shared_smp() {
        shared_sum += 1;
        counter += 1;
        g_lifecycle_log.emplace_back("smp_body:" + std::to_string(shared_sum));
    }
};

constexpr ktest::suite_desc FIXTURE_DESC = ktest::make_suite_desc<FixtureSuite>();
static_assert(FIXTURE_DESC.count == 3);
static_assert(std::string_view{FIXTURE_DESC.name} == "fixture_suite");

int g_plain_fixture_runs = 0;

struct PlainFixtureNoHooks {
    int value = 7;

    void operator() () const {}

    [[= ktest::test]] void check() {
        g_plain_fixture_runs += value;
    }
};

constexpr ktest::suite_desc PLAIN_FIXTURE_DESC = ktest::make_suite_desc<PlainFixtureNoHooks>();
static_assert(PLAIN_FIXTURE_DESC.count == 1);

bool g_setup_aborted = false;

struct SetUpAbortSuite {
    SetUpAbortSuite() {
        g_lifecycle_log.emplace_back("ctor");
    }

    ~SetUpAbortSuite() {
        g_lifecycle_log.emplace_back("dtor");
    }

    void set_up() {
        g_lifecycle_log.emplace_back("set_up_abort");
        g_setup_aborted = true;
    }

    void tear_down() {
        g_lifecycle_log.emplace_back("tear_down");
    }

    [[= ktest::test]] void body_must_not_run() {
        g_lifecycle_log.emplace_back("body_should_not_run");
    }
};

constexpr ktest::suite_desc SETUP_ABORT_DESC = ktest::make_suite_desc<SetUpAbortSuite>();
static_assert(SETUP_ABORT_DESC.count == 1);

struct ValidatedOrphanedAnnotationSuite {
    [[= ktest::tag{"orphan"}]] void not_a_test() {}

    [[= ktest::test]] void real_test() {}
};

struct ValidatedBadSetUpSuite {
    void set_up(int) {}

    [[= ktest::test]] void real_test() {}
};

struct ValidatedBadTearDownSuite {
    void tear_down(int) {}

    [[= ktest::test]] void real_test() {}
};

struct ValidatedMisspelledHookSuite {
    void SetUp() {}

    [[= ktest::test]] void real_test() {}
};

struct ValidatedSetupAsTestSuite {
    [[= ktest::test]] void setup() {}
};

static_assert(ktest::suite_detail::validate_suite_members<ValidatedOrphanedAnnotationSuite>()
                  .has_orphaned_annotation);
static_assert(
    ktest::suite_detail::validate_suite_members<ValidatedBadSetUpSuite>().has_invalid_set_up);
static_assert(
    ktest::suite_detail::validate_suite_members<ValidatedBadTearDownSuite>().has_invalid_tear_down);
static_assert(ktest::suite_detail::validate_suite_members<ValidatedMisspelledHookSuite>()
                  .has_misspelled_hook);
static_assert(
    !ktest::suite_detail::validate_suite_members<ValidatedSetupAsTestSuite>().has_misspelled_hook);

TEST(KTestCoreTest, StaticSuiteReflectionAndExecution) {
    EXPECT_STREQ(STATIC_DESC.name, "NonDefaultConstructibleStaticSuite");
    ASSERT_EQ(STATIC_DESC.count, size_t{4});

    const ktest::test_case& c0 = STATIC_DESC.cases[0];
    EXPECT_STREQ(c0.suite, "NonDefaultConstructibleStaticSuite");
    EXPECT_STREQ(c0.name, "basic_static");
    EXPECT_EQ(c0.kind, ktest::CaseKind::Single);
    EXPECT_EQ(c0.fixture_host, nullptr);
    EXPECT_EQ(c0.disabled_reason, nullptr);
    EXPECT_EQ(c0.timeout_ms, 0u);
    EXPECT_EQ(c0.allow_leak, ktest::LeakKind::None);
    EXPECT_EQ(c0.min_harts, 1u);
    EXPECT_EQ(c0.tag_count, 0u);

    const ktest::test_case& c1 = STATIC_DESC.cases[1];
    EXPECT_STREQ(c1.name, "smp_static");
    EXPECT_EQ(c1.kind, ktest::CaseKind::Smp);
    EXPECT_EQ(c1.fixture_host, nullptr);
    EXPECT_EQ(c1.min_harts, 2u);
    EXPECT_EQ(c1.timeout_ms, 5000u);
    EXPECT_EQ(c1.allow_leak, ktest::LeakKind::Pages | ktest::LeakKind::Heap);
    ASSERT_EQ(c1.tag_count, 2u);
    EXPECT_STREQ(c1.tags[0], "sync");
    EXPECT_STREQ(c1.tags[1], "stress");
    EXPECT_EQ(c1.tags[2], nullptr);

    const ktest::test_case& c2 = STATIC_DESC.cases[2];
    EXPECT_STREQ(c2.name, "renamed_disabled");
    ASSERT_NE(c2.disabled_reason, nullptr);
    EXPECT_STREQ(c2.disabled_reason, "flaky on hw");
    EXPECT_EQ(c2.allow_leak, ktest::LeakKind::All);

    const ktest::test_case& c3 = STATIC_DESC.cases[3];
    EXPECT_STREQ(c3.name, "default_disabled");
    ASSERT_NE(c3.disabled_reason, nullptr);
    EXPECT_STREQ(c3.disabled_reason, "disabled");

    g_static_runs = 0;
    g_static_smp_runs = 0;
    c0.run(nullptr);
    c1.run(nullptr);
    c1.run(nullptr);
    EXPECT_EQ(g_static_runs, 1);
    EXPECT_EQ(g_static_smp_runs, 2);
}

TEST(KTestCoreTest, FixtureLifecycleAndEarlyReturn) {
    ASSERT_EQ(FIXTURE_DESC.count, size_t{3});

    struct SingleDispatchCtx {
        const ktest::test_case* tc;
    };

    const auto dispatch_single = [](void* fixture, void* raw_ctx) {
        ASSERT_NE(fixture, nullptr);
        auto* ctx = static_cast<SingleDispatchCtx*>(raw_ctx);
        ctx->tc->run(fixture);
    };

    const ktest::test_case& c0 = FIXTURE_DESC.cases[0];
    EXPECT_STREQ(c0.suite, "fixture_suite");
    EXPECT_STREQ(c0.name, "early_return_case");
    EXPECT_EQ(c0.kind, ktest::CaseKind::Single);
    ASSERT_NE(c0.fixture_host, nullptr);
    ASSERT_NE(c0.run, nullptr);
    ASSERT_EQ(c0.tag_count, ktest::MAX_TAGS);
    EXPECT_STREQ(c0.tags[0], "unit");
    EXPECT_STREQ(c0.tags[1], "fast");
    EXPECT_STREQ(c0.tags[2], "fixture");
    EXPECT_STREQ(c0.tags[3], "max4");

    g_lifecycle_log.clear();
    SingleDispatchCtx ctx0{.tc = &c0};
    c0.fixture_host(dispatch_single, &ctx0);
    ASSERT_EQ(g_lifecycle_log.size(), size_t{5});
    EXPECT_EQ(g_lifecycle_log[0], "ctor");
    EXPECT_EQ(g_lifecycle_log[1], "set_up");
    EXPECT_EQ(g_lifecycle_log[2], "body_early:15");
    EXPECT_EQ(g_lifecycle_log[3], "tear_down:15");
    EXPECT_EQ(g_lifecycle_log[4], "dtor");

    const ktest::test_case& c1 = FIXTURE_DESC.cases[1];
    EXPECT_STREQ(c1.name, "test_const_method");
    ASSERT_NE(c1.fixture_host, nullptr);
    ASSERT_NE(c1.run, nullptr);
    g_lifecycle_log.clear();
    SingleDispatchCtx ctx1{.tc = &c1};
    c1.fixture_host(dispatch_single, &ctx1);
    ASSERT_EQ(g_lifecycle_log.size(), size_t{5});
    EXPECT_EQ(g_lifecycle_log[0], "ctor");
    EXPECT_EQ(g_lifecycle_log[1], "set_up");
    EXPECT_EQ(g_lifecycle_log[2], "const_body:10");
    EXPECT_EQ(g_lifecycle_log[3], "tear_down:10");
    EXPECT_EQ(g_lifecycle_log[4], "dtor");

    const ktest::test_case& plain = PLAIN_FIXTURE_DESC.cases[0];
    ASSERT_NE(plain.fixture_host, nullptr);
    ASSERT_NE(plain.run, nullptr);
    g_plain_fixture_runs = 0;
    SingleDispatchCtx ctx_plain{.tc = &plain};
    plain.fixture_host(dispatch_single, &ctx_plain);
    EXPECT_EQ(g_plain_fixture_runs, 7);
}

TEST(KTestCoreTest, FixtureSetUpAbortSkipsBodyAndRunsTearDown) {
    const ktest::test_case& tc = SETUP_ABORT_DESC.cases[0];
    EXPECT_EQ(tc.kind, ktest::CaseKind::Single);
    ASSERT_NE(tc.fixture_host, nullptr);
    ASSERT_NE(tc.run, nullptr);

    struct AbortDispatchCtx {
        const ktest::test_case* tc;
        bool* aborted;
    };

    const auto dispatch = [](void* fixture, void* raw_ctx) {
        ASSERT_NE(fixture, nullptr);
        auto* ctx = static_cast<AbortDispatchCtx*>(raw_ctx);
        if(*ctx->aborted) {
            return;
        }
        ctx->tc->run(fixture);
    };

    g_lifecycle_log.clear();
    g_setup_aborted = false;
    AbortDispatchCtx ctx{.tc = &tc, .aborted = &g_setup_aborted};
    tc.fixture_host(dispatch, &ctx);

    EXPECT_TRUE(g_setup_aborted);
    ASSERT_EQ(g_lifecycle_log.size(), size_t{4});
    EXPECT_EQ(g_lifecycle_log[0], "ctor");
    EXPECT_EQ(g_lifecycle_log[1], "set_up_abort");
    EXPECT_EQ(g_lifecycle_log[2], "tear_down");
    EXPECT_EQ(g_lifecycle_log[3], "dtor");
}

TEST(KTestCoreTest, SmpSharedFixtureHostInversionOfControl) {
    const ktest::test_case& smp_case = FIXTURE_DESC.cases[2];
    EXPECT_STREQ(smp_case.name, "test_shared_smp");
    EXPECT_EQ(smp_case.kind, ktest::CaseKind::Smp);
    EXPECT_EQ(smp_case.min_harts, 4u);
    ASSERT_NE(smp_case.fixture_host, nullptr);
    ASSERT_NE(smp_case.run, nullptr);

    struct DispatchCtx {
        const ktest::test_case* tc;
        int harts;
    };

    const auto dispatch = [](void* fixture, void* raw_ctx) {
        ASSERT_NE(fixture, nullptr);
        auto* ctx = static_cast<DispatchCtx*>(raw_ctx);
        for(int h = 0; h < ctx->harts; ++h) {
            ctx->tc->run(fixture);
        }
    };

    g_lifecycle_log.clear();
    DispatchCtx ctx{.tc = &smp_case, .harts = 3};
    smp_case.fixture_host(dispatch, &ctx);

    ASSERT_EQ(g_lifecycle_log.size(), size_t{7});
    EXPECT_EQ(g_lifecycle_log[0], "ctor");
    EXPECT_EQ(g_lifecycle_log[1], "set_up");
    EXPECT_EQ(g_lifecycle_log[2], "smp_body:1");
    EXPECT_EQ(g_lifecycle_log[3], "smp_body:2");
    EXPECT_EQ(g_lifecycle_log[4], "smp_body:3");
    EXPECT_EQ(g_lifecycle_log[5], "tear_down:13");
    EXPECT_EQ(g_lifecycle_log[6], "dtor");
}

// -----------------------------------------------------------------------------
// Value formatting, bytes diff, and mixed-int comparison tests
// -----------------------------------------------------------------------------

enum class UnannotatedColor : int16_t {
    Red = -1,
    Green[[= enum_label{"emerald"}]] = 4,
};

struct Point {
    int x;
    int y;
};

struct Line {
    Point start;
    Point end;
};

template <typename A, typename B>
struct PairBox {
    A first;
    B second;
};

struct ManyFields {
    int f0;
    int f1;
    int f2;
    int f3;
    int f4;
    int f5;
    int f6;
    int f7;
    int f8;
    int f9;
};

struct Depth4 {
    int leaf;
};

struct Depth3 {
    Depth4 d4;
};

struct Depth2 {
    Depth3 d3;
};

struct Depth1 {
    Depth2 d2;
};

struct Depth0 {
    Depth1 d1;
};

class PrivateClass {
public:
    explicit PrivateClass(int v) : m_v(v) {}

private:
    int m_v;
};

struct PolymorphicBase {
    int x = 1;

    virtual ~PolymorphicBase() = default;
};

union RawUnion {
    int i;
    uint32_t u;
};

struct EmptyStruct {};

void dummy_fn() {}

TEST(KTestCoreTest, FormatValuePrimitivesAndPointers) {
    EXPECT_EQ(format_to_str(nullptr), "nullptr");
    EXPECT_EQ(format_to_str(42), "42");
    EXPECT_EQ(format_to_str(-7), "-7");
    EXPECT_EQ(format_to_str(true), "true");
    EXPECT_EQ(format_to_str('A'), "A");
    EXPECT_EQ(format_to_str(std::string_view{"hello"}), "hello");
    EXPECT_EQ(format_to_str("literal"), "literal");

    const char* null_cstr = nullptr;
    const char* valid_cstr = "cstr_val";
    const char* empty_cstr = "";
    char mutable_buf[] = "mut";
    char* mut_cstr = mutable_buf;
    char* null_mut_cstr = nullptr;
    EXPECT_EQ(format_to_str(null_cstr), "nullptr");
    EXPECT_EQ(format_to_str(valid_cstr),
              format_to_str(static_cast<const void*>(valid_cstr)) + " (\"cstr_val\")");
    EXPECT_EQ(format_to_str(empty_cstr),
              format_to_str(static_cast<const void*>(empty_cstr)) + " (\"\")");
    EXPECT_EQ(format_to_str(mut_cstr),
              format_to_str(static_cast<const void*>(mut_cstr)) + " (\"mut\")");
    EXPECT_EQ(format_to_str(null_mut_cstr), "nullptr");

    // Distinct pointers with equal text still format differently via their
    // address prefix.
    char dup_a[] = "same_text";
    char dup_b[] = "same_text";
    const char* ptr_a = dup_a;
    const char* ptr_b = dup_b;
    EXPECT_NE(format_to_str(ptr_a), format_to_str(ptr_b));
    EXPECT_EQ(format_to_str(ptr_a),
              format_to_str(static_cast<const void*>(ptr_a)) + " (\"same_text\")");
    EXPECT_EQ(format_to_str(ptr_b),
              format_to_str(static_cast<const void*>(ptr_b)) + " (\"same_text\")");

    // Control characters, quotes, backslashes, and non-ASCII bytes are escaped.
    const char escaped_arr[] = {
        'a',
        '\n',
        '\r',
        '\t',
        '"',
        '\\',
        '\x01',
        '\x7f',
        static_cast<char>(0xff),
        'z',
        '\0',
    };
    const char* escaped_ptr = escaped_arr;
    EXPECT_EQ(format_to_str(escaped_ptr),
              format_to_str(static_cast<const void*>(escaped_ptr)) +
                  " (\"a\\n\\r\\t\\\"\\\\\\x01\\x7f\\xffz\")");

    // Preview scans up to MAX_CSTR_PREVIEW (64) bytes and marks longer strings
    // as truncated.
    static_assert(ktest::MAX_CSTR_PREVIEW == 64);
    const std::string exact_64(ktest::MAX_CSTR_PREVIEW, 'x');
    const char* exact_64_ptr = exact_64.c_str();
    EXPECT_EQ(format_to_str(exact_64_ptr),
              format_to_str(static_cast<const void*>(exact_64_ptr)) + " (\"" + exact_64 + "\")");

    const std::string over_64 = std::string(ktest::MAX_CSTR_PREVIEW, 'y') + "extra";
    const char* over_64_ptr = over_64.c_str();
    EXPECT_EQ(format_to_str(over_64_ptr),
              format_to_str(static_cast<const void*>(over_64_ptr)) + " (\"" +
                  std::string(ktest::MAX_CSTR_PREVIEW, 'y') + "\"...)");

    EXPECT_EQ(format_to_str(std::byte{0x00}), "0x00");
    EXPECT_EQ(format_to_str(std::byte{0x41}), "0x41");
    EXPECT_EQ(format_to_str(std::byte{0xff}), "0xff");

    int x = 123;
    int* ptr = &x;
    int* null_ptr = nullptr;
    void* null_void = nullptr;
    void* non_null_void = &x;
    EXPECT_EQ(format_to_str(null_ptr), "nullptr");
    EXPECT_EQ(format_to_str(null_void), "nullptr");
    EXPECT_TRUE(format_to_str(ptr).starts_with("0x"));
    EXPECT_EQ(format_to_str(ptr), format_to_str(non_null_void));

    void (*null_fn)() = nullptr;
    void (*valid_fn)() = &dummy_fn;
    EXPECT_EQ(format_to_str(null_fn), "nullptr");
    EXPECT_EQ(format_to_str(valid_fn), "<fn>");
}

TEST(KTestCoreTest, FormatValueNonCopyableAndEnums) {
    ktest_core_test_types::NonCopyableFormattable nc{99};
    EXPECT_EQ(format_to_str(nc), "NonCopyable(99)");

    StringSink sink;
    (void)format_to(sink, "val={}", ktest::ValueFormat{nc});
    EXPECT_EQ(sink.str(), "val=NonCopyable(99)");

    // Annotated enums use their formatter<E>.
    EXPECT_EQ(format_to_str(uapi::ProcState::Alive), "alive");
    EXPECT_EQ(format_to_str(ktest::LeakKind::Heap), "Heap");

    // Unannotated enums print "Name (raw)" or "<unknown>(raw)".
    EXPECT_EQ(format_to_str(UnannotatedColor::Red), "Red (-1)");
    EXPECT_EQ(format_to_str(UnannotatedColor::Green), "emerald (4)");
    EXPECT_EQ(format_to_str(static_cast<UnannotatedColor>(77)), "<unknown>(77)");
}

TEST(KTestCoreTest, FormatValueOptionalExpectedAndStructs) {
    std::optional<int> empty_opt;
    std::optional<int> some_opt = 12;
    std::optional<std::optional<int>> nested_opt = some_opt;
    EXPECT_EQ(format_to_str(empty_opt), "nullopt");
    EXPECT_EQ(format_to_str(some_opt), "Some(12)");
    EXPECT_EQ(format_to_str(nested_opt), "Some(Some(12))");

    Result<void> ok_void{};
    Result<int> ok_int = 7;
    Result<int> err_known = std::unexpected(uapi::err::INVAL);
    Result<int> err_unknown = std::unexpected(int64_t{-999});
    std::expected<int, UnannotatedColor> err_enum = std::unexpected(UnannotatedColor::Red);

    EXPECT_EQ(format_to_str(ok_void), "Ok()");
    EXPECT_EQ(format_to_str(ok_int), "Ok(7)");
    EXPECT_EQ(format_to_str(err_known), "Err(INVAL (-22))");
    EXPECT_EQ(format_to_str(err_unknown), "Err(-999)");
    EXPECT_EQ(format_to_str(err_enum), "Err(Red (-1))");

    const Point p{.x = 3, .y = 4};
    EXPECT_EQ(format_to_str(p), "Point{x=3, y=4}");

    const Line line{
        .start = {1, 2},
        .end = {5, 6}
    };
    EXPECT_EQ(format_to_str(line), "Line{start=Point{x=1, y=2}, end=Point{x=5, y=6}}");

    const PairBox<int, bool> box{.first = 9, .second = false};
    EXPECT_EQ(format_to_str(box), "PairBox{first=9, second=false}");

    const ManyFields mf{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    EXPECT_EQ(format_to_str(mf), "ManyFields{f0=0, f1=1, f2=2, f3=3, f4=4, f5=5, f6=6, f7=7, ...}");

    const Depth0 deep{.d1 = {.d2 = {.d3 = {.d4 = {.leaf = 42}}}}};
    EXPECT_EQ(format_to_str(deep), "Depth0{d1=Depth1{d2=Depth2{d3=Depth3{d4=...}}}}");

    // Non-reflectable types fall back to "<unprintable>".
    const PrivateClass priv{1};
    const PolymorphicBase poly{};
    const RawUnion u{.i = 1};
    const EmptyStruct empty{};
    EXPECT_EQ(format_to_str(priv), "<unprintable>");
    EXPECT_EQ(format_to_str(poly), "<unprintable>");
    EXPECT_EQ(format_to_str(u), "<unprintable>");
    EXPECT_EQ(format_to_str(empty), "<unprintable>");
}

TEST(KTestCoreTest, FormatBytesDiff) {
    const std::array<std::byte, 4> a{std::byte{0x01},
                                     std::byte{0x02},
                                     std::byte{0x03},
                                     std::byte{0x04}};
    const std::array<std::byte, 4> b{std::byte{0x01},
                                     std::byte{0x02},
                                     std::byte{0xff},
                                     std::byte{0x04}};
    const std::array<std::byte, 2> prefix{std::byte{0x01}, std::byte{0x02}};
    const std::array<std::byte, 3> shorter_diff{std::byte{0x01}, std::byte{0xaa}, std::byte{0x03}};

    StringSink sink;
    EXPECT_TRUE(ktest::format_bytes_diff(a, a, sink));
    EXPECT_TRUE(sink.str().empty());

    sink.clear();
    EXPECT_TRUE(
        ktest::format_bytes_diff(std::span<const std::byte>{}, std::span<const std::byte>{}, sink));
    EXPECT_TRUE(sink.str().empty());

    sink.clear();
    EXPECT_FALSE(ktest::format_bytes_diff(a, b, sink));
    EXPECT_EQ(sink.str(), "mismatch at offset 2 (len 4): lhs=0x03, rhs=0xff");

    sink.clear();
    EXPECT_FALSE(ktest::format_bytes_diff(a, prefix, sink));
    EXPECT_EQ(sink.str(), "size mismatch (lhs=4, rhs=2), prefix matches up to offset 2");

    sink.clear();
    EXPECT_FALSE(ktest::format_bytes_diff(a, shorter_diff, sink));
    EXPECT_EQ(sink.str(),
              "size mismatch (lhs=4, rhs=3), first diff at offset 1: lhs=0x02, rhs=0xaa");
}

TEST(KTestCoreTest, MixedSignednessComparisons) {
    using namespace ktest::detail;

    static_assert(!cmp_eq(-1, 1u));
    static_assert(cmp_ne(-1, 1u));
    static_assert(cmp_lt(-1, 1u));
    static_assert(cmp_le(-1, 1u));
    static_assert(!cmp_gt(-1, 1u));
    static_assert(!cmp_ge(-1, 1u));

    static_assert(!cmp_eq(-1, std::numeric_limits<uint64_t>::max()));
    static_assert(cmp_lt(std::numeric_limits<int64_t>::min(), 0u));
    static_assert(cmp_eq(42, 42ull));
    static_assert(cmp_le(42, 42u));
    static_assert(cmp_ge(42u, 42));

    // Non-std::cmp_* types fall through cleanly to standard operators.
    static_assert(cmp_eq(true, true));
    static_assert(cmp_ne(true, false));
    static_assert(cmp_eq('a', 'a'));
    static_assert(cmp_lt('a', 'b'));
    static_assert(cmp_eq(std::string_view{"abc"}, "abc"));

    int v = 0;
    int* p = &v;
    int* np = nullptr;
    EXPECT_TRUE(cmp_eq(np, nullptr));
    EXPECT_TRUE(cmp_ne(p, nullptr));
}

// -----------------------------------------------------------------------------
// Filter and bootargs tests
// -----------------------------------------------------------------------------

static_assert(ktest::glob_match("", ""));
static_assert(ktest::glob_match("*", ""));
static_assert(ktest::glob_match("***", ""));
static_assert(!ktest::glob_match("?", ""));
static_assert(!ktest::glob_match("", "a"));
static_assert(ktest::glob_match("a?c", "abc"));
static_assert(!ktest::glob_match("a?c", "ac"));
static_assert(ktest::glob_match("a*b*c", "axxxbyyyc"));
static_assert(ktest::glob_match("a*b", "abbb"));
static_assert(ktest::glob_match("*smp*", "sync.smp_mutex_contention"));
static_assert(!ktest::glob_match("*smp*", "sync.single_lock"));

constexpr ktest::run_options PARSED_ALL = ktest::parse_bootargs("console=ttyS0 test=all");
static_assert(PARSED_ALL.filter.empty());
static_assert(!PARSED_ALL.list_only);
static_assert(!PARSED_ALL.verbose);
static_assert(!PARSED_ALL.fail_fast);

constexpr ktest::run_options PARSED_FLAGS = ktest::parse_bootargs(
    "  test=mm,-mm.slow\ttest_verbose=1  test_list=1 test_fail_fast=1 extra=foo ");
static_assert(PARSED_FLAGS.filter == "mm,-mm.slow");
static_assert(PARSED_FLAGS.list_only);
static_assert(PARSED_FLAGS.verbose);
static_assert(PARSED_FLAGS.fail_fast);

constexpr ktest::test_case make_sample_case(const char* suite_name,
                                            const char* case_name,
                                            ktest::CaseKind kind,
                                            std::initializer_list<const char*> tags) noexcept {
    ktest::test_case tc{};
    tc.suite = suite_name;
    tc.name = case_name;
    tc.kind = kind;
    uint8_t idx = 0;
    for(const char* t: tags) {
        if(idx < ktest::MAX_TAGS) {
            tc.tags[idx++] = t;
        }
    }
    tc.tag_count = idx;
    return tc;
}

constexpr ktest::test_case TC_MM_ALLOC =
    make_sample_case("mm", "alloc_pages", ktest::CaseKind::Single, {"fast", "core"});
constexpr ktest::test_case TC_MM_SLOW =
    make_sample_case("mm", "stress_oom", ktest::CaseKind::Single, {"slow"});
constexpr ktest::test_case TC_SYNC_SMP =
    make_sample_case("sync", "smp_mutex_contention", ktest::CaseKind::Smp, {"stress", "lock"});
constexpr ktest::test_case TC_VFS_READ =
    make_sample_case("vfs", "read_write", ktest::CaseKind::Single, {"io"});

static_assert(ktest::matches_filter(TC_MM_ALLOC, ""));
static_assert(ktest::matches_filter(TC_MM_ALLOC, "all"));
static_assert(ktest::matches_filter(TC_MM_ALLOC, "mm"));
static_assert(!ktest::matches_filter(TC_VFS_READ, "mm"));
static_assert(ktest::matches_filter(TC_MM_ALLOC, "mm.alloc_pages"));
static_assert(ktest::matches_filter(TC_MM_ALLOC, "mm:alloc*"));
static_assert(!ktest::matches_filter(TC_MM_SLOW, "mm:alloc*"));
static_assert(ktest::matches_filter(TC_SYNC_SMP, "*smp*"));
static_assert(!ktest::matches_filter(TC_MM_ALLOC, "*smp*"));
static_assert(ktest::matches_filter(TC_SYNC_SMP, "@smp"));
static_assert(!ktest::matches_filter(TC_MM_ALLOC, "@smp"));
static_assert(ktest::matches_filter(TC_MM_ALLOC, "@single"));
static_assert(!ktest::matches_filter(TC_SYNC_SMP, "@single"));
static_assert(ktest::matches_filter(TC_MM_SLOW, "@slow"));
static_assert(ktest::matches_filter(TC_SYNC_SMP, "@str*"));

TEST(KTestCoreTest, ParseBootargsEdgeCases) {
    const auto empty = ktest::parse_bootargs("");
    EXPECT_TRUE(empty.filter.empty());
    EXPECT_FALSE(empty.list_only);
    EXPECT_FALSE(empty.verbose);
    EXPECT_FALSE(empty.fail_fast);

    const auto override_opts = ktest::parse_bootargs(
        "test=mm test_verbose=1 test_list=1 test_fail_fast=1 test=vfs test_verbose=0 test_list=0 test_fail_fast=0");
    EXPECT_EQ(override_opts.filter, "vfs");
    EXPECT_FALSE(override_opts.list_only);
    EXPECT_FALSE(override_opts.verbose);
    EXPECT_FALSE(override_opts.fail_fast);

    const auto empty_val = ktest::parse_bootargs("test= test_verbose=1");
    EXPECT_TRUE(empty_val.filter.empty());
    EXPECT_TRUE(empty_val.verbose);

    const auto all_val = ktest::parse_bootargs("test=mm test=all");
    EXPECT_TRUE(all_val.filter.empty());
}

TEST(KTestCoreTest, GlobMatchBacktrackingAndEdgeCases) {
    EXPECT_TRUE(ktest::glob_match("*a*b*c*", "xxayybyycyy"));
    EXPECT_FALSE(ktest::glob_match("*a*b*c", "xxayybyycyy"));
    EXPECT_TRUE(ktest::glob_match("a?*c", "abbbbc"));
    EXPECT_FALSE(ktest::glob_match("a?*c", "ac"));
    EXPECT_TRUE(ktest::glob_match("???", "abc"));
    EXPECT_FALSE(ktest::glob_match("???", "ab"));
    EXPECT_TRUE(ktest::glob_match("a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaab"));
    EXPECT_FALSE(ktest::glob_match("a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaac"));
}

TEST(KTestCoreTest, MatchesFilterCombinations) {
    // Multi-include comma list.
    EXPECT_TRUE(ktest::matches_filter(TC_MM_ALLOC, "mm,vfs"));
    EXPECT_TRUE(ktest::matches_filter(TC_VFS_READ, "mm,vfs"));
    EXPECT_FALSE(ktest::matches_filter(TC_SYNC_SMP, "mm,vfs"));

    // Inclusion combined with exclusion (exclusion wins regardless of order).
    EXPECT_TRUE(ktest::matches_filter(TC_MM_ALLOC, "mm,-mm.stress*"));
    EXPECT_FALSE(ktest::matches_filter(TC_MM_SLOW, "mm,-mm.stress*"));
    EXPECT_FALSE(ktest::matches_filter(TC_MM_SLOW, "-@slow,mm"));

    // Exclusion-only filters match everything not excluded.
    EXPECT_TRUE(ktest::matches_filter(TC_MM_ALLOC, "-vfs,-@slow"));
    EXPECT_TRUE(ktest::matches_filter(TC_SYNC_SMP, "-vfs,-@slow"));
    EXPECT_FALSE(ktest::matches_filter(TC_VFS_READ, "-vfs,-@slow"));
    EXPECT_FALSE(ktest::matches_filter(TC_MM_SLOW, "-vfs,-@slow"));

    // `all` combined with exclusions.
    EXPECT_TRUE(ktest::matches_filter(TC_MM_ALLOC, "all,-@smp,-vfs"));
    EXPECT_FALSE(ktest::matches_filter(TC_SYNC_SMP, "all,-@smp,-vfs"));
    EXPECT_FALSE(ktest::matches_filter(TC_VFS_READ, "all,-@smp,-vfs"));

    // Colon separator and tag globbing.
    EXPECT_TRUE(ktest::matches_filter(TC_SYNC_SMP, "sync:*mutex*"));
    EXPECT_TRUE(ktest::matches_filter(TC_SYNC_SMP, "@smp,-@slow"));
    EXPECT_FALSE(ktest::matches_filter(TC_SYNC_SMP, "@smp,-@lock"));
}

}  // namespace
