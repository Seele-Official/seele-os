#pragma once

// Intrusive red-black tree with parent+color packed into a single pointer via
// `PointerTagPair` (3 pointers per node, 4 pointers per tree header).
//
// - IntrusiveRbTree<T, KeyOfValue, Member = &T::rb_node, Compare = RbLess>:
//   non-owning, zero-allocation, trivially destructible (safe in static
//   storage). Elements embed an `IntrusiveRbNode<T>` member—named `rb_node` by
//   default, or passed explicitly as `Member` when an object participates in
//   multiple trees at once.
// - Unique keys: `insert()` returns `false` on equivalent keys without linking
//   the node. Heterogeneous lookup (`find`, `contains`, `lower_bound`,
//   `upper_bound`) accepts any key type comparable with `KeyOfValue`.
// - Caches both `m_leftmost` and `m_rightmost`, so `begin()`, `front()`,
//   `back()`, and `--end()` are O(1).
// - Uses `RbLess` instead of `std::less<>` because `<functional>` is
//   unavailable in freestanding RV64 libstdc++.
//
// Non-copyable, non-movable, and unsynchronized (callers provide external
// locking). Iterators are bidirectional; insertion/removal invalidates only
// iterators to removed nodes.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <source_location>
#include <type_traits>
#include <utility>

#include "util/assert.h"
#include "util/pointer_tag_pair.h"

namespace rbtree_detail {

// Encoding invariant: `Red == 0` so an unlinked node `(nullptr, Red)` is
// all-zero bytes (safe for `constinit` / BSS), while a linked root is always
// `(nullptr, Black)` (raw value 1) and every non-root node has a non-null
// parent. Thus `is_linked()` distinguishes linked vs unlinked with zero extra
// bits.
enum class RbColor : uint8_t {
    Red = 0,
    Black = 1,
};

}  // namespace rbtree_detail

// Freestanding transparent strict-weak comparator replacing `std::less<>`.
// Pointers are compared as `std::uintptr_t` to guarantee a total order.
struct RbLess {
    using is_transparent = void;

    template <typename Lhs, typename Rhs>
    [[nodiscard]] constexpr bool operator() (const Lhs& lhs, const Rhs& rhs) const noexcept {
        if constexpr(std::is_pointer_v<Lhs> && std::is_pointer_v<Rhs>) {
            return reinterpret_cast<std::uintptr_t>(lhs) < reinterpret_cast<std::uintptr_t>(rhs);
        } else {
            return lhs < rhs;
        }
    }
};

// Embedded hook allowing an object to participate in one or more
// `IntrusiveRbTree` instances without `offsetof` or pointer casts.
template <typename T>
class IntrusiveRbNode {
    template <typename U, typename KeyOfValue, IntrusiveRbNode<U> U::* Member, typename Compare>
    friend class IntrusiveRbTree;

    using parent_color_type = PointerTagPair<T*, 1, rbtree_detail::RbColor>;

public:
    [[nodiscard]] constexpr bool is_linked() const noexcept {
        return m_parent_color != parent_color_type{};
    }

private:
    parent_color_type m_parent_color{};
    T* m_left = nullptr;
    T* m_right = nullptr;
};

// Non-owning intrusive red-black tree with unique keys. Caller owns node
// lifetimes; destroying a non-empty tree leaves nodes linked.
template <typename T,
          typename KeyOfValue,
          IntrusiveRbNode<T> T::* Member = &T::rb_node,
          typename Compare = RbLess>
class IntrusiveRbTree {
    static_assert(Member != nullptr, "IntrusiveRbTree: member node pointer must not be null");

private:
    using Color = rbtree_detail::RbColor;

    template <bool IsConst>
    using tree_pointer = std::conditional_t<IsConst, const IntrusiveRbTree*, IntrusiveRbTree*>;
    template <bool IsConst>
    using node_pointer = std::conditional_t<IsConst, const T*, T*>;

public:
    using value_type = T;
    using key_extractor = KeyOfValue;
    using key_compare = Compare;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using const_pointer = const T*;

