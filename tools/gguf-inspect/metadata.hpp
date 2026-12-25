#ifndef STORAM_GGUF_METADATA_HPP
#define STORAM_GGUF_METADATA_HPP

#include <array>
#include <cstdint>
#include <vector>
#include <iosfwd>
#include <optional>
#include <string>

namespace storam::gguf {

struct Metadata {
    std::uint64_t announced_tensor_count{};
    std::uint64_t metadata_count{};
    std::uint64_t prefix_bytes{};
    std::string architecture;
    std::optional<std::uint32_t> context_length;
    std::optional<std::uint32_t> embedding_length;
    std::optional<std::uint32_t> block_count;
    std::optional<std::uint32_t> file_type;
    std::optional<std::uint32_t> quantization_version;
};

inline constexpr std::uint64_t max_prefix_bytes = 8 * 1024 * 1024;
inline constexpr std::uint64_t max_metadata_count = 4096;
inline constexpr std::uint64_t max_tensor_count = 1000000;
inline constexpr std::uint32_t max_dimension = 1U << 30;

// Inspect only the v3 little-endian header and metadata at the current stream
// position. Throws on unsupported/bounded/truncated input; never advances into
// the tensor directory of a well-formed prefix. This is not model validation.
Metadata inspect(std::istream& input);

inline constexpr std::uint64_t max_directory_tensors = 4096;
inline constexpr std::uint64_t max_directory_bytes = 256 * 1024;
inline constexpr std::size_t max_tensor_dimensions = 4;

struct TensorDescriptor {
    std::string name;
    std::array<std::uint64_t, max_tensor_dimensions> dimensions{};
    std::uint32_t rank{};
    std::uint32_t type_code{};
    std::uint64_t relative_offset{};
};

struct TensorDirectory {
    Metadata metadata;
    std::vector<TensorDescriptor> tensors;
    std::uint32_t alignment{32};
    std::uint64_t descriptor_bytes{};
};

// Stops at the exact end of descriptors, before padding and tensor bytes.
// Type codes and relative offsets are reported as metadata, not validated
// against runtime support or actual tensor storage extents.
TensorDirectory inspect_tensor_directory(std::istream& input);

struct TensorTypeTally {
    std::uint32_t code{};
    std::uint64_t descriptors{};
};

struct TensorSummary {
    std::array<std::uint64_t, max_tensor_dimensions> rank_counts{};
    std::vector<TensorTypeTally> type_counts;
    std::uint64_t extra_descriptors_at_shared_offsets{};
    std::uint64_t largest_relative_offset{};
    std::uint64_t descriptor_product_overflows{};
    std::optional<std::uint64_t> logical_elements{0};
};

// Only checked logical shape totals; not packed size or memory requirements.
TensorSummary summarize_tensor_directory(const TensorDirectory& directory);

} // namespace storam::gguf
#endif
