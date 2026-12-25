#include "metadata.hpp"

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string_view>

namespace {
using storam::gguf::inspect;

void le(std::string& b, std::uint64_t n, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        b.push_back(static_cast<char>((n >> (8 * i)) & 255));
    }
}

std::string header(std::uint64_t count, std::uint64_t tensors = 3) {
    std::string b = "GGUF";
    le(b, 3, 4);
    le(b, tensors, 8);
    le(b, count, 8);
    return b;
}

void text(std::string& b, std::string_view t) {
    le(b, t.size(), 8);
    b.append(t);
}

void key(std::string& b, std::string_view name, unsigned type) {
    text(b, name);
    le(b, type, 4);
}

void architecture(std::string& b, std::string_view name = "fictional") {
    key(b, "general.architecture", 8);
    text(b, name);
}

void uint32_value(std::string& b, std::string_view name, std::uint32_t value) {
    key(b, name, 4);
    le(b, value, 4);
}

void require(bool yes, std::string_view message) {
    if (!yes) { throw std::runtime_error(std::string(message)); }
}

void refused(const std::string& b, std::string_view reason) {
    std::istringstream in(b);
    try {
        inspect(in);
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(reason) != std::string_view::npos) { return; }
        throw;
    }
    throw std::runtime_error("invalid metadata unexpectedly accepted");
}

void supported() {
    auto b = header(6);
    uint32_value(b, "fictional.context_length", 8192);
    uint32_value(b, "unrelated.embedding_length", 200);
    architecture(b);
    uint32_value(b, "fictional.embedding_length", 1024);
    uint32_value(b, "fictional.block_count", 16);
    key(b, "tokenizer.tokens", 9);
    le(b, 8, 4);
    le(b, 2, 8);
    text(b, "");
    text(b, "unpublished-mock-token");
    const auto consumed = b.size();
    b += "TENSOR-DIRECTORY-MARKER";
    std::istringstream in(b);
    auto m = inspect(in);
    require(m.architecture == "fictional" && m.metadata_count == 6
            && m.announced_tensor_count == 3 && m.context_length == 8192
            && m.embedding_length == 1024 && m.block_count == 16,
            "wrong selected metadata or order dependency");
    require(m.prefix_bytes == consumed && in.peek() == 'T', "parser entered the tensor directory");

    std::istringstream minimal(header(0, 0));
    auto empty = inspect(minimal);
    require(empty.prefix_bytes == 24 && empty.architecture.empty()
            && !empty.embedding_length && !empty.block_count && !empty.context_length,
            "missing metadata is not zero or a fabricated value");

    auto partial = header(2);
    architecture(partial);
    uint32_value(partial, "other.context_length", 0);
    std::istringstream partial_input(partial);
    require(!inspect(partial_input).context_length, "unrelated architecture leaked into report");
}

void quantization_metadata() {
    auto b = header(2);
    uint32_value(b, "general.file_type", 0);
    uint32_value(b, "general.quantization_version", 4294967295U);
    const auto prefix = b.size();
    std::istringstream in(b + "T");
    const auto metadata = inspect(in);
    require(metadata.file_type == 0 && metadata.quantization_version == 4294967295U,
            "raw reported uint32 metadata was not preserved");
    require(metadata.prefix_bytes == prefix && in.peek() == 'T', "read beyond quantization fields");

    std::istringstream empty(header(0));
    const auto absent = inspect(empty);
    require(!absent.file_type && !absent.quantization_version, "absent metadata was fabricated");

    for (const auto field : {"general.file_type", "general.quantization_version"}) {
        b = header(1);
        key(b, field, 10);
        le(b, 0, 8);
        refused(b, field);
        b = header(1);
        key(b, field, 4);
        le(b, 0, 3);
        refused(b, "Truncated");
        b = header(2);
        uint32_value(b, field, 0);
        uint32_value(b, field, 1);
        refused(b, "repeated");
    }
}

void descriptor(std::string& b, std::string_view name,
                std::initializer_list<std::uint64_t> dimensions,
                std::uint32_t type, std::uint64_t offset) {
    text(b, name);
    le(b, dimensions.size(), 4);
    for (auto n : dimensions) { le(b, n, 8); }
    le(b, type, 4);
    le(b, offset, 8);
}

