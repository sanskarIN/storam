#ifndef STORAM_TRANSFER_ERROR_HPP
#define STORAM_TRANSFER_ERROR_HPP

#include <cstddef>
#include <system_error>

namespace storam {

// Information about an unsuccessful read or write, not a recovery guarantee.
// Each reported byte is part of a confirmed contiguous prefix of the requested
// transfer. A failed OS call can affect additional bytes not included here.
class TransferError final : public std::system_error {
public:
    TransferError(const std::system_error& cause, std::size_t confirmed_bytes) noexcept
        : std::system_error(cause), confirmed_bytes_(confirmed_bytes) {}

    [[nodiscard]] std::size_t confirmed_bytes() const noexcept { return confirmed_bytes_; }

private:
    std::size_t confirmed_bytes_;
};

} // namespace storam
#endif
