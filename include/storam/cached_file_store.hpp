#ifndef STORAM_CACHED_FILE_STORE_HPP
#define STORAM_CACHED_FILE_STORE_HPP

#include "storam/file_store.hpp"

#include <array>
#include <mutex>
#include <vector>

namespace storam {

// Exclusive owner of the backing FileStore. No external writers. The cache
// never contains data that has not already been sent to the backing file.
class CachedFileStore final {
public:
    static constexpr std::size_t page_size = 4096;
    static constexpr std::size_t max_pages = 64;
    struct Stats {
        std::size_t resident_pages{};
        std::uint64_t page_hits{};
        std::uint64_t page_misses{};
        std::uint64_t evictions{};
    };

    static CachedFileStore create_new(const std::filesystem::path& path,
                                      std::uint64_t capacity, std::size_t pages);
    static CachedFileStore open_existing(const std::filesystem::path& path,
                                         std::uint64_t expected_capacity, std::size_t pages);

    [[nodiscard]] std::uint64_t capacity() const noexcept { return store_.capacity(); }
    [[nodiscard]] Stats cache_stats() const;
    // TransferError reports only bytes already copied into out, not a
    // partially filled internal page. Bypassed reads report native progress.
    void read(std::uint64_t offset, std::span<std::byte> out);
    // Write-through reports backing progress without retaining touched pages.
    void write(std::uint64_t offset, std::span<const std::byte> data);
    void sync();

private:
    struct Entry {
        std::uint64_t page{};
        std::size_t slot{};
    };
    CachedFileStore(const std::filesystem::path& path, std::uint64_t capacity,
                    std::size_t pages, bool create);

    std::span<std::byte> page_bytes(std::size_t slot) noexcept;
    void check_range(std::uint64_t offset, std::size_t size) const;
    void invalidate(std::size_t entry) noexcept;
    std::size_t load_or_find(std::uint64_t page);

    // Active entries form an MRU-to-LRU prefix. Inactive entries retain free
    // slot ids; entries move but payload slots do not.
    const std::size_t page_limit_;
    std::vector<std::byte> payload_;
    std::array<Entry, max_pages> entries_{};
    mutable std::mutex mutex_;
    Stats stats_{};
    FileStore store_;
};
} // namespace storam
#endif
