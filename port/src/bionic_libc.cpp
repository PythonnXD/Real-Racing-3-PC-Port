#include "bionic_libc.h"
#include "config.h"

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A64/a64.h>
#include <zlib.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

// ---- Thread-local Bionic errno ----
thread_local int tls_bionic_errno = 0;

int* ActiveErrnoPtr() {
    if (CpuRuntime* rt = CpuRuntime::CurrentRuntime(); rt && rt->IsArm32()) {
        return rt->CurrentThreadErrnoPtr();
    }
    return &tls_bionic_errno;
}
void SetBionicErrno(int e) { *ActiveErrnoPtr() = e; }

// ---- Virtual POSIX Socket Table (FDs 512..1023 -> Winsock2 SOCKET, active only in online mode) ----
// Keeps virtual socket FDs disjoint from Windows CRT file descriptors (0..511)
// while still fitting inside Linux's 1024-bit fd_set for select()/FD_SET().
constexpr int kVirtualSocketFdBase = 512;
constexpr int kVirtualSocketFdLimit = 1024;
std::mutex g_sock_mtx;
std::unordered_map<int, SOCKET> g_virt_sockets;
std::unordered_map<int, bool> g_virt_nonblock;
int g_next_sock_fd = kVirtualSocketFdBase;

int AllocVirtSocketFd(SOCKET s, bool nonblock) {
    std::lock_guard<std::mutex> lk(g_sock_mtx);
    for (int tries = 0; tries < (kVirtualSocketFdLimit - kVirtualSocketFdBase); ++tries) {
        int fd = g_next_sock_fd++;
        if (g_next_sock_fd >= kVirtualSocketFdLimit) g_next_sock_fd = kVirtualSocketFdBase;
        if (!g_virt_sockets.count(fd)) {
            g_virt_sockets[fd] = s;
            g_virt_nonblock[fd] = nonblock;
            return fd;
        }
    }
    return -1;
}

bool LookupVirtSocket(int fd, SOCKET& out_s) {
    if (fd < kVirtualSocketFdBase) return false;
    std::lock_guard<std::mutex> lk(g_sock_mtx);
    auto it = g_virt_sockets.find(fd);
    if (it == g_virt_sockets.end()) return false;
    out_s = it->second;
    return true;
}

bool CloseVirtSocket(int fd) {
    if (fd < kVirtualSocketFdBase) return false;
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lk(g_sock_mtx);
        auto it = g_virt_sockets.find(fd);
        if (it == g_virt_sockets.end()) return false;
        s = it->second;
        g_virt_sockets.erase(it);
        g_virt_nonblock.erase(fd);
    }
    closesocket(s);
    return true;
}

int WsaToLinuxErrno(int wsa) {
    switch (wsa) {
        case 0: return 0;
        case WSAEINTR: return 4;
        case WSAEBADF: return 9;
        case WSAEACCES: return 13;
        case WSAEFAULT: return 14;
        case WSAEINVAL: return 22;
        case WSAEMFILE: return 24;
        case WSAEWOULDBLOCK: return 11;   // EAGAIN
        case WSAEINPROGRESS: return 115;  // EINPROGRESS
        case WSAEALREADY: return 114;
        case WSAENOTSOCK: return 88;
        case WSAEMSGSIZE: return 90;
        case WSAEPROTONOSUPPORT: return 93;
        case WSAEOPNOTSUPP: return 95;
        case WSAEAFNOSUPPORT: return 97;
        case WSAEADDRINUSE: return 98;
        case WSAEADDRNOTAVAIL: return 99;
        case WSAENETDOWN: return 100;
        case WSAENETUNREACH: return 101;
        case WSAECONNABORTED: return 103;
        case WSAECONNRESET: return 104;
        case WSAENOBUFS: return 105;
        case WSAEISCONN: return 106;
        case WSAENOTCONN: return 107;
        case WSAESHUTDOWN: return 32;     // EPIPE
        case WSAETIMEDOUT: return 110;
        case WSAECONNREFUSED: return 111;
        case WSAEHOSTUNREACH: return 113;
        default: return 5; // EIO
    }
}

void SyncWsaErrno() {
    SetBionicErrno(WsaToLinuxErrno(WSAGetLastError()));
}

int LinuxAfToWin(int af) {
    if (af == 10) return AF_INET6; // Linux AF_INET6=10 -> Win 23
    return af;
}

int WinAfToLinux(int af) {
    if (af == AF_INET6) return 10;
    return af;
}

// Android Bionic AArch64 struct addrinfo (48 bytes, BSD order):
// ai_canonname is at +24, ai_addr is at +32, ai_next is at +40!
struct LinuxAddrinfo {
    int32_t  ai_flags;
    int32_t  ai_family;
    int32_t  ai_socktype;
    int32_t  ai_protocol;
    uint32_t ai_addrlen;
    uint32_t __pad;
    uint64_t ai_canonname;
    uint64_t ai_addr;
    uint64_t ai_next;
};
static_assert(sizeof(LinuxAddrinfo) == 48, "Bionic AArch64 addrinfo must be 48 bytes");
static_assert(offsetof(LinuxAddrinfo, ai_canonname) == 24, "Bionic ai_canonname must be at +24");
static_assert(offsetof(LinuxAddrinfo, ai_addr) == 32, "Bionic ai_addr must be at +32");
static_assert(offsetof(LinuxAddrinfo, ai_next) == 40, "Bionic ai_next must be at +40");

struct LinuxAddrinfo32 {
    int32_t  ai_flags;
    int32_t  ai_family;
    int32_t  ai_socktype;
    int32_t  ai_protocol;
    uint32_t ai_addrlen;
    uint32_t ai_canonname;
    uint32_t ai_addr;
    uint32_t ai_next;
};
static_assert(sizeof(LinuxAddrinfo32) == 32, "Bionic ARM32 addrinfo must be 32 bytes");

struct LinuxPollFd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct LinuxTimeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct LinuxTimeval32 {
    int32_t tv_sec;
    int32_t tv_usec;
};

struct LinuxHostent {
    uint64_t h_name;
    uint64_t h_aliases;
    int32_t  h_addrtype;
    int32_t  h_length;
    uint64_t h_addr_list;
};

struct LinuxHostent32 {
    uint32_t h_name;
    uint32_t h_aliases;
    int32_t  h_addrtype;
    int32_t  h_length;
    uint32_t h_addr_list;
};

// ARM32 ILP32 zlib z_stream layout (56 bytes).
struct LinuxZStream32 {
    uint32_t next_in;
    uint32_t avail_in;
    uint32_t total_in;
    uint32_t next_out;
    uint32_t avail_out;
    uint32_t total_out;
    uint32_t msg;
    uint32_t state;
    uint32_t zalloc;
    uint32_t zfree;
    uint32_t opaque;
    int32_t  data_type;
    uint32_t adler;
    uint32_t reserved;
};
static_assert(sizeof(LinuxZStream32) == 56, "ARM32 z_stream must be 56 bytes");

std::mutex g_zstream32_mtx;
std::unordered_map<uint32_t, z_stream*> g_zstream32_map;
uint32_t g_next_zstream32_id = 1;

uint32_t RegisterZStream32(z_stream* h) {
    std::lock_guard<std::mutex> lk(g_zstream32_mtx);
    uint32_t id = g_next_zstream32_id++;
    if (id == 0) id = g_next_zstream32_id++;
    g_zstream32_map[id] = h;
    return id;
}

z_stream* LookupZStream32(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_zstream32_mtx);
    auto it = g_zstream32_map.find(id);
    return it != g_zstream32_map.end() ? it->second : nullptr;
}

void RemoveZStream32(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_zstream32_mtx);
    g_zstream32_map.erase(id);
}

void SyncZStream32ToHost(const LinuxZStream32* g, z_stream* h) {
    h->next_in = reinterpret_cast<Bytef*>(static_cast<uintptr_t>(g->next_in));
    h->avail_in = static_cast<uInt>(g->avail_in);
    h->next_out = reinterpret_cast<Bytef*>(static_cast<uintptr_t>(g->next_out));
    h->avail_out = static_cast<uInt>(g->avail_out);
}

void SyncZStream32FromHost(CpuRuntime& cpu, const z_stream* h, LinuxZStream32* g) {
    g->next_in = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h->next_in));
    g->avail_in = static_cast<uint32_t>(h->avail_in);
    g->total_in = static_cast<uint32_t>(h->total_in);
    g->next_out = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h->next_out));
    g->avail_out = static_cast<uint32_t>(h->avail_out);
    g->total_out = static_cast<uint32_t>(h->total_out);
    g->msg = h->msg ? static_cast<uint32_t>(cpu.InternGuestString(h->msg)) : 0u;
    g->data_type = h->data_type;
    g->adler = static_cast<uint32_t>(h->adler);
}

// AArch64 LP64 zlib z_stream layout (112 bytes; uLong is 8 bytes on Linux arm64, 4 bytes on Win64).
struct LinuxZStream {
    uint64_t next_in;     // +0
    uint32_t avail_in;    // +8
    uint32_t _pad0;       // +12
    uint64_t total_in;    // +16
    uint64_t next_out;    // +24
    uint32_t avail_out;   // +32
    uint32_t _pad1;       // +36
    uint64_t total_out;   // +40
    uint64_t msg;         // +48
    uint64_t state;       // +56 (stores host z_stream*)
    uint64_t zalloc;      // +64
    uint64_t zfree;       // +72
    uint64_t opaque;      // +80
    int32_t  data_type;   // +88
    uint32_t _pad2;       // +92
    uint64_t adler;       // +96
    uint64_t reserved;    // +104
};
static_assert(sizeof(LinuxZStream) == 112, "AArch64 LP64 z_stream must be 112 bytes");
static_assert(offsetof(LinuxZStream, total_in) == 16, "total_in offset mismatch");
static_assert(offsetof(LinuxZStream, total_out) == 40, "total_out offset mismatch");
static_assert(offsetof(LinuxZStream, state) == 56, "state offset mismatch");
static_assert(offsetof(LinuxZStream, adler) == 96, "adler offset mismatch");

void SyncZStreamToHost(const LinuxZStream* g, z_stream* h) {
    h->next_in = reinterpret_cast<Bytef*>(g->next_in);
    h->avail_in = static_cast<uInt>(g->avail_in);
    h->next_out = reinterpret_cast<Bytef*>(g->next_out);
    h->avail_out = static_cast<uInt>(g->avail_out);
}

void SyncZStreamFromHost(const z_stream* h, LinuxZStream* g) {
    g->next_in = reinterpret_cast<uint64_t>(h->next_in);
    g->avail_in = static_cast<uint32_t>(h->avail_in);
    g->total_in = static_cast<uint64_t>(h->total_in);
    g->next_out = reinterpret_cast<uint64_t>(h->next_out);
    g->avail_out = static_cast<uint32_t>(h->avail_out);
    g->total_out = static_cast<uint64_t>(h->total_out);
    g->msg = reinterpret_cast<uint64_t>(h->msg);
    g->data_type = h->data_type;
    g->adler = static_cast<uint64_t>(h->adler);
}

bool CopyLinuxSockaddrToWin(const void* guest_sa, int len, sockaddr_storage& out_ss, int& out_len) {
    if (!guest_sa || len < 2 || len > static_cast<int>(sizeof(sockaddr_storage))) return false;
    std::memset(&out_ss, 0, sizeof(out_ss));
    std::memcpy(&out_ss, guest_sa, static_cast<size_t>(len));
    out_ss.ss_family = static_cast<ADDRESS_FAMILY>(LinuxAfToWin(out_ss.ss_family));
    out_len = len;
    return true;
}

void CopyWinSockaddrToLinux(const sockaddr_storage& ss, int ss_len, void* guest_sa, uint32_t* guest_len) {
    if (!guest_sa || !guest_len) return;
    sockaddr_storage tmp = ss;
    tmp.ss_family = static_cast<ADDRESS_FAMILY>(WinAfToLinux(tmp.ss_family));
    int copy_n = std::min<int>(static_cast<int>(*guest_len), ss_len);
    if (copy_n > 0) std::memcpy(guest_sa, &tmp, static_cast<size_t>(copy_n));
    *guest_len = static_cast<uint32_t>(ss_len);
}

int MapWinErrnoToLinux(int e) {
    switch (e) {
        case 0: return 0;
        case EPERM: return 1;
        case ENOENT: return 2;
        case ESRCH: return 3;
        case EINTR: return 4;
        case EIO: return 5;
        case EBADF: return 9;
        case EAGAIN: return 11;
        case ENOMEM: return 12;
        case EACCES: return 13;
        case EFAULT: return 14;
        case EBUSY: return 16;
        case EEXIST: return 17;
        case EXDEV: return 18;
        case ENODEV: return 19;
        case ENOTDIR: return 20;
        case EISDIR: return 21;
        case EINVAL: return 22;
        case ENFILE: return 23;
        case EMFILE: return 24;
        case ENOSPC: return 28;
        case ESPIPE: return 29;
        case EROFS: return 30;
        case EPIPE: return 32;
        case ERANGE: return 34;
        case ENOSYS: return 38;
        case ENOTEMPTY: return 39;
        default: return e;
    }
}

void SyncErrno() { SetBionicErrno(MapWinErrnoToLinux(errno)); }

// ---- Low-4GB-compatible Bionic static data & FILE* / gzFile / DIR* handle tables ----
uint8_t* g_active_sF_base = nullptr;
size_t g_active_sF_stride = 152;
bool g_active_is_arm32 = false;

std::mutex g_file_handle_mtx;
std::unordered_map<uint64_t, FILE*> g_guest_files;
std::unordered_map<uint64_t, gzFile> g_guest_gzfiles;
uint32_t g_next_gz_handle = 0x7A000001u;

uint64_t WrapFilePtr(CpuRuntime& cpu, FILE* fp) {
    if (!fp) return 0;
    if (!cpu.IsArm32()) return reinterpret_cast<uint64_t>(fp);
    // Allocate an 84-byte Bionic ARM32 FILE stub in low-4GB guest memory.
    // Populate _file (int16_t at offset +14) because Android NDK API < 21 fileno() is an inline macro.
    void* slot = cpu.AllocGuestMem(84, 8);
    if (!slot) return 0;
    std::memset(slot, 0, 84);
    int16_t fd16 = static_cast<int16_t>(_fileno(fp));
    std::memcpy(static_cast<uint8_t*>(slot) + 14, &fd16, sizeof(fd16));
    uint64_t h = reinterpret_cast<uint64_t>(slot);
    std::lock_guard<std::mutex> lk(g_file_handle_mtx);
    g_guest_files[h] = fp;
    return h;
}

FILE* ResolveFilePtr(uint64_t guest_fp) {
    if (guest_fp == 0) return nullptr;
    uintptr_t p = static_cast<uintptr_t>(guest_fp);
    if (g_active_sF_base) {
        uintptr_t base = reinterpret_cast<uintptr_t>(g_active_sF_base);
        if (p == base) return stdin;
        if (p == base + g_active_sF_stride) return stdout;
        if (p == base + g_active_sF_stride * 2) return stderr;
    }
    if (g_active_is_arm32) {
        std::lock_guard<std::mutex> lk(g_file_handle_mtx);
        auto it = g_guest_files.find(guest_fp);
        return (it != g_guest_files.end()) ? it->second : nullptr;
    }
    return reinterpret_cast<FILE*>(p);
}

void ReleaseFileHandle(CpuRuntime& cpu, uint64_t guest_fp) {
    if (!cpu.IsArm32() || !guest_fp) return;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_file_handle_mtx);
        found = (g_guest_files.erase(guest_fp) > 0);
    }
    if (found) {
        cpu.FreeGuestMem(reinterpret_cast<void*>(static_cast<uintptr_t>(guest_fp)));
    }
}

uint64_t WrapGzFile(CpuRuntime& cpu, gzFile f) {
    if (!f) return 0;
    if (!cpu.IsArm32()) return reinterpret_cast<uint64_t>(f);
    std::lock_guard<std::mutex> lk(g_file_handle_mtx);
    uint64_t h = g_next_gz_handle++;
    g_guest_gzfiles[h] = f;
    return h;
}

gzFile UnwrapGzFile(CpuRuntime& cpu, uint64_t h) {
    if (!h) return nullptr;
    if (!cpu.IsArm32()) return reinterpret_cast<gzFile>(static_cast<uintptr_t>(h));
    std::lock_guard<std::mutex> lk(g_file_handle_mtx);
    auto it = g_guest_gzfiles.find(h);
    return (it != g_guest_gzfiles.end()) ? it->second : nullptr;
}

void RemoveGzHandle(CpuRuntime& cpu, uint64_t h) {
    if (!cpu.IsArm32() || !h) return;
    std::lock_guard<std::mutex> lk(g_file_handle_mtx);
    g_guest_gzfiles.erase(h);
}

// Bionic/OpenBSD ctype, tolower, and toupper tables (index 0 is EOF=-1, indices 1..256 are 0..255).
void FillCtypeTables(uint8_t ctype_tab[257], int16_t tolower_tab[257], int16_t toupper_tab[257]) {
    ctype_tab[0] = 0;
    tolower_tab[0] = -1;
    toupper_tab[0] = -1;
    for (int c = 0; c < 256; ++c) {
        uint8_t f = 0;
        if (c >= 'A' && c <= 'Z') f |= 0x01;
        if (c >= 'a' && c <= 'z') f |= 0x02;
        if (c >= '0' && c <= '9') f |= 0x04;
        if (c == ' ' || (c >= '\t' && c <= '\r')) f |= 0x08;
        if (c == ' ') f |= 0x80;
        if ((c >= '!' && c <= '/') || (c >= ':' && c <= '@') || (c >= '[' && c <= '`') || (c >= '{' && c <= '~')) f |= 0x10;
        if (c < 0x20 || c == 0x7f) f |= 0x20;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) f |= 0x40;
        ctype_tab[c + 1] = f;
        tolower_tab[c + 1] = static_cast<int16_t>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
        toupper_tab[c + 1] = static_cast<int16_t>((c >= 'a' && c <= 'z') ? (c - ('a' - 'A')) : c);
    }
}

// ---- Dual AAPCS64 / AAPCS32-softfp Variadic / va_list argument reader ----
struct Aapcs64VaList {
    uint64_t __stack;
    uint64_t __gr_top;
    uint64_t __vr_top;
    int32_t  __gr_offs;
    int32_t  __vr_offs;
};

struct ArgReader {
    bool is_arm32 = false;
    bool is_va_list = false;
    CpuContext* ctx = nullptr;
    int next_x = 0;
    int next_d = 0;
    size_t next_stack = 0;
    Aapcs64VaList va64{};
    uint32_t ap32 = 0;

    static ArgReader FromDirect(CpuContext& c, int first_x, int first_d = 0) {
        ArgReader r;
        r.is_arm32 = c.IsArm32();
        r.is_va_list = false;
        r.ctx = &c;
        r.next_x = first_x;
        r.next_d = first_d;
        r.next_stack = 0;
        return r;
    }

    static ArgReader FromVaList(CpuContext& c, uint64_t valist_arg) {
        ArgReader r;
        r.is_arm32 = c.IsArm32();
        r.is_va_list = true;
        r.ctx = &c;
        if (r.is_arm32) {
            // AAPCS32 passes va_list (struct { void* __ap; }) by value in a GPR/stack word.
            r.ap32 = static_cast<uint32_t>(valist_arg);
        } else if (valist_arg) {
            std::memcpy(&r.va64, reinterpret_cast<const void*>(static_cast<uintptr_t>(valist_arg)), sizeof(r.va64));
        }
        return r;
    }

    uint64_t NextPtr() {
        if (is_arm32) {
            if (!is_va_list) {
                return static_cast<uint64_t>(static_cast<uint32_t>(ctx->GetX(next_x++)));
            }
            if (!ap32) return 0;
            uint32_t v = 0;
            std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(ap32)), sizeof(v));
            ap32 += 4;
            return static_cast<uint64_t>(v);
        }
        return NextU64();
    }

    uint64_t NextU64() {
        if (is_arm32) {
            if (!is_va_list) {
                if (next_x & 1) ++next_x;
                uint32_t lo = static_cast<uint32_t>(ctx->GetX(next_x++));
                uint32_t hi = static_cast<uint32_t>(ctx->GetX(next_x++));
                return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            }
            if (!ap32) return 0;
            ap32 = (ap32 + 7u) & ~7u;
            uint64_t v = 0;
            std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(ap32)), sizeof(v));
            ap32 += 8;
            return v;
        }
        if (!is_va_list) {
            if (next_x < 8) return ctx->GetX(next_x++);
            return ctx->ReadStackU64(next_stack++);
        }
        if (va64.__gr_offs < 0) {
            int32_t offs = va64.__gr_offs;
            va64.__gr_offs += 8;
            if (va64.__gr_offs <= 0) {
                uint64_t val = 0;
                std::memcpy(&val, reinterpret_cast<const void*>(va64.__gr_top + offs), sizeof(val));
                return val;
            }
        }
        uint64_t val = 0;
        std::memcpy(&val, reinterpret_cast<const void*>(va64.__stack), sizeof(val));
        va64.__stack += 8;
        return val;
    }

    double NextDouble() {
        if (is_arm32) {
            uint64_t bits = NextU64();
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            return d;
        }
        if (!is_va_list) {
            if (next_d < 8) return ctx->GetD(next_d++);
            uint64_t bits = ctx->ReadStackU64(next_stack++);
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            return d;
        }
        if (va64.__vr_offs < 0) {
            int32_t offs = va64.__vr_offs;
            va64.__vr_offs += 16;
            if (va64.__vr_offs <= 0) {
                double d = 0.0;
                std::memcpy(&d, reinterpret_cast<const void*>(va64.__vr_top + offs), sizeof(d));
                return d;
            }
        }
        double d = 0.0;
        std::memcpy(&d, reinterpret_cast<const void*>(va64.__stack), sizeof(d));
        va64.__stack += 8;
        return d;
    }
};

std::string FormatAapcs64(const char* fmt, ArgReader& args) {
    if (!fmt) return {};
    std::string out;
    out.reserve(128);
    const char* p = fmt;
    while (*p) {
        if (*p != '%') {
            const char* lit_start = p++;
            while (*p && *p != '%') ++p;
            out.append(lit_start, static_cast<size_t>(p - lit_start));
            continue;
        }
        const char* spec_start = p++;
        if (*p == '%') {
            out.push_back('%');
            ++p;
            continue;
        }

        char spec[64];
        size_t spec_len = 0;
        auto push_spec = [&](char ch) {
            if (spec_len + 4 < sizeof(spec)) spec[spec_len++] = ch;
        };
        auto append_spec = [&](const char* s) {
            while (*s && spec_len + 1 < sizeof(spec)) spec[spec_len++] = *s++;
        };
        push_spec('%');

        // Flags
        while (*p && (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0' || *p == '\'')) {
            if (*p != '\'') push_spec(*p);
            ++p;
        }
        // Width
        int width = -1;
        bool has_dyn_width = false;
        if (*p == '*') {
            width = static_cast<int>(args.NextPtr());
            push_spec('*');
            has_dyn_width = true;
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') push_spec(*p++);
        }
        // Precision
        int prec = -1;
        bool has_dyn_prec = false;
        if (*p == '.') {
            push_spec(*p++);
            if (*p == '*') {
                prec = static_cast<int>(args.NextPtr());
                push_spec('*');
                has_dyn_prec = true;
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') push_spec(*p++);
            }
        }
        // Length modifiers
        int lcount = 0;
        bool is_z = false, is_j = false, is_t = false, is_h = false, is_hh = false;
        if (*p == 'h') {
            is_h = true; ++p;
            if (*p == 'h') { is_hh = true; ++p; }
        } else if (*p == 'l') {
            lcount = 1; ++p;
            if (*p == 'l') { lcount = 2; ++p; }
        } else if (*p == 'z') { is_z = true; ++p; }
        else if (*p == 'j') { is_j = true; ++p; }
        else if (*p == 't') { is_t = true; ++p; }
        else if (*p == 'L') { ++p; }

        char conv = *p;
        if (!conv) break;
        ++p;

        char tmp[1024];
        auto fmt_one = [&](const char* final_spec, auto val) {
            int n = 0;
            if (has_dyn_width && has_dyn_prec) n = std::snprintf(tmp, sizeof(tmp), final_spec, width, prec, val);
            else if (has_dyn_width) n = std::snprintf(tmp, sizeof(tmp), final_spec, width, val);
            else if (has_dyn_prec) n = std::snprintf(tmp, sizeof(tmp), final_spec, prec, val);
            else n = std::snprintf(tmp, sizeof(tmp), final_spec, val);
            if (n > 0) {
                if (static_cast<size_t>(n) < sizeof(tmp)) {
                    out.append(tmp, static_cast<size_t>(n));
                } else {
                    std::string big(static_cast<size_t>(n) + 1, '\0');
                    if (has_dyn_width && has_dyn_prec) std::snprintf(big.data(), big.size(), final_spec, width, prec, val);
                    else if (has_dyn_width) std::snprintf(big.data(), big.size(), final_spec, width, val);
                    else if (has_dyn_prec) std::snprintf(big.data(), big.size(), final_spec, prec, val);
                    else std::snprintf(big.data(), big.size(), final_spec, val);
                    out.append(big.data(), static_cast<size_t>(n));
                }
            }
        };

        switch (conv) {
            case 'd': case 'i': {
                bool is64 = args.is_arm32 ? (lcount >= 2 || is_j) : (lcount >= 1 || is_z || is_j || is_t);
                uint64_t raw = is64 ? args.NextU64() : args.NextPtr();
                int64_t v = is64 ? static_cast<int64_t>(raw)
                                 : (is_hh ? static_cast<int8_t>(raw)
                                          : (is_h ? static_cast<int16_t>(raw) : static_cast<int32_t>(raw)));
                append_spec("lld");
                spec[spec_len] = '\0';
                fmt_one(spec, static_cast<long long>(v));
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                bool is64 = args.is_arm32 ? (lcount >= 2 || is_j) : (lcount >= 1 || is_z || is_j || is_t);
                uint64_t raw = is64 ? args.NextU64() : args.NextPtr();
                uint64_t v = is64 ? raw
                                  : (is_hh ? static_cast<uint8_t>(raw)
                                           : (is_h ? static_cast<uint16_t>(raw) : static_cast<uint32_t>(raw)));
                append_spec("ll");
                push_spec(conv);
                spec[spec_len] = '\0';
                fmt_one(spec, static_cast<unsigned long long>(v));
                break;
            }
            case 'p': {
                uint64_t raw = args.NextPtr();
                push_spec('p');
                spec[spec_len] = '\0';
                fmt_one(spec, reinterpret_cast<void*>(raw));
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                double d = args.NextDouble();
                push_spec(conv);
                spec[spec_len] = '\0';
                fmt_one(spec, d);
                break;
            }
            case 'c': {
                int c = static_cast<int>(args.NextPtr());
                push_spec('c');
                spec[spec_len] = '\0';
                fmt_one(spec, c);
                break;
            }
            case 's': {
                const char* s = reinterpret_cast<const char*>(args.NextPtr());
                push_spec('s');
                spec[spec_len] = '\0';
                fmt_one(spec, s ? s : "(null)");
                break;
            }
            case 'n': {
                uint64_t ptr = args.NextPtr();
                if (ptr) {
                    bool is64 = args.is_arm32 ? (lcount >= 2) : (lcount >= 1);
                    if (is64) *reinterpret_cast<int64_t*>(ptr) = static_cast<int64_t>(out.size());
                    else *reinterpret_cast<int32_t*>(ptr) = static_cast<int32_t>(out.size());
                }
                break;
            }
            default:
                out.append(spec_start, static_cast<size_t>(p - spec_start));
                break;
        }
    }
    return out;
}

