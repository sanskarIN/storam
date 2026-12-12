#include "storam/region_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using storam::RegionStore;
namespace fs = std::filesystem;
void require(bool ok, const char* reason) {
    if (!ok) { throw std::runtime_error(reason); }
}
template<class Failure, class Operation>
void rejects(Operation operation) {
    try { operation(); } catch (const Failure&) { return; }
    throw std::runtime_error("missing expected error");
}

void test_mapping_and_reuse(const fs::path& first, const fs::path& second) {
    constexpr std::uint64_t capacity = 24000;
    constexpr std::uint64_t bulk = 8195;
    auto direct_factory = &RegionStore::create_new;
    auto store = direct_factory(first, capacity);
    auto unrelated = RegionStore::create_new(second, capacity);
    const auto a = store.allocate(bulk, 4);
    const auto b = store.allocate(4, 16);
    const auto other_lease = unrelated.allocate(bulk, 4);
    require(a && b && other_lease && a->offset() == 0 && b->offset() == 8208, "wrong region fit");
    const std::vector payload(static_cast<std::size_t>(bulk), std::byte{0x85});
    std::array expected{std::byte{0x40}, std::byte{0x41}, std::byte{0x42}, std::byte{0x43}};
    store.write(*a, 0, payload);
    store.write(*b, 0, expected);
    std::array<std::byte, 4> observed{};
    store.read(*b, 0, observed);
    require(observed == expected, "relative filter mapped to wrong absolute bytes");
    store.read(*a, bulk, {});
    store.write(*a, bulk, {});
    rejects<std::out_of_range>([&] { store.read(*a, bulk - 1, observed); });
    rejects<std::out_of_range>([&] { store.write(*a, std::numeric_limits<std::uint64_t>::max(), {}); });
    rejects<std::invalid_argument>([&] { store.read(*other_lease, 0, {}); });
    require(!store.release(*other_lease) && observed == expected, "invalid call changed state");
    require(store.release(*a) && !store.release(*a), "duplicate release not rejected");
    const auto reused = store.allocate(bulk, 4);
    require(reused && reused->offset() == a->offset(), "did not reuse first fitting extent");
    rejects<std::invalid_argument>([&] { store.write(*a, 0, {}); });
    require(!store.release(*a) && !store.allocate(capacity), "stale lease or unavailable gap accepted");
    std::vector zeroed(static_cast<std::size_t>(bulk), std::byte{0xff});
    store.read(*reused, 0, zeroed);
    require(std::ranges::all_of(zeroed, [](auto byte) { return byte == std::byte{}; }),
            "reused extent exposed previous bytes");
    store.read(*b, 0, observed);
    require(observed == expected, "zeroing a reused extent changed its neighbor");
    store.sync();
}

void test_stale_race(const fs::path& path) {
    auto store = RegionStore::create_new(path, 4096);
    const auto old = store.allocate(4096);
    require(old.has_value(), "missing race lease");
    std::barrier gate(2);
    std::atomic<bool> unexpected{false};
    bool released = false;
    std::optional<RegionStore::Lease> replacement;
    {
        std::jthread writer([&] {
            gate.arrive_and_wait();
            const std::array data{std::byte{0xf1}, std::byte{0xf2}};
            try {
                for (int i = 0; i < 32; ++i) { store.write(*old, 0, data); }
            } catch (const std::invalid_argument&) {
                // Release may win the race; after it wins no old write may pass.
            } catch (...) { unexpected.store(true); }
        });
        gate.arrive_and_wait();
        released = store.release(*old);
        if (released) { replacement = store.allocate(4096); }
        if (replacement) {
            const std::array expected{std::byte{0x20}, std::byte{0x21}};
            store.write(*replacement, 0, expected);
        }
    }
    require(!unexpected.load() && released && replacement.has_value(), "release race did not finish");
    std::array<std::byte, 2> output{};
    store.read(*replacement, 0, output);
    require(output == std::array{std::byte{0x20}, std::byte{0x21}}, "old lease wrote into replacement");
}

