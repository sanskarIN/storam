#ifndef STORAM_GGUF_METADATA_HPP
#define STORAM_GGUF_METADATA_HPP

#include <cstdint>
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

} // namespace storam::gguf
#endif
