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


std::vector<ExtentAllocator::Lease> ExtentAllocator::restore_fresh(
    std::span<const LayoutExtent> layout) {
    if (layout.size() > max_live_extents) {
        throw std::invalid_argument("Storam restore exceeds the live extent limit");
    }
    std::array<Record, max_live_extents> sorted{};
    std::vector<Lease> leases;
    leases.reserve(layout.size());
    for (std::size_t i = 0; i < layout.size(); ++i) {
        const auto [offset, length] = layout[i];
        if (length == 0 || offset > capacity_ || length > capacity_ - offset) {
            throw std::invalid_argument("Storam restore extent is empty or outside the backing file");
        }
        const auto id = static_cast<std::uint64_t>(i) + 1;
        sorted[i] = Record{offset, length, id};
        leases.push_back(Lease(arena_, id, offset, length));
    }
    auto active = std::span(sorted).first(layout.size());
    std::ranges::sort(active, {}, &Record::offset);
    std::uint64_t end = 0;
    std::uint64_t used = 0;
    for (const auto& record : active) {
        if (record.offset < end) {
            throw std::invalid_argument("Storam restore extents overlap or are duplicated");
        }
        end = record.offset + record.length;
        used += record.length;
    }
    // Used only by RegionStore while constructing its unpublished allocator.
    records_ = sorted;
    count_ = layout.size();
    used_ = used;
    last_id_ = static_cast<std::uint64_t>(layout.size());
    return leases;
}


std::optional<ExtentAllocator::Lease> ExtentAllocator::allocate(std::uint64_t length,
                                                                 std::uint64_t alignment) {
    return allocate_prepared(length, alignment, nullptr, nullptr);
}

std::optional<ExtentAllocator::Lease> ExtentAllocator::allocate_prepared(std::uint64_t length,
                                                                          std::uint64_t alignment,
                                                                          void* context, Prepare prepare) {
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
            // Preparation precedes any allocator mutation. On an exception,
            // the still-unleased gap and all existing leases are unchanged.
            if (prepare != nullptr) {
                prepare(context, *found, length);
            }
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

std::optional<std::size_t> ExtentAllocator::live_index(const Lease& lease) const noexcept {
    if (lease.arena_ != arena_) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < count_; ++i) {
        const auto& record = records_[i];
        if (record.offset > lease.offset_) {
            break;
        }
        if (record.offset == lease.offset_ && record.id == lease.id_ && record.length == lease.length_) {
            return i;
        }
    }
    return std::nullopt;
}

bool ExtentAllocator::is_live(const Lease& lease) const {
    const std::lock_guard lock(mutex_);
    return live_index(lease).has_value();
}

bool ExtentAllocator::release(const Lease& lease) {
    const std::lock_guard lock(mutex_);
    const auto i = live_index(lease);
    if (!i) {
        return false;
    }
    used_ -= records_[*i].length;
    for (auto j = *i + 1; j < count_; ++j) {
        records_[j - 1] = records_[j];
    }
    records_[--count_] = {};
    return true;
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
