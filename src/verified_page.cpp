
#include "storam/verified_page.hpp"

#include <algorithm>

namespace storam {
namespace {
const char* message(PageVerificationFailure reason) noexcept {
    switch (reason) {
    case PageVerificationFailure::short_read:
        return "Storam materialized page ended before a full read";
    case PageVerificationFailure::invalid_read_count:
        return "Storam source reported more bytes than requested";
    case PageVerificationFailure::digest_mismatch:
        return "Storam materialized page digest mismatch";
    case PageVerificationFailure::invalid_catalog:
    default:
        return "Storam page cannot be resolved from the catalog";
    }
}
} // namespace
PageVerificationError::PageVerificationError(PageVerificationFailure reason)
    : std::runtime_error(message(reason)), reason_(reason) {}

void read_verified_page(const VerifiedPageRecord& record,
                        VerifiedPageSource& source, PageSha256& sha256,
                        std::span<std::byte, verified_page_bytes> destination) {
    // Preserve a single trusted snapshot across callbacks. Overlapping
    // record/destination storage is not accessed after publication.
    const auto selected = record;
    switch (selected.disposition) {
    case PageDisposition::hole:
        std::ranges::fill(destination, std::byte{});
        return;
    case PageDisposition::materialized:
        break;
    case PageDisposition::invalid_catalog:
    default:
        throw PageVerificationError(PageVerificationFailure::invalid_catalog);
    }

    std::array<std::byte, verified_page_bytes> scratch{};
    const auto count = source.read_page(selected.page_index, scratch);
    if (count < scratch.size()) {
        throw PageVerificationError(PageVerificationFailure::short_read);
    }
    if (count > scratch.size()) {
        throw PageVerificationError(PageVerificationFailure::invalid_read_count);
    }
    if (sha256.hash_page(scratch) != selected.expected_sha256) {
        throw PageVerificationError(PageVerificationFailure::digest_mismatch);
    }
    std::ranges::copy(scratch, destination.begin());
}

} // namespace storam
