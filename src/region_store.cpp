#include "storam/region_store.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace storam {
namespace {
template<class Request, class Map, class Transfer>
void execute_batch(std::span<const Request> requests, Map map, Transfer transfer) {
    if (requests.size() > RegionStore::max_batch_requests) {
        throw std::length_error("Storam batch has more than 64 requests");
    }
    using Buffer = decltype(Request::bytes);
    struct Mapped {
        std::uint64_t offset{};
        Buffer bytes{};
    };
    std::array<Mapped, RegionStore::max_batch_requests> mapped{};
    auto budget = RegionStore::max_batch_bytes;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto& request = requests[i];
        if (request.bytes.size() > budget) {
            throw std::length_error("Storam batch exceeds 64 MiB of requested transfers");
        }
        budget -= request.bytes.size();
        mapped[i] = {map(request.lease, request.offset, request.bytes.size()), request.bytes};
    }

    // The descriptors are now private. A request cannot change a subsequent
    // checked offset even when its output buffer aliases request storage.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (mapped[i].bytes.empty()) {
            continue;
        }
        try {
            transfer(mapped[i].offset, mapped[i].bytes);
        } catch (const TransferError& error) {
            throw BatchTransferError(error, i, error.confirmed_bytes());
        }
    }
}
} // namespace

RegionStore::RegionStore(const std::filesystem::path& path, std::uint64_t capacity,
                         std::size_t cache_pages)
    : allocator_(capacity) {
    if (cache_pages == 0) {
        raw_.reset(new FileStore(FileStore::create_new(path, capacity)));
    } else {
        cached_.reset(new CachedFileStore(CachedFileStore::create_new(path, capacity, cache_pages)));
    }
}

RegionStore RegionStore::create_new(const std::filesystem::path& path, std::uint64_t capacity) {
    return RegionStore(path, capacity, 0);
}

RegionStore RegionStore::create_new_cached(const std::filesystem::path& path, std::uint64_t capacity,
                                     std::size_t cache_pages) {
    if (cache_pages > CachedFileStore::max_pages) {
        throw std::invalid_argument("Storam region cache is limited to 64 pages");
    }
    return RegionStore(path, capacity, cache_pages);
}


RegionStore RegionStore::resume_existing(const std::filesystem::path& path, std::uint64_t capacity,
                                         std::span<const LayoutExtent> layout,
                                         std::vector<Lease>& leases, std::size_t cache_pages) {
    return RegionStore(path, capacity, cache_pages, layout, leases);
}

RegionStore::RegionStore(const std::filesystem::path& path, std::uint64_t capacity,
                         std::size_t cache_pages, std::span<const LayoutExtent> layout,
                         std::vector<Lease>& leases)
    : allocator_(capacity) {
    if (cache_pages > CachedFileStore::max_pages) {
        throw std::invalid_argument("Storam region cache is limited to 64 pages");
    }
    auto restored = allocator_.restore_fresh(layout);
    if (cache_pages == 0) {
        raw_.reset(new FileStore(FileStore::open_existing(path, capacity)));
    } else {
        cached_.reset(new CachedFileStore(CachedFileStore::open_existing(path, capacity, cache_pages)));
    }
    leases.swap(restored);
}


CachedFileStore::Stats RegionStore::cache_stats() const {
    const std::lock_guard lock(mutex_);
    return cached_ ? cached_->cache_stats() : CachedFileStore::Stats{};
}

void RegionStore::read_backing(std::uint64_t offset, std::span<std::byte> out) {
    if (cached_) {
        cached_->read(offset, out);
    } else {
        raw_->read(offset, out);
    }
}

void RegionStore::write_backing(std::uint64_t offset, std::span<const std::byte> data) {
    if (cached_) {
        cached_->write(offset, data);
    } else {
        raw_->write(offset, data);
    }
}

ExtentAllocator::Stats RegionStore::stats() const {
    const std::lock_guard lock(mutex_);
    return allocator_.stats();
}

std::optional<RegionStore::Lease> RegionStore::allocate(std::uint64_t length,
                                                         std::uint64_t alignment) {
    const std::lock_guard lock(mutex_);
    return allocator_.allocate_prepared(length, alignment, this,
        [](void* owner, std::uint64_t start, std::uint64_t size) {
            static_cast<RegionStore*>(owner)->zero_extent(start, size);
        });
}

bool RegionStore::release(const Lease& lease) {
    const std::lock_guard lock(mutex_);
    return allocator_.release(lease);
}

std::uint64_t RegionStore::checked_offset(const Lease& lease, std::uint64_t relative,
                                           std::uint64_t size) const {
    if (!allocator_.is_live(lease)) {
        throw std::invalid_argument("Storam region lease is not live in this store");
    }
    if (relative > lease.length() || size > lease.length() - relative) {
        throw std::out_of_range("Storam transfer is outside the leased region");
    }
    // A live allocator lease ends at or below the FileStore capacity.
    return lease.offset() + relative;
}

void RegionStore::read(const Lease& lease, std::uint64_t relative_offset, std::span<std::byte> out) {
    const std::lock_guard lock(mutex_);
    const auto offset = checked_offset(lease, relative_offset, out.size());
    read_backing(offset, out);
}

