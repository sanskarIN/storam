#include "storam/extent_allocator.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace storam {
namespace {
std::uint64_t checked_capacity(std::uint64_t capacity) {
    if (capacity == 0 || capacity > ExtentAllocator::max_capacity) {
        throw std::invalid_argument("Storam extent capacity must be 1 byte through 64 MiB");
    }
    return capacity;
}

std::uint64_t claim_arena_id() {
    static std::mutex mutex;
    static std::uint64_t last_id = 0;
    const std::lock_guard lock(mutex);
    if (last_id == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("Storam extent arena identifiers exhausted");
    }
    return ++last_id;
}

std::optional<std::uint64_t> fit(std::uint64_t begin, std::uint64_t end,
                                 std::uint64_t length, std::uint64_t alignment) noexcept {
    const auto mask = alignment - 1;
    const auto padding = (alignment - (begin & mask)) & mask;
    const auto gap = end - begin;
    if (padding > gap || length > gap - padding) {
        return std::nullopt;
    }
    return begin + padding;
}
} // namespace

ExtentAllocator::ExtentAllocator(std::uint64_t capacity)
    : capacity_(checked_capacity(capacity)), arena_(claim_arena_id()) {}

std::optional<ExtentAllocator::Lease> ExtentAllocator::allocate(std::uint64_t length,
                                                                 std::uint64_t alignment) {
    if (length == 0) {
        throw std::invalid_argument("Storam extent length must be positive");
    }
    if (!std::has_single_bit(alignment) || alignment > max_capacity) {
        throw std::invalid_argument("Storam extent alignment must be a power of two through 64 MiB");
    }
    const std::lock_guard lock(mutex_);
    if (length > capacity_ || count_ == max_live_extents ||
        last_id_ == std::numeric_limits<std::uint64_t>::max()) {
        return std::nullopt;
    }

    auto begin = std::uint64_t{0};
    // The sorted live table implies coalesced gaps without a second free list.
    for (std::size_t i = 0; i <= count_; ++i) {
        const auto end = i == count_ ? capacity_ : records_[i].offset;
        if (const auto found = fit(begin, end, length, alignment)) {
            for (auto j = count_; j > i; --j) {
                records_[j] = records_[j - 1];
            }
            const auto id = ++last_id_;
            records_[i] = Record{*found, length, id};
            ++count_;
            used_ += length;
            return Lease(arena_, id, *found, length);
        }
        if (i < count_) {
            begin = records_[i].offset + records_[i].length;
        }
    }
    return std::nullopt;
}

bool ExtentAllocator::release(const Lease& lease) {
    if (lease.arena_ != arena_) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < count_; ++i) {
        const auto& record = records_[i];
        if (record.offset > lease.offset_) {
            break;
        }
        if (record.offset != lease.offset_) {
            continue;
        }
        if (record.id != lease.id_ || record.length != lease.length_) {
            return false;
        }
        used_ -= record.length;
        for (auto j = i + 1; j < count_; ++j) {
            records_[j - 1] = records_[j];
        }
        records_[--count_] = {};
        return true;
    }
    return false;
}

ExtentAllocator::Stats ExtentAllocator::stats() const {
    const std::lock_guard lock(mutex_);
    auto largest = std::uint64_t{0};
    auto begin = std::uint64_t{0};
    for (std::size_t i = 0; i < count_; ++i) {
        largest = std::max(largest, records_[i].offset - begin);
        begin = records_[i].offset + records_[i].length;
    }
    largest = std::max(largest, capacity_ - begin);
    return {count_, capacity_ - used_, largest};
}
} // namespace storam
