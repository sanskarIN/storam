#include "storam/cached_file_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
using storam::CachedFileStore;
constexpr std::size_t page = CachedFileStore::page_size;
namespace fs = std::filesystem;
void require(bool valid, const char* message) {
    if (!valid) { throw std::runtime_error(message); }
}
template<class Expected, class Call>
void rejects(Call call, const char* message) {
    try { call(); } catch (const Expected&) { return; }
    throw std::runtime_error(message);
}

void test_lru_and_reopen(const fs::path& path) {
    constexpr std::uint64_t capacity = 4 * page + 3;
    {
        auto cache = CachedFileStore::create_new(path, capacity, 2);
        std::array<std::byte, 1> byte{};
        for (const auto offset : {0U * page, page, 0U * page, 2 * page, page}) {
            byte.front() = std::byte{0xff};
            cache.read(offset, byte);
            require(byte.front() == std::byte{}, "cache returns nonzero fresh data");
        }
        const auto observed = cache.cache_stats();
        require(observed.resident_pages == 2 && observed.page_hits == 1 &&
                observed.page_misses == 4 && observed.evictions == 2, "unexpected LRU trace");
        std::array payload{std::byte{0xaa}, std::byte{0xbb}, std::byte{0xcc}};
        cache.write(2 * page - 1, payload);
        require(cache.cache_stats().resident_pages == 0, "cross-page write did not invalidate both pages");
        std::array<std::byte, 5> window{};
        cache.read(2 * page - 2, window);
        require(window == std::array{std::byte{}, payload[0], payload[1], payload[2], std::byte{}},
                "cross-page write/read mismatch");
        cache.write(capacity - 1, std::span(payload).first(1));
        cache.read(capacity - 1, byte);
        require(byte.front() == payload.front(), "partial-tail page mismatch");
        cache.read(capacity, {});
        cache.write(capacity, {});
        rejects<std::out_of_range>([&] { cache.read(capacity - 1, window); }, "read past end accepted");
        rejects<std::out_of_range>([&] { cache.write(std::numeric_limits<std::uint64_t>::max(), payload); },
                                   "overflowing write accepted");
        require(window[1] == payload[0], "invalid read modified the output");
        cache.sync();
    }
    auto uncached = CachedFileStore::open_existing(path, capacity, 0);
    std::array<std::byte, 3> window{};
    uncached.read(2 * page - 1, window);
    require(window == std::array{std::byte{0xaa}, std::byte{0xbb}, std::byte{0xcc}},
            "file did not persist write-through bytes");
    uncached.read(capacity - 3, window);
    require(window == std::array{std::byte{}, std::byte{}, std::byte{0xaa}}, "reopen tail mismatch");
    require(uncached.cache_stats().page_misses == 0, "disabled cache accounted a miss");
}

#ifdef _WIN32
void test_exclusive_backing_handle(const fs::path& path) {
    const std::array payload{std::byte{0x42}, std::byte{0x67}};
    const auto refuses_sharing = [](const auto& open) {
        try { open(); }
        catch (const std::system_error& error) {
            require(error.code() == std::error_code(ERROR_SHARING_VIOLATION, std::system_category()),
                    "second opener did not preserve the native sharing error");
            return;
        }
        throw std::runtime_error("second writable Storam opener bypassed exclusive sharing");
    };
    {
        auto owner = CachedFileStore::create_new(path, page + 1, 1);
        owner.write(page - 1, payload);
        std::array<std::byte, payload.size()> observed{};
        owner.read(page - 1, observed);
        require(observed == payload, "exclusive fixture did not warm exact backing bytes");
        const auto before = owner.cache_stats();
        refuses_sharing([&] { (void)storam::FileStore::open_existing(path, page + 1); });
        refuses_sharing([&] { (void)CachedFileStore::open_existing(path, page + 1, 1); });
        const auto after = owner.cache_stats();
        require(before.resident_pages == after.resident_pages && before.page_hits == after.page_hits &&
                    before.page_misses == after.page_misses && before.evictions == after.evictions,
                "rejected second open changed owner cache statistics");
        owner.sync();
    }
    auto reopened = CachedFileStore::open_existing(path, page + 1, 1);
    std::array<std::byte, payload.size()> observed{};
    reopened.read(page - 1, observed);
    require(observed == payload, "payload changed across failed opens or owner close");
}
#endif

