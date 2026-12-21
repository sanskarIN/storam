#include "storam/paged_region.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <condition_variable>
#include <cerrno>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace storam {
namespace {
using IoKind=PagedRegion::IoKind;
using IoHook=std::function<void(IoKind,const std::filesystem::path&,
                               std::uint64_t,std::size_t)>;
constexpr std::uint64_t data_start = 8192;
constexpr std::uint64_t header_slot_size = 4096;
constexpr std::uint64_t wal_header_size = 64;
constexpr std::uint64_t wal_record_header_size = 16;
constexpr std::array<std::byte, 8> disk_magic{
    std::byte{'S'}, std::byte{'T'}, std::byte{'O'}, std::byte{'R'},
    std::byte{'A'}, std::byte{'M'}, std::byte{'2'}, std::byte{0}};
constexpr std::array<std::byte, 8> wal_magic_v2{
    std::byte{'S'}, std::byte{'T'}, std::byte{'W'}, std::byte{'A'},
    std::byte{'L'}, std::byte{'2'}, std::byte{0}, std::byte{0}};
constexpr std::array<std::byte, 8> wal_magic_v3{
    std::byte{'S'}, std::byte{'T'}, std::byte{'W'}, std::byte{'A'},
    std::byte{'L'}, std::byte{'3'}, std::byte{0}, std::byte{0}};

[[noreturn]] void io_error(const char* op, int error) {
    throw std::system_error(error, std::system_category(), op);
}
[[noreturn]] void invalid(const char* reason) { throw std::runtime_error(reason); }
#ifdef _WIN32
void require_sparse_volume(const std::filesystem::path& path) {
    // Query the actual parent directory's volume, not just its drive letter.
    // A mounted directory or junction may reside on a different volume.
    const auto parent = std::filesystem::absolute(path).parent_path();
    const auto directory = CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE)
        io_error("open PagedRegion parent directory", static_cast<int>(GetLastError()));
    DWORD flags{};
    const auto ok = GetVolumeInformationByHandleW(directory, nullptr, 0, nullptr,
        nullptr, &flags, nullptr, 0);
    const auto error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(directory);
    if (!ok) io_error("query PagedRegion volume", static_cast<int>(error));
    if (!(flags & FILE_SUPPORTS_SPARSE_FILES))
        throw std::invalid_argument("PagedRegion requires a volume that supports sparse files");
}
#endif
void validate_path(const std::filesystem::path& p) {
    const auto& n = p.native();
    if (n.empty() || n.find(std::filesystem::path::value_type{}) != n.npos)
        throw std::invalid_argument("empty or NUL-containing Storam path");
#ifdef _WIN32
    auto s = n;
    std::replace(s.begin(), s.end(), L'/', L'\\');
    if (s.starts_with(LR"(\\.\)") || s.starts_with(LR"(\\?\)"))
        throw std::invalid_argument("Windows device paths not permitted");
#endif
}
void validate_options(std::uint64_t cap, const PagedRegion::Options& o) {
    if (cap == 0 || cap > PagedRegion::max_capacity)
        throw std::invalid_argument("logical capacity outside 1..128 GiB");
    if (o.page_size < 512 || o.page_size > 65536 || (o.page_size & (o.page_size - 1)))
        throw std::invalid_argument("page_size must be power of two 512..65536");
    if (o.prefetch_pages > 16)
        throw std::invalid_argument("prefetch_pages must be 0..16");
    if (o.sequential_bypass_threshold &&
        (o.sequential_bypass_threshold<2 || o.sequential_bypass_threshold>1024))
        throw std::invalid_argument("sequential bypass threshold must be 0 or 2..1024");
    if (o.spill_budget_bytes && o.spill_budget_bytes < o.page_size)
        throw std::invalid_argument("spill budget smaller than one page");
    if (o.resident_budget < o.page_size || o.resident_budget / o.page_size == 0)
        throw std::invalid_argument("resident budget smaller than one page");
}
void check_range(std::uint64_t cap, std::uint64_t offset, std::size_t count) {
    if (offset > cap || count > cap - offset) throw std::out_of_range("paged-region range");
}
void put32(std::byte* p, std::uint32_t v) {
    for (unsigned i=0;i<4;++i) p[i] = std::byte((v >> (i*8)) & 255U);
}
void put64(std::byte* p, std::uint64_t v) {
    for (unsigned i=0;i<8;++i) p[i] = std::byte((v >> (i*8)) & 255U);
}
std::uint32_t get32(const std::byte* p) {
    std::uint32_t v=0;
    for (unsigned i=0;i<4;++i) v |= std::uint32_t(std::to_integer<unsigned>(p[i])) << (i*8);
    return v;
}
std::uint64_t get64(const std::byte* p) {
    std::uint64_t v=0;
    for (unsigned i=0;i<8;++i) v |= std::uint64_t(std::to_integer<unsigned>(p[i])) << (i*8);
    return v;
}
std::uint64_t checksum(std::span<const std::byte> data) {
    std::uint64_t h=14695981039346656037ULL;
    for (const auto b : data) { h ^= std::to_integer<unsigned>(b); h *= 1099511628211ULL; }
    return h;
}
// Bind a WAL record checksum to both its page identity and byte contents.
// Version-2 legacy WALs checked only contents and remain readable for recovery;
// new version-3 journals prevent unnoticed record re-addressing by bit flips.
std::uint64_t wal_record_checksum(std::uint64_t index,std::span<const std::byte> data) {
    std::array<std::byte,8> address{};
    put64(address.data(),index);
    std::uint64_t h=14695981039346656037ULL;
    for (const auto b:address) {h^=std::to_integer<unsigned>(b);h*=1099511628211ULL;}
    for (const auto b:data) {h^=std::to_integer<unsigned>(b);h*=1099511628211ULL;}
    return h;
}
std::filesystem::path sidecar(const std::filesystem::path& base, const char* extension) {
    auto p=base; p += extension; return p;
}
#ifdef _WIN32
class File {
public:
    File(const std::filesystem::path& path, bool create, IoHook hook={},
         std::uint32_t chunk_limit=0)
        : path_(path), hook_(std::move(hook)), chunk_limit_(chunk_limit) {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              create ? CREATE_NEW : OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                  FILE_FLAG_OVERLAPPED, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) io_error("CreateFileW", static_cast<int>(GetLastError()));
        try {
            if (GetFileType(handle_) != FILE_TYPE_DISK) invalid("not a disk file");
            BY_HANDLE_FILE_INFORMATION i{};
            if (!GetFileInformationByHandle(handle_, &i)) io_error("GetFileInformationByHandle", static_cast<int>(GetLastError()));
            if (i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) invalid("directory is not a data file");
            if (i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                invalid("Windows reparse-point files are not permitted");
        } catch (...) { CloseHandle(handle_); handle_=INVALID_HANDLE_VALUE; throw; }
    }
    ~File() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    File(const File&)=delete; File& operator=(const File&)=delete;
    void resize(std::uint64_t n, bool sparse) {
        if (sparse) {
            const auto error=control(FSCTL_SET_SPARSE,nullptr,0);
            if (error!=ERROR_SUCCESS) io_error("FSCTL_SET_SPARSE",static_cast<int>(error));
        }
        LARGE_INTEGER pos{}; pos.QuadPart = static_cast<LONGLONG>(n);
        if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN) || !SetEndOfFile(handle_))
            io_error("SetEndOfFile", static_cast<int>(GetLastError()));
    }
    bool punch_zero(std::uint64_t off, std::uint64_t count) {
        FILE_ZERO_DATA_INFORMATION z{};
        z.FileOffset.QuadPart=static_cast<LONGLONG>(off);
        z.BeyondFinalZero.QuadPart=static_cast<LONGLONG>(off+count);
        const auto error=control(FSCTL_SET_ZERO_DATA,&z,sizeof(z));
        switch (error) {
            case ERROR_SUCCESS: return true;
            case ERROR_INVALID_FUNCTION: case ERROR_NOT_SUPPORTED:
            case ERROR_INVALID_PARAMETER: return false;
            default: io_error("FSCTL_SET_ZERO_DATA",static_cast<int>(error));
        }
    }
    std::uint64_t size() const {
        LARGE_INTEGER n{};
        if (!GetFileSizeEx(handle_, &n)) io_error("GetFileSizeEx", static_cast<int>(GetLastError()));
        return static_cast<std::uint64_t>(n.QuadPart);
    }
    void transfer(std::uint64_t pos, std::span<std::byte> buffer, bool writing) {
        // FILE_FLAG_OVERLAPPED with explicit byte offsets permits concurrent
        // independent read_committed calls without a shared file-pointer lock.
        // Each operation owns its event until the kernel has completed I/O.
        if (buffer.empty()) return;
        ScopedEvent completion;
        auto* b=buffer.data(); auto left=buffer.size();
        while (left) {
            const auto chunk=static_cast<DWORD>(std::min<std::size_t>(left,
                chunk_limit_ ? chunk_limit_ : (1U << 20)));
            OVERLAPPED ov{};
            ov.Offset=static_cast<DWORD>(pos & 0xffffffffULL);
            ov.OffsetHigh=static_cast<DWORD>(pos >> 32);
            ov.hEvent=completion.event;
            if (!ResetEvent(completion.event)) io_error("ResetEvent",static_cast<int>(GetLastError()));
            // With FILE_FLAG_OVERLAPPED, use a null immediate-count pointer and
            // always collect the result from this specific OVERLAPPED object.
            DWORD done=0;
            const BOOL okay=writing ? WriteFile(handle_,b,chunk,nullptr,&ov)
                                    : ReadFile(handle_,b,chunk,nullptr,&ov);
            if (!okay && GetLastError()!=ERROR_IO_PENDING)
                io_error(writing ? "WriteFile(overlapped)" : "ReadFile(overlapped)",
                         static_cast<int>(GetLastError()));
            if (!GetOverlappedResult(handle_,&ov,&done,TRUE))
                io_error("GetOverlappedResult",static_cast<int>(GetLastError()));
            if (done == 0 || done>chunk) invalid("short Win32 file transfer");
            if (hook_) hook_(writing ? IoKind::write : IoKind::read,path_,pos,done);
            pos+=done; b+=done; left-=done;
        }
    }
    void sync() {
        if (hook_) hook_(IoKind::sync,path_,0,0);
        if (!FlushFileBuffers(handle_)) io_error("FlushFileBuffers", static_cast<int>(GetLastError()));
    }
