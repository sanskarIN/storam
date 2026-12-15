#include "storam/file_store.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace storam {
namespace {
constexpr std::size_t block_size = 64 * 1024;

void check_capacity(std::uint64_t capacity) {
    if (capacity == 0 || capacity > FileStore::max_capacity) {
        throw std::invalid_argument("Storam capacity must be between 1 byte and 64 MiB");
    }
}

void check_path(const std::filesystem::path& path) {
    const auto& name = path.native();
    if (name.empty() || name.find(std::filesystem::path::value_type{}) != name.npos) {
        throw std::invalid_argument("Storam path is empty or contains a null character");
    }
#ifdef _WIN32
    auto normalized = name;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    // Ordinary Win32 paths and UNC names are supported; device namespaces
    // are deliberately outside the first file-backed API.
    if (normalized.starts_with(LR"(\\.\)") || normalized.starts_with(LR"(\\?\)")) {
        throw std::invalid_argument("Storam does not accept Windows device namespace paths");
    }
#endif
}

void check_range(std::uint64_t capacity, std::uint64_t offset, std::size_t count) {
    if (offset > capacity || count > capacity - offset) {
        throw std::out_of_range("Storam transfer is outside the file capacity");
    }
}

#ifdef _WIN32
using NativeHandle = HANDLE;
const NativeHandle invalid_handle = INVALID_HANDLE_VALUE;

[[noreturn]] void fail(const char* operation) {
    const DWORD error = GetLastError();
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

NativeHandle open_file(const std::filesystem::path& path, bool create, [[maybe_unused]] bool parallel) {
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    0, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | (parallel ? FILE_FLAG_OVERLAPPED : 0), nullptr);
    if (handle == invalid_handle) {
        fail("CreateFileW");
    }
    return handle;
}
void close_file(NativeHandle handle) noexcept { CloseHandle(handle); }

std::uint64_t file_length(NativeHandle handle) {
    if (GetFileType(handle) != FILE_TYPE_DISK) {
        throw std::invalid_argument("Storam requires a regular disk file");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        fail("GetFileInformationByHandle");
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        throw std::invalid_argument("Storam requires a regular disk file");
    }
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(handle, &length)) {
        fail("GetFileSizeEx");
    }
    return static_cast<std::uint64_t>(length.QuadPart);
}
// The synchronous API has at most one request in flight per calling thread.
// An event per thread avoids allocating a kernel handle for every small I/O.
class ThreadIoEvent {
public:
    ThreadIoEvent() : handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
        if (handle == nullptr) {
            fail("CreateEventW");
        }
    }
    ~ThreadIoEvent() { CloseHandle(handle); }
    ThreadIoEvent(const ThreadIoEvent&) = delete;
    ThreadIoEvent& operator=(const ThreadIoEvent&) = delete;

    const HANDLE handle;
};

class Position {
public:
    Position(NativeHandle handle, std::uint64_t offset, bool parallel)
        : offset_(offset), parallel_(parallel) {
        if (!parallel_) {
            LARGE_INTEGER where{};
            where.QuadPart = static_cast<LONGLONG>(offset);
            if (!SetFilePointerEx(handle, where, nullptr, FILE_BEGIN)) {
                fail("SetFilePointerEx");
            }
        }
    }

    std::size_t read(NativeHandle handle, std::span<std::byte> data) {
        return submit(handle, [&](OVERLAPPED* op, DWORD& n) {
            return ReadFile(handle, data.data(), static_cast<DWORD>(data.size()), &n, op);
        }, "ReadFile");
    }
    std::size_t write(NativeHandle handle, std::span<const std::byte> data) {
        return submit(handle, [&](OVERLAPPED* op, DWORD& n) {
            return WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &n, op);
        }, "WriteFile");
    }

private:
    template<class Submit>
    std::size_t submit(NativeHandle handle, Submit start, const char* operation) {
        DWORD count{};
        if (!parallel_) {
            if (!start(nullptr, count)) {
                fail(operation);
            }
            return count;
        }
        OVERLAPPED request{};
        request.Offset = static_cast<DWORD>(offset_);
        request.OffsetHigh = static_cast<DWORD>(offset_ >> 32);
        thread_local ThreadIoEvent event;
        request.hEvent = event.handle;
        if (!start(&request, count)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                fail(operation);
            }
            if (!GetOverlappedResult(handle, &request, &count, TRUE)) {
                fail(operation);
            }
        }
        offset_ += count;
        return count;
    }
    std::uint64_t offset_;
    bool parallel_;
};
void flush(NativeHandle handle) {
    if (!FlushFileBuffers(handle)) {
        fail("FlushFileBuffers");
    }
}
#else
using NativeHandle = int;
constexpr NativeHandle invalid_handle = -1;

[[noreturn]] void fail(const char* operation) {
    const int error = errno;
    throw std::system_error(error, std::generic_category(), operation);
}

NativeHandle open_file(const std::filesystem::path& path, bool create, [[maybe_unused]] bool parallel) {
    const int flags = O_RDWR | O_CLOEXEC | O_NONBLOCK | (create ? O_CREAT | O_EXCL : 0);
    NativeHandle handle;
    do { handle = ::open(path.c_str(), flags, 0600); } while (handle < 0 && errno == EINTR);
    if (handle < 0) {
        fail("open");
    }
    return handle;
}
void close_file(NativeHandle handle) noexcept { ::close(handle); }

