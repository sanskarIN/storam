#include "storam/region_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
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
    auto store = RegionStore::create_new(first, capacity);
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
} // namespace

int main() {
    try {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto root = fs::current_path() / ("region-store-tests-" + std::to_string(stamp));
        require(fs::create_directory(root), "could not reserve scratch directory");
        const auto a = root / "first.store", b = root / "second.store", c = root / "race.store";
        test_mapping_and_reuse(a, b);
        test_stale_race(c);
        require(fs::remove(a) && fs::remove(b) && fs::remove(c) && fs::remove(root), "cleanup failed");
        std::cout << "PASS: aligned disjoint mapping, strict relative bounds, stale/foreign leases, zero reuse and concurrent release\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
