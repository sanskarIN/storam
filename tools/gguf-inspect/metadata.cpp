#include "metadata.hpp"

#include <algorithm>
#include <array>
#include <istream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace storam::gguf {
namespace {
enum class Kind : std::uint32_t {
    u8, i8, u16, i16, u32, i32, f32, boolean, string, array, u64, i64, f64
};
constexpr std::uint64_t max_key_bytes = 65535;
constexpr std::uint64_t max_architecture_bytes = 64;
constexpr std::uint64_t max_array_items = 1000000;
constexpr std::array<std::string_view, 3> dimensions{
    ".context_length", ".embedding_length", ".block_count"
};

class Reader {
public:
    explicit Reader(std::istream& input) : input_(input) {}
    std::uint64_t bytes() const noexcept { return bytes_; }

    std::uint64_t integer(std::size_t length) {
        std::array<char, 8> buf{};
        read(buf.data(), length);
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < length; ++i) {
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(buf[i])) << (8 * i);
        }
        return value;
    }

    std::string string(std::uint64_t max_allowed) {
        auto size = integer(8);
        if (size == 0 || size > max_allowed) {
            throw std::runtime_error("GGUF metadata text length outside supported range");
        }
        check_prefix(size);
        std::string out(static_cast<std::size_t>(size), '\0');
        read(out.data(), size);
        return out;
    }

    void skip(std::uint64_t size) {
        check_prefix(size);
        std::array<char, 4096> discard{};
        while (size != 0) {
            const auto n = std::min<std::uint64_t>(size, discard.size());
            read(discard.data(), n);
            size -= n;
        }
    }

private:
    void check_prefix(std::uint64_t size) const {
        if (size > max_prefix_bytes - bytes_) {
            throw std::runtime_error("GGUF metadata prefix exceeds the inspection budget");
        }
    }

    void read(char* dst, std::uint64_t count) {
        check_prefix(count);
        input_.read(dst, static_cast<std::streamsize>(count));
        if (!input_) { throw std::runtime_error("Truncated or unreadable GGUF metadata"); }
        bytes_ += count;
    }

    std::istream& input_;
    std::uint64_t bytes_{};
};

Kind kind(Reader& r) {
    const auto code = r.integer(4);
    if (code > static_cast<std::uint32_t>(Kind::f64)) {
        throw std::runtime_error("Unsupported GGUF metadata type");
    }
    return static_cast<Kind>(code);
}

std::uint64_t width(Kind type) {
    switch (type) {
    case Kind::u8: case Kind::i8: case Kind::boolean: return 1;
    case Kind::u16: case Kind::i16: return 2;
    case Kind::u32: case Kind::i32: case Kind::f32: return 4;
    case Kind::u64: case Kind::i64: case Kind::f64: return 8;
    default: throw std::runtime_error("Unsupported fixed-width GGUF type");
    }
}

void skip_value(Reader& r, Kind type) {
    if (type == Kind::string) {
        r.skip(r.integer(8));
    } else if (type == Kind::boolean) {
        if (r.integer(1) > 1) { throw std::runtime_error("Invalid GGUF boolean"); }
    } else {
        r.skip(width(type));
    }
}

void skip_metadata(Reader& r, Kind type) {
    if (type != Kind::array) {
        skip_value(r, type);
        return;
    }
    const auto elem = kind(r);
    const auto count = r.integer(8);
    if (elem == Kind::array || count > max_array_items) {
        throw std::runtime_error("Nested or oversized GGUF metadata array");
    }
    if (elem == Kind::string || elem == Kind::boolean) {
        for (std::uint64_t i = 0; i < count; ++i) { skip_value(r, elem); }
    } else {
        // With count <= max_array_items and width <= 8 this cannot overflow.
        r.skip(count * width(elem));
    }
}

bool identifier(std::string_view s, bool dot) {
    return std::ranges::all_of(s, [dot](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
               || ch == '_' || (dot && ch == '.');
    });
}

struct CandidateDimension {
    Kind type;
    std::uint32_t value{};
};

std::optional<std::uint32_t> selected(
    const std::map<std::string, CandidateDimension>& candidates, const std::string& arch,
    std::string_view suffix) {
    if (arch.empty()) { return std::nullopt; }
    auto found = candidates.find(arch + std::string(suffix));
    if (found == candidates.end()) { return std::nullopt; }
    auto [type, value] = found->second;
    if (type != Kind::u32 || value == 0 || value > max_dimension) {
        throw std::runtime_error("GGUF architecture dimension is not a supported positive uint32");
    }
    return value;
}
} // namespace

Metadata inspect(std::istream& input) {
    Reader r(input);
    if (r.integer(4) != 0x46554747 || r.integer(4) != 3) {
        throw std::runtime_error("Expected GGUF v3 little-endian header");
    }
    Metadata out;
    out.announced_tensor_count = r.integer(8);
    out.metadata_count = r.integer(8);
    if (out.announced_tensor_count > max_tensor_count
        || out.metadata_count > max_metadata_count) {
        throw std::runtime_error("GGUF header count exceeds the inspection budget");
    }

    std::set<std::string> observed;
    std::map<std::string, CandidateDimension> candidates;
    for (std::uint64_t i = 0; i < out.metadata_count; ++i) {
        auto key = r.string(max_key_bytes);
        if (!identifier(key, true) || !observed.insert(key).second) {
            throw std::runtime_error("Unsupported or repeated GGUF metadata key");
        }
        const auto type = kind(r);
        if (key == "general.architecture") {
            if (type != Kind::string) { throw std::runtime_error("Invalid GGUF architecture type"); }
            out.architecture = r.string(max_architecture_bytes);
            if (!identifier(out.architecture, false)) {
                throw std::runtime_error("Invalid GGUF architecture identifier");
            }
        } else if (key == "general.file_type" || key == "general.quantization_version") {
            if (type != Kind::u32) {
                throw std::runtime_error("GGUF " + key + " must be uint32");
            }
            auto& field = key == "general.file_type" ? out.file_type : out.quantization_version;
            field = static_cast<std::uint32_t>(r.integer(4));
        } else if (std::ranges::any_of(dimensions, [&](std::string_view suffix) { return key.ends_with(suffix); })) {
            auto value = std::uint32_t{};
            if (type == Kind::u32) { value = static_cast<std::uint32_t>(r.integer(4)); }
            else { skip_metadata(r, type); }
            candidates.emplace(std::move(key), CandidateDimension{type, value});
        } else {
            skip_metadata(r, type);
        }
    }

    out.context_length = selected(candidates, out.architecture, dimensions[0]);
    out.embedding_length = selected(candidates, out.architecture, dimensions[1]);
    out.block_count = selected(candidates, out.architecture, dimensions[2]);
    out.prefix_bytes = r.bytes();
    return out;
}

} // namespace storam::gguf
