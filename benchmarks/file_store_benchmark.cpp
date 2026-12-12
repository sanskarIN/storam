#include "storam/file_store.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::duration<double, std::milli>;
constexpr std::size_t capacity = 1024 * 1024, block = 4096, count = 128;
using Bytes = std::vector<std::byte>;
struct Write { std::size_t offset{}; std::array<std::byte, block> bytes{}; };
struct Trace { std::vector<Write> writes = std::vector<Write>(count); std::array<std::size_t, count> reads{}; };

Trace make_trace() {
    std::uint32_t state = 0x12345678U;
    const auto next_offset = [&] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return static_cast<std::size_t>(state) % (capacity / block) * block;
    };
    Trace trace;
    for (std::size_t i = 0; i < count; ++i) {
        trace.writes[i].offset = next_offset();
        for (std::size_t j = 0; j < block; ++j) {
            trace.writes[i].bytes[j] = static_cast<std::byte>((37 * i + 17 * j + j / 257) % 251);
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        trace.reads[i] = i % 2 == 0 ? trace.writes[count - 1 - i].offset : next_offset();
    }
    return trace;
}

std::uint64_t hash(std::span<const std::byte> bytes) {
    std::uint64_t value = 14695981039346656037ULL;
    for (auto byte : bytes) {
        value ^= std::to_integer<unsigned char>(byte);
        value *= 1099511628211ULL;
    }
    return value;
}

struct Ram {
    Bytes bytes = Bytes(capacity);
    void write(std::size_t offset, std::span<const std::byte> data) {
        std::ranges::copy(data, std::span(bytes).subspan(offset).begin());
    }
    void read(std::size_t offset, std::span<std::byte> out) const {
        std::ranges::copy(std::span(bytes).subspan(offset, out.size()), out.begin());
    }
};

class Scratch {
public:
    explicit Scratch(const fs::path& parent) {
        if (!fs::is_directory(parent)) {
            throw std::invalid_argument("scratch parent must be an existing directory");
        }
        const auto stamp = Clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            const auto candidate = parent / ("storam-bench-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (fs::create_directory(candidate)) {
                path = candidate;
                return;
            }
        }
        throw std::runtime_error("could not reserve a benchmark directory");
    }
    ~Scratch() { std::error_code ec; fs::remove(path, ec); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    fs::path path;
};

struct Sample { double setup{}, write{}, sync{}, read{}; std::uint64_t observations{}, image{}; };

template<class Create>
Sample measure(const Trace& trace, const Bytes& expected, Create create) {
    Bytes observed(count * block), image(capacity);
    const auto begin = Clock::now();
    auto store = create();
    const auto created = Clock::now();
    for (const auto& write : trace.writes) {
        store.write(write.offset, write.bytes);
    }
    const auto written = Clock::now();
    double sync_ms{};
    if constexpr (requires { store.sync(); }) {
        store.sync();
        sync_ms = Ms(Clock::now() - written).count();
    }
    const auto begin_reads = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        store.read(trace.reads[i], std::span(observed).subspan(i * block, block));
    }
    const auto end_reads = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        if (!std::ranges::equal(std::span(observed).subspan(i * block, block),
                                std::span(expected).subspan(trace.reads[i], block))) {
            throw std::runtime_error("read trace differs from model");
        }
    }
    store.read(0, image);
    if (image != expected) {
        throw std::runtime_error("final image differs from model");
    }
    const auto observations = hash(observed), image_hash = hash(image);
    if (observations != 0x43047d5e888798d8ULL || image_hash != 0x8ad092007c662c85ULL) {
        throw std::runtime_error("fixed trace checksum changed");
    }
    return {Ms(created - begin).count(), Ms(written - created).count(),
            sync_ms, Ms(end_reads - begin_reads).count(), observations, image_hash};
}

void print(unsigned i, bool is_file, const Sample& s) {
    std::cout << i << ',' << (is_file ? "file" : "ram") << ',' << capacity
              << ',' << count * block << ',' << count * block << ','
              << std::fixed << std::setprecision(6) << s.setup << ',' << s.write << ',';
    if (is_file) { std::cout << s.sync; } else { std::cout << "NA"; }
    std::cout << ',' << s.read << ',' << std::hex << s.observations << ',' << s.image << std::dec << '\n';
}
} // namespace

int main(int argc, char** argv) {
    const bool verify = argc == 3 && std::string_view(argv[2]) == "--verify";
    if (argc != 2 && !verify) {
        std::cerr << "Usage: storam_benchmark <existing-private-scratch-parent> [--verify]\n";
        return 2;
    }
    try {
        const Scratch scratch{fs::path(argv[1])};
        const auto trace = make_trace();
        Bytes expected(capacity);
        for (const auto& write : trace.writes) {
            for (std::size_t j = 0; j < block; ++j) {
                expected.at(write.offset + j) = write.bytes.at(j);
            }
        }
        std::cout << "trial,backend,capacity_bytes,write_bytes,read_bytes,setup_ms,"
                     "write_ms,sync_ms,read_ms,reads_fnv1a64,image_fnv1a64\n";
        for (unsigned i = 0; i < (verify ? 1U : 4U); ++i) {
            const auto backing = scratch.path / ("trial-" + std::to_string(i) + ".store");
            const auto file = [&] {
                const auto sample = measure(trace, expected, [&] {
                    return storam::FileStore::create_new(backing, capacity);
                });
                if (!fs::remove(backing)) {
                    throw std::runtime_error("trial file unexpectedly absent");
                }
                print(i + 1, true, sample);
            };
            const auto ram = [&] { print(i + 1, false, measure(trace, expected, [] { return Ram{}; })); };
            if (i % 2 == 0) { ram(); file(); } else { file(); ram(); }
        }
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
