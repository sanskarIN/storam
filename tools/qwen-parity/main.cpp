// SPDX-License-Identifier: Apache-2.0
// Exact four-input Qwen logit qualification; does not run or load a model.
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
static_assert(sizeof(float) == sizeof(std::uint32_t) &&
              std::numeric_limits<float>::is_iec559 &&
              std::numeric_limits<float>::radix == 2 &&
              std::numeric_limits<float>::digits == 24 &&
              std::numeric_limits<float>::max_exponent == 128,
              "exact Storam logit control requires IEEE-754 binary32 float");
constexpr std::size_t vocab = 151936;
constexpr std::size_t lanes = 6;
constexpr std::size_t top_count = 10;
constexpr std::array<std::string_view, lanes> labels{
    "staged_batch","staged_split","direct_batch","direct_split","stock_batch","stock_split"
};

float read_logit(std::istream& input, std::string_view name, std::size_t token) {
    // Largest emitted float fits well within this bound. getline with a
    // caller-owned buffer rejects oversized lines without allocating them.
    std::array<char, 65> line{};
    if (!input.getline(line.data(), static_cast<std::streamsize>(line.size())) || input.eof())
        throw std::runtime_error(std::string(name) + " missing, oversized or unterminated row " + std::to_string(token));
    std::size_t size = static_cast<std::size_t>(input.gcount()) - 1; // exclude newline
    if (size && line[size - 1] == '\r') --size;
    float value{};
    const auto [end, error] = std::from_chars(line.data(), line.data() + size, value, std::chars_format::general);
    if (size == 0 || error != std::errc{} || end != line.data() + size || !std::isfinite(value))
        throw std::runtime_error(std::string(name) + " invalid finite float at row " + std::to_string(token));
    return value;
}

struct Ranked {
    float value{};
    std::uint32_t token{};
};
struct Top {
    std::array<Ranked, top_count> rows{};
    std::size_t size{};
    void insert(float value, std::uint32_t token) {
        const auto before = [](Ranked a, Ranked b) {
            return a.value > b.value || (a.value == b.value && a.token < b.token);
        };
        const Ranked current{value, token};
        const auto end = rows.begin() + static_cast<std::ptrdiff_t>(size);
        const auto it = std::lower_bound(rows.begin(), end, current, before);
        if (it == rows.end()) return;
        const auto index = static_cast<std::size_t>(it - rows.begin());
        if (size < rows.size()) ++size;
        for (auto i = size - 1; i > index; --i) rows[i] = rows[i-1];
        rows[index] = current;
    }
};

struct ErrorStats {
    std::size_t different_bits{}, outside_split_tolerance{}, max_token{};
    double max_abs{}, sum_abs{}, sum_square{};
    void add(float left, float right, std::size_t token) {
        const auto l = static_cast<double>(left);
        const auto r = static_cast<double>(right);
        const auto delta = std::abs(l - r);
        if (std::bit_cast<std::uint32_t>(left) != std::bit_cast<std::uint32_t>(right)) ++different_bits;
        if (delta > 1e-5 + 2e-6 * std::max(std::abs(l), std::abs(r))) ++outside_split_tolerance;
        if (delta > max_abs) { max_abs = delta; max_token = token; }
        sum_abs += delta;
        sum_square += delta * delta;
    }
};

enum class Gate { exact, native_split, observe };
struct Pair {std::size_t left, right; Gate gate;};
constexpr std::array pairs{
    Pair{0,2,Gate::exact}, Pair{1,3,Gate::exact},
    Pair{0,1,Gate::native_split}, Pair{2,3,Gate::native_split},
    Pair{4,5,Gate::observe}, Pair{0,4,Gate::observe}, Pair{1,5,Gate::observe},
    Pair{2,4,Gate::observe}, Pair{3,5,Gate::observe},
};

struct Summary {
    std::array<ErrorStats, pairs.size()> metrics{};
    std::array<Top, lanes> tops{};
    bool native_pass() const {
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            if (pairs[i].gate == Gate::exact && metrics[i].different_bits) return false;
            if (pairs[i].gate == Gate::native_split && metrics[i].outside_split_tolerance) return false;
        }
        return true;
    }
};

Summary compare(const std::array<std::istream*, lanes>& inputs, std::size_t rows) {
    if (rows == 0 || rows > vocab) throw std::invalid_argument("unsupported exact-row count");
    Summary s;
    for (std::size_t token = 0; token < rows; ++token) {
        std::array<float, lanes> all{};
        for (std::size_t lane = 0; lane < lanes; ++lane) {
            all[lane] = read_logit(*inputs[lane], labels[lane], token);
            s.tops[lane].insert(all[lane], static_cast<std::uint32_t>(token));
        }
        for (std::size_t i = 0; i < pairs.size(); ++i)
            s.metrics[i].add(all[pairs[i].left], all[pairs[i].right], token);
    }
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        auto& in = *inputs[lane];
        if (in.peek() != std::istream::traits_type::eof() || in.bad())
            throw std::runtime_error(std::string(labels[lane]) + " contains extra bytes or failed at end");
    }
    return s;
}

