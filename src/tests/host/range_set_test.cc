#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

#include "util/range_set.h"
#include <gtest/gtest.h>

namespace {

// Arithmetic-free unsigned-backed strong enum types.
enum class BlockId : uint64_t {};
enum class SlotId : uint8_t {};
enum class SignedId : int32_t {};
enum class BoolId : bool {};

struct NotAPoint {
    uint64_t value;
};

static_assert(range_point<uint8_t>);
static_assert(range_point<uint16_t>);
static_assert(range_point<uint32_t>);
static_assert(range_point<uint64_t>);
static_assert(range_point<std::size_t>);
static_assert(range_point<uintptr_t>);
static_assert(range_point<BlockId>);
static_assert(range_point<SlotId>);

static_assert(std::same_as<range_size_t<uint8_t>, uint8_t>);
static_assert(std::same_as<range_size_t<uint64_t>, uint64_t>);
static_assert(std::same_as<range_size_t<BlockId>, uint64_t>);
static_assert(std::same_as<range_size_t<SlotId>, uint8_t>);

static_assert(!range_point<bool>);
static_assert(!range_point<char>);
static_assert(!range_point<wchar_t>);
static_assert(!range_point<char8_t>);
static_assert(!range_point<char16_t>);
static_assert(!range_point<char32_t>);
static_assert(!range_point<int8_t>);
static_assert(!range_point<int32_t>);
static_assert(!range_point<int64_t>);
static_assert(!range_point<float>);
static_assert(!range_point<double>);
static_assert(!range_point<void*>);
static_assert(!range_point<const uint64_t>);
static_assert(!range_point<volatile uint64_t>);
static_assert(!range_point<const BlockId>);
static_assert(!range_point<SignedId>);
static_assert(!range_point<BoolId>);
static_assert(!range_point<NotAPoint>);

static_assert(std::is_trivially_destructible_v<RangeSet<BlockId, 4>>);
static_assert(std::is_trivially_destructible_v<RangeSet<uint8_t, 2>>);

constexpr BlockId block(uint64_t id) noexcept {
    return static_cast<BlockId>(id);
}

constexpr SlotId slot(uint8_t id) noexcept {
    return static_cast<SlotId>(id);
}

constexpr bool constexpr_roundtrip() noexcept {
    RangeSet<BlockId, 4> a{};
    if(!a.insert(block(10), 10) || !a.insert(block(30), 10) || !a.insert(block(20), 10)) {
        return false;
    }
    if(a.size() != 1 || !a.contains(block(15)) || !a.contains(block(10), 30)) {
        return false;
    }
    if(a.contains(block(40)) || !a.overlaps(block(39), 5)) {
        return false;
    }
    if(!a.remove(block(20), 5)) {
        return false;
    }
    RangeSet<BlockId, 2> expected{};
    if(!expected.insert(block(10), 10) || !expected.insert(block(25), 15)) {
        return false;
    }
    if(a != expected) {
        return false;
    }

    RangeSet<BlockId, 2> cut{};
    if(!cut.insert(block(12), 4) || !cut.insert(block(25), 15)) {
        return false;
    }
    std::size_t diff_count = 0;
    value_range<BlockId> diff[4]{};
    a.for_each_difference(cut,
                          [&](const value_range<BlockId>& r) noexcept { diff[diff_count++] = r; });
    return diff_count == 2 && diff[0] == value_range<BlockId>{block(10), 2} &&
           diff[1] == value_range<BlockId>{block(16), 4};
}

static_assert(constexpr_roundtrip());

TEST(RangeSetUtilTest, HelpersAndSaturation) {
    // uint8_t saturation at 255.
    EXPECT_TRUE(range_fits(uint8_t{200}, uint8_t{55}));
    EXPECT_FALSE(range_fits(uint8_t{200}, uint8_t{56}));
    EXPECT_TRUE(range_fits(value_range<uint8_t>{250, 5}));
    EXPECT_FALSE(range_fits(value_range<uint8_t>{250, 6}));
    EXPECT_EQ(range_end(uint8_t{250}, uint8_t{20}), uint8_t{255});
    EXPECT_EQ(range_end(value_range<uint8_t>{250, 20}), uint8_t{255});
    EXPECT_EQ(range_end(uint8_t{255}, uint8_t{10}), uint8_t{255});

    // Arithmetic-free enum types.
    constexpr auto max_u64 = std::numeric_limits<uint64_t>::max();
    EXPECT_TRUE(range_fits(block(max_u64 - 8), 8));
    EXPECT_FALSE(range_fits(block(max_u64 - 8), 9));
    EXPECT_EQ(range_end(block(max_u64 - 8), 20), block(max_u64));
    EXPECT_EQ(range_end(value_range<SlotId>{slot(250), uint8_t{10}}), slot(255));

    // Overlap and contains helpers (raw and value_range overloads).
    const value_range<uint8_t> r1{10, 10};
    const value_range<uint8_t> r2{20, 5};
    const value_range<uint8_t> r3{19, 5};
    const value_range<uint8_t> empty{15, 0};
    EXPECT_FALSE(ranges_overlap(r1, r2));
    EXPECT_TRUE(ranges_overlap(r1, r3));
    EXPECT_FALSE(ranges_overlap(r1, empty));
    EXPECT_FALSE(ranges_overlap(uint8_t{15}, uint8_t{15}, uint8_t{10}, uint8_t{20}));

    EXPECT_TRUE(range_contains(r1, uint8_t{10}));
    EXPECT_TRUE(range_contains(r1, uint8_t{19}));
    EXPECT_FALSE(range_contains(r1, uint8_t{20}));
    EXPECT_FALSE(range_contains(empty, uint8_t{15}));
    EXPECT_FALSE(range_contains(uint8_t{255}, uint8_t{255}, uint8_t{255}));
    EXPECT_TRUE(range_contains(value_range<BlockId>{block(100), 50}, block(149)));
    EXPECT_FALSE(range_contains(value_range<BlockId>{block(100), 50}, block(150)));
}

TEST(RangeSetUtilTest, InsertCoalesceAndCapacity) {
    RangeSet<uint8_t, 8> set{};
    EXPECT_TRUE(set.empty());
    EXPECT_EQ(set.capacity(), std::size_t{8});
    EXPECT_TRUE(set.insert(uint8_t{50}, uint8_t{0}));
    EXPECT_TRUE(set.insert(uint8_t{255}, uint8_t{5}));  // saturates to empty
    EXPECT_TRUE(set.empty());

    EXPECT_TRUE(set.insert(uint8_t{250}, uint8_t{10}));  // saturates to [250, 255)
    EXPECT_TRUE(set.insert(uint8_t{30}, uint8_t{10}));
    EXPECT_TRUE(set.insert(uint8_t{10}, uint8_t{40}));  // absorbs [30, 40)
    EXPECT_TRUE(set.insert(uint8_t{50}, uint8_t{10}));  // adjacent right
    EXPECT_TRUE(set.insert(uint8_t{10}, uint8_t{10}));  // duplicate
    EXPECT_TRUE(set.insert(uint8_t{245}, uint8_t{8}));  // overlaps saturating tail
    ASSERT_EQ(set.size(), std::size_t{2});
    EXPECT_EQ(set[0], (value_range<uint8_t>{10, 50}));
    EXPECT_EQ(set[1], (value_range<uint8_t>{245, 10}));

    // Full-capacity behavior: disjoint fails without mutating, adjacent/bridge succeeds.
    RangeSet<uint32_t, 3> bounded{};
    ASSERT_TRUE(bounded.insert(50, 10));
    ASSERT_TRUE(bounded.insert(10, 10));
    ASSERT_TRUE(bounded.insert(80, 10));
    EXPECT_FALSE(bounded.insert(120, 10));
    EXPECT_EQ(bounded.size(), std::size_t{3});

    EXPECT_TRUE(bounded.insert(20, 10));
    ASSERT_EQ(bounded.size(), std::size_t{3});
    EXPECT_EQ(bounded[0], (value_range<uint32_t>{10, 20}));

    EXPECT_TRUE(bounded.insert(30, 20));  // bridges [10, 30) and [50, 60)
    ASSERT_EQ(bounded.size(), std::size_t{2});
    EXPECT_EQ(bounded[0], (value_range<uint32_t>{10, 50}));
    EXPECT_EQ(bounded[1], (value_range<uint32_t>{80, 10}));

    EXPECT_TRUE(bounded.insert(120, 10));
    ASSERT_EQ(bounded.size(), std::size_t{3});
    EXPECT_TRUE(bounded.insert(0, 140));  // collapses all 3
    ASSERT_EQ(bounded.size(), std::size_t{1});
    EXPECT_EQ(bounded[0], (value_range<uint32_t>{0, 140}));
}

TEST(RangeSetUtilTest, RemoveTrimSplitAndCapacity) {
    RangeSet<uint32_t, 4> set{};
    ASSERT_TRUE(set.insert(10, 20));   // [10, 30)
    ASSERT_TRUE(set.insert(40, 20));   // [40, 60)
    ASSERT_TRUE(set.insert(70, 20));   // [70, 90)
    ASSERT_TRUE(set.insert(100, 10));  // [100, 110)

    // Empty, saturated-to-empty, non-overlapping, and adjacent removals are no-ops.
    const auto max_u32 = std::numeric_limits<uint32_t>::max();
    EXPECT_TRUE(set.remove(15, 0));
    EXPECT_TRUE(set.remove(max_u32, 5));
    EXPECT_TRUE(set.remove(0, 10));
    EXPECT_TRUE(set.remove(30, 10));
    EXPECT_TRUE(set.remove(110, 20));
    ASSERT_EQ(set.size(), std::size_t{4});

    // Strict interior split while full fails atomically without mutation.
    EXPECT_FALSE(set.remove(15, 5));
    ASSERT_EQ(set.size(), std::size_t{4});
    EXPECT_EQ(set[0], (value_range<uint32_t>{10, 20}));

    // Left trim and right trim.
    EXPECT_TRUE(set.remove(5, 10));   // trims [10, 30) -> [15, 30)
    EXPECT_TRUE(set.remove(85, 10));  // trims [70, 90) -> [70, 85)
    ASSERT_EQ(set.size(), std::size_t{4});
    EXPECT_EQ(set[0], (value_range<uint32_t>{15, 15}));
    EXPECT_EQ(set[2], (value_range<uint32_t>{70, 15}));

    // Exact erase frees a slot so a subsequent interior split succeeds.
    EXPECT_TRUE(set.remove(100, 10));
    ASSERT_EQ(set.size(), std::size_t{3});
    EXPECT_TRUE(set.remove(45, 5));  // splits [40, 60) -> [40, 45), [50, 60)
    ASSERT_EQ(set.size(), std::size_t{4});
    EXPECT_EQ(set[0], (value_range<uint32_t>{15, 15}));
    EXPECT_EQ(set[1], (value_range<uint32_t>{40, 5}));
    EXPECT_EQ(set[2], (value_range<uint32_t>{50, 10}));
    EXPECT_EQ(set[3], (value_range<uint32_t>{70, 15}));

    // Multi-interval erase trimming both ends.
    EXPECT_TRUE(set.remove(20, 35));  // removes [20, 55)
    ASSERT_EQ(set.size(), std::size_t{3});
    EXPECT_EQ(set[0], (value_range<uint32_t>{15, 5}));
    EXPECT_EQ(set[1], (value_range<uint32_t>{55, 5}));
    EXPECT_EQ(set[2], (value_range<uint32_t>{70, 15}));

    // Full wipe and saturation near max.
    EXPECT_TRUE(set.remove(0, 200));
    EXPECT_TRUE(set.empty());
    ASSERT_TRUE(set.insert(max_u32 - 10, 20));  // [max-10, max)
    EXPECT_TRUE(set.remove(max_u32 - 5, 100));  // trims to [max-10, max-5)
    ASSERT_EQ(set.size(), std::size_t{1});
    EXPECT_EQ(set[0], (value_range<uint32_t>{max_u32 - 10, 5}));
}

TEST(RangeSetUtilTest, ContainsOverlapsAndDifference) {
    RangeSet<BlockId, 6> base{};
    ASSERT_TRUE(base.insert(block(10), 20));
    ASSERT_TRUE(base.insert(block(40), 10));
    ASSERT_TRUE(base.insert(block(60), 5));

    // Point queries.
    EXPECT_FALSE(base.contains(block(9)));
    EXPECT_TRUE(base.contains(block(10)));
    EXPECT_TRUE(base.contains(block(29)));
    EXPECT_FALSE(base.contains(block(30)));
    EXPECT_FALSE(base.contains(block(39)));
    EXPECT_TRUE(base.contains(block(40)));
    EXPECT_FALSE(base.contains(block(std::numeric_limits<uint64_t>::max())));

    // Interval queries: empty returns true, gap-spanning returns false.
    EXPECT_TRUE(base.contains(block(35), 0));
    EXPECT_TRUE(base.contains(block(std::numeric_limits<uint64_t>::max()), 10));
    EXPECT_TRUE(base.contains(block(10), 20));
    EXPECT_TRUE(base.contains(block(15), 10));
    EXPECT_FALSE(base.contains(block(9), 2));
    EXPECT_FALSE(base.contains(block(10), 21));
    EXPECT_FALSE(base.contains(block(25), 20));

    // Overlaps queries.
    EXPECT_FALSE(base.overlaps(block(10), 0));
    EXPECT_FALSE(base.overlaps(block(std::numeric_limits<uint64_t>::max()), 5));
    EXPECT_FALSE(base.overlaps(block(30), 10));
    EXPECT_TRUE(base.overlaps(block(29), 1));
    EXPECT_TRUE(base.overlaps(block(30), 11));

    // Difference ignoring degenerate {MAX, nonzero} intervals in both base and cut.
    constexpr auto max_u64 = std::numeric_limits<uint64_t>::max();
    const value_range<BlockId> raw_base[] = {
        {block(10),      20},
        {block(max_u64), 5 }, // degenerate empty
    };
    const value_range<BlockId> raw_cut[] = {
        {block(15),      5 },
        {block(max_u64), 9 }, // degenerate empty
        {block(25),      10},
    };
    value_range<BlockId> out[4]{};
    std::size_t count = 0;
    for_each_subtracted_range(std::span<const value_range<BlockId>>{raw_base},
                              std::span<const value_range<BlockId>>{raw_cut},
                              [&](const value_range<BlockId>& r) noexcept { out[count++] = r; });
    ASSERT_EQ(count, std::size_t{2});
    EXPECT_EQ(out[0], (value_range<BlockId>{block(10), 5}));
    EXPECT_EQ(out[1], (value_range<BlockId>{block(20), 5}));

    // Single-range overload.
    count = 0;
    for_each_subtracted_range(block(10),
                              block(30),
                              std::span<const value_range<BlockId>>{raw_cut},
                              [&](const value_range<BlockId>& r) noexcept { out[count++] = r; });
    ASSERT_EQ(count, std::size_t{2});
    EXPECT_EQ(out[0], (value_range<BlockId>{block(10), 5}));
    EXPECT_EQ(out[1], (value_range<BlockId>{block(20), 5}));

    // Conditional noexcept propagation mirrors callback noexcept specification.
    auto nothrow_fn = [](const value_range<BlockId>&) noexcept {
    };
    auto throwing_fn = [](const value_range<BlockId>&) {
    };
    static_assert(
        noexcept(for_each_subtracted_range(std::span<const value_range<BlockId>>{raw_base},
                                           std::span<const value_range<BlockId>>{raw_cut},
                                           nothrow_fn)));
    static_assert(
        !noexcept(for_each_subtracted_range(std::span<const value_range<BlockId>>{raw_base},
                                            std::span<const value_range<BlockId>>{raw_cut},
                                            throwing_fn)));
    static_assert(noexcept(for_each_subtracted_range(block(10),
                                                     block(30),
                                                     std::span<const value_range<BlockId>>{raw_cut},
                                                     nothrow_fn)));
    static_assert(
        !noexcept(for_each_subtracted_range(block(10),
                                            block(30),
                                            std::span<const value_range<BlockId>>{raw_cut},
                                            throwing_fn)));
    static_assert(noexcept(
        base.for_each_difference(std::span<const value_range<BlockId>>{raw_cut}, nothrow_fn)));
    static_assert(!noexcept(
        base.for_each_difference(std::span<const value_range<BlockId>>{raw_cut}, throwing_fn)));
    static_assert(noexcept(base.for_each_difference(base, nothrow_fn)));
    static_assert(!noexcept(base.for_each_difference(base, throwing_fn)));

    // Adjacent (touching but non-overlapping) spans are valid inputs.
    const value_range<BlockId> adj_base[] = {
        {block(10), 10},
        {block(20), 10},
    };
    const value_range<BlockId> adj_cut[] = {
        {block(15), 5},
        {block(20), 5},
    };
    count = 0;
    for_each_subtracted_range(std::span<const value_range<BlockId>>{adj_base},
                              std::span<const value_range<BlockId>>{adj_cut},
                              [&](const value_range<BlockId>& r) noexcept { out[count++] = r; });
    ASSERT_EQ(count, std::size_t{2});
    EXPECT_EQ(out[0], (value_range<BlockId>{block(10), 5}));
    EXPECT_EQ(out[1], (value_range<BlockId>{block(25), 5}));
}

#ifndef NDEBUG
TEST(RangeSetUtilTest, SubtractedRangePreconditionDeath) {
    const value_range<uint32_t> valid[] = {
        {10, 10},
        {20, 10},
    };
    const value_range<uint32_t> unsorted[] = {
        {20, 10},
        {10, 5 },
    };
    const value_range<uint32_t> overlapping[] = {
        {10, 11},
        {20, 10},
    };
    auto sink = [](const value_range<uint32_t>&) noexcept {
    };

    EXPECT_DEATH(for_each_subtracted_range(std::span<const value_range<uint32_t>>{unsorted},
                                           std::span<const value_range<uint32_t>>{valid},
                                           sink),
                 "base ranges must be sorted and non-overlapping");
    EXPECT_DEATH(for_each_subtracted_range(std::span<const value_range<uint32_t>>{overlapping},
                                           std::span<const value_range<uint32_t>>{valid},
                                           sink),
                 "base ranges must be sorted and non-overlapping");
    EXPECT_DEATH(for_each_subtracted_range(std::span<const value_range<uint32_t>>{valid},
                                           std::span<const value_range<uint32_t>>{unsorted},
                                           sink),
                 "cut ranges must be sorted and non-overlapping");
    EXPECT_DEATH(for_each_subtracted_range(std::span<const value_range<uint32_t>>{valid},
                                           std::span<const value_range<uint32_t>>{overlapping},
                                           sink),
                 "cut ranges must be sorted and non-overlapping");
}
#endif

TEST(RangeSetUtilTest, EqualityAcrossCapacitiesIgnoresTailSlots) {
    RangeSet<uint16_t, 4> a{};
    RangeSet<uint16_t, 8> b{};
    EXPECT_EQ(a, b);

    ASSERT_TRUE(a.insert(10, 5));
    ASSERT_TRUE(a.insert(20, 5));
    ASSERT_TRUE(a.insert(30, 5));
    EXPECT_NE(a, b);

    // Collapse and remove to leave stale tail slots in `a`.
    ASSERT_TRUE(a.remove(30, 5));
    ASSERT_TRUE(b.insert(20, 5));
    ASSERT_TRUE(b.insert(10, 5));
    EXPECT_EQ(a, b);

    ASSERT_TRUE(a.insert(15, 5));  // merges into [10, 25), leaving stale slot 1
    ASSERT_TRUE(b.insert(10, 15));
    EXPECT_EQ(a, b);

    a.clear();
    EXPECT_NE(a, b);
    b.clear();
    EXPECT_EQ(a, b);
}

}  // namespace
