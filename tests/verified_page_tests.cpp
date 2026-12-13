
#include "storam/verified_page.hpp"
#include <algorithm>
#include <iostream>

namespace {
using namespace storam;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class F> void verification_error(F op, PageVerificationFailure reason) {
    try { op(); } catch (const PageVerificationError& e) {
        require(e.reason()==reason,"wrong verification reason"); return;
    }
    throw std::runtime_error("missing verification error");
}
struct Source final : VerifiedPageSource {
    std::size_t calls=0;
    bool fail=false;
    bool short_read=false;
    bool over_report=false;
    std::size_t read_page(std::uint64_t index, std::span<std::byte,verified_page_bytes> out) override {
        require(index==(1ULL<<40),"page index narrowed");
        ++calls;
        out.front()=std::byte{0x61};
        if(fail) throw std::logic_error("scripted read error after one byte");
        std::ranges::fill(out.first(out.size()-1),std::byte{0x61});
        if(short_read) return out.size()-1;
        out.back()=std::byte{};
        return over_report ? out.size()+1 : out.size();
    }
};
struct Hash final : PageSha256 {
    std::size_t calls=0;
    bool fail=false;
    PageDigest hash_page(std::span<const std::byte,verified_page_bytes> in) override {
        ++calls;
        require(in.back()==std::byte{} && std::ranges::all_of(in.first(in.size()-1),[](auto b){return b==std::byte{0x61};}),"wrong scratch");
        if(fail) throw std::logic_error("scripted digest provider failure");
        PageDigest d{}; d.back()=std::byte{0x19}; return d;
    }
};
}
int main() try {
    Source source;
    Hash hash;
    std::array<std::byte,storam::verified_page_bytes> poison{};
    poison.fill(std::byte{0xc8});
    auto got=poison;
    const auto verify=[&](storam::VerifiedPageRecord r) {
        storam::read_verified_page(r,source,hash,got);
    };
    verification_error([&]{verify({});},PageVerificationFailure::invalid_catalog);
    require(got==poison && source.calls==0 && hash.calls==0,"invalid record caused side effects");
    verify({PageDisposition::hole,(1ULL<<40),{}});
    require(got==decltype(got){} && source.calls==0 && hash.calls==0,"declared hole hit providers");
    got=poison;
    VerifiedPageRecord good{PageDisposition::materialized,1ULL<<40,{}};
    good.expected_sha256.back()=std::byte{0x19};
    auto wrong=good; wrong.expected_sha256.back()=std::byte{0x18};
    verification_error([&]{verify(wrong);},PageVerificationFailure::digest_mismatch);
    require(got==poison && source.calls==1 && hash.calls==1,"digest mismatch mutated output");
    const auto expect_logic=[&]{
        try { verify(good); } catch(const std::logic_error&) { return; }
        throw std::runtime_error("provider error not propagated");
    };
    source.fail=true;
    expect_logic();
    require(got==poison && source.calls==2 && hash.calls==1,"partial read leaked");
    source.fail=false; hash.fail=true;
    expect_logic();
    require(got==poison && source.calls==3 && hash.calls==2,"digest provider error leaked");
    hash.fail=false;
    // A zero-initialized scratch plus unchecked short transfer would hash as good.
    source.short_read=true;
    verification_error([&]{verify(good);},PageVerificationFailure::short_read);
    require(got==poison && source.calls==4 && hash.calls==2,"short count was accepted or hashed");
    source.short_read=false;
    source.over_report=true;
    verification_error([&]{verify(good);},PageVerificationFailure::invalid_read_count);
    require(got==poison && source.calls==5 && hash.calls==2,"over-count was accepted or hashed");
    source.over_report=false;
    verify(good);
    require(source.calls==6 && hash.calls==3 &&
        got.back()==std::byte{} && std::ranges::all_of(std::span(got).first(got.size()-1),[](auto b){return b==std::byte{0x61};}),"verified output mismatch");
    std::cout << "PASS: invalid catalog, no-I/O hole, high index, mismatch, both provider failures, short zero-tail, over-count, verified bytes\n";
} catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
