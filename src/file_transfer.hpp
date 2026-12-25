#pragma once
#include <algorithm>
#include <cstddef>
#include <span>
#include <system_error>

namespace storam::detail {

// Native transfers are bounded at both ends. Partial progress is valid;
// zero progress and any impossible native count are I/O errors.
inline constexpr std::size_t transfer_block_size = 64 * 1024;

template<class Byte, class Transfer>
void transfer_exact(std::span<Byte> data, Transfer transfer) {
    while (!data.empty()) {
        const auto chunk = data.first(std::min(data.size(), transfer_block_size));
        const auto n = transfer(chunk);
        if (n == 0 || n > chunk.size()) {
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    n == 0 ? "Storam transfer made no progress"
                                           : "Storam transfer reported an invalid count");
        }
        data = data.subspan(n);
    }
}

} // namespace storam::detail
