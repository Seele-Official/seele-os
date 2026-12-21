#pragma once

// Intrusive circular doubly linked list (O(1) push/pop/erase).
//
// - IntrusiveList<T, Member = &T::node>: non-owning, zero-allocation, trivially
//   destructible (safe in static storage). Elements embed an `IntrusiveLink<T>`
//   member—named `node` by default, or passed explicitly as
//   `IntrusiveList<T, &T::hook>` when an object participates in multiple lists
//   at once. Pointer-based API returns nullptr when empty.
//
// Non-copyable, non-movable, and unsynchronized (callers provide external
// locking). Iterators are bidirectional; insertion/removal invalidates only
// iterators to removed nodes.

#include <concepts>
#include <cstddef>
#include <iterator>
#include <source_location>

#include "util/assert.h"

// Embedded link pair allowing an object to participate in one or more
// IntrusiveLists without offsetof or pointer casts.
template <typename T>
struct IntrusiveLink {
    T* next = nullptr;
    T* prev = nullptr;

    [[nodiscard]] constexpr bool is_linked() const noexcept {
        return this->next != nullptr;
    }
};

// Matches types exposing the default `IntrusiveLink<T> node` member hook.
template <typename T>
concept intrusive_node =
    requires(T& value) { requires std::same_as<decltype(value.node), IntrusiveLink<T>>; };

// Non-owning circular doubly linked list with no sentinel object (`m_head ==
// nullptr` when empty; unlinked nodes have null links). Caller owns node
// lifetimes; destroying a non-empty list leaves nodes linked.
template <typename T, IntrusiveLink<T> T::* Member = &T::node>
class IntrusiveList {
    static_assert(Member != nullptr, "IntrusiveList: member link pointer must not be null");

private:
    template <bool IsConst>
    using list_pointer = std::conditional_t<IsConst, const IntrusiveList*, IntrusiveList*>;
    template <bool IsConst>
    using node_pointer = std::conditional_t<IsConst, const T*, T*>;

public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using const_pointer = const T*;

    // One iterator shape for both the mutable and const case; IsConst only
    // changes what dereferencing and arrow return. A mutable iterator converts
    // to a const one, never the other way around.
    template <bool IsConst>
    class Iterator {
        // The enclosing list builds iterators from (list, node) and the
        // conversion constructor reads the other specialization's fields.
        friend class IntrusiveList;
        template <bool OtherIsConst>
        friend class Iterator;

    public:
        using iterator_category = std::bidirectional_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = std::conditional_t<IsConst, const T*, T*>;
        using reference = std::conditional_t<IsConst, const T&, T&>;

        // A default iterator compares equal to any other default iterator and
        // must not be dereferenced; there is deliberately no list to fall back
        // to, so both its list and its node are null.
        Iterator() noexcept = default;

        template <bool OtherIsConst>
            requires (IsConst && !OtherIsConst)
        Iterator(const Iterator<OtherIsConst>& other) noexcept :
            m_list(other.m_list), m_node(other.m_node) {}

        [[nodiscard]] reference operator* () const noexcept {
            return *m_node;
        }

        [[nodiscard]] pointer operator->() const noexcept {
            return m_node;
        }

        // The ring wraps at the head, so stepping past the last element becomes
        // end() rather than returning to begin(). A null node is a caller bug;
        // it is checked only in the Debug build because this is the hot loop of
        // every traversal.
        Iterator& operator++ () noexcept {
            SEELE_DASSERT(m_node != nullptr, "IntrusiveList: ++ past end()");
            m_node = link(m_node).next;
            if(m_node == m_list->m_head) {
                m_node = nullptr;
            }
            return *this;
        }

        Iterator operator++ (int) noexcept {
            Iterator old = *this;
            ++*this;
            return old;
        }

        // Decrementing end() needs the list to find the last element; every
        // other decrement just follows prev. Stepping back from begin() is the
        // same caller bug it is for a standard container (it would name the last
        // element here), so only the empty-list case is checked.
        Iterator& operator-- () noexcept {
            SEELE_DASSERT(m_list != nullptr, "IntrusiveList: -- on a default iterator");
            SEELE_DASSERT(!m_list->empty(), "IntrusiveList: -- on an empty list");
            m_node = m_node == nullptr ? link(m_list->m_head).prev : link(m_node).prev;
            return *this;
        }

        Iterator operator-- (int) noexcept {
            Iterator old = *this;
            --*this;
            return old;
        }

        // Compare the list as well as the node: two end() iterators from
        // different lists are not the same position, and a default iterator is
        // not the end() of an empty list. Mixed comparisons are intentionally
        // allowed, so a const_iterator and an iterator into the same list can
        // name the same node without the caller converting on one side.
        template <bool OtherIsConst>
        [[nodiscard]] bool operator== (const Iterator<OtherIsConst>& other) const noexcept {
            return m_list == other.m_list && m_node == other.m_node;
        }

        template <bool OtherIsConst>
        [[nodiscard]] bool operator!= (const Iterator<OtherIsConst>& other) const noexcept {
            return m_list != other.m_list || m_node != other.m_node;
        }

    private:
        Iterator(list_pointer<IsConst> list, node_pointer<IsConst> node) noexcept :
            m_list(list), m_node(node) {}

        list_pointer<IsConst> m_list = nullptr;
        node_pointer<IsConst> m_node = nullptr;
    };

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    constexpr IntrusiveList() noexcept = default;

    // Nodes belong to the caller, so destruction does not unlink them; see the
    // type comment. This keeps the type usable in static storage.
    ~IntrusiveList() noexcept = default;