    template <bool IsConst>
    class Iterator {
        friend class IntrusiveRbTree;
        template <bool OtherIsConst>
        friend class Iterator;

    public:
        using iterator_category = std::bidirectional_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = std::conditional_t<IsConst, const T*, T*>;
        using reference = std::conditional_t<IsConst, const T&, T&>;

        Iterator() noexcept = default;

        template <bool OtherIsConst>
            requires (IsConst && !OtherIsConst)
        Iterator(const Iterator<OtherIsConst>& other) noexcept :
            m_tree(other.m_tree), m_node(other.m_node) {}

        [[nodiscard]] reference operator* () const noexcept {
            return *m_node;
        }

        [[nodiscard]] pointer operator->() const noexcept {
            return m_node;
        }

        Iterator& operator++ () noexcept {
            SEELE_DASSERT(m_node != nullptr, "IntrusiveRbTree: ++ past end()");
            m_node = IntrusiveRbTree::template next_node<IsConst>(m_node);
            return *this;
        }

        Iterator operator++ (int) noexcept {
            Iterator old = *this;
            ++*this;
            return old;
        }

        Iterator& operator-- () noexcept {
            SEELE_DASSERT(m_tree != nullptr, "IntrusiveRbTree: -- on a default iterator");
            SEELE_DASSERT(!m_tree->empty(), "IntrusiveRbTree: -- on an empty tree");
            m_node = m_node == nullptr ? m_tree->m_rightmost
                                       : IntrusiveRbTree::template prev_node<IsConst>(m_node);
            return *this;
        }

        Iterator operator-- (int) noexcept {
            Iterator old = *this;
            --*this;
            return old;
        }

        template <bool OtherIsConst>
        [[nodiscard]] bool operator== (const Iterator<OtherIsConst>& other) const noexcept {
            return m_tree == other.m_tree && m_node == other.m_node;
        }

        template <bool OtherIsConst>
        [[nodiscard]] bool operator!= (const Iterator<OtherIsConst>& other) const noexcept {
            return m_tree != other.m_tree || m_node != other.m_node;
        }

    private:
        Iterator(tree_pointer<IsConst> tree, node_pointer<IsConst> node) noexcept :
            m_tree(tree), m_node(node) {}

        tree_pointer<IsConst> m_tree = nullptr;
        node_pointer<IsConst> m_node = nullptr;
    };

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    constexpr IntrusiveRbTree() noexcept = default;

    constexpr explicit IntrusiveRbTree(KeyOfValue key_of, Compare comp = Compare{}) noexcept :
        m_key_of(std::move(key_of)), m_comp(std::move(comp)) {}

    // Nodes belong to the caller, so destruction does not unlink them.
    ~IntrusiveRbTree() noexcept = default;

    IntrusiveRbTree(const IntrusiveRbTree&) = delete;
    IntrusiveRbTree& operator= (const IntrusiveRbTree&) = delete;
    IntrusiveRbTree(IntrusiveRbTree&&) = delete;
    IntrusiveRbTree& operator= (IntrusiveRbTree&&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return m_root == nullptr;
    }

    [[nodiscard]] size_type size() const noexcept {
        return m_size;
    }

    // Smallest / largest node in O(1), or nullptr when empty.
    [[nodiscard]] pointer front() noexcept {
        return m_leftmost;
    }

    [[nodiscard]] const_pointer front() const noexcept {
        return m_leftmost;
    }

    [[nodiscard]] pointer back() noexcept {
        return m_rightmost;
    }

    [[nodiscard]] const_pointer back() const noexcept {
        return m_rightmost;
    }