private:
    struct ScopedEvent {
        HANDLE event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        ScopedEvent() { if (!event) io_error("CreateEventW",static_cast<int>(GetLastError())); }
        ~ScopedEvent() { CloseHandle(event); }
        ScopedEvent(const ScopedEvent&)=delete;
        ScopedEvent& operator=(const ScopedEvent&)=delete;
    };

    DWORD control(DWORD code,void* input,DWORD size) {
        // The backing handle is overlapped for independent positional reads.
        // A sparse-file control needs its own event and a live input until completion.
        ScopedEvent completion;
        OVERLAPPED op{};
        op.hEvent=completion.event;
        DWORD transferred{};
        if (DeviceIoControl(handle_,code,input,size,nullptr,0,&transferred,&op))
            return ERROR_SUCCESS;
        const auto error=GetLastError();
        if (error!=ERROR_IO_PENDING) return error;
        return GetOverlappedResult(handle_,&op,&transferred,TRUE)
            ? ERROR_SUCCESS : GetLastError();
    }

    HANDLE handle_=INVALID_HANDLE_VALUE;
    std::filesystem::path path_;
    IoHook hook_;
    std::uint32_t chunk_limit_=0;
};
void publish(const std::filesystem::path& from, const std::filesystem::path& to) {
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
        io_error("MoveFileExW", static_cast<int>(GetLastError()));
}
void sync_parent(const std::filesystem::path&) { /* Win32 directory durability cannot be established here. */ }
#else
class File {
public:
    File(const std::filesystem::path& path, bool create, IoHook hook={},
         std::uint32_t chunk_limit=0)
        : path_(path), hook_(std::move(hook)), chunk_limit_(chunk_limit) {
        int flags = O_RDWR | O_CLOEXEC | (create ? (O_CREAT | O_EXCL) : 0);
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        do { fd_ = ::open(path.c_str(), flags, 0600); } while (fd_ < 0 && errno == EINTR);
        if (fd_ < 0) io_error("open", errno);
        try {
            struct stat s{};
            if (::fstat(fd_, &s) != 0) io_error("fstat", errno);
            if (!S_ISREG(s.st_mode)) invalid("not a regular file");
            if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) io_error("flock exclusive", errno);
        } catch (...) { ::close(fd_); fd_=-1; throw; }
    }
    ~File() { if (fd_ >= 0) ::close(fd_); }
    File(const File&)=delete; File& operator=(const File&)=delete;
    void resize(std::uint64_t n, bool) {
        if (::ftruncate(fd_, static_cast<off_t>(n)) != 0) io_error("ftruncate", errno);
    }
    bool punch_zero(std::uint64_t off, std::uint64_t count) {
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && defined(FALLOC_FL_KEEP_SIZE)
        struct stat st{};
        if (::fstat(fd_, &st)!=0) io_error("fstat before punch",errno);
        const auto alignment=static_cast<std::uint64_t>(std::max<blksize_t>(4096,st.st_blksize));
        if (off%alignment || count%alignment) return false;
        if (::fallocate(fd_,FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,
                        static_cast<off_t>(off),static_cast<off_t>(count))==0) return true;
        if (errno==ENOTSUP || errno==EOPNOTSUPP || errno==EINVAL) return false;
        io_error("fallocate PUNCH_HOLE",errno);
#else
        (void)off;(void)count;return false;
#endif
    }
    std::uint64_t size() const {
        struct stat s{}; if (::fstat(fd_, &s) != 0) io_error("fstat", errno);
        if (s.st_size < 0) invalid("invalid file length");
        return static_cast<std::uint64_t>(s.st_size);
    }
    void transfer(std::uint64_t pos, std::span<std::byte> buffer, bool writing) {
        auto* b=buffer.data(); auto left=buffer.size();
        while (left) {
            const auto chunk=std::min<std::size_t>(left,
                chunk_limit_ ? chunk_limit_ : (1U << 20));
            ssize_t n;
            do { n = writing ? ::pwrite(fd_, b, chunk, static_cast<off_t>(pos))
                             : ::pread(fd_, b, chunk, static_cast<off_t>(pos)); }
            while (n < 0 && errno == EINTR);
            if (n < 0) io_error(writing ? "pwrite" : "pread", errno);
            if (n == 0) invalid("short POSIX file transfer");
            if (hook_) hook_(writing ? IoKind::write : IoKind::read,path_,pos,
                             static_cast<std::size_t>(n));
            pos += static_cast<std::uint64_t>(n); b+=n; left-=static_cast<std::size_t>(n);
        }
    }
    void sync() {
        if (hook_) hook_(IoKind::sync,path_,0,0);
        int r; do { r=::fsync(fd_); } while (r < 0 && errno == EINTR);
        if (r < 0) io_error("fsync", errno);
    }
private:
    int fd_=-1;
    std::filesystem::path path_;
    IoHook hook_;
    std::uint32_t chunk_limit_=0;
};
void publish(const std::filesystem::path& from, const std::filesystem::path& to) {
    // Atomic, no-replacement publication on the same filesystem. Even if a
    // conflicting name appears between existence check and publication,
    // its contents are never overwritten. A crash between link and unlink
    // leaves both names; recovery uses the published journal and cleans temp.
    if (::link(from.c_str(), to.c_str()) != 0) io_error("link no-replace WAL", errno);
    if (::unlink(from.c_str()) != 0) io_error("unlink published temp WAL", errno);
}
void sync_parent(const std::filesystem::path& file) {
    const auto parent = file.has_parent_path() ? file.parent_path() : std::filesystem::path(".");
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) io_error("open parent directory", errno);
    int r; do { r=::fsync(fd); } while (r < 0 && errno == EINTR);
    const int e=errno; ::close(fd);
    if (r < 0) io_error("fsync parent directory", e);
}
#endif
void read_at(File& f, std::uint64_t offset, std::span<std::byte> bytes) {
    f.transfer(offset, bytes, false);
}
void write_at(File& f, std::uint64_t offset, std::span<const std::byte> bytes) {
    f.transfer(offset, std::span<std::byte>(const_cast<std::byte*>(bytes.data()), bytes.size()), true);
}
using Header = std::array<std::byte, header_slot_size>;
Header make_header(std::uint32_t page_size, std::uint64_t cap, std::uint64_t generation) {
    Header b{};
    std::copy(disk_magic.begin(), disk_magic.end(), b.begin());
    put32(b.data()+8, 2); put32(b.data()+12, page_size);
    put64(b.data()+16, cap); put64(b.data()+24, generation);
    put64(b.data()+32, checksum(std::span(b).first(32)));
    return b;
}
struct DiskInfo { std::uint32_t page_size{}; std::uint64_t cap{}, generation{}; unsigned active_slot{};
                  bool divergent_headers=false; };
