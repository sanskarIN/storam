#include "metadata.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: storam-gguf-inspect FILE\n";
        return 2;
    }
    try {
        auto path = std::filesystem::path(argv[1]);
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path))) {
            throw std::runtime_error("Expected a regular file, not a link or device");
        }
        std::filebuf file;
        file.pubsetbuf(nullptr, 0);
        if (!file.open(path, std::ios::in | std::ios::binary)) {
            throw std::runtime_error("Could not open the GGUF file read-only");
        }
        std::istream input(&file);
        auto m = storam::gguf::inspect(input);
        std::cout << "inspect=gguf-v3-metadata-only\n"
                  << "metadata_entries=" << m.metadata_count << '\n'
                  << "metadata_prefix_bytes=" << m.prefix_bytes << '\n'
                  << "announced_tensors=" << m.announced_tensor_count << '\n';
        if (!m.architecture.empty()) { std::cout << "architecture=" << m.architecture << '\n'; }
        if (m.context_length) { std::cout << "reported_context_length=" << *m.context_length << '\n'; }
        if (m.embedding_length) { std::cout << "reported_embedding_length=" << *m.embedding_length << '\n'; }
        if (m.block_count) { std::cout << "reported_block_count=" << *m.block_count << '\n'; }
        if (m.file_type) { std::cout << "reported_file_type=" << *m.file_type << '\n'; }
        if (m.quantization_version) { std::cout << "reported_quantization_version=" << *m.quantization_version << '\n'; }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "GGUF inspection refused: " << e.what() << '\n';
        return 1;
    }
}
