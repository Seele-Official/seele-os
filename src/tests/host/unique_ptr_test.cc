#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "util/unique_ptr.h"
#include <gtest/gtest.h>

namespace {

struct Tracked {
    int id = 0;
    int* destroyed = nullptr;

    Tracked(int value, int* count) noexcept : id(value), destroyed(count) {}

    ~Tracked() noexcept {
        if(destroyed != nullptr) {
            ++(*destroyed);
        }
    }
};

struct Base {
    int value = 0;
    int* destroyed = nullptr;

    explicit Base(int v, int* count = nullptr) noexcept : value(v), destroyed(count) {}

    virtual ~Base() noexcept {
        if(destroyed != nullptr) {
            ++(*destroyed);
        }
    }

    [[nodiscard]] virtual int kind() const noexcept {
        return 1;
    }
};

struct Derived final : Base {
    int extra = 0;

    Derived(int v, int e, int* count) noexcept : Base(v, count), extra(e) {}

    [[nodiscard]] int kind() const noexcept override {
        return 2;
    }
};

struct StatefulDeleter {
    int tag = 0;
    int* last_tag = nullptr;
    int* calls = nullptr;

    void operator() (int* ptr) noexcept {
        if(last_tag != nullptr) {
            *last_tag = tag;
        }
        if(calls != nullptr) {
            ++(*calls);
        }
        delete ptr;
    }
};

struct VoidDeleter {
    int* calls = nullptr;

    void operator() (void* ptr) noexcept {
        if(calls != nullptr) {
            ++(*calls);
        }
        delete static_cast<int*>(ptr);
    }
};

struct ReentrantObj;

struct ReentrantChecker {
    UniquePtr<ReentrantObj, ReentrantChecker>* owner = nullptr;
    bool* saw_null = nullptr;

    void operator() (ReentrantObj* ptr) noexcept;
};

struct ReentrantObj {
    UniquePtr<ReentrantObj, ReentrantChecker>* owner = nullptr;
    bool* saw_null = nullptr;

