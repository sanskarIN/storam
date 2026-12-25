#include "storam/cached_file_store.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using storam::CachedFileStore;
constexpr std::size_t page = CachedFileStore::page_size;
constexpr std::size_t capacity = 7 * page + 13;
constexpr std::size_t rounds = 120;
struct TempDir {
    fs::path path;
    explicit TempDir(const fs::path& parent) {
        for (unsigned n = 0; n < 100; ++n) {
            path = parent / ("storam-oracle-" + std::to_string(n));
            if (fs::create_directory(path)) return;
        }
        throw std::runtime_error("could not reserve a scratch test directory");
    }
    ~TempDir() { std::error_code err; fs::remove_all(path,err); }
};
void require(bool condition, std::string_view failure) {
    if (!condition) throw std::runtime_error(std::string(failure));
}
struct Oracle {
    std::size_t limit;
    std::vector<std::byte> bytes = std::vector<std::byte>(capacity);
    std::vector<std::size_t> newest;
    std::uint64_t hits = 0, misses = 0, evictions = 0;
    void read(std::size_t offset, std::size_t size) {
        if (size == 0 || limit == 0) return;
        const auto last = (offset + size - 1) / page;
        for (auto key = offset / page; key <= last; ++key) {
            const auto it = std::ranges::find(newest,key);
            if (it != newest.end()) {
                ++hits;
                newest.erase(it);
            } else {
                ++misses;
                if (newest.size() == limit) {
                    newest.pop_back();
                    ++evictions;
                }
            }
            newest.insert(newest.begin(), key);
        }
    }
    void write(std::size_t offset, std::span<const std::byte> payload) {
        if (payload.empty()) return;
        const auto first = offset / page, last = (offset + payload.size() - 1) / page;
        std::erase_if(newest,[&](auto key) { return key >= first && key <= last; });
        std::ranges::copy(payload,bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    void compare(const CachedFileStore& cache) const {
        const auto s = cache.cache_stats();
        require(s.resident_pages == newest.size() && s.page_hits == hits &&
                s.page_misses == misses && s.evictions == evictions,
                "cache counters do not match independent page oracle");
    }
};
template<class Call>
void expect_range_error(Call call) {
    try { call(); }
    catch (const std::out_of_range&) { return; }
    throw std::runtime_error("invalid range accepted");
}
std::uint32_t next(std::uint32_t& state) {
    state = state * 1664525U + 1013904223U;
    return state;
}
void read_and_compare(CachedFileStore& cache, Oracle& oracle, std::size_t offset, std::size_t size) {
    std::vector<std::byte> observed(size, std::byte{0xA5});
    cache.read(offset, observed);
    oracle.read(offset,size);
    require(std::equal(observed.begin(),observed.end(),
                       oracle.bytes.begin() + static_cast<std::ptrdiff_t>(offset)),
            "cached bytes do not match independent backing-store oracle");
    oracle.compare(cache);
}
void check(const fs::path& path, std::size_t limit) {
    Oracle oracle{limit, std::vector<std::byte>(capacity), {}, 0, 0, 0};
    {
        auto cache = CachedFileStore::create_new(path,capacity,limit);
        std::uint32_t state = 0xbf214027U;
        for (std::size_t n = 0; n < rounds; ++n) {
            const std::size_t proposed = (next(state) >> 7) % (capacity + 1);
            const std::size_t border = (n % 7 + 1) * page - 1;
            const auto offset = n % 5 == 0 ? border : proposed;
            const auto span = static_cast<std::size_t>(next(state) >> 7) % (page * 2);
            const auto size = std::min(n % 13 == 0 ? std::size_t{0} : span, capacity-offset);
            if (n % 3 == 0) {
                std::vector<std::byte> written(size);
                for (std::size_t i = 0; i < size; ++i) {
                    written[i] = static_cast<std::byte>((i * 23U + n * 31U) & 0xffU);
                }
                cache.write(offset,written);
                oracle.write(offset,written);
                oracle.compare(cache);
                read_and_compare(cache,oracle,offset,size);
            } else {
                read_and_compare(cache,oracle,offset,size);
            }
            if (n % 10 == 0) {
                std::array guard{std::byte{0xAA},std::byte{0xBB}};
                for (const auto wide : std::array<std::uint64_t,2>{32ULL << 30, std::numeric_limits<std::uint64_t>::max()}) {
                    expect_range_error([&]{cache.read(wide,guard);});
                    expect_range_error([&]{cache.write(wide,guard);});
                }
                expect_range_error([&]{cache.read(capacity - 1,guard);});
                expect_range_error([&]{cache.write(capacity - 1,guard);});
                require(guard == std::array{std::byte{0xAA},std::byte{0xBB}},"rejected cache read mutated caller buffer");
                oracle.compare(cache);
            }
        }
        cache.sync();
    }
    auto raw = CachedFileStore::open_existing(path,capacity,0);
    std::vector<std::byte> reopened(capacity);
    raw.read(0,reopened);
    require(reopened == oracle.bytes,"cached write-through did not persist exact oracle bytes");
}
}
int main() {
    try {
        TempDir dir(fs::temp_directory_path());
        for (std::size_t pages : {0,1,2,4,64})
            check(dir.path / ("store-" + std::to_string(pages)), pages);
        std::cout << "PASS: 600 deterministic cache operations, per-operation counters, rejected wide/edge ranges, and exact reopen bytes\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
