#include "../examples/region16/region16_bounded_io.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace storam::prototype;
using namespace storam::prototype::bounded_io;

static void require(bool v, const char* m) { if (!v) throw std::runtime_error(m); }

template<class F>
static void must_reject(F&& f, const char* m) {
    try { f(); }
    catch (const std::out_of_range&) { return; }
    throw std::runtime_error(m);
}

static bool stage_oracle(std::uint64_t file_length, std::uint64_t file_count,
                         std::uint64_t allocation_unit, std::uint64_t overhead,
                         std::uint64_t reserved, std::uint64_t free_bytes,
                         std::uint64_t quota_bytes) {
    if (!allocation_unit || (allocation_unit & (allocation_unit - 1)) != 0) return false;
    __extension__ typedef unsigned __int128 U128;
    const U128 max = std::numeric_limits<std::uint64_t>::max();
    const U128 units = (U128(file_length) + allocation_unit - 1) / allocation_unit;
    const U128 rounded = units * allocation_unit;
    const U128 staged = rounded * file_count;
    const U128 needed = staged + overhead + reserved;
    if (rounded > max || staged > max || needed > max) return false;
    return needed <= free_bytes && needed <= quota_bytes;
}

int main(int argc, char** argv) {
    try {
        if (argc > 3) throw std::invalid_argument("usage: arithmetic-stress [cases] [seed]");
        const auto cases_arg = argc > 1 ? std::stoull(argv[1]) : 120000ULL;
        if (cases_arg == 0 || cases_arg > 250000) throw std::out_of_range("cases: 1–250000");
        const auto cases = static_cast<std::size_t>(cases_arg);
        const std::uint64_t seed = argc > 2 ? std::stoull(argv[2]) : 0x524547494f4e3136ULL;
        std::mt19937_64 rng(seed);
        std::uint64_t slices_checked{};
        std::uint64_t stage_cases{};
        std::uint64_t stage_accepted{};

        for (std::size_t i = 0; i < cases; ++i) {
            const std::uint64_t capacity = (rng() & 1) ? 16 * gib : 32 * gib;
            const std::uint64_t offset = rng() % (capacity + 1);
            const std::uint64_t remaining = capacity - offset;
            const std::uint64_t length = remaining == 0 ? 0 : rng() % (remaining + 1);

            std::vector<ReadSlice> slices;
            plan_region_read(capacity, offset, length, [&](ReadSlice s) { slices.push_back(s); });
            std::uint64_t sum{};
            std::uint64_t expected_offset = offset;
            std::uint64_t expected_destination{};
            for (const auto& s : slices) {
                require(s.segment == expected_offset / segment_size, "segment index mismatch");
                require(s.within_segment == expected_offset % segment_size, "within-segment mismatch");
                require(s.length > 0 && s.length <= segment_size - s.within_segment, "slice length invalid");
                require(s.destination_offset == expected_destination, "destination offset mismatch");
                expected_offset += s.length;
                expected_destination += s.length;
                sum += s.length;
                ++slices_checked;
            }
            require(sum == length, "slice coverage mismatch");
            require(expected_offset == offset + length, "slice end mismatch");
            if (length == 0) require(slices.empty(), "zero length produced slices");

            if (capacity < std::numeric_limits<std::uint64_t>::max())
                must_reject([&] { plan_region_read(capacity, capacity + 1, 0, [](auto) {}); }, "past-end zero range accepted");
            if (offset < capacity)
                must_reject([&] { plan_region_read(capacity, offset, remaining + 1, [](auto) {}); }, "oversized range accepted");

            const std::uint64_t unit = std::uint64_t{1} << (9 + (rng() % 13));
            // Alternate full-width overflow cases with mixed feasible/rejected inputs.
            const bool small = (i % 2) == 0;
            const std::uint64_t file_length = small ? rng() % 8192 : rng();
            const std::uint64_t file_count = small ? 1 + rng() % 16 : rng() % 100000;
            const std::uint64_t overhead = small ? rng() % 8192 : rng();
            const std::uint64_t reserved = small ? rng() % 8192 : rng();
            const std::uint64_t free_bytes = small ? rng() % (1ULL << 24) : rng();
            const std::uint64_t quota_bytes = small ? rng() % (1ULL << 24) : rng();
            const bool expected = stage_oracle(file_length, file_count, unit, overhead, reserved, free_bytes, quota_bytes);
            const bool actual = stage_fits(file_length, file_count, unit, overhead, reserved, free_bytes, quota_bytes);
            require(expected == actual, "stage_fits differs from 128-bit oracle");
            ++stage_cases;
            if (actual) ++stage_accepted;

            const std::uint64_t bad_unit = unit + 1;
            require(!stage_fits(file_length, file_count, bad_unit, overhead, reserved, free_bytes, quota_bytes),
                    "non-power-of-two allocation unit accepted");
        }

        require(cases < 32 || (stage_accepted != 0 && stage_accepted < stage_cases),
                "staging inputs did not exercise both outcomes");
        std::cout << "PASS seed=" << seed << " cases=" << cases
                  << " slices_checked=" << slices_checked
                  << " stage_oracle_cases=" << stage_cases << " stage_accepted=" << stage_accepted << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