void test_concurrency(const fs::path& path) {
    auto cache = CachedFileStore::create_new(path, 2 * page, 1);
    std::atomic<bool> good{true};
    {
        std::jthread left([&] {
            try {
                for (int i = 0; i < 50; ++i) {
                    std::array written{std::byte{0x11}, static_cast<std::byte>(i)};
                    std::array<std::byte, 2> observed{};
                    cache.write(0, written);
                    cache.read(0, observed);
                    if (observed != written) { good.store(false); }
                }
            } catch (...) { good.store(false); }
        });
        std::jthread right([&] {
            try {
                for (int i = 0; i < 50; ++i) {
                    std::array written{std::byte{0x22}, static_cast<std::byte>(i)};
                    std::array<std::byte, 2> observed{};
                    cache.write(page, written);
                    cache.read(page, observed);
                    if (observed != written) { good.store(false); }
                }
            } catch (...) { good.store(false); }
        });
    }
    require(good.load(), "parallel disjoint transfers disagree");
}

void test_reference_trace(const fs::path& root) {
    constexpr std::size_t total = 3 * page + 19;
    for (const std::size_t limit : {0U, 1U, 2U, 3U, 64U}) {
        const auto path = root / ("trace-" + std::to_string(limit) + ".store");
        std::vector<std::byte> expected(total);
        {
            auto store = CachedFileStore::create_new(path, total, limit);
            std::uint32_t state = 0x32845fabU;
            auto draw = [&] {
                state = state * 1664525U + 1013904223U;
                return static_cast<std::size_t>(state >> 8);
            };
            for (unsigned step = 0; step < 2048; ++step) {
                const auto offset = draw() % (total + 1);
                const auto length = std::min(draw() % 257, total - offset);
                std::array<std::byte, 256> buffer{};
                if (draw() % 3 == 0) {
                    auto input = std::span(buffer).first(length);
                    for (auto& byte : input) { byte = static_cast<std::byte>(draw() & 0xffU); }
                    store.write(offset, input);
                    std::ranges::copy(input, std::span(expected).subspan(offset).begin());
                } else {
                    auto output = std::span(buffer).first(length);
                    store.read(offset, output);
                    require(std::ranges::equal(output, std::span(expected).subspan(offset, length)),
                            "reference trace read differs");
                }
                require(store.cache_stats().resident_pages <= limit, "cache exceeded frame budget");
            }
            store.sync();
        }
        {
            auto store = CachedFileStore::open_existing(path, total, limit);
            std::vector<std::byte> actual(total);
            store.read(0, actual);
            require(actual == expected, "reference trace reopened image differs");
        }
        require(fs::remove(path), "reference fixture cleanup failed");
    }
}
} // namespace

int main() {
    try {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto dir = fs::current_path() / ("cache-tests-" + std::to_string(tick));
        if (!fs::create_directory(dir)) { throw std::runtime_error("cannot reserve test directory"); }
        const auto control = dir / "invalid.store";
        rejects<std::invalid_argument>([&] { CachedFileStore::create_new(control, 1, 65); },
                                       "improper page limit accepted");
        require(!fs::exists(control), "invalid configuration created a file");
        constexpr std::uint64_t class_32_gib = 32ULL * 1024 * 1024 * 1024;
        rejects<std::invalid_argument>(
            [&] { CachedFileStore::create_new(control, class_32_gib, 1); },
            "cache must not bypass the store capacity limit");
        require(!fs::exists(control), "wide cache configuration created a backing file");
        rejects<std::invalid_argument>(
            [&] { CachedFileStore::open_existing(control, class_32_gib, 1); },
            "checked cache reopen must reject wide capacity before opening a missing path");
        const auto lru = dir / "lru.store";
        const auto parallel = dir / "parallel.store";
        test_lru_and_reopen(lru);
#ifdef _WIN32
        const auto exclusive = dir / "exclusive.store";
        test_exclusive_backing_handle(exclusive);
        require(fs::remove(exclusive), "exclusive fixture cleanup failed");
#endif
        test_concurrency(parallel);
        test_reference_trace(dir);
        require(fs::remove(lru) && fs::remove(parallel) && fs::remove(dir), "cleanup failed");
        std::cout << "PASS: bounds, LRU, unaligned transfers, tail, reopen, concurrency, 10240 reference operations\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