DiskInfo read_header(File& f) {
    std::array<Header, 2> slots{};
    for (unsigned i=0;i<2;++i) read_at(f, header_slot_size*i, slots[i]);
    bool found=false;
    DiskInfo best{};
    std::uint64_t canonical_cap=0;
    std::uint32_t canonical_page_size=0;
    std::uint64_t smallest_gen=std::numeric_limits<std::uint64_t>::max();
    std::uint64_t largest_gen=0;
    for (unsigned i=0;i<2;++i) {
        const auto& b=slots[i];
        if (!std::equal(disk_magic.begin(), disk_magic.end(), b.begin()) || get32(b.data()+8)!=2 ||
            get64(b.data()+32)!=checksum(std::span(b).first(32))) continue;
        const auto cap=get64(b.data()+16);
        const auto ps=get32(b.data()+12);
        const auto gen=get64(b.data()+24);
        try { PagedRegion::Options o{}; o.page_size=ps; o.resident_budget=ps; validate_options(cap,o); }
        catch (...) { continue; }
        // A metadata update can leave different generations after a crash,
        // but capacity and page geometry are immutable. Reject disagreement
        // even when the conflicting slot has a smaller generation.
        if (found && (canonical_cap!=cap || canonical_page_size!=ps))
            invalid("conflicting header slot geometry");
        canonical_cap=cap;
        canonical_page_size=ps;
        smallest_gen=std::min(smallest_gen,gen);
        largest_gen=std::max(largest_gen,gen);
        if (!found || gen>best.generation) { best={ps,cap,gen,i}; found=true; }
    }
    if (!found) invalid("both Storam header slots invalid");
    if (largest_gen-smallest_gen>1) invalid("implausible header generation gap");
    best.divergent_headers=largest_gen!=smallest_gen;
    if (f.size()!=data_start+best.cap) invalid("backing-file length mismatch");
    return best;
}
void update_header(File& f, DiskInfo& disk, std::uint64_t next_generation) {
    const unsigned next_slot = 1U - disk.active_slot;
    const auto bytes=make_header(disk.page_size, disk.cap, next_generation);
    write_at(f, header_slot_size*next_slot, bytes);
    // Both independently placed headers become durable before journal cleanup.
    // A torn first write remains recoverable from the WAL and old header.
    write_at(f, header_slot_size*disk.active_slot, bytes);
    disk.generation=next_generation;
    disk.active_slot=next_slot;
}
struct WalInfo { std::uint64_t previous{}, target{}, count{}; bool bound_index_checksum=false; };
using WalHeader = std::array<std::byte, wal_header_size>;
WalHeader make_wal_header(const DiskInfo& disk, std::uint64_t count) {
    WalHeader h{};
    std::copy(wal_magic_v3.begin(),wal_magic_v3.end(),h.begin());
    put32(h.data()+8,3); put32(h.data()+12,disk.page_size);
    put64(h.data()+16,disk.cap); put64(h.data()+24,disk.generation);
    put64(h.data()+32,disk.generation+1); put64(h.data()+40,count);
    put64(h.data()+48,checksum(std::span(h).first(48)));
    return h;
}
WalInfo check_wal(File& wal, const DiskInfo& disk) {
    WalHeader h{}; read_at(wal,0,h);
    const bool v2=std::equal(wal_magic_v2.begin(),wal_magic_v2.end(),h.begin()) &&
                  get32(h.data()+8)==2;
    const bool v3=std::equal(wal_magic_v3.begin(),wal_magic_v3.end(),h.begin()) &&
                  get32(h.data()+8)==3;
    if ((!v2 && !v3) || get32(h.data()+12)!=disk.page_size || get64(h.data()+16)!=disk.cap ||
        checksum(std::span(h).first(48))!=get64(h.data()+48)) invalid("invalid WAL header");
    const auto prev=get64(h.data()+24), next=get64(h.data()+32), count=get64(h.data()+40);
    if (prev==std::numeric_limits<std::uint64_t>::max() || next!=prev+1 ||
        (disk.generation!=prev && disk.generation!=next) ||
        count > (disk.cap-1)/disk.page_size+1) invalid("invalid WAL generation/count");
    if (count>(std::numeric_limits<std::uint64_t>::max()-wal_header_size)/
                  (disk.page_size+wal_record_header_size)) invalid("WAL size overflow");
    const auto expected=wal_header_size+count*(disk.page_size+wal_record_header_size);
    if (wal.size()!=expected) invalid("WAL length mismatch");
    // Verify EVERY record before applying ANY page. Protects against a corrupt WAL.
    std::vector<std::byte> buf(disk.page_size);
    std::array<std::byte, wal_record_header_size> rec{};
    std::uint64_t last_index=0;
    for (std::uint64_t i=0;i<count;++i) {
        const auto offset=wal_header_size+i*(disk.page_size+wal_record_header_size);
        read_at(wal,offset,rec);
        const auto index=get64(rec.data());
        if (index >= (disk.cap-1)/disk.page_size+1 || (i && index <= last_index))
            invalid("WAL page indices invalid");
        last_index=index;
        read_at(wal,offset+wal_record_header_size,buf);
        const auto expected_checksum=v3 ? wal_record_checksum(index,buf) : checksum(buf);
        if (expected_checksum!=get64(rec.data()+8)) invalid("WAL record checksum mismatch");
    }
    return {prev,next,count,v3};
}
void replay_wal(File& backing, File& wal, DiskInfo& disk, const WalInfo& info,
                const std::function<void(PagedRegion::CommitStage)>& hook,
                PagedRegion::Statistics* stats=nullptr,std::size_t batch_size=65536) {
    const auto batch_limit=std::max<std::size_t>(disk.page_size,
        std::min<std::size_t>(1U<<20,batch_size));
    std::vector<std::byte> buf(disk.page_size);
    std::array<std::byte,wal_record_header_size> rec{};
    std::vector<std::byte> combined;
    combined.reserve(batch_limit);
    bool pending=false,pending_zero=false;
    std::uint64_t pending_start=0,last_index=0;
    std::size_t pending_bytes=0;
    auto flush=[&] {
        if (!pending) return;
        if (pending_zero) {
            if (backing.punch_zero(pending_start,pending_bytes)) {
                if (stats) {
                    stats->zero_pages_punched+=pending_bytes/disk.page_size;
                    ++stats->writeback_calls;
                }
            } else {
                std::array<std::byte,65536> zeros{};
                for (std::size_t pos=0;pos<pending_bytes;) {
                    const auto chunk=std::min<std::size_t>(zeros.size(),pending_bytes-pos);
                    write_at(backing,pending_start+pos,std::span(zeros).first(chunk));
                    pos+=chunk;
                    if (stats) ++stats->writeback_calls;
                }
                if (stats) stats->zero_punch_fallbacks+=pending_bytes/disk.page_size;
            }
        } else {
            write_at(backing,pending_start,combined);
            if (stats) ++stats->writeback_calls;
        }
        if (stats) stats->writeback_batched_pages+=pending_bytes/disk.page_size;
        pending=false;
        pending_bytes=0;
        combined.clear();
    };
    for (std::uint64_t i=0;i<info.count;++i) {
        const auto wal_pos=wal_header_size+i*(disk.page_size+wal_record_header_size);
        read_at(wal,wal_pos,rec);
        read_at(wal,wal_pos+wal_record_header_size,buf);
        const auto index=get64(rec.data());
        if (index>=(disk.cap-1)/disk.page_size+1 || (i && index<=last_index))
            invalid("WAL index changed during replay");
        last_index=index;
        const auto expected=info.bound_index_checksum ?
            wal_record_checksum(index,buf) : checksum(buf);
        if (expected!=get64(rec.data()+8)) invalid("WAL changed during replay");
        const auto begin=index*disk.page_size;
        const auto valid=static_cast<std::size_t>(
            std::min<std::uint64_t>(disk.page_size,disk.cap-begin));
        const bool zero=valid==disk.page_size &&
            std::ranges::all_of(buf,[](std::byte b){return b==std::byte{};});
        const auto disk_offset=data_start+begin;
        if (pending && (zero!=pending_zero || disk_offset!=pending_start+pending_bytes ||
                        valid>batch_limit-pending_bytes)) flush();
        if (!pending) {
            pending=true;
            pending_zero=zero;
            pending_start=disk_offset;
        }
        if (!zero) combined.insert(combined.end(),buf.begin(),buf.begin()+static_cast<std::ptrdiff_t>(valid));
        pending_bytes+=valid;
        if (i==0) {
            // The historical first-page checkpoint denotes an actually
            // applied page, not just one deferred in a writeback buffer.
            flush();
            if (hook) hook(PagedRegion::CommitStage::first_page_applied);
        }
    }
    flush();
    const bool repair_replicas=disk.divergent_headers;
    // The highest valid header can already show the WAL target after an
    // interrupted first replica write. That is not proof both copies landed.
    if (disk.generation!=info.target || repair_replicas) update_header(backing,disk,info.target);
    backing.sync();
    if (repair_replicas) {
        // Check both exact copies we just wrote while the existing backing
        // and WAL handles are held. Any read error/mismatch retains the WAL.
        const auto expected=make_header(disk.page_size,disk.cap,info.target);
        Header actual{};
        for (unsigned slot=0;slot<2;++slot) {
            read_at(backing,header_slot_size*slot,actual);
            if (actual!=expected) invalid("durable header replica revalidation failed");
        }
        disk.divergent_headers=false;
    }
    if (hook) hook(PagedRegion::CommitStage::data_synced);
}
void remove_journal(const std::filesystem::path& journal,
                    const std::function<void(PagedRegion::CommitStage)>& hook) {
    std::filesystem::remove(journal); // Throws on OS error.
    sync_parent(journal);
    if (hook) hook(PagedRegion::CommitStage::journal_removed);
}
// Private, uncommitted shadow pages. The bitmap is itself stored in a sparse file:
// only a single 4-KiB index window is resident, independent of logical capacity.
// Publication and durability are provided by the separate, checksummed redo WAL.
class TransactionSpill {
public:
    static constexpr std::uint64_t block_size = 4096;
    TransactionSpill(const std::filesystem::path& path, std::uint64_t capacity,
                     std::uint32_t page_size, std::uint64_t max_pages,
                     PagedRegion::Statistics& stats,
                     std::function<void(PagedRegion::SpillStage,std::uint64_t)> hook,
                     IoHook io_hook, std::uint32_t chunk_limit)
        : file_(path, true, std::move(io_hook), chunk_limit), capacity_(capacity), page_size_(page_size),
          logical_pages_((capacity - 1) / page_size + 1),
          bitmap_bytes_((logical_pages_ - 1) / 8 + 1),
          checksum_offset_((bitmap_bytes_ - 1) / block_size * block_size + block_size),
          checksum_bytes_(logical_pages_ * 8),
          data_offset_((checksum_offset_ + checksum_bytes_ + block_size - 1) /
                       block_size * block_size),
          max_pages_(max_pages), stats_(stats), hook_(std::move(hook)) {
        // The backing file may be huge logically, but is physically sparse.
        file_.resize(data_offset_ + capacity, true);
    }
    TransactionSpill(const TransactionSpill&) = delete;
    TransactionSpill& operator=(const TransactionSpill&) = delete;

