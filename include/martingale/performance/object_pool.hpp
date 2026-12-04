#ifndef MARTINGALE_PERFORMANCE_OBJECT_POOL_HPP
#define MARTINGALE_PERFORMANCE_OBJECT_POOL_HPP

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace martingale {

/// Fixed-capacity, pre-allocated contiguous object pool with O(1) LIFO reuse
/// to eliminate dynamic heap allocations from latency-critical hot paths.
template <typename T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t capacity)
        : storage_(capacity)
#ifndef NDEBUG
          ,
          debug_in_use_(capacity, 0U)
#endif
    {
        if (capacity == 0U) {
            throw std::invalid_argument("ObjectPool capacity must be positive");
        }
        free_list_.reserve(capacity);
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;
    ObjectPool(ObjectPool&&) noexcept = default;
    ObjectPool& operator=(ObjectPool&&) noexcept = default;
    ~ObjectPool() = default;

    /// Acquires a pre-allocated slot in O(1) time without heap allocation.
    /// Reuses the most recently released slot (LIFO) for L1 cache warmth.
    template <typename... Args>
    [[nodiscard]] T* acquire(Args&&... args) {
        T* slot = nullptr;
        if (!free_list_.empty()) {
            slot = free_list_.back();
            free_list_.pop_back();
        } else if (high_water_mark_ < storage_.size()) {
            slot = &storage_[high_water_mark_++];
        } else {
            throw std::bad_alloc();
        }

#ifndef NDEBUG
        const std::size_t idx = static_cast<std::size_t>(slot - storage_.data());
        assert(debug_in_use_[idx] == 0U);
        debug_in_use_[idx] = 1U;
#endif
        *slot = T(std::forward<Args>(args)...);
        ++active_count_;
        return slot;
    }

    /// Returns an acquired slot to the LIFO free list in O(1) time.
    void release(T* ptr) noexcept {
        if (ptr == nullptr) {
            return;
        }
#ifndef NDEBUG
        const T* const base = storage_.data();
        const T* const end = base + high_water_mark_;
        assert(std::greater_equal<const T*>{}(ptr, base) && std::less<const T*>{}(ptr, end));
        assert((reinterpret_cast<std::uintptr_t>(ptr) - reinterpret_cast<std::uintptr_t>(base)) %
                   sizeof(T) ==
               0U);
        assert(active_count_ > 0U);
        const std::size_t idx = static_cast<std::size_t>(ptr - base);
        assert(debug_in_use_[idx] == 1U);
        debug_in_use_[idx] = 0U;
#endif
        free_list_.push_back(ptr);
        --active_count_;
    }

    /// Resets the pool in O(1) time without releasing backing storage.
    void reset() noexcept {
        free_list_.clear();
        high_water_mark_ = 0U;
        active_count_ = 0U;
#ifndef NDEBUG
        std::fill(debug_in_use_.begin(), debug_in_use_.end(), std::uint8_t{0});
#endif
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return storage_.size(); }
    [[nodiscard]] std::size_t active_count() const noexcept { return active_count_; }
    [[nodiscard]] std::size_t available_count() const noexcept {
        return storage_.size() - active_count_;
    }

private:
    std::vector<T> storage_;
    std::vector<T*> free_list_{};
    std::size_t high_water_mark_{0};
    std::size_t active_count_{0};
#ifndef NDEBUG
    std::vector<std::uint8_t> debug_in_use_{};
#endif
};

}  // namespace martingale

#endif  // MARTINGALE_PERFORMANCE_OBJECT_POOL_HPP
