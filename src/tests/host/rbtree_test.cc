#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "util/rbtree.h"
#include <gtest/gtest.h>

namespace {

struct Item {
    IntrusiveRbNode<Item> rb_node{};
    int key = 0;
    int value = 0;
};

struct ItemKey {
    [[nodiscard]] constexpr int operator() (const Item& item) const noexcept {
        return item.key;
    }
};

using ItemTree = IntrusiveRbTree<Item, ItemKey>;

static_assert(sizeof(IntrusiveRbNode<Item>) == 3 * sizeof(Item*));
static_assert(sizeof(ItemTree) == 4 * sizeof(void*));
static_assert(std::is_trivially_destructible_v<IntrusiveRbNode<Item>>);
static_assert(std::is_trivially_destructible_v<ItemTree>);

struct StringItem {
    IntrusiveRbNode<StringItem> rb_node{};
    std::string name{};
    int payload = 0;
};

struct StringItemKey {
    [[nodiscard]] std::string_view operator() (const StringItem& item) const noexcept {
        return item.name;
    }
};

using StringTree = IntrusiveRbTree<StringItem, StringItemKey>;

class DualRbNode {
public:
    DualRbNode(int k1, int k2) noexcept : m_k1(k1), m_k2(k2) {}

    [[nodiscard]] int k1() const noexcept {
        return m_k1;
    }

    [[nodiscard]] int k2() const noexcept {
        return m_k2;
    }

    [[nodiscard]] bool in_first() const noexcept {
        return m_first.is_linked();
    }

    [[nodiscard]] bool in_second() const noexcept {
        return m_second.is_linked();
    }

private:
    int m_k1;
    int m_k2;
    IntrusiveRbNode<DualRbNode> m_first{};
    IntrusiveRbNode<DualRbNode> m_second{};

public:
    struct FirstKey {
        [[nodiscard]] constexpr int operator() (const DualRbNode& n) const noexcept {
            return n.k1();
        }
    };

    struct SecondKey {
        [[nodiscard]] constexpr int operator() (const DualRbNode& n) const noexcept {
            return n.k2();
        }
    };

