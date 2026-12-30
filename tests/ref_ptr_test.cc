#include <cstdint>
#include <type_traits>
#include <utility>

#include "util/ref_ptr.h"
#include <gtest/gtest.h>

namespace {

class Tracked : public RefCounted<Tracked> {
public:
    explicit Tracked(int id, int* destroyed_count) noexcept :
        m_id(id), m_destroyed_count(destroyed_count) {}

    ~Tracked() noexcept {
        if(m_destroyed_count != nullptr) {
            ++(*m_destroyed_count);
        }
    }

    [[nodiscard]] int id() const noexcept {
        return m_id;
    }

private:
    int m_id;
    int* m_destroyed_count;
};

class CustomDestroy : public RefCounted<CustomDestroy> {
public:
    explicit CustomDestroy(bool* hook_called) noexcept : m_hook_called(hook_called) {}

private:
    friend class RefCounted<CustomDestroy>;

    void on_zero_refs() noexcept {
        *m_hook_called = true;
        delete this;
    }

    bool* m_hook_called;
};

template <typename T>
concept HasPublicRetain = requires(T& t) { t.retain(); };
template <typename T>
concept HasPublicRelease = requires(T& t) { t.release(); };

static_assert(std::is_trivially_destructible_v<RefCounted<Tracked>>);
static_assert(!HasPublicRetain<Tracked>);
static_assert(!HasPublicRelease<Tracked>);

TEST(RefPtrTest, BasicLifecycleCopyMoveAndReset) {
    int destroyed = 0;

    RefPtr<Tracked> empty;
    EXPECT_FALSE(static_cast<bool>(empty));
    EXPECT_EQ(empty, nullptr);
    EXPECT_EQ(empty.get(), nullptr);

    {
        RefPtr<Tracked> p1 = RefPtr<Tracked>::adopt(new Tracked{7, &destroyed});
        ASSERT_TRUE(static_cast<bool>(p1));
        EXPECT_NE(p1, nullptr);
        EXPECT_EQ(p1->id(), 7);
        EXPECT_EQ((*p1).id(), 7);
        EXPECT_EQ(p1->ref_count(), uint64_t{1});

        RefPtr<Tracked> p2 = p1;
        EXPECT_EQ(p1, p2);
        EXPECT_EQ(p1->ref_count(), uint64_t{2});

        RefPtr<Tracked> p3 = RefPtr<Tracked>::retain(p1.get());
        EXPECT_EQ(p1->ref_count(), uint64_t{3});

        // Move transfers without bumping ref_count.
        RefPtr<Tracked> p4 = std::move(p3);
        EXPECT_EQ(p3, nullptr);
        EXPECT_EQ(p4->ref_count(), uint64_t{3});

        // Self copy/move assignment must be safe no-ops.
        RefPtr<Tracked>& alias = p4;
        p4 = alias;
        EXPECT_EQ(p4->ref_count(), uint64_t{3});
        p4 = std::move(alias);
        EXPECT_EQ(p4->ref_count(), uint64_t{3});

        p1.reset();
        EXPECT_EQ(p1, nullptr);
        EXPECT_EQ(destroyed, 0);
        EXPECT_EQ(p2->ref_count(), uint64_t{2});

        p2 = nullptr;
        EXPECT_EQ(destroyed, 0);
        EXPECT_EQ(p4->ref_count(), uint64_t{1});
    }

    EXPECT_EQ(destroyed, 1);
}

TEST(RefPtrTest, AssignmentReplacesPreviousTarget) {
    int destroyed_a = 0;
    int destroyed_b = 0;

    RefPtr<Tracked> a = RefPtr<Tracked>::adopt(new Tracked{1, &destroyed_a});
    RefPtr<Tracked> b = RefPtr<Tracked>::adopt(new Tracked{2, &destroyed_b});

    a = b;
    EXPECT_EQ(destroyed_a, 1);
    EXPECT_EQ(destroyed_b, 0);
    EXPECT_EQ(a->id(), 2);
    EXPECT_EQ(b->ref_count(), uint64_t{2});

    RefPtr<Tracked> c = RefPtr<Tracked>::adopt(new Tracked{3, &destroyed_a});
    a = std::move(c);
    EXPECT_EQ(c, nullptr);
    EXPECT_EQ(b->ref_count(), uint64_t{1});
    EXPECT_EQ(a->id(), 3);

    a.reset();
    b.reset();
    EXPECT_EQ(destroyed_a, 2);
    EXPECT_EQ(destroyed_b, 1);
}

TEST(RefPtrTest, CustomZeroRefsHook) {
    bool hook_called = false;
    auto* raw = new CustomDestroy{&hook_called};
    RefPtr<CustomDestroy> p1 = RefPtr<CustomDestroy>::adopt(raw);

    RefPtr<CustomDestroy> p2 = RefPtr<CustomDestroy>::retain(raw);
    ASSERT_NE(p2, nullptr);
    EXPECT_EQ(p2.get(), raw);
    EXPECT_EQ(raw->ref_count(), uint64_t{2});

    p1.reset();
    EXPECT_FALSE(hook_called);
    p2.reset();
    EXPECT_TRUE(hook_called);
}

TEST(RefPtrTest, LeakAndAdopt) {
    RefPtr<Tracked> empty;
    EXPECT_EQ(empty.leak(), nullptr);

    int destroyed = 0;
    Tracked* leaked = nullptr;
    {
        RefPtr<Tracked> p1 = RefPtr<Tracked>::adopt(new Tracked{42, &destroyed});
        leaked = p1.leak();
        EXPECT_EQ(p1, nullptr);
        ASSERT_NE(leaked, nullptr);
        EXPECT_EQ(leaked->id(), 42);
        EXPECT_EQ(leaked->ref_count(), uint64_t{1});
    }
    EXPECT_EQ(destroyed, 0);

    RefPtr<Tracked> adopted = RefPtr<Tracked>::adopt(leaked);
    EXPECT_EQ(adopted->ref_count(), uint64_t{1});
    adopted.reset();
    EXPECT_EQ(destroyed, 1);
}

TEST(RefPtrTest, HostAssertFormattingAndNullDereference) {
    const RefPtr<Tracked> empty;
    EXPECT_DEATH((void)*empty, "dereferencing null");
    EXPECT_DEATH(SEELE_ASSERT(false, "code={} hex={:#x}", 42, 0x1au), "code=42 hex=0x1a");
}

class PolyBase : public RefCounted<PolyBase> {
public:
    explicit PolyBase(int* destroyed) noexcept : m_destroyed(destroyed) {}

