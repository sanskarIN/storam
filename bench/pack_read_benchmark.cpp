#include "../examples/region16/region16_bounded_io.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace storam::prototype;
using namespace storam::prototype::bounded_io;
using Bytes = std::vector<std::byte>;
using Page = std::array<std::byte, static_cast<std::size_t>(page_size)>;
using Pages = std::map<std::uint64_t, Page>;

static void put_u64(Bytes& raw, std::size_t at, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) raw[at + i] = std::byte((value >> (8 * i)) & 255);
}

static Bytes make_pack(std::size_t count, bool tail_nonzero) {
    if (count == 0 || count > pages_per_segment) throw std::invalid_argument("page count");
    Bytes raw(pack_prefix_size + count * pack_row_size + pack_trailer_size);
    put_u64(raw, 40, 77);
    put_u64(raw, 48, 12345);
    put_u64(raw, 56, count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto at = pack_prefix_size + i * pack_row_size;
        const auto index = (i * pages_per_segment) / count;
        put_u64(raw, at, index);
        if (tail_nonzero) {
            raw[at + 8 + page_size - 1] = std::byte(static_cast<unsigned char>((i % 251) + 1));
        } else {
            for (std::size_t j = 0; j < page_size; ++j)
                raw[at + 8 + j] = std::byte(static_cast<unsigned char>(((i + 3) * 19 + j * 31) % 251 + 1));
        }
    }
    return raw;
}

static std::uint64_t baseline_map(const Bytes& raw, std::uint64_t target, std::size_t n) {
    const auto meta = inspect_pack(raw, 77, 12345);
    Pages pages;
    std::uint64_t last{};
    for (std::size_t i = 0; i < meta.page_count; ++i) {
        const auto at = pack_prefix_size + i * pack_row_size;
        const auto row = std::span<const std::byte>(raw).subspan(at, pack_row_size);
        const auto index = decode_u64_le(row.first(8));
        if (index >= pages_per_segment || (i != 0 && index <= last)) throw std::runtime_error("order");
        Page p{};
        std::copy(row.begin() + 8, row.end(), p.begin());
        if (page_payload_is_zero(p)) throw std::runtime_error("zero");
        pages.emplace(index, std::move(p));
        last = index;
    }
    std::uint64_t sum{};
    for (std::size_t i = 0; i < n; ++i) {
        const auto pos = target + i;
        const auto it = pages.find(pos / page_size);
        if (it != pages.end()) sum += std::to_integer<unsigned>(it->second[pos % page_size]);
    }
    return sum;
}

static std::uint64_t direct_scan(const Bytes& raw, std::uint64_t target, std::size_t n) {
    Bytes out(n);
    copy_pack_range_verified(raw, 77, 12345, target, out);
    std::uint64_t sum{};
    for (const auto b : out) sum += std::to_integer<unsigned>(b);
    return sum;
}

int main(int argc, char** argv) try {
    if (argc != 5) {
        std::cerr << "usage: benchmark baseline|direct PAGE_COUNT ITERATIONS head|tail\n";
        return 2;
    }
    const std::string_view mode = argv[1];
    const auto count = static_cast<std::size_t>(std::stoull(argv[2]));
    const auto iterations = static_cast<std::size_t>(std::stoull(argv[3]));
    const std::string_view payload_mode = argv[4];
    if ((mode != "baseline" && mode != "direct") ||
        (payload_mode != "head" && payload_mode != "tail") ||
        iterations == 0 || iterations > 10000) {
        throw std::invalid_argument("invalid mode, payload kind, or iterations (1–10000)");
    }
    const auto raw = make_pack(count, payload_mode == "tail");
    constexpr std::size_t request_size = 64;
    // End on a populated page so the last-byte-only fixture cannot yield an
    // accidental all-zero checksum. Select the same range in both modes.
    const std::uint64_t page = (count / 2) * pages_per_segment / count;
    const std::uint64_t target = (page + 1) * page_size - request_size;
    const auto expected = baseline_map(raw, target, request_size);
    if (expected == 0 || direct_scan(raw, target, request_size) != expected)
        throw std::runtime_error("decode paths disagree before timing");

    volatile std::uint64_t sink{};
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        const auto result = mode == "baseline" ? baseline_map(raw, target, request_size)
                                               : direct_scan(raw, target, request_size);
        sink = sink + result;
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (sink != expected * iterations) throw std::runtime_error("timed checksum mismatch");
    std::cout << "mode=" << mode
              << " pages=" << count
              << " pack_bytes=" << raw.size()
              << " iterations=" << iterations
              << " request_bytes=" << request_size
              << " payload_mode=" << payload_mode
              << " seconds=" << seconds
              << " us_per_op=" << (seconds * 1e6 / static_cast<double>(iterations))
              << " checksum=" << sink << '\n';
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
