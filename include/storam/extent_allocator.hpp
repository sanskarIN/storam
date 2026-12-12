#ifndef STORAM_EXTENT_ALLOCATOR_HPP
#define STORAM_EXTENT_ALLOCATOR_HPP

#include "storam/file_store.hpp"

#include <array>
#include <mutex>
#include <optional>
#include <vector>

namespace storam {

// Volatile arena bookkeeping only. It neither owns the file nor performs I/O.
class ExtentAllocator final {
public:
    static constexpr std::size_t max_live_extents = 256;
    static constexpr std::uint64_t max_capacity = FileStore::max_capacity;

    struct LayoutExtent { std::uint64_t offset; std::uint64_t length; };

    class Lease final {
    public:
        [[nodiscard]] std::uint64_t offset() const noexcept { return offset_; }
        [[nodiscard]] std::uint64_t length() const noexcept { return length_; }
    private:
        friend class ExtentAllocator;
        Lease(std::uint64_t arena, std::uint64_t id, std::uint64_t offset,
              std::uint64_t length) noexcept
            : arena_(arena), id_(id), offset_(offset), length_(length) {}
        std::uint64_t arena_;
        std::uint64_t id_;
        std::uint64_t offset_;
        std::uint64_t length_;
    };

    struct Stats {
        std::size_t live_extents;
        std::uint64_t free_bytes;
        std::uint64_t largest_free_extent;
    };

    explicit ExtentAllocator(std::uint64_t capacity);
    ExtentAllocator(const ExtentAllocator&) = delete;
    ExtentAllocator& operator=(const ExtentAllocator&) = delete;

    [[nodiscard]] std::uint64_t capacity() const noexcept { return capacity_; }
    // Lowest offset with a large-enough gap aligned relative to byte zero.
    // Zero length or alignment outside the supported powers of two throws.
    // No fitting gap, free entry, or unused lease id returns nullopt unchanged.
    [[nodiscard]] std::optional<Lease> allocate(std::uint64_t length, std::uint64_t alignment = 1);
    // Only a live, exact lease from this arena can be released. Copies do not
    // become new leases. A stale, duplicate or foreign lease returns false.
    [[nodiscard]] bool release(const Lease& lease);
    [[nodiscard]] Stats stats() const;

private:
    friend class RegionStore;
    [[nodiscard]] std::vector<Lease> restore_fresh(std::span<const LayoutExtent> layout);
    using Prepare = void (*)(void*, std::uint64_t, std::uint64_t);
    [[nodiscard]] std::optional<Lease> allocate_prepared(std::uint64_t length,
                                                          std::uint64_t alignment,
                                                          void* context, Prepare prepare);
    [[nodiscard]] bool is_live(const Lease& lease) const;
    [[nodiscard]] std::optional<std::size_t> live_index(const Lease& lease) const noexcept;
    struct Record {
        std::uint64_t offset{};
        std::uint64_t length{};
        std::uint64_t id{};
    };
    const std::uint64_t capacity_;
    const std::uint64_t arena_;
    mutable std::mutex mutex_;
    std::array<Record, max_live_extents> records_{};
    std::size_t count_ = 0;
    std::uint64_t used_ = 0;
    std::uint64_t last_id_ = 0;
};
} // namespace storam
#endif
