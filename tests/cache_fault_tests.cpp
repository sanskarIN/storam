#include "storam/cached_file_store.hpp"
#include "storam/region_store.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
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
std::size_t reads_before_fault = 0;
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
    std::size_t n = out.size();
    if (reads_before_fault != 0) {
        --reads_before_fault;
    } else {
        n = prefix(fail_read_after, out.size());
    }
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

template<class Op>
void require_batch_error(Op run, std::size_t count, std::size_t prefix_bytes) {
    try { run(); }
    catch (const std::system_error& error) {
        const auto* batch = dynamic_cast<const storam::BatchTransferError*>(&error);
        require(batch && batch->completed_requests() == count &&
                    batch->confirmed_bytes_in_request() == prefix_bytes,
                "batch progress did not report completed requests and exact prefix");
        require(error.code() == std::make_error_code(std::errc::io_error) &&
                    std::string_view(error.what()).find("scripted partial I/O") != std::string_view::npos,
                "batch lost underlying error identity");
        return;
    }
    throw std::runtime_error("expected scripted batch I/O error");
}

void test_batch_write_and_read_failure() {
    using storam::RegionStore;
    auto store = RegionStore::create_new("in-memory", 128);
    const auto a = store.allocate(16);
    const auto b = store.allocate(16);
    require(a && b, "missing batch fixture lease");
    const std::array data{std::byte{0xa1}, std::byte{0xa2}, std::byte{0xa3}};
    const std::array ops{
        RegionStore::WriteRequest{*a, 0, data},
        RegionStore::WriteRequest{*a, 16, {}},
        RegionStore::WriteRequest{*b, 1, data},
        RegionStore::WriteRequest{*b, 5, data},
    };
    const auto previous_writes = write_calls;
    fail_write_after = 1;
    writes_before_fault = 1;
    require_batch_error([&] { store.write_batch(ops); }, 2, 1);
    require(write_calls == previous_writes + 2 && !fail_write_after, "empty or later write was issued");
    std::array<std::byte, 8> first{}, second{};
    store.read(*a, 0, first);
    store.read(*b, 0, second);
    require(std::ranges::equal(std::span(first).first(3), data), "first write was rolled back");
    require(second == std::array{std::byte{}, data[0], std::byte{}, std::byte{}, std::byte{},
                                 std::byte{}, std::byte{}, std::byte{}}, "incorrect partial write image");

    std::array<std::byte, 3> init{}, failed{}, not_issued{};
    init.fill(std::byte{0xff}); failed.fill(std::byte{0xff}); not_issued.fill(std::byte{0xff});
    const std::array reads{
        RegionStore::ReadRequest{*a, 0, init},
        RegionStore::ReadRequest{*a, 16, {}},
        RegionStore::ReadRequest{*b, 1, failed},
        RegionStore::ReadRequest{*a, 8, not_issued},
    };
    const auto previous_reads = read_calls;
    fail_read_after = 1;
    reads_before_fault = 1;
    require_batch_error([&] { store.read_batch(reads); }, 2, 1);
    require(read_calls == previous_reads + 2 && !fail_read_after, "empty or later read was issued");
    require(init == data && failed == std::array{data[0], std::byte{0xff}, std::byte{0xff}} &&
                std::ranges::all_of(not_issued, [](auto byte) { return byte == std::byte{0xff}; }),
            "confirmed prefix or remaining outputs were wrong");
}

void test_batch_size_limits() {
    using storam::RegionStore;
    constexpr std::size_t chunk = 1024 * 1024;
    auto store = RegionStore::create_new("in-memory", chunk + 1);
    const auto one = store.allocate(chunk + 1);
    require(one.has_value(), "missing size fixture lease");
    const std::vector<std::byte> payload(chunk + 1);
    std::vector bad(RegionStore::max_batch_requests + 1, RegionStore::WriteRequest{*one, 0, {}});
    const auto prior = write_calls;
    try { store.write_batch(bad); throw std::runtime_error("request count limit was ignored"); }
    catch (const std::length_error&) {}
    bad.assign(RegionStore::max_batch_requests, RegionStore::WriteRequest{*one, 0, payload});
    try { store.write_batch(bad); throw std::runtime_error("aggregate byte limit was ignored"); }
    catch (const std::length_error&) {}
    require(write_calls == prior, "over-limit batch invoked backing I/O");
    bad.assign(RegionStore::max_batch_requests,
               RegionStore::WriteRequest{*one, 0, std::span(payload).first(chunk)});
    fail_write_after = 0; // Test inclusive maximum without issuing 64 MiB of writes.
    require_batch_error([&] { store.write_batch(bad); }, 0, 0);
    require(write_calls == prior + 1, "maximum-size batch did not reach one scripted backing call");
}

