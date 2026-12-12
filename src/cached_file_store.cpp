#include "storam/cached_file_store.hpp"
#include "transfer_progress.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace storam {
namespace {
std::size_t check_pages(std::size_t pages) {
    if (pages > CachedFileStore::max_pages) {
        throw std::invalid_argument("Storam cache is limited to 64 pages");
    }
    return pages;
}
void count_one(std::uint64_t& value) noexcept {
    if (value != std::numeric_limits<std::uint64_t>::max()) {
        ++value;
    }
}
} // namespace

CachedFileStore::CachedFileStore(const std::filesystem::path& path, std::uint64_t capacity,
                                 std::size_t pages, bool create)
    : page_limit_(check_pages(pages)),
      payload_(page_limit_ * page_size),
      store_(create ? FileStore::create_new(path, capacity)
                    : FileStore::open_existing(path, capacity)) {
    for (std::size_t i = 0; i < page_limit_; ++i) {
        entries_[i].slot = i;
    }
}

CachedFileStore CachedFileStore::create_new(const std::filesystem::path& path,
                                            std::uint64_t capacity, std::size_t pages) {
    return CachedFileStore(path, capacity, pages, true);
}
CachedFileStore CachedFileStore::open_existing(const std::filesystem::path& path,
                                               std::uint64_t expected_capacity, std::size_t pages) {
    return CachedFileStore(path, expected_capacity, pages, false);
}

CachedFileStore::Stats CachedFileStore::cache_stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}
std::span<std::byte> CachedFileStore::page_bytes(std::size_t slot) noexcept {
    return std::span(payload_).subspan(slot * page_size, page_size);
}
void CachedFileStore::check_range(std::uint64_t offset, std::size_t size) const {
    if (offset > capacity() || size > capacity() - offset) {
        throw std::out_of_range("Storam cached transfer is outside the file capacity");
    }
}
void CachedFileStore::invalidate(std::size_t entry) noexcept {
    const auto removed = entries_[entry];
    for (auto i = entry + 1; i < stats_.resident_pages; ++i) {
        entries_[i - 1] = entries_[i];
    }
    --stats_.resident_pages;
    entries_[stats_.resident_pages] = removed;
}

std::size_t CachedFileStore::load_or_find(std::uint64_t page) {
    std::size_t position = 0;
    while (position < stats_.resident_pages && entries_[position].page != page) {
        ++position;
    }
    if (position == stats_.resident_pages) {
        count_one(stats_.page_misses);
        if (stats_.resident_pages == page_limit_) {
            invalidate(page_limit_ - 1);
            count_one(stats_.evictions);
        }
        position = stats_.resident_pages;
        const auto start = page * page_size;
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(page_size, capacity() - start));
        // Publish metadata only after the full page fills. A failed read
        // leaves this slot inactive even if the native I/O changed its bytes.
        store_.read(start, page_bytes(entries_[position].slot).first(size));
        entries_[position].page = page;
        ++stats_.resident_pages;
    } else {
        count_one(stats_.page_hits);
    }
    const auto chosen = entries_[position];
    while (position != 0) {
        entries_[position] = entries_[position - 1];
        --position;
    }
    entries_[0] = chosen;
    return chosen.slot;
}

void CachedFileStore::read(std::uint64_t offset, std::span<std::byte> out) {
    check_range(offset, out.size());
    if (out.empty()) {
        return;
    }
    const std::lock_guard lock(mutex_);
    if (page_limit_ == 0) {
        store_.read(offset, out);
        return;
    }
    detail::report_transfer_progress([&](std::size_t& confirmed) {
        while (!out.empty()) {
            const auto within = static_cast<std::size_t>(offset % page_size);
            const auto amount = std::min(out.size(), page_size - within);
            const auto slice = page_bytes(load_or_find(offset / page_size)).subspan(within, amount);
            std::ranges::copy(slice, out.begin());
            confirmed += amount;
            out = out.subspan(amount);
            offset += amount;
        }
    });
}

void CachedFileStore::write(std::uint64_t offset, std::span<const std::byte> data) {
    check_range(offset, data.size());
    if (data.empty()) {
        return;
    }
    const std::lock_guard lock(mutex_);
    const auto first = offset / page_size;
    const auto last = (offset + data.size() - 1) / page_size;
    // Invalidate before I/O: FileStore can fail after writing some bytes.
    // Affected cached pages must not survive either success or partial failure.
    for (std::size_t i = 0; i < stats_.resident_pages;) {
        const auto page = entries_[i].page;
        if (page >= first && page <= last) {
            invalidate(i);
        } else {
            ++i;
        }
    }
    store_.write(offset, data);
}

void CachedFileStore::sync() {
    const std::lock_guard lock(mutex_);
    store_.sync();
}
} // namespace storam
