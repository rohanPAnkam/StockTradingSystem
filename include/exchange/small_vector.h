#ifndef EXCHANGE_SMALL_VECTOR_H
#define EXCHANGE_SMALL_VECTOR_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace exchange {

// A minimal std::vector replacement with inline storage for up to N
// elements. Used for AddResult::trades: most orders produce 0-2 trades, so
// the common path performs no heap allocation at all.
//
// This is intentionally a small subset of std::vector's interface; it is not
// a general-purpose container.
template <typename T, std::size_t N>
class SmallVector {
    static_assert(N > 0, "inline capacity must be positive");
    static_assert(std::is_nothrow_move_constructible_v<T> ||
                      std::is_copy_constructible_v<T>,
                  "T must be movable or copyable");

public:
    using value_type = T;
    using size_type = std::size_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using iterator = T*;
    using const_iterator = const T*;

    SmallVector() = default;

    SmallVector(std::initializer_list<T> values) {
        reserve(values.size());
        for (const T& value : values) {
            push_back(value);
        }
    }

    SmallVector(const SmallVector& other) {
        reserve(other.size_);
        for (const T& value : other) {
            push_back(value);
        }
    }

    SmallVector(SmallVector&& other) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        steal_from(std::move(other));
    }

    SmallVector& operator=(const SmallVector& other) {
        if (this == &other) return *this;
        clear();
        reserve(other.size_);
        for (const T& value : other) {
            push_back(value);
        }
        return *this;
    }

    SmallVector& operator=(SmallVector&& other) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        if (this == &other) return *this;
        clear();
        // Release our own heap before stealing: clear() keeps the
        // allocation, and steal_from would overwrite heap_ with the
        // source's pointer, leaking this block (M1 in
        // docs/audit-report.md).
        if (on_heap()) {
            ::operator delete(heap_);
            heap_ = nullptr;
            heap_capacity_ = 0;
        }
        steal_from(std::move(other));
        return *this;
    }

    ~SmallVector() {
        clear();
        if (on_heap()) {
            ::operator delete(heap_);
        }
    }

    // ---- capacity --------------------------------------------------------
    size_type size() const { return size_; }
    size_type capacity() const { return on_heap() ? heap_capacity_ : N; }
    bool empty() const { return size_ == 0; }

    void reserve(size_type required) {
        if (required <= capacity()) return;
        grow(required);
    }

    // ---- element access --------------------------------------------------
    reference operator[](size_type index) { return data()[index]; }
    const_reference operator[](size_type index) const { return data()[index]; }

    reference front() { return data()[0]; }
    const_reference front() const { return data()[0]; }
    reference back() { return data()[size_ - 1]; }
    const_reference back() const { return data()[size_ - 1]; }

    pointer data() {
        return on_heap() ? heap_ : reinterpret_cast<pointer>(inline_storage_);
    }
    const T* data() const {
        return on_heap() ? heap_
                         : reinterpret_cast<const T*>(inline_storage_);
    }

    // ---- iteration -------------------------------------------------------
    iterator begin() { return data(); }
    iterator end() { return data() + size_; }
    const_iterator begin() const { return data(); }
    const_iterator end() const { return data() + size_; }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }

    // ---- modification ----------------------------------------------------
    void push_back(const T& value) {
        if (size_ == capacity()) {
            grow(capacity() * 2);
        }
        ::new (static_cast<void*>(data() + size_)) T(value);
        ++size_;
    }

    void push_back(T&& value) {
        if (size_ == capacity()) {
            grow(capacity() * 2);
        }
        ::new (static_cast<void*>(data() + size_)) T(std::move(value));
        ++size_;
    }

    template <typename... Args>
    reference emplace_back(Args&&... args) {
        if (size_ == capacity()) {
            grow(capacity() * 2);
        }
        T* slot = data() + size_;
        ::new (static_cast<void*>(slot)) T(std::forward<Args>(args)...);
        ++size_;
        return *slot;
    }

    void clear() {
        std::destroy(begin(), end());
        size_ = 0;
    }

    // ---- comparison (for tests) -----------------------------------------
    friend bool operator==(const SmallVector& a, const SmallVector& b) {
        return a.size() == b.size() &&
               std::equal(a.begin(), a.end(), b.begin());
    }
    friend bool operator!=(const SmallVector& a, const SmallVector& b) {
        return !(a == b);
    }

private:
    // True when elements live in heap storage (which may currently be empty,
    // e.g. after reserve() on an empty vector).
    bool on_heap() const { return heap_ != nullptr; }

    void steal_from(SmallVector&& other) {
        if (other.on_heap()) {
            heap_ = other.heap_;
            heap_capacity_ = other.heap_capacity_;
            size_ = other.size_;
            other.heap_ = nullptr;
            other.size_ = 0;
            return;
        }
        // Inline: move-construct element-wise.
        for (size_type i = 0; i < other.size_; ++i) {
            push_back(std::move(other[i]));
        }
        other.clear();
    }

    void grow(size_type required) {
        const size_type new_capacity =
            std::max(required, std::max<size_type>(capacity() * 2, 1));
        T* new_storage =
            static_cast<T*>(::operator new(new_capacity * sizeof(T)));

        size_type i = 0;
        try {
            for (; i < size_; ++i) {
                ::new (static_cast<void*>(new_storage + i))
                    T(std::move_if_noexcept(data()[i]));
            }
        } catch (...) {
            std::destroy(new_storage, new_storage + i);
            ::operator delete(new_storage);
            throw;
        }
        std::destroy(begin(), end());
        if (on_heap()) {
            ::operator delete(heap_);
        }
        heap_ = new_storage;
        heap_capacity_ = new_capacity;
    }

    alignas(T) std::byte inline_storage_[sizeof(T) * N]{};
    T* heap_{nullptr};
    size_type size_{0};
    size_type heap_capacity_{0};
};

} // namespace exchange

#endif // EXCHANGE_SMALL_VECTOR_H
