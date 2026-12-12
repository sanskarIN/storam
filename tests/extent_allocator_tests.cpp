#include "storam/extent_allocator.hpp"

#include <array>
#include <atomic>
#include <bitset>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using storam::ExtentAllocator;
using Lease = ExtentAllocator::Lease;
using Bits = std::bitset<8>;

void require(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}

template<class Expected, class Operation>
void rejects(Operation operation) {
    try {
        operation();
    } catch (const Expected&) {
        return;
    }
    throw std::runtime_error("expected error was not thrown");
}

std::optional<std::size_t> oracle(const Bits& used, std::size_t total, std::size_t length,
                                  std::size_t alignment) {
    for (std::size_t begin = 0; begin < total; ++begin) {
        if (begin % alignment != 0 || length > total - begin) {
            continue;
        }
        bool open = true;
        for (std::size_t i = begin; i < begin + length; ++i) {
            if (used.test(i)) { open = false; break; }
        }
        if (open) { return begin; }
    }
    return std::nullopt;
}

std::size_t longest_free(const Bits& occupied, std::size_t total) {
    std::size_t longest = 0;
    std::size_t run = 0;
    for (std::size_t i = 0; i < total; ++i) {
        if (occupied.test(i)) { run = 0; } else { ++run; }
        if (run > longest) { longest = run; }
    }
    return longest;
}

void compare_stats(const ExtentAllocator& arena, const Bits& occupied, std::size_t expected_live) {
    const auto stats = arena.stats();
    require(stats.free_bytes == arena.capacity() - occupied.count(), "wrong free byte count");
    require(stats.largest_free_extent == longest_free(occupied, arena.capacity()), "wrong coalesced gap");
    require(stats.live_extents == expected_live, "wrong live extent count");
}

std::size_t test_all_tiny_occupancies() {
    std::size_t cases = 0;
    for (std::size_t total = 1; total <= 8; ++total) {
        for (unsigned mask = 0; mask < (1U << total); ++mask) {
            const Bits occupied(mask);
            for (std::size_t length = 1; length <= total + 1; ++length) {
                for (const std::size_t alignment : {1U, 2U, 4U, 8U, 16U}) {
                    ExtentAllocator arena(total);
                    std::array<std::optional<Lease>, 8> bytes;
                    for (std::size_t i = 0; i < total; ++i) {
                        bytes[i] = arena.allocate(1);
                        require(bytes[i] && bytes[i]->offset() == i, "failed to model initial unit extents");
                    }
                    for (std::size_t i = 0; i < total; ++i) {
                        if (!occupied.test(i)) { require(arena.release(*bytes[i]), "failed to build mask"); }
                    }
                    compare_stats(arena, occupied, occupied.count());
                    const auto expected = oracle(occupied, total, length, alignment);
                    const auto actual = arena.allocate(length, alignment);
                    require(actual.has_value() == expected.has_value(), "oracle found a different fit");
                    if (actual) {
                        require(actual->offset() == *expected && actual->length() == length,
                                "allocator did not return the lowest aligned fit");
                        auto updated = occupied;
                        for (auto i = *expected; i < *expected + length; ++i) { updated.set(i); }
                        compare_stats(arena, updated, occupied.count() + 1);
                        require(arena.release(*actual), "failed to release new model extent");
                        require(!arena.release(*actual), "duplicate lease was accepted");
                    }
                    compare_stats(arena, occupied, occupied.count());
                    ++cases;
                }
            }
        }
    }
    return cases;
}

