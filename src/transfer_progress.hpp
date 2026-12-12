#ifndef STORAM_DETAIL_TRANSFER_PROGRESS_HPP
#define STORAM_DETAIL_TRANSFER_PROGRESS_HPP

#include "storam/transfer_error.hpp"

#include <algorithm>
#include <span>

namespace storam::detail {
inline constexpr std::size_t transfer_block_size = 64 * 1024;

template<class Operation>
void report_transfer_progress(Operation operation) {
    std::size_t confirmed = 0;
    try {
        operation(confirmed);
    } catch (const std::system_error& cause) {
        // Copying the base exception preserves its error category, code and
        // original operation text without constructing a second message.
        throw TransferError(cause, confirmed);
    }
}

template<class Byte, class Transfer>
void transfer_exact(std::span<Byte> data, Transfer transfer, std::size_t& confirmed) {
    while (!data.empty()) {
        const auto chunk = data.first(std::min(data.size(), transfer_block_size));
        const auto n = transfer(chunk);
        if (n == 0 || n > chunk.size()) {
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    n == 0 ? "Storam transfer made no progress"
                                           : "Storam transfer reported beyond its request");
        }
        confirmed += n;
        data = data.subspan(n);
    }
}
} // namespace storam::detail
#endif
