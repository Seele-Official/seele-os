#pragma once

// Intrusive and heap-owning circular doubly linked lists (O(1) push/pop/erase).
//
// - IntrusiveList<T, Accessor>: non-owning, zero-allocation, trivially
//   destructible (safe in static storage). By default uses public `T* next`
//   and `T* prev` on T; use `IntrusiveLink<T>` with `MemberIntrusiveList<T,
//   &T::member>` when one object participates in multiple lists at once.
//   Pointer-based API returns nullptr when empty.
// - List<T>: owning wrapper built on IntrusiveList<node>; allocates nodes via
//   the kernel heap (sizeof/alignof <= heap::MAX_SIZE; panics on OOM). Non-
//   trivial destructor forbids namespace-scope static storage (no __cxa_atexit).
//
// Both types are non-copyable, non-movable, and unsynchronized (callers provide
// external locking). Iterators are bidirectional; insertion/removal invalidates
// only iterators to removed nodes.

#include <concepts>
#include <cstddef>
#include <iterator>
#include <source_location>

#include "panic.h"

template <typename T>
concept intrusive_node = requires(T& node) {
    requires std::same_as<decltype(node.next), T*>;
    requires std::same_as<decltype(node.prev), T*>;
};

// Embedded link pair allowing an object to belong to multiple IntrusiveLists
// simultaneously via `MemberIntrusiveList<T, &T::hook>` without offsetof or
// pointer casts.
template <typename T>
struct IntrusiveLink {
    T* next = nullptr;
    T* prev = nullptr;

    [[nodiscard]] constexpr bool is_linked() const noexcept {
        return this->next != nullptr;
    }
};

namespace list_detail {

template <typename T>
struct DefaultLink {
    static constexpr T*& next(T* node) noexcept {
        return node->next;
    }

    static constexpr T* const& next(const T* node) noexcept {
        return node->next;
    }

    static constexpr T*& prev(T* node) noexcept {
        return node->prev;
    }

    static constexpr T* const& prev(const T* node) noexcept {
        return node->prev;
    }
};

template <typename T, IntrusiveLink<T> T::* Member>
struct MemberLink {
    static constexpr T*& next(T* node) noexcept {
        return (node->*Member).next;
    }

    static constexpr T* const& next(const T* node) noexcept {
        return (node->*Member).next;
    }

    static constexpr T*& prev(T* node) noexcept {
        return (node->*Member).prev;
    }

    static constexpr T* const& prev(const T* node) noexcept {
        return (node->*Member).prev;
    }
};

}  // namespace list_detail

// Non-owning circular doubly linked list with no sentinel object (`m_head ==
// nullptr` when empty; unlinked nodes have null links). Caller owns node
// lifetimes; destroying a non-empty list leaves nodes linked.
template <typename T, typename Accessor = list_detail::DefaultLink<T>>
class IntrusiveList {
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
            m_node = Accessor::next(m_node);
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
            m_node = m_node == nullptr ? Accessor::prev(m_list->m_head) : Accessor::prev(m_node);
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
        return m_head == nullptr ? nullptr : Accessor::prev(m_head);
    }

    [[nodiscard]] const_pointer back() const noexcept {
        return m_head == nullptr ? nullptr : Accessor::prev(m_head);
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
            insert_after(Accessor::prev(m_head), node);
        }
    }

    // Insert unlinked `node` adjacent to `position` (must belong to this list).
    void insert_before(T* position, T* node) {
        SEELE_ASSERT(position != nullptr, "IntrusiveList::insert_before(nullptr)");
        SEELE_ASSERT(node != nullptr, "IntrusiveList::insert_before(nullptr)");
        require_linked(position);
        require_unlinked(node);
        Accessor::prev(node) = Accessor::prev(position);
        Accessor::next(node) = position;
        Accessor::next(Accessor::prev(position)) = node;
        Accessor::prev(position) = node;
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
        Accessor::next(node) = Accessor::next(position);
        Accessor::prev(node) = position;
        Accessor::prev(Accessor::next(position)) = node;
        Accessor::next(position) = node;
        ++m_size;
    }

    // Unlink and return the first/last node, or nullptr when empty.
    [[nodiscard]] T* pop_front() noexcept {
        return empty() ? nullptr : take(m_head);
    }

    [[nodiscard]] T* pop_back() noexcept {
        return empty() ? nullptr : take(Accessor::prev(m_head));
    }

    // Unlink `node` (must belong to this list); nullptr is a no-op.
    void erase(T* node) noexcept {
        if(node == nullptr) {
            return;
        }
        SEELE_ASSERT(!empty(), "IntrusiveList::erase on an empty list");
        require_linked(node);

        if(Accessor::next(node) == node) {
            // The only element: the ring collapses to the empty list.
            SEELE_ASSERT(m_head == node, "IntrusiveList::erase of a node that is not in this list");
            m_head = nullptr;
        } else {
            Accessor::next(Accessor::prev(node)) = Accessor::next(node);
            Accessor::prev(Accessor::next(node)) = Accessor::prev(node);
            if(m_head == node) {
                m_head = Accessor::next(node);
            }
        }
        Accessor::next(node) = nullptr;
        Accessor::prev(node) = nullptr;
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
            T* next = Accessor::next(node);
            Accessor::next(node) = nullptr;
            Accessor::prev(node) = nullptr;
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
    [[nodiscard]] static bool is_linked(const T* node) noexcept {
        return Accessor::next(node) != nullptr;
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
        Accessor::next(node) = node;
        Accessor::prev(node) = node;
    }

    [[nodiscard]] T* take(T* node) noexcept {
        erase(node);
        return node;
    }

    T* m_head = nullptr;
    size_type m_size = 0;
};

template <typename T, IntrusiveLink<T> T::* Member>
using MemberIntrusiveList = IntrusiveList<T, list_detail::MemberLink<T, Member>>;