template<class Op>
void require_copy_error(Op run, storam::RegionCopyPhase phase, storam::RegionCopyOrder order,
                        std::uint64_t done, std::uint64_t offset, std::size_t size,
                        std::size_t prefix) {
    try { run(); }
    catch (const std::system_error& cause) {
        const auto* error = dynamic_cast<const storam::RegionCopyError*>(&cause);
        require(error && error->phase() == phase && error->order() == order &&
                    error->completed_bytes() == done && error->failed_chunk_offset() == offset &&
                    error->failed_chunk_size() == size && error->confirmed_in_failed_chunk() == prefix,
                "copy failure progress or coordinates were wrong");
        require(cause.code() == std::make_error_code(std::errc::io_error) &&
                    std::string_view(cause.what()).find("scripted partial I/O") != std::string_view::npos,
                "copy lost backing error context");
        return;
    }
    throw std::runtime_error("expected copy I/O failure");
}

void test_copy_partial_failure() {
    using storam::RegionCopyOrder;
    using storam::RegionCopyPhase;
    auto store = storam::RegionStore::create_new("in-memory", 14000);
    const auto range = store.allocate(14000);
    require(range.has_value(), "missing copy-fault region");
    std::vector<std::byte> original(14000), actual(14000);
    for (std::size_t i = 0; i < original.size(); ++i) {
        original[i] = static_cast<std::byte>((i * 29 + (i / 31) * 7) % 251);
    }
    store.write(*range, 0, original);
    const auto writes = write_calls;
    const auto reads = read_calls;
    fail_write_after = 3;
    writes_before_fault = 1;
    require_copy_error([&] { store.copy(*range, 0, *range, 3, 8197); },
                       RegionCopyPhase::write_destination, RegionCopyOrder::descending,
                       4096, 5, 4096, 3);
    require(write_calls == writes + 2 && read_calls == reads + 2 && !fail_write_after,
            "copy did not stop immediately after failed destination write");
    auto model = original;
    std::ranges::copy(std::span(original).subspan(4101, 4096), model.begin() + 4104);
    std::ranges::copy(std::span(original).subspan(5, 3), model.begin() + 8);
    store.read(*range, 0, actual);
    require(actual == model, "reported descending suffix and failed-chunk prefix were wrong");

    store.write(*range, 0, original);
    const auto pre_reads = read_calls, pre_writes = write_calls;
    fail_read_after = 4;
    reads_before_fault = 1;
    require_copy_error([&] { store.copy(*range, 2, *range, 0, 8199); },
                       RegionCopyPhase::read_source, RegionCopyOrder::ascending,
                       4096, 4096, 4096, 0);
    require(read_calls == pre_reads + 2 && write_calls == pre_writes + 1 && !fail_read_after,
            "failed source staging wrote a partial chunk or continued");
    model = original;
    std::ranges::copy(std::span(original).subspan(2, 4096), model.begin());
    store.read(*range, 0, actual);
    require(actual == model, "reported ascending prefix did not match destination image");
}

