#ifndef STORAM_PAGED_REGION_HPP
#define STORAM_PAGED_REGION_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>

namespace storam {
// Distinct on-disk format from the prototype FileStore's raw-byte format.
// Disk-backed logical capacity does NOT add physical RAM.
class PagedRegion final {
public:
    static constexpr std::uint64_t max_capacity = 128ULL * 1024 * 1024 * 1024;
    static constexpr std::uint32_t default_page_size = 4096;
    enum class CommitStage { staged, published, first_page_applied, data_synced, journal_removed };
    enum class SpillStage { before_page_write, after_page_write, before_page_read, before_index_flush };
    enum class IoKind { read, write, sync };
    struct Options {
        std::size_t resident_budget = 4 * 1024 * 1024;
        std::uint32_t page_size = default_page_size;
        // Opt-in maximum outstanding private transaction spill, in page units.
        // 0 preserves historical behavior: dirty pages are pinned in cache.
        // Spill is discarded on rollback/crash; only a published WAL commits data.
        std::uint64_t spill_budget_bytes = 0;
        // 0: disabled (legacy CLOCK behavior). >=2: bypass cache on
        // sequential clean read misses after N consecutive page accesses.
        std::uint32_t sequential_bypass_threshold = 0;
        // Optional bounded asynchronous sequential read-ahead (0: disabled).
        // Prefetch never evicts a cached page or publishes uncommitted data.
        // At most 16 speculative pages and one request are outstanding.
        std::uint32_t prefetch_pages = 0;
        // A bounded WAL record write buffer. 0 restores one-record-at-a-time I/O.
        // The buffer is clamped to 1 MiB and enlarged for a single full page.
        std::uint32_t wal_batch_bytes = 64 * 1024;
        // Spill consecutive dirty pages using a bounded coalescing buffer;
        // 0 disables; max effective size is 1 MiB.
        std::uint32_t spill_batch_bytes = 64 * 1024;
        // Coalesce adjacent backing writes and zero-page discards after WAL
        // publication. 0 disables; max effective batch is 1 MiB.
        std::uint32_t writeback_batch_bytes = 64 * 1024;
        // A fully aligned full-page write can bypass reading the old backing
        // or spilled page. Disable only for controlled A/B performance testing.
        bool avoid_read_on_full_page_write = true;
        // Fault injection / crash-test hook; must not be used for normal workloads.
        std::function<void(CommitStage)> commit_hook{};
        std::function<void(SpillStage, std::uint64_t)> spill_hook{};
        // Deterministic fault-test controls. The I/O hook runs AFTER each
        // successfully completed low-level read/write chunk, but BEFORE sync.
        // Production options should leave both fields unset.
        std::uint32_t test_io_chunk_bytes = 0;
        std::function<void(IoKind, const std::filesystem::path&, std::uint64_t,
                           std::size_t)> io_hook{};
    };
    struct Statistics {
        std::uint64_t cache_hits = 0, cache_misses = 0, clean_evictions = 0;
        std::uint64_t bytes_read = 0, bytes_written = 0, io_page_reads = 0;
        std::uint64_t commit_pages = 0, commits = 0, pressure_rejections = 0;
        std::uint64_t current_resident_bytes = 0, peak_resident_bytes = 0;
        std::uint64_t dirty_pages = 0, current_metadata_entries = 0;
        std::uint64_t spilled_pages = 0, spill_page_writes = 0, spill_page_reads = 0;
        std::uint64_t spill_write_calls = 0, batched_spill_evictions = 0;
        std::uint64_t spill_index_reads = 0, spill_index_writes = 0;
        std::uint64_t spill_checksum_checks = 0, spill_checksum_failures = 0;
        std::uint64_t direct_read_calls = 0, direct_read_bytes = 0;
        std::uint64_t probationary_evictions = 0;
        std::uint64_t wal_write_calls = 0, wal_peak_batch_bytes = 0;
        std::uint64_t zero_pages_punched = 0, zero_punch_fallbacks = 0;
        std::uint64_t writeback_calls = 0, writeback_batched_pages = 0;
        std::uint64_t committed_read_ops = 0, committed_read_bytes = 0;
        std::uint64_t full_overwrite_read_avoided = 0;
        std::uint64_t prefetch_requests=0, prefetch_loaded=0;
        std::uint64_t prefetch_useful_hits=0, prefetch_unused_drops=0;
        std::uint64_t prefetch_page_reads=0;
        std::uint64_t prefetch_discarded=0, prefetch_failures=0, prefetch_bytes_read=0;
    };

    static std::unique_ptr<PagedRegion> create_new(const std::filesystem::path& path,
                                                    std::uint64_t capacity,
                                                    Options options);
    static std::unique_ptr<PagedRegion> open_existing(const std::filesystem::path& path,
                                                       Options options);
    // Take exclusive backing ownership but refuse any WAL/staging entry;
    // unlike open_existing(), this never replays or removes recovery files.
    // Requires a private workspace with no external directory edits.
    static std::unique_ptr<PagedRegion> open_clean_existing(const std::filesystem::path& path,
                                                             Options options);
    static std::unique_ptr<PagedRegion> open_clean_existing(const std::filesystem::path& path) {
        return open_clean_existing(path, Options{});
    }
    static std::unique_ptr<PagedRegion> create_new(const std::filesystem::path& path,
                                                    std::uint64_t capacity) {
        return create_new(path, capacity, Options{});
    }
    static std::unique_ptr<PagedRegion> open_existing(const std::filesystem::path& path) {
        return open_existing(path, Options{});
    }
    ~PagedRegion();
    PagedRegion(const PagedRegion&) = delete;
    PagedRegion& operator=(const PagedRegion&) = delete;
    [[nodiscard]] std::uint64_t capacity() const noexcept;
    [[nodiscard]] std::uint64_t generation() const;
    [[nodiscard]] std::size_t resident_budget() const;
    // Shrink or grow the resident page cache at runtime; at least one page.
    // If no private spill budget exists, shrinking beyond pinned dirty pages
    // raises an exception without publishing the smaller budget.
    void set_resident_budget(std::size_t bytes);
    [[nodiscard]] Statistics statistics() const;
    // Wait until all already scheduled speculative reads have settled.
    // Intended for deterministic testing/measurement and controlled shutdown.
    void wait_for_prefetch();
    // Reads see uncommitted writes within the same object. Thread-safe per instance.
    void read(std::uint64_t offset, std::span<std::byte> out);
    // Read only the durable generation; ignores this object's uncommitted writes.
    // Concurrent read_committed calls may execute in parallel on POSIX.
    // Commit obtains exclusive publication ownership for the full operation.
    void read_committed(std::uint64_t offset, std::span<std::byte> out);
    // With spill disabled, insufficient dirty-page capacity rejects the
    // whole write before staging any of its bytes. Prior private writes
    // are retained. This admission guarantee does not cover allocation
    // or I/O failures, and does not change spill-enabled behavior.
    void write(std::uint64_t offset, std::span<const std::byte> in);
    // WAL commit. On failure after publication: close and reopen before further use.
    void commit();
    // Evict uncommitted changes, restore last committed generation.
    void rollback();
private:
    struct Impl;
    explicit PagedRegion(std::unique_ptr<Impl> impl) noexcept;
    static std::unique_ptr<PagedRegion> open_existing_impl(const std::filesystem::path& path,
                                                            Options options, bool allow_recovery);
    std::unique_ptr<Impl> impl_;
};
} // namespace storam
#endif
