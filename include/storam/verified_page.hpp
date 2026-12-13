
#ifndef STORAM_VERIFIED_PAGE_HPP
#define STORAM_VERIFIED_PAGE_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace storam {

inline constexpr std::size_t verified_page_bytes = 4096;
using PageDigest = std::array<std::byte, 32>;

enum class PageDisposition { invalid_catalog, hole, materialized };

struct VerifiedPageRecord {
    PageDisposition disposition{PageDisposition::invalid_catalog};
    std::uint64_t page_index{};
    PageDigest expected_sha256{};
};

enum class PageVerificationFailure { invalid_catalog, short_read, invalid_read_count, digest_mismatch };
class PageVerificationError final : public std::runtime_error {
public:
    explicit PageVerificationError(PageVerificationFailure reason);
    [[nodiscard]] PageVerificationFailure reason() const noexcept { return reason_; }
private:
    PageVerificationFailure reason_;
};

// Both implementations may throw. read_page returns the exact confirmed transfer count,
// or throws (including for a missing file). It must never return a full zero
// page merely because a materialized file was absent. Neither provider may
// retain the span or mutate caller storage. Callers own provider lifetime and
// must serialize mutations to the backing and the trusted record snapshot.
class VerifiedPageSource {
public:
    virtual ~VerifiedPageSource() = default;
    [[nodiscard]] virtual std::size_t read_page(std::uint64_t index,
                           std::span<std::byte, verified_page_bytes> scratch) = 0;
};

class PageSha256 {
public:
    virtual ~PageSha256() = default;
    [[nodiscard]] virtual PageDigest hash_page(
        std::span<const std::byte, verified_page_bytes> scratch) = 0;
};

// Not used by the default FileStore. The caller resolves and validates its
// catalog before passing a trusted record. Hashing authenticates neither
// the catalog nor its source. A declared hole performs no backing/digest I/O.
// If verification fails, destination is unchanged and the exception propagates.
void read_verified_page(const VerifiedPageRecord& record,
                        VerifiedPageSource& source, PageSha256& sha256,
                        std::span<std::byte, verified_page_bytes> destination);

} // namespace storam
#endif
