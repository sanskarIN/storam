#include "region16_writer_lock.hpp"
#include "region16.hpp"
#include "region16_bounded_io.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace storam::prototype;
using namespace storam::prototype::bounded_io;
namespace fs=std::filesystem;
using Bytes=std::vector<std::byte>;
using Digest=std::array<std::byte,32>;
using Page=std::array<std::byte,page_size>;
using Pages=std::map<std::uint64_t,Page>;
constexpr std::uint64_t cap=16*gib;
constexpr std::size_t per_segment=segment_size/page_size;
constexpr std::size_t num_segments=cap/segment_size;
constexpr std::size_t max_pack=96+per_segment*(8+page_size);
constexpr std::size_t manifest_size=72+16*num_segments;
constexpr std::uint64_t manifest_tag=0x324e414d, pack_tag=0x314b4350;
struct SegmentRef { std::uint64_t high_water{}; bool present{}; };
using Manifest=std::array<SegmentRef,num_segments>;
void require(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }

struct Handle {
    HANDLE value=INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE h):value(h){}
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    ~Handle(){if(value!=INVALID_HANDLE_VALUE) CloseHandle(value);}
};
struct Alg { BCRYPT_ALG_HANDLE h{}; ~Alg(){if(h) BCryptCloseAlgorithmProvider(h,0);} };
struct Hash { BCRYPT_HASH_HANDLE h{}; ~Hash(){if(h) BCryptDestroyHash(h);} };
[[noreturn]] void fail_win32(const char* operation) {
    const auto error=GetLastError();
    throw std::system_error(static_cast<int>(error),std::system_category(),operation);
}
Digest sha256(std::span<const std::byte> bytes){
    Alg alg;
    require(BCryptOpenAlgorithmProvider(&alg.h,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0,"CNG open");
    DWORD n{},used{};
    require(BCryptGetProperty(alg.h,BCRYPT_OBJECT_LENGTH,reinterpret_cast<PUCHAR>(&n),sizeof(n),&used,0)>=0 &&
        used==sizeof(n)&&n>0&&n<65536,"CNG state size");
    std::vector<UCHAR> state(n);
    Hash hash;
    require(BCryptCreateHash(alg.h,&hash.h,state.data(),n,nullptr,0,0)>=0,"CNG create");
    require(BCryptHashData(hash.h,reinterpret_cast<PUCHAR>(const_cast<std::byte*>(bytes.data())),
        static_cast<ULONG>(bytes.size()),0)>=0,"CNG update");
    Digest digest{};
    require(BCryptFinishHash(hash.h,reinterpret_cast<PUCHAR>(digest.data()),
        static_cast<ULONG>(digest.size()),0)>=0,"CNG finish");
    return digest;
}
void append_u64(Bytes& b,std::uint64_t v) {
    for(unsigned i=0;i<8;++i) b.push_back(std::byte((v>>(i*8))&255));
}
std::uint64_t from_u64(std::span<const std::byte> b) {
    require(b.size()==8,"invalid u64 block");
    std::uint64_t v{};
    for(unsigned i=0;i<8;++i) v|=std::to_integer<std::uint64_t>(b[i])<<(i*8);
    return v;
}
bool zero(const Page& p) {
    return std::all_of(p.begin(),p.end(),[](std::byte v){return v==std::byte{};});
}
Bytes framed(RegionIdentity identity,std::uint64_t tag) {
    const auto head=encode_region(identity);
    Bytes b(head.begin(),head.end());
    append_u64(b,tag);
    return b;
}
void seal(Bytes& b) {
    const auto sum=sha256(b);
    b.insert(b.end(),sum.begin(),sum.end());
}
void verify_frame(RegionIdentity identity,std::span<const std::byte> b,std::uint64_t tag) {
    require(b.size()>=72,"bad framing");
    static_cast<void>(decode_region(b.first(32),identity));
    require(from_u64(b.subspan(32,8))==tag,"wrong record type");
    const auto sum=sha256(b.first(b.size()-32));
    require(std::equal(sum.begin(),sum.end(),b.end()-32),"record SHA-256 mismatch");
}
Bytes make_manifest(RegionIdentity identity,const Manifest& m) {
    auto b=framed(identity,manifest_tag);
    for(const auto& r:m) { append_u64(b,r.high_water); append_u64(b,r.present?1:0); }
    seal(b);
    return b;
}
Manifest parse_manifest(RegionIdentity identity,std::span<const std::byte> b) {
    require(b.size()==manifest_size,"manifest size");
    verify_frame(identity,b,manifest_tag);
    Manifest m{};
    for(std::size_t i=0;i<m.size();++i) {
        const auto generation=from_u64(b.subspan(40+16*i,8));
        const auto state=from_u64(b.subspan(48+16*i,8));
        require(state<=1&&(state==0||generation!=0),"invalid manifest segment state");
        m[i]=SegmentRef{generation,state==1};
    }
    return m;
}
Bytes make_pack(RegionIdentity identity,std::uint64_t segment,std::uint64_t generation,const Pages& pages) {
    require(!pages.empty()&&pages.size()<=per_segment&&segment<num_segments&&generation,"bad pack fields");
    auto b=framed(identity,pack_tag);
    b.reserve(96+pages.size()*(8+page_size));
    append_u64(b,segment);
    append_u64(b,generation);
    append_u64(b,pages.size());
    for(const auto& [index,page]:pages) {
        require(index<per_segment&&!zero(page),"noncanonical page");
        append_u64(b,index);
        b.insert(b.end(),page.begin(),page.end());
    }
    seal(b);
    return b;
}
Pages parse_pack(RegionIdentity identity,std::uint64_t segment,std::uint64_t generation,
                 std::span<const std::byte> b) {
    require(b.size()>=96&&b.size()<=max_pack,"pack size");
    verify_frame(identity,b,pack_tag);
    require(from_u64(b.subspan(40,8))==segment&&from_u64(b.subspan(48,8))==generation,
        "pack identity mismatch");
    const auto count=from_u64(b.subspan(56,8));
    require(count>0&&count<=per_segment&&b.size()==96+count*(8+page_size),"pack framing");
    Pages pages;
    std::uint64_t last{};
    for(std::size_t i=0;i<count;++i) {
        const auto row=b.subspan(64+i*(8+page_size),8+page_size);
        const auto index=from_u64(row.first(8));
        require(index<per_segment&&(i==0||index>last),"pack page ordering/range");
        Page p{};
        std::copy(row.begin()+8,row.end(),p.begin());
        require(!zero(p),"all-zero page is not canonical");
        pages.emplace(index,p);
        last=index;
    }
    return pages;
}
fs::path pack_path(const fs::path& manifest,std::uint64_t segment,std::uint64_t generation) {
    auto p=manifest;
    p+=L".seg"+std::to_wstring(segment)+L".gen"+std::to_wstring(generation);
    return p;
}
Bytes read_snapshot(const fs::path& file,std::size_t maximum,std::size_t minimum=72) {
    Handle fd(CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(fd.value==INVALID_HANDLE_VALUE) fail_win32("could not open snapshot");
    BY_HANDLE_FILE_INFORMATION attributes{};
    FILE_STANDARD_INFO size{};
    // Query the same no-follow handle; exFAT can reject FileAttributeTagInfo.
    if(GetFileInformationByHandle(fd.value,&attributes)==0)
        fail_win32("could not query snapshot attributes");
    require((attributes.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)==0,"unexpected reparse point");
    if(GetFileInformationByHandleEx(fd.value,FileStandardInfo,&size,sizeof(size))==0)
        fail_win32("could not query snapshot size");
    require(!size.Directory&&size.EndOfFile.QuadPart>=static_cast<LONGLONG>(minimum)&&
        size.EndOfFile.QuadPart<=static_cast<LONGLONG>(maximum),
        "snapshot file size/type");
    Bytes raw(static_cast<std::size_t>(size.EndOfFile.QuadPart));
    transfer_exact_bounded(std::span<std::byte>(raw),[&](auto chunk) {
        DWORD got{};
        if(ReadFile(fd.value,chunk.data(),static_cast<DWORD>(chunk.size()),&got,nullptr)==0)
            fail_win32("snapshot read failed");
        return static_cast<std::size_t>(got);
    });
    return raw;
}
void guard_disk(const fs::path& file,std::uint64_t bytes) {
    const auto dir=file.parent_path();
    // The CLI requires a freshly created plain local directory controlled by
    // the caller. Single writer and no external edits are part of the contract.
    const auto root=dir.root_path();
    const auto drive=GetDriveTypeW(root.c_str());
    require(drive==DRIVE_FIXED||drive==DRIVE_REMOVABLE,"local fixed/removable volume only");
    DWORD sectors{},bps{},unused{},all{};
    ULARGE_INTEGER free{};
    require(GetDiskFreeSpaceW(root.c_str(),&sectors,&bps,&unused,&all)!=0&&
        GetDiskFreeSpaceExW(dir.c_str(),&free,nullptr,nullptr)!=0,"disk admission query failed");
    const auto unit=static_cast<std::uint64_t>(sectors)*bps;
    constexpr std::uint64_t reserve=64ULL<<20;
    require(stage_fits(bytes,1,unit,unit,reserve,free.QuadPart,std::numeric_limits<std::uint64_t>::max()),"stage admission refused");
}
void write_stage(HANDLE fd,std::span<const std::byte> bytes) {
    transfer_exact_bounded(bytes,[&](auto chunk) {
        DWORD wrote{};
        if(WriteFile(fd,chunk.data(),static_cast<DWORD>(chunk.size()),&wrote,nullptr)==0)
            fail_win32("stage write failed");
        return static_cast<std::size_t>(wrote);
    });
}
template<class WriteContents>
void install_generated(const fs::path& file,std::uint64_t bytes,bool replace,WriteContents write_contents) {
    guard_disk(file,bytes);
    // Only authoritative manifest replacements get a fresh slot. Creation,
    // immutable packs and export keep the original exclusive stage.
    const auto staging=replace
        ? choose_manifest_stage(file,snapshot_path_occupied)
        : snapshot_staging_path(file);
    bool own=false;
    try {
        {
            Handle fd(CreateFileW(staging.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL,nullptr));
            require(fd.value!=INVALID_HANDLE_VALUE,"staging path occupied or unavailable");
            own=true;
            write_contents(fd.value);
            require(FlushFileBuffers(fd.value)!=0,"stage flush failed");
        }
        const DWORD flags=MOVEFILE_WRITE_THROUGH|(replace?MOVEFILE_REPLACE_EXISTING:0);
        require(MoveFileExW(staging.c_str(),file.c_str(),flags)!=0,
            "snapshot install failed (already exists, sharing, or volume failure)");
        own=false;
    } catch(...) {
        if(own) DeleteFileW(staging.c_str()); // this invocation's exclusive file
        throw;
    }
}
void install(const fs::path& file,const Bytes& bytes,bool replace) {
    install_generated(file,bytes.size(),replace,[&](HANDLE fd) {
        write_stage(fd,std::span<const std::byte>(bytes));
    });
}
std::uint64_t decimal(std::wstring_view s) {
    std::uint64_t n{};
    require(!s.empty(),"numeric argument missing");
    for(const auto c:s) {
        require(c>=L'0'&&c<=L'9',"invalid decimal argument");
        const auto digit=static_cast<std::uint64_t>(c-L'0');
        require(n<=(std::numeric_limits<std::uint64_t>::max()-digit)/10,"numeric overflow");
        n=10*n+digit;
    }
    return n;
}
Bytes unhex(std::wstring_view s) {
    auto nibble=[](wchar_t c) -> unsigned {
        if(c>=L'0'&&c<=L'9') return static_cast<unsigned>(c-L'0');
        if(c>=L'a'&&c<=L'f') return static_cast<unsigned>(c-L'a'+10);
        if(c>=L'A'&&c<=L'F') return static_cast<unsigned>(c-L'A'+10);
        throw std::runtime_error("invalid hex");
    };
    require(!s.empty()&&s.size()%2==0&&s.size()<=128,"set accepts 1..64 hex bytes");
    Bytes b;
    for(std::size_t i=0;i<s.size();i+=2)b.push_back(std::byte{static_cast<unsigned char>(16*nibble(s[i])+nibble(s[i+1]))});
    return b;
}
void range(std::uint64_t offset,std::uint64_t n) {
    require(n>0&&n<=64&&offset<=cap&&n<=cap-offset,"byte range outside demo or 64-byte operation limit");
}
Pages load_segment(RegionIdentity identity,const fs::path& file,const Manifest& m,std::uint64_t segment) {
    const auto& r=m[segment];
    if(!r.present) return {};
    try {
        const auto raw=read_snapshot(pack_path(file,segment,r.high_water),max_pack);
        return parse_pack(identity,segment,r.high_water,raw);
    } catch(const std::exception& error) {
        throw std::runtime_error(backing_context(segment,r.high_water,error.what()));
    }
}
void read_segment_into(RegionIdentity identity,const fs::path& file,const Manifest& m,
                       std::uint64_t segment,std::uint64_t within,std::span<std::byte> output) {
    const auto& r=m[segment];
    if(!r.present) {
        std::fill(output.begin(),output.end(),std::byte{});
        return;
    }
    try {
        const auto raw=read_snapshot(pack_path(file,segment,r.high_water),max_pack);
        verify_frame(identity,raw,pack_tag);
        copy_pack_range_verified(raw,segment,r.high_water,within,output);
    } catch(const std::exception& error) {
        throw std::runtime_error(backing_context(segment,r.high_water,error.what()));
    }
}
// Operate on one page span per lookup, preserving untouched bytes. A request
// that leaves all bytes equal must not produce a new pack or manifest revision.
bool overwrite_pages(Pages& pages,std::uint64_t within,std::span<const std::byte> input) {
    require(within<=segment_size&&input.size()<=segment_size-within,"pack write range");
    bool changed=false;
    while(!input.empty()) {
        const auto slot=static_cast<std::size_t>(within%page_size);
        const auto step=std::min<std::size_t>(page_size-slot,input.size());
        const auto index=within/page_size;
        const auto piece=input.first(step);
        auto it=pages.lower_bound(index);
        if(it==pages.end()||it->first!=index) {
            if(std::any_of(piece.begin(),piece.end(),[](std::byte b){return b!=std::byte{};})) {
                Page page{};
                std::copy(piece.begin(),piece.end(),page.begin()+static_cast<std::ptrdiff_t>(slot));
                pages.emplace_hint(it,index,std::move(page));
                changed=true;
            }
        } else {
            auto page=std::span<std::byte>(it->second).subspan(slot,step);
            if(!std::equal(piece.begin(),piece.end(),page.begin())) {
                std::copy(piece.begin(),piece.end(),page.begin());
                if(zero(it->second)) pages.erase(it);
                changed=true;
            }
        }
        within+=step;
        input=input.subspan(step);
    }
    return changed;
}

// Fully verify touched packs before returning data. The export command
// defers exclusive installation until this complete bounded buffer exists.
Bytes read_span(RegionIdentity identity,const fs::path& file,const Manifest& m,
                std::uint64_t offset,std::uint64_t length) {
    require(length>0&&length<=segment_size&&offset<=cap&&length<=cap-offset,"read range");
    Bytes dest(static_cast<std::size_t>(length));
    auto out=std::span<std::byte>(dest);
    for(std::uint64_t pos=offset;!out.empty();) {
        const auto segment=pos/segment_size;
        auto within=pos%segment_size;
        const auto past=std::min<std::uint64_t>(segment_size-within,out.size());
        auto piece=out.first(static_cast<std::size_t>(past));
        read_segment_into(identity,file,m,segment,within,piece);
        pos+=past;
        out=out.subspan(static_cast<std::size_t>(past));
    }
    return dest;
}
// Stream one slice per touched segment from a single parsed manifest. Packs
// are immutable and retained; the same pack is not reopened for sub-chunks.
// Only the private stage is visible until every touched pack has been verified.
void export_range(RegionIdentity identity,const fs::path& file,const Manifest& m,
                  std::uint64_t offset,std::uint64_t length,const fs::path& destination) {
    require(length>0&&offset<=cap&&length<=cap-offset,"export range outside region");
    // This check avoids spending time/space on a known collision. The final
    // no-replace MoveFileExW (not this observation) is the publication guard.
    require(!snapshot_path_occupied(destination),"export destination already exists or is unavailable");
    install_generated(destination,length,false,[&](HANDLE fd) {
        Bytes buffer(static_cast<std::size_t>(std::min<std::uint64_t>(segment_size,length)));
        for(auto pos=offset,remaining=length;remaining>0;) {
            const auto within=pos%segment_size;
            const auto taking=std::min<std::uint64_t>(segment_size-within,remaining);
            auto piece=std::span<std::byte>(buffer).first(static_cast<std::size_t>(taking));
            read_segment_into(identity,file,m,pos/segment_size,within,piece);
            write_stage(fd,piece);
            pos+=taking;
            remaining-=taking;
        }
    });
}
std::uint64_t new_identity() {
    std::uint64_t id{};
    for(int i=0;i<4&&!id;++i)
        require(BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(&id),static_cast<ULONG>(sizeof(id)),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG)>=0,"CNG identity generation failed");
    require(id!=0,"CNG returned four zero identities");
    return id;
}
int wmain(int argc,wchar_t** argv) try {
    require(argc==4||argc==6||argc==7,"usage: region16 (create|info) FILE ID; region16 (read|set|import) FILE ID OFFSET COUNT_HEX_OR_INPUT; region16 (export|export-range) FILE ID OFFSET COUNT OUT");
    const std::wstring_view op=argv[1];
    require((argc==4&&(op==L"info"||op==L"create"))||(argc==6&&(op==L"read"||op==L"set"||op==L"import"))||(argc==7&&(op==L"export"||op==L"export-range")),"unknown operation");
    const std::wstring_view id_arg=argv[3];
    RegionIdentity identity{cap,op==L"create"&&id_arg==L"auto"?new_identity():decimal(id_arg)};
    validate(identity);
    const auto file=fs::absolute(argv[2]).lexically_normal();
    require(file.has_filename(),"manifest filename required");
    if(op==L"create"){
        install(file,make_manifest(identity,{}),false);
        std::cout<<"created id="<<identity.id<<" logical_bytes="<<cap<<" segment_bytes="<<segment_size<<'\n';
        return 0;
    }
    const auto writing=op==L"set"||op==L"import";
    auto lock=writing?std::make_unique<storam::prototype::WriterLock>(file):nullptr;
    auto m=parse_manifest(identity,read_snapshot(file,manifest_size));
    if(op==L"info") {
        const auto n=std::count_if(m.begin(),m.end(),[](const SegmentRef& r){return r.present;});
        std::cout<<"logical_bytes="<<cap<<" materialized_segments="<<n
          <<" segment_capacity="<<num_segments
          <<" materialized_page_capacity="<<num_segments*per_segment<<'\n';
        return 0;
    }
    const auto offset=decimal(argv[4]);
    if(op==L"export-range"){
        const auto n=decimal(argv[5]);
        const auto destination=fs::absolute(argv[6]).lexically_normal();
        require(destination.has_filename(),"export output filename required");
        export_range(identity,file,m,offset,n,destination);
        std::cout<<"exported_bytes="<<n<<'\n';
        return 0;
    }
    if(op==L"read"||op==L"export"){
        const auto n=decimal(argv[5]);
        if(op==L"read") range(offset,n);
        const auto output=read_span(identity,file,m,offset,n);
        if(op==L"export"){
            const auto destination=fs::absolute(argv[6]).lexically_normal();
            require(destination.has_filename(),"export output filename required");
            install(destination,output,false);
            std::cout<<"exported_bytes="<<output.size()<<'\n';
            return 0;
        }
        constexpr std::string_view hex="0123456789abcdef";
        for(auto b:output) {
            const auto v=std::to_integer<unsigned>(b);
            std::cout<<hex[v/16]<<hex[v%16];
        }
        std::cout<<'\n';
    } else {
        const auto data=op==L"import"?read_snapshot(fs::path(argv[5]),segment_size,1):unhex(argv[5]);
        require(offset<=cap&&data.size()<=cap-offset,"write range outside 16 GiB");
        std::vector<fs::path> new_packs;
        bool changed=false;
        auto change=[&](std::uint64_t segment,std::size_t begin,std::size_t end) {
            auto pages=load_segment(identity,file,m,segment);
            auto piece=std::span<const std::byte>(data).subspan(begin,end-begin);
            if(!overwrite_pages(pages,(offset+begin)%segment_size,piece)) return;
            changed=true;
            if(pages.empty()) {m[segment].present=false;return;}
            // Retain high-water across holes; neither final nor staged orphans are used.
            const auto next=next_pack_generation(m[segment].high_water,[&](auto generation) {
                return pack_generation_occupied(pack_path(file,segment,generation));
            });
            const auto pack=pack_path(file,segment,next);
            // Stash the path before creating it so rollback needs no new allocation.
            new_packs.push_back(pack);
            try { install(pack,make_pack(identity,segment,next,pages),false); }
            catch (...) { new_packs.pop_back(); throw; }
            m[segment]=SegmentRef{next,true};
        };
        new_packs.reserve(2);
        try {
            const auto first=offset/segment_size;
            const auto until=static_cast<std::size_t>(std::min<std::uint64_t>(segment_size-offset%segment_size,data.size()));
            change(first,0,until);
            if(until<data.size()) change(first+1,until,data.size());
            if(changed) install(file,make_manifest(identity,m),true);
        } catch (...) {
            for(const auto& p:new_packs) DeleteFileW(p.c_str()); // only this failed invocation's packs
            throw;
        }
        std::cout<<"wrote_bytes="<<data.size()<<'\n';
    }
    return 0;
} catch(const std::exception& e) {
    std::cerr<<"region16: "<<e.what()<<'\n';
    return 1;
}