void RegionStore::write(const Lease& lease, std::uint64_t relative_offset,
                        std::span<const std::byte> data) {
    const std::lock_guard lock(mutex_);
    const auto offset = checked_offset(lease, relative_offset, data.size());
    write_backing(offset, data);
}

void RegionStore::read_batch(std::span<const ReadRequest> requests) {
    const std::lock_guard lock(mutex_);
    execute_batch(requests,
        [&](const Lease& lease, std::uint64_t offset, std::size_t size) {
            return checked_offset(lease, offset, size);
        },
        [&](std::uint64_t offset, std::span<std::byte> bytes) { read_backing(offset, bytes); });
}

void RegionStore::write_batch(std::span<const WriteRequest> requests) {
    const std::lock_guard lock(mutex_);
    execute_batch(requests,
        [&](const Lease& lease, std::uint64_t offset, std::size_t size) {
            return checked_offset(lease, offset, size);
        },
        [&](std::uint64_t offset, std::span<const std::byte> bytes) { write_backing(offset, bytes); });
}

void RegionStore::copy(const Lease& source, std::uint64_t source_offset,
                       const Lease& destination, std::uint64_t destination_offset,
                       std::uint64_t length) {
    const std::lock_guard lock(mutex_);
    const auto from = checked_offset(source, source_offset, length);
    const auto to = checked_offset(destination, destination_offset, length);
    if (length == 0 || from == to) {
        return;
    }

    const auto order = to > from && to - from < length
        ? RegionCopyOrder::descending : RegionCopyOrder::ascending;
    std::array<std::byte, 4096> scratch;
    std::uint64_t completed = 0;
    while (completed != length) {
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(length - completed,
                                                                          scratch.size()));
        const auto position = order == RegionCopyOrder::descending
            ? length - completed - chunk : completed;
        const auto bytes = std::span(scratch).first(chunk);
        try {
            read_backing(from + position, bytes);
        } catch (const TransferError& error) {
            throw RegionCopyError(error, RegionCopyPhase::read_source, order,
                                  completed, position, chunk, 0);
        }
        try {
            write_backing(to + position, bytes);
        } catch (const TransferError& error) {
            throw RegionCopyError(error, RegionCopyPhase::write_destination, order,
                                  completed, position, chunk, error.confirmed_bytes());
        }
        completed += chunk;
    }
}

void RegionStore::fill(const Lease& lease, std::uint64_t offset, std::uint64_t length,
                       std::byte value) {
    const std::lock_guard lock(mutex_);
    const auto start = checked_offset(lease, offset, length);
    fill_absolute(start, length, value);
}

void RegionStore::fill_absolute(std::uint64_t start, std::uint64_t length, std::byte value) {
    if (length == 0) {
        return;
    }
    const auto write_pattern = [&](std::span<const std::byte> pattern) {
        std::size_t confirmed = 0;
        while (confirmed < length) {
            const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(
                length - confirmed, pattern.size()));
            try {
                write_backing(start + confirmed, pattern.first(chunk));
            } catch (const TransferError& failure) {
                throw TransferError(failure, confirmed + failure.confirmed_bytes());
            }
            confirmed += chunk;
        }
    };
    static constexpr std::array<std::byte, 4096> zeros{};
    if (value == std::byte{}) {
        write_pattern(zeros);
    } else {
        std::array<std::byte, 4096> pattern;
        pattern.fill(value);
        write_pattern(pattern);
    }
}

void RegionStore::zero_extent(std::uint64_t start, std::uint64_t length) {
    try {
        fill_absolute(start, length, std::byte{});
    } catch (const TransferError& error) {
        // Do not expose internal zero-fill transfer offsets or progress as a
        // user-requested read/write. Preserve the native code and message.
        throw std::system_error(error);
    }
}

bool RegionStore::write_if_equal(const Lease& lease, std::uint64_t offset,
                                 std::span<const std::byte> expected,
                                 std::span<const std::byte> replacement) {
    if (expected.size() != replacement.size()) {
        throw std::invalid_argument("Storam conditional write requires equal buffer lengths");
    }
    const std::lock_guard lock(mutex_);
    const auto start = checked_offset(lease, offset, expected.size());
    if (expected.empty()) {
        return true;
    }

    std::array<std::byte, 4096> scratch;
    for (std::size_t checked = 0; checked < expected.size();) {
        const auto amount = std::min(expected.size() - checked, scratch.size());
        const auto observed = std::span(scratch).first(amount);
        try {
            read_backing(start + checked, observed);
        } catch (const TransferError& failure) {
            // Read progress was into private scratch. No replacement write
            // has started; preserve the native error without write progress.
            throw std::system_error(failure);
        }
        if (!std::ranges::equal(observed, expected.subspan(checked, amount))) {
            return false;
        }
        checked += amount;
    }

    // Deliberately preserve FileStore's TransferError and lower-bound prefix
    // reporting if the replacement fails after the comparison completes.
    write_backing(start, replacement);
    return true;
}

void RegionStore::sync() {
    const std::lock_guard lock(mutex_);
    if (cached_) {
        cached_->sync();
    } else {
        raw_->sync();
    }
}
} // namespace storam