    [[nodiscard]] iterator begin() noexcept {
        return iterator{this, m_leftmost};
    }

    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator{this, m_leftmost};
    }

    [[nodiscard]] const_iterator cbegin() const noexcept {
        return const_iterator{this, m_leftmost};
    }

    [[nodiscard]] iterator end() noexcept {
        return iterator{this, nullptr};
    }

    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator{this, nullptr};
    }

    [[nodiscard]] const_iterator cend() const noexcept {
        return const_iterator{this, nullptr};
    }

    // Build an iterator to an already-linked node in O(1).
    [[nodiscard]] iterator iterator_to(T* node) noexcept {
        SEELE_ASSERT(node != nullptr, "IntrusiveRbTree::iterator_to(nullptr)");
        require_linked(node);
        return iterator{this, node};
    }

    [[nodiscard]] const_iterator iterator_to(const T* node) const noexcept {
        SEELE_ASSERT(node != nullptr, "IntrusiveRbTree::iterator_to(nullptr)");
        require_linked(node);
        return const_iterator{this, node};
    }

    // Insert an unlinked non-null `node`. Returns `true` on success, or `false`
    // if an equivalent key is already present (leaving `node` unlinked).
    // Asserts on null or already-linked nodes.
    [[nodiscard]] bool insert(T* node) noexcept {
        SEELE_ASSERT(node != nullptr, "IntrusiveRbTree::insert(nullptr)");
        require_unlinked(node);

        decltype(auto) new_key = m_key_of(*node);
        T* p = nullptr;
        T* cur = m_root;
        bool insert_left = false;

        while(cur != nullptr) {
            p = cur;
            decltype(auto) cur_key = m_key_of(*cur);
            if(m_comp(new_key, cur_key)) {
                insert_left = true;
                cur = left(cur);
            } else if(m_comp(cur_key, new_key)) {
                insert_left = false;
                cur = right(cur);
            } else {
                return false;
            }
        }

        set_left(node, nullptr);
        set_right(node, nullptr);
        set_parent_and_color(node, p, p == nullptr ? Color::Black : Color::Red);

        if(p == nullptr) {
            m_root = node;
            m_leftmost = node;
            m_rightmost = node;
        } else if(insert_left) {
            set_left(p, node);
            if(p == m_leftmost) {
                m_leftmost = node;
            }
        } else {
            set_right(p, node);
            if(p == m_rightmost) {
                m_rightmost = node;
            }
        }

        ++m_size;
        if(p != nullptr) {
            insert_fixup(node);
        }
        return true;
    }

    // Unlink `node` (must belong to this tree); nullptr is a no-op.
    void erase(T* node) noexcept {
        if(node == nullptr) {
            return;
        }
        SEELE_ASSERT(!empty(), "IntrusiveRbTree::erase on an empty tree");
        require_linked(node);

        if(node == m_leftmost) {
            m_leftmost = next_node<false>(node);
        }
        if(node == m_rightmost) {
            m_rightmost = prev_node<false>(node);
        }

        Color removed_color = color(node);
        T* fix_child = nullptr;
        T* fix_parent = nullptr;

        if(left(node) == nullptr) {
            fix_child = right(node);
            fix_parent = parent(node);
            transplant(node, fix_child);
        } else if(right(node) == nullptr) {
            fix_child = left(node);
            fix_parent = parent(node);
            transplant(node, fix_child);
        } else {
            T* succ = subtree_min<false>(right(node));
            removed_color = color(succ);
            fix_child = right(succ);

            if(parent(succ) == node) {
                fix_parent = succ;
            } else {
                fix_parent = parent(succ);
                transplant(succ, fix_child);
                set_right(succ, right(node));
                set_parent(right(succ), succ);
            }

            transplant(node, succ);
            set_left(succ, left(node));
            set_parent(left(succ), succ);
            set_color(succ, color(node));
        }

        reset_node(node);
        --m_size;

        if(removed_color == Color::Black) {
            erase_fixup(fix_child, fix_parent);
        }
    }

    // Unlink the node at `pos` and return an iterator to the next element.
    iterator erase(iterator pos) noexcept {
        SEELE_ASSERT(pos.m_tree == this, "IntrusiveRbTree::erase with iterator from another tree");
        SEELE_ASSERT(pos.m_node != nullptr, "IntrusiveRbTree::erase(end())");
        T* next = next_node<false>(pos.m_node);
        erase(pos.m_node);
        return iterator{this, next};
    }

    // Unlink and return the smallest / largest node, or nullptr when empty.
    [[nodiscard]] T* pop_front() noexcept {
        if(empty()) {
            return nullptr;
        }
        T* node = m_leftmost;
        erase(node);
        return node;
    }

    [[nodiscard]] T* pop_back() noexcept {
        if(empty()) {
            return nullptr;
        }
        T* node = m_rightmost;
        erase(node);
        return node;
    }

    // Unlink every node iteratively (no recursion) without destroying them.
    void clear() noexcept {
        T* cur = m_root;
        while(cur != nullptr) {
            if(left(cur) != nullptr) {
                cur = left(cur);
            } else if(right(cur) != nullptr) {
                cur = right(cur);
            } else {
                T* p = parent(cur);
                if(p != nullptr) {
                    if(left(p) == cur) {
                        set_left(p, nullptr);
                    } else {
                        set_right(p, nullptr);
                    }
                }
                reset_node(cur);
                cur = p;
            }
        }
        m_root = nullptr;
        m_leftmost = nullptr;
        m_rightmost = nullptr;
        m_size = 0;
    }

    // Heterogeneous lookup.
    template <typename Key>
    [[nodiscard]] pointer find(const Key& key) noexcept {
        return find_node<false>(m_root, key);
    }

    template <typename Key>
    [[nodiscard]] const_pointer find(const Key& key) const noexcept {
        return find_node<true>(m_root, key);
    }

    template <typename Key>
    [[nodiscard]] bool contains(const Key& key) const noexcept {
        return find(key) != nullptr;
    }

    template <typename Key>
    [[nodiscard]] iterator lower_bound(const Key& key) noexcept {
        return iterator{this, lower_bound_node<false>(m_root, key)};
    }

    template <typename Key>
    [[nodiscard]] const_iterator lower_bound(const Key& key) const noexcept {
        return const_iterator{this, lower_bound_node<true>(m_root, key)};
    }

    template <typename Key>
    [[nodiscard]] iterator upper_bound(const Key& key) noexcept {
        return iterator{this, upper_bound_node<false>(m_root, key)};
    }

    template <typename Key>
    [[nodiscard]] const_iterator upper_bound(const Key& key) const noexcept {
        return const_iterator{this, upper_bound_node<true>(m_root, key)};
    }

    // O(N) iterative checker for all 5 red-black invariants, parent back-links,
    // strict BST ordering, exact `m_size`, and exact `m_leftmost`/`m_rightmost`.
    // Intended for tests and diagnostics.
    [[nodiscard]] bool verify_invariants() const noexcept {
        if(m_root == nullptr) {
            return m_leftmost == nullptr && m_rightmost == nullptr && m_size == 0;
        }
        if(parent(m_root) != nullptr || color(m_root) != Color::Black) {
            return false;
        }

        const T* cur = m_root;
        const T* prev = nullptr;
        const T* last_visited = nullptr;
        const T* expected_leftmost = nullptr;
        const T* expected_rightmost = nullptr;
        size_type visited = 0;
        size_type black_depth = 1;
        size_type expected_black_height = 0;
        bool have_black_height = false;

        // Bound iterations so a corrupted cycle returns false instead of looping.
        const size_type max_steps = m_size * 3 + 8;
        size_type steps = 0;

        auto check_nil_depth = [&]() noexcept -> bool {
            if(!have_black_height) {
                expected_black_height = black_depth;
                have_black_height = true;
                return true;
            }
            return black_depth == expected_black_height;
        };

        while(cur != nullptr) {
            if(++steps > max_steps) {
                return false;
            }

            const T* p = parent(cur);
            const T* l = left(cur);
            const T* r = right(cur);

            if(prev == p) {
                // First visit to `cur` descending from its parent.
                if(cur != m_root && !cur_is_linked(cur)) {
                    return false;
                }
                if(cur == m_root && !cur_is_linked(cur)) {
                    return false;
                }
                if(color(cur) == Color::Red &&
                   (node_color(l) == Color::Red || node_color(r) == Color::Red)) {
                    return false;
                }
                if(l != nullptr) {
                    if(parent(l) != cur) {
                        return false;
                    }
                    prev = cur;
                    cur = l;
                    if(color(cur) == Color::Black) {
                        ++black_depth;
                    }
                    continue;
                }
                if(!check_nil_depth()) {
                    return false;
                }
            }

            if(prev == p || prev == l) {
                // In-order visit to `cur`.
                ++visited;
                if(expected_leftmost == nullptr) {
                    expected_leftmost = cur;
                }
                expected_rightmost = cur;
                if(last_visited != nullptr && !m_comp(m_key_of(*last_visited), m_key_of(*cur))) {
                    return false;
                }
                last_visited = cur;

                if(r != nullptr) {
                    if(parent(r) != cur) {
                        return false;
                    }
                    prev = cur;
                    cur = r;
                    if(color(cur) == Color::Black) {
                        ++black_depth;
                    }
                    continue;
                }
                if(!check_nil_depth()) {
                    return false;
                }
            } else if(prev != r) {
                return false;
            }

            // Ascending back to parent.
            if(color(cur) == Color::Black) {
                --black_depth;
            }
            prev = cur;
            cur = p;
        }

        return visited == m_size && black_depth == 0 && m_leftmost == expected_leftmost &&
               m_rightmost == expected_rightmost;
    }