void directory_refused(const std::string& b, std::string_view expected) {
    std::istringstream input(b);
    try {
        storam::gguf::inspect_tensor_directory(input);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find(expected) != std::string_view::npos) { return; }
        throw;
    }
    throw std::runtime_error("malformed directory unexpectedly accepted");
}

void directory_contract() {
    auto file = header(1, 2);
    uint32_value(file, "general.alignment", 64);
    const auto prefix = file.size();
    descriptor(file, "token_embd.weight", {4096, 32}, 4294967295U, 0);
    descriptor(file, "blk.0.weight", {8, 4, 2, 1}, 9, 448);
    const auto end = file.size();
    file += "padding and weights are not parsed";
    std::istringstream legacy(file);
    require(inspect(legacy).prefix_bytes == prefix && legacy.tellg() == static_cast<std::streamoff>(prefix),
            "metadata-only mode consumed descriptors");
    std::istringstream stream(file);
    const auto directory = storam::gguf::inspect_tensor_directory(stream);
    require(directory.metadata.prefix_bytes == prefix && directory.alignment == 64
                && directory.descriptor_bytes == end-prefix && directory.tensors.size() == 2,
            "directory boundary or alignment was misreported");
    require(stream.tellg() == static_cast<std::streamoff>(end) && stream.peek() == 'p',
            "directory mode consumed padding or weights");
    const auto& first = directory.tensors[0];
    const auto& second = directory.tensors[1];
    require(first.name == "token_embd.weight" && first.rank == 2 &&
                first.dimensions == std::array<std::uint64_t, 4>{4096, 32, 0, 0}
                && first.type_code == 4294967295U && first.relative_offset == 0,
            "first descriptor did not preserve raw fields");
    require(second.rank == 4 && second.dimensions[3] == 1 && second.relative_offset == 448,
            "four-dimensional descriptor or offset incorrect");

    std::istringstream empty(header(0, 0));
    const auto no_tensors = storam::gguf::inspect_tensor_directory(empty);
    require(no_tensors.tensors.empty() && no_tensors.alignment == 32 && no_tensors.descriptor_bytes == 0,
            "empty directory or default alignment incorrect");

    auto custom_alignment = header(1, 1);
    uint32_value(custom_alignment, "general.alignment", 24);
    descriptor(custom_alignment, "t", {1}, 0, 72);
    std::istringstream custom(custom_alignment);
    require(storam::gguf::inspect_tensor_directory(custom).alignment == 24,
            "spec-compatible non-power-of-two alignment was refused");

    // Truncate at every byte from the start of the directory to the
    // final offset, including short reads within each numeric field.
    for (auto n = prefix; n < end; ++n) {
        directory_refused(file.substr(0, n), "Truncated");
    }
}

void exact_directory_budget() {
    using namespace storam::gguf;
    auto b = header(0, max_directory_tensors);
    for (std::uint64_t i = 0; i < max_directory_tensors; ++i) {
        auto suffix = std::to_string(i);
        descriptor(b, std::string(32-suffix.size(), 'x') + suffix, {1}, 0, 0);
    }
    require(b.size() - header(0).size() == max_directory_bytes,
            "fixture did not construct the exact budget");
    std::istringstream in(b + "@");
    const auto info = inspect_tensor_directory(in);
    require(info.tensors.size() == max_directory_tensors &&
            info.descriptor_bytes == max_directory_bytes && in.peek() == '@',
            "directory exactly at both limits was mishandled");

    auto exact_name_bound = header(0, 1);
    descriptor(exact_name_bound, std::string(64, 'z'), {1}, 0, 0);
    std::istringstream exact_name(exact_name_bound);
    require(inspect_tensor_directory(exact_name).tensors[0].name.size() == 64,
            "tensor name exactly 64 bytes was mishandled");
}