std::uint64_t file_length(NativeHandle handle) {
    struct stat info{};
    int result;
    do { result = ::fstat(handle, &info); } while (result < 0 && errno == EINTR);
    if (result < 0) {
        fail("fstat");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        throw std::invalid_argument("Storam requires a regular disk file");
    }
    return static_cast<std::uint64_t>(info.st_size);
}
class Position {
public:
    Position(NativeHandle, std::uint64_t offset, bool) : offset_(offset) {}

    std::size_t read(NativeHandle handle, std::span<std::byte> data) {
        ssize_t n;
        do {
            n = ::pread(handle, data.data(), data.size(), static_cast<off_t>(offset_));
        } while (n < 0 && errno == EINTR);
        return advance(n, "pread");
    }
    std::size_t write(NativeHandle handle, std::span<const std::byte> data) {
        ssize_t n;
        do {
            n = ::pwrite(handle, data.data(), data.size(), static_cast<off_t>(offset_));
        } while (n < 0 && errno == EINTR);
        return advance(n, "pwrite");
    }

private:
    std::size_t advance(ssize_t n, const char* operation) {
        if (n < 0) {
            fail(operation);
        }
        const auto count = static_cast<std::size_t>(n);
        offset_ += count;
        return count;
    }
    std::uint64_t offset_;
};
void flush(NativeHandle handle) {
    int result;
    do { result = ::fsync(handle); } while (result < 0 && errno == EINTR);
    if (result < 0) {
        fail("fsync");
    }
}
#endif

template<class Byte, class Transfer>
void transfer_exact(std::span<Byte> data, Transfer transfer) {
    while (!data.empty()) {
        const auto n = transfer(data.first(std::min(data.size(), block_size)));
        if (n == 0) {
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    "Storam transfer made no progress");
        }
        data = data.subspan(n);
    }
}
} // namespace

struct FileStore::State {
    NativeHandle handle = invalid_handle;
    std::uint64_t capacity = 0;
    bool parallel = false;
    std::mutex serialized_mutex;
    std::shared_mutex parallel_mutex;

    template<class Operation>
    void exclusive(Operation operation) {
        if (parallel) {
            const std::lock_guard guard(parallel_mutex);
            operation();
        } else {
            const std::lock_guard guard(serialized_mutex);
            operation();
        }
    }

    ~State() {
        if (handle != invalid_handle) {
            close_file(handle);
        }
    }
};

FileStore::FileStore(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
FileStore::~FileStore() = default;

FileStore FileStore::create_new(const std::filesystem::path& path, std::uint64_t capacity) {
    return create_new(path, capacity, ReadConcurrency::serialized);
}

FileStore FileStore::create_new(const std::filesystem::path& path, std::uint64_t capacity,
                                ReadConcurrency readers) {
    check_capacity(capacity);
    check_path(path);
    auto state = std::make_unique<State>();
    state->parallel = readers == ReadConcurrency::parallel;
    state->handle = open_file(path, true, state->parallel);
    state->capacity = capacity;
    static constexpr std::array<std::byte, block_size> zeros{};
    Position position(state->handle, 0, state->parallel);
    auto remaining = capacity;
    while (remaining != 0) {
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, zeros.size()));
        transfer_exact(std::span<const std::byte>{zeros}.first(size),
                       [&](auto chunk) { return position.write(state->handle, chunk); });
        remaining -= size;
    }
    return FileStore(std::move(state));
}

FileStore FileStore::open_existing(const std::filesystem::path& path) {
    return open_existing(path, ReadConcurrency::serialized);
}

FileStore FileStore::open_existing(const std::filesystem::path& path, ReadConcurrency readers) {
    return open_existing_impl(path, 0, readers);
}

FileStore FileStore::open_existing(const std::filesystem::path& path,
                                  std::uint64_t expected_capacity) {
    return open_existing(path, expected_capacity, ReadConcurrency::serialized);
}

FileStore FileStore::open_existing(const std::filesystem::path& path,
                                  std::uint64_t expected_capacity, ReadConcurrency readers) {
    check_capacity(expected_capacity);
    return open_existing_impl(path, expected_capacity, readers);
}

FileStore FileStore::open_existing_impl(const std::filesystem::path& path,
                                       std::uint64_t expected_capacity, ReadConcurrency readers) {
    check_path(path);
    auto state = std::make_unique<State>();
    state->parallel = readers == ReadConcurrency::parallel;
    state->handle = open_file(path, false, state->parallel);
    state->capacity = file_length(state->handle);
    check_capacity(state->capacity);
    if (expected_capacity != 0 && state->capacity != expected_capacity) {
        throw std::invalid_argument("Storam file length differs from the expected capacity");
    }
    return FileStore(std::move(state));
}

std::uint64_t FileStore::capacity() const noexcept { return state_->capacity; }

void FileStore::read(std::uint64_t offset, std::span<std::byte> out) {
    check_range(capacity(), offset, out.size());
    if (out.empty()) {
        return;
    }
    const auto perform_read = [&] {
        Position position(state_->handle, offset, state_->parallel);
        transfer_exact(out, [&](auto chunk) { return position.read(state_->handle, chunk); });
    };
    if (state_->parallel) {
        const std::shared_lock guard(state_->parallel_mutex);
        perform_read();
    } else {
        state_->exclusive(perform_read);
    }
}

void FileStore::write(std::uint64_t offset, std::span<const std::byte> data) {
    check_range(capacity(), offset, data.size());
    if (data.empty()) {
        return;
    }
    state_->exclusive([&] {
        Position position(state_->handle, offset, state_->parallel);
        transfer_exact(data, [&](auto chunk) { return position.write(state_->handle, chunk); });
    });
}

void FileStore::sync() {
    state_->exclusive([&] { flush(state_->handle); });
}
} // namespace storam