    bool contains(std::uint64_t index) {
        if (index >= logical_pages_) invalid("spill bitmap index out of range");
        const auto byte_index = index / 8;
        load_window(byte_index / block_size);
        return (std::to_integer<unsigned>(index_window_[byte_index % block_size])
                & (1U << (index % 8))) != 0;
    }
    void save(std::uint64_t index, std::span<const std::byte> page) {
        if (page.size() != page_size_) invalid("spill page length mismatch");
        if (!contains(index) && stats_.spilled_pages >= max_pages_)
            throw std::system_error(std::make_error_code(std::errc::no_space_on_device),
                                    "transaction spill budget exhausted");
        const auto valid = static_cast<std::size_t>(
            std::min<std::uint64_t>(page_size_, capacity_ - index * page_size_));
        invoke(PagedRegion::SpillStage::before_page_write,index);
        write_at(file_, data_offset_ + index * page_size_, page.first(valid));
        ++stats_.spill_page_writes;
        ++stats_.spill_write_calls;
        invoke(PagedRegion::SpillStage::after_page_write,index);
        set_checksum(index,checksum(page));
        if (!contains(index)) {
            const auto byte_index = index / 8;
            auto& b = index_window_[byte_index % block_size];
            b |= std::byte(1U << (index % 8));
            index_dirty_ = true;
            ++stats_.spilled_pages;
        }
    }
    void save_run(std::uint64_t first, std::span<const std::byte> packed,
                  std::size_t count) {
        if (count<2 || first>=logical_pages_ || count>logical_pages_-first ||
            packed.size()!=count*static_cast<std::size_t>(page_size_))
            invalid("invalid sequential dirty spill run");
        std::uint64_t additions=0;
        for (std::size_t i=0;i<count;++i)
            if (!contains(first+i)) ++additions;
        if (additions>max_pages_-stats_.spilled_pages)
            throw std::system_error(std::make_error_code(std::errc::no_space_on_device),
                                    "transaction spill budget exhausted");
        const auto valid=static_cast<std::size_t>(
            std::min<std::uint64_t>(packed.size(),capacity_-first*page_size_));
        invoke(PagedRegion::SpillStage::before_page_write,first);
        write_at(file_,data_offset_+first*page_size_,packed.first(valid));
        stats_.spill_page_writes+=count;
        ++stats_.spill_write_calls;
        invoke(PagedRegion::SpillStage::after_page_write,first);
        for (std::size_t i=0;i<count;++i) {
            const auto index=first+i;
            set_checksum(index,checksum(packed.subspan(i*page_size_,page_size_)));
            if (!contains(index)) {
                const auto byte_index=index/8;
                index_window_[byte_index%block_size] |= std::byte(1U << (index%8));
                index_dirty_=true;
                ++stats_.spilled_pages;
            }
        }
    }
    void load(std::uint64_t index, std::span<std::byte> page) {
        if (!contains(index)) invalid("missing uncommitted page in spill");
        if (page.size() != page_size_) invalid("spill read page length mismatch");
        const auto valid = static_cast<std::size_t>(
            std::min<std::uint64_t>(page_size_, capacity_ - index * page_size_));
        std::fill(page.begin(), page.end(), std::byte{});
        invoke(PagedRegion::SpillStage::before_page_read,index);
        read_at(file_, data_offset_ + index * page_size_, page.first(valid));
        ++stats_.spill_page_reads;
        ++stats_.spill_checksum_checks;
        if (checksum(page)!=get_checksum(index)) {
            ++stats_.spill_checksum_failures;
            invalid("uncommitted shadow-page checksum mismatch");
        }
    }
    template <typename Fn> void for_each_page(Fn&& fn) {
        // Iteration over disk bitmap, not resident O(number_of_dirty_pages) metadata.
        const auto windows=(bitmap_bytes_-1)/block_size+1;
        for (std::uint64_t window=0;window<windows;++window) {
            load_window(window);
            const auto limit=std::min<std::uint64_t>(block_size,bitmap_bytes_-window*block_size);
            for (std::uint64_t byte=0;byte<limit;++byte) {
                unsigned mask=std::to_integer<unsigned>(index_window_[byte]);
                while (mask) {
                    const auto bit=static_cast<unsigned>(std::countr_zero(mask));
                    const auto index=(window*block_size+byte)*8+bit;
                    if (index < logical_pages_) fn(index);
                    mask &= mask-1;
                }
            }
        }
    }
private:
    void load_window(std::uint64_t window) {
        if (window == loaded_window_) return;
        if (index_dirty_) {
            invoke(PagedRegion::SpillStage::before_index_flush,loaded_window_);
            write_at(file_, loaded_window_*block_size, index_window_);
            ++stats_.spill_index_writes;
            index_dirty_=false;
        }
        read_at(file_, window*block_size, index_window_);
        ++stats_.spill_index_reads;
        loaded_window_=window;
    }
    void load_checksum_window(std::uint64_t window) {
        if (window==checksum_loaded_window_) return;
        if (checksum_dirty_) {
            write_at(file_,checksum_offset_+checksum_loaded_window_*block_size,
                     checksum_window_);
            checksum_dirty_=false;
            ++stats_.spill_index_writes;
        }
        read_at(file_,checksum_offset_+window*block_size,checksum_window_);
        checksum_loaded_window_=window;
        ++stats_.spill_index_reads;
    }
    void set_checksum(std::uint64_t index,std::uint64_t value) {
        const auto pos=index*8;
        load_checksum_window(pos/block_size);
        put64(checksum_window_.data()+pos%block_size,value);
        checksum_dirty_=true;
    }
    std::uint64_t get_checksum(std::uint64_t index) {
        const auto pos=index*8;
        load_checksum_window(pos/block_size);
        return get64(checksum_window_.data()+pos%block_size);
    }
    void invoke(PagedRegion::SpillStage stage,std::uint64_t index) {
        if (hook_) hook_(stage,index);
    }
    File file_;
    std::uint64_t capacity_, page_size_, logical_pages_, bitmap_bytes_;
    std::uint64_t checksum_offset_, checksum_bytes_, data_offset_, max_pages_;
    PagedRegion::Statistics& stats_;
    std::function<void(PagedRegion::SpillStage,std::uint64_t)> hook_;
    std::array<std::byte,block_size> index_window_{};
    std::uint64_t loaded_window_=std::numeric_limits<std::uint64_t>::max();
    bool index_dirty_=false;
    std::array<std::byte,block_size> checksum_window_{};
    std::uint64_t checksum_loaded_window_=std::numeric_limits<std::uint64_t>::max();
    bool checksum_dirty_=false;
};
} // namespace

