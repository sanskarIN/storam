#include "storam/paged_region.hpp"

#include <filesystem>
#include <iostream>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) { std::cerr << "expected one new private fixture path\n"; return 2; }
    try {
        // Fit below the CLI input ceiling so the hardlink test exercises
        // Windows exclusive ownership, not the oversize-input rejection.
        const auto region=storam::PagedRegion::create_new(std::filesystem::path(argv[1]),32768);
        if (region->capacity()!=32768 || region->generation()!=0) return 1;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "could not create tiny workspace fixture: " << error.what() << '\n';
        return 1;
    }
}
