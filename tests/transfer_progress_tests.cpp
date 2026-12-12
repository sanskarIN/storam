#include "transfer_progress.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using storam::TransferError;
using storam::detail::report_transfer_progress;
using storam::detail::transfer_exact;
using storam::detail::transfer_block_size;
void require(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}

template<class Operation>
void verify_failure(Operation run, std::size_t expected, const std::system_error& cause) {
    try {
        report_transfer_progress(run);
    } catch (const std::system_error& base) {
        const auto progress = dynamic_cast<const TransferError*>(&base);
        require(progress != nullptr, "transfer did not preserve system_error inheritance");
        require(progress->confirmed_bytes() == expected, "wrong confirmed prefix");
        require(progress->code() == cause.code(), "native error code or category changed");
        require(std::string_view(progress->what()) == cause.what(), "native operation context changed");
        return;
    }
    throw std::runtime_error("missing requested TransferError");
}

void test_retry_and_partial_failure() {
    std::vector<std::byte> bytes(transfer_block_size + 10);
    const std::system_error cause(std::make_error_code(std::errc::permission_denied), "scripted read");
    unsigned calls = 0;
    verify_failure([&](std::size_t& confirmed) {
        transfer_exact(std::span(bytes), [&](std::span<std::byte> offered) -> std::size_t {
            ++calls;
            if (calls == 1) {
                require(offered.size() == transfer_block_size && offered.data() == bytes.data(),
                        "first request did not respect the block bound");
                offered[0] = std::byte{0x44};
                return 1;
            }
            if (calls == 2) {
                require(offered.size() == transfer_block_size && offered.data() == bytes.data() + 1,
                        "short success did not advance the next request");
                offered[0] = std::byte{0x45};
                return transfer_block_size;
            }
            require(offered.size() == 9, "last request exceeds remaining bytes");
            offered[0] = std::byte{0xff}; // Unconfirmed side effect of the failed operation.
            throw cause;
        }, confirmed);
    }, transfer_block_size + 1, cause);
    require(calls == 3 && bytes.front() == std::byte{0x44} &&
            bytes[transfer_block_size + 1] == std::byte{0xff}, "script did not exercise unknown progress");
}

void test_progress_guards() {
    std::array<std::byte, 3> bytes{};
    const auto io = std::make_error_code(std::errc::io_error);
    verify_failure([&](std::size_t& confirmed) {
        unsigned calls = 0;
        transfer_exact(std::span<std::byte>(bytes), [&](auto) -> std::size_t {
            return ++calls == 1 ? 1 : 0;
        }, confirmed);
    }, 1, std::system_error(io, "Storam transfer made no progress"));
    verify_failure([&](std::size_t& confirmed) {
        transfer_exact(std::span<std::byte>(bytes), [](auto offered) { return offered.size() + 1; },
                       confirmed);
    }, 0, std::system_error(io, "Storam transfer reported beyond its request"));
    const std::system_error seek_error(std::make_error_code(std::errc::invalid_seek), "scripted seek");
    verify_failure([&](std::size_t&) { throw seek_error; }, 0, seek_error);
    try {
        report_transfer_progress([](std::size_t&) { throw std::out_of_range("precondition"); });
    } catch (const std::out_of_range&) {
        return;
    }
    throw std::runtime_error("a precondition error was converted");
}
} // namespace

int main() {
    try {
        test_retry_and_partial_failure();
        test_progress_guards();
        std::cout << "PASS: short successes, unknown failed-call bytes, native context, zero/invalid progress and preconditions\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
