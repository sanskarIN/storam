#include "storam/paged_region.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {
namespace fs = std::filesystem;
using storam::PagedRegion;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr std::uint64_t gib = 1024 * mib;
constexpr std::array sidecars{L".wal", L".wal.tmp", L".tx.tmp"};
constexpr std::string_view usage =
    "Usage: storam-paged init NEW_FILE --capacity-gib 16|128 [--cache-mib 1..64]\n"
    "Creates an experimental sparse file-backed workspace; it does not add system RAM.\n";

bool reserved_leaf(std::wstring_view leaf) {
    const auto dot = leaf.find(L'.');
    auto stem = std::wstring(leaf.substr(0, dot));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    std::transform(stem.begin(), stem.end(), stem.begin(), [](wchar_t ch) {
        return ch >= L'a' && ch <= L'z' ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
    });
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL"
        || stem == L"CONIN$" || stem == L"CONOUT$") return true;
    return stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT"))
        && ((stem[3] >= L'1' && stem[3] <= L'9') || stem[3] == L'\u00b9'
            || stem[3] == L'\u00b2' || stem[3] == L'\u00b3');
}

void reject_parent_traversal(const fs::path& argument) {
    // Validate the spelling before absolute(): Windows can fold ".." away.
    for (const auto& part : argument.relative_path())
        if (part == L"..")
            throw std::invalid_argument("parent traversal is not supported");
}

void require_plain_parent(const fs::path& path) {
    // Check from the drive root down so a junction is rejected before a
    // subsequent probe could traverse it. This is an observation, not a lock;
    // caller-owned directories must remain quiescent throughout initialization.
    auto check = [](const fs::path& directory) {
        const auto attrs = GetFileAttributesW(directory.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    "workspace parent inspection failed");
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::invalid_argument("workspace parent must be a plain directory without reparse points");
    };
    auto current = path.root_path();
    check(current);
    for (const auto& part : path.parent_path().relative_path()) {
        if (part == L".") continue;
        current /= part;
        check(current);
    }
}

fs::path workspace_path(std::wstring_view raw) {
    const fs::path argument(raw);
    reject_parent_traversal(argument);
    if (raw.empty() || !argument.has_filename()
        || (argument.has_root_name() && !argument.has_root_directory()))
        throw std::invalid_argument("provide a new file in a local, private directory");
    const auto path = fs::absolute(argument);
    const auto drive = path.root_name().native();
    if (drive.size() != 2 || drive.back() != L':'
        || !((drive.front() >= L'A' && drive.front() <= L'Z')
           || (drive.front() >= L'a' && drive.front() <= L'z')))
        throw std::invalid_argument("network and device paths are not supported");
    const auto drive_type = GetDriveTypeW(path.root_path().c_str());
    if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE)
        throw std::invalid_argument("a local fixed or removable volume is required");
    for (const auto& part : path.relative_path()) {
        const auto& component = part.native();
        if (component == L"." || component == L"..") continue;
        if (component.empty() || component.back() == L'.' || component.back() == L' '
            || component.find_first_of(L":*?\"<>|") != std::wstring::npos
            || reserved_leaf(component))
            throw std::invalid_argument("ambiguous or reserved Windows path component");
    }
    const auto leaf = path.filename().native();
    if (leaf == L"." || leaf == L"..")
        throw std::invalid_argument("a new backing filename is required");
    require_plain_parent(path);
    return path;
}

bool occupied(const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (error && error != std::errc::no_such_file_or_directory)
        throw fs::filesystem_error("could not inspect workspace path", path, error);
    return status.type() != fs::file_type::not_found;
}

void require_clear_sidecars(const fs::path& path) {
    for (const auto name : sidecars) {
        auto sidecar = path;
        sidecar += name;
        if (occupied(sidecar))
            throw std::invalid_argument("existing workspace sidecar; refusing initialization or reopen");
    }
}

