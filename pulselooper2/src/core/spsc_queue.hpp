#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace pl {

// Bounded single-producer/single-consumer lock-free ring queue.
//
// Capacity must be a power of two. The queue preallocates all storage in the
// constructor, so push/pop never allocate. One thread may push and one (other)
// thread may pop concurrently; neither operation blocks or spins.
template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2, "capacity too small");
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "capacity must be a power of two");

public:
    SpscQueue() {
        for (std::size_t i = 0; i < Capacity; ++i) {
            cells_[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    ~SpscQueue() {
        // Destroy any elements still in the ring. This is only safe when no
        // producer/consumer is running anymore, as with any container dtor.
        std::size_t tail = tail_.load(std::memory_order_relaxed);
        const std::size_t head = head_.load(std::memory_order_relaxed);
        while (tail != head) {
            Cell& cell = cells_[tail & kMask];
            reinterpret_cast<T*>(&cell.storage)->~T();
            ++tail;
        }
    }

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    // Producer only. Returns false when full (without blocking).
    template <typename U>
    bool push(U&& value) {
        const std::size_t pos = head_.load(std::memory_order_relaxed);
        Cell& cell = cells_[pos & kMask];
        if (cell.seq.load(std::memory_order_acquire) != pos) {
            return false;
        }
        new (&cell.storage) T(std::forward<U>(value));
        cell.seq.store(pos + 1, std::memory_order_release);
        head_.store(pos + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false when empty.
    bool pop(T& out) {
        const std::size_t pos = tail_.load(std::memory_order_relaxed);
        Cell& cell = cells_[pos & kMask];
        if (cell.seq.load(std::memory_order_acquire) != pos + 1) {
            return false;
        }
        T* value = reinterpret_cast<T*>(&cell.storage);
        out = std::move(*value);
        value->~T();
        cell.seq.store(pos + Capacity, std::memory_order_release);
        tail_.store(pos + 1, std::memory_order_release);
        return true;
    }

    bool empty() const {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }

    // Approximate occupancy (safe to call from either side; used by the audio
    // callback to avoid filling the retired-clip queue).
    std::size_t size() const {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return h >= t ? h - t : 0;
    }
    static constexpr std::size_t capacity() { return Capacity; }

private:
    struct alignas(T) Cell {
        std::aligned_storage_t<sizeof(T), alignof(T)> storage;
        std::atomic<std::size_t> seq{0};
    };

    static constexpr std::size_t kMask = Capacity - 1;
    Cell cells_[Capacity];
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
};

} // namespace pl
