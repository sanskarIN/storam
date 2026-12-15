#include "../examples/region16/region16_bounded_io.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace storam::prototype;
using namespace storam::prototype::bounded_io;
using Bytes = std::vector<std::byte>;

namespace {

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class Error, class Function>
void rejects(Function&& function, const char* message) {
    try { function(); }
    catch (const Error&) { return; }
    throw std::runtime_error(message);
}

void put_u64(Bytes& raw, std::size_t at, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) raw[at + i] = std::byte((value >> (8 * i)) & 255);
}

struct PageSpec {
    std::uint64_t index;
    std::uint8_t seed;
};

Bytes make_pack(std::uint64_t segment, std::uint64_t generation,
                std::span<const PageSpec> pages) {
    Bytes raw(pack_prefix_size + pages.size() * pack_row_size + pack_trailer_size);
    put_u64(raw, 40, segment);
    put_u64(raw, 48, generation);
    put_u64(raw, 56, pages.size());
    for (std::size_t i = 0; i < pages.size(); ++i) {
        const auto at = pack_prefix_size + i * pack_row_size;
        put_u64(raw, at, pages[i].index);
        for (std::size_t j = 0; j < page_size; ++j)
            raw[at + 8 + j] = std::byte(static_cast<unsigned char>((pages[i].seed + j * 17) % 251 + 1));
    }
    return raw;
}

std::byte expected_byte(std::uint8_t seed, std::size_t page_offset) {
    return std::byte(static_cast<unsigned char>((seed + page_offset * 17) % 251 + 1));
}

void test_transfer_exact_partial_progress() {
    std::array<std::byte, 4097> source{};
    for (std::size_t i = 0; i < source.size(); ++i) source[i] = std::byte(i % 251);
    std::array<std::byte, 4097> destination{};
    std::size_t cursor{};
    transfer_exact_bounded(std::span<std::byte>(destination), [&](std::span<std::byte> out) {
        const auto n = std::min<std::size_t>({out.size(), 7, source.size() - cursor});
        std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(cursor), n, out.begin());
        cursor += n;
        return n;
    }, 113);
    require(source == destination, "partial-progress transfer changed bytes");
    require(cursor == source.size(), "partial-progress transfer did not finish");
}

void test_transfer_rejections() {
    std::array<std::byte, 4> data{};
    rejects<std::invalid_argument>([&] { transfer_exact_bounded(std::span<std::byte>(data), [](auto) { return 1u; }, 0); },
                                   "zero block accepted");
    rejects<std::runtime_error>([&] { transfer_exact_bounded(std::span<std::byte>(data), [](auto) { return 0u; }); },
                                "zero progress accepted");
    rejects<std::runtime_error>([&] { transfer_exact_bounded(std::span<std::byte>(data), [](auto s) { return s.size() + 1; }); },
                                "over-reported progress accepted");
}

void test_sparse_read() {
    const std::array<PageSpec, 3> pages{{{2, 3}, {8, 9}, {2000, 17}}};
    const auto raw = make_pack(7, 41, pages);
    std::array<std::byte, 32> out{};
    out.fill(std::byte{0xee});
    copy_pack_range_verified(raw, 7, 41, 8 * page_size + 101, out);
    for (std::size_t i = 0; i < out.size(); ++i)
        require(out[i] == expected_byte(9, 101 + i), "sparse selected page mismatch");

    out.fill(std::byte{0xee});
    copy_pack_range_verified(raw, 7, 41, 9 * page_size + 10, out);
    for (auto b : out) require(b == std::byte{}, "sparse hole was not zero");
}

void test_cross_page_read() {
    const std::array<PageSpec, 2> pages{{{20, 11}, {21, 29}}};
    const auto raw = make_pack(1, 2, pages);
    std::array<std::byte, 32> out{};
    copy_pack_range_verified(raw, 1, 2, 21 * page_size - 16, out);
    for (std::size_t i = 0; i < 16; ++i)
        require(out[i] == expected_byte(11, page_size - 16 + i), "left page crossing mismatch");
    for (std::size_t i = 0; i < 16; ++i)
        require(out[16 + i] == expected_byte(29, i), "right page crossing mismatch");
}