void test_copy_preflight_no_io() {
    using storam::RegionStore;
    auto arena = RegionStore::create_new("in-memory", 32);
    auto unrelated = RegionStore::create_new("in-memory", 32);
    const auto a = arena.allocate(16);
    const auto b = arena.allocate(16);
    const auto external = unrelated.allocate(16);
    require(a && b && external && arena.release(*b), "invalid-copy fixture setup failed");
    const auto fresh = arena.allocate(16);
    require(fresh.has_value(), "invalid-copy fixture did not reuse gap");
    const auto r = read_calls, w = write_calls;
    arena.copy(*a, 0, *a, 0, 16);
    arena.copy(*a, 16, *fresh, 16, 0);
    try { arena.copy(*a, 0, *b, 0, 16); throw std::runtime_error("stale destination copied"); }
    catch (const std::invalid_argument&) {}
    try { arena.copy(*external, 0, *fresh, 0, 0); throw std::runtime_error("foreign empty copy accepted"); }
    catch (const std::invalid_argument&) {}
    try { arena.copy(*a, 0, *fresh, 15, 2); throw std::runtime_error("invalid destination copied"); }
    catch (const std::out_of_range&) {}
    try { arena.copy(*a, 17, *fresh, 0, 0); throw std::runtime_error("invalid empty source copied"); }
    catch (const std::out_of_range&) {}
    require(read_calls == r && write_calls == w, "invalid or no-op copies issued backing I/O");
}

void test_fill_fault_and_validation() {
    using storam::RegionStore;
    auto region = RegionStore::create_new("in-memory", 9000);
    auto separate = RegionStore::create_new("in-memory", 9000);
    const auto lease = region.allocate(8000);
    const auto other = separate.allocate(8000);
    require(lease && other, "fill-fault fixture did not allocate");
    const std::vector initial(8000U, std::byte{0x19});
    region.write(*lease, 0, initial);
    const auto previous_writes = write_calls;
    const auto previous_reads = read_calls;
    region.fill(*lease, lease->length(), 0, std::byte{0xff});
    try { region.fill(*other, 0, 0, std::byte{}); throw std::runtime_error("foreign fill accepted"); }
    catch (const std::invalid_argument&) {}
    try { region.fill(*lease, 1, std::numeric_limits<std::uint64_t>::max(), std::byte{}); throw std::runtime_error("overflow fill accepted"); }
    catch (const std::out_of_range&) {}
    try { region.fill(*lease, lease->length() + 1, 0, std::byte{}); throw std::runtime_error("invalid empty fill accepted"); }
    catch (const std::out_of_range&) {}
    require(write_calls == previous_writes && read_calls == previous_reads, "invalid or empty fill performed I/O");

    const auto value = std::byte{0xea};
    fail_write_after = 2;
    writes_before_fault = 1;
    try { region.fill(*lease, 17, 4100, value); throw std::runtime_error("missing scripted fill error"); }
    catch (const storam::TransferError& error) {
        require(error.confirmed_bytes() == 4098 &&
                    error.code() == std::make_error_code(std::errc::io_error) &&
                    std::string_view(error.what()).find("scripted partial I/O") != std::string_view::npos,
                "fill lost cumulative confirmed progress or backing error details");
    }
    require(write_calls == previous_writes + 2 && read_calls == previous_reads && !fail_write_after,
            "fill issued other backing calls after failure");
    auto model = initial;
    std::ranges::fill(std::span(model).subspan(17, 4098), value);
    std::vector<std::byte> observed(initial.size());
    region.read(*lease, 0, observed);
    require(observed == model, "scripted partial fill wrote outside its confirmed prefix");

    require(region.release(*lease), "fill-fault fixture could not release");
    const auto replacement = region.allocate(8000);
    require(replacement && replacement->offset() == lease->offset(), "fill stale fixture did not reuse gap");
    const auto after_reuse = write_calls;
    try { region.fill(*lease, 0, 1, value); throw std::runtime_error("stale fill accepted"); }
    catch (const std::invalid_argument&) {}
    require(write_calls == after_reuse, "stale fill touched replacement");
}

