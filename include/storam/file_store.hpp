#ifndef STORAM_FILE_STORE_HPP
#define STORAM_FILE_STORE_HPP

#include "storam/transfer_error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace storam {

// Fixed-capacity, file-backed bytes. Operations on one instance are serialized.
// Callers must keep the file private from other writers and protect object lifetime.
class FileStore final {
public:
    static constexpr std::uint64_t max_capacity = 64ULL * 1024 * 1024;

    // Throws if the path already exists. Does not remove a file on I/O failure.
    static FileStore create_new(const std::filesystem::path& path, std::uint64_t capacity);
    // Opens a regular file with an existing length in [1, max_capacity].
    static FileStore open_existing(const std::filesystem::path& path);
    // Rejects a file whose length differs from a validated expected capacity.
    static FileStore open_existing(const std::filesystem::path& path,
                                   std::uint64_t expected_capacity);
    ~FileStore();

    FileStore(const FileStore&) = delete;
    FileStore& operator=(const FileStore&) = delete;
    FileStore(FileStore&&) = delete;
    FileStore& operator=(FileStore&&) = delete;

    [[nodiscard]] std::uint64_t capacity() const noexcept;
    // An out-of-range call does not perform I/O. An I/O error throws TransferError
    // with the prefix confirmed by successful native calls; other bytes may
    // also have been affected, and progress does not imply durability.
    void read(std::uint64_t offset, std::span<std::byte> out);
    void write(std::uint64_t offset, std::span<const std::byte> data);
    // Requests the OS to flush file data; not a transaction or a directory flush.
    void sync();

private:
    struct State;
    static FileStore open_existing_impl(const std::filesystem::path& path,
                                        std::uint64_t expected_capacity);
    explicit FileStore(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};

} // namespace storam
#endif
