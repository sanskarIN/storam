#pragma once

#include "region16.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace storam::prototype::bounded_io {

inline constexpr std::size_t io_block_size = 64 * 1024;
inline constexpr std::size_t pack_prefix_size = 64;
inline constexpr std::size_t pack_trailer_size = 32;
inline constexpr std::size_t pack_row_size = 8 + static_cast<std::size_t>(page_size);
inline constexpr std::size_t pages_per_segment = static_cast<std::size_t>(segment_size / page_size);
inline constexpr std::size_t minimum_pack_size = pack_prefix_size + pack_row_size + pack_trailer_size;
inline constexpr std::size_t maximum_pack_size =
    pack_prefix_size + pages_per_segment * pack_row_size + pack_trailer_size;

inline std::uint64_t decode_u64_le(std::span<const std::byte> bytes) {
    if (bytes.size() != 8) throw std::invalid_argument("invalid u64 block");
    std::uint64_t value{};
    for (unsigned i = 0; i < 8; ++i)
        value |= std::to_integer<std::uint64_t>(bytes[i]) << (8 * i);
    return value;
}

template<class Byte, class Transfer>
void transfer_exact_bounded(std::span<Byte> bytes, Transfer&& transfer,
                            std::size_t block_size = io_block_size) {
    static_assert(std::is_same_v<std::remove_const_t<Byte>, std::byte>);
    if (block_size == 0) throw std::invalid_argument("bounded transfer block size is zero");
    while (!bytes.empty()) {
        const auto chunk_size = std::min(bytes.size(), block_size);
        auto chunk = bytes.first(chunk_size);
        const auto done = static_cast<std::size_t>(transfer(chunk));
        if (done == 0) throw std::runtime_error("bounded transfer made no progress");
        if (done > chunk.size()) throw std::runtime_error("bounded transfer over-reported progress");
        bytes = bytes.subspan(done);
    }
}

struct PackMeta {
    std::uint64_t segment{};
    std::uint64_t generation{};
    std::size_t page_count{};
};

inline PackMeta inspect_pack(std::span<const std::byte> raw,
                             std::uint64_t expected_segment,
                             std::uint64_t expected_generation) {
    if (raw.size() < minimum_pack_size || raw.size() > maximum_pack_size)
        throw std::invalid_argument("pack size");
    const auto segment = decode_u64_le(raw.subspan(40, 8));
    const auto generation = decode_u64_le(raw.subspan(48, 8));
    if (segment != expected_segment || generation != expected_generation)
        throw std::invalid_argument("pack identity mismatch");
    const auto count64 = decode_u64_le(raw.subspan(56, 8));
    if (count64 == 0 || count64 > pages_per_segment)
        throw std::invalid_argument("pack page count");
    const auto count = static_cast<std::size_t>(count64);
    if (count > (std::numeric_limits<std::size_t>::max() -
                 pack_prefix_size - pack_trailer_size) / pack_row_size)
        throw std::invalid_argument("pack size overflow");
    const auto expected = pack_prefix_size + count * pack_row_size + pack_trailer_size;
    if (raw.size() != expected) throw std::invalid_argument("pack framing");
    return PackMeta{segment, generation, count};
}

inline bool page_payload_is_zero(std::span<const std::byte> payload) {
    return std::all_of(payload.begin(), payload.end(), [](std::byte b) { return b == std::byte{}; });
}