    ~ReentrantObj() noexcept {
        if(owner != nullptr && saw_null != nullptr) {
            *saw_null = (owner->get() == nullptr);
        }
    }
};

void ReentrantChecker::operator() (ReentrantObj* ptr) noexcept {
    if(owner != nullptr && saw_null != nullptr) {
        *saw_null = (owner->get() == nullptr);
    }
    delete ptr;
}

using FnDeleter = void (*)(int*) noexcept;

void delete_int_fn(int* ptr) noexcept {
    delete ptr;
}

template <typename T, typename U>
concept can_move_construct_unique = std::is_constructible_v<UniquePtr<T>, UniquePtr<U>&&>;

template <typename T>
concept has_deref = requires(const UniquePtr<T>& p) { *p; };

template <typename T>
concept has_arrow = requires(const UniquePtr<T>& p) { p.operator->(); };

template <typename T>
concept can_make_unique_default = requires { make_unique<T>(); };

static_assert(sizeof(UniquePtr<int>) == sizeof(int*));
static_assert(sizeof(UniquePtr<int[]>) == sizeof(int*));
static_assert(!std::is_copy_constructible_v<UniquePtr<int>>);
static_assert(!std::is_copy_assignable_v<UniquePtr<int>>);
static_assert(!std::is_copy_constructible_v<UniquePtr<int[]>>);
static_assert(!std::is_copy_assignable_v<UniquePtr<int[]>>);
static_assert(!std::is_default_constructible_v<UniquePtr<int, FnDeleter>>);
static_assert(!std::is_constructible_v<UniquePtr<int, FnDeleter>, std::nullptr_t>);
static_assert(!std::is_constructible_v<UniquePtr<int, FnDeleter>, int*>);
static_assert(!std::is_constructible_v<UniquePtr<int, StatefulDeleter&>, int*, StatefulDeleter&&>);
static_assert(!std::is_move_assignable_v<UniquePtr<int, const StatefulDeleter&>>);
static_assert(can_move_construct_unique<Base, Derived>);
static_assert(can_move_construct_unique<const int[], int[]>);
static_assert(!can_move_construct_unique<Base[], Derived[]>);
static_assert(!has_deref<void>);
static_assert(!has_arrow<void>);
static_assert(!has_deref<int[]>);
static_assert(!has_arrow<int[]>);
static_assert(!can_make_unique_default<int[4]>);

consteval bool test_constexpr_unique_ptr() noexcept {
    UniquePtr<int> empty{};
    if(static_cast<bool>(empty) || empty != nullptr || empty.get() != nullptr) {
        return false;
    }
    int dummy = 42;

    struct NoopDel {
        constexpr void operator() (int*) const noexcept {}
    };

    UniquePtr<int, NoopDel> p{&dummy};
    if(!p || *p != 42 || p.release() != &dummy || p != nullptr) {
        return false;
    }
    return true;
}

static_assert(test_constexpr_unique_ptr());

TEST(UniquePtrTest, LifecycleMakeUniqueTryMakeUniqueAndMove) {
    int destroyed = 0;

    UniquePtr<Tracked> empty{};
    EXPECT_FALSE(static_cast<bool>(empty));
    EXPECT_EQ(empty, nullptr);
    EXPECT_EQ(nullptr, empty);
    EXPECT_EQ(empty.get(), nullptr);

    {
        UniquePtr<Tracked> p1 = make_unique<Tracked>(7, &destroyed);
        ASSERT_TRUE(static_cast<bool>(p1));
        EXPECT_NE(p1, nullptr);
        EXPECT_EQ(p1->id, 7);
        EXPECT_EQ((*p1).id, 7);

        UniquePtr<Tracked> p2 = std::move(p1);
        EXPECT_EQ(p1, nullptr);
        ASSERT_TRUE(static_cast<bool>(p2));
        EXPECT_EQ(p2->id, 7);

        // Self move-assignment must be a no-op.
        UniquePtr<Tracked>& alias = p2;
        p2 = std::move(alias);
        EXPECT_EQ(p2->id, 7);
        EXPECT_EQ(destroyed, 0);

        UniquePtr<Tracked> p3 = try_make_unique<Tracked>(9, &destroyed);
        ASSERT_TRUE(static_cast<bool>(p3));
        swap(p2, p3);
        EXPECT_EQ(p2->id, 9);
        EXPECT_EQ(p3->id, 7);

        p2 = nullptr;
        EXPECT_EQ(p2, nullptr);
        EXPECT_EQ(destroyed, 1);

        Tracked* raw = p3.release();
        EXPECT_EQ(p3, nullptr);
        EXPECT_EQ(destroyed, 1);
        delete raw;
        EXPECT_EQ(destroyed, 2);
    }

    EXPECT_EQ(destroyed, 2);
}

TEST(UniquePtrTest, ResetIsReentrantSafe) {
    bool saw_null_in_dtor = false;
    bool saw_null_in_deleter = false;
    UniquePtr<ReentrantObj, ReentrantChecker> owner{};
    owner.get_deleter() = ReentrantChecker{&owner, &saw_null_in_deleter};
    owner.reset(new ReentrantObj{&owner, &saw_null_in_dtor});

    owner.reset();
    EXPECT_TRUE(saw_null_in_dtor);
    EXPECT_TRUE(saw_null_in_deleter);
    EXPECT_EQ(owner, nullptr);
}

TEST(UniquePtrTest, PolymorphicMoveAndComparison) {
    int destroyed = 0;

    UniquePtr<Derived> derived = make_unique<Derived>(10, 20, &destroyed);
    const Derived* raw = derived.get();
    UniquePtr<Base> base = std::move(derived);
    EXPECT_EQ(derived, nullptr);
    EXPECT_EQ(base.get(), raw);
    EXPECT_EQ(base->kind(), 2);
    EXPECT_EQ(base->value, 10);

    UniquePtr<Base> base2 = make_unique<Base>(5, &destroyed);
    EXPECT_NE(base, base2);

    base = make_unique<Derived>(30, 40, &destroyed);
    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(base->kind(), 2);
    EXPECT_EQ(base->value, 30);

    base.reset();
    base2.reset();
    EXPECT_EQ(destroyed, 3);
}

TEST(UniquePtrTest, ArraySpecializationAndQualificationConversion) {
    UniquePtr<int[]> arr = make_unique<int[]>(4);
    ASSERT_TRUE(static_cast<bool>(arr));
    for(size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(arr[i], 0);
        arr[i] = static_cast<int>(i * 10);
    }

    UniquePtr<const int[]> carr = std::move(arr);
    EXPECT_EQ(arr, nullptr);
    EXPECT_EQ(carr[2], 20);

    UniquePtr<int[]> arr2 = try_make_unique<int[]>(3);
    ASSERT_TRUE(static_cast<bool>(arr2));
    EXPECT_EQ(arr2[0], 0);
    arr2.reset(new int[2]{5, 6});
    EXPECT_EQ(arr2[1], 6);

    carr.reset();
    EXPECT_EQ(carr, nullptr);
}

TEST(UniquePtrTest, CustomStatefulRefFnAndVoidDeleters) {
    int last_tag = 0;
    int calls = 0;

    {
        UniquePtr<int, StatefulDeleter> a{
            new int{1},
            StatefulDeleter{10, &last_tag, &calls}
        };
        UniquePtr<int, StatefulDeleter> b{
            new int{2},
            StatefulDeleter{20, &last_tag, &calls}
        };
        // Move-assign must delete `a`'s old object with `a`'s original deleter (tag 10).
        a = std::move(b);
        EXPECT_EQ(last_tag, 10);
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(a.get_deleter().tag, 20);
    }
    EXPECT_EQ(last_tag, 20);
    EXPECT_EQ(calls, 2);

    // Lvalue-reference deleter binds without copying and copy-assigns on move-assign.
    StatefulDeleter ref_del_a{30, &last_tag, &calls};
    StatefulDeleter ref_del_b{40, &last_tag, &calls};
    {
        UniquePtr<int, StatefulDeleter&> ra{new int{3}, ref_del_a};
        UniquePtr<int, StatefulDeleter&> rb{new int{4}, ref_del_b};
        ra = std::move(rb);
        EXPECT_EQ(last_tag, 30);
        EXPECT_EQ(calls, 3);
        EXPECT_EQ(ref_del_a.tag, 40);
    }
    EXPECT_EQ(last_tag, 40);
    EXPECT_EQ(calls, 4);

    // Function-pointer deleter.
    UniquePtr<int, FnDeleter> fp{new int{55}, &delete_int_fn};
    EXPECT_EQ(*fp, 55);
    fp.reset();
    EXPECT_EQ(fp, nullptr);

    // Type-erased `void` pointer with custom deleter.
    int void_calls = 0;
    {
        UniquePtr<void, VoidDeleter> vp{new int{99}, VoidDeleter{&void_calls}};
        EXPECT_NE(vp, nullptr);
    }
    EXPECT_EQ(void_calls, 1);
}

TEST(UniquePtrTest, NullDereferenceAndIndexingDeathTests) {
    const UniquePtr<Tracked> empty{};
    EXPECT_DEATH((void)*empty, "dereferencing null");
    EXPECT_DEATH((void)empty->id, "arrow on null");

    const UniquePtr<int[]> empty_arr{};
    EXPECT_DEATH((void)empty_arr[0], "indexing null");
}

}  // namespace