void test_batch_order_and_preflight(const fs::path& path) {
    auto store = RegionStore::create_new(path, 256);
    const auto first = store.allocate(16);
    const auto second = store.allocate(16, 32);
    require(first && second, "batch fixture allocation failed");

    const std::array alpha{std::byte{0x11}, std::byte{0x12}, std::byte{0x13}};
    const std::array beta{std::byte{0x21}, std::byte{0x22}};
    const std::array good{
        RegionStore::WriteRequest{*first, 0, alpha},
        RegionStore::WriteRequest{*first, 1, beta},
        RegionStore::WriteRequest{*second, 0, alpha},
        RegionStore::WriteRequest{*second, second->length(), {}},
    };
    store.write_batch(good);
    std::array<std::byte, 3> first_out{};
    std::array<std::byte, 3> second_out{};
    const std::array read{
        RegionStore::ReadRequest{*first, 0, first_out},
        RegionStore::ReadRequest{*second, 0, second_out},
    };
    store.read_batch(read);
    require(first_out == std::array{alpha[0], beta[0], beta[1]} && second_out == alpha,
            "ordered batch overlaps or disjoint ranges are wrong");

    first_out.fill(std::byte{0x99});
    const std::array escaped_read{
        RegionStore::ReadRequest{*first, 0, first_out},
        RegionStore::ReadRequest{*second, second->length() - 1, second_out},
    };
    rejects<std::out_of_range>([&] { store.read_batch(escaped_read); });
    require(std::ranges::all_of(first_out, [](auto byte) { return byte == std::byte{0x99}; }),
            "a failed whole-batch preflight modified earlier output");

    require(store.release(*second), "cannot retire second batch range");
    const auto reused = store.allocate(16, 32);
    require(reused && reused->offset() == second->offset(), "batch reuse fixture failed");
    const std::array stale_write{
        RegionStore::WriteRequest{*first, 0, beta},
        RegionStore::WriteRequest{*second, 0, {}},
    };
    rejects<std::invalid_argument>([&] { store.write_batch(stale_write); });
    store.read(*first, 0, first_out);
    require(first_out == std::array{alpha[0], beta[0], beta[1]}, "earlier write ran before stale lease check");
    // The first read changes a later descriptor through a writable object
    // representation. The second read must use its already-validated mapping.
    const auto trigger = store.allocate(8);
    require(trigger.has_value(), "missing alias fixture region");
    const auto replacement_offset = std::numeric_limits<std::uint64_t>::max();
    store.write(*trigger, 0, std::as_bytes(std::span(&replacement_offset, 1)));
    std::array<std::byte, 3> alias_out{};
    std::array descriptors{
        RegionStore::ReadRequest{*trigger, 0, {}},
        RegionStore::ReadRequest{*first, 0, alias_out},
    };
    descriptors[0].bytes = std::as_writable_bytes(std::span(&descriptors[1].offset, 1));
    store.read_batch(descriptors);
    require(descriptors[1].offset == replacement_offset && alias_out == first_out,
            "batch reread a descriptor changed after preflight");
    store.read_batch({});
    store.write_batch({});
}

void test_copy_against_memmove(const fs::path& path) {
    constexpr std::size_t region_size = 23000;
    auto store = RegionStore::create_new(path, 36000);
    const auto region = store.allocate(region_size);
    const auto target = store.allocate(10500, 4);
    require(region && target, "copy fixture did not allocate");

    std::vector<std::byte> original(region_size), observed(region_size);
    for (std::size_t i = 0; i < original.size(); ++i) {
        original[i] = static_cast<std::byte>((i * 19 + (i / 257) * 31) % 251);
    }
    constexpr std::array<std::array<std::size_t, 2>, 7> offsets{
        {{5, 5}, {0, 1}, {1, 0}, {0, 4096}, {4096, 0}, {0, 11000}, {11000, 0}}
    };
    constexpr std::array<std::size_t, 7> lengths{0, 1, 4095, 4096, 4097, 8192, 10001};
    std::size_t cases = 0;
    for (const auto& pair : offsets) {
        for (auto length : lengths) {
            auto model = original;
            std::memmove(model.data() + pair[1], model.data() + pair[0], length);
            store.write(*region, 0, original);
            store.copy(*region, pair[0], *region, pair[1], length);
            store.read(*region, 0, observed);
            require(observed == model, "overlap case diverged from independent memmove");
            ++cases;
        }
    }
    require(cases == 49, "copy case count changed");

    store.write(*region, 0, original);
    store.copy(*region, 123, *target, 7, 10001);
    std::vector<std::byte> cross(10500);
    store.read(*target, 0, cross);
    std::vector<std::byte> expected(10500);
    std::ranges::copy(std::span(original).subspan(123, 10001), expected.begin() + 7);
    require(cross == expected, "distinct lease copy changed unrelated destination bytes");
    store.read(*region, 0, observed);
    require(observed == original, "disjoint copy changed its source");
    store.copy(*region, region->length(), *target, target->length(), 0);
    rejects<std::out_of_range>([&] { store.copy(*region, 0, *target, target->length(), 1); });
    rejects<std::out_of_range>([&] {
        store.copy(*region, 0, *target, 0, std::numeric_limits<std::uint64_t>::max());
    });
}