void test_conditional_faults_and_preflight() {
    using storam::RegionStore;
    auto store = RegionStore::create_new("in-memory", 16000);
    const auto range = store.allocate(14000);
    require(range.has_value(), "conditional-fault fixture allocation failed");
    const std::vector original(8200U, std::byte{0x11});
    const std::vector replacement(8200U, std::byte{0x22});
    store.write(*range, 3, original);

    const auto before_reads = read_calls, before_writes = write_calls;
    try {
        (void)store.write_if_equal(*range, 0, original, {});
        throw std::runtime_error("mismatched buffer lengths accepted");
    } catch (const std::invalid_argument&) {}
    try {
        (void)store.write_if_equal(*range, 14001, {}, {});
        throw std::runtime_error("escaped empty update accepted");
    } catch (const std::out_of_range&) {}
    require(store.write_if_equal(*range, 14000, {}, {}), "valid empty update failed");
    require(read_calls == before_reads && write_calls == before_writes, "preflight touched backing");

    auto last_mismatch = original;
    last_mismatch.back() ^= std::byte{1};
    require(!store.write_if_equal(*range, 3, last_mismatch, replacement), "last mismatch accepted");
    require(read_calls == before_reads + 3 && write_calls == before_writes,
            "last-byte mismatch did not finish all comparisons before deciding");

    const auto before_failure = read_calls;
    reads_before_fault = 1;
    fail_read_after = 2;
    try {
        (void)store.write_if_equal(*range, 3, original, replacement);
        throw std::runtime_error("scripted comparison error swallowed");
    } catch (const storam::TransferError&) {
        throw std::runtime_error("private comparison progress escaped as replacement progress");
    } catch (const std::system_error& error) {
        require(error.code() == std::make_error_code(std::errc::io_error) &&
                    std::string_view(error.what()).find("scripted partial I/O") != std::string_view::npos,
                "comparison failure lost its backing error");
    }
    require(read_calls == before_failure + 2 && write_calls == before_writes && !fail_read_after,
            "comparison failure did not stop before the write");
    std::vector<std::byte> observed(original.size());
    store.read(*range, 3, observed);
    require(observed == original, "comparison read failure changed file bytes");

    const auto before_replacement = read_calls;
    fail_write_after = 2050;
    require_io_error([&] { (void)store.write_if_equal(*range, 3, original, replacement); }, 2050);
    require(read_calls == before_replacement + 3 && write_calls == before_writes + 1 && !fail_write_after,
            "write failure did not preserve the single replacement transfer");
    auto model = original;
    std::ranges::copy(std::span(replacement).first(2050), model.begin());
    store.read(*range, 3, observed);
    require(observed == model, "scripted replacement prefix differs");

    require(store.release(*range), "conditional fixture could not release lease");
    const auto fresh = store.allocate(14000);
    require(fresh && fresh->offset() == range->offset(), "conditional fixture did not reuse gap");
    const auto post_reuse_reads = read_calls, post_reuse_writes = write_calls;
    try {
        (void)store.write_if_equal(*range, 0, {}, {});
        throw std::runtime_error("stale empty update accepted");
    } catch (const std::invalid_argument&) {}
    require(read_calls == post_reuse_reads && write_calls == post_reuse_writes,
            "stale update touched a new lease");
}


void test_failed_refill_from_full_cache() {
    constexpr std::size_t tail = 7;
    constexpr std::byte poison{0x99};
    for (const auto fault_prefix : std::array<std::size_t, 3>{0, 2, tail - 1}) {
        auto cache = CachedFileStore::create_new("in-memory", 2 * page + tail, 2);
        const std::array left{std::byte{0x21}, std::byte{0x22}};
        const std::array right{std::byte{0x31}, std::byte{0x32}, std::byte{0x33}};
        cache.write(2 * page - left.size(), left);
        cache.write(2 * page, right);

        std::array<std::byte, 1> one{};
        cache.read(0, one);
        require(one.front() == old_byte, "first cache page seed");
        cache.read(page, one);
        require(one.front() == old_byte, "second cache page seed");
        const auto full = cache.cache_stats();
        require(full.resident_pages == 2 && full.page_hits == 0 &&
                    full.page_misses == 2 && full.evictions == 0, "full cache test preflight");

        std::array<std::byte, 5> cross{};
        cross.fill(poison);
        auto calls = read_calls;
        fail_read_after = fault_prefix;
        require_io_error([&] { cache.read(2 * page - left.size(), cross); }, left.size());
        require(read_calls == calls + 1, "failed page should issue one backing read");
        require(cross == std::array{left[0], left[1], poison, poison, poison},
                "failed full-cache refill published private backing prefix");
        auto stats = cache.cache_stats();
        require(stats.resident_pages == 1 && stats.page_hits == 1 &&
                    stats.page_misses == 3 && stats.evictions == 1,
                "failed miss did not retire only the LRU page");

        calls = read_calls;
        cache.read(page, one);
        require(read_calls == calls && one.front() == old_byte, "surviving page should hit");
        cache.read(2 * page - left.size(), cross);
        require(read_calls == calls + 1, "retry must fill inactive tail slot exactly once");
        require(cross == std::array{left[0], left[1], right[0], right[1], right[2]},
                "refilled tail did not expose the correct backing bytes");
        stats = cache.cache_stats();
        require(stats.resident_pages == 2 && stats.page_hits == 3 &&
                    stats.page_misses == 4 && stats.evictions == 1,
                "retry failed to use the vacancy left by the old LRU");
        cache.read(0, one);
        require(read_calls == calls + 2 && one.front() == old_byte,
                "evicted page incorrectly hit or retained stale slot contents");
        cache.read(2 * page, one);
        require(read_calls == calls + 2 && one.front() == right[0],
                "retry-installed tail page did not survive the next eviction");
        stats = cache.cache_stats();
        require(stats.resident_pages == 2 && stats.page_hits == 4 &&
                    stats.page_misses == 5 && stats.evictions == 2,
                "wrong final full-refill recovery counters");
    }
}


