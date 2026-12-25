#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>

#include "util/pointer_tag_pair.h"
#include <gtest/gtest.h>

namespace {

enum class Color : uint8_t {
    Red = 0,
    Black = 1,
};

enum class SignedTag : int {
    Neg = -1,
    Zero = 0,
    One = 1,
    Two = 2,
};

enum UnscopedTag : unsigned {
    TagA = 0,
    TagB = 1,
    TagC = 2,
    TagD = 3,
};

struct alignas(16) Aligned16 {
    uint64_t a = 0;
    uint64_t b = 0;
};

struct Base {
    int base_val = 1;
};

struct Derived : Base {
    int derived_val = 2;
};

// Self-referential struct with incomplete pointee type inside class body.
struct IncompleteSelfNode {
    PointerTagPair<IncompleteSelfNode*, 1, Color> next{};
    int value = 0;
};

static_assert(sizeof(PointerTagPair<int*>) == sizeof(int*));
static_assert(alignof(PointerTagPair<int*>) == alignof(int*));
static_assert(std::is_trivially_copyable_v<PointerTagPair<int*>>);
static_assert(std::is_trivially_destructible_v<PointerTagPair<int*>>);

static_assert(sizeof(PointerTagPair<IncompleteSelfNode*, 1, Color>) == sizeof(IncompleteSelfNode*));
static_assert(std::is_trivially_copyable_v<PointerTagPair<IncompleteSelfNode*, 1, Color>>);
static_assert(std::is_trivially_destructible_v<PointerTagPair<IncompleteSelfNode*, 1, Color>>);

static_assert(PointerTagPair<int*>::BITS == 2);
static_assert(PointerTagPair<int*>::TAG_MASK == 0b11u);
static_assert(PointerTagPair<int*>::REQUIRED_ALIGNMENT == 4);

static_assert(PointerTagPair<uint64_t*>::BITS == 3);
static_assert(PointerTagPair<uint64_t*>::TAG_MASK == 0b111u);
static_assert(PointerTagPair<uint64_t*>::REQUIRED_ALIGNMENT == 8);

static_assert(PointerTagPair<Aligned16*>::BITS == 4);
static_assert(PointerTagPair<Aligned16*>::TAG_MASK == 0b1111u);
static_assert(PointerTagPair<Aligned16*>::REQUIRED_ALIGNMENT == 16);

static_assert(PointerTagPair<char*, 0>::BITS == 0);
static_assert(PointerTagPair<char*, 0>::TAG_MASK == 0);
static_assert(PointerTagPair<char*, 0>::REQUIRED_ALIGNMENT == 1);

static_assert(std::tuple_size_v<PointerTagPair<int*, 2, unsigned>> == 2);
static_assert(std::is_same_v<std::tuple_element_t<0, PointerTagPair<int*, 2, unsigned>>, int*>);
static_assert(std::is_same_v<std::tuple_element_t<1, PointerTagPair<int*, 2, unsigned>>, unsigned>);

static_assert(sizeof(PointerTagPair<int*>::tagged_pointer_type) == sizeof(std::uintptr_t));
static_assert(std::is_trivially_copyable_v<PointerTagPair<int*>::tagged_pointer_type>);
static_assert(!std::is_convertible_v<PointerTagPair<int*>::tagged_pointer_type, int*>);
static_assert(!std::is_convertible_v<PointerTagPair<int*>::tagged_pointer_type, std::uintptr_t>);

constexpr bool test_constexpr_ops() {
    using Pair = PointerTagPair<int*, 2, unsigned>;

    constexpr Pair empty{};
    if(empty.pointer() != nullptr || empty.tag() != 0u) {
        return false;
    }

    constexpr Pair null_tagged{nullptr, 3u};
    if(null_tagged.pointer() != nullptr || null_tagged.tag() != 3u) {
        return false;
    }

    constexpr auto updated = null_tagged.with_tag(1u);
    if(updated.pointer() != nullptr || updated.tag() != 1u) {
        return false;
    }

    Pair mutable_pair{nullptr, 2u};
    mutable_pair.set_tag(3u);
    mutable_pair.set_pointer(nullptr);
    if(mutable_pair != null_tagged) {
        return false;
    }

    constexpr auto raw = null_tagged.tagged_pointer();
    constexpr auto restored = Pair::from_tagged(raw);
    if(restored != null_tagged) {
        return false;
    }

    const auto [ptr, tag] = restored;
    return ptr == nullptr && tag == 3u;
}

static_assert(test_constexpr_ops());

TEST(PointerTagPairTest, UnsignedBoolAndEnumTags) {
    uint64_t value = 42;
    PointerTagPair<uint64_t*, 3, unsigned> u_pair{&value, 5u};
    EXPECT_EQ(u_pair.pointer(), &value);
    EXPECT_EQ(*u_pair.pointer(), 42u);
    EXPECT_EQ(u_pair.tag(), 5u);

    auto [u_ptr, u_tag] = u_pair;
    EXPECT_EQ(u_ptr, &value);
    EXPECT_EQ(u_tag, 5u);

    PointerTagPair<uint64_t*, 1, bool> b_pair{&value, true};
    EXPECT_EQ(b_pair.pointer(), &value);
    EXPECT_TRUE(b_pair.tag());
    b_pair.set_tag(false);
    EXPECT_FALSE(b_pair.tag());
    EXPECT_EQ(b_pair.pointer(), &value);

    PointerTagPair<uint64_t*, 2, UnscopedTag> e_pair{&value, TagC};
    EXPECT_EQ(e_pair.pointer(), &value);
    EXPECT_EQ(e_pair.tag(), TagC);

    PointerTagPair<uint64_t*, 2, SignedTag> s_pair{&value, SignedTag::Two};
    EXPECT_EQ(s_pair.pointer(), &value);
    EXPECT_EQ(s_pair.tag(), SignedTag::Two);

    PointerTagPair<uint64_t*, 1, Color> c_pair{&value, Color::Black};
    EXPECT_EQ(c_pair.pointer(), &value);
    EXPECT_EQ(c_pair.tag(), Color::Black);
}

TEST(PointerTagPairTest, TaggedRoundTripAndUpdaters) {
    Aligned16 a{.a = 1, .b = 2};
    Aligned16 b{.a = 3, .b = 4};

    using Pair = PointerTagPair<Aligned16*, 4, unsigned>;
    Pair p{&a, 0xAu};
    const auto tagged = p.tagged_pointer();
    const Pair restored = Pair::from_tagged(tagged);
    EXPECT_EQ(restored, p);
    EXPECT_EQ(restored.pointer(), &a);
    EXPECT_EQ(restored.tag(), 0xAu);

    const Pair p2 = p.with_pointer(&b);
    EXPECT_EQ(p2.pointer(), &b);
    EXPECT_EQ(p2.tag(), 0xAu);
    EXPECT_EQ(p.pointer(), &a);

    const Pair p3 = p2.with_tag(0x5u);
    EXPECT_EQ(p3.pointer(), &b);
    EXPECT_EQ(p3.tag(), 0x5u);

    const Pair p4 = p3.with_pointer(nullptr);
    EXPECT_EQ(p4.pointer(), nullptr);
    EXPECT_EQ(p4.tag(), 0x5u);

    Pair m{};
    m.set_pointer(&a);
    m.set_tag(0xFu);
    EXPECT_EQ(m.pointer(), &a);
    EXPECT_EQ(m.tag(), 0xFu);
    m.set_pointer(nullptr);
    EXPECT_EQ(m.pointer(), nullptr);
    EXPECT_EQ(m.tag(), 0xFu);
}

TEST(PointerTagPairTest, ConversionsAndOveraligned) {
    Derived d;
    d.base_val = 10;
    d.derived_val = 20;

    PointerTagPair<const Base*, 2, unsigned> base_pair{&d, 3u};
    EXPECT_EQ(base_pair.pointer(), static_cast<const Base*>(&d));
    EXPECT_EQ(base_pair.pointer()->base_val, 10);
    EXPECT_EQ(base_pair.tag(), 3u);

    alignas(16) std::byte buf[32]{};
    auto byte_pair = PointerTagPair<std::byte*, 4, unsigned>::from_overaligned<16>(buf, 13u);
    EXPECT_EQ(byte_pair.pointer(), buf);
    EXPECT_EQ(byte_pair.tag(), 13u);

    auto void_pair = PointerTagPair<void*, 4, unsigned>::from_overaligned<16>(buf, 7u);
    EXPECT_EQ(void_pair.pointer(), static_cast<void*>(buf));
    EXPECT_EQ(void_pair.tag(), 7u);
    void_pair.set_pointer(nullptr);
    EXPECT_EQ(void_pair.pointer(), nullptr);
    EXPECT_EQ(void_pair.tag(), 7u);
}

TEST(PointerTagPairTest, IncompleteSelfReferentialType) {
    IncompleteSelfNode a{.value = 1};
    IncompleteSelfNode b{.value = 2};

    a.next = PointerTagPair<IncompleteSelfNode*, 1, Color>{&b, Color::Black};
    EXPECT_EQ(a.next.pointer(), &b);
    EXPECT_EQ(a.next.tag(), Color::Black);
    EXPECT_FALSE(b.next.pointer() != nullptr);
    EXPECT_EQ(b.next.tag(), Color::Red);
}

TEST(PointerTagPairTest, ZeroBits) {
    char ch = 'x';
    PointerTagPair<char*, 0, unsigned> z{&ch, 0u};
    EXPECT_EQ(z.pointer(), &ch);
    EXPECT_EQ(*z.pointer(), 'x');
    EXPECT_EQ(z.tag(), 0u);
    EXPECT_DEATH((void)(PointerTagPair<char*, 0, unsigned>(&ch, 1u)), "exceeds mask");
}

TEST(PointerTagPairTest, ContractAssertions) {
    alignas(16) std::byte buf[32]{};
    EXPECT_DEATH((void)(PointerTagPair<std::byte*, 4, unsigned>::from_overaligned<16>(buf + 1, 0u)),
                 "not aligned");
    EXPECT_DEATH((void)(PointerTagPair<int*, 2, unsigned>(nullptr, 4u)), "exceeds mask");
    EXPECT_DEATH((void)(PointerTagPair<int*, 2, SignedTag>(nullptr, SignedTag::Neg)),
                 "negative enum tag");
}

}  // namespace