// The caller must authenticate/verify the frame seal before exposing the output.
// Validate every row before writing any output, including rows outside the request.
// Raw and output must not overlap.
inline void copy_pack_range_verified(std::span<const std::byte> raw,
                                     std::uint64_t expected_segment,
                                     std::uint64_t expected_generation,
                                     std::uint64_t within_segment,
                                     std::span<std::byte> output) {
    if (within_segment > segment_size || output.size() > segment_size - within_segment)
        throw std::out_of_range("pack read range");
    const auto meta = inspect_pack(raw, expected_segment, expected_generation);
    std::uint64_t last{};
    for (std::size_t row_index = 0; row_index < meta.page_count; ++row_index) {
        const auto row_offset = pack_prefix_size + row_index * pack_row_size;
        const auto row = raw.subspan(row_offset, pack_row_size);
        const auto page_index = decode_u64_le(row.first(8));
        if (page_index >= pages_per_segment || (row_index != 0 && page_index <= last))
            throw std::invalid_argument("pack page ordering/range");
        const auto payload = row.subspan(8, static_cast<std::size_t>(page_size));
        if (page_payload_is_zero(payload))
            throw std::invalid_argument("all-zero page is not canonical");

        last = page_index;
    }

    if (output.empty()) return;
    std::fill(output.begin(), output.end(), std::byte{});
    const auto request_end = within_segment + static_cast<std::uint64_t>(output.size());
    for (std::size_t row_index = 0; row_index < meta.page_count; ++row_index) {
        const auto row_offset = pack_prefix_size + row_index * pack_row_size;
        const auto row = raw.subspan(row_offset, pack_row_size);
        const auto page_begin = decode_u64_le(row.first(8)) * page_size;
        if (page_begin >= request_end) break;
        const auto overlap_begin = std::max(within_segment, page_begin);
        const auto overlap_end = std::min(request_end, page_begin + page_size);
        if (overlap_begin < overlap_end) {
            const auto payload_offset = static_cast<std::size_t>(overlap_begin - page_begin);
            const auto output_offset = static_cast<std::size_t>(overlap_begin - within_segment);
            const auto count = static_cast<std::size_t>(overlap_end - overlap_begin);
            std::copy_n(row.data() + 8 + payload_offset, count, output.data() + output_offset);
        }
    }
}

inline constexpr int generation_probe_limit = 4096;

template<class Occupied>
std::uint64_t next_pack_generation(std::uint64_t high_water, Occupied&& occupied) {
    for (int attempt = 0; attempt < generation_probe_limit; ++attempt) {
        if (high_water == std::numeric_limits<std::uint64_t>::max())
            throw std::runtime_error("generation overflow");
        ++high_water;
        if (!occupied(high_water)) return high_water;
    }
    throw std::runtime_error("history window exhausted; refusing to reuse packs");
}

inline std::filesystem::path snapshot_staging_path(std::filesystem::path file) {
    file += ".staging";
    return file;
}

inline bool snapshot_path_occupied(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (status.type() == std::filesystem::file_type::not_found &&
        (!error || error == std::errc::no_such_file_or_directory))
        return false;
    if (error) throw std::filesystem::filesystem_error("could not probe snapshot path", path, error);
    return true; // Includes dangling links and other nonregular entries; never adopt them.
}

inline bool pack_generation_occupied(const std::filesystem::path& pack) {
    return snapshot_path_occupied(pack) || snapshot_path_occupied(snapshot_staging_path(pack));
}

inline constexpr unsigned manifest_stage_probe_limit = 64;

template<class Occupied>
std::filesystem::path choose_manifest_stage(const std::filesystem::path& manifest,
                                            Occupied&& occupied) {
    // An older single-name stage still signals unmanaged legacy state.
    // New updates are serialized by the existing writer lock.
    if (occupied(snapshot_staging_path(manifest)))
        throw std::runtime_error("staging path occupied or unavailable");
    for (unsigned slot = 0; slot < manifest_stage_probe_limit; ++slot) {
        auto path = manifest;
        path += ".manifest-update-" + std::to_string(slot) + ".staging";
        if (!occupied(path)) return path;
    }
    throw std::runtime_error("manifest staging window exhausted; refusing to reuse stages");
}

struct ReadSlice {
    std::uint64_t segment{};
    std::uint64_t within_segment{};
    std::uint64_t length{};
    std::uint64_t destination_offset{};
};

template<class Consumer>
void plan_region_read(std::uint64_t capacity, std::uint64_t offset, std::uint64_t length,
                      Consumer&& consume) {
    if (offset > capacity || length > capacity - offset)
        throw std::out_of_range("region read range");
    std::uint64_t destination{};
    while (length != 0) {
        const auto within = offset % segment_size;
        const auto taking = std::min<std::uint64_t>(length, segment_size - within);
        consume(ReadSlice{offset / segment_size, within, taking, destination});
        offset += taking;
        destination += taking;
        length -= taking;
    }
}

inline std::string backing_context(std::uint64_t segment, std::uint64_t generation,
                                   std::string_view message) {
    return "segment " + std::to_string(segment) + " generation " +
           std::to_string(generation) + ": " + std::string(message);
}

} // namespace storam::prototype::bounded_io
