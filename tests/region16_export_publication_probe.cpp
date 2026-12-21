#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <iostream>
#include <string_view>

namespace {
bool probe_race = false;
unsigned injections = 0;
std::uint64_t stage_bytes = 0;

BOOL WINAPI move_for_export_test(LPCWSTR stage, LPCWSTR destination, DWORD flags) {
    if (probe_race) {
        ++injections;
        WIN32_FILE_ATTRIBUTE_DATA storage{};
        if (GetFileAttributesExW(stage, GetFileExInfoStandard, &storage) == 0) {
            SetLastError(ERROR_READ_FAULT);
            return FALSE;
        }
        stage_bytes = (static_cast<std::uint64_t>(storage.nFileSizeHigh) << 32) |
                      static_cast<std::uint64_t>(storage.nFileSizeLow);
        // Create a real competing final file only after the staging handle
        // has been flushed/closed and immediately before the real OS rename.
        const auto competing = CreateFileW(destination, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (competing == INVALID_HANDLE_VALUE) return FALSE;
        constexpr std::string_view sentinel{"competing final file\n"};
        DWORD count{};
        const auto bytes = static_cast<DWORD>(sentinel.size());
        const auto wrote = WriteFile(competing, sentinel.data(), bytes, &count, nullptr);
        const auto flushed = FlushFileBuffers(competing);
        const auto closed = CloseHandle(competing);
        if (!wrote || count != bytes || !flushed || !closed) {
            SetLastError(ERROR_WRITE_FAULT);
            return FALSE;
        }
    }
    return MoveFileExW(stage, destination, flags);
}
} // namespace

// Only this separate, opt-in executable intercepts publication.
#define MoveFileExW move_for_export_test
#define wmain storam_region16_main_for_export_test
#include "../examples/region16/region16-cli.cpp"
#undef wmain
#undef MoveFileExW

int wmain(int argc, wchar_t** argv) {
    const bool export_range_test = argc == 7 && std::wcscmp(argv[1], L"export-range") == 0;
    probe_race = export_range_test && fs::path(argv[6]).filename() == L"race.bin";
    const auto result = storam_region16_main_for_export_test(argc, argv);
    if (!export_range_test) return result;
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) == 0) {
        std::cerr << "Export test: could not read native process memory counters\n";
        return 2;
    }
    std::cerr << "Export test: injections=" << injections
              << " stage_bytes=" << stage_bytes
              << " peak_working_set=" << counters.PeakWorkingSetSize
              << " peak_paged_usage=" << counters.PeakPagefileUsage << '\n';
    return result;
}
