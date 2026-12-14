#include "storam/paged_region.hpp"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif
namespace fs=std::filesystem;
using storam::PagedRegion;
constexpr std::uint64_t MiB=1024*1024,GiB=1024*MiB;
using Clock=std::chrono::steady_clock;
std::uint64_t peak_rss_kib() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    return GetProcessMemoryInfo(GetCurrentProcess(),&pmc,sizeof(pmc)) ? pmc.PeakWorkingSetSize/1024 : 0;
#else
    rusage u{};return getrusage(RUSAGE_SELF,&u)==0 ? static_cast<std::uint64_t>(u.ru_maxrss) : 0;
#endif
}
std::uint64_t allocated_bytes(const fs::path& p) {
#ifndef _WIN32
    struct stat st{};if (::stat(p.c_str(),&st)!=0) throw std::runtime_error("stat backing failed");
    return static_cast<std::uint64_t>(st.st_blocks)*512;
#else
    DWORD high{};
    SetLastError(ERROR_SUCCESS);
    const auto low=GetCompressedFileSizeW(p.c_str(),&high);
    if (low==INVALID_FILE_SIZE && GetLastError()!=ERROR_SUCCESS)
        throw std::runtime_error("GetCompressedFileSizeW failed");
    return (static_cast<std::uint64_t>(high)<<32)|low;
#endif
}
void pattern(std::vector<std::byte>& dst,std::uint64_t segment,std::uint64_t block) {
    std::uint64_t state=0x9e3779b97f4a7c15ULL ^ (segment*0xbf58476d1ce4e5b9ULL) ^ block;
    for (auto& b:dst) {
        state^=state>>12;state^=state<<25;state^=state>>27;
        b=std::byte((state*2685821657736338717ULL)>>56);
    }
}
int main(int argc,char** argv) {
    try {
        if (argc!=4) throw std::invalid_argument("usage: large_capacity_acceptance <capacity-GiB> <physically-written-MiB> <temp-directory>");
        const auto cap=std::stoull(argv[1]),phys=std::stoull(argv[2]);
        if ((cap!=16 && cap!=128) || phys<4 || phys%4 || phys*MiB>=cap*GiB)
            throw std::invalid_argument("unsupported trial parameters");
        const auto dir=fs::path(argv[3]);fs::create_directories(dir);
        const auto p=dir/("acceptance-"+std::to_string(cap)+"gib-"+std::to_string(phys)+"mib.stor");
        const auto first=Clock::now();
        PagedRegion::Options opt{};
        opt.resident_budget=512*1024;
        opt.spill_budget_bytes=phys*MiB;
        opt.sequential_bypass_threshold=4;
        constexpr std::uint64_t chunk=MiB;
        auto region=PagedRegion::create_new(p,cap*GiB,opt);
        std::vector<std::byte> buf(chunk);
        for (std::uint64_t segment=0;segment<4;++segment) {
            const auto base=segment*(cap*GiB/4);
            for (std::uint64_t i=0;i<phys/4;++i) {
                pattern(buf,segment,i);
                region->write(base+i*chunk,buf);
            }
        }
        const auto prep=std::chrono::duration<double>(Clock::now()-first).count();
        const auto before=region->statistics();
        if (before.peak_resident_bytes>opt.resident_budget) throw std::runtime_error("page cache exceeded budget");
        const auto commit_start=Clock::now();
        region->commit();
        const auto committed=std::chrono::duration<double>(Clock::now()-commit_start).count();
        if (region->generation()!=1) throw std::runtime_error("durable generation missing");
        region.reset();
        const auto read_start=Clock::now();
        region=PagedRegion::open_existing(p,opt);
        std::vector<std::byte> expected(chunk);
        for (std::uint64_t segment=0;segment<4;++segment) {
            const auto base=segment*(cap*GiB/4);
            for (std::uint64_t i=0;i<phys/4;++i) {
                pattern(expected,segment,i);
                region->read_committed(base+i*chunk,buf);
                if (buf!=expected) throw std::runtime_error("durable readback corruption");
            }
        }
        const auto verified=std::chrono::duration<double>(Clock::now()-read_start).count();
        const auto st=region->statistics();
        const auto generation=region->generation();
        region.reset(); // Allocation query must not contend with the exclusive backing handle.
        std::cout<<"PASS,logical_gib="<<cap<<",written_mib="<<phys<<",cache_budget_bytes="<<opt.resident_budget
                 <<",cache_peak_bytes="<<before.peak_resident_bytes<<",process_peak_rss_kib="<<peak_rss_kib()
                 <<",backing_allocated_bytes="<<allocated_bytes(p)
                 <<",write_seconds="<<prep<<",commit_seconds="<<committed
                 <<",reopen_verify_seconds="<<verified
                 <<",initial_spilled_pages="<<before.spilled_pages
                 <<",reopened_generation="<<generation
                 <<",committed_read_bytes="<<st.committed_read_bytes<<"\n";
        fs::remove(p);
        return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}
}
