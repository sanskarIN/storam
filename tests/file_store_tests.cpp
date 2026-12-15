#include <barrier>
#include "storam/file_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

namespace {
using storam::FileStore;
namespace fs = std::filesystem;
constexpr std::size_t capacity = 1024 * 1024 + 19;

void require(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template<class Error, class Function>
void rejects(Function function, const char* description) {
    try {
        function();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(description);
}

class TestDirectory {
public:
    TestDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            const auto candidate = fs::current_path() /
                ("storam-test-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (fs::create_directory(candidate)) {
                path = candidate;
                return;
            }
        }
        throw std::runtime_error("Could not reserve a test directory");
    }
    ~TestDirectory() {
        // Remove only this run's expected fixtures; never traverse a directory.
        try {
            for (const auto* fixture : {u"payload-\u03b1.stor", u"bounds.stor",
                                        u"empty.stor", u"threads.stor", u"checked-reopen.stor"}) {
                std::error_code error;
                fs::remove(path / fs::path(fixture), error);
            }
            std::error_code error;
            fs::remove(path, error);
        } catch (...) {
            // Teardown is best-effort and must not hide the test result.
        }
    }
    TestDirectory(const TestDirectory&) = delete;
    TestDirectory& operator=(const TestDirectory&) = delete;
    fs::path path;
};

void test_create_reopen(const fs::path& root) {
    const auto path = root / fs::path(u"payload-\u03b1.stor");
    std::vector<std::byte> expected(capacity, std::byte{});
    {
        auto file = FileStore::create_new(path, capacity);
        require(file.capacity() == capacity, "create reports wrong capacity");
        std::vector<std::byte> actual(capacity, std::byte{0xff});
        file.read(0, actual);
        require(expected == actual, "a new file must read as zeros throughout");
        const std::size_t start = 65531;
        const std::size_t size = 200009;
        for (std::size_t i = 0; i < size; ++i) {
            expected[start + i] = static_cast<std::byte>((i * 29 + 7) % 251);
        }
        file.write(start, std::span<const std::byte>{expected}.subspan(start, size));
        expected.back() = std::byte{0x55};
        file.write(capacity - 1, std::span<const std::byte>{expected}.last(1));
        file.sync();
    }
    require(fs::file_size(path) == capacity, "physical file length is wrong");
    rejects<std::system_error>([&] { FileStore::create_new(path, 1); },
                               "create_new replaced an existing file");
    auto file = FileStore::open_existing(path);
    require(file.capacity() == capacity, "reopen reports wrong capacity");
    std::vector<std::byte> actual(capacity);
    file.read(0, actual);
    require(expected == actual, "reopened data or preservation check failed");
}

void test_ranges(const fs::path& root) {
    const auto path = root / "bounds.stor";
    rejects<std::invalid_argument>([&] { FileStore::create_new(path, 0); }, "zero accepted");
    rejects<std::invalid_argument>([&] { FileStore::create_new(path, FileStore::max_capacity + 1); },
                                   "oversize accepted");
    require(!fs::exists(path), "invalid create touched the filesystem");
    auto file = FileStore::create_new(path, 1);
    const auto largest = std::numeric_limits<std::uint64_t>::max();
    std::array data{std::byte{0xaa}, std::byte{0xbb}};
    file.read(1, {});
    file.write(1, {});
    rejects<std::out_of_range>([&] { file.read(0, data); }, "invalid read accepted");
    require(data[0] == std::byte{0xaa} && data[1] == std::byte{0xbb}, "invalid read changed buffer");
    rejects<std::out_of_range>([&] { file.write(0, data); }, "invalid write accepted");
    rejects<std::out_of_range>([&] { file.read(largest, data); }, "overflowing read accepted");
    rejects<std::out_of_range>([&] { file.write(largest, {}); }, "empty write past end accepted");
    file.read(0, std::span{data}.first(1));
    require(data[0] == std::byte{}, "invalid write changed file");
}

void test_bad_inputs(const fs::path& root) {
    rejects<std::system_error>([&] { FileStore::open_existing(root / "missing.store"); },
                               "missing file accepted");
    rejects<std::invalid_argument>([] { FileStore::create_new({}, 1); }, "empty name accepted");
#ifdef _WIN32
    rejects<std::invalid_argument>(
        [] { FileStore::open_existing(fs::path{LR"(\\.\STORAM_NOT_A_DEVICE)"}); },
        "Windows device namespace was not rejected before opening");
    rejects<std::invalid_argument>(
        [] { FileStore::open_existing(fs::path{LR"(//?/STORAM_NOT_A_DEVICE)"}); },
        "Windows slash spelling of device namespace was not rejected");
#endif
    const auto path = root / "empty.stor";
    { std::ofstream file(path, std::ios::binary); require(file.good(), "cannot create empty file"); }
    rejects<std::invalid_argument>([&] { FileStore::open_existing(path); }, "empty file accepted");
    // Successful reopen after the failed validation also catches leaked exclusive Windows handles.
    { std::ofstream file(path, std::ios::binary); file.put('X'); require(file.good(), "cannot seed file"); }
    auto file = FileStore::open_existing(path);
    std::byte value{};
    file.read(0, std::span(&value, 1));
    require(value == static_cast<std::byte>('X'), "unexpected existing byte");
}

void test_checked_reopen(const fs::path& root) {
    const auto path = root / "checked-reopen.stor";
    { auto file = FileStore::create_new(path, 4); }
    for (const auto length : {0ULL, 3ULL, 5ULL, FileStore::max_capacity + 1ULL}) {
        rejects<std::invalid_argument>([&] { FileStore::open_existing(path, length); },
                                       "checked reopen accepted invalid length");
    }
    auto file = FileStore::open_existing(path, 4);
    require(file.capacity() == 4, "checked reopen changed the capacity");
    std::array<std::byte, 4> bytes{};
    bytes.fill(std::byte{0xaa});
    file.read(0, bytes);
    require(std::ranges::all_of(bytes, [](auto byte) { return byte == std::byte{}; }),
            "failed checked reopen changed the file");
}

void test_concurrency(const fs::path& root) {
    constexpr std::size_t workers = 6;
    constexpr std::size_t size = 70003;
    auto file = FileStore::create_new(root / "threads.stor", workers * size);
    std::atomic<bool> good{true};
    {
        std::vector<std::jthread> threads;
        for (std::size_t worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                try {
                    const auto offset = worker * size;
                    std::vector<std::byte> out(size);
                    for (unsigned pass = 0; pass < 16; ++pass) {
                        const auto value = static_cast<std::byte>(worker * 32 + pass + 1);
                        const std::vector data(size, value);
                        file.write(offset, data);
                        file.read(offset, out);
                        if (data != out) {
                            good.store(false);
                        }
                    }
                } catch (...) {
                    good.store(false);
                }
            });
        }
    }
    require(good.load(), "concurrent file transfers failed");
    std::vector<std::byte> region(size);
    for (std::size_t worker = 0; worker < workers; ++worker) {
        file.read(worker * size, region);
        const auto value = static_cast<std::byte>(worker * 32 + 16);
        require(std::ranges::all_of(region, [=](auto byte) { return byte == value; }),
                "concurrent writer corrupted a region");
    }
}
void test_positional_readers_and_serialized_writers(const fs::path& path,
                                                     storam::ReadConcurrency mode) {
    constexpr std::size_t size = 3 * 65536 + 19;
    constexpr std::size_t offset = 8191;
    constexpr std::size_t readers = 2;
    constexpr unsigned rounds = 120;
    std::array<std::vector<std::byte>, 2> patterns{
        std::vector<std::byte>(size), std::vector<std::byte>(size)
    };
    for (std::size_t i = 0; i < size; ++i) {
        patterns[0][i] = static_cast<std::byte>((i * 17 + i / 257) % 251);
        patterns[1][i] = patterns[0][i] ^ std::byte{0xff};
    }
    {
        auto file = FileStore::create_new(path, offset + size, mode);
        file.write(offset, patterns[0]);
        std::barrier start(static_cast<std::ptrdiff_t>(readers + 1));
        std::atomic<bool> good{true};
        std::vector<std::jthread> threads;
        for (std::size_t reader = 0; reader < readers; ++reader) {
            threads.emplace_back([&, reader] {
                start.arrive_and_wait();
                try {
                    const auto first = reader * 997;
                    std::vector<std::byte> data(size - 2 * first);
                    for (unsigned j = 0; j < rounds; ++j) {
                        file.read(offset + first, data);
                        if (!std::ranges::equal(data, std::span(patterns[0]).subspan(first, data.size())) &&
                            !std::ranges::equal(data, std::span(patterns[1]).subspan(first, data.size()))) {
                            good.store(false);
                            break;
                        }
                    }
                } catch (...) { good.store(false); }
            });
        }
        start.arrive_and_wait();
        for (unsigned j = 0; j < rounds; ++j) {
            file.write(offset, patterns[j % 2]);
            if (j % 16 == 0) {
                file.sync();
            }
        }
        threads.clear(); // join readers before checking results
        require(good.load(), "positional read observed a wrong offset or a torn in-process write");
        file.sync();
    }
    auto file = FileStore::open_existing(path, offset + size, mode);
    std::vector<std::byte> data(size);
    file.read(offset, data);
    require(data == patterns[(rounds - 1) % 2], "final synchronized data changed after reopen");
}
} // namespace

int main() {
    try {
        TestDirectory directory;
        test_create_reopen(directory.path);
        test_ranges(directory.path);
        test_bad_inputs(directory.path);
        test_checked_reopen(directory.path);
        test_concurrency(directory.path);
        test_positional_readers_and_serialized_writers(directory.path / "parallel.stor",
                                                       storam::ReadConcurrency::parallel);
        test_positional_readers_and_serialized_writers(directory.path / "serialized.stor",
                                                       storam::ReadConcurrency::serialized);
        std::cout << "PASS: creation/reopen, checked reopen, ranges, bad inputs, concurrent transfers\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