std::size_t cache_budget(std::wstring_view token) {
    if (token.empty() || token.size() > 2 || token.front() == L'0')
        throw std::invalid_argument("--cache-mib must be an integer from 1 to 64");
    unsigned amount = 0;
    for (const auto digit : token) {
        if (digit < L'0' || digit > L'9')
            throw std::invalid_argument("--cache-mib must be an integer from 1 to 64");
        amount = amount * 10 + static_cast<unsigned>(digit - L'0');
    }
    if (amount > 64) throw std::invalid_argument("--cache-mib must be an integer from 1 to 64");
    return static_cast<std::size_t>(amount * mib);
}

std::optional<std::uint64_t> backing_allocation(const fs::path& path) {
    DWORD upper{};
    SetLastError(ERROR_SUCCESS);
    const auto lower = GetCompressedFileSizeW(path.c_str(), &upper);
    if (lower == INVALID_FILE_SIZE && GetLastError() != ERROR_SUCCESS)
        return std::nullopt;
    return (static_cast<std::uint64_t>(upper) << 32) | lower;
}

void initialize(const fs::path& path, std::uint64_t capacity, const PagedRegion::Options& options) {
    if (occupied(path))
        throw std::invalid_argument("backing path already exists; refusing to replace it");
    require_clear_sidecars(path);
    // CREATE_NEW inside PagedRegion is the authoritative no-replace primitive,
    // rather than the preceding path observation.
    std::unique_ptr<PagedRegion> region;
    try {
        region = PagedRegion::create_new(path, capacity, options);
    } catch (const std::exception& error) {
        // The library does not erase a file after a later resize/header/flush
        // failure. We cannot distinguish every failure point from this layer.
        throw std::runtime_error(std::string("creation failed; if a backing file was created "
                                             "before the failure, it was retained: ") + error.what());
    }
    region.reset();

    try {
        // The library's open supports recovery. Never consume known staging
        // files here; init is only for a new workspace in a private directory.
        require_clear_sidecars(path);
        region = PagedRegion::open_existing(path, options);
        if (region->capacity() != capacity || region->generation() != 0)
            throw std::runtime_error("reopened workspace metadata differs");
        std::array<std::byte, 1> head{std::byte{1}};
        std::array<std::byte, 1> tail{std::byte{1}};
        region->read_committed(0, head);
        region->read_committed(capacity - 1, tail);
        if (head[0] != std::byte{} || tail[0] != std::byte{})
            throw std::runtime_error("fresh workspace endpoints do not read as zero");
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("workspace created, but reopen verification failed; "
                                              "the backing file was retained: ") + error.what());
    }

    const auto generation = region->generation();
    const auto budget = region->resident_budget();
    region.reset(); // Release the exclusive handle before querying allocation.
    const auto allocated = backing_allocation(path);
    std::cout << "{\"schema\":\"storam-paged-init-v1\",\"logical_bytes\":" << capacity
              << ",\"committed_generation\":" << generation
              << ",\"page_cache_budget_bytes\":" << budget
              << ",\"backing_allocated_bytes\":";
    if (allocated) std::cout << *allocated;
    else std::cout << "null";
    std::cout << ",\"reopen_verified\":true,\"windows_ram_added\":false}\n";
}
} // namespace

int wmain(int argc, wchar_t** argv) try {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        std::cout << usage;
        return 0;
    }
    if ((argc != 5 && argc != 7) || std::wstring_view(argv[1]) != L"init"
        || std::wstring_view(argv[3]) != L"--capacity-gib"
        || (argc == 7 && std::wstring_view(argv[5]) != L"--cache-mib")) {
        std::cerr << usage;
        return 2;
    }
    const std::wstring_view cap(argv[4]);
    if (cap != L"16" && cap != L"128")
        throw std::invalid_argument("--capacity-gib must be 16 or 128");
    PagedRegion::Options options;
    if (argc == 7) options.resident_budget = cache_budget(argv[6]);
    initialize(workspace_path(argv[2]), (cap == L"16" ? 16 : 128) * gib, options);
    return 0;
} catch (const std::exception& error) {
    std::cerr << "storam-paged: " << error.what() << '\n';
    return 1;
}
