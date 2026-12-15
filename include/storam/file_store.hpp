#ifndef STORAM_FILE_STORE_HPP
#define STORAM_FILE_STORE_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace storam {

enum class ReadConcurrency { serialized, parallel };

// Fixed-capacity, file-backed bytes. Select parallel reads explicitly when
// several threads share one instance; small single-reader I/O may be slower.
// Writes and sync remain exclusive with respect to other operations.
// Callers must keep the file private from other writers and protect object lifetime.
class FileStore final {
public:
    static constexpr std::uint64_t max_capacity = 64ULL * 1024 * 1024;

    // Throws if the path already exists. Does not remove a file on I/O failure.
    static FileStore create_new(const std::filesystem::path& path, std::uint64_t capacity);
    static FileStore create_new(const std::filesystem::path& path, std::uint64_t capacity,
                                ReadConcurrency readers);
    // Opens a regular file with an existing length in [1, max_capacity].
    static FileStore open_existing(const std::filesystem::path& path);
    static FileStore open_existing(const std::filesystem::path& path, ReadConcurrency readers);
    // Rejects a file whose length differs from a validated expected capacity.
    static FileStore open_existing(const std::filesystem::path& path,
                                   std::uint64_t expected_capacity);
    static FileStore open_existing(const std::filesystem::path& path,
                                   std::uint64_t expected_capacity, ReadConcurrency readers);
    ~FileStore();

    FileStore(const FileStore&) = delete;
    FileStore& operator=(const FileStore&) = delete;
    FileStore(FileStore&&) = delete;
    FileStore& operator=(FileStore&&) = delete;

    [[nodiscard]] std::uint64_t capacity() const noexcept;
    // An out-of-range call does not perform I/O. I/O errors can leave a partial transfer.
    void read(std::uint64_t offset, std::span<std::byte> out);
    void write(std::uint64_t offset, std::span<const std::byte> data);
    // Requests the OS to flush file data; not a transaction or a directory flush.
    void sync();

private:
    struct State;
    static FileStore open_existing_impl(const std::filesystem::path& path,
                                        std::uint64_t expected_capacity, ReadConcurrency readers);
    explicit FileStore(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};

} // namespace storam
#endif
