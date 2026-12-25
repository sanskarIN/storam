#include "metadata.hpp"

#include <iostream>
#include <sstream>
#include <stdexcept>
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
        quantization_metadata();
        std::cout << "PASS: GGUF v3 metadata-only guards and exact prefix boundaries\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