void directory_summary() {
    using namespace storam::gguf;
    auto b = header(0, 3);
    descriptor(b, "a", {3, 9}, 11, 64);
    descriptor(b, "b", {12}, 5, 96);
    descriptor(b, "c", {3, 2, 7}, 11, 64);
    std::istringstream in(b);
    auto info = inspect_tensor_directory(in);
    const auto s = summarize_tensor_directory(info);
    require(s.logical_elements == 81 && s.descriptor_product_overflows == 0,
            "incorrect checked logical total");
    require(s.rank_counts == std::array<std::uint64_t, 4>{1, 1, 1, 0} &&
            s.type_counts.size() == 2 && s.type_counts[0].code == 5 &&
            s.type_counts[0].descriptors == 1 && s.type_counts[1].code == 11 &&
            s.type_counts[1].descriptors == 2, "rank or sorted raw type counts incorrect");
    require(s.largest_relative_offset == 96 && s.extra_descriptors_at_shared_offsets == 1,
            "relative offset diagnostics incorrect");

    const auto max_count = std::numeric_limits<std::uint64_t>::max();
    info.tensors.resize(1);
    info.tensors[0].dimensions = {max_count, 1, 0, 0};
    require(summarize_tensor_directory(info).logical_elements == max_count,
            "exact maximum logical total rejected");
    info.tensors.push_back(info.tensors.front());
    auto sum_over = summarize_tensor_directory(info);
    require(!sum_over.logical_elements && sum_over.descriptor_product_overflows == 0,
            "sum overflow misclassified");
    info.tensors[0].dimensions[1] = 2;
    auto prod_over = summarize_tensor_directory(info);
    require(!prod_over.logical_elements && prod_over.descriptor_product_overflows == 1,
            "product overflow misclassified");
    require(summarize_tensor_directory({}).logical_elements == 0,
            "empty logical total not zero");
}

// A transport with no seek and no get area. Every consumed byte must be
// explicitly requested and is counted; it can inject a short bulk read.
class CountingStream final : public std::streambuf {
public:
    explicit CountingStream(std::string_view data, std::size_t readable)
        : data_(data), readable_(std::min(data.size(), readable)) {}

    std::size_t consumed() const { return consumed_; }
    unsigned seek_requests() const { return seek_requests_; }

protected:
    std::streamsize xsgetn(char* dst, std::streamsize count) override {
        if (count <= 0) { return 0; }
        const auto n = std::min(static_cast<std::size_t>(count), readable_ - consumed_);
        std::copy_n(data_.data() + consumed_, n, dst);
        consumed_ += n;
        return static_cast<std::streamsize>(n);
    }
    int_type underflow() override {
        if (consumed_ == readable_) { return traits_type::eof(); }
        return traits_type::to_int_type(data_[consumed_]);
    }
    int_type uflow() override {
        const auto value = underflow();
        if (!traits_type::eq_int_type(value, traits_type::eof())) { ++consumed_; }
        return value;
    }
    pos_type seekoff(off_type, std::ios_base::seekdir, std::ios_base::openmode) override {
        ++seek_requests_;
        return pos_type(off_type(-1));
    }
    pos_type seekpos(pos_type, std::ios_base::openmode) override {
        ++seek_requests_;
        return pos_type(off_type(-1));
    }

private:
    std::string_view data_;
    std::size_t readable_{};
    std::size_t consumed_{};
    unsigned seek_requests_{};
};