struct PagedRegion::Impl {
    struct Page {
        explicit Page(std::size_t n) : data(n) {}
        std::vector<std::byte> data;
        bool dirty=false, referenced=true, reused=false;
        bool probationary=false, prefetched=false;
        std::list<std::uint64_t>::iterator slot;
        std::list<std::uint64_t>::iterator probation_slot;
    };
    Impl(std::filesystem::path path_, std::unique_ptr<File> file_, DiskInfo info_, Options opt_)
        : path(std::move(path_)), file(std::move(file_)), disk(info_), opt(std::move(opt_)),
          max_pages(opt.resident_budget / opt.page_size), hand(clock.end()) {
        if (opt.prefetch_pages) prefetch_worker=std::thread([this] { run_prefetch(); });
    }
    ~Impl() {
        {
            std::lock_guard guard(mutex);
            prefetch_stopping=true;
        }
        prefetch_cv.notify_all();
        if (prefetch_worker.joinable()) prefetch_worker.join();
    }
    std::filesystem::path path;
    std::unique_ptr<File> file;
    std::unique_ptr<TransactionSpill> spill;
    DiskInfo disk;
    Options opt;
    std::size_t max_pages;
    std::unordered_map<std::uint64_t, std::unique_ptr<Page>> pages;
    std::list<std::uint64_t> clock;
    // O(1) cold FIFO: a second touch promotes a clean page to protected CLOCK.
    // Avoids scanning all resident hot pages for each one-touch miss.
    std::list<std::uint64_t> probation;
    std::list<std::uint64_t>::iterator hand;
    mutable std::mutex mutex;
    // One outstanding bounded read-ahead request, never an unbounded work queue.
    struct PrefetchRequest {
        std::uint64_t first=0, generation=0, epoch=0;
        std::uint32_t count=0;
    };
    std::condition_variable prefetch_cv;
    std::thread prefetch_worker;
    PrefetchRequest prefetch_request{};
    bool prefetch_pending=false, prefetch_active=false, prefetch_stopping=false;
    mutable std::shared_mutex committed_gate;
    std::atomic<std::uint64_t> committed_direct_ops{0}, committed_direct_bytes{0};
    Statistics stats{};
    std::atomic<bool> needs_reopen{false};
    std::uint64_t last_read_index=std::numeric_limits<std::uint64_t>::max();
    std::uint64_t prefetch_covered_until=0, prefetch_epoch=0;
    std::uint32_t sequential_streak=0;
    std::uint64_t last_write_index=std::numeric_limits<std::uint64_t>::max();
    std::uint32_t sequential_write_streak=0;

