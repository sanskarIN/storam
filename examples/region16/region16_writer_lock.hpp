#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <stdexcept>

namespace storam::prototype {

class WriterLock {
public:
    explicit WriterLock(const std::filesystem::path& manifest) {
        auto path = manifest;
        path += L".writer";
        // Retain CREATE_NEW for interoperability with earlier executables.
        // The kernel releases the sentinel even if the process is terminated.
        // Existing legacy sentinels are never adopted or removed.
        handle_ = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            throw std::runtime_error("writer lock exists or cannot be acquired");
    }
    ~WriterLock() { CloseHandle(handle_); }
    WriterLock(const WriterLock&) = delete;
    WriterLock& operator=(const WriterLock&) = delete;

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

} // namespace storam::prototype
