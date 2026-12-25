#include "metadata.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
void print_directory(const storam::gguf::TensorDirectory& directory) {
    std::cout << "inspect=gguf-v3-tensor-directory-only\n"
              << "metadata_prefix_bytes=" << directory.metadata.prefix_bytes << '\n'
              << "tensor_descriptor_bytes=" << directory.descriptor_bytes << '\n'
              << "tensor_alignment=" << directory.alignment << '\n'
              << "tensor_descriptors=" << directory.tensors.size() << '\n';
    for (std::size_t i = 0; i < directory.tensors.size(); ++i) {
        const auto& tensor = directory.tensors[i];
        std::cout << "tensor[" << i << "].name=" << tensor.name << '\n'
                  << "tensor[" << i << "].dimensions=";
        for (std::size_t j = 0; j < tensor.rank; ++j) {
            if (j != 0) { std::cout << ','; }
            std::cout << tensor.dimensions[j];
        }
        std::cout << '\n'
                  << "tensor[" << i << "].type_code=" << tensor.type_code << '\n'
                  << "tensor[" << i << "].relative_offset=" << tensor.relative_offset << '\n';
    }
}
void print_directory_tsv(const storam::gguf::TensorDirectory& directory) {
    std::cout << "index\tname\trank\tdim1\tdim2\tdim3\tdim4\ttype_code\trelative_offset\n";
    for (std::size_t i = 0; i < directory.tensors.size(); ++i) {
        const auto& tensor = directory.tensors[i];
        // The directory parser only accepts visible ASCII in names:
        // no delimiter, newline, or carriage return can enter this column.
        std::cout << i << '\t' << tensor.name << '\t' << tensor.rank;
        for (std::size_t j = 0; j < storam::gguf::max_tensor_dimensions; ++j) {
            std::cout << '\t';
            if (j < tensor.rank) { std::cout << tensor.dimensions[j]; }
        }
        std::cout << '\t' << tensor.type_code << '\t' << tensor.relative_offset << '\n';
    }
}

void print_summary(const storam::gguf::TensorDirectory& directory) {
    const auto summary = storam::gguf::summarize_tensor_directory(directory);
    std::cout << "inspect=gguf-v3-tensor-summary-only\n"
              << "tensor_descriptors=" << directory.tensors.size() << '\n'
              << "largest_relative_offset=" << summary.largest_relative_offset << '\n'
              << "extra_descriptors_at_shared_offsets="
              << summary.extra_descriptors_at_shared_offsets << '\n'
              << "descriptor_product_overflows=" << summary.descriptor_product_overflows << '\n'
              << "logical_elements=";
    if (summary.logical_elements) { std::cout << *summary.logical_elements; }
    else { std::cout << "overflow"; }
    std::cout << '\n';
    for (std::size_t i = 0; i < summary.rank_counts.size(); ++i) {
        std::cout << "rank[" << i + 1 << "].descriptors=" << summary.rank_counts[i] << '\n';
    }
    for (const auto& tally : summary.type_counts) {
        std::cout << "type[" << tally.code << "].descriptors=" << tally.descriptors << '\n';
    }
}
} // namespace

int main(int argc, char** argv) {
    const bool directory_mode =
        argc == 3 && std::string_view(argv[1]) == "--tensor-directory";
    const bool summary_mode =
        argc == 3 && std::string_view(argv[1]) == "--tensor-summary";
    const bool tsv_mode =
        argc == 3 && std::string_view(argv[1]) == "--tensor-directory-tsv";
    if (argc != 2 && !directory_mode && !summary_mode && !tsv_mode) {
        std::cerr << "Usage: storam-gguf-inspect [--tensor-directory|--tensor-directory-tsv|--tensor-summary] FILE\n";
        return 2;
    }
    try {
        auto path = std::filesystem::path(argv[(directory_mode || summary_mode || tsv_mode) ? 2 : 1]);
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path))) {
            throw std::runtime_error("Expected a regular file, not a link or device");
        }
        std::filebuf file;
        file.pubsetbuf(nullptr, 0);
        if (!file.open(path, std::ios::in | std::ios::binary)) {
            throw std::runtime_error("Could not open the GGUF file read-only");
        }
        std::istream input(&file);
        if (tsv_mode) {
            print_directory_tsv(storam::gguf::inspect_tensor_directory(input));
            std::cout.flush();
            if (!std::cout) {
                throw std::runtime_error("Could not write the TSV report");
            }
            return 0;
        }
        if (summary_mode) {
            print_summary(storam::gguf::inspect_tensor_directory(input));
            return 0;
        }
        if (directory_mode) {
            print_directory(storam::gguf::inspect_tensor_directory(input));
            return 0;
        }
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