    using FirstTree = IntrusiveRbTree<DualRbNode, FirstKey, &DualRbNode::m_first>;
    using SecondTree = IntrusiveRbTree<DualRbNode, SecondKey, &DualRbNode::m_second>;
};

// Deterministic xorshift32 PRNG for reproducible stress testing.
uint32_t next_u32(uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

std::vector<int> collect_keys(const ItemTree& tree) {
    std::vector<int> keys;
    keys.reserve(tree.size());
    for(const Item& item: tree) {
        keys.push_back(item.key);
    }
    return keys;
}

std::vector<int> collect_keys_reverse(const ItemTree& tree) {
    std::vector<int> keys;
    keys.reserve(tree.size());
    for(auto it = tree.cend(); it != tree.cbegin();) {
        --it;
        keys.push_back(it->key);
    }
    return keys;
}

TEST(RbTreeTest, EmptyAndSingleElement) {
    ItemTree tree;
    EXPECT_TRUE(tree.empty());
    EXPECT_EQ(tree.size(), size_t{0});
    EXPECT_EQ(tree.front(), nullptr);
    EXPECT_EQ(tree.back(), nullptr);
    EXPECT_EQ(tree.begin(), tree.end());
    EXPECT_EQ(tree.cbegin(), tree.cend());
    EXPECT_EQ(tree.pop_front(), nullptr);
    EXPECT_EQ(tree.pop_back(), nullptr);
    EXPECT_EQ(tree.find(42), nullptr);
    EXPECT_FALSE(tree.contains(42));
    EXPECT_TRUE(tree.verify_invariants());

    // erase(nullptr) is a no-op even on an empty tree.
    tree.erase(static_cast<Item*>(nullptr));
    EXPECT_TRUE(tree.verify_invariants());

    Item a{.key = 10, .value = 1};
    EXPECT_FALSE(a.rb_node.is_linked());

    ASSERT_TRUE(tree.insert(&a));
    // Root is (nullptr, Black), which must still report linked!
    EXPECT_TRUE(a.rb_node.is_linked());
    EXPECT_FALSE(tree.empty());
    EXPECT_EQ(tree.size(), size_t{1});
    EXPECT_EQ(tree.front(), &a);
    EXPECT_EQ(tree.back(), &a);
    EXPECT_EQ(tree.find(10), &a);
    EXPECT_TRUE(tree.contains(10));
    EXPECT_TRUE(tree.verify_invariants());

    // Duplicate key returns false and leaves the candidate node unlinked.
    Item dup{.key = 10, .value = 2};
    EXPECT_FALSE(tree.insert(&dup));
    EXPECT_FALSE(dup.rb_node.is_linked());
    EXPECT_EQ(tree.size(), size_t{1});
    EXPECT_EQ(tree.find(10), &a);
    EXPECT_TRUE(tree.verify_invariants());

    tree.erase(&a);
    EXPECT_FALSE(a.rb_node.is_linked());
    EXPECT_TRUE(tree.empty());
    EXPECT_EQ(tree.front(), nullptr);
    EXPECT_EQ(tree.back(), nullptr);
    EXPECT_TRUE(tree.verify_invariants());
}

TEST(RbTreeTest, AscendingDescendingAndAlternatingStress) {
    constexpr int N = 128;

    // Ascending insert, ascending erase.
    {
        ItemTree tree;
        std::vector<Item> items(N);
        for(int i = 0; i < N; ++i) {
            items[i].key = i;
            ASSERT_TRUE(tree.insert(&items[i]));
            ASSERT_TRUE(tree.verify_invariants());
            ASSERT_EQ(tree.front()->key, 0);
            ASSERT_EQ(tree.back()->key, i);
        }
        for(int i = 0; i < N; ++i) {
            tree.erase(&items[i]);
            ASSERT_FALSE(items[i].rb_node.is_linked());
            ASSERT_TRUE(tree.verify_invariants());
        }
        EXPECT_TRUE(tree.empty());
    }

    // Descending insert, descending erase.
    {
        ItemTree tree;
        std::vector<Item> items(N);
        for(int i = 0; i < N; ++i) {
            items[i].key = N - 1 - i;
            ASSERT_TRUE(tree.insert(&items[i]));
            ASSERT_TRUE(tree.verify_invariants());
        }
        for(int i = 0; i < N; ++i) {
            tree.erase(&items[i]);
            ASSERT_TRUE(tree.verify_invariants());
        }
        EXPECT_TRUE(tree.empty());
    }

    // Alternating insert, pop_front / pop_back.
    {
        ItemTree tree;
        std::vector<Item> items(N);
        for(int i = 0; i < N; ++i) {
            items[i].key = (i % 2 == 0) ? i : (N * 2 - i);
            ASSERT_TRUE(tree.insert(&items[i]));
            ASSERT_TRUE(tree.verify_invariants());
        }
        int last_front = -1;
        while(Item* f = tree.pop_front()) {
            ASSERT_FALSE(f->rb_node.is_linked());
            ASSERT_GT(f->key, last_front);
            last_front = f->key;
            ASSERT_TRUE(tree.verify_invariants());
            if(Item* b = tree.pop_back()) {
                ASSERT_FALSE(b->rb_node.is_linked());
                ASSERT_TRUE(tree.verify_invariants());
            }
        }
        EXPECT_TRUE(tree.empty());
    }
}

TEST(RbTreeTest, RandomizedInsertEraseMatchesStdSet) {
    constexpr int POOL = 300;
    std::vector<Item> pool(POOL);
    for(int i = 0; i < POOL; ++i) {
        pool[i].key = i * 3 - 100;
        pool[i].value = i;
    }

    ItemTree tree;
    std::set<int> model;
    uint32_t rng = 0x12345678u;

    for(int step = 0; step < 2000; ++step) {
        const int idx = static_cast<int>(next_u32(rng) % POOL);
        Item& item = pool[idx];
        if(item.rb_node.is_linked()) {
            tree.erase(&item);
            ASSERT_FALSE(item.rb_node.is_linked());
            model.erase(item.key);
        } else {
            ASSERT_TRUE(tree.insert(&item));
            ASSERT_TRUE(item.rb_node.is_linked());
            model.insert(item.key);
        }

        ASSERT_EQ(tree.size(), model.size());
        ASSERT_TRUE(tree.verify_invariants());

        if(!model.empty()) {
            ASSERT_EQ(tree.front()->key, *model.begin());
            ASSERT_EQ(tree.back()->key, *model.rbegin());
        } else {
            ASSERT_EQ(tree.front(), nullptr);
            ASSERT_EQ(tree.back(), nullptr);
        }

        if(step % 50 == 0) {
            const std::vector<int> expected(model.begin(), model.end());
            ASSERT_EQ(collect_keys(tree), expected);
            std::vector<int> expected_rev(model.rbegin(), model.rend());
            ASSERT_EQ(collect_keys_reverse(tree), expected_rev);
        }
    }

    tree.clear();
    EXPECT_TRUE(tree.empty());
    EXPECT_EQ(tree.size(), size_t{0});
    EXPECT_EQ(tree.front(), nullptr);
    EXPECT_EQ(tree.back(), nullptr);
    EXPECT_TRUE(tree.verify_invariants());
    for(const Item& item: pool) {
        EXPECT_FALSE(item.rb_node.is_linked());
    }
}

TEST(RbTreeTest, IteratorsAndEraseWhileIterating) {
    ItemTree tree;
    ItemTree other;
    EXPECT_NE(tree.end(), other.end());

    Item items[6];
    const int keys[6] = {30, 10, 50, 20, 40, 60};
    for(int i = 0; i < 6; ++i) {
        items[i].key = keys[i];
        ASSERT_TRUE(tree.insert(&items[i]));
    }

    // iterator -> const_iterator conversion and mixed comparison.
    ItemTree::iterator it = tree.iterator_to(&items[3]);  // key 20
    ItemTree::const_iterator cit = it;
    EXPECT_EQ(it, cit);
    EXPECT_EQ(cit->key, 20);
    ++cit;
    EXPECT_NE(it, cit);
    EXPECT_EQ(cit->key, 30);

    // Erase even-tens (20, 40, 60) while iterating.
    for(auto cur = tree.begin(); cur != tree.end();) {
        if((cur->key / 10) % 2 == 0) {
            cur = tree.erase(cur);
            ASSERT_TRUE(tree.verify_invariants());
        } else {
            ++cur;
        }
    }
    EXPECT_EQ(collect_keys(tree), (std::vector<int>{10, 30, 50}));
    EXPECT_EQ(collect_keys_reverse(tree), (std::vector<int>{50, 30, 10}));

    tree.clear();
}

TEST(RbTreeTest, HeterogeneousLookupAndBounds) {
    StringTree tree;
    StringItem a{.name = "alpha", .payload = 1};
    StringItem c{.name = "charlie", .payload = 3};
    StringItem e{.name = "echo", .payload = 5};
    ASSERT_TRUE(tree.insert(&e));
    ASSERT_TRUE(tree.insert(&a));
    ASSERT_TRUE(tree.insert(&c));

    EXPECT_EQ(tree.find(std::string_view{"charlie"}), &c);
    EXPECT_EQ(std::as_const(tree).find(std::string_view{"alpha"}), &a);
    EXPECT_EQ(tree.find(std::string_view{"bravo"}), nullptr);
    EXPECT_TRUE(tree.contains(std::string_view{"echo"}));
    EXPECT_FALSE(tree.contains(std::string_view{"delta"}));

    EXPECT_EQ(tree.lower_bound(std::string_view{"bravo"})->name, "charlie");
    EXPECT_EQ(tree.lower_bound(std::string_view{"charlie"})->name, "charlie");
    EXPECT_EQ(tree.lower_bound(std::string_view{"zeta"}), tree.end());

    EXPECT_EQ(tree.upper_bound(std::string_view{"alpha"})->name, "charlie");
    EXPECT_EQ(tree.upper_bound(std::string_view{"charlie"})->name, "echo");
    EXPECT_EQ(tree.upper_bound(std::string_view{"echo"}), tree.end());

    tree.clear();
}

TEST(RbTreeTest, DualTreeMembership) {
    DualRbNode::FirstTree t1;
    DualRbNode::SecondTree t2;

    DualRbNode a{1, 30};
    DualRbNode b{2, 10};
    DualRbNode c{3, 20};

    ASSERT_TRUE(t1.insert(&a));
    ASSERT_TRUE(t1.insert(&b));
    ASSERT_TRUE(t1.insert(&c));

    ASSERT_TRUE(t2.insert(&a));
    ASSERT_TRUE(t2.insert(&b));
    ASSERT_TRUE(t2.insert(&c));

    EXPECT_TRUE(a.in_first());
    EXPECT_TRUE(a.in_second());
    EXPECT_EQ(t1.front(), &a);
    EXPECT_EQ(t2.front(), &b);

    t1.erase(&b);
    EXPECT_FALSE(b.in_first());
    EXPECT_TRUE(b.in_second());
    EXPECT_EQ(t1.size(), size_t{2});
    EXPECT_EQ(t2.size(), size_t{3});
    EXPECT_EQ(t2.find(10), &b);

    EXPECT_TRUE(t1.verify_invariants());
    EXPECT_TRUE(t2.verify_invariants());

    t1.clear();
    t2.clear();
}

TEST(RbTreeTest, ContractDeathTests) {
    ItemTree tree;
    Item a{.key = 1};
    Item b{.key = 2};

    EXPECT_DEATH((void)tree.insert(nullptr), "nullptr");
    EXPECT_DEATH(tree.erase(&a), "empty tree");

    ASSERT_TRUE(tree.insert(&a));
    EXPECT_DEATH((void)tree.insert(&a), "already linked");
    EXPECT_DEATH(tree.erase(&b), "not linked");
    EXPECT_DEATH((void)tree.erase(tree.end()), "end");

    tree.clear();
}

}  // namespace