private:
    [[nodiscard]] static constexpr IntrusiveRbNode<T>& link(T* node) noexcept {
        return node->*Member;
    }

    [[nodiscard]] static constexpr const IntrusiveRbNode<T>& link(const T* node) noexcept {
        return node->*Member;
    }

    [[nodiscard]] static bool cur_is_linked(const T* node) noexcept {
        return link(node).is_linked();
    }

    static void
        require_unlinked(const T* node,
                         std::source_location location = std::source_location::current()) noexcept {
        SEELE_ASSERT_AT(location, !cur_is_linked(node), "IntrusiveRbTree: node is already linked");
    }

    static void
        require_linked(const T* node,
                       std::source_location location = std::source_location::current()) noexcept {
        SEELE_ASSERT_AT(location, cur_is_linked(node), "IntrusiveRbTree: node is not linked");
    }

    [[nodiscard]] static T* parent(T* node) noexcept {
        return link(node).m_parent_color.pointer();
    }

    [[nodiscard]] static const T* parent(const T* node) noexcept {
        return link(node).m_parent_color.pointer();
    }

    [[nodiscard]] static Color color(const T* node) noexcept {
        return link(node).m_parent_color.tag();
    }

    [[nodiscard]] static Color node_color(const T* node) noexcept {
        return node == nullptr ? Color::Black : color(node);
    }

    [[nodiscard]] static T* left(T* node) noexcept {
        return link(node).m_left;
    }

    [[nodiscard]] static const T* left(const T* node) noexcept {
        return link(node).m_left;
    }

    [[nodiscard]] static T* right(T* node) noexcept {
        return link(node).m_right;
    }

    [[nodiscard]] static const T* right(const T* node) noexcept {
        return link(node).m_right;
    }

    static void set_parent(T* node, T* p) noexcept {
        link(node).m_parent_color.set_pointer(p);
    }

    static void set_color(T* node, Color c) noexcept {
        link(node).m_parent_color.set_tag(c);
    }

    static void set_parent_and_color(T* node, T* p, Color c) noexcept {
        link(node).m_parent_color = typename IntrusiveRbNode<T>::parent_color_type{p, c};
    }

    static void set_left(T* node, T* l) noexcept {
        link(node).m_left = l;
    }

    static void set_right(T* node, T* r) noexcept {
        link(node).m_right = r;
    }

    static void reset_node(T* node) noexcept {
        link(node).m_parent_color = typename IntrusiveRbNode<T>::parent_color_type{};
        link(node).m_left = nullptr;
        link(node).m_right = nullptr;
    }

    template <bool IsConst>
    [[nodiscard]] static node_pointer<IsConst> subtree_min(node_pointer<IsConst> node) noexcept {
        while(left(node) != nullptr) {
            node = left(node);
        }
        return node;
    }

    template <bool IsConst>
    [[nodiscard]] static node_pointer<IsConst> subtree_max(node_pointer<IsConst> node) noexcept {
        while(right(node) != nullptr) {
            node = right(node);
        }
        return node;
    }

    template <bool IsConst>
    [[nodiscard]] static node_pointer<IsConst> next_node(node_pointer<IsConst> node) noexcept {
        if(right(node) != nullptr) {
            return subtree_min<IsConst>(right(node));
        }
        node_pointer<IsConst> p = parent(node);
        while(p != nullptr && node == right(p)) {
            node = p;
            p = parent(p);
        }
        return p;
    }

    template <bool IsConst>
    [[nodiscard]] static node_pointer<IsConst> prev_node(node_pointer<IsConst> node) noexcept {
        if(left(node) != nullptr) {
            return subtree_max<IsConst>(left(node));
        }
        node_pointer<IsConst> p = parent(node);
        while(p != nullptr && node == left(p)) {
            node = p;
            p = parent(p);
        }
        return p;
    }

    template <bool IsConst, typename Key>
    [[nodiscard]] node_pointer<IsConst> find_node(node_pointer<IsConst> cur,
                                                  const Key& key) const noexcept {
        while(cur != nullptr) {
            decltype(auto) cur_key = m_key_of(*cur);
            if(m_comp(key, cur_key)) {
                cur = left(cur);
            } else if(m_comp(cur_key, key)) {
                cur = right(cur);
            } else {
                return cur;
            }
        }
        return nullptr;
    }

    template <bool IsConst, typename Key>
    [[nodiscard]] node_pointer<IsConst> lower_bound_node(node_pointer<IsConst> cur,
                                                         const Key& key) const noexcept {
        node_pointer<IsConst> result = nullptr;
        while(cur != nullptr) {
            if(!m_comp(m_key_of(*cur), key)) {
                result = cur;
                cur = left(cur);
            } else {
                cur = right(cur);
            }
        }
        return result;
    }

    template <bool IsConst, typename Key>
    [[nodiscard]] node_pointer<IsConst> upper_bound_node(node_pointer<IsConst> cur,
                                                         const Key& key) const noexcept {
        node_pointer<IsConst> result = nullptr;
        while(cur != nullptr) {
            if(m_comp(key, m_key_of(*cur))) {
                result = cur;
                cur = left(cur);
            } else {
                cur = right(cur);
            }
        }
        return result;
    }

    void rotate_left(T* x) noexcept {
        T* y = right(x);
        T* y_left = left(y);
        set_right(x, y_left);
        if(y_left != nullptr) {
            set_parent(y_left, x);
        }

        T* x_parent = parent(x);
        set_parent(y, x_parent);
        if(x_parent == nullptr) {
            m_root = y;
        } else if(x == left(x_parent)) {
            set_left(x_parent, y);
        } else {
            set_right(x_parent, y);
        }

        set_left(y, x);
        set_parent(x, y);
    }

    void rotate_right(T* x) noexcept {
        T* y = left(x);
        T* y_right = right(y);
        set_left(x, y_right);
        if(y_right != nullptr) {
            set_parent(y_right, x);
        }

        T* x_parent = parent(x);
        set_parent(y, x_parent);
        if(x_parent == nullptr) {
            m_root = y;
        } else if(x == right(x_parent)) {
            set_right(x_parent, y);
        } else {
            set_left(x_parent, y);
        }

        set_right(y, x);
        set_parent(x, y);
    }

    void transplant(T* u, T* v) noexcept {
        T* u_parent = parent(u);
        if(u_parent == nullptr) {
            m_root = v;
        } else if(u == left(u_parent)) {
            set_left(u_parent, v);
        } else {
            set_right(u_parent, v);
        }
        if(v != nullptr) {
            set_parent(v, u_parent);
        }
    }

    void insert_fixup(T* z) noexcept {
        while(z != m_root && color(parent(z)) == Color::Red) {
            T* p = parent(z);
            T* g = parent(p);
            if(p == left(g)) {
                T* uncle = right(g);
                if(node_color(uncle) == Color::Red) {
                    set_color(p, Color::Black);
                    set_color(uncle, Color::Black);
                    set_color(g, Color::Red);
                    z = g;
                } else {
                    if(z == right(p)) {
                        z = p;
                        rotate_left(z);
                        p = parent(z);
                        g = parent(p);
                    }
                    set_color(p, Color::Black);
                    set_color(g, Color::Red);
                    rotate_right(g);
                }
            } else {
                T* uncle = left(g);
                if(node_color(uncle) == Color::Red) {
                    set_color(p, Color::Black);
                    set_color(uncle, Color::Black);
                    set_color(g, Color::Red);
                    z = g;
                } else {
                    if(z == left(p)) {
                        z = p;
                        rotate_right(z);
                        p = parent(z);
                        g = parent(p);
                    }
                    set_color(p, Color::Black);
                    set_color(g, Color::Red);
                    rotate_left(g);
                }
            }
        }
        set_color(m_root, Color::Black);
    }

    void erase_fixup(T* x, T* x_parent) noexcept {
        while(x != m_root && node_color(x) == Color::Black) {
            if(x == left(x_parent)) {
                T* w = right(x_parent);
                if(node_color(w) == Color::Red) {
                    set_color(w, Color::Black);
                    set_color(x_parent, Color::Red);
                    rotate_left(x_parent);
                    w = right(x_parent);
                }
                if(node_color(left(w)) == Color::Black && node_color(right(w)) == Color::Black) {
                    set_color(w, Color::Red);
                    x = x_parent;
                    x_parent = parent(x);
                } else {
                    if(node_color(right(w)) == Color::Black) {
                        set_color(left(w), Color::Black);
                        set_color(w, Color::Red);
                        rotate_right(w);
                        w = right(x_parent);
                    }
                    set_color(w, color(x_parent));
                    set_color(x_parent, Color::Black);
                    set_color(right(w), Color::Black);
                    rotate_left(x_parent);
                    x = m_root;
                }
            } else {
                T* w = left(x_parent);
                if(node_color(w) == Color::Red) {
                    set_color(w, Color::Black);
                    set_color(x_parent, Color::Red);
                    rotate_right(x_parent);
                    w = left(x_parent);
                }
                if(node_color(right(w)) == Color::Black && node_color(left(w)) == Color::Black) {
                    set_color(w, Color::Red);
                    x = x_parent;
                    x_parent = parent(x);
                } else {
                    if(node_color(left(w)) == Color::Black) {
                        set_color(right(w), Color::Black);
                        set_color(w, Color::Red);
                        rotate_left(w);
                        w = left(x_parent);
                    }
                    set_color(w, color(x_parent));
                    set_color(x_parent, Color::Black);
                    set_color(left(w), Color::Black);
                    rotate_right(x_parent);
                    x = m_root;
                }
            }
        }
        if(x != nullptr) {
            set_color(x, Color::Black);
        }
    }

    [[no_unique_address]] KeyOfValue m_key_of{};
    [[no_unique_address]] Compare m_comp{};
    T* m_root = nullptr;
    T* m_leftmost = nullptr;
    T* m_rightmost = nullptr;
    size_type m_size = 0;
};