    IntrusiveList(const IntrusiveList&) = delete;
    IntrusiveList& operator= (const IntrusiveList&) = delete;
    IntrusiveList(IntrusiveList&&) = delete;
    IntrusiveList& operator= (IntrusiveList&&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return m_head == nullptr;
    }

    [[nodiscard]] size_type size() const noexcept {
        return m_size;
    }

    // First/last node, or nullptr when empty.
    [[nodiscard]] pointer front() noexcept {
        return m_head;
    }

    [[nodiscard]] const_pointer front() const noexcept {
        return m_head;
    }

    [[nodiscard]] pointer back() noexcept {
        return m_head == nullptr ? nullptr : link(m_head).prev;
    }

    [[nodiscard]] const_pointer back() const noexcept {
        return m_head == nullptr ? nullptr : link(m_head).prev;
    }

    // Push an unlinked non-null node; asserts on null or already-linked nodes.
    void push_front(T* node) {
        SEELE_ASSERT(node != nullptr, "IntrusiveList::push_front(nullptr)");
        require_unlinked(node);
        if(empty()) {
            link_self(node);
            m_head = node;
            ++m_size;
        } else {
            insert_before(m_head, node);
        }
    }

    void push_back(T* node) {
        SEELE_ASSERT(node != nullptr, "IntrusiveList::push_back(nullptr)");
        require_unlinked(node);
        if(empty()) {
            link_self(node);
            m_head = node;
            ++m_size;
        } else {
            insert_after(link(m_head).prev, node);
        }
    }

    // Insert unlinked `node` adjacent to `position` (must belong to this list).
    void insert_before(T* position, T* node) {
        SEELE_ASSERT(position != nullptr, "IntrusiveList::insert_before(nullptr)");
        SEELE_ASSERT(node != nullptr, "IntrusiveList::insert_before(nullptr)");
        require_linked(position);
        require_unlinked(node);
        link(node).prev = link(position).prev;
        link(node).next = position;
        link(link(position).prev).next = node;
        link(position).prev = node;
        if(m_head == position) {
            m_head = node;
        }
        ++m_size;
    }

    void insert_after(T* position, T* node) {
        SEELE_ASSERT(position != nullptr, "IntrusiveList::insert_after(nullptr)");
        SEELE_ASSERT(node != nullptr, "IntrusiveList::insert_after(nullptr)");
        require_linked(position);
        require_unlinked(node);
        link(node).next = link(position).next;
        link(node).prev = position;
        link(link(position).next).prev = node;
        link(position).next = node;
        ++m_size;
    }

    // Unlink and return the first/last node, or nullptr when empty.
    [[nodiscard]] T* pop_front() noexcept {
        return empty() ? nullptr : take(m_head);
    }

    [[nodiscard]] T* pop_back() noexcept {
        return empty() ? nullptr : take(link(m_head).prev);
    }

    // Unlink `node` (must belong to this list); nullptr is a no-op.
    void erase(T* node) noexcept {
        if(node == nullptr) {
            return;
        }
        SEELE_ASSERT(!empty(), "IntrusiveList::erase on an empty list");
        require_linked(node);

        if(link(node).next == node) {
            // The only element: the ring collapses to the empty list.
            SEELE_ASSERT(m_head == node, "IntrusiveList::erase of a node that is not in this list");
            m_head = nullptr;
        } else {
            link(link(node).prev).next = link(node).next;
            link(link(node).next).prev = link(node).prev;
            if(m_head == node) {
                m_head = link(node).next;
            }
        }
        link(node).next = nullptr;
        link(node).prev = nullptr;
        --m_size;
    }

    // Unlink every node without destroying them.
    void clear() noexcept {
        if(empty()) {
            return;
        }
        T* first = m_head;
        T* node = first;
        do {
            // Read the successor before clearing the node's links.
            T* next = link(node).next;
            link(node).next = nullptr;
            link(node).prev = nullptr;
            node = next;
        } while(node != first);
        m_head = nullptr;
        m_size = 0;
    }

    [[nodiscard]] iterator begin() noexcept {
        return iterator{this, m_head};
    }

    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator{this, m_head};
    }

    [[nodiscard]] const_iterator cbegin() const noexcept {
        return const_iterator{this, m_head};
    }

    // end() is the null iterator; it remains equal to every end() of this list
    // across insertions and removals. It remembers the list only so that --end()
    // can reach the last element.
    [[nodiscard]] iterator end() noexcept {
        return iterator{this, nullptr};
    }

    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator{this, nullptr};
    }

    [[nodiscard]] const_iterator cend() const noexcept {
        return const_iterator{this, nullptr};
    }

private:
    [[nodiscard]] static constexpr IntrusiveLink<T>& link(T* node) noexcept {
        return node->*Member;
    }

    [[nodiscard]] static constexpr const IntrusiveLink<T>& link(const T* node) noexcept {
        return node->*Member;
    }

    [[nodiscard]] static bool is_linked(const T* node) noexcept {
        return link(node).is_linked();
    }

    static void
        require_unlinked(const T* node,
                         std::source_location location = std::source_location::current()) noexcept {
        SEELE_ASSERT_AT(location, !is_linked(node), "IntrusiveList: node is already linked");
    }

    static void
        require_linked(const T* node,
                       std::source_location location = std::source_location::current()) noexcept {
        SEELE_ASSERT_AT(location, is_linked(node), "IntrusiveList: node is not linked");
    }

    // A one-element ring is its own successor and predecessor.
    static void link_self(T* node) noexcept {
        link(node).next = node;
        link(node).prev = node;
    }

    [[nodiscard]] T* take(T* node) noexcept {
        erase(node);
        return node;
    }

    T* m_head = nullptr;
    size_type m_size = 0;
};