int SscanfAapcs64(const char* input, const char* fmt, ArgReader& args) {
    if (!input || !fmt) return -1;
    const char* s = input;
    const char* f = fmt;
    int assigned = 0;

    while (*f) {
        if (std::isspace(static_cast<unsigned char>(*f))) {
            while (std::isspace(static_cast<unsigned char>(*f))) ++f;
            while (std::isspace(static_cast<unsigned char>(*s))) ++s;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) break;
            ++s; ++f;
            continue;
        }
        ++f;
        if (*f == '%') {
            if (*s != '%') break;
            ++s; ++f;
            continue;
        }
        bool suppress = false;
        if (*f == '*') { suppress = true; ++f; }
        int width = 0;
        while (*f >= '0' && *f <= '9') { width = width * 10 + (*f - '0'); ++f; }
        int lcount = 0;
        bool is_h = false, is_hh = false;
        if (*f == 'h') { is_h = true; ++f; if (*f == 'h') { is_hh = true; ++f; } }
        else if (*f == 'l') { lcount = 1; ++f; if (*f == 'l') { lcount = 2; ++f; } }
        else if (*f == 'z' || *f == 'j' || *f == 't') { lcount = 1; ++f; }

        char conv = *f++;
        if (conv == 'n') {
            if (!suppress) {
                uint64_t ptr = args.NextU64();
                if (ptr) *reinterpret_cast<int32_t*>(ptr) = static_cast<int32_t>(s - input);
            }
            continue;
        }
        if (conv != 'c' && conv != '[') {
            while (std::isspace(static_cast<unsigned char>(*s))) ++s;
        }
        if (!*s) return assigned > 0 ? assigned : -1;

        auto read_token = [&](int max_w) {
            std::string tok;
            while (*s && !std::isspace(static_cast<unsigned char>(*s)) && (max_w == 0 || static_cast<int>(tok.size()) < max_w)) {
                tok.push_back(*s++);
            }
            return tok;
        };

        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : (conv == 'i' ? 0 : 10));
            std::string slice = width > 0 ? std::string(s, std::min<size_t>(static_cast<size_t>(width), std::strlen(s))) : std::string(s);
            char* endp = nullptr;
            uint64_t val = (conv == 'd' || conv == 'i')
                ? static_cast<uint64_t>(std::strtoll(slice.c_str(), &endp, base))
                : std::strtoull(slice.c_str(), &endp, base);
            if (endp == slice.c_str()) break;
            s += (endp - slice.c_str());
            if (!suppress) {
                uint64_t ptr = args.NextU64();
                if (ptr) {
                    if (lcount >= 1) *reinterpret_cast<uint64_t*>(ptr) = val;
                    else if (is_hh) *reinterpret_cast<uint8_t*>(ptr) = static_cast<uint8_t>(val);
                    else if (is_h) *reinterpret_cast<uint16_t*>(ptr) = static_cast<uint16_t>(val);
                    else *reinterpret_cast<uint32_t*>(ptr) = static_cast<uint32_t>(val);
                }
                ++assigned;
            }
        } else if (conv == 'f' || conv == 'e' || conv == 'g' || conv == 'F' || conv == 'E' || conv == 'G') {
            std::string slice = width > 0 ? std::string(s, std::min<size_t>(static_cast<size_t>(width), std::strlen(s))) : std::string(s);
            char* endp = nullptr;
            double val = std::strtod(slice.c_str(), &endp);
            if (endp == slice.c_str()) break;
            s += (endp - slice.c_str());
            if (!suppress) {
                uint64_t ptr = args.NextU64();
                if (ptr) {
                    if (lcount >= 1) *reinterpret_cast<double*>(ptr) = val;
                    else *reinterpret_cast<float*>(ptr) = static_cast<float>(val);
                }
                ++assigned;
            }
        } else if (conv == 's') {
            std::string tok = read_token(width);
            if (tok.empty()) break;
            if (!suppress) {
                char* dst = reinterpret_cast<char*>(args.NextU64());
                if (dst) std::memcpy(dst, tok.c_str(), tok.size() + 1);
                ++assigned;
            }
        } else if (conv == 'c') {
            int n = width > 0 ? width : 1;
            char* dst = suppress ? nullptr : reinterpret_cast<char*>(args.NextU64());
            int got = 0;
            while (got < n && *s) {
                if (dst) dst[got] = *s;
                ++s; ++got;
            }
            if (got < n) break;
            if (!suppress) ++assigned;
        } else if (conv == '[') {
            bool invert = false;
            if (*f == '^') { invert = true; ++f; }
            bool set[256]{};
            bool first = true;
            while (*f && (*f != ']' || first)) {
                first = false;
                unsigned char c1 = static_cast<unsigned char>(*f++);
                if (*f == '-' && f[1] && f[1] != ']') {
                    ++f;
                    unsigned char c2 = static_cast<unsigned char>(*f++);
                    for (unsigned int c = c1; c <= c2; ++c) set[c] = true;
                } else {
                    set[c1] = true;
                }
            }
            if (*f == ']') ++f;
            std::string tok;
            while (*s && (width == 0 || static_cast<int>(tok.size()) < width)) {
                bool in = set[static_cast<unsigned char>(*s)];
                if (invert ? in : !in) break;
                tok.push_back(*s++);
            }
            if (tok.empty()) break;
            if (!suppress) {
                char* dst = reinterpret_cast<char*>(args.NextU64());
                if (dst) std::memcpy(dst, tok.c_str(), tok.size() + 1);
                ++assigned;
            }
        } else {
            break;
        }
    }
    return assigned;
}

// Fast C-locale scanner for common fscanf/sscanf format strings without UCRT locale/format parser overhead.
inline bool IsAsciiSpaceFast(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

inline bool IsSimpleScanfFormat(const char* fmt, int& out_nargs) {
    int nargs = 0;
    for (const char* p = fmt; *p; ) {
        if (*p != '%') { ++p; continue; }
        ++p;
        if (!*p || *p == '%') return false;
        bool suppress = false;
        if (*p == '*') { suppress = true; ++p; }
        while (*p >= '0' && *p <= '9') ++p;
        if (*p == 'h') {
            ++p;
            if (*p == 'h') ++p;
        } else if (*p == 'l') {
            ++p;
            if (*p == 'l') ++p;
        }
        char conv = *p;
        if (conv == '[') {
            ++p;
            if (*p == '^') ++p;
            if (*p == ']') ++p;
            while (*p && *p != ']') ++p;
            if (*p != ']') return false;
            ++p;
            if (!suppress) {
                ++nargs;
                if (nargs > 16) return false;
            }
        } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X' ||
                   conv == 'f' || conv == 'e' || conv == 'g' || conv == 'E' || conv == 'G' ||
                   conv == 's' || conv == 'c') {
            ++p;
            if (!suppress) {
                ++nargs;
                if (nargs > 16) return false;
            }
        } else {
            return false;
        }
    }
    out_nargs = nargs;
    return true;
}

struct StrScanSrc {
    const char* p;
    inline int Get() { return *p ? static_cast<unsigned char>(*p++) : EOF; }
    inline void Unget(int ch) { if (ch != EOF) --p; }
};

struct FileScanSrc {
    FILE* fp;
    inline int Get() { return _fgetc_nolock(fp); }
    inline void Unget(int ch) { if (ch != EOF) _ungetc_nolock(ch, fp); }
};

struct FileLockGuard {
    FILE* fp;
    explicit FileLockGuard(FILE* f) : fp(f) { _lock_file(fp); }
    ~FileLockGuard() { _unlock_file(fp); }
};

template <typename Src>
int FastScanImpl(Src& src, const char* fmt, bool is_arm32, void* const* args) {
    int assigned = 0;
    int arg_idx = 0;
    const char* f = fmt;

    auto skip_ws = [&]() {
        int ch = src.Get();
        while (IsAsciiSpaceFast(ch)) ch = src.Get();
        if (ch != EOF) src.Unget(ch);
    };

    while (*f) {
        if (IsAsciiSpaceFast(static_cast<unsigned char>(*f))) {
            while (IsAsciiSpaceFast(static_cast<unsigned char>(*f))) ++f;
            skip_ws();
            continue;
        }
        if (*f != '%') {
            int ch = src.Get();
            if (ch == EOF) return assigned > 0 ? assigned : EOF;
            if (ch != static_cast<unsigned char>(*f)) {
                src.Unget(ch);
                return assigned;
            }
            ++f;
            continue;
        }
        ++f;
        bool suppress = false;
        if (*f == '*') { suppress = true; ++f; }
        int width = 0;
        while (*f >= '0' && *f <= '9') {
            width = width * 10 + (*f - '0');
            ++f;
        }
        int lcount = 0;
        int hcount = 0;
        if (*f == 'h') {
            hcount = 1;
            ++f;
            if (*f == 'h') { hcount = 2; ++f; }
        } else if (*f == 'l') {
            lcount = 1;
            ++f;
            if (*f == 'l') { lcount = 2; ++f; }
        }
        const char conv = *f++;
        void* dst = suppress ? nullptr : args[arg_idx++];

        if (conv == 'c') {
            const int want = width > 0 ? width : 1;
            char* out = static_cast<char*>(dst);
            int got = 0;
            while (got < want) {
                int ch = src.Get();
                if (ch == EOF) return (got == 0 && assigned == 0) ? EOF : assigned;
                if (out) out[got] = static_cast<char>(ch);
                ++got;
            }
            if (!suppress) ++assigned;
            continue;
        }

        if (conv == '[') {
            bool invert = false;
            if (*f == '^') { invert = true; ++f; }
            uint8_t set[256]{};
            bool first = true;
            while (*f && (*f != ']' || first)) {
                first = false;
                unsigned char c1 = static_cast<unsigned char>(*f++);
                if (*f == '-' && f[1] && f[1] != ']') {
                    ++f;
                    unsigned char c2 = static_cast<unsigned char>(*f++);
                    if (c1 <= c2) {
                        for (unsigned int c = c1; c <= c2; ++c) set[c] = 1;
                    } else {
                        set[c1] = 1; set['-'] = 1; set[c2] = 1;
                    }
                } else {
                    set[c1] = 1;
                }
            }
            if (*f == ']') ++f;

            int ch = src.Get();
            if (ch == EOF) return assigned > 0 ? assigned : EOF;
            char* out = static_cast<char*>(dst);
            int n = 0;
            while (ch != EOF) {
                const bool in = (set[static_cast<unsigned char>(ch)] != 0);
                if (invert ? in : !in) break;
                if (out) out[n] = static_cast<char>(ch);
                ++n;
                if (width > 0 && n >= width) {
                    ch = EOF;
                    break;
                }
                ch = src.Get();
            }
            if (ch != EOF) src.Unget(ch);
            if (n == 0) return assigned;
            if (out) out[n] = '\0';
            if (!suppress) ++assigned;
            continue;
        }

        skip_ws();

        if (conv == 's') {
            int ch = src.Get();
            if (ch == EOF) return assigned > 0 ? assigned : EOF;
            char* out = static_cast<char*>(dst);
            int n = 0;
            while (ch != EOF && !IsAsciiSpaceFast(ch)) {
                if (out) out[n] = static_cast<char>(ch);
                ++n;
                if (width > 0 && n >= width) {
                    ch = EOF;
                    break;
                }
                ch = src.Get();
            }
            if (ch != EOF) src.Unget(ch);
            if (out) out[n] = '\0';
            if (!suppress) ++assigned;
            continue;
        }

        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X') {
            int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : (conv == 'i' ? 0 : 10));
            const int limit = (width > 0 && width < 63) ? width : 63;
            char buf[64];
            int n = 0;
            int ch = src.Get();
            if (ch == EOF) return assigned > 0 ? assigned : EOF;
            bool neg = false;
            if (ch == '+' || ch == '-') {
                neg = (ch == '-');
                buf[n++] = static_cast<char>(ch);
                if (n >= limit) return assigned;
                ch = src.Get();
            }
            int digits = 0;
            if ((base == 16 || base == 0) && ch == '0' && n < limit) {
                buf[n++] = '0';
                ++digits;
                if (n < limit) {
                    ch = src.Get();
                    if (ch == 'x' || ch == 'X') {
                        buf[n++] = static_cast<char>(ch);
                        base = 16;
                        digits = 0;
                        if (n < limit) ch = src.Get();
                        else ch = EOF;
                    } else if (base == 0) {
                        base = 8;
                    }
                } else {
                    if (base == 0) base = 8;
                    ch = EOF;
                }
            } else if (base == 0) {
                base = 10;
            }
            auto is_dig = [base](int c) -> bool {
                if (base == 8) return c >= '0' && c <= '7';
                if (c >= '0' && c <= '9') return true;
                if (base == 16 && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return true;
                return false;
            };
            while (ch != EOF && is_dig(ch)) {
                if (n < 63) buf[n++] = static_cast<char>(ch);
                ++digits;
                if (width > 0 && n >= width) {
                    ch = EOF;
                    break;
                }
                ch = src.Get();
            }
            if (ch != EOF) src.Unget(ch);
            if (digits == 0) return assigned;
            buf[n] = '\0';

            if (!suppress && dst) {
                const bool is_64 = (lcount >= 2) || (!is_arm32 && lcount == 1);
                const char* mp = buf;
                if (*mp == '+' || *mp == '-') ++mp;
                if (base == 16 && mp[0] == '0' && (mp[1] == 'x' || mp[1] == 'X')) mp += 2;
                if (conv == 'd' || conv == 'i') {
                    int64_t val = 0;
                    if (base == 10) {
                        const char* p0 = (buf[0] == '+') ? (buf + 1) : buf;
                        auto res = std::from_chars(p0, buf + n, val, 10);
                        if (res.ec == std::errc::result_out_of_range) {
                            val = std::strtoll(buf, nullptr, 10);
                        }
                    } else {
                        uint64_t uval = 0;
                        auto res = std::from_chars(mp, buf + n, uval, base);
                        if (res.ec == std::errc::result_out_of_range) {
                            val = std::strtoll(buf, nullptr, base);
                        } else {
                            val = neg ? static_cast<int64_t>(~uval + 1ULL) : static_cast<int64_t>(uval);
                        }
                    }
                    if (is_64) *static_cast<int64_t*>(dst) = val;
                    else if (hcount >= 2) *static_cast<int8_t*>(dst) = static_cast<int8_t>(val);
                    else if (hcount == 1) *static_cast<int16_t*>(dst) = static_cast<int16_t>(val);
                    else *static_cast<int32_t*>(dst) = static_cast<int32_t>(val);
                } else {
                    uint64_t uval = 0;
                    auto res = std::from_chars(mp, buf + n, uval, base);
                    if (res.ec == std::errc::result_out_of_range) {
                        uval = std::strtoull(buf, nullptr, base);
                    } else if (neg) {
                        uval = ~uval + 1ULL;
                    }
                    if (is_64) *static_cast<uint64_t*>(dst) = uval;
                    else if (hcount >= 2) *static_cast<uint8_t*>(dst) = static_cast<uint8_t>(uval);
                    else if (hcount == 1) *static_cast<uint16_t*>(dst) = static_cast<uint16_t>(uval);
                    else *static_cast<uint32_t*>(dst) = static_cast<uint32_t>(uval);
                }
            }
            if (!suppress) ++assigned;
            continue;
        }

        // Float: %f / %e / %g / %E / %G
        {
            const int limit = (width > 0 && width < 127) ? width : 127;
            char buf[128];
            int n = 0;
            int ch = src.Get();
            if (ch == EOF) return assigned > 0 ? assigned : EOF;
            if (ch == '+' || ch == '-') {
                buf[n++] = static_cast<char>(ch);
                if (n >= limit) return assigned;
                ch = src.Get();
            }
            if (ch == 'i' || ch == 'I' || ch == 'n' || ch == 'N') {
                while (ch != EOF && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))) {
                    if (n < 127) buf[n++] = static_cast<char>(ch);
                    if (width > 0 && n >= width) { ch = EOF; break; }
                    ch = src.Get();
                }
                if (ch != EOF) src.Unget(ch);
                buf[n] = '\0';
                char* endp = nullptr;
                double dv = std::strtod(buf, &endp);
                if (endp == buf) return assigned;
                if (!suppress && dst) {
                    if (lcount >= 1) *static_cast<double*>(dst) = dv;
                    else *static_cast<float*>(dst) = static_cast<float>(dv);
                }
                if (!suppress) ++assigned;
                continue;
            }
            int sig_digits = 0;
            while (ch >= '0' && ch <= '9') {
                if (n < 127) buf[n++] = static_cast<char>(ch);
                ++sig_digits;
                if (width > 0 && n >= width) { ch = EOF; break; }
                ch = src.Get();
            }
            if (ch == '.' && (width == 0 || n < width)) {
                if (n < 127) buf[n++] = '.';
                if (width > 0 && n >= width) {
                    ch = EOF;
                } else {
                    ch = src.Get();
                    while (ch >= '0' && ch <= '9') {
                        if (n < 127) buf[n++] = static_cast<char>(ch);
                        ++sig_digits;
                        if (width > 0 && n >= width) { ch = EOF; break; }
                        ch = src.Get();
                    }
                }
            }
            if (sig_digits == 0) {
                if (ch != EOF) src.Unget(ch);
                return assigned;
            }
            if ((ch == 'e' || ch == 'E') && (width == 0 || n < width)) {
                if (n < 127) buf[n++] = static_cast<char>(ch);
                if (width > 0 && n >= width) return assigned;
                ch = src.Get();
                if ((ch == '+' || ch == '-') && (width == 0 || n < width)) {
                    if (n < 127) buf[n++] = static_cast<char>(ch);
                    if (width > 0 && n >= width) return assigned;
                    ch = src.Get();
                }
                int exp_digits = 0;
                while (ch >= '0' && ch <= '9') {
                    if (n < 127) buf[n++] = static_cast<char>(ch);
                    ++exp_digits;
                    if (width > 0 && n >= width) { ch = EOF; break; }
                    ch = src.Get();
                }
                if (ch != EOF) src.Unget(ch);
                if (exp_digits == 0) return assigned;
            } else if (ch != EOF) {
                src.Unget(ch);
            }
            buf[n] = '\0';

            if (!suppress && dst) {
                const char* p0 = (buf[0] == '+') ? (buf + 1) : buf;
                if (lcount >= 1) {
                    double val = 0.0;
                    auto res = std::from_chars(p0, buf + n, val);
                    if (res.ec != std::errc{}) val = std::strtod(buf, nullptr);
                    *static_cast<double*>(dst) = val;
                } else {
                    float val = 0.0f;
                    auto res = std::from_chars(p0, buf + n, val);
                    if (res.ec != std::errc{}) val = std::strtof(buf, nullptr);
                    *static_cast<float*>(dst) = val;
                }
            }
            if (!suppress) ++assigned;
        }
    }
    return assigned;
}

// ---- Stat / Dir helpers ----
void FillBionicStat(const struct _stat64& ws, BionicStat64& bs) {
    std::memset(&bs, 0, sizeof(bs));
    bs.st_dev = ws.st_dev;
    bs.st_ino = ws.st_ino ? ws.st_ino : 1;
    uint32_t mode = 0;
    if (ws.st_mode & _S_IFDIR) mode |= 0040000 | 0755;
    else mode |= 0100000 | 0644;
    bs.st_mode = mode;
    bs.st_nlink = ws.st_nlink ? ws.st_nlink : 1;
    bs.st_size = ws.st_size;
    bs.st_blksize = 4096;
    bs.st_blocks = (ws.st_size + 511) / 512;
    bs.st_atime_sec = ws.st_atime;
    bs.st_mtime_sec = ws.st_mtime;
    bs.st_ctime_sec = ws.st_ctime;
}

void FillBionicStat32(const struct _stat64& ws, BionicStat32& bs) {
    std::memset(&bs, 0, sizeof(bs));
    bs.st_dev = ws.st_dev;
    bs.__st_ino = ws.st_ino ? static_cast<uint32_t>(ws.st_ino) : 1u;
    bs.st_ino = ws.st_ino ? static_cast<uint64_t>(ws.st_ino) : 1ULL;
    uint32_t mode = 0;
    if (ws.st_mode & _S_IFDIR) mode |= 0040000 | 0755;
    else mode |= 0100000 | 0644;
    bs.st_mode = mode;
    bs.st_nlink = ws.st_nlink ? static_cast<uint32_t>(ws.st_nlink) : 1u;
    bs.st_size = ws.st_size;
    bs.st_blksize = 4096;
    bs.st_blocks = static_cast<uint64_t>((ws.st_size + 511) / 512);
    bs.st_atime_sec = static_cast<uint32_t>(ws.st_atime);
    bs.st_mtime_sec = static_cast<uint32_t>(ws.st_mtime);
    bs.st_ctime_sec = static_cast<uint32_t>(ws.st_ctime);
}

void FillBionicStatFromVfs(const VfsStatResult& st, BionicStat64& bs) {
    std::memset(&bs, 0, sizeof(bs));
    bs.st_dev = 1;
    bs.st_ino = 1;
    bs.st_mode = st.is_dir ? (0040000u | 0755u) : (0100000u | 0644u);
    bs.st_nlink = 1;
    bs.st_size = st.size;
    bs.st_blksize = 4096;
    bs.st_blocks = (st.size + 511) / 512;
    bs.st_atime_sec = st.atime_sec;
    bs.st_mtime_sec = st.mtime_sec;
    bs.st_ctime_sec = st.ctime_sec;
}

void FillBionicStat32FromVfs(const VfsStatResult& st, BionicStat32& bs) {
    std::memset(&bs, 0, sizeof(bs));
    bs.st_dev = 1;
    bs.__st_ino = 1u;
    bs.st_ino = 1ULL;
    bs.st_mode = st.is_dir ? (0040000u | 0755u) : (0100000u | 0644u);
    bs.st_nlink = 1u;
    bs.st_size = st.size;
    bs.st_blksize = 4096;
    bs.st_blocks = static_cast<uint64_t>((st.size + 511) / 512);
    bs.st_atime_sec = static_cast<uint32_t>(st.atime_sec);
    bs.st_mtime_sec = static_cast<uint32_t>(st.mtime_sec);
    bs.st_ctime_sec = static_cast<uint32_t>(st.ctime_sec);
}

struct HostDir {
    std::vector<std::pair<std::string, uint8_t>> entries;
    size_t idx = 0;
    BionicDirent* cur = nullptr; // allocated via cpu.AllocGuestMem so < 4GB in Arm32
};
std::mutex g_dir_mtx;
std::unordered_map<uint64_t, std::unique_ptr<HostDir>> g_dirs;
uint32_t g_next_dir_handle = 0x7B000001u;

// ---- Pthread / Sem / Emutls state ----
struct HostMutex {
    std::recursive_mutex mtx;
};

struct HostCond {
    std::condition_variable_any cv;
};

struct HostRwLock {
    std::shared_mutex rw;
};

struct HostSem {
    std::mutex mtx;
    std::condition_variable cv;
    unsigned int count = 0;
};

struct HostThread {
    std::thread th;
    std::atomic<bool> done{false};
    uint64_t retval = 0;
    bool detached = false;
};

std::mutex g_sync_map_mtx;
std::unordered_map<uint64_t, std::shared_ptr<HostMutex>> g_mutexes;
std::unordered_map<uint64_t, std::shared_ptr<HostCond>> g_conds;
std::unordered_map<uint64_t, std::shared_ptr<HostRwLock>> g_rwlocks;
std::unordered_map<uint64_t, std::shared_ptr<HostSem>> g_sems;
std::unordered_map<uint64_t, std::shared_ptr<HostThread>> g_threads;
std::atomic<uint64_t> g_next_tid{100};
std::atomic<uint32_t> g_next_key{1};

std::shared_ptr<HostMutex> GetMutex(uint64_t addr) {
    std::lock_guard<std::mutex> lk(g_sync_map_mtx);
    auto& ptr = g_mutexes[addr];
    if (!ptr) ptr = std::make_shared<HostMutex>();
    return ptr;
}
std::shared_ptr<HostCond> GetCond(uint64_t addr) {
    std::lock_guard<std::mutex> lk(g_sync_map_mtx);
    auto& ptr = g_conds[addr];
    if (!ptr) ptr = std::make_shared<HostCond>();
    return ptr;
}
std::shared_ptr<HostRwLock> GetRwLock(uint64_t addr) {
    std::lock_guard<std::mutex> lk(g_sync_map_mtx);
    auto& ptr = g_rwlocks[addr];
    if (!ptr) ptr = std::make_shared<HostRwLock>();
    return ptr;
}
std::shared_ptr<HostSem> GetSem(uint64_t addr) {
    std::lock_guard<std::mutex> lk(g_sync_map_mtx);
    auto& ptr = g_sems[addr];
    if (!ptr) ptr = std::make_shared<HostSem>();
    return ptr;
}

struct Emutls32Map {
    CpuRuntime* cpu = nullptr;
    std::shared_ptr<std::atomic<bool>> alive;
    std::unordered_map<uint64_t, void*> slots;

    void Clear() {
        if (cpu && alive && alive->load(std::memory_order_acquire)) {
            for (auto& kv : slots) {
                if (kv.second) cpu->FreeGuestMem(kv.second);
            }
        }
        slots.clear();
    }

    ~Emutls32Map() { Clear(); }
};
thread_local Emutls32Map tls_emutls32_map;

thread_local std::unordered_map<uint32_t, uint64_t> tls_pthread_keys;
thread_local std::unordered_map<uint64_t, std::vector<uint8_t>> tls_emutls_slots;
thread_local uint64_t tls_my_pthread_id = 1;

// ---- Guest qsort helper (re-entrant, thread-safe, low-4GB tmp buffer for Arm32) ----
void GuestQuickSort(CpuRuntime& cpu, uint8_t* base, size_t n, size_t sz, uint64_t cmp_fn, uint8_t* tmp) {
    if (n <= 1) return;
    if (n <= 16) {
        for (size_t i = 1; i < n; ++i) {
            std::memcpy(tmp, base + i * sz, sz);
            size_t j = i;
            while (j > 0) {
                int c = static_cast<int>(cpu.CallGuest(cmp_fn, {reinterpret_cast<uint64_t>(base + (j - 1) * sz),
                                                                reinterpret_cast<uint64_t>(tmp)}));
                if (c <= 0) break;
                std::memcpy(base + j * sz, base + (j - 1) * sz, sz);
                --j;
            }
            std::memcpy(base + j * sz, tmp, sz);
        }
        return;
    }
    size_t mid = n / 2;
    auto swap_elem = [&](size_t a, size_t b) {
        if (a == b) return;
        std::memcpy(tmp, base + a * sz, sz);
        std::memcpy(base + a * sz, base + b * sz, sz);
        std::memcpy(base + b * sz, tmp, sz);
    };
    swap_elem(mid, n - 1);
    uint64_t pivot_addr = reinterpret_cast<uint64_t>(base + (n - 1) * sz);
    size_t store = 0;
    for (size_t i = 0; i < n - 1; ++i) {
        int c = static_cast<int>(cpu.CallGuest(cmp_fn, {reinterpret_cast<uint64_t>(base + i * sz), pivot_addr}));
        if (c < 0) {
            swap_elem(i, store++);
        }
    }
    swap_elem(store, n - 1);
    GuestQuickSort(cpu, base, store, sz, cmp_fn, tmp);
    GuestQuickSort(cpu, base + (store + 1) * sz, n - store - 1, sz, cmp_fn, tmp);
}

// ---- Custom dlopen handles (low-32-bit opaque handles) ----
struct DlHandle {
    std::string name;
    bool is_self = false;
};
std::mutex g_dl_mtx;
std::unordered_map<uint64_t, std::unique_ptr<DlHandle>> g_dl_handles;
uint32_t g_next_dl_handle = 0x7C000001u;
thread_local std::string tls_dlerror;

// ---- IEEE754 double -> binary128 helper (for AArch64 strtold/wcstold) ----
Dynarmic::A64::Vector DoubleToBinary128(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(d));
    uint64_t sign = (bits >> 63) & 1;
    uint64_t exp = (bits >> 52) & 0x7FF;
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFULL;
    if (exp == 0 && frac == 0) {
        return {0, sign << 63};
    }
    if (exp == 0x7FF) {
        return {0, (sign << 63) | (0x7FFFULL << 48) | (frac ? (1ULL << 47) : 0)};
    }
    uint64_t exp128 = exp - 1023 + 16383;
    uint64_t hi = (sign << 63) | (exp128 << 48) | (frac >> 4);
    uint64_t lo = frac << 60;
    return {lo, hi};
}

// ---- Linux tm structs (56 bytes on AArch64 LP64, 44 bytes on ARM32 ILP32) ----
struct LinuxTm {
    int32_t tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    int32_t _pad;
    int64_t tm_gmtoff;
    uint64_t tm_zone;
};
struct LinuxTm32 {
    int32_t tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    int32_t tm_gmtoff;
    uint32_t tm_zone;
};
static_assert(sizeof(LinuxTm32) == 44, "ARM32 struct tm must be 44 bytes");
static const char* kUtcZone = "UTC";
thread_local LinuxTm tls_tm{};

void FillLinuxTm(const std::tm& src, LinuxTm& dst) {
    dst.tm_sec = src.tm_sec;
    dst.tm_min = src.tm_min;
    dst.tm_hour = src.tm_hour;
    dst.tm_mday = src.tm_mday;
    dst.tm_mon = src.tm_mon;
    dst.tm_year = src.tm_year;
    dst.tm_wday = src.tm_wday;
    dst.tm_yday = src.tm_yday;
    dst.tm_isdst = src.tm_isdst;
    dst._pad = 0;
    dst.tm_gmtoff = 0;
    dst.tm_zone = reinterpret_cast<uint64_t>(kUtcZone);
}

void FillLinuxTm32(CpuRuntime& cpu, const std::tm& src, LinuxTm32& dst) {
    dst.tm_sec = src.tm_sec;
    dst.tm_min = src.tm_min;
    dst.tm_hour = src.tm_hour;
    dst.tm_mday = src.tm_mday;
    dst.tm_mon = src.tm_mon;
    dst.tm_year = src.tm_year;
    dst.tm_wday = src.tm_wday;
    dst.tm_yday = src.tm_yday;
    dst.tm_isdst = src.tm_isdst;
    dst.tm_gmtoff = 0;
    dst.tm_zone = static_cast<uint32_t>(cpu.InternGuestString(kUtcZone));
}

// ---- Guest-side dl_phdr_info structs ----
struct LinuxDlPhdrInfo {
    uint64_t dlpi_addr;
    uint64_t dlpi_name;
    uint64_t dlpi_phdr;
    uint16_t dlpi_phnum;
    uint16_t _pad[3];
};
struct LinuxDlPhdrInfo32 {
    uint32_t dlpi_addr;
    uint32_t dlpi_name;
    uint32_t dlpi_phdr;
    uint16_t dlpi_phnum;
    uint16_t _pad;
};

// Guest-side Bionic struct lconv layouts (10 char* pointers + 14 char flags).
struct LinuxLconv64 {
    uint64_t decimal_point;
    uint64_t thousands_sep;
    uint64_t grouping;
    uint64_t int_curr_symbol;
    uint64_t currency_symbol;
    uint64_t mon_decimal_point;
    uint64_t mon_thousands_sep;
    uint64_t mon_grouping;
    uint64_t positive_sign;
    uint64_t negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    char int_p_cs_precedes;
    char int_p_sep_by_space;
    char int_n_cs_precedes;
    char int_n_sep_by_space;
    char int_p_sign_posn;
    char int_n_sign_posn;
    char _pad[2];
};

struct LinuxLconv32 {
    uint32_t decimal_point;
    uint32_t thousands_sep;
    uint32_t grouping;
    uint32_t int_curr_symbol;
    uint32_t currency_symbol;
    uint32_t mon_decimal_point;
    uint32_t mon_thousands_sep;
    uint32_t mon_grouping;
    uint32_t positive_sign;
    uint32_t negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    char int_p_cs_precedes;
    char int_p_sep_by_space;
    char int_n_cs_precedes;
    char int_n_sep_by_space;
    char int_p_sign_posn;
    char int_n_sign_posn;
    char _pad[2];
};

