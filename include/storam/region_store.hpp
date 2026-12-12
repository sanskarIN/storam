#ifndef STORAM_REGION_STORE_HPP
#define STORAM_REGION_STORE_HPP

#include "storam/cached_file_store.hpp"
#include "storam/extent_allocator.hpp"

#include <memory>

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

enum class RegionCopyPhase { read_source, write_destination };
enum class RegionCopyOrder { ascending, descending };

// The completed span is a prefix in ascending order and a suffix in
// descending order. Failed-chunk offsets are relative to the copy, not a lease.
class RegionCopyError final : public std::system_error {
public:
    RegionCopyError(const std::system_error& cause, RegionCopyPhase phase, RegionCopyOrder order,
                    std::uint64_t completed_bytes, std::uint64_t failed_chunk_offset,
                    std::size_t failed_chunk_size, std::size_t confirmed_in_failed_chunk) noexcept
        : std::system_error(cause), phase_(phase), order_(order), completed_bytes_(completed_bytes),
          failed_chunk_offset_(failed_chunk_offset), failed_chunk_size_(failed_chunk_size),
          confirmed_in_failed_chunk_(confirmed_in_failed_chunk) {}

    [[nodiscard]] RegionCopyPhase phase() const noexcept { return phase_; }
    [[nodiscard]] RegionCopyOrder order() const noexcept { return order_; }
    [[nodiscard]] std::uint64_t completed_bytes() const noexcept { return completed_bytes_; }
    [[nodiscard]] std::uint64_t failed_chunk_offset() const noexcept { return failed_chunk_offset_; }
    [[nodiscard]] std::size_t failed_chunk_size() const noexcept { return failed_chunk_size_; }
    // Zero for a source failure; source scratch is not destination progress.
    [[nodiscard]] std::size_t confirmed_in_failed_chunk() const noexcept {
        return confirmed_in_failed_chunk_;
    }

private:
    RegionCopyPhase phase_;
    RegionCopyOrder order_;
    std::uint64_t completed_bytes_;
    std::uint64_t failed_chunk_offset_;
    std::size_t failed_chunk_size_;
    std::size_t confirmed_in_failed_chunk_;
};

// One ephemeral lease namespace over a private backing file. File bytes are not
// an allocation catalog; leases cannot be used after the store is destroyed.
class RegionStore final {
public:
    using Lease = ExtentAllocator::Lease;
    using LayoutExtent = ExtentAllocator::LayoutExtent;
    static constexpr std::size_t max_batch_requests = 64;
    static constexpr std::size_t max_batch_bytes = 64 * 1024 * 1024;
    struct ReadRequest { Lease lease; std::uint64_t offset; std::span<std::byte> bytes; };
    struct WriteRequest { Lease lease; std::uint64_t offset; std::span<const std::byte> bytes; };

    static RegionStore create_new(const std::filesystem::path& path, std::uint64_t capacity);
    // Zero cache pages keeps the direct path. More than 64 pages is invalid.
    static RegionStore create_new_cached(const std::filesystem::path& path, std::uint64_t capacity,
                                  std::size_t cache_pages);

    // Trusted caller-supplied byte layout; no metadata is read, written, or
    // inferred from the file. Replaces leases in layout order only on success.
    static RegionStore resume_existing(const std::filesystem::path& path, std::uint64_t capacity,
                                       std::span<const LayoutExtent> layout,
                                       std::vector<Lease>& leases, std::size_t cache_pages = 0);

    RegionStore(const RegionStore&) = delete;
    RegionStore& operator=(const RegionStore&) = delete;
    RegionStore(RegionStore&&) = delete;
    RegionStore& operator=(RegionStore&&) = delete;

    [[nodiscard]] std::uint64_t capacity() const noexcept { return allocator_.capacity(); }
    [[nodiscard]] ExtentAllocator::Stats stats() const;
    [[nodiscard]] CachedFileStore::Stats cache_stats() const;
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
    // Both ranges are preflighted; overlap is memmove-safe on success.
    void copy(const Lease& source, std::uint64_t source_offset,
              const Lease& destination, std::uint64_t destination_offset, std::uint64_t length);
    // Confirmed TransferError progress is relative to the start of this fill.
    void fill(const Lease& lease, std::uint64_t offset, std::uint64_t length, std::byte value);
    // Holds the store lock across comparison and replacement. A mismatch
    // returns false without writing; a failing replacement can be partial.
    [[nodiscard]] bool write_if_equal(const Lease& lease, std::uint64_t offset,
                                      std::span<const std::byte> expected,
                                      std::span<const std::byte> replacement);
    void sync();

private:
    RegionStore(const std::filesystem::path& path, std::uint64_t capacity, std::size_t cache_pages);
    RegionStore(const std::filesystem::path& path, std::uint64_t capacity,
                std::size_t cache_pages, std::span<const LayoutExtent> layout,
                std::vector<Lease>& leases);
    void read_backing(std::uint64_t offset, std::span<std::byte> out);
    void write_backing(std::uint64_t offset, std::span<const std::byte> data);
    [[nodiscard]] std::uint64_t checked_offset(const Lease& lease, std::uint64_t relative,
                                               std::uint64_t size) const;
    void fill_absolute(std::uint64_t start, std::uint64_t length, std::byte value);
    void zero_extent(std::uint64_t start, std::uint64_t length);

    mutable std::mutex mutex_;
    ExtentAllocator allocator_;
    // Exactly one owner is established by construction. All region I/O,
    // including internal initialization, passes through that owner.
    std::unique_ptr<FileStore> raw_;
    std::unique_ptr<CachedFileStore> cached_;
};
} // namespace storam
#endif
