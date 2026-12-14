#include <algorithm>
#include "storam/paged_region.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#endif
namespace fs=std::filesystem;
using storam::PagedRegion;
namespace {
void check(bool v,const char* message) { if (!v) throw std::runtime_error(message); }
PagedRegion::CommitStage stage_of(const std::string& s) {
    if (s=="staged") return PagedRegion::CommitStage::staged;
    if (s=="published") return PagedRegion::CommitStage::published;
    if (s=="partially-applied") return PagedRegion::CommitStage::first_page_applied;
    if (s=="synced") return PagedRegion::CommitStage::data_synced;
    throw std::runtime_error("unknown crash stage");
}
void child(const fs::path& path,const std::string& stage_name,bool spill_mode) {
    PagedRegion::Options opt{};
    const auto target=stage_of(stage_name);
    if (spill_mode) { opt.resident_budget=4096; opt.spill_budget_bytes=128*4096; }
    opt.commit_hook=[target](PagedRegion::CommitStage at) {
        if (at==target) std::_Exit(77); // Abrupt process exit; no unwinding/close.
    };
    auto r=PagedRegion::open_existing(path,opt);
    std::array<std::byte,4096> a{}, b{};
    a.fill(std::byte{0x41}); b.fill(std::byte{0x72});
    if (spill_mode) {
        for (std::uint64_t i=0;i<64;++i) {
            a.fill(std::byte(i%251));
            r->write(i*4096,a);
        }
    } else { r->write(0,a); r->write(8192,b); }
    r->commit();
    std::_Exit(1); // Should never reach here.
}
void io_child(const fs::path& path,const std::string& type) {
    PagedRegion::Options opt{};
    opt.test_io_chunk_bytes=241;
    const bool spill=type=="spill-partial";
    if (spill) {opt.resident_budget=4096;opt.spill_budget_bytes=64*4096;}
    const auto staged=fs::path(path.string()+".wal.tmp");
    const auto shadow=fs::path(path.string()+".tx.tmp");
    std::uint64_t chunks=0;
    opt.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,
                   std::uint64_t,std::size_t) {
        const bool target=(type=="wal-partial" && kind==PagedRegion::IoKind::write && file==staged) ||
                          (type=="backing-partial" && kind==PagedRegion::IoKind::write && file==path) ||
                          (type=="spill-partial" && kind==PagedRegion::IoKind::write && file==shadow) ||
                          (type=="wal-sync" && kind==PagedRegion::IoKind::sync && file==staged);
        if (target && ++chunks==(type=="wal-sync"?1U:3U))
            std::_Exit(79); // Actual process termination during the I/O boundary.
    };
    auto r=PagedRegion::open_existing(path,opt);
    std::array<std::byte,4096> first{},second{};
    first.fill(std::byte{0x63});second.fill(std::byte{0xb1});
    r->write(0,first);
    r->write(spill ? 4096 : 8192,second);
    r->commit();
    std::_Exit(1);
}
bool run_child(const fs::path& executable,const char* mode,
               const fs::path& path,const char* stage,int expected) {
#ifdef _WIN32
    // These two flags are fixed ASCII tokens. The remaining args are Windows
    // file paths, which cannot contain a literal quote, and are not directories.
    auto widen=[](std::string_view token){return std::wstring(token.begin(),token.end());};
    auto command=L"\""+executable.native()+L"\" "+widen(mode)+L" \""+
                 path.native()+L"\" "+widen(stage);
    STARTUPINFOW startup{};
    startup.cb=sizeof(startup);
    PROCESS_INFORMATION child_process{};
    if (!CreateProcessW(executable.c_str(),command.data(),nullptr,nullptr,FALSE,
                        0,nullptr,nullptr,&startup,&child_process))
        throw std::runtime_error("CreateProcessW failed for crash-test child");
    CloseHandle(child_process.hThread);
    const auto wait=WaitForSingleObject(child_process.hProcess,30000);
    if (wait==WAIT_TIMEOUT) {
        TerminateProcess(child_process.hProcess,1); // Only this disposable fixture process.
        WaitForSingleObject(child_process.hProcess,5000);
    }
    DWORD status{};
    const bool exited=wait==WAIT_OBJECT_0 && GetExitCodeProcess(child_process.hProcess,&status);
    CloseHandle(child_process.hProcess);
    return exited && status==static_cast<DWORD>(expected);
#else
    const auto command=std::string("\"")+executable.string()+"\" "+mode+" \""+
                       path.string()+"\" "+stage;
    const int status=std::system(command.c_str());
    return status!=-1 && WIFEXITED(status) && WEXITSTATUS(status)==expected;
#endif
}