void test_region_cache_coherence_after_fault() {
    using storam::RegionStore;
    constexpr std::size_t page = storam::CachedFileStore::page_size;
    auto store = RegionStore::create_new_cached("in-memory", 2 * page, 2);
    const auto a = store.allocate(16);
    const auto b = store.allocate(2 * page - 16);
    require(a && b && b->offset() == 16, "cache fault fixture did not share a page");
    std::array<std::byte, 1> one{};
    store.read(*a, 0, one);
    const auto later_page = page - static_cast<std::size_t>(b->offset());
    store.read(*b, later_page, one);
    const auto primed = store.cache_stats();
    require(primed.page_misses == 2 && primed.resident_pages == 2, "cache fault fixture did not prime");
    const std::array replacement{std::byte{0x33}, std::byte{0x34}, std::byte{0x35}};
    fail_write_after = 2;
    require_io_error([&] { store.write(*a, 0, replacement); }, 2);
    require(store.cache_stats().resident_pages == 1, "partial region write kept old page resident");
    const auto prior_reads = read_calls;
    store.read(*b, later_page, one);
    require(read_calls == prior_reads, "unaffected neighboring page no longer hit");
    store.read(*b, 0, one);
    require(one.front() == std::byte{} && read_calls == prior_reads + 1,
            "affected shared page did not refill or neighboring bytes changed");
    std::array<std::byte, 3> after{};
    store.read(*a, 0, after);
    require(after == std::array{replacement[0], replacement[1], std::byte{}} &&
                read_calls == prior_reads + 1, "shared re-fill did not reflect the partial write");

    // Invalidate the next page, keep the first resident, then fail the refill
    // after three internal bytes. The region caller sees only two prior bytes.
    store.fill(*b, later_page, 1, std::byte{0x6f});
    std::array cross{std::byte{0x99}, std::byte{0x99}, std::byte{0x99}, std::byte{0x99}};
    fail_read_after = 3;
    require_io_error([&] { store.read(*b, later_page - 2, cross); }, 2);
    require(cross == std::array{std::byte{}, std::byte{}, std::byte{0x99}, std::byte{0x99}} &&
                store.cache_stats().resident_pages == 1, "private partial cache refill leaked to a region read");
    store.read(*b, later_page - 2, cross);
    require(cross == std::array{std::byte{}, std::byte{}, std::byte{0x6f}, std::byte{}},
            "region retry did not preserve completed partial bytes");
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
        test_batch_write_and_read_failure();
        test_batch_size_limits();
        test_copy_partial_failure();
        test_copy_preflight_no_io();
        test_fill_fault_and_validation();
        test_conditional_faults_and_preflight();
        test_region_cache_coherence_after_fault();
        test_failed_refill_from_full_cache();
        std::cout << "PASS: cache coherence/progress, region initialization rollback and validation/progress, batch failure progress and hard limits, copy fault coordinates and preflight, fill validation and partial progress, conditional read/write faults and preflight, cached region partial-write/read coherence and failed full-cache refill recovery\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
