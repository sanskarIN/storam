#include "../examples/region16/region16_bounded_io.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace storam::prototype;
using namespace storam::prototype::bounded_io;
using Bytes = std::vector<std::byte>;
using Page = std::array<std::byte, static_cast<std::size_t>(page_size)>;
using Reference = std::map<std::uint64_t, Page>;

static void put_u64(Bytes& b, std::size_t at, std::uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) b[at + i] = std::byte((v >> (8 * i)) & 255);
}

static Bytes make_pack(std::uint64_t segment, std::uint64_t generation, const Reference& pages) {
    Bytes raw(pack_prefix_size + pages.size() * pack_row_size + pack_trailer_size);
    put_u64(raw, 40, segment);
    put_u64(raw, 48, generation);
    put_u64(raw, 56, pages.size());
    std::size_t row{};
    for (const auto& [index, page] : pages) {
        const auto at = pack_prefix_size + row * pack_row_size;
        put_u64(raw, at, index);
        std::copy(page.begin(), page.end(), raw.begin() + static_cast<std::ptrdiff_t>(at + 8));
        ++row;
    }
    return raw;
}

static Bytes reference_read(const Reference& pages, std::uint64_t within, std::size_t n) {
    Bytes out(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto pos = within + i;
        const auto page = pos / page_size;
        const auto slot = static_cast<std::size_t>(pos % page_size);
        if (const auto it = pages.find(page); it != pages.end()) out[i] = it->second[slot];
    }
    return out;
}

static Page random_nonzero_page(std::mt19937_64& rng) {
    Page page{};
    for (auto& b : page) b = std::byte(static_cast<unsigned char>(rng() & 0xff));
    page[rng() % page.size()] = std::byte{1};
    return page;
}

int main(int argc, char** argv) {
    try {
        if (argc > 3) throw std::invalid_argument("usage: property-stress [cases] [seed]");
        const std::uint64_t seed = argc > 2 ? std::stoull(argv[2]) : 0x53544f52414d2026ULL;
        const auto cases_arg = argc > 1 ? std::stoull(argv[1]) : 12000ULL;
        if (cases_arg == 0 || cases_arg > 100000) throw std::out_of_range("cases: 1–100000");
        const auto total_cases = static_cast<std::size_t>(cases_arg);
        std::mt19937_64 rng(seed);
        std::uint64_t comparisons{};
        std::uint64_t mutation_rejections{};
        std::uint64_t total_materialized_pages{};

        for (std::size_t case_index = 0; case_index < total_cases; ++case_index) {
            const auto segment = rng() % (16 * gib / segment_size);
            const auto generation = 1 + rng() % 1000000;
            const auto page_count = 1 + rng() % 96;
            Reference pages;
            while (pages.size() < page_count) {
                const auto index = rng() % pages_per_segment;
                pages.try_emplace(index, random_nonzero_page(rng));
            }
            total_materialized_pages += pages.size();
            const auto raw = make_pack(segment, generation, pages);

            for (unsigned read_index = 0; read_index < 6; ++read_index) {
                const auto length = static_cast<std::size_t>(1 + rng() % 8192);
                auto within = rng() % (segment_size - length + 1);
                // Half the queries deliberately intersect a materialized page.
                if (read_index % 2 == 0) {
                    const auto chosen = std::next(pages.begin(),
                        static_cast<std::ptrdiff_t>(rng() % pages.size()));
                    within = std::min(chosen->first * page_size + rng() % page_size,
                                      segment_size - length);
                }
                auto expected = reference_read(pages, within, length);
                Bytes actual(length, std::byte{0xff});
                copy_pack_range_verified(raw, segment, generation, within, actual);
                if (expected != actual) throw std::runtime_error("reference/direct mismatch");
                ++comparisons;
            }

            if ((case_index % 4) == 0) {
                auto mutated = raw;
                const auto mode = rng() % 5;
                if (mode == 0) {
                    put_u64(mutated, 56, pages_per_segment + 1);
                } else if (mode == 1 && pages.size() >= 2) {
                    const auto first = decode_u64_le(std::span<const std::byte>(mutated).subspan(pack_prefix_size, 8));
                    put_u64(mutated, pack_prefix_size + pack_row_size, first);
                } else if (mode == 2) {
                    put_u64(mutated, 40, segment + 1);
                } else if (mode == 3) {
                    mutated.pop_back();
                } else {
                    std::fill(mutated.begin() + static_cast<std::ptrdiff_t>(pack_prefix_size + 8),
                              mutated.begin() + static_cast<std::ptrdiff_t>(pack_prefix_size + 8 + page_size),
                              std::byte{});
                }
                bool rejected = false;
                try {
                    std::array<std::byte, 64> sink{};
                    copy_pack_range_verified(mutated, segment, generation, 0, sink);
                } catch (const std::invalid_argument&) {
                    rejected = true;
                }
                if (!rejected) throw std::runtime_error("mutated pack accepted");
                ++mutation_rejections;
            }
        }

        std::cout << "PASS seed=" << seed
                  << " cases=" << total_cases << " comparisons=" << comparisons
                  << " mutation_rejections=" << mutation_rejections
                  << " materialized_pages=" << total_materialized_pages << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
