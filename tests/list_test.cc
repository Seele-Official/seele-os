#include <cstddef>
#include <type_traits>
#include <vector>

#include "util/list.h"
#include <gtest/gtest.h>

namespace {

struct item {
    IntrusiveLink<item> node{};
    int id = 0;
};

static_assert(std::is_trivially_copyable_v<IntrusiveLink<item>>);
static_assert(std::is_trivially_destructible_v<IntrusiveLink<item>>);

TEST(ListTest, IntrusiveOperationsAndIterators) {
    IntrusiveList<item> list;
    item a{.id = 1};
    item b{.id = 2};
    item c{.id = 3};
    item d{.id = 4};

    EXPECT_TRUE(list.empty());
    EXPECT_EQ(list.size(), size_t{0});

    list.push_back(&b);
    list.push_front(&a);
    list.insert_after(&b, &d);
    list.insert_before(&d, &c);
    EXPECT_EQ(list.size(), size_t{4});

    std::vector<int> forward;
    for(const item& elem: list) {
        forward.push_back(elem.id);
    }
    ASSERT_EQ(forward.size(), size_t{4});
    EXPECT_EQ(forward[0], 1);
    EXPECT_EQ(forward[1], 2);
    EXPECT_EQ(forward[2], 3);
    EXPECT_EQ(forward[3], 4);

    std::vector<int> backward;
    for(auto it = list.cend(); it != list.cbegin();) {
        --it;
        backward.push_back(it->id);
    }
    ASSERT_EQ(backward.size(), size_t{4});
    EXPECT_EQ(backward[0], 4);
    EXPECT_EQ(backward[3], 1);

    EXPECT_DEATH(list.push_back(&b), "node is already linked");

    list.erase(&a);
    EXPECT_EQ(list.front(), &b);
    EXPECT_FALSE(a.node.is_linked());

    EXPECT_EQ(list.pop_back(), &d);
    list.clear();
    EXPECT_TRUE(list.empty());
    EXPECT_FALSE(b.node.is_linked());
    EXPECT_FALSE(c.node.is_linked());
}

class DualNode {
public:
    explicit DualNode(int id) noexcept : m_id(id) {}

    [[nodiscard]] int id() const noexcept {
        return m_id;
    }

    [[nodiscard]] bool in_primary() const noexcept {
        return m_primary.is_linked();
    }

    [[nodiscard]] bool in_secondary() const noexcept {
        return m_secondary.is_linked();
    }

private:
    int m_id;
    IntrusiveLink<DualNode> m_primary{};
    IntrusiveLink<DualNode> m_secondary{};

public:
    using PrimaryList = IntrusiveList<DualNode, &DualNode::m_primary>;
    using SecondaryList = IntrusiveList<DualNode, &DualNode::m_secondary>;
};

static_assert(std::is_trivially_destructible_v<DualNode::PrimaryList>);
static_assert(std::is_trivially_destructible_v<DualNode::SecondaryList>);

TEST(ListTest, ExplicitMemberDualMembership) {
    DualNode::PrimaryList primary;
    DualNode::SecondaryList secondary;

    DualNode a{1};
    DualNode b{2};
    DualNode c{3};

    EXPECT_FALSE(a.in_primary());
    EXPECT_FALSE(a.in_secondary());

    primary.push_back(&a);
    primary.push_back(&b);
    primary.push_back(&c);

    // Link in reverse order on the second list simultaneously.
    secondary.push_back(&c);
    secondary.push_back(&b);
    secondary.push_back(&a);

    EXPECT_TRUE(a.in_primary());
    EXPECT_TRUE(a.in_secondary());
    EXPECT_EQ(primary.size(), size_t{3});
    EXPECT_EQ(secondary.size(), size_t{3});

    // Erasing from primary must not disturb secondary.
    primary.erase(&b);
    EXPECT_FALSE(b.in_primary());
    EXPECT_TRUE(b.in_secondary());
    EXPECT_EQ(primary.size(), size_t{2});
    EXPECT_EQ(secondary.size(), size_t{3});

    std::vector<int> p_ids;
    for(const DualNode& n: primary) {
        p_ids.push_back(n.id());
    }
    EXPECT_EQ(p_ids, (std::vector<int>{1, 3}));

    std::vector<int> s_ids;
    for(const DualNode& n: secondary) {
        s_ids.push_back(n.id());
    }
    EXPECT_EQ(s_ids, (std::vector<int>{3, 2, 1}));

    EXPECT_DEATH(secondary.push_back(&b), "node is already linked");

    primary.clear();
    secondary.clear();
    EXPECT_FALSE(a.in_primary());
    EXPECT_FALSE(a.in_secondary());
    EXPECT_FALSE(b.in_secondary());
    EXPECT_FALSE(c.in_primary());
    EXPECT_FALSE(c.in_secondary());
}

}  // namespace