    // The read phase uses committed_gate *without* holding mutex; the cache
    // installation phase uses mutex *after releasing* committed_gate. Commit
    // locks mutex before committed_gate, so the worker must never reverse it.
    void run_prefetch() noexcept {
        for (;;) {
            PrefetchRequest request;
            {
                std::unique_lock guard(mutex);
                prefetch_cv.wait(guard,[this]{return prefetch_pending || prefetch_stopping;});
                if (prefetch_stopping) return;
                request=prefetch_request;
                prefetch_pending=false;
                prefetch_active=true;
            }
            for (std::uint32_t step=0;step<request.count;++step) {
                const auto index=request.first+step;
                try {
                    {
                        std::lock_guard guard(mutex);
                        if (prefetch_stopping || needs_reopen.load(std::memory_order_acquire) ||
                            disk.generation!=request.generation || prefetch_epoch!=request.epoch ||
                            pages.size()+1>=max_pages)
                            break;
                        if (pages.contains(index) || (spill && spill->contains(index)))
                            continue;
                    }
                    const auto begin=index*static_cast<std::uint64_t>(opt.page_size);
                    const auto valid=static_cast<std::size_t>(
                        std::min<std::uint64_t>(opt.page_size,disk.cap-begin));
                    auto candidate=std::make_unique<Page>(opt.page_size);
                    {
                        std::shared_lock published(committed_gate);
                        if (needs_reopen.load(std::memory_order_acquire)) break;
                        read_at(*file,data_start+begin,std::span(candidate->data).first(valid));
                    }
                    std::lock_guard guard(mutex);
                    stats.prefetch_bytes_read+=valid;
                    ++stats.prefetch_page_reads;
                    // A commit might have advanced the generation between the
                    // unlocked read and this mutex acquisition. Never insert
                    // stale data, override a transaction, or evict useful pages.
                    if (prefetch_stopping || needs_reopen.load(std::memory_order_acquire) ||
                        disk.generation!=request.generation || prefetch_epoch!=request.epoch) {
                        ++stats.prefetch_discarded;
                        break;
                    }
                    if (pages.contains(index) || (spill && spill->contains(index)) ||
                        pages.size()+1>=max_pages) {
                        ++stats.prefetch_discarded;
                        continue;
                    }
                    clock.push_back(index);
                    auto slot=std::prev(clock.end());
                    candidate->slot=slot;
                    candidate->prefetched=true;
                    try {
                        if (opt.sequential_bypass_threshold) {
                            probation.push_back(index);
                            candidate->probation_slot=std::prev(probation.end());
                            candidate->probationary=true;
                        }
                        pages.emplace(index,std::move(candidate));
                        if (hand==clock.end()) hand=clock.begin();
                    } catch (...) {
                        if (!probation.empty() && probation.back()==index)
                            probation.pop_back();
                        clock.erase(slot);
                        throw;
                    }
                    ++stats.prefetch_loaded;
                    stats.current_resident_bytes+=opt.page_size;
                    stats.peak_resident_bytes=std::max(stats.peak_resident_bytes,
                                                       stats.current_resident_bytes);
                    stats.current_metadata_entries=pages.size();
                } catch (...) {
                    // Speculative I/O must never break foreground semantics.
                    std::lock_guard guard(mutex);
                    ++stats.prefetch_failures;
                }
            }
            {
                std::lock_guard guard(mutex);
                prefetch_active=false;
            }
            prefetch_cv.notify_all();
        }
    }
    // Runs under mutex. Trigger only after sustained sequential page reads.
    void schedule_prefetch(std::uint64_t last_index) {
        if (!opt.prefetch_pages || sequential_streak<2 || prefetch_stopping ||
            prefetch_pending || prefetch_active || pages.size()+1>=max_pages) return;
        const auto last_page=(disk.cap-1)/opt.page_size;
        if (last_index>=last_page || last_index+1<prefetch_covered_until) return;
        const auto remaining=last_page-last_index;
        prefetch_request={last_index+1,disk.generation,prefetch_epoch,static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining,opt.prefetch_pages))};
        prefetch_pending=true;
        prefetch_covered_until=last_index+1+prefetch_request.count;
        ++stats.prefetch_requests;
        prefetch_cv.notify_one();
    }
    void drain_prefetch() {
        std::unique_lock guard(mutex);
        prefetch_cv.wait(guard,[this]{return !prefetch_pending && !prefetch_active;});
    }
    void usable() const {
        if (needs_reopen.load(std::memory_order_acquire))
            invalid("published WAL requires reopen/recovery");
    }
    void clear_cache() {
                         ++prefetch_epoch;
                         for (const auto& [key,entry]:pages) {
                             (void)key;
                             if (entry->prefetched) ++stats.prefetch_unused_drops;
                         }
                         pages.clear(); clock.clear(); probation.clear(); hand=clock.end(); stats.dirty_pages=0;
                         sequential_streak=0;
                         sequential_write_streak=0;
                         last_write_index=std::numeric_limits<std::uint64_t>::max();
                         last_read_index=std::numeric_limits<std::uint64_t>::max();
                         prefetch_covered_until=0;
                         stats.current_resident_bytes=0; stats.current_metadata_entries=0; }
    void clear_spill() {
        spill.reset();
        const auto temp = sidecar(path,".tx.tmp");
        if (std::filesystem::exists(temp)) {
            std::filesystem::remove(temp);
            sync_parent(temp);
        }
        stats.spilled_pages=0;
    }
    TransactionSpill& ensure_spill() {
        if (opt.spill_budget_bytes == 0) invalid("dirty spill disabled");
        if (!spill) {
            spill=std::make_unique<TransactionSpill>(
                sidecar(path,".tx.tmp"),disk.cap,opt.page_size,
                opt.spill_budget_bytes / opt.page_size,stats,opt.spill_hook,
                opt.io_hook,opt.test_io_chunk_bytes);
        }
        return *spill;
    }
    bool spill_consecutive_dirty_pages() {
        if (!opt.spill_budget_bytes || !opt.spill_batch_bytes ||
            sequential_write_streak<4 || pages.size()<4) return false;
        const auto max_pages_to_batch=std::min<std::size_t>(
            pages.size(),std::max<std::size_t>(1,
                std::min<std::size_t>(1U<<20,opt.spill_batch_bytes)/opt.page_size));
        if (max_pages_to_batch<4) return false;
        std::vector<std::uint64_t> keys;
        keys.reserve(pages.size());
        for (const auto& [index,pg]:pages) if (pg->dirty) keys.push_back(index);
        std::sort(keys.begin(),keys.end());
        std::size_t best_start=0,best_count=0;
        for (std::size_t begin=0;begin<keys.size();) {
            std::size_t end=begin+1;
            while (end<keys.size() && keys[end]==keys[end-1]+1) ++end;
            const auto count=std::min(max_pages_to_batch,end-begin);
            if (count>best_count) { best_start=begin; best_count=count; }
            begin=end;
        }
        if (best_count<4) return false;
        std::vector<std::byte> packed(best_count*opt.page_size);
        for (std::size_t i=0;i<best_count;++i) {
            const auto& bytes=pages.at(keys[best_start+i])->data;
            std::copy(bytes.begin(),bytes.end(),packed.begin()+static_cast<std::ptrdiff_t>(i*opt.page_size));
        }
        ensure_spill().save_run(keys[best_start],packed,best_count);
        for (std::size_t i=0;i<best_count;++i) {
            auto& pg=*pages.at(keys[best_start+i]);
            evict_slot(pg.slot);
        }
        stats.batched_spill_evictions+=best_count;
        return true;
    }
    void evict_one() {
        if (clock.empty()) invalid("eviction on empty CLOCK");
        if (spill_consecutive_dirty_pages()) return;
        // Second-touch promotion: protect resident pages reused by a hot working set.
        // Cold, one-touch pages are cheaper victims than repeatedly used pages.
        // Opt-in with sequential bypass; original CLOCK behavior otherwise unchanged.
        if (opt.sequential_bypass_threshold) {
            while (!probation.empty()) {
                const auto key=probation.front();
                auto& cold=*pages.at(key);
                if (cold.dirty) {
                    // Dirty pages cannot be discarded; move to protected CLOCK.
                    probation.erase(cold.probation_slot);
                    cold.probationary=false;
                    continue;
                }
                evict_slot(cold.slot);
                ++stats.probationary_evictions;
                return;
            }
        }
        auto dirty_candidate=clock.end();
        std::size_t passes=clock.size()*2+1;
        while (passes--) {
            if (hand==clock.end()) hand=clock.begin();
            auto where=hand++;
            auto it=pages.find(*where);
            if (it==pages.end()) invalid("CLOCK metadata corruption");
            auto& page=*it->second;
            if (page.referenced) { page.referenced=false; continue; }
            if (!page.dirty) { evict_slot(where); return; }
            if (opt.spill_budget_bytes && dirty_candidate==clock.end()) dirty_candidate=where;
        }
        if (dirty_candidate!=clock.end()) {
            const auto key=*dirty_candidate;
            // The private page is never applied to the backing file before WAL commit.
            ensure_spill().save(key,pages.at(key)->data);
            evict_slot(dirty_candidate);
            return;
        }
        reject_pressure();
    }
    [[noreturn]] void reject_pressure() {
        ++stats.pressure_rejections;
        throw std::system_error(std::make_error_code(std::errc::not_enough_memory),
                                "dirty-page budget exhausted; commit or rollback");
    }
    void admit_no_spill_write(std::uint64_t offset, std::size_t length) {
        if (opt.spill_budget_bytes || length==0) return;
        // The caller has checked the byte range and holds mutex. Without
        // spill every dirty page is pinned; clean pages are reclaimable.
        const auto first=offset/opt.page_size;
        const auto last=(offset+length-1)/opt.page_size;
        const auto touched=last-first+1;
        if (touched>max_pages) reject_pressure();
        if (stats.dirty_pages>max_pages) invalid("dirty pages exceed resident capacity");
        const auto available=max_pages-stats.dirty_pages;
        if (touched<=available) return;
        auto overlap_needed=touched-available;
        // Search the smaller set and stop as soon as enough requested pages
        // are already dirty. This does no I/O or cache/statistics updates.
        if (touched<=pages.size()) {
            for (auto index=first;index<=last;++index) {
                const auto it=pages.find(index);
                if (it!=pages.end() && it->second->dirty && --overlap_needed==0) return;
            }
        } else {
            for (const auto& [index,page]:pages) {
                if (first<=index && index<=last && page->dirty && --overlap_needed==0) return;
            }
        }
        reject_pressure();
    }
    void evict_slot(std::list<std::uint64_t>::iterator at) {
        const auto key=*at;
        if (hand==at) ++hand;
        if (pages.at(key)->dirty && !spill)
            invalid("cannot evict uncommitted page without spill");
        const bool was_dirty=pages.at(key)->dirty;
        if (pages.at(key)->prefetched) ++stats.prefetch_unused_drops;
        if (pages.at(key)->probationary)
            probation.erase(pages.at(key)->probation_slot);
        clock.erase(at); pages.erase(key);
        if (clock.empty()) hand=clock.end();
        else if (hand==clock.end()) hand=clock.begin();
        if (!was_dirty) ++stats.clean_evictions;
        stats.current_resident_bytes -= opt.page_size;
        stats.current_metadata_entries=pages.size();
    }
    Page& page(std::uint64_t index, bool full_overwrite=false) {
        if (auto it=pages.find(index); it!=pages.end()) {
            ++stats.cache_hits; it->second->referenced=true;
            if (it->second->prefetched) {
                it->second->prefetched=false;
                ++stats.prefetch_useful_hits;
            }
            it->second->reused=true;
            if (it->second->probationary) {
                probation.erase(it->second->probation_slot);
                it->second->probationary=false;
            }
            return *it->second;
        }
        ++stats.cache_misses;
        // Allocate first: a failed allocation must not evict an existing dirty page.
        auto owned=std::make_unique<Page>(opt.page_size);
        const auto begin=index*opt.page_size;
        const auto valid=static_cast<std::size_t>(std::min<std::uint64_t>(opt.page_size,disk.cap-begin));
        const bool private_page=spill && spill->contains(index);
        if (full_overwrite) {
            // A full page overwrite needs neither committed nor shadow old bytes.
            // Preserve dirty-set membership when overwriting a spilled page.
            owned->dirty=private_page;
            ++stats.full_overwrite_read_avoided;
        } else if (private_page) {
            spill->load(index,owned->data);
            owned->dirty=true;
        } else {
            read_at(*file,data_start+begin,std::span(owned->data).first(valid));
            ++stats.io_page_reads;
        }
        if (pages.size()==max_pages) evict_one();
        clock.push_back(index);
        auto slot=std::prev(clock.end());
        owned->slot=slot;
        const bool probationary=opt.sequential_bypass_threshold && !owned->dirty && !full_overwrite;
        try {
            if (probationary) {
                probation.push_back(index);
                owned->probation_slot=std::prev(probation.end());
                owned->probationary=true;
            }
            auto [it, inserted]=pages.emplace(index,std::move(owned));
            if (!inserted) invalid("duplicate cache page");
            if (hand==clock.end()) hand=clock.begin();
            stats.current_resident_bytes+=opt.page_size;
            stats.peak_resident_bytes=std::max(stats.peak_resident_bytes,stats.current_resident_bytes);
            stats.current_metadata_entries=pages.size();
            return *it->second;
        } catch (...) {
            if (probationary && !probation.empty() && probation.back()==index)
                probation.pop_back();
            clock.erase(slot);
            if (clock.empty()) hand=clock.end();
            throw;
        }
    }
    bool clean_uncached(std::uint64_t index) {
        return !pages.contains(index) && (!spill || !spill->contains(index));
    }
    void change(std::uint64_t offset, std::span<std::byte> bytes, bool writing) {
        const bool any_bytes=!bytes.empty();
        auto* p=bytes.data();
        if (writing) {
            admit_no_spill_write(offset,bytes.size());
            sequential_streak=0;
            last_read_index=std::numeric_limits<std::uint64_t>::max();
            prefetch_covered_until=0;
        } else {
            sequential_write_streak=0;
            last_write_index=std::numeric_limits<std::uint64_t>::max();
        }
        while (!bytes.empty()) {
            const auto index=offset/opt.page_size;
            const auto start=static_cast<std::size_t>(offset%opt.page_size);
            const auto count=std::min<std::size_t>(bytes.size(),opt.page_size-start);
            if (writing) {
                if (last_write_index!=std::numeric_limits<std::uint64_t>::max() &&
                    index==last_write_index+1)
                    sequential_write_streak=std::min<std::uint32_t>(sequential_write_streak+1,65535);
                else sequential_write_streak=1;
                last_write_index=index;
            }
            if (!writing && opt.sequential_bypass_threshold) {
                if (last_read_index!=std::numeric_limits<std::uint64_t>::max() &&
                    index==last_read_index+1)
                    sequential_streak=std::min<std::uint32_t>(sequential_streak+1,65535);
                else sequential_streak=1;
                last_read_index=index;
                if (sequential_streak >= opt.sequential_bypass_threshold &&
                    clean_uncached(index)) {
                    // Gather a run of contiguous clean cache misses, up to 1MiB.
                    // Directly read into the caller's buffer with no page allocation.
                    // We must stop before any cached or privately spilled dirty page.
                    std::size_t run=count;
                    const auto limit=std::min<std::size_t>(bytes.size(),1U<<20);
                    while (run<limit) {
                        const auto next_index=(offset+run)/opt.page_size;
                        if (!clean_uncached(next_index)) break;
                        run+=std::min<std::size_t>(limit-run,opt.page_size);
                    }
                    read_at(*file,data_start+offset,bytes.first(run));
                    stats.bytes_read+=run;
                    stats.direct_read_bytes+=run;
                    ++stats.direct_read_calls;
                    const auto last=(offset+run-1)/opt.page_size;
                    sequential_streak=static_cast<std::uint32_t>(
                        std::min<std::uint64_t>(65535,sequential_streak+last-index));
                    last_read_index=last;
                    offset+=run; p+=run;bytes=bytes.subspan(run);
                    continue;
                }
            }
            Page& pg=page(index,writing && opt.avoid_read_on_full_page_write &&
                                  start==0 && count==opt.page_size);
            if (writing) {
                std::copy_n(p,count,pg.data.data()+start);
                if (!pg.dirty) { pg.dirty=true; ++stats.dirty_pages; }
                if (pg.probationary) {
                    probation.erase(pg.probation_slot);
                    pg.probationary=false;
                }
                stats.bytes_written+=count;
            } else {
                std::copy_n(pg.data.data()+start,count,p);
                stats.bytes_read+=count;
                if (opt.prefetch_pages && !opt.sequential_bypass_threshold) {
                    if (last_read_index!=std::numeric_limits<std::uint64_t>::max() &&
                        index==last_read_index+1)
                        sequential_streak=std::min<std::uint32_t>(sequential_streak+1,65535);
                    else sequential_streak=1;
                    last_read_index=index;
                }
            }
            offset+=count; p+=count; bytes=bytes.subspan(count);
        }
        // One speculative request per application read, not per page within
        // that read. Avoids redundant overlapping reads during long scans.
        if (any_bytes && !writing && opt.prefetch_pages &&
            last_read_index!=std::numeric_limits<std::uint64_t>::max())
            schedule_prefetch(last_read_index);
    }

};

