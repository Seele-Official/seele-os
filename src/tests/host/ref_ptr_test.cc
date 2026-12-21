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
        // Verify try_retain() refuses promotion once ref_count has reached 0.
        EXPECT_FALSE(try_retain());
        *m_hook_called = true;
        delete this;
    }

    bool* m_hook_called;
};

static_assert(std::is_trivially_destructible_v<RefCounted<Tracked>>);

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

TEST(RefPtrTest, TryRetainAndCustomZeroRefsHook) {
    bool hook_called = false;
    auto* raw = new CustomDestroy{&hook_called};
    RefPtr<CustomDestroy> p1 = RefPtr<CustomDestroy>::adopt(raw);

    ASSERT_TRUE(raw->try_retain());
    RefPtr<CustomDestroy> p2 = RefPtr<CustomDestroy>::adopt(raw);
    EXPECT_EQ(raw->ref_count(), uint64_t{2});

    p1.reset();
    EXPECT_FALSE(hook_called);
    p2.reset();
    EXPECT_TRUE(hook_called);
}

TEST(RefPtrTest, HostAssertFormattingAndNullDereference) {
    const RefPtr<Tracked> empty;
    EXPECT_DEATH((void)*empty, "dereferencing null");
    EXPECT_DEATH(SEELE_ASSERT(false, "code={} hex={:#x}", 42, 0x1au), "code=42 hex=0x1a");
}

}  // namespace