    virtual ~PolyBase() noexcept {
        if(m_destroyed != nullptr) {
            ++(*m_destroyed);
        }
    }

    [[nodiscard]] virtual int tag() const noexcept {
        return 1;
    }

private:
    int* m_destroyed;
};

class PolyDerived final : public PolyBase {
public:
    explicit PolyDerived(int* base_destroyed, int* derived_destroyed) noexcept :
        PolyBase(base_destroyed), m_derived_destroyed(derived_destroyed) {}

    ~PolyDerived() noexcept override {
        if(m_derived_destroyed != nullptr) {
            ++(*m_derived_destroyed);
        }
    }

    [[nodiscard]] int tag() const noexcept override {
        return 2;
    }

private:
    int* m_derived_destroyed;
};

TEST(RefPtrTest, DerivedToBaseConversion) {
    int base_destroyed = 0;
    int derived_destroyed = 0;

    {
        RefPtr<PolyDerived> d1 =
            RefPtr<PolyDerived>::adopt(new PolyDerived{&base_destroyed, &derived_destroyed});
        EXPECT_EQ(d1->ref_count(), uint64_t{1});

        // Converting copy constructor.
        RefPtr<PolyBase> b1 = d1;
        EXPECT_EQ(b1->tag(), 2);
        EXPECT_EQ(d1->ref_count(), uint64_t{2});

        // Converting copy assignment to the same underlying object is safe.
        b1 = d1;
        EXPECT_EQ(d1->ref_count(), uint64_t{2});
        EXPECT_EQ(base_destroyed, 0);
        EXPECT_EQ(derived_destroyed, 0);

        // Converting move constructor.
        RefPtr<PolyBase> b2 = std::move(d1);
        EXPECT_EQ(d1, nullptr);
        EXPECT_EQ(b2->ref_count(), uint64_t{2});

        // Converting copy & move assignment overwrite previous target cleanly.
        int other_base_destroyed = 0;
        int other_derived_destroyed = 0;
        RefPtr<PolyDerived> d2 = RefPtr<PolyDerived>::adopt(
            new PolyDerived{&other_base_destroyed, &other_derived_destroyed});
        b1 = d2;
        EXPECT_EQ(b1->ref_count(), uint64_t{2});
        EXPECT_EQ(b2->ref_count(), uint64_t{1});

        b2 = std::move(d2);
        EXPECT_EQ(d2, nullptr);
        EXPECT_EQ(base_destroyed, 1);
        EXPECT_EQ(derived_destroyed, 1);
        EXPECT_EQ(b2->ref_count(), uint64_t{2});
        EXPECT_EQ(other_base_destroyed, 0);
        EXPECT_EQ(other_derived_destroyed, 0);

        b1.reset();
        b2.reset();
        EXPECT_EQ(other_base_destroyed, 1);
        EXPECT_EQ(other_derived_destroyed, 1);
    }

    EXPECT_EQ(base_destroyed, 1);
    EXPECT_EQ(derived_destroyed, 1);
}

}  // namespace