void test_fill_against_model(const fs::path& path) {
    auto store = RegionStore::create_new(path, 18000);
    const auto region = store.allocate(16000);
    const auto neighbor = store.allocate(32);
    require(region && neighbor, "fill fixture did not allocate");
    const std::array sentinel{std::byte{0x62}};
    store.write(*neighbor, 0, sentinel);
    std::vector<std::byte> base(16000), observed(16000);
    for (std::size_t i = 0; i < base.size(); ++i) {
        base[i] = static_cast<std::byte>((i * 13 + (i / 71)) % 251);
    }
    constexpr std::array<std::size_t, 7> lengths{0, 1, 4095, 4096, 4097, 8193, 12000};
    constexpr std::array<std::byte, 3> values{std::byte{0}, std::byte{0x5f}, std::byte{0xff}};
    std::size_t cases = 0;
    for (const std::size_t offset : {0U, 1U, 3999U}) {
        for (auto length : lengths) {
            for (auto value : values) {
                store.write(*region, 0, base);
                auto expected = base;
                std::ranges::fill(std::span(expected).subspan(offset, length), value);
                store.fill(*region, offset, length, value);
                store.read(*region, 0, observed);
                require(observed == expected, "byte fill differs from independent in-memory image");
                ++cases;
            }
        }
    }
    require(cases == 63, "fill oracle case count changed");
    store.fill(*region, region->length(), 0, std::byte{0xff});
    store.fill(*region, 0, region->length(), std::byte{0x5e});
    store.read(*region, 0, observed);
    require(std::ranges::all_of(observed, [](auto byte) { return byte == std::byte{0x5e}; }),
            "full-length fill did not cover final byte");
    std::array<std::byte, 1> guard{};
    store.read(*neighbor, 0, guard);
    require(guard == sentinel, "full-length fill touched neighbor");
}

void test_conditional_write(const fs::path& path) {
    auto store = RegionStore::create_new(path, 16000);
    const auto range = store.allocate(14000);
    require(range.has_value(), "conditional fixture allocation failed");
    constexpr std::size_t length = 8200;
    std::vector<std::byte> original(length), expected(length), replacement(length), observed(length);
    for (std::size_t i = 0; i < length; ++i) {
        original[i] = static_cast<std::byte>((i * 17 + i / 113) % 251);
        replacement[i] = static_cast<std::byte>((i * 19 + i / 97) % 251);
    }
    store.write(*range, 37, original);
    for (const std::size_t i : {0U, 4095U, 4096U, 8199U}) {
        std::ranges::copy(original, expected.begin());
        expected[i] ^= std::byte{0xff};
        require(!store.write_if_equal(*range, 37, expected, replacement), "mismatch unexpectedly wrote");
        store.read(*range, 37, observed);
        require(observed == original, "mismatch changed the region");
    }
    require(store.write_if_equal(*range, 37, original, replacement), "complete match did not write");
    store.read(*range, 37, observed);
    require(observed == replacement, "full conditional write image differs");
    require(!store.write_if_equal(*range, 37, original, replacement), "old expected image unexpectedly matched");
    require(store.write_if_equal(*range, range->length(), {}, {}), "valid empty update failed");

    const std::array start{std::byte{0x81}, std::byte{0x82}};
    const std::array left{std::byte{0xa1}, std::byte{0xa2}};
    const std::array right{std::byte{0xb1}, std::byte{0xb2}};
    store.write(*range, 0, start);
    bool left_won = false, right_won = false, worker_ok = true;
    std::barrier gate(2);
    {
        std::jthread worker([&] {
            gate.arrive_and_wait();
            try { left_won = store.write_if_equal(*range, 0, start, left); }
            catch (...) { worker_ok = false; }
        });
        gate.arrive_and_wait();
        right_won = store.write_if_equal(*range, 0, start, right);
    }
    require(worker_ok && left_won != right_won, "same expected bytes did not produce exactly one winner");
    std::array<std::byte, 2> winner{};
    store.read(*range, 0, winner);
    require(winner == (left_won ? left : right), "winning update image differs");
}