void nonseekable_directory_transport() {
    using namespace storam::gguf;
    auto b = header(1, 1);
    key(b, "descriptive.text", 8);
    text(b, std::string(8201, 'A')); // at least three skip iterations
    const auto prefix = b.size();
    descriptor(b, "weights", {9, 11}, 0, 32);
    const auto end = b.size();
    b += "$payload region marker";

    CountingStream metadata_buffer(b, b.size());
    std::istream metadata_input(&metadata_buffer);
    require(inspect(metadata_input).prefix_bytes == prefix && metadata_buffer.consumed() == prefix &&
            metadata_buffer.seek_requests() == 0,
            "metadata stream did not stop at exact descriptor boundary");

    CountingStream directory_buffer(b, b.size());
    std::istream directory_input(&directory_buffer);
    const auto directory = inspect_tensor_directory(directory_input);
    require(directory.descriptor_bytes == end-prefix && directory_buffer.consumed() == end &&
                directory_buffer.seek_requests() == 0 && directory_input.peek() == '$',
            "directory sought or consumed payload on a forward-only transport");

    for (const auto cutoff : {prefix-1, prefix+1, end-1}) {
        CountingStream short_buffer(b, cutoff);
        std::istream short_input(&short_buffer);
        bool refused = false;
        try {
            inspect_tensor_directory(short_input);
        } catch (const std::runtime_error& error) {
            refused = std::string_view(error.what()).find("Truncated") != std::string_view::npos;
        }
        require(refused && short_buffer.consumed() == cutoff && short_buffer.seek_requests() == 0,
                "did not fail closed on injected short read");
    }
}
void directory_rejections() {
    using namespace storam::gguf;
    directory_refused(header(0, max_directory_tensors + 1), "tensor count");

    for (auto bad : {0U, 18U}) {
        auto b = header(1, 0);
        uint32_value(b, "general.alignment", bad);
        directory_refused(b, "multiple of 8");
        std::istringstream legacy(b);
        require(inspect(legacy).metadata_count == 1,
                "historical metadata-only acceptance changed");
    }
    auto b = header(1, 0);
    key(b, "general.alignment", 8);
    text(b, "64");
    directory_refused(b, "must be uint32");
    b = header(0, 1);
    descriptor(b, "t", {1}, 0, 31);
    directory_refused(b, "not aligned");
    b = header(0, 1);
    descriptor(b, "t", {1, 0}, 0, 0);
    directory_refused(b, "positive");
    b = header(0, 1);
    descriptor(b, "t", {}, 0, 0);
    directory_refused(b, "rank");
    b = header(0, 1);
    descriptor(b, "t", {1, 1, 1, 1, 1}, 0, 0);
    directory_refused(b, "rank");
    b = header(0, 1);
    descriptor(b, "t\nunsafe", {1}, 0, 0);
    directory_refused(b, "tensor name");
    b = header(0, 1);
    descriptor(b, std::string(65, 'x'), {1}, 0, 0);
    directory_refused(b, "text length");
    b = header(0, 2);
    descriptor(b, "duplicate", {1}, 0, 0);
    descriptor(b, "duplicate", {2}, 0, 128);
    directory_refused(b, "Repeated");

    b = header(0, max_directory_tensors);
    for (std::uint64_t i = 0; i < max_directory_tensors; ++i) {
        descriptor(b, std::string(55, 'x') + std::to_string(i), {1, 2, 3, 4}, 0, 0);
    }
    directory_refused(b, "inspection budget");
}
void malformed() {
    auto b = header(0);
    b[4] = 2;
    refused(b, "v3 little-endian");
    b = header(0);
    b[4] = 0; b[7] = 3;
    refused(b, "v3 little-endian");
    b = header(0);
    b[0] = 'H';
    refused(b, "v3 little-endian");
    refused(header(4097), "header count");
    refused(header(0, 1000001), "header count");
    refused(header(0).substr(0, 20), "Truncated");

    b = header(2);
    architecture(b);
    architecture(b);
    refused(b, "repeated");
    b = header(1);
    architecture(b, "fictional\n");
    refused(b, "architecture identifier");
    b = header(1);
    key(b, "general.architecture", 4);
    refused(b, "architecture type");
    b = header(1);
    key(b, "bad.key", 13);
    refused(b, "Unsupported GGUF metadata type");
    b = header(1);
    key(b, "invalid.boolean", 7);
    le(b, 2, 1);
    refused(b, "Invalid GGUF boolean");

    for (const auto n : {0U, storam::gguf::max_dimension + 1}) {
        b = header(2);
        uint32_value(b, "fictional.embedding_length", n);
        architecture(b);
        refused(b, "dimension");
    }
    b = header(2);
    architecture(b);
    key(b, "fictional.context_length", 10);
    le(b, 16, 8);
    refused(b, "dimension");

    b = header(1);
    key(b, "bounded.array", 9);
    le(b, 0, 4); le(b, 1000001, 8);
    refused(b, "oversized");
    b = header(1);
    key(b, "nested.array", 9);
    le(b, 9, 4); le(b, 0, 8);
    refused(b, "Nested");
    b = header(1);
    key(b, "short.array", 9);
    le(b, 8, 4); le(b, 2, 8); text(b, "only one");
    refused(b, "Truncated");
    b = header(1);
    key(b, "wide.text", 8);
    le(b, storam::gguf::max_prefix_bytes, 8);
    refused(b, "prefix exceeds");
    b = header(1);
    le(b, 65536, 8);
    refused(b, "text length");
}
}

int main() {
    try {
        supported();
        malformed();
        directory_contract();
        directory_rejections();
        exact_directory_budget();
        directory_summary();
        nonseekable_directory_transport();
        quantization_metadata();
        std::cout << "PASS: GGUF v3 metadata and descriptor guards, exact prefix and directory boundaries\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