// Static data page layout (4096 bytes allocated via cpu_.AllocVirtual so < 4GB in Arm32).
struct BionicDataPage {
    alignas(16) uint8_t sF[3 * 152]; // +0
    uint64_t stdout_ptr64;
    uint64_t stderr_ptr64;
    uint32_t stdout_ptr32;
    uint32_t stderr_ptr32;
    uint64_t ctype_ptr64;
    uint32_t ctype_ptr32;
    uint64_t tolower_ptr64;
    uint32_t tolower_ptr32;
    uint64_t toupper_ptr64;
    uint32_t toupper_ptr32;
    int64_t  timezone_val;
    uint64_t stack_chk_guard64;
    uint32_t stack_chk_guard32;
    uint8_t  ctype_tab[257];
    uint8_t  _pad0[7];
    int16_t  tolower_tab[257];
    int16_t  toupper_tab[257];
    LinuxHostent32 hostent32;
    char hostent32_name[256];
    uint32_t hostent32_ipv4;
    uint32_t hostent32_addr_ptrs[2];
    uint32_t hostent32_alias_ptrs[1];
    char ctime_buf[64];
    char lconv_dot[2];
    char lconv_empty[2];
    LinuxLconv64 lconv64;
    LinuxLconv32 lconv32;
};
static_assert(sizeof(BionicDataPage) <= 4096, "BionicDataPage must fit in one 4KB page");

thread_local std::string tls_last_audio_path;

void RecordAudioPathIfRelevant(const char* p) {
    if (!p || !p[0]) return;
    const size_t n = std::strlen(p);
    if (n < 4) return;
    auto ends_ci = [&](const char* suf) -> bool {
        const size_t sn = std::strlen(suf);
        if (n < sn) return false;
        for (size_t i = 0; i < sn; ++i) {
            unsigned char a = static_cast<unsigned char>(p[n - sn + i]);
            unsigned char b = static_cast<unsigned char>(suf[i]);
            if (std::tolower(a) != std::tolower(b)) return false;
        }
        return true;
    };
    if (ends_ci(".wav") || ends_ci(".sounddef") || ends_ci(".ogg") || ends_ci(".mp3") || ends_ci(".fsb")) {
        tls_last_audio_path.assign(p, n);
    }
}

} // namespace

int* BionicRuntime::ThreadErrnoPtr() { return ActiveErrnoPtr(); }
std::string BionicRuntime::LastOpenedAudioPath() { return tls_last_audio_path; }

BionicRuntime::BionicRuntime(CpuRuntime& cpu, ElfLoader& loader, LayeredVfs& vfs)
    : cpu_(cpu), loader_(loader), vfs_(vfs) {
    data_page_ = static_cast<uint8_t*>(cpu_.AllocVirtual(4096));
    auto* dp = reinterpret_cast<BionicDataPage*>(data_page_);
    std::memset(dp, 0, sizeof(BionicDataPage));
    FillCtypeTables(dp->ctype_tab, dp->tolower_tab, dp->toupper_tab);

    const bool a32 = cpu_.IsArm32();
    const size_t stride = a32 ? 84 : 152;
    if (a32) {
        // Populate Bionic ARM32 __sFILE._file (offset +14) for stdin(0), stdout(1), stderr(2).
        for (int i = 0; i < 3; ++i) {
            int16_t fd16 = static_cast<int16_t>(i);
            std::memcpy(&dp->sF[i * stride + 14], &fd16, sizeof(fd16));
        }
    }
    g_active_sF_base = dp->sF;
    g_active_sF_stride = stride;
    g_active_is_arm32 = a32;

    dp->stdout_ptr64 = reinterpret_cast<uint64_t>(&dp->sF[1 * stride]);
    dp->stderr_ptr64 = reinterpret_cast<uint64_t>(&dp->sF[2 * stride]);
    dp->stdout_ptr32 = static_cast<uint32_t>(dp->stdout_ptr64);
    dp->stderr_ptr32 = static_cast<uint32_t>(dp->stderr_ptr64);

    dp->ctype_ptr64 = reinterpret_cast<uint64_t>(dp->ctype_tab);
    dp->ctype_ptr32 = static_cast<uint32_t>(dp->ctype_ptr64);
    dp->tolower_ptr64 = reinterpret_cast<uint64_t>(dp->tolower_tab);
    dp->tolower_ptr32 = static_cast<uint32_t>(dp->tolower_ptr64);
    dp->toupper_ptr64 = reinterpret_cast<uint64_t>(dp->toupper_tab);
    dp->toupper_ptr32 = static_cast<uint32_t>(dp->toupper_ptr64);
    dp->timezone_val = 0;

    uint64_t canary = 0;
    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&canary), sizeof(canary), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    canary = (canary & ~0xFFULL) | 0x52523300ULL;
    dp->stack_chk_guard64 = canary;
    dp->stack_chk_guard32 = static_cast<uint32_t>(canary);

    dp->lconv_dot[0] = '.';
    dp->lconv_dot[1] = '\0';
    dp->lconv_empty[0] = '\0';
    const uint64_t dot_addr = reinterpret_cast<uint64_t>(dp->lconv_dot);
    const uint64_t empty_addr = reinterpret_cast<uint64_t>(dp->lconv_empty);
    auto init_lconv = [](auto& lc, auto dot_p, auto empty_p) {
        lc.decimal_point = dot_p;
        lc.thousands_sep = empty_p;
        lc.grouping = empty_p;
        lc.int_curr_symbol = empty_p;
        lc.currency_symbol = empty_p;
        lc.mon_decimal_point = empty_p;
        lc.mon_thousands_sep = empty_p;
        lc.mon_grouping = empty_p;
        lc.positive_sign = empty_p;
        lc.negative_sign = empty_p;
        lc.int_frac_digits = 127;
        lc.frac_digits = 127;
        lc.p_cs_precedes = 127;
        lc.p_sep_by_space = 127;
        lc.n_cs_precedes = 127;
        lc.n_sep_by_space = 127;
        lc.p_sign_posn = 127;
        lc.n_sign_posn = 127;
        lc.int_p_cs_precedes = 127;
        lc.int_p_sep_by_space = 127;
        lc.int_n_cs_precedes = 127;
        lc.int_n_sep_by_space = 127;
        lc.int_p_sign_posn = 127;
        lc.int_n_sign_posn = 127;
    };
    init_lconv(dp->lconv64, dot_addr, empty_addr);
    init_lconv(dp->lconv32, static_cast<uint32_t>(dot_addr), static_cast<uint32_t>(empty_addr));
}

BionicRuntime::~BionicRuntime() {
    if (data_page_) {
        if (g_active_sF_base == reinterpret_cast<BionicDataPage*>(data_page_)->sF) {
            g_active_sF_base = nullptr;
        }
        cpu_.FreeVirtual(data_page_);
        data_page_ = nullptr;
    }
}

void BionicRuntime::SetOnlineMode(bool enabled) {
    online_mode_ = enabled;
    if (enabled) {
        static std::once_flag wsa_once;
        std::call_once(wsa_once, []() {
            WSADATA wd{};
            WSAStartup(MAKEWORD(2, 2), &wd);
        });
    }
}