void test_cached_region_composition(const fs::path& path, const fs::path& invalid) {
    constexpr std::size_t page = storam::CachedFileStore::page_size;
    constexpr std::size_t cap = 2 * page + 35;
    rejects<std::invalid_argument>([&] {
        (void)RegionStore::create_new_cached(invalid, cap, storam::CachedFileStore::max_pages + 1);
    });
    require(!fs::exists(invalid), "invalid cache page count opened a backing file");
    auto store = RegionStore::create_new_cached(path, cap, 2);
    const auto first = store.allocate(page - 16);
    const auto second = store.allocate(48);
    require(first && second && second->offset() == page - 16, "shared cache-page fixture allocation failed");

    std::array observed_first{std::byte{0xff}};
    std::array observed_next{std::byte{0xff}};
    store.read(*first, 0, observed_first);
    store.read(*second, 0, observed_next);
    store.read(*second, 16, observed_next);
    require(observed_first.front() == std::byte{} && observed_next.front() == std::byte{},
            "cached fresh region was not zeroed");
    auto stats = store.cache_stats();
    require(stats.resident_pages == 2 && stats.page_hits == 1 && stats.page_misses == 2,
            "region cache did not share the physical page as expected");

    const std::array bytes{std::byte{0x71}, std::byte{0x72}, std::byte{0x73}};
    const std::array batch{RegionStore::WriteRequest{*first, 1, bytes}};
    store.write_batch(batch);
    require(store.cache_stats().resident_pages == 1, "batch failed to invalidate the shared cache page");
    store.copy(*first, 1, *second, 15, bytes.size());
    require(store.cache_stats().resident_pages == 0, "copy failed to invalidate both destination pages");

    std::array<std::byte, 3> copied{};
    const std::array read{RegionStore::ReadRequest{*second, 15, copied}};
    store.read_batch(read);
    require(copied == bytes, "cross-page cached copy image wrong");
    store.fill(*second, 16, 1, std::byte{0x31});
    copied[1] = std::byte{0x31};
    require(store.write_if_equal(*second, 15, copied, bytes), "cached conditional update observed stale fill bytes");
    require(store.cache_stats().resident_pages == 0, "conditional write did not invalidate resident pages");
    store.read_batch(read);
    require(copied == bytes, "cached conditional write image wrong");

    const auto before = store.cache_stats();
    require(store.release(*first), "could not retire shared-page lease");
    const auto reused = store.allocate(page - 16);
    require(reused && reused->offset() == first->offset(), "cached fixture did not reuse the old gap");
    rejects<std::invalid_argument>([&] { store.read(*first, 1, copied); });
    stats = store.cache_stats();
    require(stats.page_hits == before.page_hits && stats.page_misses == before.page_misses &&
                stats.resident_pages == 1, "reuse/stale access did not preserve expected cache state");
    store.read(*reused, 1, copied);
    require(copied == std::array{std::byte{}, std::byte{}, std::byte{}}, "cache returned old lease data on reuse");
    store.read_batch(read);
    require(copied == bytes, "reused zeroing modified adjacent lease");
    store.sync();
}

