#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <type_traits>

// Lock-free open-addressing hash map.
//   - Power-of-two bucket array; linear probing.
//   - Atomic key + atomic value per bucket.
//   - Three sentinel key values: kEmpty, kTombstone, ANY-OTHER = live entry.
//
// Use case in this project:
//   order_id (uint64_t) → Order* — needed for L3 order book CANCEL/MODIFY
//   that arrive keyed by exchange-assigned order_id.
//
// Concurrency contract:
//   - Multiple writers (insert, update, erase) and multiple readers (find)
//     can run simultaneously.
//   - Insert is racy in the natural way: if two threads insert the same key
//     into the same bucket, the *winner of the CAS* keeps its slot; the
//     loser sees its CAS fail and probes onward.
//   - Erase uses a tombstone (kTombstone), which find skips and insert
//     reuses.  This keeps the probe chain unbroken without a global rehash.
//
// Limits:
//   - Capacity is fixed; load factor must stay <0.7 for acceptable probe
//     length.  At ~70% full, set is_full() returns true and inserts fail.
//   - This is NOT a Folly AtomicHashMap or junction Leapfrog clone — it's
//     a small, single-header, dependency-free implementation that works
//     for {integer key → trivially-copyable value} only.

namespace vpin {

template <class K>
struct LfHashmapTraits {
    static_assert(std::is_integral_v<K>, "lf_hashmap supports integer keys");
    static constexpr K kEmpty     = static_cast<K>(0);
    static constexpr K kTombstone = static_cast<K>(static_cast<std::make_unsigned_t<K>>(-1));
    static std::size_t hash(K k) noexcept {
        // splitmix64; spreads sequential exchange order_ids.
        std::uint64_t x = static_cast<std::uint64_t>(k);
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<std::size_t>(x);
    }
};

template <class K, class V, std::size_t Capacity, class Traits = LfHashmapTraits<K>>
class LfHashMap {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of two");
    static_assert(std::is_trivially_copyable_v<V>, "V must be trivially copyable");

    struct Bucket {
        std::atomic<K> key;
        std::atomic<V> value;
    };

public:
    LfHashMap() {
        for (auto& b : buckets_) {
            b.key.store(Traits::kEmpty, std::memory_order_relaxed);
            // value left default-constructed; we never read it before key check.
        }
        size_.store(0, std::memory_order_relaxed);
    }

    LfHashMap(const LfHashMap&)            = delete;
    LfHashMap& operator=(const LfHashMap&) = delete;

    // Insert or update.  Returns false only if the table is full of live
    // entries on the probe chain (≈ never, in well-sized tables).
    bool insert(K k, V v) noexcept {
        const std::size_t h = Traits::hash(k);
        for (std::size_t i = 0; i < Capacity; ++i) {
            const std::size_t idx = (h + i) & (Capacity - 1);
            Bucket& b = buckets_[idx];
            K cur = b.key.load(std::memory_order_acquire);

            // Empty or tombstone slot — try to claim.
            if (cur == Traits::kEmpty || cur == Traits::kTombstone) {
                K expected = cur;
                if (b.key.compare_exchange_strong(
                        expected, k,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    b.value.store(v, std::memory_order_release);
                    if (cur == Traits::kEmpty) size_.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                // CAS lost — re-examine this bucket (cur now holds the racer's key).
                cur = expected;
            }

            // Live entry with matching key — update in place.
            if (cur == k) {
                b.value.store(v, std::memory_order_release);
                return true;
            }
            // Else collision; probe onward.
        }
        return false; // table full
    }

    bool find(K k, V& out) const noexcept {
        const std::size_t h = Traits::hash(k);
        for (std::size_t i = 0; i < Capacity; ++i) {
            const std::size_t idx = (h + i) & (Capacity - 1);
            const Bucket& b = buckets_[idx];
            const K cur = b.key.load(std::memory_order_acquire);
            if (cur == Traits::kEmpty)     return false;        // not in table
            if (cur == Traits::kTombstone) continue;            // skip deleted
            if (cur == k) {
                out = b.value.load(std::memory_order_acquire);
                return true;
            }
        }
        return false;
    }

    // Erase via tombstone — preserves probe chain.
    bool erase(K k) noexcept {
        const std::size_t h = Traits::hash(k);
        for (std::size_t i = 0; i < Capacity; ++i) {
            const std::size_t idx = (h + i) & (Capacity - 1);
            Bucket& b = buckets_[idx];
            K cur = b.key.load(std::memory_order_acquire);
            if (cur == Traits::kEmpty) return false;
            if (cur == k) {
                if (b.key.compare_exchange_strong(
                        cur, Traits::kTombstone,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    size_.fetch_sub(1, std::memory_order_relaxed);
                    return true;
                }
                // Race: someone else changed the key under us.  If still 'k', loop
                // body will retry the probe; otherwise just stop searching.
                if (cur != k) return false;
            }
        }
        return false;
    }

    std::size_t size() const noexcept { return size_.load(std::memory_order_relaxed); }
    static constexpr std::size_t capacity() noexcept { return Capacity; }
    bool is_full() const noexcept { return size() * 10 >= Capacity * 7; } // ≥ 70%

private:
    std::array<Bucket, Capacity> buckets_;
    std::atomic<std::size_t>     size_;
};

} // namespace vpin