std::size_t overlap(const Top& a, const Top& b) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < a.size; ++i)
        for (std::size_t j = 0; j < b.size; ++j)
            if (a.rows[i].token == b.rows[j].token) ++count;
    return count;
}

void emit(const Summary& s) {
    std::cout.imbue(std::locale::classic());
    std::cout << std::setprecision(12)
              << "case=qwen2.5-coder-1.5b-base fixed_ids=16,100,1000,151000 logits=" << vocab << '\n'
              << "input_identity=caller_must_verify_hash_and_runner_receipts stock_parity=not_gated"
              << " native_consistency=" << (s.native_pass() ? "PASS" : "FAIL") << '\n';
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        const auto [l,r,g] = pairs[i];
        const auto& e = s.metrics[i];
        std::cout << labels[l] << ':' << labels[r] << " gate="
                  << (g == Gate::exact ? "bit_exact" : g == Gate::native_split ? "native_split" : "observational")
                  << " bit_differences=" << e.different_bits << " max_abs=" << e.max_abs
                  << " max_at_token=" << e.max_token << " mean_abs=" << e.sum_abs / vocab
                  << " rms=" << std::sqrt(e.sum_square / vocab)
                  << " top1_left=" << s.tops[l].rows[0].token << " top1_right=" << s.tops[r].rows[0].token
                  << " top10_overlap=" << overlap(s.tops[l], s.tops[r]);
        if (g == Gate::native_split) std::cout << " outside_native_tolerance=" << e.outside_split_tolerance;
        std::cout << '\n';
    }
    std::cout.flush();
    if (!std::cout) throw std::runtime_error("failed writing parity report");
}

void expect(bool ok) { if (!ok) throw std::runtime_error("self-test assertion"); }

void self_test() {
    auto replay = [](const std::array<std::string, lanes>& texts) {
        std::array<std::istringstream, lanes> files;
        std::array<std::istream*, lanes> in{};
        for (std::size_t i = 0; i < lanes; ++i) {
            files[i].str(texts[i]);
            in[i] = &files[i];
        }
        return compare(in, 3);
    };
    std::array<std::string, lanes> x;
    x.fill("1\n2\n2\n");
    x[1] = x[3] = "1\r\n2.000001\r\n2\r\n";
    x[4] = "1\n2\n4\n";
    auto good = replay(x);
    expect(good.native_pass() && good.tops[0].rows[0].token == 1 && good.tops[4].rows[0].token == 2);
    expect(good.metrics[5].max_abs == 2 && good.metrics[5].max_token == 2);
    x[2] = "1\n2\n2.03125\n";
    expect(!replay(x).native_pass()); // direct must equal staged in same mode
    x[1] = x[3] = "1\n2\n2.03125\n";
    x[2] = "1\n2\n2\n";
    expect(!replay(x).native_pass()); // bits match by provider, but split exceeds guard
    x.fill("0\n2\n2\n");
    x[2] = "-0\n2\n2\n";
    const auto signed_zero = replay(x);
    expect(!signed_zero.native_pass() && signed_zero.metrics[0].different_bits == 1 &&
           signed_zero.metrics[0].max_abs == 0 && signed_zero.metrics[0].outside_split_tolerance == 0);
    Top tied;
    for (std::uint32_t id = 12; id != 0; --id) tied.insert(0.0f, id);
    tied.insert(-0.0f, 0);
    expect(tied.size == top_count);
    for (std::uint32_t i = 0; i < top_count; ++i) expect(tied.rows[i].token == i);
    tied.insert(1.0f, 20);
    expect(tied.rows.front().token == 20 && tied.rows.back().token == 8);
    for (const auto& invalid : std::array<std::string, 8>{
        "1\nnan\n2\n","1\ninf\n2\n","1\n2\n","1\n2\n2","1\n2\n2\n\n",
        "1\n 2\n2\n","1\n2x\n2\n","1\n" + std::string(90, '0') + "\n2\n"
    }) {
        x[0] = invalid;
        bool rejected = false;
        try { (void)replay(x); } catch (const std::runtime_error&) { rejected = true; }
        expect(rejected);
    }
    std::cout << "PASS bounded parsing, native staging/split gates, observed stock drift, signed zero, top-10 cutoff/ties and malformed stream controls\n";
    std::cout.flush();
    if (!std::cout) throw std::runtime_error("failed writing parity self-test result");
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test") { self_test(); return 0; }
    if (argc != 7) throw std::invalid_argument(
        "usage: storam-qwen-parity staged-batch staged-split direct-batch direct-split stock-batch stock-split");
    std::array<std::ifstream, lanes> files;
    std::array<std::istream*, lanes> in{};
    for (std::size_t i = 0; i < lanes; ++i) {
        files[i].open(argv[i + 1], std::ios::binary);
        if (!files[i]) throw std::runtime_error("could not open " + std::string(labels[i]));
        in[i] = &files[i];
    }
    const auto s = compare(in, vocab);
    emit(s);
    return s.native_pass() ? 0 : 2;
} catch (const std::exception& error) {
    std::cerr << "parity input rejected: " << error.what() << '\n';
    return 1;
}