void test_resume_existing(const fs::path& path, const fs::path& missing) {
    using Extent = RegionStore::LayoutExtent;
    constexpr std::uint64_t capacity = 9000;
    const std::array high{std::byte{0xAC}, std::byte{0xED}};
    const std::array low{std::byte{0x32}, std::byte{0x4B}};
    std::vector<RegionStore::Lease> old;
    {
        auto created = RegionStore::create_new(path, capacity);
        const auto low_lease = created.allocate(100);
        const auto gap = created.allocate(3990);
        const auto high_lease = created.allocate(20);
        require(low_lease && gap && high_lease && high_lease->offset() == 4090,
                "fixture placement");
        created.write(*low_lease, 0, low);
        created.write(*high_lease, 5, high); // across a cache-page boundary
        old = {*high_lease, *low_lease};
        created.sync();
    }
    const std::array layout{Extent{4090, 20}, Extent{0, 100}}; // deliberately unsorted
    auto result = old;
    const auto invalid = [&](std::span<const Extent> bad) {
        rejects<std::invalid_argument>([&] {
            (void)RegionStore::resume_existing(missing, capacity, bad, result, 1);
        });
        require(result.size() == 2 && result[0].offset() == 4090, "invalid restore modified output");
        require(!fs::exists(missing), "invalid restore created a backing file");
    };
    invalid(std::array{Extent{0, 0}});
    invalid(std::array{Extent{90, 20}, Extent{100, 2}});
    invalid(std::array{Extent{90, 20}, Extent{90, 20}});
    invalid(std::array{Extent{capacity - 1, 2}});
    invalid(std::array{Extent{capacity + 1, 1}});
    invalid(std::array{Extent{1, std::numeric_limits<std::uint64_t>::max()}});
    std::array<Extent, storam::ExtentAllocator::max_live_extents + 1> excessive{};
    for (std::size_t i = 0; i < excessive.size(); ++i) { excessive[i] = Extent{i, 1}; }
    invalid(excessive);
    rejects<std::invalid_argument>([&] {
        (void)RegionStore::resume_existing(missing, capacity, layout, result, 65);
    });
    rejects<std::system_error>([&] {
        (void)RegionStore::resume_existing(missing, capacity, layout, result);
    });
    rejects<std::invalid_argument>([&] {
        (void)RegionStore::resume_existing(path, capacity - 1, layout, result);
    });
    require(result.size() == 2 && result[0].offset() == 4090, "failed open modified output");
    for (const std::size_t pages : {1U, 0U}) {
        auto resumed = RegionStore::resume_existing(path, capacity, layout, result, pages);
        require(result.size() == 2 && result[0].offset() == 4090 && result[1].offset() == 0,
                "resume did not preserve input ordering");
        require(!resumed.release(old[0]), "pre-resume lease was accepted");
        auto observed = low;
        resumed.read(result[0], 5, observed);
        require(observed == high, "restored bytes changed or were zeroed");
        resumed.read(result[1], 0, observed);
        require(observed == low, "low restored bytes changed");
        const auto stats = resumed.stats();
        require(stats.live_extents == 2 && stats.free_bytes == 8880 &&
                stats.largest_free_extent == 4890, "restored free space incorrect");
        const auto gap = resumed.allocate(5);
        require(gap && gap->offset() == 100, "lowest restored gap selected incorrectly");
    }
    {
        std::array<Extent, storam::ExtentAllocator::max_live_extents> full{};
        for (std::size_t i = 0; i < full.size(); ++i) { full[i] = Extent{i, 1}; }
        auto restored = RegionStore::resume_existing(path, capacity, full, result);
        require(result.size() == full.size() && !restored.allocate(1), "restored slots limit");
        require(restored.release(result.front()) && restored.allocate(1), "restore slot did not release");
    }
    auto empty = RegionStore::resume_existing(path, capacity, {}, result);
    require(result.empty() && empty.stats().free_bytes == capacity, "empty layout not restored");
}

} // namespace

int main() {
    try {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto root = fs::current_path() / ("region-store-tests-" + std::to_string(stamp));
        require(fs::create_directory(root), "could not reserve scratch directory");
        const auto a = root / "first.store", b = root / "second.store", c = root / "race.store";
        test_mapping_and_reuse(a, b);
        test_stale_race(c);
        const auto d = root / "batch.store";
        test_batch_order_and_preflight(d);
        require(fs::remove(d), "batch fixture cleanup failed");
        const auto e = root / "copy.store";
        test_copy_against_memmove(e);
        require(fs::remove(e), "copy fixture cleanup failed");
        const auto f = root / "fill.store";
        test_fill_against_model(f);
        require(fs::remove(f), "fill fixture cleanup failed");
        const auto g = root / "conditional.store";
        test_conditional_write(g);
        require(fs::remove(g), "conditional fixture cleanup failed");
        const auto h = root / "cached-regions.store";
        test_cached_region_composition(h, root / "invalid-cache.store");
        require(fs::remove(h), "cached region fixture cleanup failed");
        const auto resume = root / "resume.store";
        test_resume_existing(resume, root / "resume-missing.store");
        require(fs::remove(resume), "resume fixture cleanup failed");
        require(fs::remove(a) && fs::remove(b) && fs::remove(c) && fs::remove(root), "cleanup failed");
        std::cout << "PASS: aligned disjoint mapping, strict relative bounds, stale/foreign leases, zero reuse, concurrent release, ordered batches and complete batch preflight and 49 memmove copy cases and 63 independent fill cases, conditional update mismatch/contention, cached region composition and zero reuse, trusted layout resume and checked reopen\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