void BionicRuntime::RegisterAll() {
    auto fn = [&](const std::string& name, SvcHandlerFn h) {
        loader_.RegisterHostFunction(name, std::move(h));
    };

    // ---- Data symbols (all inside data_page_, guaranteed < 4GB in Arm32) ----
    auto* dp = reinterpret_cast<BionicDataPage*>(data_page_);
    const bool a32 = cpu_.IsArm32();
    loader_.RegisterHostData("__sF", dp->sF);
    loader_.RegisterHostData("stdout", a32 ? static_cast<void*>(&dp->stdout_ptr32) : static_cast<void*>(&dp->stdout_ptr64));
    loader_.RegisterHostData("stderr", a32 ? static_cast<void*>(&dp->stderr_ptr32) : static_cast<void*>(&dp->stderr_ptr64));
    loader_.RegisterHostData("_ctype_", a32 ? static_cast<void*>(&dp->ctype_ptr32) : static_cast<void*>(&dp->ctype_ptr64));
    loader_.RegisterHostData("_tolower_tab_", a32 ? static_cast<void*>(&dp->tolower_ptr32) : static_cast<void*>(&dp->tolower_ptr64));
    loader_.RegisterHostData("_toupper_tab_", a32 ? static_cast<void*>(&dp->toupper_ptr32) : static_cast<void*>(&dp->toupper_ptr64));
    loader_.RegisterHostData("timezone", &dp->timezone_val);
    loader_.RegisterHostData("__stack_chk_guard", a32 ? static_cast<void*>(&dp->stack_chk_guard32) : static_cast<void*>(&dp->stack_chk_guard64));

    // ---- Core runtime / errno / abort / assert / atexit / unwind ----
    fn("__errno", [this](CpuContext& c) {
        c.SetX(0, reinterpret_cast<uint64_t>(cpu_.IsArm32() ? cpu_.CurrentThreadErrnoPtr() : &tls_bionic_errno));
    });
    fn("__cxa_atexit", [](CpuContext& c) { c.SetX(0, 0); });
    fn("__aeabi_atexit", [](CpuContext& c) { c.SetX(0, 0); });
    fn("__cxa_finalize", [](CpuContext& c) { c.SetX(0, 0); });
    fn("__cxa_thread_atexit_impl", [](CpuContext& c) { c.SetX(0, 0); });
    fn("__register_atfork", [](CpuContext& c) { c.SetX(0, 0); });
    fn("__gnu_Unwind_Find_exidx", [this](CpuContext& c) {
        uint64_t pc = c.GetX(0);
        auto* pcount = reinterpret_cast<int32_t*>(static_cast<uintptr_t>(c.GetX(1)));
        const LoadedModule* m = loader_.FindModuleByAddress(pc);
        if (m && m->exidx_guest_addr && m->exidx_size > 0) {
            if (pcount) *pcount = static_cast<int32_t>(m->exidx_size / 8);
            c.SetX(0, m->exidx_guest_addr);
            return;
        }
        if (pcount) *pcount = 0;
        c.SetX(0, 0);
    });
    fn("android_set_abort_message", [](CpuContext& c) {
        const char* msg = reinterpret_cast<const char*>(c.GetX(0));
        if (msg) std::fprintf(stderr, "[ANDROID ABORT MSG] %s\n", msg);
    });
    fn("__assert2", [](CpuContext& c) {
        std::fprintf(stderr, "[ANDROID ASSERT] %s:%d %s: %s\n",
                     reinterpret_cast<const char*>(c.GetX(0)),
                     static_cast<int>(c.GetW(1)),
                     reinterpret_cast<const char*>(c.GetX(2)),
                     reinterpret_cast<const char*>(c.GetX(3)));
        std::fflush(stderr);
        std::abort();
    });
    fn("__stack_chk_fail", [](CpuContext& c) {
        std::fprintf(stderr, "[STACK_CHK_FAIL] LR=0x%016llx\n", static_cast<unsigned long long>(c.GetLR()));
        std::abort();
    });
    fn("abort", [](CpuContext& c) {
        std::fprintf(stderr, "[GUEST ABORT] LR=0x%016llx\n", static_cast<unsigned long long>(c.GetLR()));
        std::abort();
    });
    fn("exit", [](CpuContext& c) { std::exit(static_cast<int>(c.GetW(0))); });
    fn("raise", [](CpuContext& c) {
        std::fprintf(stderr, "[GUEST RAISE] sig=%d LR=0x%016llx\n",
                     static_cast<int>(c.GetW(0)), static_cast<unsigned long long>(c.GetLR()));
        c.SetX(0, 0);
    });
    fn("signal", [](CpuContext& c) { c.SetX(0, 0); });
    fn("bsd_signal", [](CpuContext& c) { c.SetX(0, 0); });
    fn("sigaction", [](CpuContext& c) { c.SetX(0, 0); });
    fn("ptrace", [](CpuContext& c) { c.SetX(0, 0); }); // Assert helper in memory_profiler.cpp
    fn("getpid", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(GetCurrentProcessId())); });
    fn("geteuid", [](CpuContext& c) { c.SetW(0, 10000); });
    fn("getenv", [this](CpuContext& c) {
        const char* k = reinterpret_cast<const char*>(c.GetX(0));
        const char* v = k ? std::getenv(k) : nullptr;
        c.SetX(0, v ? cpu_.InternGuestString(v) : 0);
    });
    fn("sysconf", [](CpuContext& c) {
        int name = static_cast<int>(c.GetW(0));
        switch (name) {
            case 39: // _SC_PAGESIZE (Android Bionic)
            case 30: // _SC_PAGESIZE (glibc)
                c.SetX(0, 4096);
                break;
            case 97: // _SC_NPROCESSORS_ONLN (Bionic)
            case 96: // _SC_NPROCESSORS_CONF (Bionic)
            case 84: // glibc _SC_NPROCESSORS_ONLN
                c.SetX(0, 8);
                break;
            case 2: // _SC_CLK_TCK
                c.SetX(0, 100);
                break;
            default:
                c.SetX(0, 4096);
                break;
        }
    });
    fn("getauxval", [](CpuContext& c) {
        uint64_t type = c.GetX(0);
        if (type == 16) { // AT_HWCAP: ARMv7 NEON/VFPv3/TLS/VFPv4/IDIV vs AArch64 FP/ASIMD/crypto
            c.SetX(0, c.IsArm32() ? 0x000FB0D6ULL : 0xFFULL);
        } else if (type == 6) { // AT_PAGESZ
            c.SetX(0, 4096);
        } else {
            c.SetX(0, 0);
        }
    });
    fn("getentropy", [](CpuContext& c) {
        void* buf = reinterpret_cast<void*>(c.GetX(0));
        size_t len = static_cast<size_t>(c.GetX(1));
        if (len > 256 || !buf) {
            SetBionicErrno(5);
            c.SetX(0, static_cast<uint64_t>(-1));
            return;
        }
        BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        c.SetX(0, 0);
    });
    fn("syscall", [](CpuContext& c) {
        int64_t nr = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(0)))
                                 : static_cast<int64_t>(c.GetX(0));
        const bool is_getrandom = c.IsArm32() ? (nr == 384) : (nr == 0x116);
        const bool is_gettid = c.IsArm32() ? (nr == 224) : (nr == 178);
        if (is_getrandom) {
            void* buf = reinterpret_cast<void*>(c.GetX(1));
            size_t len = static_cast<size_t>(c.GetX(2));
            BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            c.SetX(0, len);
        } else if (is_gettid) {
            c.SetX(0, static_cast<uint64_t>(GetCurrentThreadId()));
        } else {
            SetBionicErrno(38);
            c.SetX(0, static_cast<uint64_t>(-1));
        }
    });

    // ---- Android logging & syslog ----
    fn("__android_log_write", [](CpuContext& c) {
        const char* tag = reinterpret_cast<const char*>(c.GetX(1));
        const char* msg = reinterpret_cast<const char*>(c.GetX(2));
        if (IsVerboseLogging()) {
            std::fprintf(stderr, "[LOG/%d %s] %s\n", static_cast<int>(c.GetW(0)),
                         tag ? tag : "?", msg ? msg : "");
        }
        c.SetW(0, msg ? static_cast<uint32_t>(std::strlen(msg)) : 0u);
    });
    fn("__android_log_print", [](CpuContext& c) {
        if (!IsVerboseLogging()) {
            c.SetW(0, 0);
            return;
        }
        int prio = static_cast<int>(c.GetW(0));
        const char* tag = reinterpret_cast<const char*>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(2));
        auto r = ArgReader::FromDirect(c, 3, 0);
        std::string msg = FormatAapcs64(fmt, r);
        std::fprintf(stderr, "[LOG/%d %s] %s\n", prio, tag ? tag : "?", msg.c_str());
        c.SetW(0, static_cast<uint32_t>(msg.size()));
    });
    fn("__android_log_vprint", [](CpuContext& c) {
        if (!IsVerboseLogging()) {
            c.SetW(0, 0);
            return;
        }
        int prio = static_cast<int>(c.GetW(0));
        const char* tag = reinterpret_cast<const char*>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(2));
        auto r = ArgReader::FromVaList(c, c.GetX(3));
        std::string msg = FormatAapcs64(fmt, r);
        std::fprintf(stderr, "[LOG/%d %s] %s\n", prio, tag ? tag : "?", msg.c_str());
        c.SetW(0, static_cast<uint32_t>(msg.size()));
    });
    fn("openlog", [](CpuContext&) {});
    fn("closelog", [](CpuContext&) {});
    fn("syslog", [](CpuContext&) {});

    // ---- Memory allocation / mmap ----
    static std::mutex s_aligned_mtx;
    static std::unordered_map<void*, size_t> s_aligned_allocs;
    static std::atomic<size_t> s_aligned_count{0};
    // Lock-free counting filter: skips mutex+hash lookup on >99% of regular free/realloc calls.
    static std::atomic<uint16_t> s_aligned_buckets[1024]{};
    auto aligned_bucket_idx = [](const void* p) -> size_t {
        return (reinterpret_cast<uintptr_t>(p) >> 5) & 1023u;
    };
    auto maybe_aligned_ptr = [aligned_bucket_idx](const void* p) -> bool {
        if ((reinterpret_cast<uintptr_t>(p) & 31u) != 0u) return false;
        if (s_aligned_count.load(std::memory_order_relaxed) == 0) return false;
        return s_aligned_buckets[aligned_bucket_idx(p)].load(std::memory_order_acquire) != 0;
    };

    auto alloc_aligned_safe = [this, aligned_bucket_idx](size_t align, size_t sz) -> void* {
        if (cpu_.IsArm32()) {
            return cpu_.AllocGuestMem(sz, align);
        }
        size_t req = sz ? sz : 1;
        if (align <= 16) return std::malloc(req);
        size_t a = 16;
        while (a < align && a < (1ULL << 24)) a <<= 1;
        void* p = _aligned_malloc(req, a);
        if (p) {
            std::lock_guard<std::mutex> lk(s_aligned_mtx);
            s_aligned_allocs[p] = req;
            s_aligned_buckets[aligned_bucket_idx(p)].fetch_add(1, std::memory_order_release);
            s_aligned_count.fetch_add(1, std::memory_order_release);
        }
        return p;
    };

    fn("malloc", [this](CpuContext& c) {
        size_t sz = static_cast<size_t>(c.GetX(0));
        void* p = cpu_.IsArm32() ? cpu_.AllocGuestMem(sz, 16) : std::malloc(sz);
        c.SetX(0, reinterpret_cast<uint64_t>(p));
    });
    fn("calloc", [this](CpuContext& c) {
        size_t n = static_cast<size_t>(c.GetX(0));
        size_t s = static_cast<size_t>(c.GetX(1));
        if (cpu_.IsArm32()) {
            size_t total = n * s;
            void* p = cpu_.AllocGuestMem(total, 16);
            if (p && total > 0) std::memset(p, 0, total);
            c.SetX(0, reinterpret_cast<uint64_t>(p));
            return;
        }
        c.SetX(0, reinterpret_cast<uint64_t>(std::calloc(n, s)));
    });
    fn("realloc", [this, aligned_bucket_idx, maybe_aligned_ptr](CpuContext& c) {
        void* ptr = reinterpret_cast<void*>(c.GetX(0));
        size_t newsz = static_cast<size_t>(c.GetX(1));
        if (cpu_.IsArm32()) {
            c.SetX(0, reinterpret_cast<uint64_t>(cpu_.ReallocGuestMem(ptr, newsz)));
            return;
        }
        if (ptr && maybe_aligned_ptr(ptr)) {
            std::lock_guard<std::mutex> lk(s_aligned_mtx);
            auto it = s_aligned_allocs.find(ptr);
            if (it != s_aligned_allocs.end()) {
                size_t oldsz = it->second;
                void* np = std::malloc(newsz ? newsz : 1);
                if (np) {
                    std::memcpy(np, ptr, std::min(oldsz, newsz));
                    _aligned_free(ptr);
                    s_aligned_allocs.erase(it);
                    s_aligned_buckets[aligned_bucket_idx(ptr)].fetch_sub(1, std::memory_order_release);
                    s_aligned_count.fetch_sub(1, std::memory_order_release);
                }
                c.SetX(0, reinterpret_cast<uint64_t>(np));
                return;
            }
        }
        c.SetX(0, reinterpret_cast<uint64_t>(std::realloc(ptr, newsz)));
    });
    fn("free", [this, aligned_bucket_idx, maybe_aligned_ptr](CpuContext& c) {
        void* ptr = reinterpret_cast<void*>(c.GetX(0));
        if (!ptr) return;
        if (cpu_.IsArm32()) {
            cpu_.FreeGuestMem(ptr);
            return;
        }
        if (maybe_aligned_ptr(ptr)) {
            std::lock_guard<std::mutex> lk(s_aligned_mtx);
            auto it = s_aligned_allocs.find(ptr);
            if (it != s_aligned_allocs.end()) {
                _aligned_free(ptr);
                s_aligned_allocs.erase(it);
                s_aligned_buckets[aligned_bucket_idx(ptr)].fetch_sub(1, std::memory_order_release);
                s_aligned_count.fetch_sub(1, std::memory_order_release);
                return;
            }
        }
        std::free(ptr);
    });
    fn("posix_memalign", [alloc_aligned_safe](CpuContext& c) {
        uint64_t out_addr = c.GetX(0);
        size_t align = static_cast<size_t>(c.GetX(1));
        size_t sz = static_cast<size_t>(c.GetX(2));
        if (!out_addr) { c.SetW(0, 22); return; }
        void* p = alloc_aligned_safe(align, sz);
        if (!p) { c.SetW(0, 12); return; }
        c.WritePtr(out_addr, reinterpret_cast<uint64_t>(p));
        c.SetW(0, 0);
    });
    fn("memalign", [alloc_aligned_safe](CpuContext& c) {
        size_t align = static_cast<size_t>(c.GetX(0));
        size_t sz = static_cast<size_t>(c.GetX(1));
        c.SetX(0, reinterpret_cast<uint64_t>(alloc_aligned_safe(align, sz)));
    });
    fn("mmap", [this](CpuContext& c) {
        size_t len = static_cast<size_t>(c.GetX(1));
        int flags = static_cast<int>(c.GetW(3));
        int fd = static_cast<int>(c.GetW(4));
        int64_t off = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(5)))
                                  : static_cast<int64_t>(c.GetX(5));
        size_t alloc_len = len ? len : 4096;
        void* p = cpu_.AllocVirtual(alloc_len);
        if (!p) {
            SetBionicErrno(12);
            c.SetX(0, static_cast<uint64_t>(-1));
            return;
        }
        if ((flags & 0x20) == 0 && fd >= 0 && len > 0) {
            intptr_t osf = _get_osfhandle(fd);
            if (osf != -1) {
                HANDLE h = reinterpret_cast<HANDLE>(osf);
                LARGE_INTEGER zero{}, saved{}, target{};
                bool have_pos = SetFilePointerEx(h, zero, &saved, FILE_CURRENT) != 0;
                target.QuadPart = off;
                if (SetFilePointerEx(h, target, nullptr, FILE_BEGIN)) {
                    uint8_t* dst = static_cast<uint8_t*>(p);
                    size_t remaining = len;
                    while (remaining > 0) {
                        DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 0x40000000ULL));
                        DWORD got = 0;
                        if (!ReadFile(h, dst, chunk, &got, nullptr) || got == 0) break;
                        dst += got;
                        remaining -= got;
                    }
                }
                if (have_pos) SetFilePointerEx(h, saved, nullptr, FILE_BEGIN);
            }
        }
        c.SetX(0, reinterpret_cast<uint64_t>(p));
    });
    fn("munmap", [this](CpuContext& c) {
        void* p = reinterpret_cast<void*>(c.GetX(0));
        if (p) cpu_.FreeVirtual(p);
        c.SetW(0, 0);
    });
    fn("mprotect", [](CpuContext& c) { c.SetW(0, 0); });
    fn("madvise", [](CpuContext& c) { c.SetW(0, 0); });
    fn("mlock", [](CpuContext& c) { c.SetW(0, 0); });
    fn("mremap", [this](CpuContext& c) {
        void* oldp = reinterpret_cast<void*>(c.GetX(0));
        size_t oldsz = static_cast<size_t>(c.GetX(1));
        size_t newsz = static_cast<size_t>(c.GetX(2));
        void* newp = cpu_.AllocVirtual(newsz ? newsz : 4096);
        if (!newp) { c.SetX(0, static_cast<uint64_t>(-1)); return; }
        if (oldp) {
            std::memcpy(newp, oldp, std::min(oldsz, newsz));
            cpu_.FreeVirtual(oldp);
        }
        c.SetX(0, reinterpret_cast<uint64_t>(newp));
    });

    // ---- Memory / String ops + Bionic _chk wrappers ----
    if (!cpu_.IsArm32()) {
        // Pure AArch64 machine-code implementations running 100% inside Dynarmic JIT + 64-bit fastmem.
        // Verified AArch64 encodings (disassembly-verified via Capstone):
        const uint64_t code_strlen = cpu_.AllocateCodeStub({
            0xAA0003E1u, // mov x1, x0
            0xF240083Fu, // tst x1, #7
            0x54000080u, // b.eq word_prep
            0x38401422u, // ldrb w2, [x1], #1
            0x35FFFFA2u, // cbnz w2, align_loop
            0x14000014u, // b byte_done
            0xD2802024u, 0xF2A02024u, 0xF2C02024u, 0xF2E02024u, // x4 = 0x0101010101010101
            0xD2901005u, 0xF2B01005u, 0xF2D01005u, 0xF2F01005u, // x5 = 0x8080808080808080
            0xF8408422u, // ldr x2, [x1], #8
            0xCB040043u, // sub x3, x2, x4
            0x8A220063u, // bic x3, x3, x2
            0xEA050063u, // ands x3, x3, x5
            0x54FFFF80u, // b.eq word_loop
            0xD1002021u, // sub x1, x1, #8
            0xDAC00063u, // rbit x3, x3
            0xDAC01063u, // clz x3, x3
            0xCB000021u, // sub x1, x1, x0
            0x8B430C20u, // add x0, x1, x3, lsr #3
            0xD65F03C0u, // ret
            0xCB000020u, // byte_done: sub x0, x1, x0
            0xD1000400u, // sub x0, x0, #1
            0xD65F03C0u, // ret
        });
        const uint64_t code_memcmp = cpu_.AllocateCodeStub({
            0xF100205Fu, // cmp x2, #8
            0x54000123u, // b.lo byte_loop
            0xF9400003u, // ldr x3, [x0]
            0xF9400024u, // ldr x4, [x1]
            0xEB04007Fu, // cmp x3, x4
            0x540000A1u, // b.ne byte_loop
            0x91002000u, // add x0, x0, #8
            0x91002021u, // add x1, x1, #8
            0xD1002042u, // sub x2, x2, #8
            0x17FFFFF7u, // b loop8
            0xB40000E2u, // byte_loop: cbz x2, equal
            0x38401403u, // ldrb w3, [x0], #1
            0x38401424u, // ldrb w4, [x1], #1
            0x6B040063u, // subs w3, w3, w4
            0x540000A1u, // b.ne diff
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFFAu, // b byte_loop
            0x52800000u, // equal: mov w0, #0
            0xD65F03C0u, // ret
            0x2A0303E0u, // diff: mov w0, w3
            0xD65F03C0u, // ret
        });
        const uint64_t code_strcmp = cpu_.AllocateCodeStub({
            0x38401402u, // ldrb w2, [x0], #1
            0x38401423u, // ldrb w3, [x1], #1
            0x6B03005Fu, // cmp w2, w3
            0x54000081u, // b.ne diff
            0x35FFFF82u, // cbnz w2, loop
            0x52800000u, // mov w0, #0
            0xD65F03C0u, // ret
            0x4B030040u, // diff: sub w0, w2, w3
            0xD65F03C0u, // ret
        });
        const uint64_t code_strncmp = cpu_.AllocateCodeStub({
            0xB4000102u, // cbz x2, equal
            0x38401403u, // ldrb w3, [x0], #1
            0x38401424u, // ldrb w4, [x1], #1
            0x6B04007Fu, // cmp w3, w4
            0x540000C1u, // b.ne diff
            0x34000063u, // cbz w3, equal
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFF9u, // b loop
            0x52800000u, // equal: mov w0, #0
            0xD65F03C0u, // ret
            0x4B040060u, // diff: sub w0, w3, w4
            0xD65F03C0u, // ret
        });
        const uint64_t code_memcpy = cpu_.AllocateCodeStub({
            0xAA0003E5u, // mov x5, x0
            0xF100405Fu, // cmp x2, #16
            0x540000A3u, // b.lo byte_loop
            0xA8C11023u, // ldp x3, x4, [x1], #16
            0xA88110A3u, // stp x3, x4, [x5], #16
            0xD1004042u, // sub x2, x2, #16
            0x17FFFFFBu, // b loop16
            0xB40000A2u, // byte_loop: cbz x2, done
            0x38401423u, // ldrb w3, [x1], #1
            0x380014A3u, // strb w3, [x5], #1
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFFCu, // b byte_loop
            0xD65F03C0u, // done: ret
        });
        const uint64_t code_memset = cpu_.AllocateCodeStub({
            0xAA0003E5u, // mov x5, x0
            0x92401C21u, // and x1, x1, #0xff
            0xD2802024u, 0xF2A02024u, 0xF2C02024u, 0xF2E02024u, // x4 = 0x0101010101010101
            0x9B047C23u, // mul x3, x1, x4
            0xF100405Fu, // cmp x2, #16
            0x54000083u, // b.lo byte_loop
            0xA8810CA3u, // stp x3, x3, [x5], #16
            0xD1004042u, // sub x2, x2, #16
            0x17FFFFFCu, // b loop16
            0xB4000082u, // byte_loop: cbz x2, done
            0x380014A1u, // strb w1, [x5], #1
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFFDu, // b byte_loop
            0xD65F03C0u, // done: ret
        });
        const uint64_t code_memmove = cpu_.AllocateCodeStub({
            0xEB01001Fu, // cmp x0, x1
            0x540003C0u, // b.eq done
            0x54000083u, // b.lo fwd
            0x8B020026u, // add x6, x1, x2
            0xEB06001Fu, // cmp x0, x6
            0x540001A3u, // b.lo bwd
            0xAA0003E5u, // fwd: mov x5, x0
            0xF100405Fu, // cmp x2, #16
            0x540000A3u, // b.lo fwd_byte
            0xA8C11023u, // ldp x3, x4, [x1], #16
            0xA88110A3u, // stp x3, x4, [x5], #16
            0xD1004042u, // sub x2, x2, #16
            0x17FFFFFBu, // b fwd_loop16
            0xB4000242u, // fwd_byte: cbz x2, done
            0x38401423u, // ldrb w3, [x1], #1
            0x380014A3u, // strb w3, [x5], #1
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFFCu, // b fwd_byte
            0x8B020005u, // bwd: add x5, x0, x2
            0x8B020026u, // add x6, x1, x2
            0xF100205Fu, // cmp x2, #8
            0x540000A3u, // b.lo bwd_byte
            0xF85F8CC3u, // ldr x3, [x6, #-8]!
            0xF81F8CA3u, // str x3, [x5, #-8]!
            0xD1002042u, // sub x2, x2, #8
            0x17FFFFFBu, // b bwd_loop8
            0xB40000A2u, // bwd_byte: cbz x2, done
            0x385FFCC3u, // ldrb w3, [x6, #-1]!
            0x381FFCA3u, // strb w3, [x5, #-1]!
            0xD1000442u, // sub x2, x2, #1
            0x17FFFFFCu, // b bwd_byte
            0xD65F03C0u, // done: ret
        });
        loader_.RegisterHostAddress("memcpy", code_memcpy);
        loader_.RegisterHostAddress("__memcpy_chk", code_memcpy);
        loader_.RegisterHostAddress("memmove", code_memmove);
        loader_.RegisterHostAddress("__memmove_chk", code_memmove);
        loader_.RegisterHostAddress("memset", code_memset);
        loader_.RegisterHostAddress("__memset_chk", code_memset);
        loader_.RegisterHostAddress("memcmp", code_memcmp);
        loader_.RegisterHostAddress("strlen", code_strlen);
        loader_.RegisterHostAddress("__strlen_chk", code_strlen);
        loader_.RegisterHostAddress("strcmp", code_strcmp);
        loader_.RegisterHostAddress("strncmp", code_strncmp);
    } else {
        auto do_memcpy = [](CpuContext& c) {
            c.SetX(0, reinterpret_cast<uint64_t>(std::memcpy(reinterpret_cast<void*>(c.GetX(0)), reinterpret_cast<const void*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)))));
        };
        auto do_memmove = [](CpuContext& c) {
            c.SetX(0, reinterpret_cast<uint64_t>(std::memmove(reinterpret_cast<void*>(c.GetX(0)), reinterpret_cast<const void*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)))));
        };
        auto do_memset = [](CpuContext& c) {
            c.SetX(0, reinterpret_cast<uint64_t>(std::memset(reinterpret_cast<void*>(c.GetX(0)), static_cast<int>(c.GetW(1)), static_cast<size_t>(c.GetX(2)))));
        };
        auto do_strlen = [](CpuContext& c) {
            const char* s = reinterpret_cast<const char*>(c.GetX(0));
            c.SetX(0, s ? std::strlen(s) : 0);
        };
        fn("memcpy", do_memcpy);
        fn("__memcpy_chk", do_memcpy);
        fn("memmove", do_memmove);
        fn("__memmove_chk", do_memmove);
        fn("memset", do_memset);
        fn("__memset_chk", do_memset);
        fn("memcmp", [](CpuContext& c) {
            c.SetW(0, static_cast<uint32_t>(std::memcmp(reinterpret_cast<const void*>(c.GetX(0)), reinterpret_cast<const void*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)))));
        });
        fn("strlen", do_strlen);
        fn("__strlen_chk", do_strlen);
        fn("strcmp", [](CpuContext& c) {
            c.SetW(0, static_cast<uint32_t>(std::strcmp(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)))));
        });
        fn("strncmp", [](CpuContext& c) {
            c.SetW(0, static_cast<uint32_t>(std::strncmp(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)))));
        });
    }
    fn("memmem", [](CpuContext& c) {
        const uint8_t* hay = reinterpret_cast<const uint8_t*>(c.GetX(0));
        size_t haylen = static_cast<size_t>(c.GetX(1));
        const uint8_t* ndl = reinterpret_cast<const uint8_t*>(c.GetX(2));
        size_t ndllen = static_cast<size_t>(c.GetX(3));
        if (!hay || !ndl || ndllen > haylen) { c.SetX(0, 0); return; }
        if (ndllen == 0) { c.SetX(0, reinterpret_cast<uint64_t>(hay)); return; }
        for (size_t i = 0; i + ndllen <= haylen; ++i) {
            if (hay[i] == ndl[0] && std::memcmp(hay + i, ndl, ndllen) == 0) {
                c.SetX(0, reinterpret_cast<uint64_t>(hay + i));
                return;
            }
        }
        c.SetX(0, 0);
    });
    fn("memchr", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::memchr(reinterpret_cast<const void*>(c.GetX(0)), static_cast<int>(c.GetW(1)), static_cast<size_t>(c.GetX(2))))); });
    fn("memrchr", [](CpuContext& c) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(c.GetX(0));
        uint8_t ch = static_cast<uint8_t>(c.GetW(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        for (size_t i = n; i > 0; --i) {
            if (p[i - 1] == ch) { c.SetX(0, reinterpret_cast<uint64_t>(p + i - 1)); return; }
        }
        c.SetX(0, 0);
    });

    fn("strnlen", [](CpuContext& c) { c.SetX(0, ::strnlen(reinterpret_cast<const char*>(c.GetX(0)), static_cast<size_t>(c.GetX(1)))); });
    fn("strcasecmp", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(_stricmp(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strcpy", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strcpy(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("__strcpy_chk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strcpy(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strncpy", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strncpy(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)), static_cast<size_t>(c.GetX(2))))); });
    fn("__strncpy_chk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strncpy(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)), static_cast<size_t>(c.GetX(2))))); });
    fn("__strncpy_chk2", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strncpy(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)), static_cast<size_t>(c.GetX(2))))); });
    fn("strcat", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strcat(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("__strcat_chk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strcat(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strchr", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strchr(reinterpret_cast<const char*>(c.GetX(0)), static_cast<int>(c.GetW(1))))); });
    fn("__strchr_chk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strchr(reinterpret_cast<const char*>(c.GetX(0)), static_cast<int>(c.GetW(1))))); });
    fn("strrchr", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strrchr(reinterpret_cast<const char*>(c.GetX(0)), static_cast<int>(c.GetW(1))))); });
    fn("__strrchr_chk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strrchr(reinterpret_cast<const char*>(c.GetX(0)), static_cast<int>(c.GetW(1))))); });
    fn("strstr", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strstr(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strpbrk", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strpbrk(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strspn", [](CpuContext& c) { c.SetX(0, std::strspn(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)))); });
    fn("strcspn", [](CpuContext& c) { c.SetX(0, std::strcspn(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)))); });
    fn("strdup", [this](CpuContext& c) {
        const char* s = reinterpret_cast<const char*>(c.GetX(0));
        if (!s) { c.SetX(0, 0); return; }
        size_t len = std::strlen(s) + 1;
        char* d = static_cast<char*>(cpu_.AllocGuestMem(len, 16));
        if (d) std::memcpy(d, s, len);
        c.SetX(0, reinterpret_cast<uint64_t>(d));
    });
    fn("strtok", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::strtok(reinterpret_cast<char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1))))); });
    fn("strtok_r", [](CpuContext& c) {
        char* str = reinterpret_cast<char*>(c.GetX(0));
        const char* delim = reinterpret_cast<const char*>(c.GetX(1));
        uint64_t save_addr = c.GetX(2);
        char* save = save_addr ? reinterpret_cast<char*>(c.ReadPtr(save_addr)) : nullptr;
        char* tok = strtok_s(str, delim, &save);
        if (save_addr) c.WritePtr(save_addr, reinterpret_cast<uint64_t>(save));
        c.SetX(0, reinterpret_cast<uint64_t>(tok));
    });
    fn("strerror", [this](CpuContext& c) {
        const char* s = std::strerror(static_cast<int>(c.GetW(0)));
        c.SetX(0, cpu_.InternGuestString(s ? s : "Unknown error"));
    });
    fn("strerror_r", [](CpuContext& c) {
        const char* s = std::strerror(static_cast<int>(c.GetW(0)));
        char* buf = reinterpret_cast<char*>(c.GetX(1));
        size_t sz = static_cast<size_t>(c.GetX(2));
        if (buf && sz > 0) { std::strncpy(buf, s ? s : "err", sz - 1); buf[sz - 1] = '\0'; }
        c.SetW(0, 0);
    });
    fn("basename", [this](CpuContext& c) {
        char* s = reinterpret_cast<char*>(c.GetX(0));
        if (!s || !*s) { c.SetX(0, cpu_.InternGuestString(".")); return; }
        char* slash = std::strrchr(s, '/');
        c.SetX(0, reinterpret_cast<uint64_t>(slash ? slash + 1 : s));
    });

    // ---- Number parsing (pointer-width safe endptr + 64-bit return pairs on Arm32) ----
    fn("atoi", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::atoi(reinterpret_cast<const char*>(c.GetX(0))))); });
    fn("atol", [](CpuContext& c) {
        const char* s = reinterpret_cast<const char*>(c.GetX(0));
        if (c.IsArm32()) c.SetW(0, static_cast<uint32_t>(std::strtol(s, nullptr, 10)));
        else c.SetX(0, static_cast<uint64_t>(std::strtoll(s, nullptr, 10)));
    });
    fn("atof", [](CpuContext& c) { c.SetD(0, std::atof(reinterpret_cast<const char*>(c.GetX(0)))); });
    fn("strtol", [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        const char* s = reinterpret_cast<const char*>(c.GetX(0));
        int base = static_cast<int>(c.GetW(2));
        errno = 0;
        if (c.IsArm32()) {
            long v = std::strtol(s, end_addr ? &end : nullptr, base);
            if (errno) SyncErrno();
            if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
            c.SetW(0, static_cast<uint32_t>(v));
            return;
        }
        long long v = std::strtoll(s, end_addr ? &end : nullptr, base);
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetX(0, static_cast<uint64_t>(v));
    });
    auto do_strtoll = [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        errno = 0;
        long long v = std::strtoll(reinterpret_cast<const char*>(c.GetX(0)), end_addr ? &end : nullptr, static_cast<int>(c.GetW(2)));
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetU64Ret(static_cast<uint64_t>(v));
    };
    fn("strtoll", do_strtoll);
    fn("strtoll_l", do_strtoll);
    fn("strtoul", [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        const char* s = reinterpret_cast<const char*>(c.GetX(0));
        int base = static_cast<int>(c.GetW(2));
        errno = 0;
        if (c.IsArm32()) {
            unsigned long v = std::strtoul(s, end_addr ? &end : nullptr, base);
            if (errno) SyncErrno();
            if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
            c.SetW(0, static_cast<uint32_t>(v));
            return;
        }
        unsigned long long v = std::strtoull(s, end_addr ? &end : nullptr, base);
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetX(0, v);
    });
    auto do_strtoull = [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        unsigned long long v = std::strtoull(reinterpret_cast<const char*>(c.GetX(0)), end_addr ? &end : nullptr, static_cast<int>(c.GetW(2)));
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetU64Ret(v);
    };
    fn("strtoull", do_strtoull);
    fn("strtoull_l", do_strtoull);
    fn("strtod", [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        double d = std::strtod(reinterpret_cast<const char*>(c.GetX(0)), end_addr ? &end : nullptr);
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetD(0, d);
    });
    fn("strtof", [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        float f = std::strtof(reinterpret_cast<const char*>(c.GetX(0)), end_addr ? &end : nullptr);
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        c.SetS(0, f);
    });
    auto do_strtold = [](CpuContext& c) {
        char* end = nullptr;
        uint64_t end_addr = c.GetX(1);
        double d = std::strtod(reinterpret_cast<const char*>(c.GetX(0)), end_addr ? &end : nullptr);
        if (end_addr) c.WritePtr(end_addr, reinterpret_cast<uint64_t>(end));
        if (c.IsArm32()) c.SetD(0, d); // On ARM32, long double == double
        else c.jit->SetVector(0, DoubleToBinary128(d));
    };
    fn("strtold", do_strtold);
    fn("strtold_l", do_strtold);

    // ---- ctype / locale ----
    auto do_tolower = [](CpuContext& c) {
        int ch = static_cast<int>(c.GetW(0));
        c.SetW(0, (ch == -1) ? static_cast<uint32_t>(-1) : static_cast<uint32_t>(std::tolower(static_cast<unsigned char>(ch))));
    };
    auto do_toupper = [](CpuContext& c) {
        int ch = static_cast<int>(c.GetW(0));
        c.SetW(0, (ch == -1) ? static_cast<uint32_t>(-1) : static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(ch))));
    };
    auto cpred = [](int ch, int(*p)(int)) -> uint32_t {
        return (ch >= 0 && ch <= 255 && p(ch)) ? 1u : 0u;
    };
    fn("tolower", do_tolower);
    fn("toupper", do_toupper);
    fn("tolower_l", do_tolower);
    fn("toupper_l", do_toupper);
    fn("isalnum", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isalnum)); });
    fn("isupper", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isupper)); });
    fn("isxdigit", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isxdigit)); });
    fn("isdigit_l", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isdigit)); });
    fn("islower_l", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::islower)); });
    fn("isupper_l", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isupper)); });
    fn("isxdigit_l", [cpred](CpuContext& c) { c.SetW(0, cpred(static_cast<int>(c.GetW(0)), std::isxdigit)); });
    fn("__ctype_get_mb_cur_max", [](CpuContext& c) { c.SetX(0, 1); });
    fn("newlocale", [](CpuContext& c) { c.SetX(0, 0x1001); });
    fn("freelocale", [](CpuContext&) {});
    fn("uselocale", [](CpuContext& c) { c.SetX(0, 0x1001); });
    fn("setlocale", [this](CpuContext& c) { c.SetX(0, cpu_.InternGuestString("C")); });
    fn("localeconv", [this](CpuContext& c) {
        auto* dp = reinterpret_cast<BionicDataPage*>(data_page_);
        if (c.IsArm32()) c.SetX(0, reinterpret_cast<uint64_t>(&dp->lconv32));
        else c.SetX(0, reinterpret_cast<uint64_t>(&dp->lconv64));
    });
    auto do_strcoll = [](CpuContext& c) {
        c.SetW(0, static_cast<uint32_t>(std::strcmp(reinterpret_cast<const char*>(c.GetX(0)), reinterpret_cast<const char*>(c.GetX(1)))));
    };
    fn("strcoll", do_strcoll);
    fn("strcoll_l", do_strcoll);
    auto do_strxfrm = [](CpuContext& c) {
        char* dst = reinterpret_cast<char*>(c.GetX(0));
        const char* src = reinterpret_cast<const char*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        size_t len = std::strlen(src);
        if (dst && n > 0) { std::strncpy(dst, src, n - 1); dst[std::min(len, n - 1)] = '\0'; }
        c.SetX(0, len);
    };
    fn("strxfrm", do_strxfrm);
    fn("strxfrm_l", do_strxfrm);

    // ---- UTF-32 wchar_t (4-byte Android wchar_t!) ----
    fn("wcslen", [](CpuContext& c) {
        const uint32_t* s = reinterpret_cast<const uint32_t*>(c.GetX(0));
        size_t n = 0; while (s[n]) ++n;
        c.SetX(0, n);
    });
    fn("wmemcpy", [](CpuContext& c) {
        c.SetX(0, reinterpret_cast<uint64_t>(std::memcpy(reinterpret_cast<void*>(c.GetX(0)), reinterpret_cast<const void*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)) * 4)));
    });
    fn("wmemmove", [](CpuContext& c) {
        c.SetX(0, reinterpret_cast<uint64_t>(std::memmove(reinterpret_cast<void*>(c.GetX(0)), reinterpret_cast<const void*>(c.GetX(1)), static_cast<size_t>(c.GetX(2)) * 4)));
    });
    fn("wmemset", [](CpuContext& c) {
        uint32_t* p = reinterpret_cast<uint32_t*>(c.GetX(0));
        uint32_t v = c.GetW(1);
        size_t n = static_cast<size_t>(c.GetX(2));
        for (size_t i = 0; i < n; ++i) p[i] = v;
        c.SetX(0, reinterpret_cast<uint64_t>(p));
    });
    fn("wmemchr", [](CpuContext& c) {
        const uint32_t* p = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint32_t v = c.GetW(1);
        size_t n = static_cast<size_t>(c.GetX(2));
        for (size_t i = 0; i < n; ++i) { if (p[i] == v) { c.SetX(0, reinterpret_cast<uint64_t>(p + i)); return; } }
        c.SetX(0, 0);
    });
    fn("wmemcmp", [](CpuContext& c) {
        const uint32_t* a = reinterpret_cast<const uint32_t*>(c.GetX(0));
        const uint32_t* b = reinterpret_cast<const uint32_t*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        for (size_t i = 0; i < n; ++i) {
            if (a[i] != b[i]) { c.SetW(0, a[i] < b[i] ? static_cast<uint32_t>(-1) : 1u); return; }
        }
        c.SetW(0, 0);
    });
    fn("btowc", [](CpuContext& c) { int ch = static_cast<int>(c.GetW(0)); c.SetW(0, (ch >= 0 && ch < 128) ? static_cast<uint32_t>(ch) : 0xFFFFFFFFu); });
    fn("wctob", [](CpuContext& c) { uint32_t wc = c.GetW(0); c.SetW(0, (wc < 128) ? wc : static_cast<uint32_t>(-1)); });
    fn("mbrlen", [](CpuContext& c) { const char* s = reinterpret_cast<const char*>(c.GetX(0)); size_t n = static_cast<size_t>(c.GetX(1)); c.SetX(0, (!s || !n || !*s) ? 0 : 1); });
    fn("mbtowc", [](CpuContext& c) {
        uint32_t* pwc = reinterpret_cast<uint32_t*>(c.GetX(0));
        const char* s = reinterpret_cast<const char*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        if (!s) { c.SetW(0, 0); return; }
        if (!n) { c.SetW(0, static_cast<uint32_t>(-1)); return; }
        if (pwc) *pwc = static_cast<unsigned char>(*s);
        c.SetW(0, *s ? 1 : 0);
    });
    fn("mbrtowc", [](CpuContext& c) {
        uint32_t* pwc = reinterpret_cast<uint32_t*>(c.GetX(0));
        const char* s = reinterpret_cast<const char*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        if (!s || !n) { c.SetX(0, 0); return; }
        if (pwc) *pwc = static_cast<unsigned char>(*s);
        c.SetX(0, *s ? 1 : 0);
    });
    fn("wcrtomb", [](CpuContext& c) {
        char* s = reinterpret_cast<char*>(c.GetX(0));
        uint32_t wc = c.GetW(1);
        if (s) *s = static_cast<char>(wc & 0xFF);
        c.SetX(0, 1);
    });
    fn("mbsrtowcs", [](CpuContext& c) {
        uint32_t* dst = reinterpret_cast<uint32_t*>(c.GetX(0));
        uint64_t srcp_addr = c.GetX(1);
        size_t len = static_cast<size_t>(c.GetX(2));
        const char* s = reinterpret_cast<const char*>(c.ReadPtr(srcp_addr));
        size_t cnt = 0;
        while (s && *s && (!dst || cnt < len)) {
            if (dst) dst[cnt] = static_cast<unsigned char>(*s);
            ++s; ++cnt;
        }
        if (dst && cnt < len) { dst[cnt] = 0; c.WritePtr(srcp_addr, 0); }
        else if (dst) { c.WritePtr(srcp_addr, reinterpret_cast<uint64_t>(s)); }
        c.SetX(0, cnt);
    });
    fn("mbsnrtowcs", [](CpuContext& c) {
        uint32_t* dst = reinterpret_cast<uint32_t*>(c.GetX(0));
        uint64_t srcp_addr = c.GetX(1);
        size_t nms = static_cast<size_t>(c.GetX(2));
        size_t len = static_cast<size_t>(c.GetX(3));
        const char* s = reinterpret_cast<const char*>(c.ReadPtr(srcp_addr));
        size_t cnt = 0;
        while (s && cnt < nms && *s && (!dst || cnt < len)) {
            if (dst) dst[cnt] = static_cast<unsigned char>(*s);
            ++s; ++cnt;
        }
        if (dst) {
            if (cnt < len && (!s || (cnt < nms && !*s))) {
                dst[cnt] = 0;
                c.WritePtr(srcp_addr, 0);
            } else {
                c.WritePtr(srcp_addr, reinterpret_cast<uint64_t>(s));
            }
        }
        c.SetX(0, cnt);
    });
    fn("wcsnrtombs", [](CpuContext& c) {
        char* dst = reinterpret_cast<char*>(c.GetX(0));
        uint64_t srcp_addr = c.GetX(1);
        size_t nwc = static_cast<size_t>(c.GetX(2));
        size_t len = static_cast<size_t>(c.GetX(3));
        const uint32_t* s = reinterpret_cast<const uint32_t*>(c.ReadPtr(srcp_addr));
        size_t cnt = 0;
        while (s && cnt < nwc && *s && (!dst || cnt < len)) {
            if (dst) dst[cnt] = static_cast<char>(*s & 0xFF);
            ++s; ++cnt;
        }
        if (dst) {
            if (cnt < len && (!s || (cnt < nwc && !*s))) {
                dst[cnt] = '\0';
                c.WritePtr(srcp_addr, 0);
            } else {
                c.WritePtr(srcp_addr, reinterpret_cast<uint64_t>(s));
            }
        }
        c.SetX(0, cnt);
    });
    auto wpred = [&](const std::string& nm, int(*p)(int)) {
        fn(nm, [p](CpuContext& c) { uint32_t wc = c.GetW(0); c.SetW(0, (wc < 128 && p(static_cast<int>(wc))) ? 1 : 0); });
    };
    wpred("iswalpha_l", std::isalpha); wpred("iswblank_l", [](int ch) -> int { return (ch == ' ' || ch == '\t') ? 1 : 0; });
    wpred("iswcntrl_l", std::iscntrl); wpred("iswdigit_l", std::isdigit);
    wpred("iswlower_l", std::islower); wpred("iswprint_l", std::isprint);
    wpred("iswpunct_l", std::ispunct); wpred("iswspace_l", std::isspace);
    wpred("iswupper_l", std::isupper); wpred("iswxdigit_l", std::isxdigit);
    auto do_towlower = [](CpuContext& c) { uint32_t w = c.GetW(0); c.SetW(0, w < 128 ? static_cast<uint32_t>(std::tolower(static_cast<int>(w))) : w); };
    auto do_towupper = [](CpuContext& c) { uint32_t w = c.GetW(0); c.SetW(0, w < 128 ? static_cast<uint32_t>(std::toupper(static_cast<int>(w))) : w); };
    fn("towlower", do_towlower);
    fn("towlower_l", do_towlower);
    fn("towupper", do_towupper);
    fn("towupper_l", do_towupper);
    fn("wctype", [](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        if (!p) { c.SetX(0, 0); return; }
        uint32_t id = 0;
        if (std::strcmp(p, "alnum") == 0) id = 1;
        else if (std::strcmp(p, "alpha") == 0) id = 2;
        else if (std::strcmp(p, "blank") == 0) id = 3;
        else if (std::strcmp(p, "cntrl") == 0) id = 4;
        else if (std::strcmp(p, "digit") == 0) id = 5;
        else if (std::strcmp(p, "graph") == 0) id = 6;
        else if (std::strcmp(p, "lower") == 0) id = 7;
        else if (std::strcmp(p, "print") == 0) id = 8;
        else if (std::strcmp(p, "punct") == 0) id = 9;
        else if (std::strcmp(p, "space") == 0) id = 10;
        else if (std::strcmp(p, "upper") == 0) id = 11;
        else if (std::strcmp(p, "xdigit") == 0) id = 12;
        c.SetX(0, id);
    });
    fn("iswctype", [](CpuContext& c) {
        uint32_t wc = c.GetW(0);
        uint32_t desc = c.GetW(1);
        int r = 0;
        if (wc < 128) {
            int ch = static_cast<int>(wc);
            switch (desc) {
                case 1: r = std::isalnum(ch); break;
                case 2: r = std::isalpha(ch); break;
                case 3: r = (ch == ' ' || ch == '\t'); break;
                case 4: r = std::iscntrl(ch); break;
                case 5: r = std::isdigit(ch); break;
                case 6: r = std::isgraph(ch); break;
                case 7: r = std::islower(ch); break;
                case 8: r = std::isprint(ch); break;
                case 9: r = std::ispunct(ch); break;
                case 10: r = std::isspace(ch); break;
                case 11: r = std::isupper(ch); break;
                case 12: r = std::isxdigit(ch); break;
                default: break;
            }
        }
        c.SetW(0, r ? 1u : 0u);
    });
    auto do_wcscoll = [](CpuContext& c) {
        const uint32_t* a = reinterpret_cast<const uint32_t*>(c.GetX(0));
        const uint32_t* b = reinterpret_cast<const uint32_t*>(c.GetX(1));
        while (*a && *a == *b) { ++a; ++b; }
        c.SetW(0, *a < *b ? static_cast<uint32_t>(-1) : (*a > *b ? 1u : 0u));
    };
    fn("wcscoll", do_wcscoll);
    fn("wcscoll_l", do_wcscoll);
    auto do_wcsxfrm = [](CpuContext& c) {
        uint32_t* dst = reinterpret_cast<uint32_t*>(c.GetX(0));
        const uint32_t* src = reinterpret_cast<const uint32_t*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        size_t len = 0; while (src[len]) ++len;
        if (dst && n > 0) { size_t cp = std::min(len, n - 1); std::memcpy(dst, src, cp * 4); dst[cp] = 0; }
        c.SetX(0, len);
    };
    fn("wcsxfrm", do_wcsxfrm);
    fn("wcsxfrm_l", do_wcsxfrm);
    fn("getwc", [](CpuContext& c) {
        FILE* fp = ResolveFilePtr(c.GetX(0));
        int ch = fp ? std::fgetc(fp) : EOF;
        c.SetW(0, ch == EOF ? 0xFFFFFFFFu : static_cast<uint32_t>(ch));
    });
    fn("putwc", [](CpuContext& c) {
        uint32_t wc = c.GetW(0);
        FILE* fp = ResolveFilePtr(c.GetX(1));
        int ch = fp ? std::fputc(static_cast<int>(wc & 0xFF), fp) : EOF;
        c.SetW(0, ch == EOF ? 0xFFFFFFFFu : wc);
    });
    fn("ungetwc", [](CpuContext& c) {
        uint32_t wc = c.GetW(0);
        FILE* fp = ResolveFilePtr(c.GetX(1));
        if (!fp || wc == 0xFFFFFFFFu) { c.SetW(0, 0xFFFFFFFFu); return; }
        int ch = std::ungetc(static_cast<int>(wc & 0xFF), fp);
        c.SetW(0, ch == EOF ? 0xFFFFFFFFu : wc);
    });
    auto wtoascii = [](const uint32_t* ws) {
        std::string s;
        while (ws && *ws) { s.push_back((*ws < 128) ? static_cast<char>(*ws) : '?'); ++ws; }
        return s;
    };
    fn("wcsftime", [=](CpuContext& c) {
        uint32_t* dst = reinterpret_cast<uint32_t*>(c.GetX(0));
        size_t maxn = static_cast<size_t>(c.GetX(1));
        std::string fmt = wtoascii(reinterpret_cast<const uint32_t*>(c.GetX(2)));
        std::tm tm_v{};
        const auto* raw_tm = reinterpret_cast<const int32_t*>(c.GetX(3));
        if (raw_tm) {
            tm_v.tm_sec = raw_tm[0]; tm_v.tm_min = raw_tm[1]; tm_v.tm_hour = raw_tm[2];
            tm_v.tm_mday = raw_tm[3]; tm_v.tm_mon = raw_tm[4]; tm_v.tm_year = raw_tm[5];
            tm_v.tm_wday = raw_tm[6]; tm_v.tm_yday = raw_tm[7]; tm_v.tm_isdst = raw_tm[8];
        }
        std::string tmp_buf(std::max<size_t>(maxn + 1, 128), '\0');
        size_t n = std::strftime(tmp_buf.data(), tmp_buf.size(), fmt.c_str(), &tm_v);
        if (dst && maxn > 0) {
            size_t cp = std::min(n, maxn - 1);
            for (size_t i = 0; i < cp; ++i) dst[i] = static_cast<unsigned char>(tmp_buf[i]);
            dst[cp] = 0;
        }
        c.SetX(0, n);
    });
    fn("wcstol", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        errno = 0;
        if (c.IsArm32()) {
            long v = std::strtol(s.c_str(), &end, static_cast<int>(c.GetW(2)));
            if (errno) SyncErrno();
            if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
            c.SetW(0, static_cast<uint32_t>(v));
            return;
        }
        long long v = std::strtoll(s.c_str(), &end, static_cast<int>(c.GetW(2)));
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetX(0, static_cast<uint64_t>(v));
    });
    fn("wcstoll", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        errno = 0;
        long long v = std::strtoll(s.c_str(), &end, static_cast<int>(c.GetW(2)));
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetU64Ret(static_cast<uint64_t>(v));
    });
    fn("wcstoul", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        errno = 0;
        if (c.IsArm32()) {
            unsigned long v = std::strtoul(s.c_str(), &end, static_cast<int>(c.GetW(2)));
            if (errno) SyncErrno();
            if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
            c.SetW(0, static_cast<uint32_t>(v));
            return;
        }
        unsigned long long v = std::strtoull(s.c_str(), &end, static_cast<int>(c.GetW(2)));
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetX(0, v);
    });
    fn("wcstoull", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        errno = 0;
        unsigned long long v = std::strtoull(s.c_str(), &end, static_cast<int>(c.GetW(2)));
        if (errno) SyncErrno();
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetU64Ret(v);
    });
    fn("wcstod", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetD(0, d);
    });
    fn("wcstof", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        float f = std::strtof(s.c_str(), &end);
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        c.SetS(0, f);
    });
    fn("wcstold", [=](CpuContext& c) {
        const uint32_t* ws = reinterpret_cast<const uint32_t*>(c.GetX(0));
        uint64_t end_addr = c.GetX(1);
        std::string s = wtoascii(ws);
        char* end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        if (end_addr) c.WritePtr(end_addr, ws ? reinterpret_cast<uint64_t>(ws + static_cast<size_t>(end - s.c_str())) : 0);
        if (c.IsArm32()) c.SetD(0, d);
        else c.jit->SetVector(0, DoubleToBinary128(d));
    });
    fn("swprintf", [=](CpuContext& c) {
        uint32_t* dst = reinterpret_cast<uint32_t*>(c.GetX(0));
        size_t maxn = static_cast<size_t>(c.GetX(1));
        std::string fmt = wtoascii(reinterpret_cast<const uint32_t*>(c.GetX(2)));
        auto r = ArgReader::FromDirect(c, 3, 0);
        std::string res = FormatAapcs64(fmt.c_str(), r);
        if (dst && maxn > 0) {
            size_t cp = std::min(res.size(), maxn - 1);
            for (size_t i = 0; i < cp; ++i) dst[i] = static_cast<unsigned char>(res[i]);
            dst[cp] = 0;
        }
        c.SetW(0, static_cast<uint32_t>(res.size()));
    });

    // ---- Formatting & scanning ----
    fn("snprintf", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t sz = static_cast<size_t>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(2));
        auto r = ArgReader::FromDirect(c, 3, 0);
        std::string s = FormatAapcs64(fmt, r);
        if (buf && sz > 0) {
            size_t cp = std::min(s.size(), sz - 1);
            std::memcpy(buf, s.data(), cp);
            buf[cp] = '\0';
        }
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("sprintf", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        auto r = ArgReader::FromDirect(c, 2, 0);
        std::string s = FormatAapcs64(fmt, r);
        if (buf) std::memcpy(buf, s.c_str(), s.size() + 1);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("vsnprintf", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t sz = static_cast<size_t>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(2));
        auto r = ArgReader::FromVaList(c, c.GetX(3));
        std::string s = FormatAapcs64(fmt, r);
        if (buf && sz > 0) {
            size_t cp = std::min(s.size(), sz - 1);
            std::memcpy(buf, s.data(), cp);
            buf[cp] = '\0';
        }
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("__vsnprintf_chk", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t sz = static_cast<size_t>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(4));
        auto r = ArgReader::FromVaList(c, c.GetX(5));
        std::string s = FormatAapcs64(fmt, r);
        if (buf && sz > 0) {
            size_t cp = std::min(s.size(), sz - 1);
            std::memcpy(buf, s.data(), cp);
            buf[cp] = '\0';
        }
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("__vsprintf_chk", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(3));
        auto r = ArgReader::FromVaList(c, c.GetX(4));
        std::string s = FormatAapcs64(fmt, r);
        if (buf) std::memcpy(buf, s.c_str(), s.size() + 1);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("vasprintf", [this](CpuContext& c) {
        uint64_t outp_addr = c.GetX(0);
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        auto r = ArgReader::FromVaList(c, c.GetX(2));
        std::string s = FormatAapcs64(fmt, r);
        char* mem = static_cast<char*>(cpu_.AllocGuestMem(s.size() + 1, 16));
        if (mem) std::memcpy(mem, s.c_str(), s.size() + 1);
        c.WritePtr(outp_addr, reinterpret_cast<uint64_t>(mem));
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("printf", [](CpuContext& c) {
        const char* fmt = reinterpret_cast<const char*>(c.GetX(0));
        auto r = ArgReader::FromDirect(c, 1, 0);
        std::string s = FormatAapcs64(fmt, r);
        std::fwrite(s.data(), 1, s.size(), stdout);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("vprintf", [](CpuContext& c) {
        const char* fmt = reinterpret_cast<const char*>(c.GetX(0));
        auto r = ArgReader::FromVaList(c, c.GetX(1));
        std::string s = FormatAapcs64(fmt, r);
        std::fwrite(s.data(), 1, s.size(), stdout);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("fprintf", [](CpuContext& c) {
        FILE* fp = ResolveFilePtr(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        auto r = ArgReader::FromDirect(c, 2, 0);
        std::string s = FormatAapcs64(fmt, r);
        if (fp) std::fwrite(s.data(), 1, s.size(), fp);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("vfprintf", [](CpuContext& c) {
        FILE* fp = ResolveFilePtr(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        auto r = ArgReader::FromVaList(c, c.GetX(2));
        std::string s = FormatAapcs64(fmt, r);
        if (fp) std::fwrite(s.data(), 1, s.size(), fp);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("puts", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::puts(reinterpret_cast<const char*>(c.GetX(0))))); });
    fn("perror", [](CpuContext& c) { std::perror(reinterpret_cast<const char*>(c.GetX(0))); });
    auto translate_scanf_fmt = [a32](const char* fmt, char* stack_buf, size_t stack_cap,
                                     std::string& heap_buf, int& out_nargs) -> const char* {
        // On AArch64 (LP64), %ld/%lu/%lx/%zd are 64-bit, while on ARM32 (ILP32) they are 32-bit like MSVC.
        out_nargs = 0;
        if (!fmt) return "";
        // Fast pass: count args and check if any specifier actually needs rewriting (zero copy/alloc).
        bool needs_rewrite = false;
        int nargs = 0;
        for (const char* p = fmt; *p; ) {
            if (*p != '%') { ++p; continue; }
            ++p;
            if (*p == '%') { ++p; continue; }
            bool suppress = false;
            if (*p == '*') { suppress = true; ++p; }
            while (*p >= '0' && *p <= '9') ++p;
            if (!a32 && *p == 'l' && p[1] != 'l' &&
                (p[1] == 'd' || p[1] == 'i' || p[1] == 'u' || p[1] == 'o' || p[1] == 'x' || p[1] == 'X')) {
                needs_rewrite = true;
                ++p;
            } else if (*p == 'j' || *p == 'z' || *p == 't') {
                needs_rewrite = true;
                ++p;
            } else if (*p == 'l' && p[1] == 'l') {
                p += 2;
            } else if (*p == 'h' && p[1] == 'h') {
                p += 2;
            } else if (*p == 'h' || *p == 'l' || *p == 'L') {
                ++p;
            }
            if (*p == '[') {
                ++p;
                if (*p == '^') ++p;
                if (*p == ']') ++p;
                while (*p && *p != ']') ++p;
                if (*p == ']') ++p;
            } else if (*p == 'p' && a32) {
                needs_rewrite = true;
                ++p;
            } else if (*p) {
                ++p;
            }
            if (!suppress) ++nargs;
        }
        out_nargs = nargs;
        if (!needs_rewrite) return fmt;

        // Slow path: rewrite into caller's stack buffer (falls back to heap only for very long formats).
        size_t pos = 0;
        bool use_heap = false;
        auto push_ch = [&](char ch) {
            if (!use_heap) {
                if (pos + 2 < stack_cap) {
                    stack_buf[pos++] = ch;
                    return;
                }
                heap_buf.assign(stack_buf, pos);
                use_heap = true;
            }
            heap_buf.push_back(ch);
        };
        for (const char* p = fmt; *p; ) {
            if (*p != '%') { push_ch(*p++); continue; }
            push_ch(*p++);
            if (*p == '%') { push_ch(*p++); continue; }
            if (*p == '*') push_ch(*p++);
            while (*p >= '0' && *p <= '9') push_ch(*p++);
            if (!a32 && *p == 'l' && p[1] != 'l' &&
                (p[1] == 'd' || p[1] == 'i' || p[1] == 'u' || p[1] == 'o' || p[1] == 'x' || p[1] == 'X')) {
                push_ch('l'); push_ch('l');
                ++p;
            } else if (*p == 'j' || (!a32 && (*p == 'z' || *p == 't'))) {
                push_ch('l'); push_ch('l');
                ++p;
            } else if (a32 && (*p == 'z' || *p == 't')) {
                ++p;
            } else if (*p == 'l' && p[1] == 'l') {
                push_ch('l'); push_ch('l');
                p += 2;
            } else if (*p == 'h' && p[1] == 'h') {
                push_ch('h'); push_ch('h');
                p += 2;
            } else if (*p == 'h' || *p == 'l' || *p == 'L') {
                push_ch(*p++);
            }
            if (*p == '[') {
                push_ch(*p++);
                if (*p == '^') push_ch(*p++);
                if (*p == ']') push_ch(*p++);
                while (*p && *p != ']') push_ch(*p++);
                if (*p == ']') push_ch(*p++);
            } else if (*p == 'p' && a32) {
                push_ch('x');
                ++p;
            } else if (*p) {
                push_ch(*p++);
            }
        }
        if (use_heap) return heap_buf.c_str();
        stack_buf[pos] = '\0';
        return stack_buf;
    };
    fn("sscanf", [translate_scanf_fmt](CpuContext& c) {
        const char* str = reinterpret_cast<const char*>(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        if (!str || !fmt) { c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int fast_nargs = 0;
        if (IsSimpleScanfFormat(fmt, fast_nargs)) {
            auto r = ArgReader::FromDirect(c, 2, 0);
            void* a[16]{};
            for (int i = 0; i < fast_nargs; ++i) a[i] = reinterpret_cast<void*>(r.NextPtr());
            StrScanSrc src{str};
            int rc = FastScanImpl(src, fmt, c.IsArm32(), a);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        char sbuf[256];
        std::string hbuf;
        int nargs = 0;
        const char* wfmt = translate_scanf_fmt(fmt, sbuf, sizeof(sbuf), hbuf, nargs);
        auto r = ArgReader::FromDirect(c, 2, 0);
        void* a[16]{};
        for (int i = 0; i < std::min(nargs, 16); ++i) a[i] = reinterpret_cast<void*>(r.NextPtr());
        int rc = std::sscanf(str, wfmt,
                             a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                             a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("vsscanf", [translate_scanf_fmt](CpuContext& c) {
        const char* str = reinterpret_cast<const char*>(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        if (!str || !fmt) { c.SetW(0, static_cast<uint32_t>(-1)); return; }
        char sbuf[256];
        std::string hbuf;
        int nargs = 0;
        const char* wfmt = translate_scanf_fmt(fmt, sbuf, sizeof(sbuf), hbuf, nargs);
        auto r = ArgReader::FromVaList(c, c.GetX(2));
        void* a[16]{};
        for (int i = 0; i < std::min(nargs, 16); ++i) a[i] = reinterpret_cast<void*>(r.NextPtr());
        int rc = std::sscanf(str, wfmt,
                             a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                             a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("fscanf", [translate_scanf_fmt](CpuContext& c) {
        FILE* fp = ResolveFilePtr(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        if (!fp || !fmt) { c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int fast_nargs = 0;
        if (IsSimpleScanfFormat(fmt, fast_nargs)) {
            auto r = ArgReader::FromDirect(c, 2, 0);
            void* a[16]{};
            for (int i = 0; i < fast_nargs; ++i) a[i] = reinterpret_cast<void*>(r.NextPtr());
            FileLockGuard guard(fp);
            FileScanSrc src{fp};
            int rc = FastScanImpl(src, fmt, c.IsArm32(), a);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        char sbuf[256];
        std::string hbuf;
        int nargs = 0;
        const char* wfmt = translate_scanf_fmt(fmt, sbuf, sizeof(sbuf), hbuf, nargs);
        auto r = ArgReader::FromDirect(c, 2, 0);
        void* a[16]{};
        for (int i = 0; i < std::min(nargs, 16); ++i) a[i] = reinterpret_cast<void*>(r.NextPtr());
        int rc = std::fscanf(fp, wfmt,
                             a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                             a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
        c.SetW(0, static_cast<uint32_t>(rc));
    });

    // ---- Math (libm) ----
    fn("sin", [](CpuContext& c) { c.SetD(0, std::sin(c.GetD(0))); });
    fn("cos", [](CpuContext& c) { c.SetD(0, std::cos(c.GetD(0))); });
    fn("tan", [](CpuContext& c) { c.SetD(0, std::tan(c.GetD(0))); });
    fn("asin", [](CpuContext& c) { c.SetD(0, std::asin(c.GetD(0))); });
    fn("acos", [](CpuContext& c) { c.SetD(0, std::acos(c.GetD(0))); });
    fn("atan", [](CpuContext& c) { c.SetD(0, std::atan(c.GetD(0))); });
    fn("atan2", [](CpuContext& c) { c.SetD(0, std::atan2(c.GetD(0), c.GetD(1))); });
    fn("pow", [](CpuContext& c) { c.SetD(0, std::pow(c.GetD(0), c.GetD(1))); });
    fn("log", [](CpuContext& c) { c.SetD(0, std::log(c.GetD(0))); });
    fn("log10", [](CpuContext& c) { c.SetD(0, std::log10(c.GetD(0))); });
    fn("exp", [](CpuContext& c) { c.SetD(0, std::exp(c.GetD(0))); });
    fn("exp2", [](CpuContext& c) { c.SetD(0, std::exp2(c.GetD(0))); });
    fn("floor", [](CpuContext& c) { c.SetD(0, std::floor(c.GetD(0))); });
    fn("ceil", [](CpuContext& c) { c.SetD(0, std::ceil(c.GetD(0))); });
    fn("rint", [](CpuContext& c) { c.SetD(0, std::rint(c.GetD(0))); });
    fn("round", [](CpuContext& c) { c.SetD(0, std::round(c.GetD(0))); });
    fn("fmod", [](CpuContext& c) { c.SetD(0, std::fmod(c.GetD(0), c.GetD(1))); });
    fn("ldexp", [](CpuContext& c) {
        auto a = c.Args();
        double x = a.NextF64();
        int exp = static_cast<int>(a.NextU32());
        c.SetD(0, std::ldexp(x, exp));
    });
    fn("frexp", [](CpuContext& c) {
        auto a = c.Args();
        double x = a.NextF64();
        int* exp = reinterpret_cast<int*>(a.NextPtr());
        c.SetD(0, std::frexp(x, exp));
    });
    fn("modf", [](CpuContext& c) {
        auto a = c.Args();
        double x = a.NextF64();
        double* ip = reinterpret_cast<double*>(a.NextPtr());
        c.SetD(0, std::modf(x, ip));
    });
    fn("__fpclassifyd", [](CpuContext& c) {
        double x = c.GetD(0);
        int cl = std::fpclassify(x);
        // Android Bionic math.h constants: FP_INFINITE=1, FP_NAN=2, FP_NORMAL=4, FP_SUBNORMAL=8, FP_ZERO=16.
        uint32_t res = 4u;
        if (cl == FP_INFINITE) res = 1u;
        else if (cl == FP_NAN) res = 2u;
        else if (cl == FP_SUBNORMAL) res = 8u;
        else if (cl == FP_ZERO) res = 16u;
        c.SetW(0, res);
    });

    fn("sinf", [](CpuContext& c) { c.SetS(0, std::sinf(c.GetS(0))); });
    fn("cosf", [](CpuContext& c) { c.SetS(0, std::cosf(c.GetS(0))); });
    fn("tanf", [this](CpuContext& c) {
        const float x = c.GetS(0);
        float out = std::tanf(x);
        const int fov_deg = race_fov_deg_.load(std::memory_order_relaxed);
        const uint64_t lr = c.GetLR() & ~1ULL;
        bool scale_fov = false;
        if (race_fov_tanf_lo_ != 0 && lr >= race_fov_tanf_lo_ && lr <= race_fov_tanf_hi_) {
            race_cam_hits_.fetch_add(1, std::memory_order_relaxed);
            scale_fov = true;
        } else if (render_fov_tanf_lo_ != 0 && lr >= render_fov_tanf_lo_ && lr <= render_fov_tanf_hi_ &&
                   race_fov_active_.load(std::memory_order_relaxed) &&
                   std::fabs(x - 0.78539816f) > 0.002f) {
            // Scale active race 3D scene projection while leaving 90-degree cubemap reflection faces untouched.
            scale_fov = true;
        }
        if (scale_fov && fov_deg != 90) {
            // Scale frustum tangent by tan(fov/2) / tan(45 deg) so 90 = stock and 70..150 matches FPS FOV.
            const float clamped_deg = static_cast<float>(std::clamp(fov_deg, 70, 150));
            const float tan_scale = std::tanf(clamped_deg * (3.1415926535f / 360.0f));
            out = std::clamp(out * tan_scale, 0.10f, 5.0f);
        }
        c.SetS(0, out);
    });
    fn("asinf", [](CpuContext& c) { c.SetS(0, std::asinf(c.GetS(0))); });
    fn("acosf", [](CpuContext& c) { c.SetS(0, std::acosf(c.GetS(0))); });
    fn("atanf", [](CpuContext& c) { c.SetS(0, std::atanf(c.GetS(0))); });
    fn("atan2f", [](CpuContext& c) { c.SetS(0, std::atan2f(c.GetS(0), c.GetS(1))); });
    fn("powf", [](CpuContext& c) { c.SetS(0, std::powf(c.GetS(0), c.GetS(1))); });
    fn("logf", [](CpuContext& c) { c.SetS(0, std::logf(c.GetS(0))); });
    fn("log10f", [](CpuContext& c) { c.SetS(0, std::log10f(c.GetS(0))); });
    fn("expf", [](CpuContext& c) { c.SetS(0, std::expf(c.GetS(0))); });
    fn("exp2f", [](CpuContext& c) { c.SetS(0, std::exp2f(c.GetS(0))); });
    fn("floorf", [](CpuContext& c) { c.SetS(0, std::floorf(c.GetS(0))); });
    fn("ceilf", [](CpuContext& c) { c.SetS(0, std::ceilf(c.GetS(0))); });
    fn("roundf", [](CpuContext& c) { c.SetS(0, std::roundf(c.GetS(0))); });
    fn("lrintf", [](CpuContext& c) {
        if (c.IsArm32()) c.SetW(0, static_cast<uint32_t>(static_cast<int32_t>(std::lrintf(c.GetS(0)))));
        else c.SetX(0, static_cast<uint64_t>(std::llrintf(c.GetS(0))));
    });
    fn("fmodf", [](CpuContext& c) { c.SetS(0, std::fmodf(c.GetS(0), c.GetS(1))); });
    fn("modff", [](CpuContext& c) {
        auto a = c.Args();
        float x = a.NextF32();
        float* ip = reinterpret_cast<float*>(a.NextPtr());
        c.SetS(0, std::modff(x, ip));
    });
    fn("nextafterf", [](CpuContext& c) { c.SetS(0, std::nextafterf(c.GetS(0), c.GetS(1))); });
    fn("sincosf", [](CpuContext& c) {
        auto a = c.Args();
        float x = a.NextF32();
        auto* sp = reinterpret_cast<float*>(a.NextPtr());
        auto* cp = reinterpret_cast<float*>(a.NextPtr());
        if (sp) *sp = std::sinf(x);
        if (cp) *cp = std::cosf(x);
    });
    fn("rand", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::rand())); });
    fn("srand", [](CpuContext& c) { std::srand(c.GetW(0)); });
    static std::atomic<uint64_t> g_rand48_state{0x1234ABCD330EULL};
    fn("srand48", [](CpuContext& c) {
        uint64_t seed = static_cast<uint64_t>(c.GetW(0));
        g_rand48_state.store((seed << 16) | 0x330EULL, std::memory_order_relaxed);
    });
    fn("lrand48", [](CpuContext& c) {
        uint64_t s = g_rand48_state.load(std::memory_order_relaxed);
        s = (0x5DEECE66DULL * s + 0xBULL) & ((1ULL << 48) - 1ULL);
        g_rand48_state.store(s, std::memory_order_relaxed);
        c.SetW(0, static_cast<uint32_t>((s >> 17) & 0x7FFFFFFFULL));
    });
    fn("drand48", [](CpuContext& c) {
        uint64_t s = g_rand48_state.load(std::memory_order_relaxed);
        s = (0x5DEECE66DULL * s + 0xBULL) & ((1ULL << 48) - 1ULL);
        g_rand48_state.store(s, std::memory_order_relaxed);
        c.SetD(0, static_cast<double>(s) / static_cast<double>(1ULL << 48));
    });

    // ---- File I/O (stdio + POSIX fd + layered VFS) ----
    fn("fopen", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        const char* m = reinterpret_cast<const char*>(c.GetX(1));
        if (!p || !m) { c.SetX(0, 0); return; }
        bool write_mode = (std::strpbrk(m, "wa+") != nullptr);
        std::filesystem::path host_p;
        if (write_mode) {
            host_p = vfs_.ResolveWrite(p);
            if (host_p.empty()) { SetBionicErrno(13); c.SetX(0, 0); return; }
            std::error_code ex_ec;
            if ((std::strchr(m, '+') || std::strchr(m, 'a')) && !std::filesystem::exists(host_p, ex_ec)) {
                auto ro = vfs_.StatRead(p);
                if (ro.exists && !ro.host_path.empty() && ro.host_path != host_p) {
                    std::error_code ec;
                    std::filesystem::copy_file(ro.host_path, host_p, ec);
                }
            }
        } else {
            auto st = vfs_.StatRead(p);
            if (!st.exists || st.is_dir) {
                SetBionicErrno(st.is_dir ? 21 : 2);
                c.SetX(0, 0);
                return;
            }
            host_p = std::move(st.host_path);
        }
        wchar_t wmode[16]{};
        size_t wn = 0;
        bool has_b = false;
        for (const char* q = m; *q && wn + 2 < sizeof(wmode) / sizeof(wchar_t); ++q) {
            if (*q == 'r' || *q == 'w' || *q == 'a' || *q == '+' || *q == 'b') {
                if (*q == 'b') has_b = true;
                wmode[wn++] = static_cast<wchar_t>(*q);
            }
        }
        if (wn == 0) { wmode[0] = L'r'; wmode[1] = L'b'; wmode[2] = L'\0'; }
        else {
            if (!has_b) wmode[wn++] = L'b';
            wmode[wn] = L'\0';
        }
        FILE* fp = _wfopen(host_p.c_str(), wmode);
        if (fp) {
            if (!write_mode) {
                std::setvbuf(fp, nullptr, _IOFBF, 65536);
            }
            RecordAudioPathIfRelevant(p);
        } else {
            SyncErrno();
        }
        c.SetX(0, WrapFilePtr(cpu_, fp));
    });
    fn("fdopen", [this](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        const char* m = reinterpret_cast<const char*>(c.GetX(1));
        std::string bin_mode;
        if (m) {
            for (const char* q = m; *q; ++q) {
                if (*q == 'r' || *q == 'w' || *q == 'a' || *q == '+' || *q == 'b') bin_mode.push_back(*q);
            }
        }
        if (bin_mode.empty()) bin_mode = "rb";
        if (bin_mode.find('b') == std::string::npos) bin_mode.push_back('b');
        FILE* fp = _fdopen(fd, bin_mode.c_str());
        if (!fp) SyncErrno();
        c.SetX(0, WrapFilePtr(cpu_, fp));
    });
    fn("fclose", [this](CpuContext& c) {
        uint64_t gfp = c.GetX(0);
        FILE* fp = ResolveFilePtr(gfp);
        if (!fp || fp == stdin || fp == stdout || fp == stderr) { c.SetW(0, 0); return; }
        int r = std::fclose(fp);
        ReleaseFileHandle(cpu_, gfp);
        c.SetW(0, static_cast<uint32_t>(r));
    });
    fn("fread", [](CpuContext& c) {
        c.SetX(0, std::fread(reinterpret_cast<void*>(c.GetX(0)), static_cast<size_t>(c.GetX(1)), static_cast<size_t>(c.GetX(2)), ResolveFilePtr(c.GetX(3))));
    });
    fn("fwrite", [](CpuContext& c) {
        c.SetX(0, std::fwrite(reinterpret_cast<const void*>(c.GetX(0)), static_cast<size_t>(c.GetX(1)), static_cast<size_t>(c.GetX(2)), ResolveFilePtr(c.GetX(3))));
    });
    fn("__fwrite_chk", [](CpuContext& c) {
        c.SetX(0, std::fwrite(reinterpret_cast<const void*>(c.GetX(0)), static_cast<size_t>(c.GetX(1)), static_cast<size_t>(c.GetX(2)), ResolveFilePtr(c.GetX(3))));
    });
    auto do_fseek = [](CpuContext& c) {
        int64_t off = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(1))) : static_cast<int64_t>(c.GetX(1));
        c.SetW(0, static_cast<uint32_t>(_fseeki64(ResolveFilePtr(c.GetX(0)), off, static_cast<int>(c.GetW(2)))));
    };
    fn("fseek", do_fseek);
    fn("fseeko", do_fseek);
    fn("ftell", [](CpuContext& c) { c.SetX(0, static_cast<uint64_t>(_ftelli64(ResolveFilePtr(c.GetX(0))))); });
    fn("ftello", [](CpuContext& c) { c.SetX(0, static_cast<uint64_t>(_ftelli64(ResolveFilePtr(c.GetX(0))))); });
    fn("rewind", [](CpuContext& c) { std::rewind(ResolveFilePtr(c.GetX(0))); });
    fn("fflush", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::fflush(ResolveFilePtr(c.GetX(0))))); });
    fn("feof", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::feof(ResolveFilePtr(c.GetX(0))))); });
    fn("ferror", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::ferror(ResolveFilePtr(c.GetX(0))))); });
    fn("clearerr", [](CpuContext& c) { std::clearerr(ResolveFilePtr(c.GetX(0))); });
    fn("fileno", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(_fileno(ResolveFilePtr(c.GetX(0))))); });
    fn("fgets", [](CpuContext& c) { c.SetX(0, reinterpret_cast<uint64_t>(std::fgets(reinterpret_cast<char*>(c.GetX(0)), static_cast<int>(c.GetW(1)), ResolveFilePtr(c.GetX(2))))); });
    fn("fputs", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::fputs(reinterpret_cast<const char*>(c.GetX(0)), ResolveFilePtr(c.GetX(1))))); });
    fn("fputc", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::fputc(static_cast<int>(c.GetW(0)), ResolveFilePtr(c.GetX(1))))); });
    fn("putc", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::fputc(static_cast<int>(c.GetW(0)), ResolveFilePtr(c.GetX(1))))); });
    fn("getc", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::fgetc(ResolveFilePtr(c.GetX(0))))); });
    fn("ungetc", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(std::ungetc(static_cast<int>(c.GetW(0)), ResolveFilePtr(c.GetX(1))))); });
    fn("setvbuf", [](CpuContext& c) {
        FILE* fp = ResolveFilePtr(c.GetX(0));
        if (!fp) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        char* buf = reinterpret_cast<char*>(c.GetX(1));
        int bionic_mode = static_cast<int>(c.GetW(2));
        size_t sz = static_cast<size_t>(c.GetX(3));
        int win_mode = -1;
        if (bionic_mode == 0) win_mode = _IOFBF;
        else if (bionic_mode == 1) win_mode = _IOLBF;
        else if (bionic_mode == 2) win_mode = _IONBF;
        if (win_mode < 0) { SetBionicErrno(22); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        if (win_mode != _IONBF && !buf && sz < 2) sz = 4096;
        int rc = std::setvbuf(fp, (win_mode == _IONBF) ? nullptr : buf, win_mode, (win_mode == _IONBF) ? 0 : sz);
        if (rc != 0) SyncErrno();
        c.SetW(0, static_cast<uint32_t>(rc));
    });

    auto do_open = [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        int lflags = static_cast<int>(c.GetW(1));
        if (!p) { SetBionicErrno(14); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int acc = lflags & 3;
        bool write_mode = (acc == 1 || acc == 2 || (lflags & 0100) || (lflags & 01000) || (lflags & 02000));
        std::filesystem::path host_p;
        if (write_mode) {
            host_p = vfs_.ResolveWrite(p);
            if (host_p.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
            std::error_code ex_ec;
            if ((acc == 2 || (lflags & 02000)) && !std::filesystem::exists(host_p, ex_ec)) {
                auto ro = vfs_.StatRead(p);
                if (ro.exists && !ro.host_path.empty() && ro.host_path != host_p) {
                    std::error_code ec; std::filesystem::copy_file(ro.host_path, host_p, ec);
                }
            }
        } else {
            auto st = vfs_.StatRead(p);
            if (!st.exists || st.is_dir) {
                SetBionicErrno(st.is_dir ? 21 : 2);
                c.SetW(0, static_cast<uint32_t>(-1));
                return;
            }
            host_p = std::move(st.host_path);
        }
        int wflags = _O_BINARY;
        if (acc == 0) wflags |= _O_RDONLY;
        else if (acc == 1) wflags |= _O_WRONLY;
        else wflags |= _O_RDWR;
        if (lflags & 0100) wflags |= _O_CREAT;
        if (lflags & 0200) wflags |= _O_EXCL;
        if (lflags & 01000) wflags |= _O_TRUNC;
        if (lflags & 02000) wflags |= _O_APPEND;
        int fd = _wopen(host_p.c_str(), wflags, _S_IREAD | _S_IWRITE);
        if (fd >= 0) RecordAudioPathIfRelevant(p);
        else SyncErrno();
        c.SetW(0, static_cast<uint32_t>(fd));
    };
    fn("open", do_open);
    fn("__open_2", do_open);
    fn("close", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        if (fd < 0) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        if (CloseVirtSocket(fd)) { c.SetW(0, 0); return; }
        int r = _close(fd);
        if (r < 0) SyncErrno();
        c.SetW(0, static_cast<uint32_t>(r));
    });
    fn("read", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        if (fd == 0) { c.SetX(0, 0); return; } // Android apps map stdin to /dev/null (EOF)
        SOCKET s = INVALID_SOCKET;
        if (LookupVirtSocket(fd, s)) {
            int r = ::recv(s, reinterpret_cast<char*>(c.GetX(1)), static_cast<int>(c.GetW(2)), 0);
            if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
            c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
            return;
        }
        int r = _read(fd, reinterpret_cast<void*>(c.GetX(1)), static_cast<unsigned int>(c.GetW(2)));
        if (r < 0) SyncErrno();
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("__read_chk", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        if (fd == 0) { c.SetX(0, 0); return; }
        SOCKET s = INVALID_SOCKET;
        if (LookupVirtSocket(fd, s)) {
            int r = ::recv(s, reinterpret_cast<char*>(c.GetX(1)), static_cast<int>(c.GetW(2)), 0);
            if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
            c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
            return;
        }
        int r = _read(fd, reinterpret_cast<void*>(c.GetX(1)), static_cast<unsigned int>(c.GetW(2)));
        if (r < 0) SyncErrno();
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("write", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        SOCKET s = INVALID_SOCKET;
        if (LookupVirtSocket(fd, s)) {
            int r = ::send(s, reinterpret_cast<const char*>(c.GetX(1)), static_cast<int>(c.GetW(2)), 0);
            if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
            c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
            return;
        }
        int r = _write(fd, reinterpret_cast<const void*>(c.GetX(1)), static_cast<unsigned int>(c.GetW(2)));
        if (r < 0) SyncErrno();
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("writev", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        uint64_t iov_addr = c.GetX(1);
        int iovcnt = static_cast<int>(c.GetW(2));
        if (!iov_addr || iovcnt < 0) { SetBionicErrno(22); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        SOCKET s = INVALID_SOCKET;
        bool is_sock = LookupVirtSocket(fd, s);
        int64_t total = 0;
        const size_t step = c.IsArm32() ? 8u : 16u;
        for (int i = 0; i < iovcnt; ++i) {
            uint64_t base = c.ReadPtr(iov_addr + static_cast<uint64_t>(i) * step);
            size_t len = static_cast<size_t>(c.ReadPtr(iov_addr + static_cast<uint64_t>(i) * step + c.PtrSize()));
            if (len == 0) continue;
            int r = is_sock
                ? ::send(s, reinterpret_cast<const char*>(base), static_cast<int>(len), 0)
                : _write(fd, reinterpret_cast<const void*>(base), static_cast<unsigned int>(len));
            if (r < 0) {
                if (is_sock) SyncWsaErrno(); else SyncErrno();
                c.SetX(0, total > 0 ? static_cast<uint64_t>(total) : static_cast<uint64_t>(-1LL));
                return;
            }
            total += r;
            if (static_cast<size_t>(r) < len) break;
        }
        c.SetX(0, static_cast<uint64_t>(total));
    });
    fn("lseek", [](CpuContext& c) {
        int64_t off = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(1))) : static_cast<int64_t>(c.GetX(1));
        int64_t r = _lseeki64(static_cast<int>(c.GetW(0)), off, static_cast<int>(c.GetW(2)));
        if (r < 0) SyncErrno();
        c.SetX(0, static_cast<uint64_t>(r));
    });
    fn("lseek64", [](CpuContext& c) {
        auto a = c.Args();
        int fd = static_cast<int>(a.NextU32());
        int64_t off = static_cast<int64_t>(a.NextU64());
        int whence = static_cast<int>(a.NextU32());
        int64_t r = _lseeki64(fd, off, whence);
        if (r < 0) SyncErrno();
        c.SetU64Ret(static_cast<uint64_t>(r));
    });
    fn("fsync", [](CpuContext& c) { c.SetW(0, static_cast<uint32_t>(_commit(static_cast<int>(c.GetW(0))))); });
    fn("ftruncate", [](CpuContext& c) {
        int64_t len = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(1))) : static_cast<int64_t>(c.GetX(1));
        c.SetW(0, static_cast<uint32_t>(_chsize_s(static_cast<int>(c.GetW(0)), len) == 0 ? 0 : -1));
    });
    fn("truncate", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto hp = p ? vfs_.ResolveWrite(p) : std::filesystem::path();
        if (hp.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        uintmax_t sz = c.IsArm32() ? static_cast<uintmax_t>(c.GetW(1)) : static_cast<uintmax_t>(c.GetX(1));
        std::filesystem::resize_file(hp, sz, ec);
        if (!ec && p) vfs_.InvalidatePath(p);
        c.SetW(0, ec ? static_cast<uint32_t>(-1) : 0u);
    });
    fn("fcntl", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        int cmd = static_cast<int>(c.GetW(1));
        uint64_t arg = c.GetX(2);
        SOCKET s = INVALID_SOCKET;
        if (LookupVirtSocket(fd, s)) {
            if (cmd == 3) { // F_GETFL
                std::lock_guard<std::mutex> lk(g_sock_mtx);
                c.SetW(0, g_virt_nonblock[fd] ? 0x802u : 0x2u);
                return;
            }
            if (cmd == 4) { // F_SETFL
                bool nb = (arg & 0x800ULL) != 0;
                u_long mode = nb ? 1u : 0u;
                ioctlsocket(s, FIONBIO, &mode);
                std::lock_guard<std::mutex> lk(g_sock_mtx);
                g_virt_nonblock[fd] = nb;
                c.SetW(0, 0);
                return;
            }
        }
        c.SetW(0, 0);
    });
    fn("ioctl", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        uint32_t req = c.GetW(1);
        SOCKET s = INVALID_SOCKET;
        if (LookupVirtSocket(fd, s)) {
            if (req == 0x5421u) { // Linux FIONBIO
                int* pval = reinterpret_cast<int*>(c.GetX(2));
                u_long mode = (pval && *pval) ? 1u : 0u;
                int r = ioctlsocket(s, FIONBIO, &mode);
                if (r == 0) {
                    std::lock_guard<std::mutex> lk(g_sock_mtx);
                    g_virt_nonblock[fd] = (mode != 0);
                }
                c.SetW(0, static_cast<uint32_t>(r));
                return;
            }
            if (req == 0x541Bu) { // Linux FIONREAD
                u_long avail = 0;
                int r = ioctlsocket(s, FIONREAD, &avail);
                int* pval = reinterpret_cast<int*>(c.GetX(2));
                if (r == 0 && pval) *pval = static_cast<int>(avail);
                c.SetW(0, static_cast<uint32_t>(r));
                return;
            }
        }
        c.SetW(0, 0);
    });
    fn("pipe", [](CpuContext& c) {
        int* fds = reinterpret_cast<int*>(c.GetX(0));
        int r = _pipe(fds, 4096, _O_BINARY);
        if (r < 0) SyncErrno();
        c.SetW(0, static_cast<uint32_t>(r));
    });
    fn("sendfile", [](CpuContext& c) { c.SetX(0, static_cast<uint64_t>(-1)); SetBionicErrno(38); });

    // ---- stat / filesystem / dir ----
    auto do_stat = [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        uint64_t out_addr = c.GetX(1);
        if (!p || !out_addr) { SetBionicErrno(14); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        auto st = vfs_.StatRead(p);
        if (!st.exists) {
            SetBionicErrno(2);
            c.SetW(0, static_cast<uint32_t>(-1));
            return;
        }
        if (c.IsArm32()) {
            FillBionicStat32FromVfs(st, *reinterpret_cast<BionicStat32*>(out_addr));
        } else {
            FillBionicStatFromVfs(st, *reinterpret_cast<BionicStat64*>(out_addr));
        }
        c.SetW(0, 0);
    };
    fn("stat", do_stat);
    fn("lstat", do_stat);
    fn("fstat", [](CpuContext& c) {
        struct _stat64 ws{};
        if (_fstat64(static_cast<int>(c.GetW(0)), &ws) != 0) {
            SyncErrno();
            c.SetW(0, static_cast<uint32_t>(-1));
            return;
        }
        if (c.IsArm32()) {
            FillBionicStat32(ws, *reinterpret_cast<BionicStat32*>(c.GetX(1)));
        } else {
            FillBionicStat(ws, *reinterpret_cast<BionicStat64*>(c.GetX(1)));
        }
        c.SetW(0, 0);
    });
    fn("statfs", [](CpuContext& c) {
        void* raw = reinterpret_cast<void*>(c.GetX(1));
        if (raw) {
            if (c.IsArm32()) {
                struct StatFs32 {
                    uint32_t f_type;
                    uint32_t f_bsize;
                    uint64_t f_blocks;
                    uint64_t f_bfree;
                    uint64_t f_bavail;
                    uint64_t f_files;
                    uint64_t f_ffree;
                    uint64_t f_fsid;
                    uint32_t f_namelen;
                    uint32_t f_frsize;
                    uint32_t f_flags;
                    uint32_t f_spare[4];
                };
                auto* b = reinterpret_cast<StatFs32*>(raw);
                std::memset(b, 0, sizeof(StatFs32));
                b->f_type = 0xEF53u;
                b->f_bsize = 4096u;
                b->f_blocks = 10000000ULL;
                b->f_bfree = 5000000ULL;
                b->f_bavail = 5000000ULL;
                b->f_files = 1000000ULL;
                b->f_ffree = 500000ULL;
                b->f_namelen = 255u;
                b->f_frsize = 4096u;
            } else {
                uint64_t* buf = reinterpret_cast<uint64_t*>(raw);
                std::memset(buf, 0, 120);
                buf[0] = 0xEF53; // EXT4_SUPER_MAGIC
                buf[1] = 4096;   // f_bsize
                buf[2] = 10000000; // f_blocks
                buf[3] = 5000000;  // f_bfree
                buf[4] = 5000000;  // f_bavail
                buf[5] = 1000000;  // f_files
                buf[6] = 500000;   // f_ffree
                buf[8] = 255;      // f_namelen
                buf[9] = 4096;     // f_frsize
            }
        }
        c.SetW(0, 0);
    });
    fn("statvfs", [](CpuContext& c) {
        void* raw = reinterpret_cast<void*>(c.GetX(1));
        if (raw) {
            if (c.IsArm32()) {
                uint32_t* buf = reinterpret_cast<uint32_t*>(raw);
                std::memset(buf, 0, 44);
                buf[0] = 4096u; buf[1] = 4096u;
                buf[2] = 10000000u; buf[3] = 5000000u; buf[4] = 5000000u;
                buf[5] = 1000000u; buf[6] = 500000u; buf[7] = 500000u;
                buf[10] = 255u;
            } else {
                uint64_t* buf = reinterpret_cast<uint64_t*>(raw);
                std::memset(buf, 0, 112);
                buf[0] = 4096; buf[1] = 4096;
                buf[2] = 10000000; buf[3] = 5000000; buf[4] = 5000000;
                buf[5] = 1000000; buf[6] = 500000; buf[7] = 500000;
                buf[10] = 255;
            }
        }
        c.SetW(0, 0);
    });
    fn("access", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto st = vfs_.StatRead(p ? p : "");
        if (!st.exists) SetBionicErrno(2);
        c.SetW(0, st.exists ? 0u : static_cast<uint32_t>(-1));
    });
    fn("mkdir", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        if (p && (std::strcmp(p, "/storage") == 0 || std::strcmp(p, "/storage/") == 0 ||
                  std::strcmp(p, "/storage/rr3") == 0 || std::strcmp(p, "/storage/rr3/") == 0)) {
            c.SetW(0, 0u);
            return;
        }
        auto hp = p ? vfs_.ResolveWrite(p) : std::filesystem::path();
        if (hp.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        std::filesystem::create_directories(hp, ec);
        if (!ec && p) vfs_.InvalidatePath(p);
        c.SetW(0, ec ? static_cast<uint32_t>(-1) : 0u);
    });
    fn("rmdir", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto hp = p ? vfs_.ResolveWrite(p) : std::filesystem::path();
        if (hp.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        bool ok = std::filesystem::remove(hp, ec);
        if (ok && p) vfs_.InvalidatePath(p);
        c.SetW(0, (ok && !ec) ? 0u : static_cast<uint32_t>(-1));
    });
    fn("unlink", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto hp = p ? vfs_.ResolveWrite(p) : std::filesystem::path();
        if (hp.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        bool ok = std::filesystem::remove(hp, ec);
        if (ok && p) vfs_.InvalidatePath(p);
        if (!ok) SetBionicErrno(2);
        c.SetW(0, ok ? 0u : static_cast<uint32_t>(-1));
    });
    fn("remove", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto hp = p ? vfs_.ResolveWrite(p) : std::filesystem::path();
        if (hp.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        bool ok = std::filesystem::remove(hp, ec);
        if (ok && p) vfs_.InvalidatePath(p);
        if (!ok) SetBionicErrno(2);
        c.SetW(0, ok ? 0u : static_cast<uint32_t>(-1));
    });
    fn("rename", [this](CpuContext& c) {
        const char* p0 = reinterpret_cast<const char*>(c.GetX(0));
        const char* p1 = reinterpret_cast<const char*>(c.GetX(1));
        auto src = p0 ? vfs_.ResolveWrite(p0) : std::filesystem::path();
        auto dst = p1 ? vfs_.ResolveWrite(p1) : std::filesystem::path();
        if (src.empty() || dst.empty()) { SetBionicErrno(13); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        std::error_code ec;
        std::filesystem::rename(src, dst, ec);
        if (!ec) {
            if (p0) vfs_.InvalidatePath(p0);
            if (p1) vfs_.InvalidatePath(p1);
        }
        if (ec) SetBionicErrno(2);
        c.SetW(0, ec ? static_cast<uint32_t>(-1) : 0u);
    });
    fn("opendir", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        auto dirs = vfs_.ResolveReadDirs(p ? p : "");
        if (dirs.empty()) {
            SetBionicErrno(2);
            c.SetX(0, 0);
            return;
        }
        auto hd = std::make_unique<HostDir>();
        hd->cur = static_cast<BionicDirent*>(cpu_.AllocGuestMem(sizeof(BionicDirent), 8));
        if (!hd->cur) { SetBionicErrno(12); c.SetX(0, 0); return; }
        std::unordered_map<std::string, uint8_t> seen;
        for (const auto& dir : dirs) {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                if (ec) break;
                const auto u8 = entry.path().filename().u8string();
                std::string nm(reinterpret_cast<const char*>(u8.data()), u8.size());
                if (seen.find(nm) == seen.end()) {
                    std::error_code dec;
                    seen[nm] = entry.is_directory(dec) ? 4 : 8;
                }
            }
        }
        hd->entries.emplace_back(".", 4);
        hd->entries.emplace_back("..", 4);
        for (auto& kv : seen) hd->entries.emplace_back(kv.first, kv.second);
        uint64_t h = 0;
        {
            std::lock_guard<std::mutex> lk(g_dir_mtx);
            h = g_next_dir_handle++;
            g_dirs[h] = std::move(hd);
        }
        c.SetX(0, h);
    });
    fn("readdir", [](CpuContext& c) {
        HostDir* hd = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_dir_mtx);
            auto it = g_dirs.find(c.GetX(0));
            if (it != g_dirs.end()) hd = it->second.get();
        }
        if (!hd || !hd->cur || hd->idx >= hd->entries.size()) { c.SetX(0, 0); return; }
        auto& e = hd->entries[hd->idx++];
        std::memset(hd->cur, 0, sizeof(BionicDirent));
        hd->cur->d_ino = hd->idx;
        hd->cur->d_off = static_cast<int64_t>(hd->idx);
        hd->cur->d_reclen = sizeof(BionicDirent);
        hd->cur->d_type = e.second;
        std::strncpy(hd->cur->d_name, e.first.c_str(), sizeof(hd->cur->d_name) - 1);
        c.SetX(0, reinterpret_cast<uint64_t>(hd->cur));
    });
    fn("closedir", [this](CpuContext& c) {
        std::unique_ptr<HostDir> hd;
        {
            std::lock_guard<std::mutex> lk(g_dir_mtx);
            auto it = g_dirs.find(c.GetX(0));
            if (it != g_dirs.end()) {
                hd = std::move(it->second);
                g_dirs.erase(it);
            }
        }
        if (hd && hd->cur) cpu_.FreeGuestMem(hd->cur);
        c.SetW(0, 0);
    });
    fn("getcwd", [this](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t sz = static_cast<size_t>(c.GetX(1));
        const char* cwd = LayeredVfs::kAndroidFilesRoot;
        if (!buf) {
            sz = std::strlen(cwd) + 1;
            buf = static_cast<char*>(cpu_.AllocGuestMem(sz, 8));
        }
        if (buf && sz > 0) {
            std::strncpy(buf, cwd, sz - 1);
            buf[sz - 1] = '\0';
        }
        c.SetX(0, reinterpret_cast<uint64_t>(buf));
    });
    fn("chdir", [](CpuContext& c) { c.SetW(0, 0); });
    fn("realpath", [this](CpuContext& c) {
        const char* p = reinterpret_cast<const char*>(c.GetX(0));
        char* resolved = reinterpret_cast<char*>(c.GetX(1));
        std::string s = p ? p : "";
        if (!resolved) resolved = static_cast<char*>(cpu_.AllocGuestMem(s.size() + 1, 8));
        if (resolved) std::memcpy(resolved, s.c_str(), s.size() + 1);
        c.SetX(0, reinterpret_cast<uint64_t>(resolved));
    });
    fn("readlink", [](CpuContext& c) { SetBionicErrno(22); c.SetX(0, static_cast<uint64_t>(-1)); });
    fn("symlink", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("link", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("fchmod", [](CpuContext& c) { c.SetW(0, 0); });
    fn("fchmodat", [](CpuContext& c) { c.SetW(0, 0); });
    fn("chown", [](CpuContext& c) { c.SetW(0, 0); });
    fn("fchown", [](CpuContext& c) { c.SetW(0, 0); });
    fn("utime", [](CpuContext& c) { c.SetW(0, 0); });
    fn("utimes", [](CpuContext& c) { c.SetW(0, 0); });
    fn("utimensat", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pathconf", [](CpuContext& c) { c.SetX(0, 255); });
    fn("getpwuid_r", [](CpuContext& c) { c.SetW(0, 2); });

    // ---- Time / sleep ----
    fn("time", [](CpuContext& c) {
        int64_t t = static_cast<int64_t>(std::time(nullptr));
        if (c.IsArm32()) {
            auto* out = reinterpret_cast<int32_t*>(c.GetX(0));
            if (out) *out = static_cast<int32_t>(t);
            c.SetW(0, static_cast<uint32_t>(t));
        } else {
            auto* out = reinterpret_cast<int64_t*>(c.GetX(0));
            if (out) *out = t;
            c.SetX(0, static_cast<uint64_t>(t));
        }
    });
    fn("difftime", [](CpuContext& c) {
        int64_t t1 = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(0))) : static_cast<int64_t>(c.GetX(0));
        int64_t t0 = c.IsArm32() ? static_cast<int64_t>(static_cast<int32_t>(c.GetW(1))) : static_cast<int64_t>(c.GetX(1));
        c.SetD(0, static_cast<double>(t1 - t0));
    });
    fn("gettimeofday", [](CpuContext& c) {
        uint64_t addr = c.GetX(0);
        if (addr) {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
            if (c.IsArm32()) {
                auto* tv = reinterpret_cast<int32_t*>(addr);
                tv[0] = static_cast<int32_t>(us / 1000000);
                tv[1] = static_cast<int32_t>(us % 1000000);
            } else {
                auto* tv = reinterpret_cast<int64_t*>(addr);
                tv[0] = us / 1000000;
                tv[1] = us % 1000000;
            }
        }
        c.SetW(0, 0);
    });
    fn("clock_gettime", [](CpuContext& c) {
        int clk = static_cast<int>(c.GetW(0));
        uint64_t addr = c.GetX(1);
        if (addr) {
            int64_t sec = 0, nsec = 0;
            if (clk == 0) {
                FILETIME ft{};
                GetSystemTimeAsFileTime(&ft);
                const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
                constexpr uint64_t kEpoch = 116444736000000000ULL;
                const uint64_t rel = ticks > kEpoch ? (ticks - kEpoch) : 0ULL;
                sec = static_cast<int64_t>(rel / 10000000ULL);
                nsec = static_cast<int64_t>((rel % 10000000ULL) * 100ULL);
            } else {
                static const int64_t kQpf = []() {
                    LARGE_INTEGER f{};
                    QueryPerformanceFrequency(&f);
                    return f.QuadPart > 0 ? f.QuadPart : 10000000LL;
                }();
                LARGE_INTEGER cnt{};
                QueryPerformanceCounter(&cnt);
                if (kQpf == 10000000LL) {
                    sec = cnt.QuadPart / 10000000LL;
                    nsec = (cnt.QuadPart % 10000000LL) * 100LL;
                } else {
                    sec = cnt.QuadPart / kQpf;
                    nsec = ((cnt.QuadPart % kQpf) * 1000000000LL) / kQpf;
                }
            }
            if (c.IsArm32()) {
                auto* ts = reinterpret_cast<int32_t*>(addr);
                ts[0] = static_cast<int32_t>(sec);
                ts[1] = static_cast<int32_t>(nsec);
            } else {
                auto* ts = reinterpret_cast<int64_t*>(addr);
                ts[0] = sec;
                ts[1] = nsec;
            }
        }
        c.SetW(0, 0);
    });
    fn("ftime", [](CpuContext& c) {
        uint64_t addr = c.GetX(0);
        if (addr) {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
            if (c.IsArm32()) {
                struct Timeb32 { int32_t time; uint16_t millitm; int16_t timezone; int16_t dstflag; };
                auto* tb = reinterpret_cast<Timeb32*>(addr);
                tb->time = static_cast<int32_t>(ms / 1000);
                tb->millitm = static_cast<uint16_t>(ms % 1000);
                tb->timezone = 0;
                tb->dstflag = 0;
            } else {
                struct Timeb64 { int64_t time; uint16_t millitm; int16_t timezone; int16_t dstflag; };
                auto* tb = reinterpret_cast<Timeb64*>(addr);
                tb->time = ms / 1000;
                tb->millitm = static_cast<uint16_t>(ms % 1000);
                tb->timezone = 0;
                tb->dstflag = 0;
            }
        }
        c.SetW(0, 0);
    });
    fn("ctime", [this](CpuContext& c) {
        auto* dp = reinterpret_cast<BionicDataPage*>(data_page_);
        std::time_t t = c.IsArm32()
            ? static_cast<std::time_t>(*reinterpret_cast<const int32_t*>(c.GetX(0)))
            : static_cast<std::time_t>(*reinterpret_cast<const int64_t*>(c.GetX(0)));
        if (ctime_s(dp->ctime_buf, sizeof(dp->ctime_buf), &t) != 0) {
            std::strncpy(dp->ctime_buf, "Thu Jan  1 00:00:00 1970\n", sizeof(dp->ctime_buf) - 1);
        }
        c.SetX(0, reinterpret_cast<uint64_t>(dp->ctime_buf));
    });
    fn("localtime", [this](CpuContext& c) {
        std::time_t t = c.IsArm32()
            ? static_cast<std::time_t>(*reinterpret_cast<const int32_t*>(c.GetX(0)))
            : static_cast<std::time_t>(*reinterpret_cast<const int64_t*>(c.GetX(0)));
        std::tm tm_v{}; localtime_s(&tm_v, &t);
        if (c.IsArm32()) {
            auto* dst = reinterpret_cast<LinuxTm32*>(cpu_.CurrentThreadTpidr() + CpuRuntime::kArm32TmOffset);
            FillLinuxTm32(cpu_, tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        } else {
            FillLinuxTm(tm_v, tls_tm);
            c.SetX(0, reinterpret_cast<uint64_t>(&tls_tm));
        }
    });
    fn("localtime_r", [this](CpuContext& c) {
        std::time_t t = c.IsArm32()
            ? static_cast<std::time_t>(*reinterpret_cast<const int32_t*>(c.GetX(0)))
            : static_cast<std::time_t>(*reinterpret_cast<const int64_t*>(c.GetX(0)));
        std::tm tm_v{}; localtime_s(&tm_v, &t);
        if (c.IsArm32()) {
            auto* dst = reinterpret_cast<LinuxTm32*>(c.GetX(1));
            FillLinuxTm32(cpu_, tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        } else {
            auto* dst = reinterpret_cast<LinuxTm*>(c.GetX(1));
            FillLinuxTm(tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        }
    });
    fn("gmtime", [this](CpuContext& c) {
        std::time_t t = c.IsArm32()
            ? static_cast<std::time_t>(*reinterpret_cast<const int32_t*>(c.GetX(0)))
            : static_cast<std::time_t>(*reinterpret_cast<const int64_t*>(c.GetX(0)));
        std::tm tm_v{}; gmtime_s(&tm_v, &t);
        if (c.IsArm32()) {
            auto* dst = reinterpret_cast<LinuxTm32*>(cpu_.CurrentThreadTpidr() + CpuRuntime::kArm32TmOffset);
            FillLinuxTm32(cpu_, tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        } else {
            FillLinuxTm(tm_v, tls_tm);
            c.SetX(0, reinterpret_cast<uint64_t>(&tls_tm));
        }
    });
    fn("gmtime_r", [this](CpuContext& c) {
        std::time_t t = c.IsArm32()
            ? static_cast<std::time_t>(*reinterpret_cast<const int32_t*>(c.GetX(0)))
            : static_cast<std::time_t>(*reinterpret_cast<const int64_t*>(c.GetX(0)));
        std::tm tm_v{}; gmtime_s(&tm_v, &t);
        if (c.IsArm32()) {
            auto* dst = reinterpret_cast<LinuxTm32*>(c.GetX(1));
            FillLinuxTm32(cpu_, tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        } else {
            auto* dst = reinterpret_cast<LinuxTm*>(c.GetX(1));
            FillLinuxTm(tm_v, *dst);
            c.SetX(0, reinterpret_cast<uint64_t>(dst));
        }
    });
    fn("mktime", [](CpuContext& c) {
        auto* ltm = reinterpret_cast<const int32_t*>(c.GetX(0));
        std::tm tm_v{};
        tm_v.tm_sec = ltm[0]; tm_v.tm_min = ltm[1]; tm_v.tm_hour = ltm[2];
        tm_v.tm_mday = ltm[3]; tm_v.tm_mon = ltm[4]; tm_v.tm_year = ltm[5];
        tm_v.tm_isdst = ltm[8];
        std::time_t res = std::mktime(&tm_v);
        if (c.IsArm32()) c.SetW(0, static_cast<uint32_t>(res));
        else c.SetX(0, static_cast<uint64_t>(res));
    });
    auto do_strftime = [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t maxsz = static_cast<size_t>(c.GetX(1));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(2));
        auto* ltm = reinterpret_cast<const int32_t*>(c.GetX(3));
        std::tm tm_v{};
        tm_v.tm_sec = ltm[0]; tm_v.tm_min = ltm[1]; tm_v.tm_hour = ltm[2];
        tm_v.tm_mday = ltm[3]; tm_v.tm_mon = ltm[4]; tm_v.tm_year = ltm[5];
        tm_v.tm_wday = ltm[6]; tm_v.tm_yday = ltm[7]; tm_v.tm_isdst = ltm[8];
        c.SetX(0, std::strftime(buf, maxsz, fmt, &tm_v));
    };
    fn("strftime", do_strftime);
    fn("strftime_l", do_strftime);
    fn("sleep", [](CpuContext& c) { Sleep(c.GetW(0) * 1000); c.SetW(0, 0); });
    fn("usleep", [this](CpuContext& c) {
        uint32_t us = c.GetW(0);
        uint64_t lr = c.GetLR();
        if (menu_usleep_lo_ != 0 && lr >= menu_usleep_lo_ && lr < menu_usleep_hi_) {
            menu_usleep_hits_.fetch_add(1, std::memory_order_relaxed);
            if (skip_menu_usleep_) {
                c.SetW(0, 0);
                return;
            }
        }
        if (us >= 1000) Sleep(us / 1000);
        else if (us > 0) std::this_thread::yield();
        c.SetW(0, 0);
    });
    fn("nanosleep", [](CpuContext& c) {
        uint64_t addr = c.GetX(0);
        if (addr) {
            int64_t sec = 0, nsec = 0;
            if (c.IsArm32()) {
                auto* ts = reinterpret_cast<const int32_t*>(addr);
                sec = ts[0]; nsec = ts[1];
            } else {
                auto* ts = reinterpret_cast<const int64_t*>(addr);
                sec = ts[0]; nsec = ts[1];
            }
            int64_t ms = sec * 1000 + nsec / 1000000;
            if (ms > 0) Sleep(static_cast<DWORD>(ms));
            else std::this_thread::yield();
        }
        c.SetW(0, 0);
    });
    fn("sched_yield", [](CpuContext& c) { std::this_thread::yield(); c.SetW(0, 0); });

    // ---- qsort ----
    fn("qsort", [this](CpuContext& c) {
        auto* base = reinterpret_cast<uint8_t*>(c.GetX(0));
        size_t nmemb = static_cast<size_t>(c.GetX(1));
        size_t size = static_cast<size_t>(c.GetX(2));
        uint64_t cmp = c.GetX(3);
        if (nmemb > 1 && size > 0 && base && cmp) {
            auto* tmp = static_cast<uint8_t*>(cpu_.AllocGuestMem(size, 16));
            if (tmp) {
                GuestQuickSort(cpu_, base, nmemb, size, cmp, tmp);
                cpu_.FreeGuestMem(tmp);
            }
        }
    });

    // ---- setjmp / longjmp ----
    fn("setjmp", [](CpuContext& c) {
        if (c.IsArm32()) {
            auto* buf = reinterpret_cast<uint32_t*>(c.GetX(0));
            auto& r = c.jit32->Regs();
            for (int i = 0; i < 8; ++i) buf[i] = r[4 + i]; // r4..r11
            buf[8] = r[13]; // sp
            buf[9] = r[14]; // lr
            auto& ext = c.jit32->ExtRegs();
            for (int i = 0; i < 16; ++i) buf[10 + i] = ext[16 + i]; // d8..d15 (s16..s31)
            c.SetW(0, 0);
            return;
        }
        auto* buf = reinterpret_cast<uint64_t*>(c.GetX(0));
        for (int i = 0; i < 12; ++i) buf[i] = c.GetX(19 + i); // x19..x30
        buf[12] = c.GetSP();
        for (int i = 0; i < 8; ++i) buf[13 + i] = c.jit->GetVector(8 + i)[0]; // d8..d15
        c.SetX(0, 0);
    });
    fn("longjmp", [](CpuContext& c) {
        int val = static_cast<int>(c.GetW(1));
        if (c.IsArm32()) {
            auto* buf = reinterpret_cast<const uint32_t*>(c.GetX(0));
            auto& r = c.jit32->Regs();
            for (int i = 0; i < 8; ++i) r[4 + i] = buf[i];
            r[13] = buf[8];
            r[14] = buf[9];
            auto& ext = c.jit32->ExtRegs();
            for (int i = 0; i < 16; ++i) ext[16 + i] = buf[10 + i];
            c.SetW(0, static_cast<uint32_t>(val ? val : 1));
            return;
        }
        auto* buf = reinterpret_cast<const uint64_t*>(c.GetX(0));
        for (int i = 0; i < 12; ++i) c.SetX(19 + i, buf[i]); // restores x30 (LR) too!
        c.SetSP(buf[12]);
        for (int i = 0; i < 8; ++i) {
            Dynarmic::A64::Vector v{buf[13 + i], 0};
            c.jit->SetVector(8 + i, v);
        }
        c.SetX(0, static_cast<uint64_t>(val ? val : 1));
    });

    // ---- pthreads / semaphores / emutls ----
    fn("pthread_attr_init", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_attr_destroy", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_attr_setdetachstate", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_attr_setstacksize", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_mutexattr_init", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_mutexattr_destroy", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_mutexattr_settype", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_mutex_init", [](CpuContext& c) { (void)GetMutex(c.GetX(0)); c.SetW(0, 0); });
    fn("pthread_mutex_destroy", [](CpuContext& c) {
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        g_mutexes.erase(c.GetX(0));
        c.SetW(0, 0);
    });
    fn("pthread_mutex_lock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); m->mtx.lock(); c.SetW(0, 0); });
    fn("pthread_mutex_trylock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); c.SetW(0, m->mtx.try_lock() ? 0u : 16u); });
    fn("pthread_mutex_unlock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); m->mtx.unlock(); c.SetW(0, 0); });

    fn("pthread_cond_init", [](CpuContext& c) { (void)GetCond(c.GetX(0)); c.SetW(0, 0); });
    fn("pthread_cond_destroy", [](CpuContext& c) {
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        g_conds.erase(c.GetX(0));
        c.SetW(0, 0);
    });
    fn("pthread_cond_signal", [](CpuContext& c) { auto cv = GetCond(c.GetX(0)); cv->cv.notify_one(); c.SetW(0, 0); });
    fn("pthread_cond_broadcast", [](CpuContext& c) { auto cv = GetCond(c.GetX(0)); cv->cv.notify_all(); c.SetW(0, 0); });
    fn("pthread_cond_wait", [](CpuContext& c) {
        auto cond = GetCond(c.GetX(0));
        auto mtx = GetMutex(c.GetX(1));
        cond->cv.wait(mtx->mtx);
        c.SetW(0, 0);
    });
    fn("pthread_cond_timedwait", [](CpuContext& c) {
        auto cond = GetCond(c.GetX(0));
        auto mtx = GetMutex(c.GetX(1));
        uint64_t ts_addr = c.GetX(2);
        if (!ts_addr) { c.SetW(0, 22u); return; }
        int64_t sec = 0, nsec = 0;
        if (c.IsArm32()) {
            auto* ts = reinterpret_cast<const int32_t*>(ts_addr);
            sec = ts[0]; nsec = ts[1];
        } else {
            auto* ts = reinterpret_cast<const int64_t*>(ts_addr);
            sec = ts[0]; nsec = ts[1];
        }
        sec = std::clamp<int64_t>(sec, 0, 4000000000LL);
        nsec = std::clamp<int64_t>(nsec, 0, 999999999LL);
        auto dur = std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec));
        auto tp = std::chrono::system_clock::time_point(dur);
        auto st = cond->cv.wait_until(mtx->mtx, tp);
        c.SetW(0, (st == std::cv_status::timeout) ? 110u : 0u); // ETIMEDOUT = 110
    });

    fn("pthread_rwlock_init", [](CpuContext& c) { (void)GetMutex(c.GetX(0)); c.SetW(0, 0); });
    fn("pthread_rwlock_destroy", [](CpuContext& c) {
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        g_mutexes.erase(c.GetX(0));
        c.SetW(0, 0);
    });
    // Use recursive mutex for rwlock so unlock never mismatches shared vs exclusive.
    fn("pthread_rwlock_rdlock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); m->mtx.lock(); c.SetW(0, 0); });
    fn("pthread_rwlock_wrlock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); m->mtx.lock(); c.SetW(0, 0); });
    fn("pthread_rwlock_unlock", [](CpuContext& c) { auto m = GetMutex(c.GetX(0)); m->mtx.unlock(); c.SetW(0, 0); });

    fn("pthread_once", [this](CpuContext& c) {
        auto* ctrl = reinterpret_cast<volatile long*>(c.GetX(0));
        uint64_t init_fn = c.GetX(1);
        long prev = _InterlockedCompareExchange(ctrl, 1, 0);
        if (prev == 0) {
            cpu_.CallGuest(init_fn);
            _InterlockedExchange(ctrl, 2);
        } else {
            while (_InterlockedCompareExchange(ctrl, 2, 2) != 2) {
                std::this_thread::yield();
            }
        }
        c.SetW(0, 0);
    });

    fn("pthread_key_create", [](CpuContext& c) {
        auto* key_out = reinterpret_cast<uint32_t*>(c.GetX(0));
        *key_out = g_next_key.fetch_add(1);
        c.SetW(0, 0);
    });
    fn("pthread_key_delete", [](CpuContext& c) { c.SetW(0, 0); });
    fn("pthread_getspecific", [](CpuContext& c) {
        uint32_t k = c.GetW(0);
        auto it = tls_pthread_keys.find(k);
        c.SetX(0, it != tls_pthread_keys.end() ? it->second : 0);
    });
    fn("pthread_setspecific", [](CpuContext& c) {
        tls_pthread_keys[c.GetW(0)] = c.GetX(1);
        c.SetW(0, 0);
    });
    fn("pthread_self", [](CpuContext& c) { c.SetX(0, tls_my_pthread_id); });
    fn("pthread_equal", [](CpuContext& c) { c.SetW(0, c.GetX(0) == c.GetX(1) ? 1u : 0u); });
    fn("pthread_create", [this](CpuContext& c) {
        uint64_t tid_out_addr = c.GetX(0);
        uint64_t start_fn = c.GetX(2);
        uint64_t arg = c.GetX(3);
        uint64_t tid = g_next_tid.fetch_add(1);
        if (tid_out_addr) c.WritePtr(tid_out_addr, tid);
        auto ht = std::make_shared<HostThread>();
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            g_threads[tid] = ht;
            ht->th = std::thread([this, ht, tid, start_fn, arg]() {
                tls_my_pthread_id = tid;
                cpu_.EnsureThreadInit();
                ht->retval = cpu_.CallGuest(start_fn, {arg});
                ht->done.store(true);
            });
        }
        c.SetW(0, 0);
    });
    fn("pthread_join", [](CpuContext& c) {
        uint64_t tid = c.GetX(0);
        uint64_t ret_out_addr = c.GetX(1);
        std::shared_ptr<HostThread> ht;
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            auto it = g_threads.find(tid);
            if (it != g_threads.end()) {
                ht = std::move(it->second);
                g_threads.erase(it);
            }
        }
        if (ht && ht->th.joinable()) ht->th.join();
        if (ht && ret_out_addr) c.WritePtr(ret_out_addr, ht->retval);
        c.SetW(0, 0);
    });
    fn("pthread_detach", [](CpuContext& c) {
        uint64_t tid = c.GetX(0);
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        auto it = g_threads.find(tid);
        if (it != g_threads.end()) {
            if (it->second && it->second->th.joinable()) {
                it->second->detached = true;
                it->second->th.detach();
            }
            g_threads.erase(it);
        }
        c.SetW(0, 0);
    });
    fn("pthread_exit", [](CpuContext& c) {
        c.HaltExecution();
    });

    fn("sem_init", [](CpuContext& c) {
        auto s = GetSem(c.GetX(0));
        std::lock_guard<std::mutex> lk(s->mtx);
        s->count = c.GetW(2);
        c.SetW(0, 0);
    });
    fn("sem_destroy", [](CpuContext& c) {
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        g_sems.erase(c.GetX(0));
        c.SetW(0, 0);
    });
    fn("sem_wait", [](CpuContext& c) {
        auto s = GetSem(c.GetX(0));
        std::unique_lock<std::mutex> lk(s->mtx);
        s->cv.wait(lk, [&]() { return s->count > 0; });
        --s->count;
        c.SetW(0, 0);
    });
    fn("sem_post", [](CpuContext& c) {
        auto s = GetSem(c.GetX(0));
        { std::lock_guard<std::mutex> lk(s->mtx); ++s->count; }
        s->cv.notify_one();
        c.SetW(0, 0);
    });
    fn("sem_open", [](CpuContext& c) { c.SetX(0, static_cast<uint64_t>(-1)); SetBionicErrno(38); });
    fn("sem_close", [](CpuContext& c) { c.SetW(0, 0); });
    fn("sem_unlink", [](CpuContext& c) { c.SetW(0, 0); });

    fn("__emutls_get_address", [this](CpuContext& c) {
        if (c.IsArm32()) {
            struct EmutlsCtrl32 { uint32_t size, align, index, templ; };
            auto* ctrl = reinterpret_cast<EmutlsCtrl32*>(c.GetX(0));
            uint64_t key = reinterpret_cast<uint64_t>(ctrl);
            if (tls_emutls32_map.cpu != &cpu_) {
                tls_emutls32_map.Clear();
                tls_emutls32_map.cpu = &cpu_;
                tls_emutls32_map.alive = cpu_.AliveToken();
            }
            auto it = tls_emutls32_map.slots.find(key);
            if (it == tls_emutls32_map.slots.end()) {
                size_t sz = (ctrl && ctrl->size) ? ctrl->size : 8u;
                size_t al = (ctrl && ctrl->align) ? ctrl->align : 8u;
                void* p = cpu_.AllocGuestMem(sz, al);
                if (p) {
                    if (ctrl && ctrl->templ) std::memcpy(p, reinterpret_cast<const void*>(static_cast<uintptr_t>(ctrl->templ)), sz);
                    else std::memset(p, 0, sz);
                }
                tls_emutls32_map.slots[key] = p;
                c.SetX(0, reinterpret_cast<uint64_t>(p));
            } else {
                c.SetX(0, reinterpret_cast<uint64_t>(it->second));
            }
            return;
        }
        struct EmutlsCtrl { uint64_t size, align, index; void* templ; };
        auto* ctrl = reinterpret_cast<EmutlsCtrl*>(c.GetX(0));
        uint64_t key = reinterpret_cast<uint64_t>(ctrl);
        auto& slot = tls_emutls_slots[key];
        if (slot.empty()) {
            size_t sz = ctrl && ctrl->size ? static_cast<size_t>(ctrl->size) : 8;
            slot.assign(sz, 0);
            if (ctrl && ctrl->templ) {
                std::memcpy(slot.data(), ctrl->templ, sz);
            }
        }
        c.SetX(0, reinterpret_cast<uint64_t>(slot.data()));
    });

    // ---- dlfcn & dl_iterate_phdr ----
    fn("dlopen", [](CpuContext& c) {
        const char* name = reinterpret_cast<const char*>(c.GetX(0));
        std::string s = name ? name : "";
        if (s.empty() || s.find("libc") != std::string::npos ||
            s.find("libRealRacing3") != std::string::npos ||
            s.find("libGLES") != std::string::npos ||
            s.find("libEGL") != std::string::npos ||
            s.find("libOpenSLES") != std::string::npos) {
            auto h = std::make_unique<DlHandle>();
            h->name = s;
            h->is_self = s.empty();
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(g_dl_mtx);
                id = g_next_dl_handle++;
                g_dl_handles[id] = std::move(h);
            }
            c.SetX(0, id);
            return;
        }
        tls_dlerror = "dlopen: library not found: " + s;
        c.SetX(0, 0);
    });
    fn("dlsym", [this](CpuContext& c) {
        uint64_t hval = c.GetX(0);
        const char* sym = reinterpret_cast<const char*>(c.GetX(1));
        if (!sym) { c.SetX(0, 0); return; }
        std::string lib_name;
        bool is_special = (hval == 0 || hval == UINT64_MAX || (c.IsArm32() && hval == 0xFFFFFFFFu));
        if (!is_special) {
            std::lock_guard<std::mutex> lk(g_dl_mtx);
            auto it = g_dl_handles.find(hval);
            if (it != g_dl_handles.end()) lib_name = it->second->name;
        }
        if (custom_dl_) {
            uint64_t custom = custom_dl_(lib_name, sym);
            if (custom != 0) { c.SetX(0, custom); return; }
        }
        uint64_t addr = loader_.FindHostSymbol(sym);
        if (!addr) addr = loader_.FindExport(sym);
        if (!addr) tls_dlerror = std::string("dlsym: symbol not found: ") + sym;
        c.SetX(0, addr);
    });
    fn("dlclose", [](CpuContext& c) { c.SetW(0, 0); });
    fn("dlerror", [this](CpuContext& c) {
        if (tls_dlerror.empty()) { c.SetX(0, 0); return; }
        std::string err = std::move(tls_dlerror);
        tls_dlerror.clear();
        c.SetX(0, cpu_.InternGuestString(err.c_str()));
    });
    fn("dl_iterate_phdr", [this](CpuContext& c) {
        uint64_t cb = c.GetX(0);
        uint64_t data = c.GetX(1);
        int rc = 0;
        if (c.IsArm32()) {
            auto* info = static_cast<LinuxDlPhdrInfo32*>(cpu_.AllocGuestMem(sizeof(LinuxDlPhdrInfo32), 8));
            if (info) {
                for (const auto& m : loader_.Modules()) {
                    info->dlpi_addr = static_cast<uint32_t>(m.load_bias);
                    info->dlpi_name = static_cast<uint32_t>(cpu_.InternGuestString(m.name.c_str()));
                    info->dlpi_phdr = static_cast<uint32_t>(m.phdr_guest_addr);
                    info->dlpi_phnum = m.phnum;
                    info->_pad = 0;
                    rc = static_cast<int>(cpu_.CallGuest(cb, {reinterpret_cast<uint64_t>(info), sizeof(LinuxDlPhdrInfo32), data}));
                    if (rc != 0) break;
                }
                cpu_.FreeGuestMem(info);
            }
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        for (const auto& m : loader_.Modules()) {
            LinuxDlPhdrInfo info{};
            info.dlpi_addr = m.load_bias;
            info.dlpi_name = reinterpret_cast<uint64_t>(m.name.c_str());
            info.dlpi_phdr = m.phdr_guest_addr;
            info.dlpi_phnum = m.phnum;
            rc = static_cast<int>(cpu_.CallGuest(cb, {reinterpret_cast<uint64_t>(&info), sizeof(info), data}));
            if (rc != 0) break;
        }
        c.SetW(0, static_cast<uint32_t>(rc));
    });

    // ---- Sockets / network (strictly offline by default; real Winsock2 bridge when online_mode_ is true) ----
    auto net_fail = [](CpuContext& c) { SetBionicErrno(101); c.SetX(0, static_cast<uint64_t>(-1LL)); }; // ENETUNREACH
    fn("socket", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        int domain = LinuxAfToWin(static_cast<int>(c.GetW(0)));
        int raw_type = static_cast<int>(c.GetW(1));
        int proto = static_cast<int>(c.GetW(2));
        bool nonblock = (raw_type & 0x800) != 0; // Linux SOCK_NONBLOCK
        int type = raw_type & 0xF;
        SOCKET s = ::socket(domain, type, proto);
        if (s == INVALID_SOCKET) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        if (nonblock) {
            u_long mode = 1;
            ioctlsocket(s, FIONBIO, &mode);
        }
        int vfd = AllocVirtSocketFd(s, nonblock);
        if (vfd < 0) {
            closesocket(s);
            SetBionicErrno(24); // EMFILE
            c.SetW(0, static_cast<uint32_t>(-1));
            return;
        }
        c.SetW(0, static_cast<uint32_t>(vfd));
    });
    fn("connect", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        sockaddr_storage ss{};
        int slen = 0;
        if (!CopyLinuxSockaddrToWin(reinterpret_cast<const void*>(c.GetX(1)), static_cast<int>(c.GetW(2)), ss, slen)) {
            SetBionicErrno(22); c.SetW(0, static_cast<uint32_t>(-1)); return;
        }
        int r = ::connect(s, reinterpret_cast<const sockaddr*>(&ss), slen);
        if (r == SOCKET_ERROR) {
            int werr = WSAGetLastError();
            SetBionicErrno((werr == WSAEWOULDBLOCK) ? 115 : WsaToLinuxErrno(werr)); // EINPROGRESS for non-blocking connect
            c.SetW(0, static_cast<uint32_t>(-1));
            return;
        }
        c.SetW(0, 0);
    });
    fn("bind", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        sockaddr_storage ss{};
        int slen = 0;
        if (!CopyLinuxSockaddrToWin(reinterpret_cast<const void*>(c.GetX(1)), static_cast<int>(c.GetW(2)), ss, slen)) {
            SetBionicErrno(22); c.SetW(0, static_cast<uint32_t>(-1)); return;
        }
        int r = ::bind(s, reinterpret_cast<const sockaddr*>(&ss), slen);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        c.SetW(0, 0);
    });
    fn("listen", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int r = ::listen(s, static_cast<int>(c.GetW(1)));
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        c.SetW(0, 0);
    });
    fn("accept", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        sockaddr_storage ss{};
        int slen = sizeof(ss);
        SOCKET ns = ::accept(s, reinterpret_cast<sockaddr*>(&ss), &slen);
        if (ns == INVALID_SOCKET) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int vfd = AllocVirtSocketFd(ns, false);
        if (vfd < 0) {
            closesocket(ns);
            SetBionicErrno(24); // EMFILE
            c.SetW(0, static_cast<uint32_t>(-1));
            return;
        }
        CopyWinSockaddrToLinux(ss, slen, reinterpret_cast<void*>(c.GetX(1)), reinterpret_cast<uint32_t*>(c.GetX(2)));
        c.SetW(0, static_cast<uint32_t>(vfd));
    });
    fn("send", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        int r = ::send(s, reinterpret_cast<const char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), 0);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("sendto", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        const void* dst = reinterpret_cast<const void*>(c.GetX(4));
        int r = SOCKET_ERROR;
        if (dst) {
            sockaddr_storage ss{};
            int slen = 0;
            if (!CopyLinuxSockaddrToWin(dst, static_cast<int>(c.GetW(5)), ss, slen)) {
                SetBionicErrno(22); c.SetX(0, static_cast<uint64_t>(-1LL)); return;
            }
            r = ::sendto(s, reinterpret_cast<const char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), 0,
                         reinterpret_cast<const sockaddr*>(&ss), slen);
        } else {
            r = ::send(s, reinterpret_cast<const char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), 0);
        }
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("sendmmsg", net_fail);
    fn("recv", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        int lflags = static_cast<int>(c.GetW(3));
        int wflags = (lflags & 2) ? MSG_PEEK : 0;
        int r = ::recv(s, reinterpret_cast<char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), wflags);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("recvfrom", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        int lflags = static_cast<int>(c.GetW(3));
        int wflags = (lflags & 2) ? MSG_PEEK : 0;
        sockaddr_storage ss{};
        int slen = sizeof(ss);
        void* src_addr = reinterpret_cast<void*>(c.GetX(4));
        uint32_t* src_len = reinterpret_cast<uint32_t*>(c.GetX(5));
        int r = src_addr
                    ? ::recvfrom(s, reinterpret_cast<char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), wflags,
                                 reinterpret_cast<sockaddr*>(&ss), &slen)
                    : ::recv(s, reinterpret_cast<char*>(c.GetX(1)), static_cast<int>(c.GetX(2)), wflags);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetX(0, static_cast<uint64_t>(-1LL)); return; }
        if (src_addr && src_len) CopyWinSockaddrToLinux(ss, slen, src_addr, src_len);
        c.SetX(0, static_cast<uint64_t>(static_cast<int64_t>(r)));
    });
    fn("recvmmsg", net_fail);
    fn("shutdown", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int r = ::shutdown(s, static_cast<int>(c.GetW(1)));
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        c.SetW(0, 0);
    });
    fn("getsockopt", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int level = static_cast<int>(c.GetW(1));
        int opt = static_cast<int>(c.GetW(2));
        void* val = reinterpret_cast<void*>(c.GetX(3));
        uint32_t* lenp = reinterpret_cast<uint32_t*>(c.GetX(4));
        if (level == 1 && opt == 4 && val && lenp && *lenp >= 4) { // SOL_SOCKET + SO_ERROR
            int werr = 0; int wlen = sizeof(werr);
            int r = ::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&werr), &wlen);
            if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
            *reinterpret_cast<int32_t*>(val) = WsaToLinuxErrno(werr);
            *lenp = 4;
            c.SetW(0, 0);
            return;
        }
        c.SetW(0, 0);
    });
    fn("setsockopt", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        int level = static_cast<int>(c.GetW(1));
        int opt = static_cast<int>(c.GetW(2));
        const void* val = reinterpret_cast<const void*>(c.GetX(3));
        int len = static_cast<int>(c.GetW(4));
        if (level == 1) { // Linux SOL_SOCKET
            if ((opt == 20 || opt == 21) && val && len >= (c.IsArm32() ? 8 : 16)) { // SO_RCVTIMEO / SO_SNDTIMEO
                int64_t sec = 0, usec = 0;
                if (c.IsArm32()) {
                    const auto* tv = reinterpret_cast<const LinuxTimeval32*>(val);
                    sec = tv->tv_sec; usec = tv->tv_usec;
                } else {
                    const auto* tv = reinterpret_cast<const LinuxTimeval*>(val);
                    sec = tv->tv_sec; usec = tv->tv_usec;
                }
                DWORD ms = static_cast<DWORD>(std::max<int64_t>(0, sec * 1000 + usec / 1000));
                ::setsockopt(s, SOL_SOCKET, opt == 20 ? SO_RCVTIMEO : SO_SNDTIMEO,
                             reinterpret_cast<const char*>(&ms), sizeof(ms));
            } else if (opt == 2 && val && len >= 4) { // SO_REUSEADDR
                ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(val), 4);
            } else if (opt == 9 && val && len >= 4) { // SO_KEEPALIVE
                ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(val), 4);
            } else if (opt == 7 && val && len >= 4) { // SO_SNDBUF
                ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(val), 4);
            } else if (opt == 8 && val && len >= 4) { // SO_RCVBUF
                ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(val), 4);
            }
        } else if (level == IPPROTO_TCP && opt == 1 && val && len >= 4) { // TCP_NODELAY
            ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(val), 4);
        }
        c.SetW(0, 0);
    });
    fn("getsockname", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        sockaddr_storage ss{}; int slen = sizeof(ss);
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&ss), &slen) == SOCKET_ERROR) {
            SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return;
        }
        CopyWinSockaddrToLinux(ss, slen, reinterpret_cast<void*>(c.GetX(1)), reinterpret_cast<uint32_t*>(c.GetX(2)));
        c.SetW(0, 0);
    });
    fn("getpeername", [this, net_fail](CpuContext& c) {
        if (!online_mode_) { net_fail(c); return; }
        SOCKET s = INVALID_SOCKET;
        if (!LookupVirtSocket(static_cast<int>(c.GetW(0)), s)) { SetBionicErrno(9); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        sockaddr_storage ss{}; int slen = sizeof(ss);
        if (::getpeername(s, reinterpret_cast<sockaddr*>(&ss), &slen) == SOCKET_ERROR) {
            SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return;
        }
        CopyWinSockaddrToLinux(ss, slen, reinterpret_cast<void*>(c.GetX(1)), reinterpret_cast<uint32_t*>(c.GetX(2)));
        c.SetW(0, 0);
    });
    fn("poll", [this](CpuContext& c) {
        auto* pfds = reinterpret_cast<LinuxPollFd*>(c.GetX(0));
        uint32_t nfds = c.GetW(1);
        int timeout_ms = static_cast<int>(c.GetW(2));
        if (!online_mode_ || !pfds || nfds == 0) {
            if (timeout_ms < 0) Sleep(50);
            else if (timeout_ms > 0) Sleep(static_cast<DWORD>(std::min(timeout_ms, 50)));
            c.SetW(0, 0);
            return;
        }
        std::vector<WSAPOLLFD> wfds(nfds);
        bool has_sock = false;
        for (uint32_t i = 0; i < nfds; ++i) {
            pfds[i].revents = 0;
            SOCKET s = INVALID_SOCKET;
            if (LookupVirtSocket(pfds[i].fd, s)) {
                wfds[i].fd = s;
                SHORT ev = 0;
                if (pfds[i].events & 0x001) ev |= POLLRDNORM;
                if (pfds[i].events & 0x004) ev |= POLLWRNORM;
                wfds[i].events = ev;
                wfds[i].revents = 0;
                has_sock = true;
            } else {
                wfds[i].fd = INVALID_SOCKET;
                wfds[i].events = 0;
                wfds[i].revents = 0;
            }
        }
        if (!has_sock) {
            if (timeout_ms > 0) Sleep(static_cast<DWORD>(std::min(timeout_ms, 50)));
            c.SetW(0, 0);
            return;
        }
        int r = WSAPoll(wfds.data(), nfds, timeout_ms);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        for (uint32_t i = 0; i < nfds; ++i) {
            int16_t rev = 0;
            if (wfds[i].revents & (POLLRDNORM | POLLRDBAND)) rev |= 0x001; // POLLIN
            if (wfds[i].revents & POLLWRNORM) rev |= 0x004;                // POLLOUT
            if (wfds[i].revents & POLLERR) rev |= 0x008;                   // POLLERR
            if (wfds[i].revents & POLLHUP) rev |= 0x010;                   // POLLHUP
            if (wfds[i].revents & POLLNVAL) rev |= 0x020;                  // POLLNVAL
            pfds[i].revents = rev;
        }
        c.SetW(0, static_cast<uint32_t>(r));
    });
    fn("select", [this](CpuContext& c) {
        int nfds = static_cast<int>(c.GetW(0));
        auto* rfds = reinterpret_cast<uint64_t*>(c.GetX(1));
        auto* wfds = reinterpret_cast<uint64_t*>(c.GetX(2));
        auto* efds = reinterpret_cast<uint64_t*>(c.GetX(3));
        uint64_t tv_addr = c.GetX(4);
        bool has_tv = (tv_addr != 0);
        int64_t tv_sec = 0, tv_usec = 0;
        if (has_tv) {
            if (c.IsArm32()) {
                const auto* ltv32 = reinterpret_cast<const LinuxTimeval32*>(tv_addr);
                tv_sec = ltv32->tv_sec; tv_usec = ltv32->tv_usec;
            } else {
                const auto* ltv64 = reinterpret_cast<const LinuxTimeval*>(tv_addr);
                tv_sec = ltv64->tv_sec; tv_usec = ltv64->tv_usec;
            }
        }
        auto clear_sets = [&]() {
            if (rfds) std::memset(rfds, 0, 128);
            if (wfds) std::memset(wfds, 0, 128);
            if (efds) std::memset(efds, 0, 128);
        };
        if (!online_mode_) {
            if (!has_tv) Sleep(50);
            else {
                int64_t ms = tv_sec * 1000 + tv_usec / 1000;
                if (ms > 0) Sleep(static_cast<DWORD>(std::min<int64_t>(ms, 50)));
            }
            clear_sets();
            c.SetW(0, 0);
            return;
        }
        fd_set wr{}, ww{}, we{};
        FD_ZERO(&wr); FD_ZERO(&ww); FD_ZERO(&we);
        std::vector<std::pair<int, SOCKET>> tracked;
        int limit = std::min(nfds, 1024);
        auto check_set = [&](uint64_t* bits, fd_set& dst) {
            if (!bits) return;
            for (int fd = 0; fd < limit; ++fd) {
                if (bits[fd / 64] & (1ULL << (fd % 64))) {
                    SOCKET s = INVALID_SOCKET;
                    if (LookupVirtSocket(fd, s)) {
                        FD_SET(s, &dst);
                        tracked.emplace_back(fd, s);
                    }
                }
            }
        };
        check_set(rfds, wr);
        check_set(wfds, ww);
        check_set(efds, we);
        if (tracked.empty()) {
            if (!has_tv) {
                Sleep(50);
            } else {
                int64_t ms = tv_sec * 1000 + tv_usec / 1000;
                if (ms > 0) Sleep(static_cast<DWORD>(std::min<int64_t>(ms, 50)));
            }
            clear_sets();
            c.SetW(0, 0);
            return;
        }
        timeval wtv{};
        timeval* ptv = nullptr;
        if (has_tv) {
            wtv.tv_sec = static_cast<long>(tv_sec);
            wtv.tv_usec = static_cast<long>(tv_usec);
            ptv = &wtv;
        }
        int r = ::select(0, rfds ? &wr : nullptr, wfds ? &ww : nullptr, efds ? &we : nullptr, ptv);
        if (r == SOCKET_ERROR) { SyncWsaErrno(); c.SetW(0, static_cast<uint32_t>(-1)); return; }
        auto write_back = [&](uint64_t* bits, fd_set& src) {
            if (!bits) return;
            std::memset(bits, 0, 128);
            for (auto [fd, s] : tracked) {
                if (FD_ISSET(s, &src)) bits[fd / 64] |= (1ULL << (fd % 64));
            }
        };
        write_back(rfds, wr);
        write_back(wfds, ww);
        write_back(efds, we);
        c.SetW(0, static_cast<uint32_t>(r));
    });
    fn("__FD_SET_chk", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        auto* bits = reinterpret_cast<uint64_t*>(c.GetX(1));
        if (bits && fd >= 0 && fd < 1024) bits[fd / 64] |= (1ULL << (fd % 64));
    });
    fn("__FD_ISSET_chk", [](CpuContext& c) {
        int fd = static_cast<int>(c.GetW(0));
        auto* bits = reinterpret_cast<const uint64_t*>(c.GetX(1));
        int set = (bits && fd >= 0 && fd < 1024 && (bits[fd / 64] & (1ULL << (fd % 64)))) ? 1 : 0;
        c.SetW(0, static_cast<uint32_t>(set));
    });
    fn("__cmsg_nxthdr", [](CpuContext& c) { c.SetX(0, 0); });
    fn("getaddrinfo", [this](CpuContext& c) {
        if (!online_mode_) { c.SetW(0, static_cast<uint32_t>(-2)); return; }
        const char* node = reinterpret_cast<const char*>(c.GetX(0));
        const char* service = reinterpret_cast<const char*>(c.GetX(1));
        uint64_t hints_addr = c.GetX(2);
        uint64_t res_out_addr = c.GetX(3);
        if (!res_out_addr) { c.SetW(0, static_cast<uint32_t>(-1)); return; }
        c.WritePtr(res_out_addr, 0);
        addrinfo whints{};
        if (hints_addr) {
            // First 4 int32 fields are identical on ARM32 and ARM64.
            const auto* h = reinterpret_cast<const int32_t*>(hints_addr);
            whints.ai_flags = h[0];
            whints.ai_family = LinuxAfToWin(h[1]);
            whints.ai_socktype = h[2];
            whints.ai_protocol = h[3];
        }
        addrinfo* wres = nullptr;
        int rc = ::getaddrinfo(node, service, hints_addr ? &whints : nullptr, &wres);
        if (rc != 0 || !wres) { c.SetW(0, static_cast<uint32_t>(-2)); return; }
        if (c.IsArm32()) {
            LinuxAddrinfo32* head = nullptr;
            LinuxAddrinfo32* tail = nullptr;
            for (addrinfo* cur = wres; cur; cur = cur->ai_next) {
                auto* la = static_cast<LinuxAddrinfo32*>(cpu_.AllocGuestMem(sizeof(LinuxAddrinfo32), 8));
                if (!la) break;
                std::memset(la, 0, sizeof(LinuxAddrinfo32));
                la->ai_flags = cur->ai_flags;
                la->ai_family = WinAfToLinux(cur->ai_family);
                la->ai_socktype = cur->ai_socktype;
                la->ai_protocol = cur->ai_protocol;
                la->ai_addrlen = static_cast<uint32_t>(cur->ai_addrlen);
                if (cur->ai_addr && cur->ai_addrlen > 0) {
                    auto* sa_copy = static_cast<uint8_t*>(cpu_.AllocGuestMem(cur->ai_addrlen, 8));
                    if (sa_copy) {
                        std::memcpy(sa_copy, cur->ai_addr, cur->ai_addrlen);
                        uint16_t fam = static_cast<uint16_t>(WinAfToLinux(cur->ai_addr->sa_family));
                        std::memcpy(sa_copy, &fam, 2);
                        la->ai_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(sa_copy));
                    }
                }
                if (cur->ai_canonname) {
                    size_t clen = std::strlen(cur->ai_canonname) + 1;
                    char* cn = static_cast<char*>(cpu_.AllocGuestMem(clen, 8));
                    if (cn) {
                        std::memcpy(cn, cur->ai_canonname, clen);
                        la->ai_canonname = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cn));
                    }
                }
                if (!head) head = la;
                if (tail) tail->ai_next = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(la));
                tail = la;
            }
            ::freeaddrinfo(wres);
            c.WritePtr(res_out_addr, reinterpret_cast<uint64_t>(head));
            c.SetW(0, 0);
            return;
        }
        LinuxAddrinfo* head = nullptr;
        LinuxAddrinfo* tail = nullptr;
        for (addrinfo* cur = wres; cur; cur = cur->ai_next) {
            auto* la = new LinuxAddrinfo{};
            la->ai_flags = cur->ai_flags;
            la->ai_family = WinAfToLinux(cur->ai_family);
            la->ai_socktype = cur->ai_socktype;
            la->ai_protocol = cur->ai_protocol;
            la->ai_addrlen = static_cast<uint32_t>(cur->ai_addrlen);
            if (cur->ai_addr && cur->ai_addrlen > 0) {
                auto* sa_copy = new uint8_t[cur->ai_addrlen];
                std::memcpy(sa_copy, cur->ai_addr, cur->ai_addrlen);
                uint16_t fam = static_cast<uint16_t>(WinAfToLinux(cur->ai_addr->sa_family));
                std::memcpy(sa_copy, &fam, 2);
                la->ai_addr = reinterpret_cast<uint64_t>(sa_copy);
            }
            if (cur->ai_canonname) {
                size_t clen = std::strlen(cur->ai_canonname) + 1;
                char* cn = new char[clen];
                std::memcpy(cn, cur->ai_canonname, clen);
                la->ai_canonname = reinterpret_cast<uint64_t>(cn);
            }
            if (!head) head = la;
            if (tail) tail->ai_next = reinterpret_cast<uint64_t>(la);
            tail = la;
        }
        ::freeaddrinfo(wres);
        c.WritePtr(res_out_addr, reinterpret_cast<uint64_t>(head));
        c.SetW(0, 0);
    });
    fn("freeaddrinfo", [this](CpuContext& c) {
        if (c.IsArm32()) {
            auto* cur = reinterpret_cast<LinuxAddrinfo32*>(c.GetX(0));
            while (cur) {
                auto* nxt = reinterpret_cast<LinuxAddrinfo32*>(static_cast<uintptr_t>(cur->ai_next));
                if (cur->ai_addr) cpu_.FreeGuestMem(reinterpret_cast<void*>(static_cast<uintptr_t>(cur->ai_addr)));
                if (cur->ai_canonname) cpu_.FreeGuestMem(reinterpret_cast<void*>(static_cast<uintptr_t>(cur->ai_canonname)));
                cpu_.FreeGuestMem(cur);
                cur = nxt;
            }
            return;
        }
        auto* cur = reinterpret_cast<LinuxAddrinfo*>(c.GetX(0));
        while (cur) {
            auto* nxt = reinterpret_cast<LinuxAddrinfo*>(cur->ai_next);
            delete[] reinterpret_cast<uint8_t*>(cur->ai_addr);
            delete[] reinterpret_cast<char*>(cur->ai_canonname);
            delete cur;
            cur = nxt;
        }
    });
    fn("gai_strerror", [this](CpuContext& c) {
        c.SetX(0, cpu_.InternGuestString("name resolution failed"));
    });
    fn("gethostbyname", [this](CpuContext& c) {
        if (!online_mode_) { c.SetX(0, 0); return; }
        const char* name = reinterpret_cast<const char*>(c.GetX(0));
        if (!name) { c.SetX(0, 0); return; }
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res = nullptr;
        if (::getaddrinfo(name, nullptr, &hints, &res) != 0 || !res) { c.SetX(0, 0); return; }
        uint32_t ipv4 = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
        ::freeaddrinfo(res);
        if (c.IsArm32()) {
            auto* dp = reinterpret_cast<BionicDataPage*>(data_page_);
            std::strncpy(dp->hostent32_name, name, sizeof(dp->hostent32_name) - 1);
            dp->hostent32_name[sizeof(dp->hostent32_name) - 1] = '\0';
            dp->hostent32_ipv4 = ipv4;
            dp->hostent32_addr_ptrs[0] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&dp->hostent32_ipv4));
            dp->hostent32_addr_ptrs[1] = 0;
            dp->hostent32_alias_ptrs[0] = 0;
            dp->hostent32.h_name = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(dp->hostent32_name));
            dp->hostent32.h_aliases = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(dp->hostent32_alias_ptrs));
            dp->hostent32.h_addrtype = AF_INET;
            dp->hostent32.h_length = 4;
            dp->hostent32.h_addr_list = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(dp->hostent32_addr_ptrs));
            c.SetX(0, reinterpret_cast<uint64_t>(&dp->hostent32));
            return;
        }
        thread_local LinuxHostent he{};
        thread_local char name_buf[256]{};
        thread_local uint32_t ipv4_addr = 0;
        thread_local uint64_t addr_ptrs[2]{};
        thread_local uint64_t alias_ptrs[1]{0};
        std::strncpy(name_buf, name, sizeof(name_buf) - 1);
        ipv4_addr = ipv4;
        addr_ptrs[0] = reinterpret_cast<uint64_t>(&ipv4_addr);
        addr_ptrs[1] = 0;
        he.h_name = reinterpret_cast<uint64_t>(name_buf);
        he.h_aliases = reinterpret_cast<uint64_t>(alias_ptrs);
        he.h_addrtype = AF_INET;
        he.h_length = 4;
        he.h_addr_list = reinterpret_cast<uint64_t>(addr_ptrs);
        c.SetX(0, reinterpret_cast<uint64_t>(&he));
    });
    fn("getnameinfo", [this](CpuContext& c) {
        if (!online_mode_) { c.SetW(0, static_cast<uint32_t>(-2)); return; }
        sockaddr_storage ss{}; int slen = 0;
        if (!CopyLinuxSockaddrToWin(reinterpret_cast<const void*>(c.GetX(0)), static_cast<int>(c.GetW(1)), ss, slen)) {
            c.SetW(0, static_cast<uint32_t>(-2)); return;
        }
        int rc = ::getnameinfo(reinterpret_cast<const sockaddr*>(&ss), slen,
                               reinterpret_cast<char*>(c.GetX(2)), static_cast<DWORD>(c.GetW(3)),
                               reinterpret_cast<char*>(c.GetX(4)), static_cast<DWORD>(c.GetW(5)),
                               static_cast<int>(c.GetW(6)));
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("gethostname", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        size_t len = static_cast<size_t>(c.GetX(1));
        if (buf && len > 0) { std::strncpy(buf, "rr3-pc", len - 1); buf[len - 1] = '\0'; }
        c.SetW(0, 0);
    });
    fn("if_nametoindex", [](CpuContext& c) { c.SetW(0, 0); });
    fn("inet_addr", [](CpuContext& c) {
        const char* cp = reinterpret_cast<const char*>(c.GetX(0));
        if (!cp) { c.SetW(0, 0xFFFFFFFFu); return; }
        in_addr ia{};
        if (::inet_pton(AF_INET, cp, &ia) == 1) {
            c.SetW(0, ia.s_addr);
        } else {
            c.SetW(0, 0xFFFFFFFFu);
        }
    });
    fn("inet_ntoa", [this](CpuContext& c) {
        in_addr ia{};
        ia.s_addr = c.GetW(0);
        char buf[32]{};
        const char* r = ::inet_ntop(AF_INET, &ia, buf, sizeof(buf));
        c.SetX(0, r ? cpu_.InternGuestString(r) : 0);
    });
    fn("inet_pton", [](CpuContext& c) {
        int af = LinuxAfToWin(static_cast<int>(c.GetW(0)));
        const char* src = reinterpret_cast<const char*>(c.GetX(1));
        void* dst = reinterpret_cast<void*>(c.GetX(2));
        c.SetW(0, static_cast<uint32_t>((src && dst) ? ::inet_pton(af, src, dst) : 0));
    });
    fn("inet_ntop", [](CpuContext& c) {
        int af = LinuxAfToWin(static_cast<int>(c.GetW(0)));
        const void* src = reinterpret_cast<const void*>(c.GetX(1));
        char* dst = reinterpret_cast<char*>(c.GetX(2));
        size_t sz = static_cast<size_t>(c.GetW(3));
        const char* r = (src && dst) ? ::inet_ntop(af, src, dst, sz) : nullptr;
        c.SetX(0, reinterpret_cast<uint64_t>(r));
    });

    // ---- Additional libm / ctype / POSIX shims (needed by RR3 v7.6.0, v3.6.0, and custom builds) ----
    fn("sqrt", [](CpuContext& c) { c.SetD(0, std::sqrt(c.GetD(0))); });
    fn("sqrtf", [](CpuContext& c) { c.SetS(0, std::sqrt(c.GetS(0))); });
    fn("isalpha", [](CpuContext& c) { c.SetW(0, std::isalpha(static_cast<unsigned char>(c.GetW(0))) ? 1u : 0u); });
    fn("isblank", [](CpuContext& c) {
        int ch = static_cast<int>(c.GetW(0));
        c.SetW(0, (ch == ' ' || ch == '\t') ? 1u : 0u);
    });
    fn("isprint", [](CpuContext& c) { c.SetW(0, std::isprint(static_cast<unsigned char>(c.GetW(0))) ? 1u : 0u); });
    fn("isspace", [](CpuContext& c) { c.SetW(0, std::isspace(static_cast<unsigned char>(c.GetW(0))) ? 1u : 0u); });
    fn("strncasecmp", [](CpuContext& c) {
        const char* a = reinterpret_cast<const char*>(c.GetX(0));
        const char* b = reinterpret_cast<const char*>(c.GetX(1));
        size_t n = static_cast<size_t>(c.GetX(2));
        c.SetW(0, static_cast<uint32_t>(_strnicmp(a ? a : "", b ? b : "", n)));
    });
    fn("vsprintf", [](CpuContext& c) {
        char* buf = reinterpret_cast<char*>(c.GetX(0));
        const char* fmt = reinterpret_cast<const char*>(c.GetX(1));
        auto r = ArgReader::FromVaList(c, c.GetX(2));
        std::string s = FormatAapcs64(fmt, r);
        if (buf) std::memcpy(buf, s.c_str(), s.size() + 1);
        c.SetW(0, static_cast<uint32_t>(s.size()));
    });
    fn("chmod", [](CpuContext& c) { c.SetW(0, 0); });
    fn("getuid", [](CpuContext& c) { c.SetW(0, 1000); });
    fn("getgid", [](CpuContext& c) { c.SetW(0, 1000); });
    fn("getegid", [](CpuContext& c) { c.SetW(0, 1000); });
    fn("fork", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("execl", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("dup2", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("waitpid", [](CpuContext& c) { SetBionicErrno(10); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("kill", [](CpuContext& c) { c.SetW(0, 0); });
    fn("socketpair", [](CpuContext& c) { SetBionicErrno(38); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("tcgetattr", [](CpuContext& c) { SetBionicErrno(25); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("tcsetattr", [](CpuContext& c) { SetBionicErrno(25); c.SetW(0, static_cast<uint32_t>(-1)); });
    fn("getservbyname", [](CpuContext& c) { c.SetX(0, 0); });

    // ---- libz.so shims (dual LP64 / ILP32 ABI-translated zlib) ----
    fn("zlibVersion", [this](CpuContext& c) {
        c.SetX(0, cpu_.InternGuestString(::zlibVersion()));
    });
    fn("zError", [this](CpuContext& c) {
        const char* err = ::zError(static_cast<int>(c.GetW(0)));
        c.SetX(0, err ? cpu_.InternGuestString(err) : 0);
    });
    fn("crc32", [](CpuContext& c) {
        uLong crc = static_cast<uLong>(c.GetX(0));
        const Bytef* buf = reinterpret_cast<const Bytef*>(c.GetX(1));
        uInt len = static_cast<uInt>(c.GetW(2));
        c.SetX(0, static_cast<uint64_t>(::crc32(crc, buf, len)));
    });
    fn("adler32", [](CpuContext& c) {
        uLong adl = static_cast<uLong>(c.GetX(0));
        const Bytef* buf = reinterpret_cast<const Bytef*>(c.GetX(1));
        uInt len = static_cast<uInt>(c.GetW(2));
        c.SetX(0, static_cast<uint64_t>(::adler32(adl, buf, len)));
    });
    fn("compressBound", [](CpuContext& c) {
        uLong src_len = static_cast<uLong>(c.GetX(0));
        c.SetX(0, static_cast<uint64_t>(::compressBound(src_len)));
    });
    fn("uncompress", [](CpuContext& c) {
        Bytef* dst = reinterpret_cast<Bytef*>(c.GetX(0));
        uint64_t dst_len_addr = c.GetX(1);
        const Bytef* src = reinterpret_cast<const Bytef*>(c.GetX(2));
        uint64_t src_len = c.GetX(3);
        if (!dst || !dst_len_addr || !src) {
            c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR));
            return;
        }
        uint64_t cur_len = c.ReadPtr(dst_len_addr);
        uLongf host_dst_len = static_cast<uLongf>(std::min<uint64_t>(cur_len, 0xFFFFFFFFULL));
        int rc = ::uncompress(dst, &host_dst_len, src, static_cast<uLong>(src_len));
        c.WritePtr(dst_len_addr, static_cast<uint64_t>(host_dst_len));
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("compress", [](CpuContext& c) {
        Bytef* dst = reinterpret_cast<Bytef*>(c.GetX(0));
        uint64_t dst_len_addr = c.GetX(1);
        const Bytef* src = reinterpret_cast<const Bytef*>(c.GetX(2));
        uint64_t src_len = c.GetX(3);
        if (!dst || !dst_len_addr || !src) {
            c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR));
            return;
        }
        uint64_t cur_len = c.ReadPtr(dst_len_addr);
        uLongf host_dst_len = static_cast<uLongf>(std::min<uint64_t>(cur_len, 0xFFFFFFFFULL));
        int rc = ::compress(dst, &host_dst_len, src, static_cast<uLong>(src_len));
        c.WritePtr(dst_len_addr, static_cast<uint64_t>(host_dst_len));
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("compress2", [](CpuContext& c) {
        Bytef* dst = reinterpret_cast<Bytef*>(c.GetX(0));
        uint64_t dst_len_addr = c.GetX(1);
        const Bytef* src = reinterpret_cast<const Bytef*>(c.GetX(2));
        uint64_t src_len = c.GetX(3);
        int level = static_cast<int>(c.GetW(4));
        if (!dst || !dst_len_addr || !src) {
            c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR));
            return;
        }
        uint64_t cur_len = c.ReadPtr(dst_len_addr);
        uLongf host_dst_len = static_cast<uLongf>(std::min<uint64_t>(cur_len, 0xFFFFFFFFULL));
        int rc = ::compress2(dst, &host_dst_len, src, static_cast<uLong>(src_len), level);
        c.WritePtr(dst_len_addr, static_cast<uint64_t>(host_dst_len));
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("inflateInit_", [this](CpuContext& c) {
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            auto* h = new z_stream{};
            SyncZStream32ToHost(g, h);
            int rc = ::inflateInit_(h, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
            if (rc == Z_OK) { g->state = RegisterZStream32(h); SyncZStream32FromHost(cpu_, h, g); }
            else { g->state = 0; delete h; }
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = new z_stream{};
        SyncZStreamToHost(g, h);
        int rc = ::inflateInit_(h, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
        if (rc == Z_OK) {
            g->state = reinterpret_cast<uint64_t>(h);
            SyncZStreamFromHost(h, g);
        } else {
            g->state = 0;
            delete h;
        }
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("inflateInit2_", [this](CpuContext& c) {
        int window_bits = static_cast<int>(c.GetW(1));
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            auto* h = new z_stream{};
            SyncZStream32ToHost(g, h);
            int rc = ::inflateInit2_(h, window_bits, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
            if (rc == Z_OK) { g->state = RegisterZStream32(h); SyncZStream32FromHost(cpu_, h, g); }
            else { g->state = 0; delete h; }
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = new z_stream{};
        SyncZStreamToHost(g, h);
        int rc = ::inflateInit2_(h, window_bits, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
        if (rc == Z_OK) {
            g->state = reinterpret_cast<uint64_t>(h);
            SyncZStreamFromHost(h, g);
        } else {
            g->state = 0;
            delete h;
        }
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("inflate", [this](CpuContext& c) {
        int flush = static_cast<int>(c.GetW(1));
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            SyncZStream32ToHost(g, h);
            int rc = ::inflate(h, flush);
            SyncZStream32FromHost(cpu_, h, g);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        SyncZStreamToHost(g, h);
        int rc = ::inflate(h, flush);
        SyncZStreamFromHost(h, g);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("inflateReset", [this](CpuContext& c) {
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            SyncZStream32ToHost(g, h);
            int rc = ::inflateReset(h);
            SyncZStream32FromHost(cpu_, h, g);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        SyncZStreamToHost(g, h);
        int rc = ::inflateReset(h);
        SyncZStreamFromHost(h, g);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("inflateEnd", [](CpuContext& c) {
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            int rc = ::inflateEnd(h);
            RemoveZStream32(g->state);
            g->state = 0;
            delete h;
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        int rc = ::inflateEnd(h);
        g->state = 0;
        delete h;
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("deflateInit_", [this](CpuContext& c) {
        int level = static_cast<int>(c.GetW(1));
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            auto* h = new z_stream{};
            SyncZStream32ToHost(g, h);
            int rc = ::deflateInit_(h, level, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
            if (rc == Z_OK) { g->state = RegisterZStream32(h); SyncZStream32FromHost(cpu_, h, g); }
            else { g->state = 0; delete h; }
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = new z_stream{};
        SyncZStreamToHost(g, h);
        int rc = ::deflateInit_(h, level, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
        if (rc == Z_OK) {
            g->state = reinterpret_cast<uint64_t>(h);
            SyncZStreamFromHost(h, g);
        } else {
            g->state = 0;
            delete h;
        }
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("deflateInit2_", [this](CpuContext& c) {
        int level = static_cast<int>(c.GetW(1));
        int method = static_cast<int>(c.GetW(2));
        int window_bits = static_cast<int>(c.GetW(3));
        int mem_level = static_cast<int>(c.GetW(4));
        int strategy = static_cast<int>(c.GetW(5));
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            auto* h = new z_stream{};
            SyncZStream32ToHost(g, h);
            int rc = ::deflateInit2_(h, level, method, window_bits, mem_level, strategy,
                                     ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
            if (rc == Z_OK) { g->state = RegisterZStream32(h); SyncZStream32FromHost(cpu_, h, g); }
            else { g->state = 0; delete h; }
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = new z_stream{};
        SyncZStreamToHost(g, h);
        int rc = ::deflateInit2_(h, level, method, window_bits, mem_level, strategy,
                                 ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
        if (rc == Z_OK) {
            g->state = reinterpret_cast<uint64_t>(h);
            SyncZStreamFromHost(h, g);
        } else {
            g->state = 0;
            delete h;
        }
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("deflate", [this](CpuContext& c) {
        int flush = static_cast<int>(c.GetW(1));
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            SyncZStream32ToHost(g, h);
            int rc = ::deflate(h, flush);
            SyncZStream32FromHost(cpu_, h, g);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        SyncZStreamToHost(g, h);
        int rc = ::deflate(h, flush);
        SyncZStreamFromHost(h, g);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("deflateReset", [this](CpuContext& c) {
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            SyncZStream32ToHost(g, h);
            int rc = ::deflateReset(h);
            SyncZStream32FromHost(cpu_, h, g);
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        SyncZStreamToHost(g, h);
        int rc = ::deflateReset(h);
        SyncZStreamFromHost(h, g);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("deflateEnd", [](CpuContext& c) {
        if (c.IsArm32()) {
            auto* g = reinterpret_cast<LinuxZStream32*>(c.GetX(0));
            z_stream* h = (g && g->state) ? LookupZStream32(g->state) : nullptr;
            if (!h) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
            int rc = ::deflateEnd(h);
            RemoveZStream32(g->state);
            g->state = 0;
            delete h;
            c.SetW(0, static_cast<uint32_t>(rc));
            return;
        }
        auto* g = reinterpret_cast<LinuxZStream*>(c.GetX(0));
        if (!g || !g->state) { c.SetW(0, static_cast<uint32_t>(Z_STREAM_ERROR)); return; }
        auto* h = reinterpret_cast<z_stream*>(g->state);
        int rc = ::deflateEnd(h);
        g->state = 0;
        delete h;
        c.SetW(0, static_cast<uint32_t>(rc));
    });
    fn("gzopen", [this](CpuContext& c) {
        const char* path = reinterpret_cast<const char*>(c.GetX(0));
        const char* mode = reinterpret_cast<const char*>(c.GetX(1));
        if (!path || !mode) { c.SetX(0, 0); return; }
        bool writing = (std::strchr(mode, 'w') != nullptr || std::strchr(mode, 'a') != nullptr);
        std::filesystem::path resolved;
        if (writing) {
            resolved = vfs_.ResolveWrite(path);
        } else {
            auto st = vfs_.StatRead(path);
            if (!st.exists || st.is_dir) { c.SetX(0, 0); return; }
            resolved = std::move(st.host_path);
        }
        if (resolved.empty()) { c.SetX(0, 0); return; }
        gzFile f = ::gzopen_w(resolved.c_str(), mode);
        c.SetX(0, WrapGzFile(cpu_, f));
    });
    fn("gzread", [this](CpuContext& c) {
        gzFile f = UnwrapGzFile(cpu_, c.GetX(0));
        void* buf = reinterpret_cast<void*>(c.GetX(1));
        unsigned len = c.GetW(2);
        c.SetW(0, static_cast<uint32_t>(f ? ::gzread(f, buf, len) : -1));
    });
    fn("gzwrite", [this](CpuContext& c) {
        gzFile f = UnwrapGzFile(cpu_, c.GetX(0));
        const void* buf = reinterpret_cast<const void*>(c.GetX(1));
        unsigned len = c.GetW(2);
        c.SetW(0, static_cast<uint32_t>(f ? ::gzwrite(f, buf, len) : 0));
    });
    fn("gzgets", [this](CpuContext& c) {
        gzFile f = UnwrapGzFile(cpu_, c.GetX(0));
        char* buf = reinterpret_cast<char*>(c.GetX(1));
        int len = static_cast<int>(c.GetW(2));
        c.SetX(0, reinterpret_cast<uint64_t>(f ? ::gzgets(f, buf, len) : nullptr));
    });
    fn("gzclose", [this](CpuContext& c) {
        uint64_t h = c.GetX(0);
        gzFile f = UnwrapGzFile(cpu_, h);
        int rc = f ? ::gzclose(f) : Z_STREAM_ERROR;
        RemoveGzHandle(cpu_, h);
        c.SetW(0, static_cast<uint32_t>(rc));
    });
}

void BionicRuntime::RegisterSdkStubs() {
    auto noop0 = [&](const std::string& name) {
        loader_.RegisterHostFunction(name, [](CpuContext& c) { c.SetX(0, 0); });
    };
    // ARCore stubs (unsupported on PC)
    const char* ar_syms[] = {
        "ArCamera_getDisplayOrientedPose", "ArCamera_getTrackingState",
        "ArConfig_create", "ArConfig_destroy",
        "ArCoreApk_checkAvailability", "ArCoreApk_requestInstall",
        "ArFrame_acquireCamera", "ArFrame_create", "ArFrame_destroy",
        "ArPose_create", "ArPose_destroy", "ArPose_getMatrix",
        "ArSession_configure", "ArSession_create", "ArSession_destroy",
        "ArSession_pause", "ArSession_resume", "ArSession_setCameraTextureName", "ArSession_update",
        // Glu/Fuel Echo telemetry stubs
        "EchoCreate", "EchoDestroy", "EchoLogin", "EchoResume", "EchoSet", "EchoSuspend",
        // Anzu in-game ad stubs
        "Anzu_ApplicationActive", "Anzu_GetVersionFloat", "Anzu_Initialize",
        "Anzu_RegisterLogCallback", "Anzu_RegisterMessageCallback",
        "Anzu_RegisterTextureInitCallback", "Anzu_RegisterTextureUpdateCallback",
        "Anzu_RegisterUriSchemaHook", "Anzu_SetCoppaRegulated", "Anzu_SetGDPRConsent",
        "Anzu_Uninitialize", "Anzu__Texture_CreateInstance",
        "Anzu__Texture_NativeRenderer_AssignCustomHandler",
        "Anzu__Texture_NativeRenderer_GetRenderCallback",
        "Anzu__Texture_NativeRenderer_GetRenderID",
        "Anzu__Texture_NativeRenderer_SetExpectedFormat",
        "Anzu__Texture_PausePlayback", "Anzu__Texture_RemoveInstance",
        "Anzu__Texture_ResumePlayback", "Anzu__Texture_SetVisibility",
        "Anzu__Texture_SetVisibilityScore",
    };
    for (const char* s : ar_syms) noop0(s);
}