void verify_io_crashes(const fs::path& dir,const fs::path& executable) {
    for (const auto& type : {"wal-partial","backing-partial","spill-partial","wal-sync"}) {
        const auto p=dir/(std::string("io-")+type+".stor");
        PagedRegion::Options opt{};
        if (std::string(type)=="spill-partial") {
            opt.resident_budget=4096;
            opt.spill_budget_bytes=64*4096;
        }
        {auto r=PagedRegion::create_new(p,64*4096,opt);}
        check(run_child(executable,"--io-child",p,type,79),
              "I/O child did not exit at exact transfer checkpoint");
        auto r=PagedRegion::open_existing(p,opt);
        const bool committed=std::string(type)=="backing-partial";
        std::array<std::byte,4096> got{},second{};
        r->read_committed(0,got);
        r->read_committed(std::string(type)=="spill-partial"?4096:8192,second);
        check(std::ranges::all_of(got,[&](std::byte b){return b==(committed?std::byte{0x63}:std::byte{});}),
              "I/O process crash exposed unexpected first-page bytes");
        check(std::ranges::all_of(second,[&](std::byte b){return b==(committed?std::byte{0xb1}:std::byte{});}),
              "I/O process crash exposed unexpected second-page bytes");
        check(r->generation()==(committed?1:0),"I/O crash recovery generation mismatch");
    }
}
void parent(const fs::path& executable) {
    const auto now=std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir=fs::temp_directory_path()/("storam-process-crash-"+std::to_string(now));
    fs::create_directory(dir);
    try {
        for (const bool spill_mode: {false,true}) {
            for (const auto& stage: {"staged","published","partially-applied","synced"}) {
                const auto p=dir/(std::string(spill_mode?"spill-":"normal-")+stage+".stor");
                PagedRegion::Options opt{};
                if (spill_mode) {opt.resident_budget=4096; opt.spill_budget_bytes=128*4096;}
                { auto r=PagedRegion::create_new(p,128*4096,opt); }
                check(run_child(executable,spill_mode?"--spill-child":"--child",p,stage,77),
                      "child did not exit at the intended crash checkpoint");
                auto r=PagedRegion::open_existing(p,opt);
                const bool committed=std::string(stage)!="staged";
                if (spill_mode) {
                    for (std::uint64_t i=0;i<64;++i) {
                        std::array<std::byte,4096> got{};
                        r->read(i*4096,got);
                        check(std::ranges::all_of(got,[&](std::byte b){return b==(committed?std::byte(i%251):std::byte{});}),
                              "process-exit spill recovery page mismatch");
                    }
                    check(!fs::exists(fs::path(p.string()+".tx.tmp")),
                          "orphan spill left after recovery");
                } else {
                    std::array<std::byte,4096> got{}, second{};
                    r->read(0,got); r->read(8192,second);
                    check(std::ranges::all_of(got,[&](std::byte b){return b==(committed?std::byte{0x41}:std::byte{});}),
                          "crash recovery first page mismatch");
                    check(std::ranges::all_of(second,[&](std::byte b){return b==(committed?std::byte{0x72}:std::byte{});}),
                          "crash recovery second page mismatch");
                }
                check(r->generation()==(committed?1:0),"crash recovery generation mismatch");
            }
        }
    } catch (...) { fs::remove_all(dir); throw; }
    try {verify_io_crashes(dir,executable);}catch (...){fs::remove_all(dir);throw;}
    fs::remove_all(dir);
    std::cout<<"PASS: 12 disposable-process abrupt-exit recovery checkpoints (8 commit, 4 low-level I/O)\n";
}
}
int main(int argc,char** argv) {
    try {
        if (argc==4 && (std::string(argv[1])=="--child" || std::string(argv[1])=="--spill-child")) {
            child(fs::path(argv[2]),argv[3],std::string(argv[1])=="--spill-child"); return 1;
        }
        if (argc==4 && std::string(argv[1])=="--io-child") {
            io_child(fs::path(argv[2]),argv[3]);return 1;
        }
        if (argc!=1) throw std::runtime_error("unexpected crash-test arguments");
        parent(fs::absolute(argv[0]));
        return 0;
    } catch(const std::exception& e) {
        std::cerr<<"FAIL: "<<e.what()<<'\n'; return 1;
    }
}
