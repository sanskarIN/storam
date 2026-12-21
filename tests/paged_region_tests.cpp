#include "storam/paged_region.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <vector>
namespace fs=std::filesystem;
using storam::PagedRegion;
namespace {
int passed=0;
void ok(bool v,const char* reason) { if (!v) throw std::runtime_error(reason); }
template<typename Exception,typename Fn> void expect(Fn&& fn,const char* message) {
    try { fn(); } catch (const Exception&) { return; }
    throw std::runtime_error(message);
}
struct Sandbox {
    fs::path root;
    Sandbox() {
        const auto stamp=std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i=0;i<500;++i) {
            const auto p=fs::temp_directory_path()/("storam-paged-test-"+std::to_string(stamp)+"-"+std::to_string(i));
            if (fs::create_directory(p)) { root=p; return; }
        }
        throw std::runtime_error("can't make unique temp directory");
    }
    ~Sandbox() { if (!root.empty()) { std::error_code ec; fs::remove_all(root,ec); } }
};
using Byte=std::byte;
std::vector<Byte> bytes(std::size_t count,unsigned seed=3) {
    std::vector<Byte> b(count);
    for (std::size_t i=0;i<count;++i) b[i]=Byte((i*73+seed*13)%256);
    return b;
}
void equals(PagedRegion& r,std::uint64_t at,const std::vector<Byte>& expected) {
    std::vector<Byte> out(expected.size(),Byte{0xa5});
    r.read(at,out); ok(out==expected,"region bytes differ");
}
PagedRegion::Options opts(std::size_t pages=8) {
    PagedRegion::Options o; o.resident_budget=pages*4096; return o;
}
void test_basics(const fs::path& path) {
    expect<std::invalid_argument>([&]{PagedRegion::create_new(path,0);},"zero capacity allowed");
    expect<std::invalid_argument>([&]{PagedRegion::create_new(path,PagedRegion::max_capacity+1);},"oversize allowed");
    auto r=PagedRegion::create_new(path,8197,opts());
    ok(r->capacity()==8197,"bad capacity");
    std::vector<Byte> zeros(8197); equals(*r,0,zeros);
    const auto data=bytes(5100);
    r->write(3000,data); equals(*r,3000,data);
    std::array<Byte,3> tail{Byte{1},Byte{2},Byte{3}};
    r->write(8194,tail); std::array<Byte,3> actual{};
    r->read(8194,actual); ok(actual==tail,"tail read wrong");
    ok(r->statistics().dirty_pages==3,"expected three dirty pages");
    std::vector<Byte> invalid_buffer(4,Byte{0xfe});
    expect<std::out_of_range>([&]{r->read(std::numeric_limits<std::uint64_t>::max(),invalid_buffer);},"overflow accepted");
    ok(invalid_buffer==std::vector<Byte>(4,Byte{0xfe}),"bad read modified output");
    expect<std::out_of_range>([&]{r->write(8195,tail);},"out-of-range write accepted");
    r->read(8197,{}); r->write(8197,{});
    expect<std::out_of_range>([&]{r->read(8198,{});},"bad empty range accepted");
    r->rollback(); equals(*r,0,zeros);
    r->write(3000,data); r->write(8194,tail);
    r->commit(); ok(r->generation()==1,"generation not published");
    r->commit(); ok(r->generation()==1,"empty commit changed generation");
    r.reset();
    r=PagedRegion::open_existing(path,opts()); equals(*r,3000,data);
    r->read(8194,actual); ok(actual==tail,"reopen tail mismatch");
    expect<std::system_error>([&]{PagedRegion::create_new(path,10);},"create clobbered file");
    ok(r->generation()==1,"reopened generation wrong");
    ++passed;
}
void test_memory_pressure(const fs::path& path) {
    auto r=PagedRegion::create_new(path,1024*1024,opts(1));
    const auto v=bytes(4096);
    r->write(0,v);
    expect<std::system_error>([&]{r->write(4096,v);},"dirty eviction silently succeeded");
    ok(r->statistics().pressure_rejections==1,"pressure not recorded");
    equals(*r,0,v);
    r->commit();
    r->write(4096,v); r->commit();
    equals(*r,0,v);
    ok(r->statistics().peak_resident_bytes<=4096,"cache exceeded configured page budget");
    ok(r->statistics().clean_evictions>0,"CLOCK never evicted clean pages");
    ++passed;
}
void test_no_spill_rejected_write_preserves_prior(const fs::path& path,bool zeros) {
    constexpr std::size_t page=4096;
    auto r=PagedRegion::create_new(path,3*page,opts(2));
    const auto original=bytes(2*page,21);
    const std::vector<Byte> marker{Byte{0xef},Byte{0x81},Byte{0x38}};
    const auto attempted=zeros ? std::vector<Byte>(2*page) : bytes(2*page,79);
    r->write(page,original);
    r->commit();
    r->write(73,marker); // An unrelated private page must survive admission failure.
    const auto before=r->statistics();
    bool rejected=false;
    try { r->write(page,attempted); }
    catch (const std::system_error& e) {
        ok(e.code()==std::make_error_code(std::errc::not_enough_memory),"wrong admission error");
        rejected=true;
    }
    ok(rejected,"over-budget no-spill write was admitted");
    const auto after=r->statistics();

    // The older implementation returned an error but committed the newly
    // modified first page of the failed call along with our earlier marker.
    r->commit();
    r.reset();
    r=PagedRegion::open_existing(path,opts(2));
    std::vector<Byte> expected(3*page);
    std::copy(marker.begin(),marker.end(),expected.begin()+73);
    std::copy(original.begin(),original.end(),expected.begin()+page);
    std::vector<Byte> got(expected.size());
    r->read_committed(0,got);
    ok(got==expected,"rejected no-spill write prefix reached durable backing");
    ok(r->generation()==2,"prior marker was not committed exactly once");
    ok(after.pressure_rejections==before.pressure_rejections+1,"pressure counted incorrectly");
    ok(after.dirty_pages==before.dirty_pages && after.dirty_pages==1 &&
       after.bytes_written==before.bytes_written && after.cache_hits==before.cache_hits &&
       after.cache_misses==before.cache_misses && after.io_page_reads==before.io_page_reads &&
       after.current_resident_bytes==before.current_resident_bytes,
       "admission rejection changed write/cache accounting");
    ++passed;
}
void test_no_spill_write_overlap_exact_fit(const fs::path& path) {
    constexpr std::size_t page=4096;
    auto r=PagedRegion::create_new(path,3*page,opts(2));
    auto expected=bytes(3*page,7);
    r->write(0,std::span(expected).first(2*page)); r->commit();
    r->write(2*page,std::span(expected).last(page)); r->commit();
    r.reset();
    r=PagedRegion::open_existing(path,opts(2));
    const auto marker=bytes(3,91), cross=bytes(5,77), inside=bytes(4,95);
    r->write(17,marker);
    std::copy(marker.begin(),marker.end(),expected.begin()+17);

    // This rejected range overlaps a page that is already dirty. The
    // subsequent successful writes do not cover offset 17: even overwrites
    // of already-admitted pages cannot escape a rejected preflight.
    const auto too_large=bytes(2*page,42);
    expect<std::system_error>([&]{r->write(17,too_large);},
                              "over-budget overlapping no-spill write was admitted");
    const auto before=r->statistics();
    ok(before.dirty_pages==1 && before.pressure_rejections==1,"bad dirty overlap accounting");
    r->write(page-2,cross); // Existing dirty page 0 plus new dirty page 1 exactly fit.
    std::copy(cross.begin(),cross.end(),expected.begin()+page-2);
    r->write(page+29,inside); // Already dirty overlap with zero free dirty slots.
    std::copy(inside.begin(),inside.end(),expected.begin()+page+29);
    r->write(3*page,{}); // Empty write at EOF must not create a page.
    const auto after=r->statistics();
    ok(after.dirty_pages==2 && after.pressure_rejections==1,"exact fit miscounted overlap");
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,opts(2));
    std::vector<Byte> got(expected.size());
    r->read_committed(0,got);
    ok(got==expected,"exact-fit subpage writes changed surrounding committed bytes");
    ok(r->generation()==3,"overlap exact fit failed to commit once");
    ++passed;
}
void test_rollback_and_restart(const fs::path& path) {
    auto r=PagedRegion::create_new(path,16384,opts(2));
    const auto base=bytes(8192,7), updated=bytes(8192,31);
    r->write(0,base); r->commit();
    r->write(0,updated); equals(*r,0,updated);
    r->rollback(); equals(*r,0,base);
    r->write(0,updated); r.reset();
    r=PagedRegion::open_existing(path,opts(2)); equals(*r,0,base);
    ++passed;
}
void test_random_model(const fs::path& path) {
    constexpr std::size_t size=32*4096+17;
    auto r=PagedRegion::create_new(path,size,opts(40));
    std::vector<Byte> oracle(size);
    std::mt19937_64 prng(0x5a9c2ULL);
    for (int n=0;n<2500;++n) {
        const auto offset=static_cast<std::size_t>(prng()%size);
        const auto len=static_cast<std::size_t>(prng()%std::min<std::size_t>(1024,size-offset)+1);
        const auto real_len=std::min(len,size-offset);
        if (n%3) {
            const auto value=bytes(real_len,static_cast<unsigned>(n));
            r->write(offset,value);
            std::copy(value.begin(),value.end(),oracle.begin()+static_cast<std::ptrdiff_t>(offset));
        } else {
            std::vector<Byte> got(real_len);
            r->read(offset,got);
            ok(std::equal(got.begin(),got.end(),oracle.begin()+static_cast<std::ptrdiff_t>(offset)),"model mismatch");
        }
        if (n%347==0) r->commit();
    }
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,opts(40));
    equals(*r,0,oracle);
    ++passed;
}
std::string small_file_bytes(const fs::path& path) {
    ok(fs::file_size(path)<(1U<<20),"test snapshot unexpectedly large");
    std::ifstream stream(path,std::ios::binary);
    ok(stream.is_open(),"could not read test snapshot");
    return std::string(std::istreambuf_iterator<char>(stream),std::istreambuf_iterator<char>());
}
void test_clean_open_preserves_pending(const fs::path& path, PagedRegion::CommitStage stage) {
    auto options=opts();
    options.commit_hook=[stage](PagedRegion::CommitStage at) {
        if (at==stage) throw std::runtime_error("interrupted test commit");
    };
    auto region=PagedRegion::create_new(path,32768,options);
    const auto payload=bytes(128,19);
    region->write(4090,payload);
    expect<std::runtime_error>([&]{region->commit();},"test interruption did not trigger");
    region.reset();

    const bool published=stage==PagedRegion::CommitStage::published;
    auto journal=path;
    journal+=published ? ".wal" : ".wal.tmp";
    auto spill=path; spill+=".tx.tmp";
    { std::ofstream file(spill,std::ios::binary); file<<"private interrupted spill sentinel"; }
    const auto old_backing=small_file_bytes(path), old_journal=small_file_bytes(journal);
    const auto old_spill=small_file_bytes(spill);
    expect<std::runtime_error>([&]{(void)PagedRegion::open_clean_existing(path,opts());},
                                  "clean open accepted a pending workspace");
    ok(small_file_bytes(path)==old_backing,"clean refusal changed committed backing");
    ok(small_file_bytes(journal)==old_journal,"clean refusal replayed or changed journal");
    ok(small_file_bytes(spill)==old_spill,"clean refusal deleted or changed spill");

    // Preserve prior API semantics: an explicit normal recovery open still
    // consumes a valid published WAL and ignores uncommitted temporary bytes.
    region=PagedRegion::open_existing(path,opts());
    equals(*region,4090,published ? payload : std::vector<Byte>(payload.size()));
    ok(region->generation()==(published ? 1U : 0U),"unexpected recovered generation");
    region.reset();
    ok(!fs::exists(journal)&&!fs::exists(spill),"legacy open did not clean sidecars");
    region=PagedRegion::open_clean_existing(path,opts());
    equals(*region,4090,published ? payload : std::vector<Byte>(payload.size()));
    ++passed;
}
void test_clean_open_refuses_any_sidecar(const fs::path& path) {
    auto region=PagedRegion::create_new(path,32768,opts());
    expect<std::system_error>([&]{(void)PagedRegion::open_clean_existing(path,opts());},
                             "clean open bypassed native backing ownership");
    region.reset();
    const auto backing=small_file_bytes(path);
    for (auto suffix : {".wal",".wal.tmp",".tx.tmp"}) {
        auto staged=path; staged+=suffix;
        ok(fs::create_directory(staged),"cannot create directory sidecar control");
        expect<std::runtime_error>([&]{(void)PagedRegion::open_clean_existing(path,opts());},
                                      "clean open ignored directory sidecar");
        ok(fs::is_directory(staged)&&small_file_bytes(path)==backing,"refusal changed test files");
        fs::remove(staged);
#ifndef _WIN32
        auto missing=path; missing+=".not-a-file";
        fs::create_symlink(missing,staged);
        expect<std::runtime_error>([&]{(void)PagedRegion::open_clean_existing(path,opts());},
                                      "clean open ignored dangling sidecar");
        ok(fs::is_symlink(staged)&&small_file_bytes(path)==backing,"refusal changed dangling sidecar");
        fs::remove(staged);
#endif
    }
    region=PagedRegion::open_clean_existing(path,opts());
    ok(region->generation()==0&&region->capacity()==32768,"clean open changed a ready backing");
    ++passed;
}
void test_staged_failure(const fs::path& path) {
    auto o=opts();
    o.commit_hook=[](PagedRegion::CommitStage at) {
        if (at==PagedRegion::CommitStage::staged) throw std::runtime_error("injected staging failure");
    };
    auto r=PagedRegion::create_new(path,8192,o);
    r->write(32,bytes(128));
    expect<std::runtime_error>([&]{r->commit();},"stage injection did not trigger");
    ok(fs::exists(fs::path(path.string()+".wal.tmp")),"expected temp WAL");
    r.reset();
    r=PagedRegion::open_existing(path,opts());
    equals(*r,32,std::vector<Byte>(128));
    ok(r->generation()==0,"unpublished data became durable");
    ok(!fs::exists(fs::path(path.string()+".wal.tmp")),"staging temp not cleaned");
    ++passed;
}
void test_published_recovery(const fs::path& path, PagedRegion::CommitStage stage) {
    auto o=opts();
    o.commit_hook=[stage](PagedRegion::CommitStage at) {
        if (at==stage) throw std::runtime_error("fault after WAL publication");
    };
    auto r=PagedRegion::create_new(path,32768,o);
    const auto first=bytes(4096,91), second=bytes(4096,37);
    r->write(0,first); r->write(2*4096,second);
    expect<std::runtime_error>([&]{r->commit();},"journal interruption not triggered");
    expect<std::runtime_error>([&]{r->read(0,std::span<Byte>{});},"unsafe use after failed commit");
    r.reset();
    r=PagedRegion::open_existing(path,opts());
    equals(*r,0,first); equals(*r,2*4096,second);
    ok(r->generation()==1,"WAL recovery generation wrong");
    ok(!fs::exists(fs::path(path.string()+".wal")),"WAL remains after recovery");
    ++passed;
}
void test_corrupt_wal(const fs::path& path) {
    auto o=opts();
    o.commit_hook=[](PagedRegion::CommitStage at) {
        if (at==PagedRegion::CommitStage::published) throw std::runtime_error("published");
    };
    auto r=PagedRegion::create_new(path,8192,o);
    r->write(1,bytes(77));
    expect<std::runtime_error>([&]{r->commit();},"WAL fault did not trigger");
    r.reset();
    auto wal=fs::path(path.string()+".wal");
    {
        std::fstream f(wal,std::ios::binary|std::ios::in|std::ios::out);
        ok(f.good(),"can't open WAL for corruption test");
        f.seekp(64+16+1); f.put(char(255));
    }
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts());},
                               "corrupted WAL was replayed");
    ok(fs::exists(wal),"corrupted WAL was deleted");
    ++passed;
}
void test_corrupt_headers(const fs::path& path) {
    auto r=PagedRegion::create_new(path,8192);
    r.reset();
    {
        std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);
        f.seekp(0); f.put('X'); f.seekp(4096); f.put('X');
    }
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path);},"corrupted headers accepted");
    ++passed;
}
void test_conflicting_stale_header_geometry(const fs::path& path) {
    // Forge a checksum-valid stale slot of generation 0 with a different page
    // geometry. The newer generation-1 slot must not mask this inconsistency.
    auto r=PagedRegion::create_new(path,8192,opts());
    r->write(0,bytes(128,19)); r->commit(); r.reset();
    std::array<Byte,4096> slot{};
    {
        std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);
        f.read(reinterpret_cast<char*>(slot.data()),slot.size());
        ok(f.gcount()==static_cast<std::streamsize>(slot.size()),"header read short");
        auto put_le32=[&](std::size_t off,std::uint32_t val) {
            for (unsigned j=0;j<4;++j) slot[off+j]=Byte((val>>(j*8))&255U);
        };
        auto put_le64=[&](std::size_t off,std::uint64_t val) {
            for (unsigned j=0;j<8;++j) slot[off+j]=Byte((val>>(j*8))&255U);
        };
        put_le32(12,8192); // valid geometry, different from newer slot
        put_le64(24,0); // stale generation, not tied for most recent
        std::uint64_t hash=14695981039346656037ULL;
        for (unsigned i=0;i<32;++i) {
            hash^=std::to_integer<unsigned>(slot[i]);
            hash*=1099511628211ULL;
        }
        put_le64(32,hash);
        f.seekp(0);
        f.write(reinterpret_cast<const char*>(slot.data()),slot.size());
        f.flush();
    }
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts());},
                               "conflicting stale header geometry was trusted");
    ++passed;
}
void test_concurrency(const fs::path& path) {
    constexpr int threads=8, rounds=300;
    auto r=PagedRegion::create_new(path,threads*4096,opts(threads));
    std::atomic<int> errors=0;
    std::vector<std::jthread> workers;
    for (int i=0;i<threads;++i) {
        workers.emplace_back([&,i] {
            try {
                std::array<Byte,512> got{};
                for (int round=1;round<=rounds;++round) {
                    std::array<Byte,512> value{}; value.fill(Byte((round+i)%256));
                    r->write(static_cast<std::uint64_t>(i)*4096,value); r->read(static_cast<std::uint64_t>(i)*4096,got);
                    if (value!=got) ++errors;
                }
            } catch (...) { ++errors; }
        });
    }
    workers.clear();
    ok(errors==0,"disjoint concurrent read/write error");
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,opts(threads));
    for (int i=0;i<threads;++i) {
        std::vector<Byte> expect_value(512,Byte((rounds+i)%256));
        equals(*r,static_cast<std::uint64_t>(i)*4096,expect_value);
    }
    ++passed;
}
void test_large_sparse(const fs::path& path,std::uint64_t cap) {
    auto r=PagedRegion::create_new(path,cap,opts(2));
    ok(fs::file_size(path)==cap+8192,"sparse backing logical size wrong");
    const auto v=bytes(97,123);
    r->write(cap-97,v); r->commit();
    r.reset(); r=PagedRegion::open_existing(path,opts(2)); equals(*r,cap-97,v);
    std::array<Byte,128> untouched{};
    r->read(cap/2,untouched);
    ok(std::ranges::all_of(untouched,[](Byte b){return b==Byte{};}),"sparse hole not zero");
    ok(r->statistics().peak_resident_bytes<=8192,"large capacity used extra cache memory");
    ++passed;
}
void test_shared_page_atomicity(const fs::path& path) {
    auto r=PagedRegion::create_new(path,4096,opts(1));
    std::atomic<int> errors=0;
    std::vector<std::jthread> workers;
    workers.emplace_back([&] {
        try {
            for (int i=0;i<500;++i) {
                std::vector<Byte> payload(4096,Byte(i%2 ? 0x55:0xaa));
                r->write(0,payload);
                if (i%37==0) r->commit();
            }
        } catch (...) { ++errors; }
    });
    for (int t=0;t<4;++t) {
        workers.emplace_back([&] {
            try {
                for (int i=0;i<400;++i) {
                    std::vector<Byte> got(4096);
                    r->read(0,got);
                    const Byte first=got[0];
                    if (first!=Byte{} && first!=Byte{0x55} && first!=Byte{0xaa}) ++errors;
                    if (!std::ranges::all_of(got,[first](Byte b){return b==first;})) ++errors;
                }
            } catch (...) { ++errors; }
        });
    }
    workers.clear();
    ok(errors==0,"torn read observed during concurrent commits and page writes");
    r->commit();
    ++passed;
}
void test_invalid_format_and_options(const fs::path& path) {
    auto invalid_opts=opts(); invalid_opts.page_size=3333;
    expect<std::invalid_argument>([&]{PagedRegion::create_new(path,5000,invalid_opts);},
                                  "non-power-of-two page size accepted");
    invalid_opts=opts(); invalid_opts.resident_budget=100;
    expect<std::invalid_argument>([&]{PagedRegion::create_new(path,5000,invalid_opts);},
                                  "small budget accepted");
    auto r=PagedRegion::create_new(path,5000,opts()); r.reset();
    invalid_opts=opts(); invalid_opts.page_size=8192;
    expect<std::invalid_argument>([&]{PagedRegion::open_existing(path,invalid_opts);},
                                  "mismatching page size accepted");
    fs::resize_file(path,fs::file_size(path)-1);
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts());},
                               "truncated backing file accepted");
    ++passed;
}
void test_header_replica_survival(const fs::path& path) {
    auto r=PagedRegion::create_new(path,8192,opts());
    const auto payload=bytes(8192,55);
    r->write(0,payload); r->commit(); r.reset();
    {
        std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);
        f.seekp(0); f.put(char(0xff));
    }
    r=PagedRegion::open_existing(path,opts());
    equals(*r,0,payload);
    ok(r->generation()==1,"replicated header lost generation");
    ++passed;
}
void test_uncommitted_no_disk_rewrite(const fs::path& path) {
    auto r=PagedRegion::create_new(path,8192,opts(1));
    auto v=bytes(4096); r->write(0,v);
    expect<std::system_error>([&]{r->read(4096,std::span<Byte>(v));},"pressure should not spill dirty data");
    r.reset(); r=PagedRegion::open_existing(path,opts(1));
    equals(*r,0,std::vector<Byte>(4096));
    ++passed;
}
PagedRegion::Options spill_opts(std::size_t cache_pages=2,std::uint64_t spill_pages=4096) {
    auto o=opts(cache_pages);
    o.spill_budget_bytes=spill_pages*4096;
    return o;
}
void test_spill_large_transaction(const fs::path& path) {
    constexpr std::size_t count=1024;
    auto r=PagedRegion::create_new(path,count*4096,spill_opts(2,1500));
    for (std::size_t i=0;i<count;++i) {
        std::array<Byte,4096> data{}; data.fill(Byte(i%251));
        r->write(i*4096,data);
    }
    const auto before=r->statistics();
    ok(before.dirty_pages==count,"spilled dirty count incorrect");
    ok(before.spilled_pages>=count-2,"large transaction did not spill most pages");
    ok(before.peak_resident_bytes<=8192,"spilling exceeded page cache limit");
    for (std::size_t i=0;i<count;i+=23) {
        std::array<Byte,4096> got{};
        r->read(i*4096,got);
        ok(std::ranges::all_of(got,[&](Byte b){return b==Byte(i%251);}),"spilled read inconsistent");
    }
    r->commit();
    ok(r->generation()==1 && r->statistics().dirty_pages==0,"spilled commit failed");
    ok(r->statistics().commit_pages==count,"wrong number of unique committed pages");
    ok(!fs::exists(fs::path(path.string()+".tx.tmp")),"private spill file not cleaned after commit");
    r.reset(); r=PagedRegion::open_existing(path,spill_opts(3));
    for (std::size_t i=0;i<count;i+=19) {
        std::array<Byte,4096> got{};
        r->read(i*4096,got);
        ok(std::ranges::all_of(got,[&](Byte b){return b==Byte(i%251);}),"committed spill page lost");
    }
    ++passed;
}
void test_spill_overwrites(const fs::path& path) {
    constexpr std::size_t page_count=289;
    auto r=PagedRegion::create_new(path,page_count*4096+11,spill_opts(1,500));
    std::vector<std::array<Byte,4096>> expected(page_count);
    for (int round=0;round<3;++round) {
        for (std::size_t j=0;j<page_count;++j) {
            const auto index=(j*67)%page_count;
            expected[index].fill(Byte((static_cast<std::size_t>(round)*37+index)%256));
            r->write(index*4096,expected[index]);
        }
    }
    ok(r->statistics().dirty_pages==page_count,"repeated spill writes counted twice");
    for (std::size_t i=0;i<page_count;++i) {
        std::array<Byte,4096> got{};
        r->read(i*4096,got);
        ok(got==expected[i],"uncommitted overwritten spilled page lost");
    }
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,spill_opts());
    for (std::size_t i=0;i<page_count;++i) {
        std::array<Byte,4096> got{};
        r->read(i*4096,got);
        ok(got==expected[i],"persisted overwritten page incorrect");
    }
    ++passed;
}
void test_spill_rollback(const fs::path& path) {
    auto r=PagedRegion::create_new(path,4096*20,spill_opts(1,30));
    auto data=bytes(4096);
    for (std::uint64_t i=0;i<20;++i) r->write(i*4096,data);
    ok(fs::exists(fs::path(path.string()+".tx.tmp")),"expected private spill file");
    r->rollback();
    ok(!fs::exists(fs::path(path.string()+".tx.tmp")),"rollback leaked private spill");
    ok(r->statistics().dirty_pages==0,"rollback retained dirty pages");
    for (std::uint64_t i=0;i<20;++i) equals(*r,i*4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_abandon(const fs::path& path) {
    {
        auto r=PagedRegion::create_new(path,32*4096,spill_opts(1,40));
        for (std::uint64_t i=0;i<20;++i) r->write(i*4096,bytes(4096,static_cast<unsigned>(i+1)));
    }
    ok(fs::exists(fs::path(path.string()+".tx.tmp")),"missing uncommitted spill");
    auto r=PagedRegion::open_existing(path,spill_opts());
    ok(!fs::exists(fs::path(path.string()+".tx.tmp")),"reopen retained uncommitted spill");
    for (std::uint64_t i=0;i<20;++i) equals(*r,i*4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_budget_failure(const fs::path& path) {
    auto r=PagedRegion::create_new(path,10*4096,spill_opts(1,2));
    for (std::uint64_t i=0;i<3;++i) r->write(i*4096,bytes(4096,static_cast<unsigned>(i)));
    auto payload=bytes(4096);
    expect<std::system_error>([&] {r->write(3*4096,payload);},"spill budget was ignored");
    expect<std::runtime_error>([&] {r->commit();},"should fail closed after uncertain disk-space error");
    r.reset();r=PagedRegion::open_existing(path,spill_opts(1,2));
    for (std::uint64_t i=0;i<4;++i) equals(*r,i*4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_recovery(const fs::path& path,PagedRegion::CommitStage where) {
    auto o=spill_opts(1,50);
    o.commit_hook=[where](PagedRegion::CommitStage at) {
        if (at==where) throw std::runtime_error("injected WAL crash checkpoint");
    };
    auto r=PagedRegion::create_new(path,32*4096,o);
    for (std::uint64_t i=0;i<28;++i) r->write(i*4096,bytes(4096,static_cast<unsigned>(i)));
    expect<std::runtime_error>([&]{r->commit();},"expected interrupted spill commit");
    r.reset(); r=PagedRegion::open_existing(path,spill_opts(1,50));
    for (std::uint64_t i=0;i<28;++i)
        equals(*r,i*4096,where==PagedRegion::CommitStage::staged?
               std::vector<Byte>(4096):bytes(4096,static_cast<unsigned>(i)));
    ok(r->generation()==(where==PagedRegion::CommitStage::staged?0:1),"wrong generation after interruption");
    ++passed;
}
void test_spill_sparse_tail(const fs::path& path) {
    constexpr std::uint64_t cap=128ULL*1024*1024*1024;
    auto r=PagedRegion::create_new(path,cap,spill_opts(1,20));
    std::array<Byte,11> tail{};tail.fill(Byte{0x9b});
    r->write(0,bytes(4096,7));
    r->write(cap-11,tail);
    r->write(cap/2,bytes(4096,20));
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,spill_opts(1,20));
    std::array<Byte,11> got{};r->read(cap-11,got);
    ok(got==tail,"sparse spill at 128 GiB tail lost");
    equals(*r,cap/2,bytes(4096,20));
    ++passed;
}
void test_spill_threaded(const fs::path& path) {
    constexpr int threads=6, rounds=100;
    auto r=PagedRegion::create_new(path,threads*rounds*4096,spill_opts(2,1000));
    std::atomic<int> errors=0;
    std::vector<std::jthread> workers;
    for (int t=0;t<threads;++t) workers.emplace_back([&,t]{
        try {
            for (int i=0;i<rounds;++i) {
                std::array<Byte,4096> data{};data.fill(Byte((t+i)%256));
                r->write(static_cast<std::uint64_t>(t*rounds+i)*4096,data);
            }
        } catch (...) { ++errors; }
    });
    workers.clear();
    ok(errors==0,"concurrent spill writer failed");
    r->commit(); r.reset();r=PagedRegion::open_existing(path,spill_opts(2,1000));
    for (int t=0;t<threads;++t) for (int i=0;i<rounds;++i) {
        std::array<Byte,4096> got{};r->read(static_cast<std::uint64_t>(t*rounds+i)*4096,got);
        ok(std::ranges::all_of(got,[&](Byte b){return b==Byte((t+i)%256);}),"parallel spill page lost");
    }
    ++passed;
}
void test_scan_bypass_retains_hot_pages(const fs::path& path,bool enabled) {
    auto o=opts(32);
    if (enabled) o.sequential_bypass_threshold=4;
    auto r=PagedRegion::create_new(path,8*1024*1024,o);
    std::array<Byte,4096> data{};
    for (std::uint64_t i=0;i<32;++i) r->read(((i*7)%32)*4096,data);
    for (std::uint64_t i=0;i<32;++i) r->read(((i*7)%32)*4096,data); // Second-touch promotion.
    for (std::uint64_t i=128;i<512;++i) r->read(i*4096,data);
    const auto before=r->statistics();
    for (std::uint64_t i=0;i<32;++i) r->read(((i*7)%32)*4096,data);
    const auto after=r->statistics();
    const auto warm_hits=after.cache_hits-before.cache_hits;
    if (enabled) {
        ok(warm_hits>=28,"scan bypass did not preserve hot working set");
        ok(after.direct_read_calls>300,"streaming reads did not bypass cache");
        ok(after.peak_resident_bytes<=32*4096,"scan bypass exceeded cache budget");
    } else {
        ok(warm_hits<16,"baseline CLOCK did not demonstrate scan pollution");
        ok(after.direct_read_calls==0,"disabled read-through issued direct reads");
    }
    ++passed;
}
void test_bulk_scan_direct_read(const fs::path& path) {
    auto o=opts(2);o.sequential_bypass_threshold=3;
    auto r=PagedRegion::create_new(path,2*1024*1024,o);
    std::vector<Byte> buffer(1024*1024,Byte{0xa5});
    r->read(0,buffer);
    ok(std::ranges::all_of(buffer,[](Byte b){return b==Byte{};}),"bulk scan returned nonzero sparse bytes");
    const auto st=r->statistics();
    ok(st.direct_read_bytes>1000000,"bulk read-through was not exercised");
    ok(st.direct_read_calls<10,"bulk coalescing generated too many syscalls");
    ++passed;
}
void test_scan_spill_consistency(const fs::path& path) {
    auto o=spill_opts(1,100);o.sequential_bypass_threshold=2;
    auto r=PagedRegion::create_new(path,128*4096,o);
    for (std::uint64_t i=0;i<75;++i) r->write(i*4096,bytes(4096,static_cast<unsigned>(i+1)));
    std::vector<Byte> readback(75*4096);
    r->read(0,readback);
    for (std::uint64_t i=0;i<75;++i) {
        const auto expected=bytes(4096,static_cast<unsigned>(i+1));
        ok(std::equal(expected.begin(),expected.end(),readback.begin()+static_cast<std::ptrdiff_t>(i*4096)),
           "direct scan bypassed an uncommitted spill page");
    }
    r->commit();
    ++passed;
}
void test_spill_injected_fault(const fs::path& path,PagedRegion::SpillStage fault) {
    auto o=spill_opts(1,20);
    auto r=PagedRegion::create_new(path,16*4096,o);
    const auto original=bytes(4096,43);
    r->write(0,original);r->commit();r.reset();
    o.spill_hook=[fault](PagedRegion::SpillStage stage,std::uint64_t) {
        if (stage==fault) throw std::runtime_error("synthetic spill I/O interruption");
    };
    r=PagedRegion::open_existing(path,o);
    r->write(0,bytes(4096,12));
    expect<std::runtime_error>([&]{r->write(4096,bytes(4096,19));},"spill hook did not interrupt eviction");
    expect<std::runtime_error>([&]{r->commit();},"region not closed to I/O after spill fault");
    r.reset(); r=PagedRegion::open_existing(path,spill_opts(1,20));
    equals(*r,0,original);
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_index_flush_fault(const fs::path& path) {
    auto o=spill_opts(1,10);
    constexpr std::uint64_t pages=32768+4;
    auto r=PagedRegion::create_new(path,pages*4096,o);
    r->write(0,bytes(4096,11));r->commit();r.reset();
    o.spill_hook=[](PagedRegion::SpillStage stage,std::uint64_t){
        if (stage==PagedRegion::SpillStage::before_index_flush)
            throw std::runtime_error("bitmap index flush interrupted");
    };
    r=PagedRegion::open_existing(path,o);
    r->write(0,bytes(4096,44));
    r->write(4096,bytes(4096,55));
    // Evicts index zero, stays in bitmap block zero.
    expect<std::runtime_error>([&]{r->write(32768ULL*4096,bytes(4096,66));},
                               "bitmap flush fault did not fire");
    r.reset(); r=PagedRegion::open_existing(path,spill_opts(1,10));
    equals(*r,0,bytes(4096,11));
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_read_fault(const fs::path& path) {
    auto o=spill_opts(1,10);
    auto r=PagedRegion::create_new(path,12*4096,o);
    r->write(0,bytes(4096,11));r->commit();r.reset();
    o.spill_hook=[](PagedRegion::SpillStage stage,std::uint64_t){
        if (stage==PagedRegion::SpillStage::before_page_read)
            throw std::runtime_error("synthetic read interruption");
    };
    r=PagedRegion::open_existing(path,o);
    r->write(0,bytes(4096,99));
    r->write(4096,bytes(4096,88));
    std::array<Byte,4096> buf{};
    expect<std::runtime_error>([&]{r->read(0,buf);},"expected injected spill read failure");
    r.reset();r=PagedRegion::open_existing(path,spill_opts(1,10));
    equals(*r,0,bytes(4096,11));
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
void test_wal_no_replace(const fs::path& path) {
    auto o=opts(3);
    const auto wal=fs::path(path.string()+".wal");
    o.commit_hook=[&](PagedRegion::CommitStage stage){
        if(stage==PagedRegion::CommitStage::staged) {
            std::ofstream foreign(wal,std::ios::binary);
            foreign<<"EXISTING JOURNAL MUST NEVER BE OVERWRITTEN";
            foreign.close();
        }
    };
    auto r=PagedRegion::create_new(path,3*4096,o);
    r->write(0,bytes(4096,1));
    expect<std::system_error>([&]{r->commit();},"journal publication replaced existing path");
    std::ifstream foreign(wal,std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(foreign)),std::istreambuf_iterator<char>());
    ok(text=="EXISTING JOURNAL MUST NEVER BE OVERWRITTEN", "WAL publication destroyed foreign file");
    foreign.close(); // Windows will not unlink the still-open input stream.
    r.reset();
    fs::remove(wal);
    r=PagedRegion::open_existing(path,opts(3));
    equals(*r,0,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_sparse_allocation(const fs::path& path) {
    constexpr std::uint64_t cap=128ULL*1024*1024*1024;
    auto r=PagedRegion::create_new(path,cap,spill_opts(1,10));
    r->write(0,bytes(4096,11));
    r->write(cap-4096,bytes(4096,21));
    auto tx=fs::path(path.string()+".tx.tmp");
    ok(fs::exists(tx),"spilling did not create shadow file");
    ok(fs::file_size(tx)>cap,"shadow file did not use indexed sparse offsets");
#ifndef _WIN32
    struct stat statbuf{};
    ok(::stat(tx.c_str(),&statbuf)==0,"stat private spill failed");
    ok(static_cast<std::uint64_t>(statbuf.st_blocks)*512 < 4*1024*1024,
       "shadow file is physically allocated instead of sparse");
#endif
    r->rollback();
    ok(!fs::exists(tx),"rollback failed to remove shadow file");
    ++passed;
}
#ifndef _WIN32
void test_symlink_rejection(const fs::path& path) {
    const auto target=fs::path(path.string()+".target");
    {auto r=PagedRegion::create_new(target,4096);}
    fs::create_symlink(target,path);
    expect<std::system_error>([&]{PagedRegion::open_existing(path);},
                              "symlink unexpectedly accepted for backing file");
    fs::remove(path);fs::remove(target);
    ++passed;
}
#endif
void test_spill_batch_stats(const fs::path& path,bool enabled) {
    auto o=spill_opts(16,300);
    if (!enabled) o.spill_batch_bytes=0;
    auto r=PagedRegion::create_new(path,256*4096,o);
    for (std::size_t i=0;i<256;++i) {
        std::array<Byte,4096> page{};
        page.fill(Byte((i+17)%251));
        r->write(i*4096,page);
    }
    const auto st=r->statistics();
    ok(st.dirty_pages==256,"batch spilling lost dirty page count");
    ok(st.spill_page_writes>=240,"expected most pages spilled");
    if (enabled) {
        ok(st.batched_spill_evictions>=200,"bulk dirty spill did not activate");
        ok(st.spill_write_calls<40,"dirty spill coalescing did not reduce I/O calls");
    } else {
        ok(st.batched_spill_evictions==0,"disabled dirty spill batching still activated");
        ok(st.spill_write_calls>=240,"unbatched dirty spill didn't use individual I/O calls");
    }
    r->commit(); r.reset();
    r=PagedRegion::open_existing(path,o);
    for (std::size_t i=0;i<256;++i) {
        std::array<Byte,4096> data{};
        r->read(i*4096,data);
        ok(std::ranges::all_of(data,[i](Byte b){return b==Byte((i+17)%251);}),
           "dirty spill batch wrote wrong bytes");
    }
    ++passed;
}
void test_spill_batch_fault(const fs::path& path) {
    auto o=spill_opts(16,300);
    auto r=PagedRegion::create_new(path,256*4096,o);
    r->write(0,bytes(4096,10));r->commit();r.reset();
    o.spill_hook=[](PagedRegion::SpillStage stage,std::uint64_t) {
        if (stage==PagedRegion::SpillStage::after_page_write)
            throw std::runtime_error("fault after batched private data write");
    };
    r=PagedRegion::open_existing(path,o);
    for (std::size_t i=0;i<16;++i) r->write(i*4096,bytes(4096,20));
    expect<std::runtime_error>([&]{r->write(16*4096,bytes(4096,30));},
                               "batched spill fault wasn't exercised");
    r.reset();r=PagedRegion::open_existing(path,spill_opts(16,300));
    equals(*r,0,bytes(4096,10));
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
void test_spill_nondefault_page_size(const fs::path& path,std::uint32_t page_size) {
    PagedRegion::Options o{};
    o.page_size=page_size;
    o.resident_budget=2*page_size;
    o.spill_budget_bytes=60*page_size;
    o.spill_batch_bytes=65536;
    const auto cap=static_cast<std::uint64_t>(page_size)*40+17;
    auto r=PagedRegion::create_new(path,cap,o);
    for (std::uint64_t i=0;i<40;++i) {
        std::vector<Byte> data(page_size,Byte(i%251));
        r->write(i*page_size,data);
    }
    std::array<Byte,17> tail{};tail.fill(Byte{0x7d});
    r->write(cap-17,tail);r->commit();r.reset();
    r=PagedRegion::open_existing(path,o);
    for (std::uint64_t i=0;i<40;++i)
        equals(*r,i*page_size,std::vector<Byte>(page_size,Byte(i%251)));
    std::array<Byte,17> actual{};
    r->read(cap-17,actual);
    ok(actual==tail,"nondefault page size lost tail bytes");
    ++passed;
}
#ifndef _WIN32
void test_shadow_page_corruption(const fs::path& path,bool corrupt_checksum) {
    auto o=spill_opts(1,20);
    auto r=PagedRegion::create_new(path,2048*4096,o);
    const auto baseline=bytes(4096,19);
    r->write(0,baseline);r->commit();
    r->write(0,bytes(4096,41));
    r->write(4096,bytes(4096,57));
    if (corrupt_checksum) {
        r->write(512ULL*4096,bytes(4096,27));
        r->write(513ULL*4096,bytes(4096,38));
    }
    const auto temp=fs::path(path.string()+".tx.tmp");
    ok(fs::exists(temp),"shadow file absent before integrity injection");
    {
        std::fstream f(temp,std::ios::binary|std::ios::in|std::ios::out);
        ok(f.good(),"cannot open disposable private spool for corruption test");
        // For 2048 pages: bitmap 256 B, checksum table starts at 4096,
        // data at 4096+2048*8 = 20480 bytes.
        const std::uint64_t target=corrupt_checksum?4096+2:20480+117;
        f.seekg(static_cast<std::streamoff>(target));
        char original{};
        f.get(original);
        f.seekp(static_cast<std::streamoff>(target));
        f.put(static_cast<char>(static_cast<unsigned char>(original)^0xffU));
        f.flush();
    }
    expect<std::runtime_error>([&]{r->commit();},"corrupted private spill promoted into committed WAL");
    expect<std::runtime_error>([&]{r->read(0,std::span<Byte>{});},"corruption did not fail closed");
    r.reset();r=PagedRegion::open_existing(path,o);
    equals(*r,0,baseline);
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
#endif
void test_sparse_zero_reclamation(const fs::path& path) {
    auto o=opts(100);
    auto r=PagedRegion::create_new(path,4096*100,o);
    std::vector<Byte> pattern(4096*64,Byte{0xa7});
    r->write(0,pattern);r->commit();
    const auto blocks_before=fs::file_size(path);
    ok(blocks_before==4096*100+8192,"wrong logical file length");
#ifndef _WIN32
    struct stat a{};
    ok(::stat(path.c_str(),&a)==0,"stat before zero reclaim failed");
#endif
    std::fill(pattern.begin(),pattern.end(),Byte{});
    r->write(0,pattern);r->commit();
    const auto st=r->statistics();
    r.reset();r=PagedRegion::open_existing(path,o);
    equals(*r,0,pattern);
#ifndef _WIN32
    struct stat b{};
    ok(::stat(path.c_str(),&b)==0,"stat after zero reclaim failed");
    if (st.zero_pages_punched) {
        ok(st.zero_pages_punched==64,"not all aligned zero pages reclaimed");
        ok(b.st_blocks<a.st_blocks,"zero page punch did not reduce allocated blocks");
    } else {
        ok(st.zero_punch_fallbacks>=64,"no sparse zero-page optimization or fallback counted");
    }
#endif
    ++passed;
}
void test_zero_reclaim_non_aligned_pages(const fs::path& path) {
    PagedRegion::Options o{};o.page_size=512;o.resident_budget=8*512;
    auto r=PagedRegion::create_new(path,512*20,o);
    std::array<Byte,512> data{};data.fill(Byte{0x55});
    r->write(0,data);r->commit();
    data.fill(Byte{});
    r->write(0,data);r->commit();
#ifndef _WIN32
    ok(r->statistics().zero_punch_fallbacks>=1,"sub-block zero punch should use safe write fallback");
#endif
    r.reset();r=PagedRegion::open_existing(path,o);
    std::array<Byte,512> got{};r->read(0,got);
    ok(got==data,"unaligned zero fallback lost data");
    ++passed;
}
void test_committed_snapshot_read(const fs::path& path) {
    auto r=PagedRegion::create_new(path,3*4096,spill_opts(1,10));
    const auto before=bytes(2*4096,18);
    const auto after=bytes(2*4096,44);
    r->write(0,before);
    std::vector<Byte> got(2*4096);
    r->read_committed(0,got);
    ok(std::ranges::all_of(got,[](Byte b){return b==Byte{};}),
       "read_committed exposed uncommitted data");
    r->commit();
    r->read_committed(0,got);
    ok(got==before,"committed data not published for direct reader");
    r->write(0,after);
    r->read_committed(0,got);
    ok(got==before,"committed reader saw uncommitted overwrite");
    r->read(0,got);
    ok(got==after,"regular reader did not see uncommitted overwrite");
    r->rollback();
    r->read_committed(0,got);
    ok(got==before,"committed snapshot changed during rollback");
    const auto st=r->statistics();
    ok(st.committed_read_ops==4 && st.committed_read_bytes==4*2*4096,
       "committed direct read accounting inaccurate");
    std::array<Byte,32> invalid{};invalid.fill(Byte{0x45});
    expect<std::out_of_range>([&]{r->read_committed(3*4096-16,invalid);},
                              "committed direct read accepted out-of-range access");
    ok(std::ranges::all_of(invalid,[](Byte b){return b==Byte{0x45};}),
       "invalid committed read modified caller output");
    ++passed;
}
void test_concurrent_committed_snapshots(const fs::path& path) {
    constexpr int count=500, readers=6;
    constexpr std::size_t region_size=8*4096;
    auto r=PagedRegion::create_new(path,region_size,opts(16));
    std::array<Byte,region_size> initial{};initial.fill(Byte{1});
    r->write(0,initial);r->commit();
    std::atomic<int> errors=0;
    std::vector<std::jthread> pool;
    for (int t=0;t<readers;++t) {
        pool.emplace_back([&,t] {
            try {
                std::array<Byte,region_size> got{};
                for (int n=0;n<count;++n) {
                    r->read_committed(0,got);
                    const Byte first=got[0];
                    if (first==Byte{} || !std::ranges::all_of(got,[first](Byte b){return b==first;}))
                        ++errors;
                }
                (void)t;
            } catch (...) {++errors;}
        });
    }
    std::jthread writer([&] {
        try {
            for (int gen=0;gen<30;++gen) {
                std::array<Byte,region_size> data{};data.fill(Byte((gen+2)%251));
                r->write(0,data);r->commit();
            }
        } catch (...) {++errors;}
    });
    writer.join(); pool.clear();
    ok(errors==0,"concurrent read_committed exposed partially replayed generation");
    std::array<Byte,region_size> final{};
    r->read_committed(0,final);
    ok(std::ranges::all_of(final,[](Byte b){return b==Byte{31};}),
       "concurrent commit advanced to wrong final generation");
    ok(r->generation()==31,"incorrect committed generation after concurrency test");
    ok(r->statistics().committed_read_ops==readers*count+1,
       "parallel read_committed lost atomic operation counters");
    ++passed;
}
void test_paused_publication_gate(const fs::path& path) {
    std::atomic<bool> first_page_applied=false,release_commit=false;
    auto o=opts(16);
    o.commit_hook=[&](PagedRegion::CommitStage stage) {
        if (stage==PagedRegion::CommitStage::first_page_applied) {
            first_page_applied.store(true,std::memory_order_release);
            while (!release_commit.load(std::memory_order_acquire)) std::this_thread::yield();
        }
    };
    auto r=PagedRegion::create_new(path,2*4096,o);
    r->write(0,bytes(8192,11));
    // First transaction also reaches the hook; disable it until the baseline is committed.
    release_commit=true;
    r->commit();
    release_commit=false;
    first_page_applied=false;
    r->write(0,bytes(8192,73));
    std::atomic<bool> writer_failed=false;
    std::jthread writer([&] {
        try {r->commit();}
        catch (...) {writer_failed=true;release_commit=true;}
    });
    while (!first_page_applied.load(std::memory_order_acquire) && !writer_failed)
        std::this_thread::yield();
    ok(!writer_failed,"writer failed before publication gate test");
    std::atomic<bool> reader_started=false;
    std::array<Byte,8192> snapshot{};
    std::jthread reader([&] {
        reader_started=true;
        try {r->read_committed(0,snapshot);}
        catch (...) {writer_failed=true;}
    });
    while (!reader_started.load()) std::this_thread::yield();
    release_commit=true;
    writer.join();reader.join();
    ok(!writer_failed,"read or commit failed in publication gate test");
    const auto expected=bytes(8192,73);
    ok(std::equal(snapshot.begin(),snapshot.end(),expected.begin()),
       "committed read observed partially applied multi-page WAL");
    ++passed;
}
void test_v3_wal_address_corruption(const fs::path& path) {
    auto o=opts(4);
    o.commit_hook=[](PagedRegion::CommitStage stage) {
        if (stage==PagedRegion::CommitStage::published)
            throw std::runtime_error("interrupt after durable journal publication");
    };
    auto r=PagedRegion::create_new(path,4*4096,o);
    r->write(0,bytes(4096,12));
    r->write(2*4096,bytes(4096,29));
    expect<std::runtime_error>([&]{r->commit();},"did not reach published WAL stage");
    r.reset();
    const auto journal=fs::path(path.string()+".wal");
    {
        std::fstream f(journal,std::ios::binary|std::ios::in|std::ios::out);
        ok(f.good(),"missing journal for address tamper test");
        f.seekg(5);
        char version='?';f.get(version);
        ok(version=='3',"new commit did not use index-bound WAL v3");
        // Existing record pages {0,2}. Change first index 0 -> 1;
        // this remains strictly sorted and within capacity, but its checksum
        // must reject the reassignment.
        f.seekp(64);f.put(char(1));
    }
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts(4));},
                               "WAL page index was altered without checksum rejection");
    ok(fs::exists(journal),"invalid WAL was unexpectedly discarded");
    ++passed;
}
void test_partial_journal_write_failure(const fs::path& path) {
    const auto wal=fs::path(path.string()+".wal.tmp");
    auto o=opts(2);o.test_io_chunk_bytes=257;
    int writes=0;
    o.io_hook=[&](PagedRegion::IoKind op,const fs::path& file,
                  std::uint64_t,std::size_t) {
        if (op==PagedRegion::IoKind::write && file==wal && ++writes==3)
            throw std::runtime_error("injected torn staging journal write");
    };
    auto r=PagedRegion::create_new(path,8192,o);
    r->write(0,bytes(4096,3));
    expect<std::runtime_error>([&]{r->commit();},"injected partial WAL write did not fail");
    ok(writes==3,"partial WAL fault at wrong offset");
    ok(fs::exists(wal),"partially written temporary WAL missing");
    ok(!fs::exists(fs::path(path.string()+".wal")),"partial WAL was published");
    r.reset();r=PagedRegion::open_existing(path,opts());
    equals(*r,0,std::vector<Byte>(4096));
    ok(r->generation()==0,"incomplete temporary WAL was mistaken for commit");
    ++passed;
}
void test_partial_replay_write_failure(const fs::path& path) {
    auto o=opts(2);o.test_io_chunk_bytes=257;
    bool armed=false;
    int writes=0;
    o.io_hook=[&](PagedRegion::IoKind op,const fs::path& file,
                  std::uint64_t,std::size_t) {
        if (armed && op==PagedRegion::IoKind::write && file==path && ++writes==3)
            throw std::runtime_error("injected torn committed backing replay");
    };
    auto r=PagedRegion::create_new(path,16384,o);
    const auto first=bytes(4096,19),second=bytes(4096,27);
    r->write(0,first);r->write(8192,second);
    armed=true;
    expect<std::runtime_error>([&]{r->commit();},"partial backing replay did not fail");
    ok(writes==3,"torn backing replay occurred at wrong byte chunk");
    ok(fs::exists(fs::path(path.string()+".wal")),"published WAL missing after interrupted replay");
    r.reset();r=PagedRegion::open_existing(path,opts());
    equals(*r,0,first);equals(*r,8192,second);
    ok(r->generation()==1,"partial replay recovery lost published generation");
    ++passed;
}
void test_partial_spill_write_failure(const fs::path& path) {
    auto o=spill_opts(1,8);
    o.test_io_chunk_bytes=193;
    const auto tx=fs::path(path.string()+".tx.tmp");
    int writes=0;
    o.io_hook=[&](PagedRegion::IoKind op,const fs::path& file,
                  std::uint64_t,std::size_t) {
        if (op==PagedRegion::IoKind::write && file==tx && ++writes==2)
            throw std::runtime_error("injected partial shadow-page write");
    };
    auto r=PagedRegion::create_new(path,16384,o);
    r->write(0,bytes(4096,99));
    expect<std::runtime_error>([&]{r->write(4096,bytes(4096,101));},
                               "partial spill write fault did not fire");
    ok(writes==2,"spill failure occurred at wrong IO chunk");
    r.reset();r=PagedRegion::open_existing(path,opts(1));
    equals(*r,0,std::vector<Byte>(4096));
    equals(*r,4096,std::vector<Byte>(4096));
    ++passed;
}
void test_small_io_chunks_exact_transfer(const fs::path& path) {
    auto o=opts();o.test_io_chunk_bytes=73;
    int seen=0;
    o.io_hook=[&](PagedRegion::IoKind op,const fs::path& file,
                  std::uint64_t,std::size_t transferred) {
        if (op==PagedRegion::IoKind::read && file==path) {
            ++seen;
            ok(transferred<=73,"read exceeded configured per-call I/O chunk");
        }
    };
    auto r=PagedRegion::create_new(path,8192,o);
    const auto expected=bytes(4096,21);
    r->write(0,expected);r->commit();r.reset();
    r=PagedRegion::open_existing(path,o);
    equals(*r,0,expected);
    ok(seen>=56,"short I/O chunks did not require continuation");
    ++passed;
}
void test_interrupted_wal_sync(const fs::path& path) {
    const auto wal=fs::path(path.string()+".wal.tmp");
    auto o=opts();
    o.io_hook=[&](PagedRegion::IoKind op,const fs::path& file,
                  std::uint64_t,std::size_t) {
        if (op==PagedRegion::IoKind::sync && file==wal)
            throw std::runtime_error("injected WAL fsync failure");
    };
    auto r=PagedRegion::create_new(path,8192,o);
    r->write(0,bytes(4096,14));
    expect<std::runtime_error>([&]{r->commit();},"WAL sync injection did not fire");
    r.reset();r=PagedRegion::open_existing(path,opts());
    equals(*r,0,std::vector<Byte>(4096));
    ok(r->generation()==0,"unflushed WAL wrongly committed");
    ++passed;
}
void test_concurrent_read_during_wal_staging(const fs::path& path) {
    std::atomic<bool> staged=false,release=false,reader_done=false,reader_old=false;
    auto o=opts(2);
    o.commit_hook=[&](PagedRegion::CommitStage stage) {
        if (stage==PagedRegion::CommitStage::staged) {
            staged.store(true);
            while (!release.load()) std::this_thread::yield();
        }
    };
    auto r=PagedRegion::create_new(path,8192,o);
    const auto replacement=bytes(4096,77);
    r->write(0,replacement);
    std::atomic<int> errors=0;
    std::jthread publisher([&] {try {r->commit();}catch (...) {++errors;}});
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while (!staged.load() && std::chrono::steady_clock::now()<deadline)
        std::this_thread::yield();
    if (!staged.load()) {release=true;throw std::runtime_error("WAL staging hook never reached");}
    std::jthread reader([&] {
        try {
            std::array<Byte,4096> got{};
            r->read_committed(0,got);
            reader_old=std::ranges::all_of(got,[](Byte b){return b==Byte{};});
        } catch (...) {++errors;}
        reader_done=true;
    });
    const auto read_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while (!reader_done.load() && std::chrono::steady_clock::now()<read_deadline)
        std::this_thread::yield();
    const bool completed_before_publication=reader_done.load();
    release=true;
    reader.join();publisher.join();
    ok(completed_before_publication,
       "committed reader unnecessarily waited for unrelated WAL staging");
    ok(reader_old.load() && errors==0,
       "committed reader did not observe old generation during WAL staging");
    ok(r->generation()==1,"staged concurrent publish failed");
    equals(*r,0,replacement);
    ++passed;
}
void test_full_page_overwrite_avoids_io(const fs::path& path) {
    auto o=spill_opts(2,64);
    auto r=PagedRegion::create_new(path,32*4096,o);
    for (std::size_t i=0;i<30;++i) {
        std::array<Byte,4096> content{};
        content.fill(Byte((i+1)%251));
        r->write(i*4096,content);
    }
    const auto initial=r->statistics();
    ok(initial.full_overwrite_read_avoided==30,"full overwrite did not skip thirty old-page reads");
    ok(initial.io_page_reads==0,"full overwrites read committed backing unexpectedly");
    ok(initial.dirty_pages==30,"dirty page count wrong after bypassing reads");
    // Page zero has already spilled; a full replacement must supersede it
    // without fetching its old private contents or duplicating dirty metadata.
    std::array<Byte,4096> replacement{};
    replacement.fill(Byte{0xca});
    r->write(0,replacement);
    ok(r->statistics().full_overwrite_read_avoided>=31,
       "spilled full-page overwrite performed an unnecessary load");
    ok(r->statistics().dirty_pages==30,"full spilled overwrite double-counted dirty page");
    r->commit();r.reset();
    r=PagedRegion::open_existing(path,o);
    equals(*r,0,std::vector<Byte>(4096,Byte{0xca}));
    for (std::size_t i=1;i<30;++i)
        equals(*r,i*4096,std::vector<Byte>(4096,Byte((i+1)%251)));
    // A partial write still needs the old bytes and must preserve surrounding data.
    std::array<Byte,13> small{};small.fill(Byte{0xff});
    r->write(4096+200,small);
    const auto part=r->statistics();
    ok(part.io_page_reads>=1,"partial write should load its original page");
    r->commit();r.reset();r=PagedRegion::open_existing(path,o);
    auto expected=std::vector<Byte>(4096,Byte{2});
    std::copy(small.begin(),small.end(),expected.begin()+200);
    equals(*r,4096,expected);
    ++passed;
}
void test_full_page_overwrite_control(const fs::path& path) {
    auto o=opts(1);o.avoid_read_on_full_page_write=false;
    auto r=PagedRegion::create_new(path,4096,o);
    const auto value=bytes(4096,19);
    r->write(0,value);
    ok(r->statistics().io_page_reads==1,"disabled overwrite fast path should read backing");
    ok(r->statistics().full_overwrite_read_avoided==0,"disabled overwrite path bypassed read");
    r->commit();r.reset();r=PagedRegion::open_existing(path,o);
    equals(*r,0,value);
    ++passed;
}
void test_runtime_budget_spill_reclaim(const fs::path& path) {
    auto o=spill_opts(30,64);
    o.sequential_bypass_threshold=1024;
    auto r=PagedRegion::create_new(path,48*4096,o);
    for (std::size_t i=0;i<28;++i)
        r->write(i*4096,bytes(4096,static_cast<unsigned>(i)));
    ok(r->resident_budget()==30*4096,"initial resident budget incorrect");
    r->set_resident_budget(2*4096);
    ok(r->resident_budget()==2*4096,"cache budget shrink not applied");
    ok(r->statistics().current_resident_bytes<=2*4096,"resident pages not reclaimed");
    ok(r->statistics().dirty_pages==28,"reclaim lost uncommitted dirty membership");
    for (std::size_t i=0;i<28;++i)
        equals(*r,i*4096,bytes(4096,static_cast<unsigned>(i)));
    ok(r->statistics().current_resident_bytes<=2*4096,"readback violated shrunk budget");
    r->set_resident_budget(23*4096+17);
    ok(r->resident_budget()==23*4096,"budget rounding incorrect");
    r->commit();r.reset();r=PagedRegion::open_existing(path,o);
    for (std::size_t i=0;i<28;++i)
        equals(*r,i*4096,bytes(4096,static_cast<unsigned>(i)));
    expect<std::invalid_argument>([&]{r->set_resident_budget(4095);},
                                  "invalid runtime budget accepted");
    ++passed;
}
void test_runtime_budget_failed_shrink(const fs::path& path) {
    auto o=opts(4);
    auto r=PagedRegion::create_new(path,6*4096,o);
    for (std::uint64_t i=0;i<4;++i) r->write(i*4096,bytes(4096,static_cast<unsigned>(i+2)));
    expect<std::system_error>([&]{r->set_resident_budget(4096);},
                              "shrinking dirty cache without spill should reject");
    ok(r->resident_budget()==4*4096,"failed shrink incorrectly published budget");
    for (std::uint64_t i=0;i<4;++i) equals(*r,i*4096,bytes(4096,static_cast<unsigned>(i+2)));
    r->commit();r->set_resident_budget(4096);
    ok(r->statistics().current_resident_bytes<=4096,"clean cache failed to shrink");
    ++passed;
}
void test_probation_fifo_hotset(const fs::path& path) {
    auto o=opts(128);o.sequential_bypass_threshold=1024;
    auto r=PagedRegion::create_new(path,32*1024*1024,o);
    std::array<Byte,4096> got{};
    // Pseudorandom hot working set, touched twice to enter protected CLOCK.
    for (int j=0;j<2;++j) for (std::uint64_t i=0;i<48;++i)
        r->read(((i*19)%48)*4096,got);
    // Nonsequential misses exercise the cold FIFO without triggering bypass.
    for (std::uint64_t i=48;i<3000;++i)
        r->read(((i*137)%4093+64)*4096,got);
    const auto before=r->statistics();
    for (std::uint64_t i=0;i<48;++i)
        r->read(((i*19)%48)*4096,got);
    const auto after=r->statistics();
    ok(after.cache_hits-before.cache_hits>=46,"cold FIFO polluted protected hot set");
    ok(after.probationary_evictions>100,"cold FIFO wasn't used");
    ok(after.current_resident_bytes<=128*4096,"cold FIFO exceeded resident budget");
    ++passed;
}
void overwrite_valid_header_generation(const fs::path& path,std::uint64_t generation) {
    // Header checksum matches the on-disk legacy format. This deliberately
    // models logically inconsistent but individually checksum-valid replicas.
    std::array<Byte,4096> slot{};
    std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);
    ok(f.good(),"cannot open header fixture");
    f.seekg(0);f.read(reinterpret_cast<char*>(slot.data()),slot.size());
    ok(f.gcount()==static_cast<std::streamsize>(slot.size()),"cannot read header fixture");
    for (unsigned i=0;i<8;++i) slot[24+i]=Byte((generation>>(i*8))&255ULL);
    std::uint64_t hash=14695981039346656037ULL;
    for (std::size_t i=0;i<32;++i) {hash^=std::to_integer<unsigned>(slot[i]);hash*=1099511628211ULL;}
    for (unsigned i=0;i<8;++i) slot[32+i]=Byte((hash>>(i*8))&255ULL);
    f.seekp(0);f.write(reinterpret_cast<const char*>(slot.data()),slot.size());f.flush();
    ok(f.good(),"cannot write corrupted header fixture");
}
void test_header_generation_gap(const fs::path& path) {
    auto r=PagedRegion::create_new(path,8192,opts());
    r->write(0,bytes(4096));r->commit();r.reset();
    overwrite_valid_header_generation(path,22);
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts());},
                               "implausibly divergent generation was trusted");
    ++passed;
}
void test_header_diverged_without_journal(const fs::path& path) {
    auto r=PagedRegion::create_new(path,8192,opts());
    r->write(0,bytes(4096));r->commit();r.reset();
    overwrite_valid_header_generation(path,0);
    expect<std::runtime_error>([&]{PagedRegion::open_existing(path,opts());},
                               "different committed header generations without WAL were accepted");
    ++passed;
}
void test_header_diverged_with_journal(const fs::path& path) {
    auto o=opts();
    o.commit_hook=[](PagedRegion::CommitStage stage){
        if (stage==PagedRegion::CommitStage::published)
            throw std::runtime_error("interrupt publication before replay");
    };
    auto r=PagedRegion::create_new(path,8192,o);
    const auto value=bytes(4096,11);
    r->write(0,value);
    expect<std::runtime_error>([&]{r->commit();},"published journal injection failed");
    r.reset();
    overwrite_valid_header_generation(path,1);
    auto journal=path; journal+=".wal";
    const auto original_wal=small_file_bytes(journal);
    const auto before=small_file_bytes(path);
    expect<std::runtime_error>([&]{(void)PagedRegion::open_clean_existing(path,opts());},
                               "clean open must not repair the interrupted fixture");
    ok(small_file_bytes(path)==before && small_file_bytes(journal)==original_wal,
       "clean refusal changed the backing or original WAL");
    r=PagedRegion::open_existing(path,opts());
    equals(*r,0,value);
    ok(r->generation()==1,"recovery from valid divergent header lost generation");
    r.reset();
    ok(!fs::exists(journal),"repaired workspace left its original WAL behind");
    const auto recovered=small_file_bytes(path);
    ok(recovered.size()>=8192 &&
       std::equal(recovered.begin(),recovered.begin()+4096,recovered.begin()+4096),
       "WAL was removed before both durable headers agreed");
    r=PagedRegion::open_existing(path,opts());
    equals(*r,0,value);
    ok(r->generation()==1,"ordinary fresh reopen did not retain recovered generation");
    r.reset();
    r=PagedRegion::open_clean_existing(path,opts());
    equals(*r,0,value);
    ok(r->generation()==1,"clean fresh reopen did not retain recovered generation");
    ++passed;
}
void test_replica_revalidation_read_failure(const fs::path& path) {
    auto journal=path; journal+=".wal";
    auto writer=opts();
    bool armed=false, interrupted=false;
    writer.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,std::uint64_t offset,std::size_t) {
        if (armed && kind==PagedRegion::IoKind::write && file==path && offset==4096) {
            interrupted=true;
            throw std::runtime_error("interrupt after actual first header copy");
        }
    };
    auto r=PagedRegion::create_new(path,8192,writer);
    const auto data=bytes(4096,77);
    r->write(0,data);
    armed=true;
    expect<std::runtime_error>([&]{r->commit();},"native first-copy fault did not interrupt commit");
    r.reset();
    ok(interrupted,"write did not reach the first replica checkpoint");
    const auto original_wal=small_file_bytes(journal);
    const auto torn=small_file_bytes(path);
    ok(torn.size()>=8192 &&
       !std::equal(torn.begin(),torn.begin()+4096,torn.begin()+4096),
       "interruption did not leave different header replicas");

    auto recover=opts();
    bool reached_sync=false, failed_verification=false;
    recover.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,std::uint64_t offset,std::size_t) {
        if (file!=path) return;
        if (kind==PagedRegion::IoKind::sync) reached_sync=true;
        if (reached_sync && kind==PagedRegion::IoKind::read && offset==4096) {
            failed_verification=true;
            throw std::runtime_error("abort post-flush replica revalidation");
        }
    };
    expect<std::runtime_error>([&]{(void)PagedRegion::open_existing(path,recover);},
                               "post-flush revalidation error was swallowed");
    ok(failed_verification && small_file_bytes(journal)==original_wal,
       "failed revalidation did not retain original redo journal");
    r=PagedRegion::open_existing(path,opts());
    equals(*r,0,data);
    ok(r->generation()==1,"retry with intact redo journal changed recovered generation");
    r.reset();
    ok(!fs::exists(journal),"verified retry kept redo journal");
    r=PagedRegion::open_clean_existing(path,opts());
    equals(*r,0,data);
    ok(r->generation()==1,"clean reopen failed after verified retry");
    ++passed;
}
void test_spill_randomized_state_machine(const fs::path& path) {
    constexpr std::size_t logical=256*4096+71;
    auto o=spill_opts(4,400);
    o.sequential_bypass_threshold=4;
    auto r=PagedRegion::create_new(path,logical,o);
    std::vector<Byte> durable(logical),pending(logical);
    std::uint64_t seed=0x5a771234deadbeefULL;
    if (const char* provided=std::getenv("STORAM_PROPERTY_SEED")) {
        std::size_t end=0;
        const auto parsed=std::stoull(provided,&end,0);
        if (end!=std::char_traits<char>::length(provided))
            throw std::invalid_argument("STORAM_PROPERTY_SEED is not an integer");
        seed=parsed;
    }
    std::mt19937_64 rng(seed);
    for (std::size_t step=0;step<7000;++step) {
        const auto kind=rng()%100;
        const auto offset=static_cast<std::size_t>(rng()%logical);
        const auto n=std::min<std::size_t>(1+(rng()%8192),logical-offset);
        if (kind<48) {
            std::vector<Byte> data(n);
            for (auto& b:data) b=Byte(rng()%256);
            r->write(offset,data);
            std::copy(data.begin(),data.end(),pending.begin()+static_cast<std::ptrdiff_t>(offset));
        } else if (kind<85) {
            std::vector<Byte> got(n);
            r->read(offset,got);
            ok(std::equal(got.begin(),got.end(),pending.begin()+static_cast<std::ptrdiff_t>(offset)),
               "randomized spill transaction disagreed with byte oracle");
        } else if (kind<95) {
            r->commit();durable=pending;
        } else {
            r->rollback();pending=durable;
        }
        if (step%311==0) {
            std::array<Byte,131> snap{};
            r->read_committed(offset,std::span(snap).first(std::min<std::size_t>(snap.size(),logical-offset)));
            const auto checked=std::min<std::size_t>(snap.size(),logical-offset);
            ok(std::equal(snap.begin(),snap.begin()+static_cast<std::ptrdiff_t>(checked),
                          durable.begin()+static_cast<std::ptrdiff_t>(offset)),
               "committed snapshot differed from durable oracle");
        }
    }
    r->commit();durable=pending;
    ok(r->statistics().peak_resident_bytes<=4*4096,
       "randomized stress exceeded configured resident page budget");
    r.reset();r=PagedRegion::open_existing(path,o);
    std::vector<Byte> got(logical);
    r->read_committed(0,got);
    ok(got==durable,"randomized durable state did not survive reopen");
    ++passed;
}

void test_prefetch_hit_and_budget(const fs::path& path) {
    auto o=opts(12);
    o.prefetch_pages=4;
    auto r=PagedRegion::create_new(path,64*4096,o);
    std::vector<Byte> warm(8192);
    r->read(0,warm); // A two-page sequential read schedules pages 2..5.
    r->wait_for_prefetch();
    const auto prior=r->statistics();
    ok(prior.prefetch_requests==1,"prefetch request was not scheduled");
    ok(prior.prefetch_loaded==4,"prefetch did not load four clean future pages");
    std::array<Byte,4096> next{};
    r->read(2*4096,next);
    ok(std::ranges::all_of(next,[](Byte v){return v==Byte{};}),"prefetch changed data");
    const auto now=r->statistics();
    ok(now.prefetch_useful_hits>=1,"prefetched data was not used");
    ok(now.peak_resident_bytes<=12*4096,"prefetch exceeded cache budget");
    r->set_resident_budget(4096);
    ok(r->statistics().current_resident_bytes<=4096,"shrinking cache left prefetch pages resident");
    ++passed;
}
void test_prefetch_preserves_dirty_data(const fs::path& path) {
    auto o=opts(4);
    o.prefetch_pages=8; // Explicit cap is still 4 resident pages.
    o.spill_budget_bytes=32*4096;
    auto r=PagedRegion::create_new(path,64*4096,o);
    std::vector<Byte> warm(8192);
    r->read(0,warm);
    r->wait_for_prefetch();
    const auto dirty=bytes(8*4096,21);
    r->write(0,dirty);
    std::vector<Byte> got(dirty.size());
    r->read(0,got);
    ok(got==dirty,"prefetch hid uncommitted data");
    r->commit();
    r->wait_for_prefetch();
    ok(r->statistics().peak_resident_bytes<=4*4096,"prefetch cache unbounded under spill");
    r.reset();
    r=PagedRegion::open_existing(path,o);
    r->read(0,got);
    ok(got==dirty,"prefetch/spill changes not durable");
    ++passed;
}
void test_prefetch_publication_generation_barrier(const fs::path& path) {
    std::mutex cv_mutex;
    std::condition_variable cv;
    bool reached=false, release=false;
    std::atomic<bool> committed_stage{false};
    auto o=opts(12);
    o.prefetch_pages=1;
    o.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,
                  std::uint64_t offset,std::size_t) {
        if (kind!=PagedRegion::IoKind::read || file!=path || offset!=8192+2*4096) return;
        std::unique_lock lock(cv_mutex);
        reached=true;
        cv.notify_all();
        cv.wait(lock,[&]{return release;});
    };
    o.commit_hook=[&](PagedRegion::CommitStage stage) {
        if (stage==PagedRegion::CommitStage::staged) committed_stage.store(true);
    };
    auto r=PagedRegion::create_new(path,16*4096,o);
    std::vector<Byte> warm(8192);
    r->read(0,warm);
    {
        std::unique_lock lock(cv_mutex);
        ok(cv.wait_for(lock,std::chrono::seconds(5),[&]{return reached;}),
           "prefetch worker never issued its read");
    }
    std::array<Byte,4096> replacement{};
    replacement.fill(Byte{0x4d});
    // Full overwrite avoids a backing read (the worker is still in the hook).
    r->write(2*4096,replacement);
    std::exception_ptr error;
    std::thread publisher([&] {
        try {r->commit();} catch (...) {error=std::current_exception();}
    });
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!committed_stage.load() && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    {
        std::lock_guard guard(cv_mutex);
        release=true;
    }
    cv.notify_all();
    publisher.join();
    if (error) std::rethrow_exception(error);
    ok(committed_stage.load(),"commit did not reach staging checkpoint");
    r->wait_for_prefetch();
    std::array<Byte,4096> got{};
    r->read(2*4096,got);
    ok(got==replacement,"stale prefetched data hid newer durable generation");
    ok(r->statistics().prefetch_discarded>0,"stale asynchronous read not discarded");
    ++passed;
}
void test_prefetch_failed_io_is_nonfatal(const fs::path& path) {
    auto o=opts(8);
    o.prefetch_pages=2;
    std::atomic<std::uint32_t> failures{0};
    o.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,
                  std::uint64_t offset,std::size_t) {
        if (kind==PagedRegion::IoKind::read && file==path && offset>=8192+2*4096 &&
            failures.fetch_add(1)==0)
            throw std::runtime_error("injected speculative read failure");
    };
    auto r=PagedRegion::create_new(path,64*4096,o);
    std::vector<Byte> warm(8192);
    r->read(0,warm);
    r->wait_for_prefetch();
    ok(r->statistics().prefetch_failures==1,"prefetch failure was not counted");
    const auto value=bytes(4096,41);
    r->write(2*4096,value);
    r->commit();
    equals(*r,2*4096,value);
    ++passed;
}
void test_prefetch_rollback_cancels_pending(const fs::path& path) {
    std::mutex mutex;
    std::condition_variable cv;
    bool paused=false, resume=false;
    auto o=opts(8);
    o.prefetch_pages=2;
    o.io_hook=[&](PagedRegion::IoKind kind,const fs::path& file,
                  std::uint64_t offset,std::size_t) {
        if (kind!=PagedRegion::IoKind::read || file!=path || offset!=8192+2*4096) return;
        std::unique_lock guard(mutex);
        paused=true;
        cv.notify_all();
        cv.wait(guard,[&]{return resume;});
    };
    auto r=PagedRegion::create_new(path,32*4096,o);
    std::vector<Byte> trigger(8192);
    r->read(0,trigger);
    {
        std::unique_lock guard(mutex);
        ok(cv.wait_for(guard,std::chrono::seconds(5),[&]{return paused;}),
           "rollback cancellation missed speculative read");
    }
    r->rollback();
    {
        std::lock_guard guard(mutex);
        resume=true;
    }
    cv.notify_all();
    r->wait_for_prefetch();
    const auto st=r->statistics();
    ok(st.prefetch_loaded==0,"prefetch repopulated cache after rollback cancellation");
    ok(st.prefetch_discarded>0,"rollback failed to cancel in-flight prefetch");
    ok(st.prefetch_page_reads==1,"canceled request started another speculative read");
    r->read(8192+2*4096,trigger);
    ok(std::ranges::all_of(trigger,[](Byte b){return b==Byte{};}),
       "rollback cancellation changed committed bytes");
    ++passed;
}
void test_prefetch_invalid_configuration(const fs::path& path) {
    auto o=opts(8);
    o.prefetch_pages=17;
    expect<std::invalid_argument>([&]{PagedRegion::create_new(path,64*4096,o);},
                                  "unbounded prefetch depth accepted");
    ok(!fs::exists(path),"invalid prefetch configuration created backing file");
    ++passed;
}
}
int main() {
    try {
        Sandbox s;
        test_basics(s.root/"basics.stor");
        test_memory_pressure(s.root/"pressure.stor");
        test_no_spill_rejected_write_preserves_prior(s.root/"pressure-rejected-prefix.stor",false);
        test_no_spill_rejected_write_preserves_prior(s.root/"pressure-rejected-zero-prefix.stor",true);
        test_no_spill_write_overlap_exact_fit(s.root/"pressure-exact-overlap.stor");
        test_rollback_and_restart(s.root/"rollback.stor");
        test_random_model(s.root/"random.stor");
        test_staged_failure(s.root/"staged.stor");
        test_clean_open_preserves_pending(s.root/"clean-staged.stor",PagedRegion::CommitStage::staged);
        test_clean_open_preserves_pending(s.root/"clean-published.stor",PagedRegion::CommitStage::published);
        test_clean_open_refuses_any_sidecar(s.root/"clean-sidecars.stor");
        test_published_recovery(s.root/"published.stor",PagedRegion::CommitStage::published);
        test_published_recovery(s.root/"partial.stor",PagedRegion::CommitStage::first_page_applied);
        test_published_recovery(s.root/"synced.stor",PagedRegion::CommitStage::data_synced);
        test_corrupt_wal(s.root/"bad-wal.stor");
        test_corrupt_headers(s.root/"bad-header.stor");
        test_conflicting_stale_header_geometry(s.root/"conflicting-stale-header.stor");
        test_concurrency(s.root/"threads.stor");
        test_shared_page_atomicity(s.root/"shared-page.stor");
        test_invalid_format_and_options(s.root/"invalid-format.stor");
        test_header_replica_survival(s.root/"header-replica.stor");
        test_large_sparse(s.root/"4GiB.stor",4ULL*1024*1024*1024);
        test_large_sparse(s.root/"16GiB.stor",16ULL*1024*1024*1024);
        test_large_sparse(s.root/"32GiB.stor",32ULL*1024*1024*1024);
        test_large_sparse(s.root/"64GiB.stor",64ULL*1024*1024*1024);
        test_large_sparse(s.root/"128GiB.stor",128ULL*1024*1024*1024);
        test_uncommitted_no_disk_rewrite(s.root/"uncommitted.stor");
        test_spill_large_transaction(s.root/"large-txn.stor");
        test_spill_overwrites(s.root/"spill-overwrite.stor");
        test_spill_rollback(s.root/"spill-rollback.stor");
        test_spill_abandon(s.root/"spill-abandon.stor");
        test_spill_budget_failure(s.root/"spill-full.stor");
        test_spill_recovery(s.root/"spill-staged.stor",PagedRegion::CommitStage::staged);
        test_spill_recovery(s.root/"spill-published.stor",PagedRegion::CommitStage::published);
        test_spill_recovery(s.root/"spill-partial.stor",PagedRegion::CommitStage::first_page_applied);
        test_spill_recovery(s.root/"spill-synced.stor",PagedRegion::CommitStage::data_synced);
        test_spill_sparse_tail(s.root/"spill-128GiB.stor");
        test_spill_threaded(s.root/"spill-parallel.stor");
        test_scan_bypass_retains_hot_pages(s.root/"scan-clock.stor",false);
        test_scan_bypass_retains_hot_pages(s.root/"scan-bypass.stor",true);
        test_bulk_scan_direct_read(s.root/"bulk-scan.stor");
        test_scan_spill_consistency(s.root/"scan-spill.stor");
        test_spill_injected_fault(s.root/"spill-write-before.stor",PagedRegion::SpillStage::before_page_write);
        test_spill_injected_fault(s.root/"spill-write-after.stor",PagedRegion::SpillStage::after_page_write);
        test_spill_index_flush_fault(s.root/"spill-index-fault.stor");
        test_spill_read_fault(s.root/"spill-read-fault.stor");
        test_wal_no_replace(s.root/"wal-no-replace.stor");
        test_spill_sparse_allocation(s.root/"spill-sparse.stor");
        test_spill_batch_stats(s.root/"spill-batched.stor",true);
        test_spill_batch_stats(s.root/"spill-unbatched.stor",false);
        test_spill_batch_fault(s.root/"spill-batch-fault.stor");
        test_spill_nondefault_page_size(s.root/"page-512.stor",512);
        test_spill_nondefault_page_size(s.root/"page-65536.stor",65536);
        test_sparse_zero_reclamation(s.root/"zero-reclaim.stor");
        test_zero_reclaim_non_aligned_pages(s.root/"zero-fallback.stor");
        test_committed_snapshot_read(s.root/"committed-read.stor");
        test_concurrent_committed_snapshots(s.root/"committed-parallel.stor");
        test_paused_publication_gate(s.root/"publication-gate.stor");
        test_v3_wal_address_corruption(s.root/"wal-index-v3.stor");
        test_partial_journal_write_failure(s.root/"partial-wal-write.stor");
        test_partial_replay_write_failure(s.root/"partial-replay-write.stor");
        test_partial_spill_write_failure(s.root/"partial-spill-write.stor");
        test_small_io_chunks_exact_transfer(s.root/"short-io.stor");
        test_interrupted_wal_sync(s.root/"wal-sync-fail.stor");
        test_concurrent_read_during_wal_staging(s.root/"staging-parallel.stor");
        test_full_page_overwrite_avoids_io(s.root/"overwrite-avoid.stor");
        test_full_page_overwrite_control(s.root/"overwrite-control.stor");
        test_runtime_budget_spill_reclaim(s.root/"budget-shrink.stor");
        test_runtime_budget_failed_shrink(s.root/"budget-failed-shrink.stor");
        test_probation_fifo_hotset(s.root/"probation-fifo.stor");
        test_header_generation_gap(s.root/"header-gen-gap.stor");
        test_header_diverged_without_journal(s.root/"header-no-journal.stor");
        test_header_diverged_with_journal(s.root/"header-wal.stor");
        test_replica_revalidation_read_failure(s.root/"header-wal-verify-read.stor");
        test_spill_randomized_state_machine(s.root/"spill-property.stor");
        test_prefetch_hit_and_budget(s.root/"prefetch-hit.stor");
        test_prefetch_preserves_dirty_data(s.root/"prefetch-spill.stor");
        test_prefetch_publication_generation_barrier(s.root/"prefetch-publication.stor");
        test_prefetch_failed_io_is_nonfatal(s.root/"prefetch-failed-io.stor");
        test_prefetch_invalid_configuration(s.root/"prefetch-options.stor");
        test_prefetch_rollback_cancels_pending(s.root/"prefetch-cancel.stor");
#ifndef _WIN32
        test_symlink_rejection(s.root/"symlink.stor");
        test_shadow_page_corruption(s.root/"corrupt-shadow-data.stor",false);
        test_shadow_page_corruption(s.root/"corrupt-shadow-index.stor",true);
#endif
        std::cout<<"PASS: "<<passed<<" native paged-region test groups\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<"FAIL after "<<passed<<" test groups: "<<e.what()<<'\n';
        return 1;
    }
}
