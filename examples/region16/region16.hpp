#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>

namespace storam::prototype {

inline constexpr std::uint64_t gib = 1ULL << 30;
inline constexpr std::uint64_t segment_size = 8ULL << 20;
inline constexpr std::uint64_t page_size = 4096;
inline constexpr std::uint64_t format_v1 = 1;
inline constexpr std::uint64_t format_magic = 0x314E4F49474552ULL;
using Header = std::array<std::byte, 32>;

struct RegionIdentity {
    std::uint64_t bytes;
    std::uint64_t id;
};
struct SegmentSlice {
    std::uint64_t segment;
    std::uint64_t offset_in_segment;
    std::uint64_t byte_count;
};

inline void validate(RegionIdentity r) {
    if ((r.bytes != 16 * gib && r.bytes != 32 * gib) || !r.id)
        throw std::invalid_argument("unsupported region capacity or identity");
}

inline Header encode_region(RegionIdentity r) {
    validate(r);
    Header result{};
    const std::array<std::uint64_t,4> fields{format_magic, format_v1, r.bytes, r.id};
    for (std::size_t f = 0; f < fields.size(); ++f)
        for (std::size_t i = 0; i < 8; ++i)
            result[8*f+i] = std::byte((fields[f] >> (8*i)) & 255);
    return result;
}

// Identity is caller-pinned metadata, not cryptographic authentication or anti-rollback.
inline RegionIdentity decode_region(std::span<const std::byte> encoded, RegionIdentity expected) {
    validate(expected);
    if (encoded.size() != Header{}.size())
        throw std::invalid_argument("invalid region header size");
    const Header canonical = encode_region(expected);
    for (std::size_t i = 0; i < canonical.size(); ++i)
        if (canonical[i] != encoded[i])
            throw std::invalid_argument("region identity, capacity, format or version does not match");
    return expected;
}

// Implementations must use create-exclusive installation and supply the
// complete header bytes on reopen, without silently recreating missing files.
// The methods must not allocate payload space merely for the logical length.
class RegionHeaderSource {
public:
    virtual ~RegionHeaderSource() = default;
    virtual void install_new(const Header& bytes) = 0;
    virtual Header load_exact() = 0;
};

class RegionGeometry {
public:
    static RegionGeometry create(RegionHeaderSource& source, RegionIdentity r) {
        const auto header = encode_region(r); // validate before any I/O
        source.install_new(header);
        return RegionGeometry(r);
    }
    static RegionGeometry reopen(RegionHeaderSource& source, RegionIdentity r) {
        validate(r);
        const auto header = source.load_exact(); // no fallback or repair
        return RegionGeometry(decode_region(header, r));
    }
    [[nodiscard]] RegionIdentity identity() const noexcept { return identity_; }

    // Validate full range before issuing even the first callback. Calls are
    // ordered. Callback exceptions stop the walk, but do not undo prior calls.
    // Actual backend writes therefore need an explicit commit/rollback policy.
    template<class Consumer>
    void walk(std::uint64_t offset, std::uint64_t length, Consumer&& consume) const {
        if (offset > identity_.bytes || length > identity_.bytes-offset)
            throw std::out_of_range("region byte range");
        while (length) {
            const auto in = offset % segment_size;
            const auto available = segment_size - in;
            const auto taking = length < available ? length : available;
            consume(SegmentSlice{offset / segment_size, in, taking});
            offset += taking;  // proven <= identity_.bytes
            length -= taking;
        }
    }
private:
    explicit RegionGeometry(RegionIdentity r) : identity_(r) {}
    const RegionIdentity identity_;
};

// A conservative temporary-space estimate, not a physical allocation guarantee.
// Each declared staged file counts separately, plus explicitly supplied overhead.
// 'reserved' represents outstanding application reservations, not free-space races.
inline bool stage_fits(std::uint64_t file_length, std::uint64_t file_count,
                       std::uint64_t allocation_unit, std::uint64_t overhead,
                       std::uint64_t reserved, std::uint64_t free_bytes,
                       std::uint64_t quota_bytes) {
    if (!allocation_unit || (allocation_unit & (allocation_unit-1)) != 0)
        return false;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    auto units = file_length / allocation_unit;
    if (file_length % allocation_unit) ++units;
    if (units > max / allocation_unit) return false;
    const auto rounded = units * allocation_unit;
    if (file_count && rounded > max / file_count) return false;
    const auto staged = rounded * file_count;
    if (overhead > max-staged || reserved > max-staged-overhead) return false;
    const auto needed = staged + overhead + reserved;
    return needed <= free_bytes && needed <= quota_bytes;
}

} // namespace storam::prototype
