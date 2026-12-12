#include "storam/cached_file_store.hpp"
#include "storam/region_store.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
std::optional<std::size_t> fail_read_after;
std::optional<std::size_t> fail_write_after;
std::size_t writes_before_fault = 0;
std::size_t read_calls = 0;
std::size_t write_calls = 0;

void require(bool good, const char* message) {
    if (!good) { throw std::runtime_error(message); }
}

std::size_t prefix(std::optional<std::size_t>& fault, std::size_t size) {
    if (!fault) { return size; }
    require(*fault < size, "fault must occur before the transfer completes");
    return std::exchange(fault, std::nullopt).value();
}

[[noreturn]] void scripted_failure(std::size_t confirmed) {
    throw storam::TransferError(
        std::system_error(std::make_error_code(std::errc::io_error), "scripted partial I/O"), confirmed);
}

template<class Operation>
void require_io_error(Operation run, std::size_t expected) {
    try {
        run();
    } catch (const storam::TransferError& error) {
        require(error.confirmed_bytes() == expected, "unexpected I/O progress");
        require(error.code() == std::make_error_code(std::errc::io_error), "unexpected I/O error");
        return;
    }
    throw std::runtime_error("expected scripted I/O error");
}
} // namespace

// Substitute FileStore definitions exist only in this test executable. Linking
// production file_store.cpp or libstoram here would be an ODR violation.
namespace storam {
struct FileStore::State { std::vector<std::byte> bytes; };

FileStore::FileStore(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
FileStore::~FileStore() = default;
FileStore FileStore::create_new(const std::filesystem::path&, std::uint64_t capacity) {
    require(capacity > 0 && capacity <= FileStore::max_capacity, "invalid fixture capacity");
    auto state = std::make_unique<State>();
    state->bytes.resize(static_cast<std::size_t>(capacity), std::byte{0x51});
    return FileStore(std::move(state));
}

FileStore FileStore::open_existing(const std::filesystem::path&, std::uint64_t) {
    throw std::logic_error("the fault fixture does not exercise reopening");
}

std::uint64_t FileStore::capacity() const noexcept { return state_->bytes.size(); }
void FileStore::read(std::uint64_t offset, std::span<std::byte> out) {
    require(offset <= capacity() && out.size() <= capacity() - offset, "fake backing read overflow");
    ++read_calls;
    const auto n = prefix(fail_read_after, out.size());
    const auto input = std::span(state_->bytes).subspan(static_cast<std::size_t>(offset), n);
    std::ranges::copy(input, out.begin());
    if (n != out.size()) { scripted_failure(n); }
}

void FileStore::write(std::uint64_t offset, std::span<const std::byte> data) {
    require(offset <= capacity() && data.size() <= capacity() - offset, "fake backing write overflow");
    ++write_calls;
    std::size_t n = data.size();
    if (writes_before_fault != 0) {
        --writes_before_fault;
    } else {
        n = prefix(fail_write_after, data.size());
    }
    const auto output = std::span(state_->bytes).subspan(static_cast<std::size_t>(offset), n);
    std::ranges::copy(data.first(n), output.begin());
    if (n != data.size()) { scripted_failure(n); }
}

void FileStore::sync() {}
} // namespace storam

namespace {
using storam::CachedFileStore;
constexpr auto page = CachedFileStore::page_size;
constexpr std::byte old_byte{0x51};

void test_failed_write() {
    auto cache = CachedFileStore::create_new("in-memory", 3 * page, 3);
    std::array<std::byte, 1> single{};
    for (const auto offset : {0 * page, page, 2 * page}) {
        cache.read(offset, single);
        require(single.front() == old_byte, "unexpected primed value");
    }
    const auto primed = cache.cache_stats();
    require(primed.resident_pages == 3 && primed.page_misses == 3, "not all pages primed");

    const std::array write{std::byte{0x61}, std::byte{0x62}, std::byte{0x63},
                           std::byte{0x64}, std::byte{0x65}, std::byte{0x66}};
    fail_write_after = 3; // Two bytes in page zero and one byte in page one.
    require_io_error([&] { cache.write(page - 2, write); }, 3);
    require(!fail_write_after, "write fault not consumed");
    const auto failed = cache.cache_stats();
    require(failed.resident_pages == 1 && failed.page_misses == 3 && failed.evictions == 0,
            "failed write did not invalidate exactly the affected pages");

    cache.read(2 * page, single);
    require(single.front() == old_byte && cache.cache_stats().page_hits == 1,
            "untouched resident did not hit");

    std::array<std::byte, 6> observed{};
    cache.read(page - 2, observed);
    require(observed == std::array{write[0], write[1], write[2], old_byte, old_byte, old_byte},
            "reloaded backing data did not reflect the committed prefix");
    const auto reloaded = cache.cache_stats();
    require(reloaded.resident_pages == 3 && reloaded.page_misses == 5 && reloaded.page_hits == 1,
            "both affected pages did not miss");
}

void test_failed_tail_read() {
    auto cache = CachedFileStore::create_new("in-memory", page + 11, 1);
    const std::array payload{std::byte{0x77}, std::byte{0x78}};
    cache.write(page + 9, payload);
    std::array<std::byte, 1> first{};
    cache.read(0, first);
    require(first.front() == old_byte && cache.cache_stats().resident_pages == 1,
            "missing initial resident before fault");

    std::array destination{std::byte{0xee}, std::byte{0xff}};
    fail_read_after = 3; // Partial fill into an internal slot, before requested tail bytes.
    require_io_error([&] { cache.read(page + 9, destination); }, 0);
    require(!fail_read_after, "read fault not consumed");
    require(destination == std::array{std::byte{0xee}, std::byte{0xff}},
            "the failed single-page fill was copied to caller memory");
    const auto failed = cache.cache_stats();
    require(failed.resident_pages == 0 && failed.page_misses == 2 && failed.evictions == 1,
            "partially filled page was published or eviction was miscounted");

    cache.read(page + 9, destination);
    require(destination == payload, "tail retry did not read a full correct page");
    const auto retried = cache.cache_stats();
    require(retried.resident_pages == 1 && retried.page_misses == 3 &&
                retried.page_hits == 0 && retried.evictions == 1, "retry did not miss");
    cache.read(page + 9, destination);
    require(cache.cache_stats().page_hits == 1 && destination == payload, "tail retry failed to cache");
}

void test_enabled_cross_page_progress() {
    auto cache = CachedFileStore::create_new("in-memory", page + 11, 2);
    std::array<std::byte, 1> first{};
    cache.read(0, first);
    require(first.front() == old_byte, "failed to prime first page");
    std::array<std::byte, 5> output{};
    fail_read_after = 3;
    require_io_error([&] { cache.read(page - 2, output); }, 2);
    require(output == std::array{old_byte, old_byte, std::byte{}, std::byte{}, std::byte{}},
            "caller prefix does not match reported progress");
    const auto failed = cache.cache_stats();
    require(failed.resident_pages == 1 && failed.page_hits == 1 && failed.page_misses == 2,
            "failed fill appeared resident");
    cache.read(page - 2, output);
    require(std::ranges::all_of(output, [](auto byte) { return byte == old_byte; }),
            "full retry did not restore output");
}

void test_disabled_preserves_backend_progress() {
    auto cache = CachedFileStore::create_new("in-memory", page, 0);
    std::array<std::byte, 4> observed{};
    fail_read_after = 2;
    require_io_error([&] { cache.read(0, observed); }, 2);
    require(observed == std::array{old_byte, old_byte, std::byte{}, std::byte{}},
            "bypassed read hid the backend's prefix");
    require(cache.cache_stats().page_hits == 0 && cache.cache_stats().page_misses == 0,
            "disabled cache produced cache counters");
}

void test_region_failed_initialization() {
    using storam::RegionStore;
    auto store = RegionStore::create_new("in-memory", 20000);
    const auto guard = store.allocate(32);
    require(guard.has_value(), "missing guard extent");
    const std::array sent{std::byte{0x13}, std::byte{0x14}, std::byte{0x15}};
    store.write(*guard, 0, sent);
    const auto before = store.stats();
    const auto prior_writes = write_calls;
    fail_write_after = 3;
    writes_before_fault = 1; // One whole zero chunk, then three bytes in the next.
    try {
        const auto unexpected = store.allocate(8193);
        (void)unexpected;
        throw std::runtime_error("allocation with failed zeroing succeeded");
    } catch (const storam::TransferError&) {
        throw std::runtime_error("internal initialization leaked public transfer progress");
    } catch (const std::system_error& error) {
        require(error.code() == std::make_error_code(std::errc::io_error) &&
                    std::string_view(error.what()).find("scripted partial I/O") != std::string_view::npos,
                "initialization lost the backing error");
    }
    require(!fail_write_after && write_calls == prior_writes + 2, "did not exercise later zero chunk");
    const auto after = store.stats();
    require(after.live_extents == before.live_extents && after.free_bytes == before.free_bytes &&
                after.largest_free_extent == before.largest_free_extent, "failed allocation committed metadata");
    const auto retried = store.allocate(8193);
    require(retried && retried->offset() == 32, "failed initialization leaked the candidate gap");
    std::vector observed(8193U, std::byte{0xff});
    store.read(*retried, 0, observed);
    require(std::ranges::all_of(observed, [](auto byte) { return byte == std::byte{}; }),
            "retried allocation exposed uninitialized bytes");
    std::array<std::byte, 3> protected_bytes{};
    store.read(*guard, 0, protected_bytes);
    require(protected_bytes == sent, "failed initialization or retry touched another extent");
}

void test_region_validation_and_partial_progress() {
    using storam::RegionStore;
    auto store = RegionStore::create_new("in-memory", 128);
    auto other = RegionStore::create_new("in-memory", 128);
    const auto old = store.allocate(8);
    const auto foreign = other.allocate(8);
    require(old && foreign && store.release(*old), "fixture setup failed");
    const auto fresh = store.allocate(8);
    require(fresh && fresh->offset() == old->offset(), "fixture did not reuse the lease offset");
    const auto reads = read_calls, writes = write_calls;
    std::array<std::byte, 4> out{};
    for (const auto& lease : {*old, *foreign}) {
        try { store.read(lease, 0, out); throw std::runtime_error("invalid lease read accepted"); }
        catch (const std::invalid_argument&) {}
        try { store.write(lease, 0, {}); throw std::runtime_error("invalid lease write accepted"); }
        catch (const std::invalid_argument&) {}
    }
    try { store.read(*fresh, 7, out); throw std::runtime_error("escaped read accepted"); }
    catch (const std::out_of_range&) {}
    try { store.write(*fresh, 10, {}); throw std::runtime_error("escaped empty write accepted"); }
    catch (const std::out_of_range&) {}
    require(read_calls == reads && write_calls == writes, "validation failures performed backing I/O");
    const std::array input{std::byte{0x23}, std::byte{0x24}, std::byte{0x25}, std::byte{0x26}};
    fail_write_after = 2;
    require_io_error([&] { store.write(*fresh, 2, input); }, 2);
    store.read(*fresh, 2, out);
    require(out == std::array{input[0], input[1], std::byte{}, std::byte{}},
            "region write did not preserve confirmed prefix or isolate unwritten bytes");
    fail_read_after = 1;
    out.fill(std::byte{0x99});
    require_io_error([&] { store.read(*fresh, 2, out); }, 1);
    require(out == std::array{input[0], std::byte{0x99}, std::byte{0x99}, std::byte{0x99}},
            "region read altered reported prefix semantics");
}
} // namespace

int main() {
    try {
        test_failed_write();
        test_failed_tail_read();
        test_enabled_cross_page_progress();
        test_disabled_preserves_backend_progress();
        test_region_failed_initialization();
        test_region_validation_and_partial_progress();
        std::cout << "PASS: cache coherence/progress, region initialization rollback and validation/progress\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
