#include "storam/paged_region.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
namespace fs=std::filesystem;
using Clock=std::chrono::steady_clock;
using storam::PagedRegion;
int main(int argc, char** argv) {
    try {
        if (argc!=4) throw std::invalid_argument("usage: storam_prefetch_control <0|4> <trial> <scratch-dir>");
        const auto requested=std::stoul(argv[1]);
        if (requested!=0 && requested!=4) throw std::invalid_argument("prefetch must be 0 or 4");
        const auto root=fs::path(argv[3]);fs::create_directories(root);
        const auto file=root/("prefetch-control-"+std::string(argv[1])+"-"+argv[2]+".stor");
        struct Cleanup {
            fs::path file;
            bool armed=false;
            ~Cleanup(){if (armed) {std::error_code error;fs::remove(file,error);}}
        } cleanup{file};
        PagedRegion::Options o;
        o.resident_budget=16*4096;
        o.prefetch_pages=static_cast<std::uint32_t>(requested);
        auto region=PagedRegion::create_new(file,64ULL*1024*1024,o);
        cleanup.armed=true;
        std::array<std::byte,8192> trigger{};
        std::array<std::byte,16384> next{};
        constexpr std::uint64_t segments=128;
        double next_seconds=0;
        const auto all_start=Clock::now();
        for (std::uint64_t i=0;i<segments;++i) {
            const auto origin=i*64ULL*4096;
            region->read(origin,trigger);
            region->wait_for_prefetch();
            const auto start=Clock::now();
            region->read(origin+8192,next);
            next_seconds+=std::chrono::duration<double>(Clock::now()-start).count();
            region->wait_for_prefetch();
            region->rollback();
        }
        const auto wall=std::chrono::duration<double>(Clock::now()-all_start).count();
        const auto stats=region->statistics();
        if (stats.peak_resident_bytes>o.resident_budget)
            throw std::runtime_error("prefetch violated resident-memory cap");
        // Real measurements. 'next_seconds' deliberately EXCLUDES lookahead
        // staging; the wall measurement INCLUDES worker and barrier overhead.
        std::cout<<requested<<','<<argv[2]<<','<<segments<<','<<next_seconds<<','<<wall<<','
                 <<stats.cache_hits<<','<<stats.cache_misses<<','<<stats.prefetch_loaded<<','
                 <<stats.prefetch_useful_hits<<','<<stats.prefetch_discarded<<','
                 <<stats.peak_resident_bytes<<'\n';
    } catch (const std::exception& error) {
        std::cerr<<"FAIL: "<<error.what()<<'\n';return 1;
    }
}
