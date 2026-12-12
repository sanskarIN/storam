#ifndef STORAM_REGION_STORE_HPP
#define STORAM_REGION_STORE_HPP

#include "storam/extent_allocator.hpp"

namespace storam {

// One ephemeral lease namespace over a newly created file. File bytes are not
// an allocation catalog; leases cannot be used after the store is destroyed.
class RegionStore final {
public:
    using Lease = ExtentAllocator::Lease;
    static RegionStore create_new(const std::filesystem::path& path, std::uint64_t capacity);

    RegionStore(const RegionStore&) = delete;
    RegionStore& operator=(const RegionStore&) = delete;
    RegionStore(RegionStore&&) = delete;
    RegionStore& operator=(RegionStore&&) = delete;

    [[nodiscard]] std::uint64_t capacity() const noexcept { return store_.capacity(); }
    [[nodiscard]] ExtentAllocator::Stats stats() const;
    // Zeroes the full extent before publishing it. An I/O error leaves the
    // allocation uncommitted, but may have changed bytes in unleased space.
    [[nodiscard]] std::optional<Lease> allocate(std::uint64_t length, std::uint64_t alignment = 1);
    [[nodiscard]] bool release(const Lease& lease);
    // Both a stale or foreign lease, and a range beyond a live lease, are
    // rejected before I/O, even if the span is empty.
    void read(const Lease& lease, std::uint64_t relative_offset, std::span<std::byte> out);
    void write(const Lease& lease, std::uint64_t relative_offset, std::span<const std::byte> data);
    void sync();

private:
    RegionStore(const std::filesystem::path& path, std::uint64_t capacity);
    [[nodiscard]] std::uint64_t checked_offset(const Lease& lease, std::uint64_t relative,
                                               std::size_t size) const;
    void zero_extent(std::uint64_t start, std::uint64_t length);

    mutable std::mutex mutex_;
    ExtentAllocator allocator_;
    FileStore store_;
};
} // namespace storam
#endif
