#include <cstdint>
#include <type_traits>
#include <utility>

#include "util/unique_resource.h"
#include <gtest/gtest.h>

namespace {

enum class Addr : uint64_t {};

struct AddrDeleter {
    static inline int calls = 0;
    static inline Addr last = Addr{};

    void operator() (Addr value) const noexcept {
        ++calls;
        last = value;
    }
};

struct NonDefaultHandle {
    int id;

    explicit NonDefaultHandle(int v) noexcept : id(v) {}

    NonDefaultHandle(const NonDefaultHandle&) = delete;
    NonDefaultHandle& operator= (const NonDefaultHandle&) = delete;

    NonDefaultHandle(NonDefaultHandle&& other) noexcept : id(std::exchange(other.id, -1)) {}

    NonDefaultHandle& operator= (NonDefaultHandle&& other) noexcept {
        if(this != &other) {
            id = std::exchange(other.id, -1);
        }
        return *this;
    }

    [[nodiscard]] friend bool operator== (const NonDefaultHandle&,
                                          const NonDefaultHandle&) noexcept = default;
};

struct StatefulCloser {
    int tag = 0;
    int* last_tag = nullptr;
    int* last_val = nullptr;
    int* calls = nullptr;

    void operator() (int value) noexcept {
        if(last_tag != nullptr) {
            *last_tag = tag;
        }
        if(last_val != nullptr) {
            *last_val = value;
        }
        if(calls != nullptr) {
            ++(*calls);
        }
    }
};

using FnCloser = void (*)(int) noexcept;

int g_fn_calls = 0;
int g_fn_last = 0;

void close_int_fn(int value) noexcept {
    ++g_fn_calls;
    g_fn_last = value;
}

static_assert(sizeof(UniqueResource<Addr, AddrDeleter>) == sizeof(Addr));
static_assert(sizeof(UniqueResource<int, StatefulCloser>) > sizeof(int));
static_assert(!std::is_copy_constructible_v<UniqueResource<Addr, AddrDeleter>>);
static_assert(!std::is_copy_assignable_v<UniqueResource<Addr, AddrDeleter>>);
static_assert(!std::is_default_constructible_v<UniqueResource<int, FnCloser, -1>>);
static_assert(
    !std::is_constructible_v<UniqueResource<int, StatefulCloser&, -1>, int, StatefulCloser&&>);
static_assert(!UniqueResource<NonDefaultHandle,
                              decltype([](NonDefaultHandle) noexcept {}),
                              NO_SENTINEL>::HAS_SENTINEL);

consteval bool test_constexpr_sentinel() noexcept {
    struct Noop {
        constexpr void operator() (int) const noexcept {}
    };

    UniqueResource<int, Noop, -1> r{7};
    if(!r || r.get() != 7) {
        return false;
    }
    const int taken = r.release();
    return taken == 7 && !r && r.get() == -1;
}

consteval bool test_constexpr_no_sentinel() noexcept {
    struct Noop {
        constexpr void operator() (int) const noexcept {}
    };

    UniqueResource<int, Noop, NO_SENTINEL> r{12};
    if(!r || r.get() != 12) {
        return false;
    }
    UniqueResource<int, Noop, NO_SENTINEL> moved = std::move(r);
    if(r || !moved || moved.get() != 12) {
        return false;
    }
    return moved.release() == 12 && !moved;
}

static_assert(test_constexpr_sentinel());
static_assert(test_constexpr_no_sentinel());

TEST(UniqueResourceTest, SentinelModeDefaultAndExplicit) {
    AddrDeleter::calls = 0;
    AddrDeleter::last = Addr{};

    {
        UniqueResource<Addr, AddrDeleter> empty{};
        EXPECT_FALSE(static_cast<bool>(empty));
        EXPECT_EQ(empty.get(), Addr{});
    }
    EXPECT_EQ(AddrDeleter::calls, 0);

    {
        UniqueResource<Addr, AddrDeleter> a{Addr{0x1000}};
        UniqueResource<Addr, AddrDeleter> b{Addr{0x2000}};
        EXPECT_TRUE(static_cast<bool>(a));
        EXPECT_NE(a, b);

        UniqueResource<Addr, AddrDeleter> c = std::move(a);
        EXPECT_FALSE(static_cast<bool>(a));
        EXPECT_EQ(c.get(), Addr{0x1000});

        // Self move-assignment must be a no-op.
        UniqueResource<Addr, AddrDeleter>& alias = c;
        c = std::move(alias);
        EXPECT_EQ(c.get(), Addr{0x1000});
        EXPECT_EQ(AddrDeleter::calls, 0);

        swap(c, b);
        EXPECT_EQ(c.get(), Addr{0x2000});
        EXPECT_EQ(b.get(), Addr{0x1000});

        const Addr released = b.release();
        EXPECT_EQ(released, Addr{0x1000});
        EXPECT_FALSE(static_cast<bool>(b));
        EXPECT_EQ(AddrDeleter::calls, 0);

        c.reset(Addr{});
        EXPECT_EQ(AddrDeleter::calls, 1);
        EXPECT_EQ(AddrDeleter::last, Addr{0x2000});
        EXPECT_FALSE(static_cast<bool>(c));
    }
    EXPECT_EQ(AddrDeleter::calls, 1);

    // Explicit sentinel `-1`: `0` must be treated as a valid owned handle.
    int calls = 0;
    int last = -999;
    {
        auto fd = make_unique_resource<-1>(0, [&](int v) noexcept {
            ++calls;
            last = v;
        });
        EXPECT_TRUE(static_cast<bool>(fd));
        EXPECT_EQ(fd.get(), 0);
    }
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(last, 0);
}

TEST(UniqueResourceTest, SentinelResetIsReentrantSafe) {
    using Self = UniqueResource<int, void (*)(int) noexcept, 0>;
    static Self* s_self = nullptr;
    static int s_seen = -1;
    Self self{99, [](int) noexcept { s_seen = s_self->get(); }};
    s_self = &self;
    self.reset(7);
    EXPECT_EQ(s_seen, 7);
    self.reset();
    EXPECT_EQ(s_seen, 0);
    s_self = nullptr;
}

TEST(UniqueResourceTest, NoSentinelModeWithMoveOnlyHandle) {
    struct HandleCloser {
        int* calls = nullptr;
        int* last_id = nullptr;

        void operator() (NonDefaultHandle h) noexcept {
            ++(*calls);
            *last_id = h.id;
        }
    };

    int calls = 0;
    int last_id = -1;
    HandleCloser deleter{&calls, &last_id};

    {
        UniqueResource<NonDefaultHandle, decltype(deleter), NO_SENTINEL> empty{
            NonDefaultHandle{1},
            deleter,
        };
        empty.reset();
        EXPECT_FALSE(static_cast<bool>(empty));
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(last_id, 1);

        auto a = make_unique_resource<NO_SENTINEL>(NonDefaultHandle{10}, deleter);
        EXPECT_TRUE(static_cast<bool>(a));
        EXPECT_EQ(a.get().id, 10);

        auto b = std::move(a);
        EXPECT_FALSE(static_cast<bool>(a));
        EXPECT_TRUE(static_cast<bool>(b));
        EXPECT_EQ(b.get().id, 10);
        EXPECT_EQ(calls, 1);

        auto c = make_unique_resource<NO_SENTINEL>(NonDefaultHandle{20}, deleter);
        swap(b, c);
        EXPECT_EQ(b.get().id, 20);
        EXPECT_EQ(c.get().id, 10);
        EXPECT_EQ(b, b);
        EXPECT_NE(b, c);

        c.reset(NonDefaultHandle{30});
        EXPECT_EQ(calls, 2);
        EXPECT_EQ(last_id, 10);
        EXPECT_EQ(c.get().id, 30);

        NonDefaultHandle taken = c.release();
        EXPECT_EQ(taken.id, 30);
        EXPECT_FALSE(static_cast<bool>(c));
    }
    // Only `b` (id 20) should still run the deleter on scope exit.
    EXPECT_EQ(calls, 3);
    EXPECT_EQ(last_id, 20);
}

TEST(UniqueResourceTest, StatefulRefAndFunctionPointerDeleters) {
    int last_tag = 0;
    int last_val = 0;
    int calls = 0;

    {
        UniqueResource<int, StatefulCloser, -1> a{
            1,
            StatefulCloser{10, &last_tag, &last_val, &calls}
        };
        UniqueResource<int, StatefulCloser, -1> b{
            2,
            StatefulCloser{20, &last_tag, &last_val, &calls}
        };
        a = std::move(b);
        EXPECT_EQ(last_tag, 10);
        EXPECT_EQ(last_val, 1);
        EXPECT_EQ(calls, 1);
    }
    EXPECT_EQ(last_tag, 20);
    EXPECT_EQ(last_val, 2);
    EXPECT_EQ(calls, 2);

    StatefulCloser ref_a{30, &last_tag, &last_val, &calls};
    StatefulCloser ref_b{40, &last_tag, &last_val, &calls};
    {
        UniqueResource<int, StatefulCloser&, -1> ra{3, ref_a};
        UniqueResource<int, StatefulCloser&, -1> rb{4, ref_b};
        ra = std::move(rb);
        EXPECT_EQ(last_tag, 30);
        EXPECT_EQ(last_val, 3);
        EXPECT_EQ(ref_a.tag, 40);
    }
    EXPECT_EQ(last_tag, 40);
    EXPECT_EQ(last_val, 4);

    g_fn_calls = 0;
    g_fn_last = 0;
    {
        UniqueResource<int, FnCloser, -1> fp{77, &close_int_fn};
        EXPECT_EQ(fp.get(), 77);
    }
    EXPECT_EQ(g_fn_calls, 1);
    EXPECT_EQ(g_fn_last, 77);
}

TEST(UniqueResourceTest, NoSentinelEmptyAccessDeathTests) {
    struct Noop {
        void operator() (int) const noexcept {}
    };

    UniqueResource<int, Noop, NO_SENTINEL> empty{};
    EXPECT_DEATH((void)empty.get(), "get\\(\\) on empty resource");
    EXPECT_DEATH((void)empty.release(), "release\\(\\) on empty resource");
}

}  // namespace
