#ifndef STORAM_REGION_STORE_HPP
#define STORAM_REGION_STORE_HPP

#include "storam/extent_allocator.hpp"

namespace storam {

// A failed batch is not rolled back. Progress is per request, not an atomic
// commit or a guarantee about bytes affected by an unsuccessful native call.
class BatchTransferError final : public std::system_error {
public:
    BatchTransferError(const std::system_error& cause, std::size_t completed_requests,
                       std::size_t confirmed_bytes_in_request) noexcept
        : std::system_error(cause), completed_requests_(completed_requests),
          confirmed_bytes_in_request_(confirmed_bytes_in_request) {}
    [[nodiscard]] std::size_t completed_requests() const noexcept { return completed_requests_; }
    [[nodiscard]] std::size_t confirmed_bytes_in_request() const noexcept {
        return confirmed_bytes_in_request_;
    }

private:
    std::size_t completed_requests_;
    std::size_t confirmed_bytes_in_request_;
};

// One ephemeral lease namespace over a newly created file. File bytes are not
// an allocation catalog; leases cannot be used after the store is destroyed.
class RegionStore final {
public:
    using Lease = ExtentAllocator::Lease;
    static constexpr std::size_t max_batch_requests = 64;
    static constexpr std::size_t max_batch_bytes = 64 * 1024 * 1024;
    struct ReadRequest { Lease lease; std::uint64_t offset; std::span<std::byte> bytes; };
    struct WriteRequest { Lease lease; std::uint64_t offset; std::span<const std::byte> bytes; };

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
    // Preflight every request before transferring; stop at the first I/O error.
    void read_batch(std::span<const ReadRequest> requests);
    void write_batch(std::span<const WriteRequest> requests);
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
