#include "file_transfer.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using storam::detail::transfer_block_size;
using storam::detail::transfer_exact;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class Call>
void expect_io(Call call) {
    try { call(); }
    catch (const std::system_error& e) {
        require(e.code() == std::errc::io_error, "unexpected error code");
        return;
    }
    throw std::runtime_error("impossible native result accepted");
}
void test_partial_and_chunk_boundaries() {
    std::vector<std::byte> bytes(transfer_block_size * 2 + 15);
    std::size_t total = 0, calls = 0;
    transfer_exact(std::span(bytes), [&](auto chunk) {
        require(chunk.size() <= transfer_block_size, "request crossed the native ceiling");
        require(chunk.data() == bytes.data() + total, "partial continuation used the wrong address");
        const auto progressed = std::min(chunk.size(), calls == 0 ? std::size_t{3} : chunk.size());
        std::fill_n(chunk.data(), progressed, std::byte{0xB6});
        total += progressed;
        ++calls;
        return progressed;
    });
    require(calls == 4 && total == bytes.size(), "unexpected partial-transfer schedule");
    require(std::ranges::all_of(bytes, [](auto b) { return b == std::byte{0xB6}; }),
            "partial-transfer sequence failed to visit every byte");
}
void test_invalid_native_results() {
    std::vector<std::byte> bytes(transfer_block_size * 2);
    int calls = 0;
    expect_io([&] { transfer_exact(std::span(bytes), [&](auto chunk) {
        ++calls;
        // Smaller than the full remaining span, larger than the offered native chunk.
        return chunk.size() + 1;
    }); });
    require(calls == 1, "invalid count allowed a further native call");
    calls = 0;
    expect_io([&] { transfer_exact(std::span(bytes), [&](auto) {
        return calls++ == 0 ? std::size_t{1} : std::size_t{0};
    }); });
    require(calls == 2, "zero-progress failure did not stop at the failing chunk");
}
void test_const_input_and_noop() {
    const std::array bytes{std::byte{1}, std::byte{3}, std::byte{5}};
    unsigned total = 0;
    transfer_exact(std::span<const std::byte>(bytes), [&](auto chunk) {
        total += std::to_integer<unsigned>(chunk.front());
        return std::size_t{1};
    });
    require(total == 9, "const write input did not advance exactly");
    transfer_exact(std::span<const std::byte>{}, [](auto) -> std::size_t {
        throw std::runtime_error("empty transfer reached native code");
    });
}
} // namespace

int main() {
    try {
        test_partial_and_chunk_boundaries();
        test_invalid_native_results();
        test_const_input_and_noop();
        std::cout << "PASS: bounded native chunks, partial progression, overreported and zero counts, const and no-op transfers\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