void test_limits_and_lease_authority() {
    constexpr auto limit = ExtentAllocator::max_capacity;
    const auto extreme = std::numeric_limits<std::uint64_t>::max();
    rejects<std::invalid_argument>([] { ExtentAllocator invalid(0); });
    rejects<std::invalid_argument>([&] { ExtentAllocator invalid(extreme); });
    ExtentAllocator arena(limit);
    rejects<std::invalid_argument>([&] { (void)arena.allocate(0); });
    for (const auto invalid : {std::uint64_t{0}, std::uint64_t{3}, limit * 2, extreme}) {
        rejects<std::invalid_argument>([&] { (void)arena.allocate(1, invalid); });
    }
    require(!arena.allocate(extreme), "overflow-size request accepted");
    const auto whole = arena.allocate(limit, limit);
    require(whole && whole->offset() == 0 && whole->length() == limit, "whole capacity did not fit");
    require(!arena.allocate(1) && arena.stats().free_bytes == 0, "full arena accepted one byte");
    ExtentAllocator another(limit);
    const auto foreign = another.allocate(limit, limit);
    require(foreign && !arena.release(*foreign) && !another.release(*whole),
            "foreign lease released a matching offset and id");
    require(arena.release(*whole), "failed to release full-size extent");
    const auto replacement = arena.allocate(limit, limit);
    require(replacement && !arena.release(*whole) && arena.release(*replacement),
            "stale lease released a replacement");
    require(arena.stats().largest_free_extent == limit, "full capacity was not restored");
}

void test_table_limit() {
    ExtentAllocator arena(4096);
    std::array<std::optional<Lease>, ExtentAllocator::max_live_extents> live;
    for (std::size_t i = 0; i < live.size(); ++i) {
        live[i] = arena.allocate(1);
        require(live[i] && live[i]->offset() == i, "metadata filled early");
    }
    const auto full = arena.stats();
    require(full.live_extents == live.size() && full.free_bytes > 1, "metadata fixture invalid");
    require(!arena.allocate(1), "full metadata accepted a request despite free data bytes");
    require(arena.stats().largest_free_extent == full.largest_free_extent,
            "table exhaustion mutated state");
    const auto old = *live[0];
    require(arena.release(old), "failed to free a slot in full table");
    const auto fresh = arena.allocate(1);
    require(fresh && fresh->offset() == 0 && !arena.release(old) && arena.release(*fresh),
            "wrong slot reuse after metadata exhaustion");
    for (std::size_t i = 1; i < live.size(); ++i) {
        require(arena.release(*live[i]), "failed to free a table entry");
    }
    require(arena.stats().largest_free_extent == arena.capacity(), "holes were not fully coalesced");
}

void test_concurrent_distinct_leases() {
    constexpr std::size_t workers = 4, each = 16;
    ExtentAllocator arena(workers * each * 4);
    std::array<std::optional<Lease>, workers * each> result;
    std::atomic<bool> ok{true};
    {
        std::vector<std::jthread> threads;
        for (std::size_t worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                try {
                    for (std::size_t i = 0; i < each; ++i) {
                        result[worker * each + i] = arena.allocate(4, 4);
                    }
                } catch (...) { ok.store(false); }
            });
        }
    }
    require(ok.load() && arena.stats().free_bytes == 0, "concurrent fill failed");
    std::bitset<workers * each> seen;
    for (const auto& lease : result) {
        require(lease && lease->length() == 4 && lease->offset() % 4 == 0,
                "invalid concurrent lease");
        const auto index = static_cast<std::size_t>(lease->offset() / 4);
        require(index < seen.size() && !seen.test(index), "overlapping concurrent leases");
        seen.set(index);
    }
    for (const auto& lease : result) { require(arena.release(*lease), "cannot release concurrent lease"); }
    require(arena.stats().largest_free_extent == arena.capacity(), "concurrent fill leaked extents");
}
} // namespace

int main() {
    try {
        const auto exhaustive_cases = test_all_tiny_occupancies();
        require(exhaustive_cases == 20480, "exhaustive case count changed");
        test_limits_and_lease_authority();
        test_table_limit();
        test_concurrent_distinct_leases();
        std::cout << "PASS: " << exhaustive_cases
                  << " tiny oracle cases, stale/foreign leases, bounds, table limit and concurrency\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