PagedRegion::PagedRegion(std::unique_ptr<Impl> x) noexcept : impl_(std::move(x)) {}
PagedRegion::~PagedRegion() = default;
std::unique_ptr<PagedRegion> PagedRegion::create_new(const std::filesystem::path& path,
                                                     std::uint64_t cap, Options opt) {
    validate_path(path); validate_options(cap,opt);
    if (std::filesystem::exists(sidecar(path,".wal")) ||
        std::filesystem::exists(sidecar(path,".wal.tmp")) ||
        std::filesystem::exists(sidecar(path,".tx.tmp")))
        throw std::invalid_argument("existing journal sidecar; refusing create");
#ifdef _WIN32
    require_sparse_volume(path);
#endif
    auto f=std::make_unique<File>(path,true,opt.io_hook,opt.test_io_chunk_bytes);
    f->resize(data_start+cap,true);
    auto head=make_header(opt.page_size,cap,0);
    write_at(*f,0,head); write_at(*f,header_slot_size,head);
    f->sync(); sync_parent(path);
    return std::unique_ptr<PagedRegion>(new PagedRegion(
        std::make_unique<Impl>(path,std::move(f),DiskInfo{opt.page_size,cap,0,0},std::move(opt))));
}
std::unique_ptr<PagedRegion> PagedRegion::open_existing(const std::filesystem::path& path,
                                                        Options opt) {
    return open_existing_impl(path,std::move(opt),true);
}
std::unique_ptr<PagedRegion> PagedRegion::open_clean_existing(const std::filesystem::path& path,
                                                              Options opt) {
    return open_existing_impl(path,std::move(opt),false);
}
std::unique_ptr<PagedRegion> PagedRegion::open_existing_impl(const std::filesystem::path& path,
                                                             Options opt, bool allow_recovery) {
    validate_path(path);
    auto f=std::make_unique<File>(path,false,opt.io_hook,opt.test_io_chunk_bytes);
    const auto journal=sidecar(path,".wal"), temp=sidecar(path,".wal.tmp");
    const auto spill=sidecar(path,".tx.tmp");
    if (!allow_recovery) {
        // Check only after the native backing lock is acquired. Ordinary
        // peers use it, but it cannot prevent external directory edits.
        for (const auto& entry : {journal,temp,spill}) {
            std::error_code error;
            const auto status=std::filesystem::symlink_status(entry,error);
            if (status.type()==std::filesystem::file_type::not_found &&
                (!error || error==std::errc::no_such_file_or_directory)) continue;
            if (error)
                throw std::filesystem::filesystem_error("could not inspect recovery path",entry,error);
            invalid("workspace has recovery sidecars; clean open refused");
        }
    }
    auto info=read_header(*f);
    validate_options(info.cap,opt);
    if (info.page_size!=opt.page_size)
        throw std::invalid_argument("page_size differs from stored format");
    if (!allow_recovery) {
        if (info.divergent_headers) invalid("divergent durable header generations; clean open refused");
        return std::unique_ptr<PagedRegion>(new PagedRegion(
            std::make_unique<Impl>(path,std::move(f),info,std::move(opt))));
    }
    if (info.divergent_headers && !std::filesystem::exists(journal))
        invalid("divergent durable header generations without recovery journal");
    if (std::filesystem::exists(journal)) {
        {
            File w(journal,false,opt.io_hook,opt.test_io_chunk_bytes);
            const auto wal=check_wal(w,info); // Entire journal checked BEFORE writing.
            replay_wal(*f,w,info,wal,{},nullptr,opt.writeback_batch_bytes);
        }
        remove_journal(journal,{});
    }
    // Neither the staging journal nor the private page spill is published.
    // Discard only after replaying the published WAL successfully.
    for (const auto& uncommitted : {temp,spill}) {
        if (std::filesystem::exists(uncommitted)) {
            std::filesystem::remove(uncommitted);
            sync_parent(uncommitted);
        }
    }
    return std::unique_ptr<PagedRegion>(new PagedRegion(
        std::make_unique<Impl>(path,std::move(f),info,std::move(opt))));
}
std::uint64_t PagedRegion::capacity() const noexcept { return impl_->disk.cap; }
std::uint64_t PagedRegion::generation() const {
    std::lock_guard lock(impl_->mutex); return impl_->disk.generation;
}
std::size_t PagedRegion::resident_budget() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->max_pages*static_cast<std::size_t>(impl_->opt.page_size);
}
void PagedRegion::set_resident_budget(std::size_t bytes) {
    std::lock_guard lock(impl_->mutex);
    impl_->usable();
    if (bytes<impl_->opt.page_size) throw std::invalid_argument("resident budget below one page");
    const auto new_limit=bytes/impl_->opt.page_size;
    // Reclaim before publishing the smaller limit. Failure leaves the old limit
    // intact and the remaining dirty transaction recoverable / retryable.
    while (impl_->pages.size()>new_limit) impl_->evict_one();
    impl_->max_pages=new_limit;
    impl_->opt.resident_budget=bytes;
}
void PagedRegion::wait_for_prefetch() {
    impl_->drain_prefetch();
}
PagedRegion::Statistics PagedRegion::statistics() const {
    std::lock_guard lock(impl_->mutex);
    auto snapshot=impl_->stats;
    snapshot.committed_read_ops=impl_->committed_direct_ops.load(std::memory_order_relaxed);
    snapshot.committed_read_bytes=impl_->committed_direct_bytes.load(std::memory_order_relaxed);
    return snapshot;
}
void PagedRegion::read(std::uint64_t offset, std::span<std::byte> out) {
    check_range(capacity(),offset,out.size());
    std::lock_guard lock(impl_->mutex); impl_->usable();
    try { impl_->change(offset,out,false); }
    catch (const std::system_error& e) {
        if (e.code()!=std::make_error_code(std::errc::not_enough_memory))
            impl_->needs_reopen=true;
        throw;
    }
    catch (...) { impl_->needs_reopen=true; throw; }
}
void PagedRegion::read_committed(std::uint64_t offset, std::span<std::byte> out) {
    check_range(capacity(),offset,out.size());
    std::shared_lock guard(impl_->committed_gate);
    impl_->usable();
    if (!out.empty()) read_at(*impl_->file,data_start+offset,out);
    impl_->committed_direct_ops.fetch_add(1,std::memory_order_relaxed);
    impl_->committed_direct_bytes.fetch_add(out.size(),std::memory_order_relaxed);
}
void PagedRegion::write(std::uint64_t offset, std::span<const std::byte> in) {
    check_range(capacity(),offset,in.size());
    std::lock_guard lock(impl_->mutex); impl_->usable();
    try { impl_->change(offset,std::span<std::byte>(const_cast<std::byte*>(in.data()),in.size()),true); }
    catch (const std::system_error& e) {
        if (e.code()!=std::make_error_code(std::errc::not_enough_memory))
            impl_->needs_reopen=true;
        throw;
    }
    catch (...) { impl_->needs_reopen=true; throw; }
}
void PagedRegion::rollback() {
    std::lock_guard lock(impl_->mutex); impl_->usable();
    impl_->clear_cache(); impl_->clear_spill();
}
void PagedRegion::commit() {
    std::lock_guard lock(impl_->mutex);
    // WAL staging accesses only the private temp journal and shadow pages.
    // Durable-generation readers may proceed throughout staging; publication
    // takes exclusive ownership before any committed backing bytes change.
    impl_->usable();
    if (impl_->stats.dirty_pages==0) return;
    // On replay failure the poison flag must be visible before any waiting
    // committed reader can acquire the publication gate.
    std::unique_lock committed_guard(impl_->committed_gate,std::defer_lock);
    if (impl_->disk.generation==std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("generation overflow");
    // Sorted in-memory dirty keys cost only O(cache pages). The spill index is
    // scanned on disk and merged in order; no O(transaction pages) RAM array.
    std::vector<std::uint64_t> resident_keys;
    resident_keys.reserve(impl_->pages.size());
    for (const auto& [key,page]:impl_->pages) if (page->dirty) resident_keys.push_back(key);
    std::sort(resident_keys.begin(),resident_keys.end());
    const auto journal=sidecar(impl_->path,".wal"), temp=sidecar(impl_->path,".wal.tmp");
    if (std::filesystem::exists(journal) || std::filesystem::exists(temp))
        invalid("unexpected journal exists; refusing commit");
    try {
        {
            File wal(temp,true,impl_->opt.io_hook,impl_->opt.test_io_chunk_bytes);
            const auto header=make_wal_header(impl_->disk,impl_->stats.dirty_pages);
            write_at(wal,0,header);
            std::uint64_t pos=wal_header_size;
            std::uint64_t emitted=0;
            ++impl_->stats.wal_write_calls;
            const auto batch_limit = impl_->opt.wal_batch_bytes ?
                std::max<std::size_t>(impl_->opt.page_size+wal_record_header_size,
                                      std::min<std::size_t>(1U<<20,impl_->opt.wal_batch_bytes)) : 0;
            std::vector<std::byte> io_batch;
            if (batch_limit) io_batch.reserve(batch_limit);
            auto flush_batch=[&] {
                if (io_batch.empty()) return;
                write_at(wal,pos,io_batch);
                ++impl_->stats.wal_write_calls;
                pos+=io_batch.size();
                io_batch.clear();
            };
            std::vector<std::byte> spilled_data(impl_->opt.page_size);
            auto emit=[&](std::uint64_t key) {
                std::span<const std::byte> data;
                auto cached=impl_->pages.find(key);
                if (cached!=impl_->pages.end() && cached->second->dirty) data=cached->second->data;
                else {
                    if (!impl_->spill) invalid("missing dirty page for commit");
                    impl_->spill->load(key,spilled_data);
                    data=spilled_data;
                }
                std::array<std::byte,wal_record_header_size> rec{};
                put64(rec.data(),key); put64(rec.data()+8,wal_record_checksum(key,data));
                if (!batch_limit) {
                    write_at(wal,pos,rec); pos+=wal_record_header_size;
                    write_at(wal,pos,data); pos+=impl_->opt.page_size;
                    impl_->stats.wal_write_calls+=2;
                } else {
                    if (io_batch.size()+rec.size()+data.size()>batch_limit) flush_batch();
                    io_batch.insert(io_batch.end(),rec.begin(),rec.end());
                    io_batch.insert(io_batch.end(),data.begin(),data.end());
                    impl_->stats.wal_peak_batch_bytes=std::max<std::uint64_t>(
                        impl_->stats.wal_peak_batch_bytes,io_batch.size());
                }
                ++emitted;
            };
            std::size_t resident_at=0;
            if (impl_->spill) impl_->spill->for_each_page([&](std::uint64_t key) {
                while (resident_at<resident_keys.size() && resident_keys[resident_at]<key)
                    emit(resident_keys[resident_at++]);
                emit(key);
                if (resident_at<resident_keys.size() && resident_keys[resident_at]==key)
                    ++resident_at;
            });
            while (resident_at<resident_keys.size()) emit(resident_keys[resident_at++]);
            if (emitted!=impl_->stats.dirty_pages) invalid("transaction dirty-page index mismatch");
            flush_batch();
            wal.sync();
        }
        if (impl_->opt.commit_hook) impl_->opt.commit_hook(CommitStage::staged);
        // The exclusive gate begins BEFORE journal publication and remains
        // held until backing replay is durable and the journal is removed.
        committed_guard.lock();
        publish(temp,journal);
        sync_parent(journal);
        if (impl_->opt.commit_hook) impl_->opt.commit_hook(CommitStage::published);
        {
            File wal(journal,false,impl_->opt.io_hook,impl_->opt.test_io_chunk_bytes);
            const auto info=check_wal(wal,impl_->disk);
            replay_wal(*impl_->file,wal,impl_->disk,info,impl_->opt.commit_hook,
                       &impl_->stats,impl_->opt.writeback_batch_bytes);
        }
        remove_journal(journal,impl_->opt.commit_hook);
        for (const auto key:resident_keys) impl_->pages.at(key)->dirty=false;
        impl_->stats.commit_pages+=impl_->stats.dirty_pages;
        ++impl_->stats.commits;
        impl_->stats.dirty_pages=0;
        impl_->clear_spill();
        impl_->prefetch_covered_until=0;
        ++impl_->prefetch_epoch;
    } catch (...) {
        impl_->needs_reopen=true; // fail closed, even when a temp journal remains
        // Unpublished staging/spill remains for reopen to discard safely.
        throw;
    }
}
} // namespace storam