void test_dense_selected_read() {
    std::vector<PageSpec> pages;
    pages.reserve(pages_per_segment);
    for (std::size_t i = 0; i < pages_per_segment; ++i)
        pages.push_back(PageSpec{static_cast<std::uint64_t>(i), static_cast<std::uint8_t>(i % 239)});
    const auto raw = make_pack(33, 91, pages);
    std::array<std::byte, 64> out{};
    const auto at = 1024 * page_size + 123;
    copy_pack_range_verified(raw, 33, 91, at, out);
    for (std::size_t i = 0; i < out.size(); ++i)
        require(out[i] == expected_byte(static_cast<std::uint8_t>(1024 % 239), 123 + i), "dense selected read mismatch");
}

void test_pack_corruption_rejections() {
    const std::array<PageSpec, 2> pages{{{4, 1}, {9, 2}}};
    auto raw = make_pack(6, 8, pages);
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(raw, 7, 8, 0, x); }, "segment mismatch accepted");
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(raw, 6, 9, 0, x); }, "generation mismatch accepted");

    auto bad_count = raw;
    put_u64(bad_count, 56, 0);
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(bad_count, 6, 8, 0, x); }, "zero count accepted");

    auto bad_framing = raw;
    bad_framing.pop_back();
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(bad_framing, 6, 8, 0, x); }, "bad framing accepted");

    auto duplicate = raw;
    put_u64(duplicate, pack_prefix_size + pack_row_size, 4);
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(duplicate, 6, 8, 0, x); }, "duplicate page accepted");

    auto late_zero = raw;
    const auto second_payload = late_zero.begin() + pack_prefix_size + pack_row_size + 8;
    std::fill_n(second_payload, page_size, std::byte{});
    for (const auto* corrupt : {&duplicate, &late_zero}) {
        // The first row intersects the request. The malformed second row does not.
        // Reject the entire pack without zeroing a hole or publishing the first row.
        std::array<std::byte, 32> output{};
        output.fill(std::byte{0x5a});
        const auto before = output;
        rejects<std::invalid_argument>([&] {
            copy_pack_range_verified(*corrupt, 6, 8, 4 * page_size - 16, output);
        }, "late corruption accepted");
        require(output == before, "late corruption changed caller output");
    }

    auto out_of_order = raw;
    put_u64(out_of_order, pack_prefix_size + pack_row_size, 3);
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(out_of_order, 6, 8, 0, x); }, "out-of-order page accepted");

    auto out_of_range = raw;
    put_u64(out_of_range, pack_prefix_size + pack_row_size, pages_per_segment);
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(out_of_range, 6, 8, 0, x); }, "out-of-range page accepted");

    auto zero_page = raw;
    std::fill(zero_page.begin() + static_cast<std::ptrdiff_t>(pack_prefix_size + 8),
              zero_page.begin() + static_cast<std::ptrdiff_t>(pack_prefix_size + 8 + page_size), std::byte{});
    rejects<std::invalid_argument>([&] { std::array<std::byte, 1> x{}; copy_pack_range_verified(zero_page, 6, 8, 0, x); }, "zero page accepted");
}

void test_range_and_plan() {
    const std::array<PageSpec, 1> pages{{{0, 1}}};
    const auto raw = make_pack(0, 1, pages);
    std::array<std::byte, 2> out{};
    rejects<std::out_of_range>([&] { copy_pack_range_verified(raw, 0, 1, segment_size - 1, out); }, "cross-segment pack read accepted");
    rejects<std::out_of_range>([&] { copy_pack_range_verified(raw, 0, 1, std::numeric_limits<std::uint64_t>::max(), std::span<std::byte>{}); }, "overflow within accepted");

    std::vector<ReadSlice> slices;
    plan_region_read(16 * gib, 4 * gib, 1, [&](auto s) { slices.push_back(s); });
    require(slices.size() == 1 && slices[0].segment == 512, "4 GiB plan mismatch");
    slices.clear();
    plan_region_read(16 * gib, 8 * gib, 1, [&](auto s) { slices.push_back(s); });
    require(slices.size() == 1 && slices[0].segment == 1024, "8 GiB plan mismatch");
    slices.clear();
    plan_region_read(16 * gib, 16 * gib - 1, 1, [&](auto s) { slices.push_back(s); });
    require(slices.size() == 1 && slices[0].segment == 2047 && slices[0].within_segment == segment_size - 1,
            "final byte plan mismatch");
    slices.clear();
    plan_region_read(16 * gib, segment_size - 5, 17, [&](auto s) { slices.push_back(s); });
    require(slices.size() == 2 && slices[0].length == 5 && slices[1].length == 12 && slices[1].destination_offset == 5,
            "cross-segment read plan mismatch");
    rejects<std::out_of_range>([&] { plan_region_read(16 * gib, 16 * gib, 1, [](auto) {}); }, "end+1 plan accepted");
}

void test_orphan_generation() {
    const auto fixture = std::filesystem::current_path() / "region16-generation-planner-fixture";
    require(std::filesystem::create_directory(fixture), "planner fixture already exists");
    struct Cleanup {
        const std::filesystem::path& directory;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove(directory / "2.pack.staging", ignored);
            std::filesystem::remove(directory / "3.pack", ignored);
            std::filesystem::remove(directory, ignored);
        }
    } cleanup{fixture};
    const auto pack = [&](std::uint64_t generation) { return fixture / (std::to_string(generation) + ".pack"); };
    const auto stage = snapshot_staging_path(pack(2));
    { std::ofstream orphan(stage); orphan << "abandoned"; require(orphan.good(), "staging fixture"); }
    require(std::filesystem::create_directory(pack(3)), "final-path obstacle fixture");
    require(next_pack_generation(1, [&](auto g) { return pack_generation_occupied(pack(g)); }) == 4,
            "abandoned staged and occupied final names must both be skipped");
    std::ifstream orphan(stage);
    std::string bytes;
    orphan >> bytes;
    require(bytes == "abandoned" && std::filesystem::is_directory(pack(3)), "occupied state changed");

    unsigned calls = 0;
    rejects<std::runtime_error>([&] {
        next_pack_generation(10, [&](auto) { ++calls; return true; });
    }, "exhausted history accepted");
    require(calls == generation_probe_limit, "generation probe bound changed");
    calls = 0;
    rejects<std::runtime_error>([&] {
        next_pack_generation(std::numeric_limits<std::uint64_t>::max(), [&](auto) {
            ++calls; return false;
        });
    }, "generation wrapped");
    require(calls == 0, "overflow performed an occupancy probe");
}

void test_manifest_stage_planner() {
    namespace fs = std::filesystem;
    const auto manifest = fs::path("fixture.region");
    const auto legacy = snapshot_staging_path(manifest);
    const auto planned = [](unsigned slot) {
        return fs::path("fixture.region.manifest-update-" + std::to_string(slot) + ".staging");
    };
    std::vector<fs::path> seen;
    const auto selected = choose_manifest_stage(manifest, [&](const auto& p) {
        seen.push_back(p);
        return p == planned(0) || p == planned(1);
    });
    require(selected == planned(2) && seen == std::vector<fs::path>{legacy, planned(0), planned(1), planned(2)},
            "manifest stage after orphans incorrect");
    seen.clear();
    rejects<std::runtime_error>([&] {
        choose_manifest_stage(manifest, [&](const auto& p) { seen.push_back(p); return true; });
    }, "legacy stage accepted");
    require(seen == std::vector<fs::path>{legacy}, "legacy stage yielded a fresh candidate");
    seen.clear();
    rejects<std::runtime_error>([&] {
        choose_manifest_stage(manifest, [&](const auto& p) { seen.push_back(p); return p != legacy; });
    }, "exhausted manifest window accepted");
    require(seen.size() == manifest_stage_probe_limit + 1 &&
            seen.back() == planned(manifest_stage_probe_limit - 1),
            "manifest stage scan exceeded bound");
    rejects<std::logic_error>([&] {
        choose_manifest_stage(manifest, [&](const auto& p) {
            if (p == planned(0)) throw std::logic_error("inaccessible parent");
            return false;
        });
    }, "manifest stage scan ignored a probe error");
}

void test_context() {
    require(backing_context(17, 9, "record SHA-256 mismatch") ==
            "segment 17 generation 9: record SHA-256 mismatch", "backing context mismatch");
}

} // namespace

int main() {
    try {
        test_transfer_exact_partial_progress();
        test_transfer_rejections();
        test_sparse_read();
        test_cross_page_read();
        test_dense_selected_read();
        test_pack_corruption_rejections();
        test_range_and_plan();
        test_orphan_generation();
        test_manifest_stage_planner();
        test_context();
        std::cout << "PASS: bounded transfer, direct pack scan, sparse/dense reads, corruption refusal, 16 GiB planning\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
