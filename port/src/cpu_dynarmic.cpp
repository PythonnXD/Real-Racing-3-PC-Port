#include "cpu_dynarmic.h"

#include <windows.h>
#include <bcrypt.h>
#include <intrin.h>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/halt_reason.h>
#include <dynarmic/interface/optimization_flags.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace {

struct TlsSvcState {
    CpuContext* active_ctx = nullptr;
    CpuRuntime* active_runtime = nullptr;
    const char* last_svc_name = "(none)";
};

thread_local TlsSvcState tls_svc;
thread_local int tls_host_errno_fallback = 0;

constexpr size_t kGuestStackSize64 = 4 * 1024 * 1024; // 4 MiB per thread (A64)
constexpr size_t kGuestStackSize32 = 2 * 1024 * 1024; // 2 MiB per thread (A32)
constexpr size_t kTlsBlockSize = 4096;
constexpr size_t kMaxProcessorIds = 256;

size_t AlignUpSize(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

// ---- Low-4GB identity-mapped guest memory arena for 32-bit ARMv7 mode ----
// Reserves a contiguous region below 0x70000000 so every 32-bit guest pointer
// is also a valid 64-bit host pointer with zero address translation.
struct Low4GbArena {
    static constexpr uint32_t kInvalidOff = 0xFFFFFFFFu;
    static constexpr uint32_t kHeapTagDirect = 0x48454150u;  // "HEAP"
    static constexpr uint32_t kHeapTagAligned = 0xA116ED01u; // aligned wrapper
    static constexpr size_t kNumBins = 32;
    static constexpr size_t kChunkGrow = 2 * 1024 * 1024; // 2 MiB commit chunks

    struct BlockHdr {
        uint32_t size_flags; // total block size including 16B header (multiple of 16); bit 0 = used
        uint32_t prev_size;  // size of previous physical block (0 for first block)
        uint32_t reserved;   // unused for direct alloc; delta for aligned wrapper
        uint32_t tag;        // kHeapTagDirect
    };
    static_assert(sizeof(BlockHdr) == 16, "BlockHdr must be 16 bytes");

    struct FreeLinks {
        uint32_t next_off;
        uint32_t prev_off;
    };

    struct VirtRegion {
        size_t offset = 0;
        size_t size = 0;
        bool used = false;
    };

    SRWLOCK lock = SRWLOCK_INIT;
    uint8_t* base = nullptr;
    size_t total_size = 0;

    // Sub-region A: 64 KB aligned virtual allocations (ELF modules, stacks, TLS, trampolines, mmap)
    uint8_t* virt_base = nullptr;
    size_t virt_capacity = 0;
    std::vector<VirtRegion> virt_regions;

    // Sub-region B: Coalescing segregated-bin heap (malloc/calloc/realloc/free/memalign/JNI buffers)
    uint8_t* heap_base = nullptr;
    size_t heap_capacity = 0;
    size_t heap_committed = 0;
    uint32_t last_off = kInvalidOff;
    uint32_t bins[kNumBins]{};

    std::unordered_map<std::string, uint64_t> interned_strings;

    Low4GbArena() {
        for (size_t i = 0; i < kNumBins; ++i) bins[i] = kInvalidOff;

        // Try reserving 1.5 GB -> 1.0 GB -> 768 MB -> 512 MB below 0x70000000.
        const size_t sizes[] = {
            1536ULL * 1024 * 1024,
            1024ULL * 1024 * 1024,
            768ULL * 1024 * 1024,
            512ULL * 1024 * 1024,
        };
        const uintptr_t hints[] = {
            0x10000000ULL,
            0x14000000ULL,
            0x18000000ULL,
            0x20000000ULL,
            0x28000000ULL,
            0x30000000ULL,
        };
        for (size_t sz : sizes) {
            for (uintptr_t hint : hints) {
                if (hint + sz >= 0x70000000ULL) continue;
                void* p = VirtualAlloc(reinterpret_cast<void*>(hint), sz, MEM_RESERVE, PAGE_NOACCESS);
                if (p) {
                    uintptr_t addr = reinterpret_cast<uintptr_t>(p);
                    if (addr + sz < 0x80000000ULL) {
                        base = static_cast<uint8_t*>(p);
                        total_size = sz;
                        break;
                    }
                    VirtualFree(p, 0, MEM_RELEASE);
                }
            }
            if (base) break;
        }
        if (!base) {
            std::fprintf(stderr, "[CPU FATAL] Could not reserve low-4GB address space for ARM32 mode\n");
            std::abort();
        }

        // First 256 MB (or 1/4 if smaller) for virtual allocations, rest for guest heap.
        virt_capacity = std::min<size_t>(256ULL * 1024 * 1024, total_size / 4);
        virt_capacity &= ~size_t{0xFFFF};
        virt_base = base;
        virt_regions.push_back({0, virt_capacity, false});

        heap_base = base + virt_capacity;
        heap_capacity = total_size - virt_capacity;

        std::fprintf(stdout, "[CPU32] Low-4GB arena reserved: base=0x%08llx size=%zu MB (virt=%zu MB, heap=%zu MB)\n",
                     static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(base)),
                     total_size / (1024 * 1024),
                     virt_capacity / (1024 * 1024),
                     heap_capacity / (1024 * 1024));
    }

    ~Low4GbArena() {
        if (base) {
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
        }
    }

    void* AllocVirtual(size_t bytes) {
        size_t req = AlignUpSize(bytes ? bytes : 4096, 65536);
        AcquireSRWLockExclusive(&lock);
        for (size_t i = 0; i < virt_regions.size(); ++i) {
            if (!virt_regions[i].used && virt_regions[i].size >= req) {
                size_t off = virt_regions[i].offset;
                if (virt_regions[i].size > req) {
                    VirtRegion rem{off + req, virt_regions[i].size - req, false};
                    virt_regions[i].size = req;
                    virt_regions[i].used = true;
                    virt_regions.insert(virt_regions.begin() + static_cast<ptrdiff_t>(i + 1), rem);
                } else {
                    virt_regions[i].used = true;
                }
                void* p = virt_base + off;
                void* committed = VirtualAlloc(p, req, MEM_COMMIT, PAGE_READWRITE);
                ReleaseSRWLockExclusive(&lock);
                if (!committed) return nullptr;
                std::memset(committed, 0, req);
                return committed;
            }
        }
        ReleaseSRWLockExclusive(&lock);
        return nullptr;
    }

    void FreeVirtual(void* ptr) {
        if (!ptr) return;
        auto* p = static_cast<uint8_t*>(ptr);
        if (p < virt_base || p >= virt_base + virt_capacity) return;
        size_t off = static_cast<size_t>(p - virt_base);
        AcquireSRWLockExclusive(&lock);
        for (size_t i = 0; i < virt_regions.size(); ++i) {
            if (virt_regions[i].offset == off && virt_regions[i].used) {
                size_t sz = virt_regions[i].size;
                VirtualFree(ptr, sz, MEM_DECOMMIT);
                virt_regions[i].used = false;
                if (i + 1 < virt_regions.size() && !virt_regions[i + 1].used) {
                    virt_regions[i].size += virt_regions[i + 1].size;
                    virt_regions.erase(virt_regions.begin() + static_cast<ptrdiff_t>(i + 1));
                }
                if (i > 0 && !virt_regions[i - 1].used) {
                    virt_regions[i - 1].size += virt_regions[i].size;
                    virt_regions.erase(virt_regions.begin() + static_cast<ptrdiff_t>(i));
                }
                break;
            }
        }
        ReleaseSRWLockExclusive(&lock);
    }

    // ---- Coalescing segregated-bin heap helpers (caller holds lock) ----
    BlockHdr* Hdr(uint32_t off) { return reinterpret_cast<BlockHdr*>(heap_base + off); }
    FreeLinks* Links(uint32_t off) { return reinterpret_cast<FreeLinks*>(heap_base + off + sizeof(BlockHdr)); }
    static uint32_t BlkSize(const BlockHdr* h) { return h->size_flags & ~15u; }
    static bool BlkUsed(const BlockHdr* h) { return (h->size_flags & 1u) != 0; }

    static size_t BinForSize(uint32_t sz) {
        if (sz <= 256) return (sz >> 4); // exact 16B steps: 32->2 .. 256->16
        unsigned long idx = 0;
        _BitScanReverse(&idx, sz);
        size_t b = 17 + (idx > 8 ? (idx - 8) : 0);
        return std::min(b, kNumBins - 1);
    }

    void BinInsert(uint32_t off) {
        size_t b = BinForSize(BlkSize(Hdr(off)));
        uint32_t head = bins[b];
        FreeLinks* l = Links(off);
        l->prev_off = kInvalidOff;
        l->next_off = head;
        if (head != kInvalidOff) {
            Links(head)->prev_off = off;
        }
        bins[b] = off;
    }

    void BinRemove(uint32_t off) {
        size_t b = BinForSize(BlkSize(Hdr(off)));
        FreeLinks* l = Links(off);
        if (l->prev_off != kInvalidOff) {
            Links(l->prev_off)->next_off = l->next_off;
        } else {
            bins[b] = l->next_off;
        }
        if (l->next_off != kInvalidOff) {
            Links(l->next_off)->prev_off = l->prev_off;
        }
        l->prev_off = kInvalidOff;
        l->next_off = kInvalidOff;
    }

    bool GrowHeap(uint32_t min_bytes) {
        size_t grow = AlignUpSize(std::max<size_t>(min_bytes + 64, kChunkGrow), 65536);
        if (heap_committed + grow > heap_capacity) {
            grow = AlignUpSize(min_bytes + 64, 4096);
            if (heap_committed + grow > heap_capacity) return false;
        }
        void* p = VirtualAlloc(heap_base + heap_committed, grow, MEM_COMMIT, PAGE_READWRITE);
        if (!p) return false;

        uint32_t new_off = static_cast<uint32_t>(heap_committed);
        uint32_t prev_sz = (last_off == kInvalidOff) ? 0u : BlkSize(Hdr(last_off));
        heap_committed += grow;

        BlockHdr* nh = Hdr(new_off);
        nh->size_flags = static_cast<uint32_t>(grow); // free
        nh->prev_size = prev_sz;
        nh->reserved = 0;
        nh->tag = 0;
        last_off = new_off;

        if (prev_sz > 0) {
            uint32_t prev_off = new_off - prev_sz;
            if (!BlkUsed(Hdr(prev_off))) {
                BinRemove(prev_off);
                uint32_t merged = prev_sz + static_cast<uint32_t>(grow);
                Hdr(prev_off)->size_flags = merged;
                last_off = prev_off;
                BinInsert(prev_off);
                return true;
            }
        }
        BinInsert(new_off);
        return true;
    }

    uint32_t AllocRawLocked(size_t payload_bytes) {
        size_t req = AlignUpSize(payload_bytes + sizeof(BlockHdr), 16);
        if (req < 32) req = 32;
        if (req > 0x60000000ULL) return kInvalidOff;
        uint32_t need = static_cast<uint32_t>(req);

        auto find_block = [&]() -> uint32_t {
            size_t start_bin = BinForSize(need);
            for (size_t b = start_bin; b < kNumBins; ++b) {
                uint32_t cur = bins[b];
                int steps = 0;
                while (cur != kInvalidOff && steps < 64) {
                    if (BlkSize(Hdr(cur)) >= need) return cur;
                    cur = Links(cur)->next_off;
                    ++steps;
                }
            }
            return kInvalidOff;
        };

        uint32_t off = find_block();
        if (off == kInvalidOff) {
            if (!GrowHeap(need)) return kInvalidOff;
            off = find_block();
            if (off == kInvalidOff) return kInvalidOff;
        }

        BinRemove(off);
        uint32_t blk_sz = BlkSize(Hdr(off));
        if (blk_sz >= need + 32) {
            uint32_t rem_off = off + need;
            uint32_t rem_sz = blk_sz - need;
            BlockHdr* rh = Hdr(rem_off);
            rh->size_flags = rem_sz; // free
            rh->prev_size = need;
            rh->reserved = 0;
            rh->tag = 0;
            if (static_cast<size_t>(rem_off) + rem_sz < heap_committed) {
                Hdr(rem_off + rem_sz)->prev_size = rem_sz;
            } else {
                last_off = rem_off;
            }
            BinInsert(rem_off);
            blk_sz = need;
        }

        BlockHdr* h = Hdr(off);
        h->size_flags = blk_sz | 1u;
        h->reserved = 0;
        h->tag = kHeapTagDirect;
        return off;
    }

    void FreeRawLocked(uint32_t off) {
        BlockHdr* h = Hdr(off);
        if (!BlkUsed(h)) return;
        uint32_t blk_sz = BlkSize(h);
        h->size_flags = blk_sz; // mark free
        h->tag = 0;

        uint32_t next_off = off + blk_sz;
        if (static_cast<size_t>(next_off) < heap_committed && !BlkUsed(Hdr(next_off))) {
            BinRemove(next_off);
            blk_sz += BlkSize(Hdr(next_off));
            h->size_flags = blk_sz;
            if (static_cast<size_t>(off) + blk_sz == heap_committed) {
                last_off = off;
            } else {
                Hdr(off + blk_sz)->prev_size = blk_sz;
            }
        }

        uint32_t prev_sz = h->prev_size;
        if (prev_sz > 0) {
            uint32_t prev_off = off - prev_sz;
            if (!BlkUsed(Hdr(prev_off))) {
                BinRemove(prev_off);
                blk_sz += prev_sz;
                off = prev_off;
                Hdr(off)->size_flags = blk_sz;
                if (static_cast<size_t>(off) + blk_sz == heap_committed) {
                    last_off = off;
                } else {
                    Hdr(off + blk_sz)->prev_size = blk_sz;
                }
            }
        }
        BinInsert(off);
    }

    bool ResolveUserPtrLocked(void* ptr, uint32_t& out_raw_off, size_t& out_usable) {
        auto* p = static_cast<uint8_t*>(ptr);
        if (p < heap_base + sizeof(BlockHdr) || p >= heap_base + heap_committed) return false;
        uint32_t tag = *reinterpret_cast<uint32_t*>(p - 4);
        if (tag == kHeapTagDirect) {
            out_raw_off = static_cast<uint32_t>((p - sizeof(BlockHdr)) - heap_base);
            if (!BlkUsed(Hdr(out_raw_off))) return false;
            out_usable = BlkSize(Hdr(out_raw_off)) - sizeof(BlockHdr);
            return true;
        }
        if (tag == kHeapTagAligned) {
            uint32_t delta = *reinterpret_cast<uint32_t*>(p - 8);
            uint8_t* raw_user = p - delta;
            if (raw_user < heap_base + sizeof(BlockHdr)) return false;
            out_raw_off = static_cast<uint32_t>((raw_user - sizeof(BlockHdr)) - heap_base);
            if (!BlkUsed(Hdr(out_raw_off)) || Hdr(out_raw_off)->tag != kHeapTagDirect) return false;
            out_usable = BlkSize(Hdr(out_raw_off)) - sizeof(BlockHdr) - delta;
            return true;
        }
        return false;
    }

    void* AllocMem(size_t bytes, size_t align = 16) {
        size_t req = bytes ? bytes : 1;
        AcquireSRWLockExclusive(&lock);
        if (align <= 16) {
            uint32_t off = AllocRawLocked(req);
            ReleaseSRWLockExclusive(&lock);
            return (off == kInvalidOff) ? nullptr : (heap_base + off + sizeof(BlockHdr));
        }
        size_t a = 16;
        while (a < align && a < (1ULL << 24)) a <<= 1;
        uint32_t off = AllocRawLocked(req + a + 16);
        ReleaseSRWLockExclusive(&lock);
        if (off == kInvalidOff) return nullptr;
        uint8_t* raw_user = heap_base + off + sizeof(BlockHdr);
        uintptr_t aligned = AlignUpSize(reinterpret_cast<uintptr_t>(raw_user) + 16, a);
        uint32_t delta = static_cast<uint32_t>(aligned - reinterpret_cast<uintptr_t>(raw_user));
        *reinterpret_cast<uint32_t*>(aligned - 8) = delta;
        *reinterpret_cast<uint32_t*>(aligned - 4) = kHeapTagAligned;
        return reinterpret_cast<void*>(aligned);
    }

    void* ReallocMem(void* ptr, size_t new_bytes) {
        if (!ptr) return AllocMem(new_bytes, 16);
        if (new_bytes == 0) {
            FreeMem(ptr);
            return nullptr;
        }
        AcquireSRWLockExclusive(&lock);
        uint32_t raw_off = kInvalidOff;
        size_t old_usable = 0;
        if (!ResolveUserPtrLocked(ptr, raw_off, old_usable)) {
            ReleaseSRWLockExclusive(&lock);
            return nullptr;
        }
        if (old_usable >= new_bytes) {
            ReleaseSRWLockExclusive(&lock);
            return ptr;
        }
        uint32_t new_off = AllocRawLocked(new_bytes);
        if (new_off == kInvalidOff) {
            ReleaseSRWLockExclusive(&lock);
            return nullptr;
        }
        void* np = heap_base + new_off + sizeof(BlockHdr);
        std::memcpy(np, ptr, std::min(old_usable, new_bytes));
        FreeRawLocked(raw_off);
        ReleaseSRWLockExclusive(&lock);
        return np;
    }

    void FreeMem(void* ptr) {
        if (!ptr) return;
        AcquireSRWLockExclusive(&lock);
        uint32_t raw_off = kInvalidOff;
        size_t usable = 0;
        if (ResolveUserPtrLocked(ptr, raw_off, usable)) {
            FreeRawLocked(raw_off);
        }
        ReleaseSRWLockExclusive(&lock);
    }

    uint64_t InternString(const char* s) {
        if (!s) return 0;
        std::string key(s);
        AcquireSRWLockExclusive(&lock);
        auto it = interned_strings.find(key);
        if (it != interned_strings.end()) {
            uint64_t addr = it->second;
            ReleaseSRWLockExclusive(&lock);
            return addr;
        }
        uint32_t off = AllocRawLocked(key.size() + 1);
        if (off == kInvalidOff) {
            ReleaseSRWLockExclusive(&lock);
            return 0;
        }
        uint8_t* dst = heap_base + off + sizeof(BlockHdr);
        std::memcpy(dst, key.c_str(), key.size() + 1);
        uint64_t addr = reinterpret_cast<uint64_t>(dst);
        interned_strings.emplace(std::move(key), addr);
        ReleaseSRWLockExclusive(&lock);
        return addr;
    }
};

// ---- AArch64 Dynarmic Callbacks ----
struct GuestCallbacks final : Dynarmic::A64::UserCallbacks {
    CpuRuntime* runtime = nullptr;
    Dynarmic::A64::Jit* jit = nullptr;
    uint64_t* tpidr_ptr = nullptr;

    bool CheckAddr(Dynarmic::A64::VAddr vaddr, const char* op) {
        if (vaddr < 0x10000) {
            std::fprintf(stderr,
                         "[CPU FAULT] %s invalid addr=0x%016llx PC=0x%016llx LR=0x%016llx SP=0x%016llx\n"
                         "  X0=0x%llx X1=0x%llx X2=0x%llx X3=0x%llx\n",
                         op,
                         static_cast<unsigned long long>(vaddr),
                         static_cast<unsigned long long>(jit->GetPC()),
                         static_cast<unsigned long long>(jit->GetRegister(30)),
                         static_cast<unsigned long long>(jit->GetSP()),
                         static_cast<unsigned long long>(jit->GetRegister(0)),
                         static_cast<unsigned long long>(jit->GetRegister(1)),
                         static_cast<unsigned long long>(jit->GetRegister(2)),
                         static_cast<unsigned long long>(jit->GetRegister(3)));
            std::fflush(stderr);
            if (runtime->IsFaultFatal()) {
                std::abort();
            }
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
            return false;
        }
        return true;
    }

    bool IsReadOnlyMemory(Dynarmic::A64::VAddr vaddr) override {
        return runtime->IsReadOnlyAddr(vaddr);
    }

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "ReadCode")) return std::nullopt;
        uint32_t val = 0;
        std::memcpy(&val, reinterpret_cast<const void*>(vaddr), sizeof(val));
        return val;
    }

    uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read8")) return 0;
        uint8_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(vaddr), sizeof(v));
        return v;
    }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read16")) return 0;
        uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(vaddr), sizeof(v));
        return v;
    }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read32")) return 0;
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(vaddr), sizeof(v));
        return v;
    }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read64")) return 0;
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(vaddr), sizeof(v));
        return v;
    }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read128")) return {0, 0};
        Dynarmic::A64::Vector v{0, 0};
        std::memcpy(&v, reinterpret_cast<const void*>(vaddr), sizeof(v));
        return v;
    }

    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, uint8_t value) override {
        if (!CheckAddr(vaddr, "Write8")) return;
        std::memcpy(reinterpret_cast<void*>(vaddr), &value, sizeof(value));
    }
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, uint16_t value) override {
        if (!CheckAddr(vaddr, "Write16")) return;
        std::memcpy(reinterpret_cast<void*>(vaddr), &value, sizeof(value));
    }
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, uint32_t value) override {
        if (!CheckAddr(vaddr, "Write32")) return;
        std::memcpy(reinterpret_cast<void*>(vaddr), &value, sizeof(value));
    }
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, uint64_t value) override {
        if (!CheckAddr(vaddr, "Write64")) return;
        std::memcpy(reinterpret_cast<void*>(vaddr), &value, sizeof(value));
    }
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override {
        if (!CheckAddr(vaddr, "Write128")) return;
        std::memcpy(reinterpret_cast<void*>(vaddr), &value, sizeof(value));
    }

    bool MemoryWriteExclusive8(Dynarmic::A64::VAddr vaddr, uint8_t value, uint8_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl8")) return false;
        auto* p = reinterpret_cast<volatile char*>(vaddr);
        return _InterlockedCompareExchange8(p, static_cast<char>(value), static_cast<char>(expected)) == static_cast<char>(expected);
    }
    bool MemoryWriteExclusive16(Dynarmic::A64::VAddr vaddr, uint16_t value, uint16_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl16")) return false;
        auto* p = reinterpret_cast<volatile short*>(vaddr);
        return _InterlockedCompareExchange16(p, static_cast<short>(value), static_cast<short>(expected)) == static_cast<short>(expected);
    }
    bool MemoryWriteExclusive32(Dynarmic::A64::VAddr vaddr, uint32_t value, uint32_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl32")) return false;
        auto* p = reinterpret_cast<volatile long*>(vaddr);
        return _InterlockedCompareExchange(p, static_cast<long>(value), static_cast<long>(expected)) == static_cast<long>(expected);
    }
    bool MemoryWriteExclusive64(Dynarmic::A64::VAddr vaddr, uint64_t value, uint64_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl64")) return false;
        auto* p = reinterpret_cast<volatile long long*>(vaddr);
        return _InterlockedCompareExchange64(p, static_cast<long long>(value), static_cast<long long>(expected)) == static_cast<long long>(expected);
    }
    bool MemoryWriteExclusive128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) override {
        if (!CheckAddr(vaddr, "WriteExcl128")) return false;
        long long comparand[2] = {static_cast<long long>(expected[0]), static_cast<long long>(expected[1])};
        return _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(vaddr),
                                              static_cast<long long>(value[1]),
                                              static_cast<long long>(value[0]),
                                              comparand) != 0;
    }

    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override {
        std::fprintf(stderr, "[CPU FATAL] InterpreterFallback at PC=0x%016llx count=%zu\n",
                     static_cast<unsigned long long>(pc), num_instructions);
        std::abort();
    }

    void CallSVC(uint32_t swi) override {
        runtime->DispatchSvc(swi, jit, *tpidr_ptr);
    }

    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) override {
        if (exception == Dynarmic::A64::Exception::Yield ||
            exception == Dynarmic::A64::Exception::SendEvent ||
            exception == Dynarmic::A64::Exception::SendEventLocal ||
            exception == Dynarmic::A64::Exception::WaitForEvent) {
            return;
        }
        std::fprintf(stderr, "[CPU EXCEPTION] pc=0x%016llx ex=%d LR=0x%016llx\n",
                     static_cast<unsigned long long>(pc),
                     static_cast<int>(exception),
                     static_cast<unsigned long long>(jit->GetRegister(30)));
        std::fflush(stderr);
        if (runtime->IsFaultFatal()) {
            std::abort();
        }
        jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }

    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000000ULL; }
    uint64_t GetCNTPCT() override {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return static_cast<uint64_t>(counter.QuadPart);
    }
};

// ---- ARMv7 (A32) CP15 Coprocessor (TLS TPIDRURO/TPIDRURW + cache/barrier no-ops) ----
struct Arm32Cp15 final : Dynarmic::A32::Coprocessor {
    uint32_t* tpidruro = nullptr;
    uint32_t tpidrurw = 0;

    explicit Arm32Cp15(uint32_t* tls_ptr) : tpidruro(tls_ptr) {}

    static uint64_t NoopCb(void*, uint32_t, uint32_t) { return 0; }

    std::optional<Callback> CompileInternalOperation(bool, unsigned, Dynarmic::A32::CoprocReg,
                                                     Dynarmic::A32::CoprocReg, Dynarmic::A32::CoprocReg,
                                                     unsigned) override {
        return Callback{&NoopCb, std::nullopt};
    }

    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, Dynarmic::A32::CoprocReg CRn,
                                               Dynarmic::A32::CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == Dynarmic::A32::CoprocReg::C13 && CRm == Dynarmic::A32::CoprocReg::C0 && opc2 == 2) {
            return &tpidrurw;
        }
        // DMB/DSB/ISB CP15 barrier encodings (CRn == C7)
        if (!two && opc1 == 0 && CRn == Dynarmic::A32::CoprocReg::C7) {
            return Callback{&NoopCb, std::nullopt};
        }
        return Callback{&NoopCb, std::nullopt};
    }

    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
        return Callback{&NoopCb, std::nullopt};
    }

    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, Dynarmic::A32::CoprocReg CRn,
                                              Dynarmic::A32::CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == Dynarmic::A32::CoprocReg::C13 && CRm == Dynarmic::A32::CoprocReg::C0) {
            if (opc2 == 3) return tpidruro; // TPIDRURO (Android Bionic TLS)
            if (opc2 == 2) return &tpidrurw; // TPIDRURW
        }
        return Callback{&NoopCb, std::nullopt};
    }

    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
        return Callback{&NoopCb, std::nullopt};
    }

    std::optional<Callback> CompileLoadWords(bool, bool, Dynarmic::A32::CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }

    std::optional<Callback> CompileStoreWords(bool, bool, Dynarmic::A32::CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }
};

// ---- ARMv7 (A32) Dynarmic Callbacks ----
struct GuestCallbacks32 final : Dynarmic::A32::UserCallbacks {
    CpuRuntime* runtime = nullptr;
    Dynarmic::A32::Jit* jit = nullptr;
    uint32_t* tpidr_ptr = nullptr;

    bool CheckAddr(Dynarmic::A32::VAddr vaddr, const char* op) {
        if (vaddr < 0x10000u) {
            const auto& r = jit->Regs();
            std::fprintf(stderr,
                         "[CPU32 FAULT] %s invalid addr=0x%08x PC=0x%08x LR=0x%08x SP=0x%08x CPSR=0x%08x\n"
                         "  R0=0x%08x R1=0x%08x R2=0x%08x R3=0x%08x (last_svc=%s)\n",
                         op, vaddr, r[15], r[14], r[13], jit->Cpsr(),
                         r[0], r[1], r[2], r[3], CpuRuntime::LastSvcName());
            std::fflush(stderr);
            if (runtime->IsFaultFatal()) {
                std::abort();
            }
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
            return false;
        }
        return true;
    }

    bool IsReadOnlyMemory(Dynarmic::A32::VAddr vaddr) override {
        return runtime->IsReadOnlyAddr(static_cast<uint64_t>(vaddr));
    }

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A32::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "ReadCode")) return std::nullopt;
        uint32_t val = 0;
        std::memcpy(&val, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), sizeof(val));
        return val;
    }

    uint8_t MemoryRead8(Dynarmic::A32::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read8")) return 0;
        uint8_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), sizeof(v));
        return v;
    }
    uint16_t MemoryRead16(Dynarmic::A32::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read16")) return 0;
        uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), sizeof(v));
        return v;
    }
    uint32_t MemoryRead32(Dynarmic::A32::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read32")) return 0;
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), sizeof(v));
        return v;
    }
    uint64_t MemoryRead64(Dynarmic::A32::VAddr vaddr) override {
        if (!CheckAddr(vaddr, "Read64")) return 0;
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), sizeof(v));
        return v;
    }

    void MemoryWrite8(Dynarmic::A32::VAddr vaddr, uint8_t value) override {
        if (!CheckAddr(vaddr, "Write8")) return;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite16(Dynarmic::A32::VAddr vaddr, uint16_t value) override {
        if (!CheckAddr(vaddr, "Write16")) return;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite32(Dynarmic::A32::VAddr vaddr, uint32_t value) override {
        if (!CheckAddr(vaddr, "Write32")) return;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite64(Dynarmic::A32::VAddr vaddr, uint64_t value) override {
        if (!CheckAddr(vaddr, "Write64")) return;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, sizeof(value));
    }

    bool MemoryWriteExclusive8(Dynarmic::A32::VAddr vaddr, uint8_t value, uint8_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl8")) return false;
        auto* p = reinterpret_cast<volatile char*>(static_cast<uintptr_t>(vaddr));
        return _InterlockedCompareExchange8(p, static_cast<char>(value), static_cast<char>(expected)) == static_cast<char>(expected);
    }
    bool MemoryWriteExclusive16(Dynarmic::A32::VAddr vaddr, uint16_t value, uint16_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl16")) return false;
        auto* p = reinterpret_cast<volatile short*>(static_cast<uintptr_t>(vaddr));
        return _InterlockedCompareExchange16(p, static_cast<short>(value), static_cast<short>(expected)) == static_cast<short>(expected);
    }
    bool MemoryWriteExclusive32(Dynarmic::A32::VAddr vaddr, uint32_t value, uint32_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl32")) return false;
        auto* p = reinterpret_cast<volatile long*>(static_cast<uintptr_t>(vaddr));
        return _InterlockedCompareExchange(p, static_cast<long>(value), static_cast<long>(expected)) == static_cast<long>(expected);
    }
    bool MemoryWriteExclusive64(Dynarmic::A32::VAddr vaddr, uint64_t value, uint64_t expected) override {
        if (!CheckAddr(vaddr, "WriteExcl64")) return false;
        auto* p = reinterpret_cast<volatile long long*>(static_cast<uintptr_t>(vaddr));
        return _InterlockedCompareExchange64(p, static_cast<long long>(value), static_cast<long long>(expected)) == static_cast<long long>(expected);
    }

    void InterpreterFallback(Dynarmic::A32::VAddr pc, size_t num_instructions) override {
        std::fprintf(stderr, "[CPU32 FATAL] InterpreterFallback at PC=0x%08x count=%zu CPSR=0x%08x\n",
                     pc, num_instructions, jit->Cpsr());
        std::abort();
    }

    void CallSVC(uint32_t swi) override {
        runtime->DispatchSvc32(swi, jit, static_cast<uint64_t>(*tpidr_ptr));
    }

    void ExceptionRaised(Dynarmic::A32::VAddr pc, Dynarmic::A32::Exception exception) override {
        using Ex = Dynarmic::A32::Exception;
        if (exception == Ex::Yield || exception == Ex::SendEvent ||
            exception == Ex::SendEventLocal || exception == Ex::WaitForEvent ||
            exception == Ex::WaitForInterrupt ||
            exception == Ex::PreloadData || exception == Ex::PreloadDataWithIntentToWrite ||
            exception == Ex::PreloadInstruction) {
            return;
        }
        std::fprintf(stderr, "[CPU32 EXCEPTION] pc=0x%08x ex=%d LR=0x%08x CPSR=0x%08x\n",
                     pc, static_cast<int>(exception), jit->Regs()[14], jit->Cpsr());
        std::fflush(stderr);
        if (runtime->IsFaultFatal()) {
            std::abort();
        }
        jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }

    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000000ULL; }
};

} // namespace

struct CpuRuntime::ProcIdPool {
    std::mutex mtx;
    std::array<bool, kMaxProcessorIds> in_use{};
    size_t next_hint = 0;

    size_t Acquire() {
        std::lock_guard<std::mutex> lk(mtx);
        for (size_t i = 0; i < in_use.size(); ++i) {
            size_t idx = (next_hint + i) % in_use.size();
            if (!in_use[idx]) {
                in_use[idx] = true;
                next_hint = (idx + 1) % in_use.size();
                return idx;
            }
        }
        size_t idx = next_hint % in_use.size();
        next_hint = (idx + 1) % in_use.size();
        return idx;
    }

    void Release(size_t id) {
        std::lock_guard<std::mutex> lk(mtx);
        if (id < in_use.size()) in_use[id] = false;
    }
};

namespace {

struct JitSlot {
    std::shared_ptr<CpuRuntime::ProcIdPool> proc_pool;
    size_t proc_id = kMaxProcessorIds;
    std::unique_ptr<GuestCallbacks> cb;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
    std::unique_ptr<GuestCallbacks32> cb32;
    std::shared_ptr<Arm32Cp15> cp15;
    std::unique_ptr<Dynarmic::A32::Jit> jit32;

    ~JitSlot() {
        jit.reset();
        jit32.reset();
        if (proc_pool && proc_id < kMaxProcessorIds) {
            proc_pool->Release(proc_id);
        }
    }
};

std::mutex g_svc_mutex;

} // namespace

struct CpuRuntime::Arena32 {
    Low4GbArena impl;
};

// ---- CpuContext helpers ----
uint64_t CpuContext::GetX(int idx) const {
    if (arch == GuestArch::Arm32) {
        if (idx < 4) return static_cast<uint64_t>(jit32->Regs()[static_cast<size_t>(idx)]);
        return static_cast<uint64_t>(ReadStackU32Raw(static_cast<size_t>(idx - 4)));
    }
    return jit->GetRegister(static_cast<size_t>(idx));
}
void CpuContext::SetX(int idx, uint64_t val) {
    if (arch == GuestArch::Arm32) {
        if (idx < 16) jit32->Regs()[static_cast<size_t>(idx)] = static_cast<uint32_t>(val);
        return;
    }
    jit->SetRegister(static_cast<size_t>(idx), val);
}
void CpuContext::SetU64Ret(uint64_t val) {
    if (arch == GuestArch::Arm32) {
        jit32->Regs()[0] = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
        jit32->Regs()[1] = static_cast<uint32_t>(val >> 32);
        return;
    }
    jit->SetRegister(0, val);
}

double CpuContext::GetD(int idx) const {
    if (arch == GuestArch::Arm32) {
        // Softfp pure-double argument idx lives in aligned GPR/stack pair (2*idx, 2*idx+1).
        uint32_t lo = static_cast<uint32_t>(GetX(idx * 2));
        uint32_t hi = static_cast<uint32_t>(GetX(idx * 2 + 1));
        uint64_t bits = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    }
    auto v = jit->GetVector(static_cast<size_t>(idx));
    double d = 0.0;
    std::memcpy(&d, &v[0], sizeof(d));
    return d;
}
void CpuContext::SetD(int idx, double val) {
    if (arch == GuestArch::Arm32) {
        uint64_t bits = 0;
        std::memcpy(&bits, &val, sizeof(val));
        if (idx == 0) {
            jit32->Regs()[0] = static_cast<uint32_t>(bits & 0xFFFFFFFFULL);
            jit32->Regs()[1] = static_cast<uint32_t>(bits >> 32);
        }
        return;
    }
    Dynarmic::A64::Vector v{0, 0};
    std::memcpy(&v[0], &val, sizeof(val));
    jit->SetVector(static_cast<size_t>(idx), v);
}
float CpuContext::GetS(int idx) const {
    if (arch == GuestArch::Arm32) {
        uint32_t bits = static_cast<uint32_t>(GetX(idx));
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }
    auto v = jit->GetVector(static_cast<size_t>(idx));
    float f = 0.0f;
    std::memcpy(&f, &v[0], sizeof(f));
    return f;
}
void CpuContext::SetS(int idx, float val) {
    if (arch == GuestArch::Arm32) {
        uint32_t bits = 0;
        std::memcpy(&bits, &val, sizeof(val));
        if (idx == 0) {
            jit32->Regs()[0] = bits;
        }
        return;
    }
    Dynarmic::A64::Vector v{0, 0};
    std::memcpy(&v[0], &val, sizeof(val));
    jit->SetVector(static_cast<size_t>(idx), v);
}
uint64_t CpuContext::GetSP() const {
    return (arch == GuestArch::Arm32) ? static_cast<uint64_t>(jit32->Regs()[13]) : jit->GetSP();
}
void CpuContext::SetSP(uint64_t sp) {
    if (arch == GuestArch::Arm32) jit32->Regs()[13] = static_cast<uint32_t>(sp);
    else jit->SetSP(sp);
}
uint64_t CpuContext::GetPC() const {
    return (arch == GuestArch::Arm32) ? static_cast<uint64_t>(jit32->Regs()[15]) : jit->GetPC();
}
void CpuContext::SetPC(uint64_t pc) {
    if (arch == GuestArch::Arm32) jit32->Regs()[15] = static_cast<uint32_t>(pc);
    else jit->SetPC(pc);
}
uint64_t CpuContext::GetLR() const {
    return (arch == GuestArch::Arm32) ? static_cast<uint64_t>(jit32->Regs()[14]) : jit->GetRegister(30);
}
void CpuContext::SetLR(uint64_t lr) {
    if (arch == GuestArch::Arm32) jit32->Regs()[14] = static_cast<uint32_t>(lr);
    else jit->SetRegister(30, lr);
}

uint32_t CpuContext::ReadStackU32Raw(size_t word_idx) const {
    uint32_t val = 0;
    uintptr_t sp = static_cast<uintptr_t>(GetSP());
    std::memcpy(&val, reinterpret_cast<const void*>(sp + word_idx * 4), sizeof(val));
    return val;
}

uint64_t CpuContext::ReadStackU64(size_t slot) const {
    if (arch == GuestArch::Arm32) {
        // Matches 8th+ argument numbering on A64 (args 0..3 in R0..R3, 4..7 at SP+0..12, 8+ at SP+16+).
        return static_cast<uint64_t>(ReadStackU32Raw(4 + slot));
    }
    uint64_t val = 0;
    std::memcpy(&val, reinterpret_cast<const void*>(jit->GetSP() + slot * 8), sizeof(val));
    return val;
}

uint64_t CpuContext::ReadPtr(uint64_t addr) const {
    if (!addr) return 0;
    if (arch == GuestArch::Arm32) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof(v));
        return static_cast<uint64_t>(v);
    }
    uint64_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof(v));
    return v;
}

void CpuContext::WritePtr(uint64_t addr, uint64_t val) const {
    if (!addr) return;
    if (arch == GuestArch::Arm32) {
        uint32_t v = static_cast<uint32_t>(val);
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, sizeof(v));
        return;
    }
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &val, sizeof(val));
}

void CpuContext::HaltExecution() {
    if (arch == GuestArch::Arm32) {
        if (jit32) jit32->HaltExecution();
    } else if (jit) {
        jit->HaltExecution();
    }
}

// ---- CpuContext::ArgCursor (dual AAPCS64 / AAPCS32 softfp) ----
uint32_t CpuContext::ArgCursor::NextU32() {
    if (ctx->IsArm32()) {
        return static_cast<uint32_t>(ctx->GetX(gp++));
    }
    if (gp < 8) return static_cast<uint32_t>(ctx->GetX(gp++));
    return static_cast<uint32_t>(ctx->ReadStackU64(a64_stk++));
}

uint64_t CpuContext::ArgCursor::NextPtr() {
    if (ctx->IsArm32()) {
        return static_cast<uint64_t>(static_cast<uint32_t>(ctx->GetX(gp++)));
    }
    if (gp < 8) return ctx->GetX(gp++);
    return ctx->ReadStackU64(a64_stk++);
}

uint64_t CpuContext::ArgCursor::NextU64() {
    if (ctx->IsArm32()) {
        if (gp & 1) ++gp; // AAPCS32 8-byte alignment for 64-bit args
        uint32_t lo = static_cast<uint32_t>(ctx->GetX(gp++));
        uint32_t hi = static_cast<uint32_t>(ctx->GetX(gp++));
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    if (gp < 8) return ctx->GetX(gp++);
    return ctx->ReadStackU64(a64_stk++);
}

float CpuContext::ArgCursor::NextF32() {
    if (ctx->IsArm32()) {
        uint32_t bits = static_cast<uint32_t>(ctx->GetX(gp++));
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }
    if (fp < 8) return ctx->GetS(fp++);
    uint64_t raw = ctx->ReadStackU64(a64_stk++);
    float f = 0.0f;
    std::memcpy(&f, &raw, sizeof(f));
    return f;
}

double CpuContext::ArgCursor::NextF64() {
    if (ctx->IsArm32()) {
        if (gp & 1) ++gp; // AAPCS32 8-byte alignment for double args
        uint32_t lo = static_cast<uint32_t>(ctx->GetX(gp++));
        uint32_t hi = static_cast<uint32_t>(ctx->GetX(gp++));
        uint64_t bits = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    }
    if (fp < 8) return ctx->GetD(fp++);
    uint64_t raw = ctx->ReadStackU64(a64_stk++);
    double d = 0.0;
    std::memcpy(&d, &raw, sizeof(d));
    return d;
}

// ---- ThreadState ----
struct CpuRuntime::ThreadState {
    CpuRuntime* owner = nullptr;
    std::shared_ptr<std::atomic<bool>> owner_alive;
    bool owner_arm32 = false;
    uint8_t* stack_base = nullptr;
    uint64_t initial_sp = 0;
    uint8_t* tls_block = nullptr;
    uint64_t tls_addr = 0;
    uint32_t tls_addr32 = 0;
    size_t active_depth = 0;
    std::vector<std::unique_ptr<JitSlot>> slots;

    ~ThreadState() {
        slots.clear();
        if (owner && owner_alive && owner_alive->load(std::memory_order_acquire)) {
            if (stack_base) owner->FreeVirtual(stack_base);
            if (tls_block) owner->FreeVirtual(tls_block);
        } else if (!owner_arm32) {
            if (stack_base) VirtualFree(stack_base, 0, MEM_RELEASE);
            if (tls_block) VirtualFree(tls_block, 0, MEM_RELEASE);
        }
        stack_base = nullptr;
        tls_block = nullptr;
    }
};

namespace {
thread_local std::unique_ptr<CpuRuntime::ThreadState> tls_thread_state;
} // namespace

CpuRuntime::CpuRuntime(GuestArch arch)
    : arch_(arch),
      proc_ids_(std::make_shared<ProcIdPool>()),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
    if (arch_ == GuestArch::Arm32) {
        arena32_ = std::make_unique<Arena32>();
    }

    trampoline_capacity_ = 64 * 1024;
    trampoline_page_ = static_cast<uint8_t*>(AllocVirtual(trampoline_capacity_));
    code_stub_capacity_ = 64 * 1024;
    code_stub_page_ = static_cast<uint8_t*>(AllocVirtual(code_stub_capacity_));
    if (!trampoline_page_ || !code_stub_page_) {
        std::fprintf(stderr, "[CPU FATAL] AllocVirtual trampoline/code_stub failed\n");
        std::abort();
    }

    // Slot 0: sentinel return stub (Arm64: SVC #0xFFFF; RET | Arm32: SVC #0xFFFF; BX LR)
    auto* stub0 = reinterpret_cast<uint32_t*>(trampoline_page_);
    if (arch_ == GuestArch::Arm32) {
        stub0[0] = 0xEF000000u | (kSentinelReturnSvc & 0x00FFFFFFu); // svc #0xFFFF
        stub0[1] = 0xE12FFF1Eu;                                      // bx lr
    } else {
        stub0[0] = 0xD4000001u | (kSentinelReturnSvc << 5);
        stub0[1] = 0xD65F03C0u;
    }
    sentinel_stub_addr_ = reinterpret_cast<uint64_t>(trampoline_page_);

    // Pre-allocate fixed capacity matching trampoline_capacity_ / 8 so DispatchSvc reads lock-free.
    svc_table_.resize(trampoline_capacity_ / 8);
    exclusive_monitor_ = std::make_unique<Dynarmic::ExclusiveMonitor>(kMaxProcessorIds);
}

CpuRuntime::~CpuRuntime() {
    if (tls_thread_state && tls_thread_state->owner == this) {
        tls_thread_state.reset();
    }
    if (alive_) alive_->store(false, std::memory_order_release);
    if (trampoline_page_) {
        FreeVirtual(trampoline_page_);
        trampoline_page_ = nullptr;
    }
    if (code_stub_page_) {
        FreeVirtual(code_stub_page_);
        code_stub_page_ = nullptr;
    }
    arena32_.reset();
}

void* CpuRuntime::AllocVirtual(size_t bytes) {
    if (arena32_) {
        return arena32_->impl.AllocVirtual(bytes);
    }
    return VirtualAlloc(nullptr, bytes ? bytes : 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

void CpuRuntime::FreeVirtual(void* ptr) {
    if (!ptr) return;
    if (arena32_) {
        arena32_->impl.FreeVirtual(ptr);
        return;
    }
    VirtualFree(ptr, 0, MEM_RELEASE);
}

void* CpuRuntime::AllocGuestMem(size_t bytes, size_t align) {
    if (arena32_) {
        return arena32_->impl.AllocMem(bytes, align);
    }
    size_t req = bytes ? bytes : 1;
    if (align <= 16) return std::malloc(req);
    size_t a = 16;
    while (a < align && a < (1ULL << 24)) a <<= 1;
    void* p = _aligned_malloc(req, a);
    if (p) {
        std::lock_guard<std::mutex> lk(aligned_mtx64_);
        aligned_allocs64_[p] = a;
        aligned_count64_.store(aligned_allocs64_.size(), std::memory_order_release);
    }
    return p;
}

void* CpuRuntime::ReallocGuestMem(void* ptr, size_t new_bytes) {
    if (arena32_) {
        return arena32_->impl.ReallocMem(ptr, new_bytes);
    }
    if (!ptr) return std::malloc(new_bytes ? new_bytes : 1);
    if (aligned_count64_.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lk(aligned_mtx64_);
        auto it = aligned_allocs64_.find(ptr);
        if (it != aligned_allocs64_.end()) {
            size_t a = it->second;
            if (new_bytes == 0) {
                aligned_allocs64_.erase(it);
                aligned_count64_.store(aligned_allocs64_.size(), std::memory_order_release);
                _aligned_free(ptr);
                return nullptr;
            }
            void* np = _aligned_realloc(ptr, new_bytes, a);
            if (np && np != ptr) {
                aligned_allocs64_.erase(it);
                aligned_allocs64_[np] = a;
            }
            return np;
        }
    }
    return std::realloc(ptr, new_bytes);
}

void CpuRuntime::FreeGuestMem(void* ptr) {
    if (!ptr) return;
    if (arena32_) {
        arena32_->impl.FreeMem(ptr);
        return;
    }
    if (aligned_count64_.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lk(aligned_mtx64_);
        auto it = aligned_allocs64_.find(ptr);
        if (it != aligned_allocs64_.end()) {
            aligned_allocs64_.erase(it);
            aligned_count64_.store(aligned_allocs64_.size(), std::memory_order_release);
            _aligned_free(ptr);
            return;
        }
    }
    std::free(ptr);
}

uint64_t CpuRuntime::InternGuestString(const char* s) {
    if (!s) return 0;
    if (arena32_) {
        return arena32_->impl.InternString(s);
    }
    return reinterpret_cast<uint64_t>(s);
}

uint64_t CpuRuntime::ReadGuestPtr(uint64_t addr) const {
    if (!addr) return 0;
    if (arch_ == GuestArch::Arm32) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof(v));
        return static_cast<uint64_t>(v);
    }
    uint64_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof(v));
    return v;
}

void CpuRuntime::WriteGuestPtr(uint64_t addr, uint64_t val) const {
    if (!addr) return;
    if (arch_ == GuestArch::Arm32) {
        uint32_t v = static_cast<uint32_t>(val);
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, sizeof(v));
        return;
    }
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &val, sizeof(val));
}

void CpuRuntime::AddReadOnlyRange(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return;
    ro_ranges_.emplace_back(lo, hi);
}

bool CpuRuntime::IsReadOnlyAddr(uint64_t addr) const {
    for (const auto& r : ro_ranges_) {
        if (addr >= r.first && addr < r.second) return true;
    }
    return false;
}

uint64_t CpuRuntime::AllocateCodeStub(const std::vector<uint32_t>& insns) {
    std::lock_guard<std::mutex> lock(g_svc_mutex);
    size_t bytes = insns.size() * sizeof(uint32_t);
    size_t aligned = (code_stub_used_ + 15) & ~size_t{15};
    if (aligned + bytes > code_stub_capacity_) {
        std::fprintf(stderr, "[CPU FATAL] Code stub page exhausted!\n");
        std::abort();
    }
    uint8_t* dst = code_stub_page_ + aligned;
    std::memcpy(dst, insns.data(), bytes);
    code_stub_used_ = aligned + bytes;
    return reinterpret_cast<uint64_t>(dst);
}

uint64_t CpuRuntime::AllocateSvcStub(const std::string& debug_name, SvcHandlerFn handler) {
    std::lock_guard<std::mutex> lock(g_svc_mutex);
    const size_t max_stubs = trampoline_capacity_ / 8;
    if (next_svc_id_ >= max_stubs || next_svc_id_ >= kSentinelReturnSvc) {
        std::fprintf(stderr, "[CPU FATAL] SVC trampoline table exhausted!\n");
        std::abort();
    }
    uint32_t id = next_svc_id_++;
    uint8_t* addr = trampoline_page_ + static_cast<size_t>(id) * 8;
    auto* words = reinterpret_cast<uint32_t*>(addr);
    if (arch_ == GuestArch::Arm32) {
        words[0] = 0xEF000000u | (id & 0x00FFFFFFu); // svc #id
        words[1] = 0xE12FFF1Eu;                      // bx lr
    } else {
        words[0] = 0xD4000001u | (id << 5); // svc #id
        words[1] = 0xD65F03C0u;             // ret
    }
    svc_table_[id].name = debug_name;
    svc_table_[id].handler = std::move(handler);
    svc_table_[id].prof_calls = 0;
    svc_table_[id].prof_ns = 0;
    return reinterpret_cast<uint64_t>(addr);
}

bool CpuRuntime::InstallFunctionEntryProbe(uint64_t fn_va,
                                           const std::string& debug_name,
                                           std::function<bool(CpuContext&)> on_enter) {
    if (!fn_va || !on_enter) return false;
    if (arch_ == GuestArch::Arm32 && (fn_va & 1ULL) != 0) return false; // Thumb-2 not probed

    const uint32_t orig_insn = *reinterpret_cast<const uint32_t*>(fn_va);
    if (arch_ == GuestArch::Arm32) {
        const bool safe_a32 =
            ((orig_insn & 0xFFFF0000u) == 0xE92D0000u) || // stmdb sp!, {...}
            ((orig_insn & 0xFFFFF000u) == 0xE24DD000u) || // sub sp, sp, #imm
            ((orig_insn & 0xFFF00000u) == 0xE3000000u && ((orig_insn >> 12) & 0xFu) != 15u) || // movw rN, #imm
            (orig_insn == 0xE52DE004u);                   // str lr, [sp, #-4]!
        if (!safe_a32) return false;
    } else {
        const bool safe_a64 =
            ((orig_insn & 0xFFC003FFu) == 0xD10003FFu) || // sub sp, sp, #imm
            ((orig_insn & 0x7FC003E0u) == 0x298003E0u) || // stp ..., [sp, #-imm]!
            ((orig_insn & 0x7FC003E0u) == 0x290003E0u) || // stp ..., [sp, #imm]
            ((orig_insn & 0xFFE00FE0u) == 0xF8000FE0u);   // str ..., [sp, #-imm]!
        if (!safe_a64) return false;
    }

    uint64_t tramp_va = 0;
    uint64_t ret_stub_va = 0;
    if (arch_ == GuestArch::Arm32) {
        const uint32_t resume32 = static_cast<uint32_t>(fn_va + 4ULL);
        tramp_va = AllocateCodeStub({
            orig_insn,
            0xE51FF004u, // ldr pc, [pc, #-4]
            resume32,
        });
        ret_stub_va = AllocateCodeStub({0xE12FFF1Eu}); // bx lr (handles ARM/Thumb caller)
    } else {
        const uint64_t resume64 = fn_va + 4ULL;
        tramp_va = AllocateCodeStub({
            orig_insn,
            0x58000070u, // ldr x16, [pc, #12]
            0xD61F0200u, // br x16
            0xD503201Fu, // nop (8-byte aligns literal)
            static_cast<uint32_t>(resume64 & 0xFFFFFFFFULL),
            static_cast<uint32_t>(resume64 >> 32),
        });
    }

    const bool is_arm32 = (arch_ == GuestArch::Arm32);
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(g_svc_mutex);
        const size_t max_stubs = trampoline_capacity_ / 8;
        if (next_svc_id_ >= max_stubs || next_svc_id_ >= kSentinelReturnSvc) {
            return false;
        }
        id = next_svc_id_++;
        svc_table_[id].name = debug_name;
        svc_table_[id].handler = [cb = std::move(on_enter), tramp_va, ret_stub_va, is_arm32](CpuContext& c) {
            if (cb(c)) {
                c.SetPC(tramp_va);
            } else if (is_arm32) {
                c.SetPC(ret_stub_va);
            } else {
                c.SetPC(c.GetLR());
            }
        };
        svc_table_[id].prof_calls = 0;
        svc_table_[id].prof_ns = 0;
    }

    const uint32_t svc_insn = is_arm32
        ? (0xEF000000u | (id & 0x00FFFFFFu))
        : (0xD4000001u | (id << 5));
    *reinterpret_cast<uint32_t*>(fn_va) = svc_insn;
    InvalidateCodeRange(fn_va, 4);
    return true;
}

CpuRuntime::ThreadState& CpuRuntime::GetOrCreateThreadState() {
    if (!tls_thread_state || tls_thread_state->owner != this) {
        auto st = std::make_unique<ThreadState>();
        st->owner = this;
        st->owner_alive = alive_;
        st->owner_arm32 = (arch_ == GuestArch::Arm32);
        const size_t stack_sz = (arch_ == GuestArch::Arm32) ? kGuestStackSize32 : kGuestStackSize64;
        st->stack_base = static_cast<uint8_t*>(AllocVirtual(stack_sz));
        st->initial_sp = (reinterpret_cast<uint64_t>(st->stack_base) + stack_sz - 0x100) & ~15ULL;

        st->tls_block = static_cast<uint8_t*>(AllocVirtual(kTlsBlockSize));
        st->tls_addr = reinterpret_cast<uint64_t>(st->tls_block);
        st->tls_addr32 = static_cast<uint32_t>(st->tls_addr);

        uint64_t canary = 0;
        BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&canary), sizeof(canary), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        canary = (canary & ~0xFFULL) | 0x52523300ULL;
        if (canary == 0) canary = 0x52523343414E4100ULL;

        if (arch_ == GuestArch::Arm32) {
            // Bionic ARM32 TLS slots (32-bit pointers):
            // +0x00: self, +0x04: pthread_internal_t*, +0x08: errno ptr, +0x14: canary
            uint32_t self32 = st->tls_addr32;
            uint32_t errno_ptr32 = st->tls_addr32 + static_cast<uint32_t>(kArm32ErrnoOffset);
            uint32_t canary32 = static_cast<uint32_t>(canary);
            std::memcpy(st->tls_block + 0x00, &self32, 4);
            std::memcpy(st->tls_block + 0x04, &self32, 4);
            std::memcpy(st->tls_block + 0x08, &errno_ptr32, 4);
            std::memcpy(st->tls_block + 0x14, &canary32, 4);
        } else {
            // Bionic AArch64 TLS slots:
            // +0x08: pthread_internal_t* self, +0x28: __stack_chk_guard
            std::memcpy(st->tls_block + 0x08, &st->tls_addr, sizeof(uint64_t));
            std::memcpy(st->tls_block + kStackCanaryOffset, &canary, sizeof(uint64_t));
        }

        tls_thread_state = std::move(st);
    }
    return *tls_thread_state;
}

void CpuRuntime::EnsureThreadInit() {
    (void)GetOrCreateThreadState();
}

uint64_t CpuRuntime::CurrentThreadTpidr() const {
    if (tls_thread_state && tls_thread_state->owner == this) {
        return tls_thread_state->tls_addr;
    }
    return 0;
}

int* CpuRuntime::CurrentThreadErrnoPtr() {
    if (arch_ == GuestArch::Arm32) {
        ThreadState& st = GetOrCreateThreadState();
        return reinterpret_cast<int*>(st.tls_block + kArm32ErrnoOffset);
    }
    return &tls_host_errno_fallback;
}

uint64_t CpuRuntime::CallGuestA64(uint64_t addr,
                                  const uint64_t* gp_args, size_t n_gp,
                                  const uint64_t* fp_bits, size_t n_fp,
                                  const uint64_t* stack_args, size_t n_stack) {
    ThreadState& st = GetOrCreateThreadState();
    const size_t depth = st.active_depth;

    if (depth >= st.slots.size()) {
        auto slot = std::make_unique<JitSlot>();
        slot->proc_pool = proc_ids_;
        slot->proc_id = proc_ids_->Acquire();
        slot->cb = std::make_unique<GuestCallbacks>();
        slot->cb->runtime = this;
        slot->cb->tpidr_ptr = &st.tls_addr;

        Dynarmic::A64::UserConfig cfg;
        cfg.callbacks = slot->cb.get();
        cfg.processor_id = slot->proc_id;
        cfg.global_monitor = exclusive_monitor_.get();
        cfg.tpidr_el0 = &st.tls_addr;
        cfg.tpidrro_el0 = &st.tls_addr;
        cfg.enable_cycle_counting = false;
        cfg.wall_clock_cntpct = true;
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        cfg.cntfrq_el0 = static_cast<uint32_t>(freq.QuadPart);
        cfg.code_cache_size = (depth == 0) ? (128 * 1024 * 1024) : (16 * 1024 * 1024);
        cfg.fastmem_pointer = static_cast<uintptr_t>(0);
        cfg.fastmem_address_space_bits = 64;
        cfg.silently_mirror_fastmem = false;
        cfg.recompile_on_fastmem_failure = true;
        cfg.fastmem_exclusive_access = true;
        cfg.recompile_on_exclusive_fastmem_failure = true;
        cfg.unsafe_optimizations = true;
        cfg.optimizations = Dynarmic::all_safe_optimizations |
                            Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN |
                            Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue |
                            Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;

        slot->jit = std::make_unique<Dynarmic::A64::Jit>(cfg);
        slot->cb->jit = slot->jit.get();
        st.slots.push_back(std::move(slot));
    }

    JitSlot& slot = *st.slots[depth];
    uint64_t sp = (depth == 0) ? st.initial_sp
                               : ((st.slots[depth - 1]->jit->GetSP() - 32) & ~15ULL);
    if (n_stack > 0) {
        size_t bytes = AlignUpSize(n_stack * 8, 16);
        sp -= bytes;
        std::memcpy(reinterpret_cast<void*>(sp), stack_args, n_stack * 8);
    }

    slot.jit->ClearHalt();
    slot.jit->SetSP(sp);
    slot.jit->SetPC(addr);
    slot.jit->SetRegister(30, sentinel_stub_addr_);
    slot.jit->SetRegister(29, 0);

    for (size_t i = 0; i < std::min<size_t>(n_gp, 8); ++i) {
        slot.jit->SetRegister(i, gp_args[i]);
    }
    for (size_t i = 0; i < std::min<size_t>(n_fp, 8); ++i) {
        Dynarmic::A64::Vector vec{fp_bits[i], 0};
        slot.jit->SetVector(i, vec);
    }

    st.active_depth = depth + 1;
    auto& tls = tls_svc;
    CpuRuntime* prev_rt = tls.active_runtime;
    tls.active_runtime = this;

    slot.jit->Run();

    uint64_t ret = slot.jit->GetRegister(0);
    tls.active_runtime = prev_rt;
    st.active_depth = depth;
    return ret;
}

uint64_t CpuRuntime::CallGuestA32(uint64_t addr, const uint32_t* words, size_t n_words) {
    ThreadState& st = GetOrCreateThreadState();
    const size_t depth = st.active_depth;

    if (depth >= st.slots.size()) {
        auto slot = std::make_unique<JitSlot>();
        slot->proc_pool = proc_ids_;
        slot->proc_id = proc_ids_->Acquire();
        slot->cb32 = std::make_unique<GuestCallbacks32>();
        slot->cb32->runtime = this;
        slot->cb32->tpidr_ptr = &st.tls_addr32;
        slot->cp15 = std::make_shared<Arm32Cp15>(&st.tls_addr32);

        Dynarmic::A32::UserConfig cfg;
        cfg.callbacks = slot->cb32.get();
        cfg.processor_id = slot->proc_id;
        cfg.global_monitor = exclusive_monitor_.get();
        cfg.arch_version = Dynarmic::A32::ArchVersion::v8;
        cfg.enable_cycle_counting = false;
        cfg.always_little_endian = true;
        cfg.define_unpredictable_behaviour = true;
        cfg.coprocessors[15] = slot->cp15;
        cfg.code_cache_size = (depth == 0) ? (128 * 1024 * 1024) : (16 * 1024 * 1024);
        cfg.fastmem_pointer = static_cast<uintptr_t>(0);
        cfg.recompile_on_fastmem_failure = true;
        cfg.fastmem_exclusive_access = true;
        cfg.recompile_on_exclusive_fastmem_failure = true;
        cfg.unsafe_optimizations = true;
        cfg.optimizations = Dynarmic::all_safe_optimizations |
                            Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN |
                            Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue |
                            Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;

        slot->jit32 = std::make_unique<Dynarmic::A32::Jit>(cfg);
        slot->cb32->jit = slot->jit32.get();
        st.slots.push_back(std::move(slot));
    }

    JitSlot& slot = *st.slots[depth];
    uint32_t sp = (depth == 0) ? static_cast<uint32_t>(st.initial_sp)
                               : ((st.slots[depth - 1]->jit32->Regs()[13] - 32u) & ~7u);

    if (n_words > 4) {
        size_t extra = n_words - 4;
        uint32_t bytes = static_cast<uint32_t>(AlignUpSize(extra * 4, 8));
        sp -= bytes;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(sp)), words + 4, extra * 4);
    }

    slot.jit32->ClearHalt();
    auto& regs = slot.jit32->Regs();
    regs[0] = (n_words > 0) ? words[0] : 0;
    regs[1] = (n_words > 1) ? words[1] : 0;
    regs[2] = (n_words > 2) ? words[2] : 0;
    regs[3] = (n_words > 3) ? words[3] : 0;
    regs[11] = 0; // FP
    regs[13] = sp;
    regs[14] = static_cast<uint32_t>(sentinel_stub_addr_);
    regs[15] = static_cast<uint32_t>(addr & ~1ULL);
    const uint32_t cpsr = 0x00000010u | ((addr & 1ULL) ? 0x20u : 0u); // User mode + Thumb bit
    slot.jit32->SetCpsr(cpsr);
    slot.jit32->SetFpscr(0);

    st.active_depth = depth + 1;
    auto& tls = tls_svc;
    CpuRuntime* prev_rt = tls.active_runtime;
    tls.active_runtime = this;

    slot.jit32->Run();

    uint64_t ret = static_cast<uint64_t>(slot.jit32->Regs()[0]);
    tls.active_runtime = prev_rt;
    st.active_depth = depth;
    return ret;
}

uint64_t CpuRuntime::CallGuest(uint64_t addr, std::initializer_list<uint64_t> x_args) {
    if (arch_ == GuestArch::Arm32) {
        uint32_t words[16]{};
        size_t n = 0;
        for (uint64_t v : x_args) {
            if (n >= 16) break;
            words[n++] = static_cast<uint32_t>(v);
        }
        return CallGuestA32(addr, words, n);
    }
    uint64_t gp[8]{};
    uint64_t stk[8]{};
    size_t ng = 0, ns = 0;
    for (uint64_t v : x_args) {
        if (ng < 8) gp[ng++] = v;
        else if (ns < 8) stk[ns++] = v;
    }
    return CallGuestA64(addr, gp, ng, nullptr, 0, stk, ns);
}

uint64_t CpuRuntime::CallGuestWithFloats(uint64_t addr,
                                         std::initializer_list<uint64_t> x_args,
                                         std::initializer_list<double> d_args) {
    if (arch_ == GuestArch::Arm32) {
        uint32_t words[24]{};
        size_t n = 0;
        for (uint64_t v : x_args) {
            if (n >= 24) break;
            words[n++] = static_cast<uint32_t>(v);
        }
        for (double d : d_args) {
            if (n & 1) ++n; // 8-byte alignment
            if (n + 2 > 24) break;
            uint64_t bits = 0;
            std::memcpy(&bits, &d, sizeof(d));
            words[n++] = static_cast<uint32_t>(bits & 0xFFFFFFFFULL);
            words[n++] = static_cast<uint32_t>(bits >> 32);
        }
        return CallGuestA32(addr, words, n);
    }
    uint64_t gp[8]{};
    uint64_t fp[8]{};
    size_t ng = 0, nf = 0;
    for (uint64_t v : x_args) {
        if (ng < 8) gp[ng++] = v;
    }
    for (double d : d_args) {
        if (nf < 8) {
            std::memcpy(&fp[nf++], &d, sizeof(d));
        }
    }
    return CallGuestA64(addr, gp, ng, fp, nf, nullptr, 0);
}

uint64_t CpuRuntime::CallGuestWithF32(uint64_t addr,
                                      std::initializer_list<uint64_t> x_args,
                                      std::initializer_list<float> s_args) {
    if (arch_ == GuestArch::Arm32) {
        uint32_t words[20]{};
        size_t n = 0;
        for (uint64_t v : x_args) {
            if (n >= 20) break;
            words[n++] = static_cast<uint32_t>(v);
        }
        for (float f : s_args) {
            if (n >= 20) break;
            uint32_t bits = 0;
            std::memcpy(&bits, &f, sizeof(f));
            words[n++] = bits;
        }
        return CallGuestA32(addr, words, n);
    }
    uint64_t gp[8]{};
    uint64_t fp[8]{};
    size_t ng = 0, nf = 0;
    for (uint64_t v : x_args) {
        if (ng < 8) gp[ng++] = v;
    }
    for (float f : s_args) {
        if (nf < 8) {
            uint32_t bits = 0;
            std::memcpy(&bits, &f, sizeof(f));
            fp[nf++] = static_cast<uint64_t>(bits);
        }
    }
    return CallGuestA64(addr, gp, ng, fp, nf, nullptr, 0);
}

uint64_t CpuRuntime::CallGuestTyped(uint64_t addr, std::initializer_list<GuestCallArg> args) {
    if (arch_ == GuestArch::Arm32) {
        uint32_t words[24]{};
        size_t n = 0;
        for (const auto& a : args) {
            switch (a.kind) {
                case GuestCallArg::Kind::U32:
                case GuestCallArg::Kind::Ptr:
                    if (n < 24) words[n++] = static_cast<uint32_t>(a.u64);
                    break;
                case GuestCallArg::Kind::F32: {
                    uint32_t bits = 0;
                    std::memcpy(&bits, &a.f32, sizeof(bits));
                    if (n < 24) words[n++] = bits;
                    break;
                }
                case GuestCallArg::Kind::U64:
                    if (n & 1) ++n;
                    if (n + 2 <= 24) {
                        words[n++] = static_cast<uint32_t>(a.u64 & 0xFFFFFFFFULL);
                        words[n++] = static_cast<uint32_t>(a.u64 >> 32);
                    }
                    break;
                case GuestCallArg::Kind::F64: {
                    uint64_t bits = 0;
                    std::memcpy(&bits, &a.f64, sizeof(bits));
                    if (n & 1) ++n;
                    if (n + 2 <= 24) {
                        words[n++] = static_cast<uint32_t>(bits & 0xFFFFFFFFULL);
                        words[n++] = static_cast<uint32_t>(bits >> 32);
                    }
                    break;
                }
            }
        }
        return CallGuestA32(addr, words, n);
    }

    uint64_t gp[8]{};
    uint64_t fp[8]{};
    uint64_t stk[16]{};
    size_t ng = 0, nf = 0, ns = 0;
    for (const auto& a : args) {
        switch (a.kind) {
            case GuestCallArg::Kind::U32:
            case GuestCallArg::Kind::Ptr:
            case GuestCallArg::Kind::U64:
                if (ng < 8) gp[ng++] = a.u64;
                else if (ns < 16) stk[ns++] = a.u64;
                break;
            case GuestCallArg::Kind::F32: {
                uint32_t bits = 0;
                std::memcpy(&bits, &a.f32, sizeof(bits));
                if (nf < 8) fp[nf++] = static_cast<uint64_t>(bits);
                else if (ns < 16) stk[ns++] = static_cast<uint64_t>(bits);
                break;
            }
            case GuestCallArg::Kind::F64: {
                uint64_t bits = 0;
                std::memcpy(&bits, &a.f64, sizeof(bits));
                if (nf < 8) fp[nf++] = bits;
                else if (ns < 16) stk[ns++] = bits;
                break;
            }
        }
    }
    return CallGuestA64(addr, gp, ng, fp, nf, stk, ns);
}

void CpuRuntime::ResetSvcProfile() {
    for (uint32_t i = 1; i < next_svc_id_; ++i) {
        svc_table_[i].prof_calls = 0;
        svc_table_[i].prof_ns = 0;
        svc_table_[i].prof_worker_calls = 0;
        svc_table_[i].prof_worker_ns = 0;
    }
}

void CpuRuntime::DumpTopSvcs(int frame_num, double frame_ms, int top_n) const {
    std::vector<std::pair<uint64_t, uint32_t>> items;
    uint64_t total_ns = 0;
    uint64_t total_calls = 0;
    for (uint32_t i = 1; i < next_svc_id_; ++i) {
        const uint64_t ns = svc_table_[i].prof_ns + svc_table_[i].prof_worker_ns;
        const uint64_t calls = svc_table_[i].prof_calls + svc_table_[i].prof_worker_calls;
        if (calls > 0) {
            items.emplace_back(ns, i);
            total_ns += ns;
            total_calls += calls;
        }
    }
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::fprintf(stdout, "[PROF] frame=%d total=%.1fms svc_total=%.1fms (%llu calls) cpu_est=%.1fms\n",
                 frame_num, frame_ms, total_ns / 1e6,
                 static_cast<unsigned long long>(total_calls),
                 frame_ms - total_ns / 1e6);
    int n = std::min<int>(top_n, static_cast<int>(items.size()));
    for (int k = 0; k < n; ++k) {
        uint32_t id = items[k].second;
        const uint64_t ns = svc_table_[id].prof_ns + svc_table_[id].prof_worker_ns;
        const uint64_t calls = svc_table_[id].prof_calls + svc_table_[id].prof_worker_calls;
        std::fprintf(stdout, "  #%d %-40s %8.2f ms (%llu calls)\n",
                     k + 1, svc_table_[id].name.c_str(),
                     ns / 1e6,
                     static_cast<unsigned long long>(calls));
    }
}

void CpuRuntime::DumpPhaseSvcs(const char* label, double wall_ms, int top_n) const {
    std::vector<std::pair<uint64_t, uint32_t>> main_items, worker_items;
    uint64_t main_ns = 0, main_calls = 0, worker_ns = 0, worker_calls = 0;
    for (uint32_t i = 1; i < next_svc_id_; ++i) {
        if (svc_table_[i].prof_calls > 0) {
            main_items.emplace_back(svc_table_[i].prof_ns, i);
            main_ns += svc_table_[i].prof_ns;
            main_calls += svc_table_[i].prof_calls;
        }
        if (svc_table_[i].prof_worker_calls > 0) {
            worker_items.emplace_back(svc_table_[i].prof_worker_ns, i);
            worker_ns += svc_table_[i].prof_worker_ns;
            worker_calls += svc_table_[i].prof_worker_calls;
        }
    }
    auto by_ns = [](const auto& a, const auto& b) { return a.first > b.first; };
    std::sort(main_items.begin(), main_items.end(), by_ns);
    std::sort(worker_items.begin(), worker_items.end(), by_ns);
    std::fprintf(stdout, "[PHASE %s] wall=%.1fms | main_svc=%.1fms (%llu calls) | worker_svc=%.1fms (%llu calls)\n",
                 label, wall_ms, main_ns / 1e6, static_cast<unsigned long long>(main_calls),
                 worker_ns / 1e6, static_cast<unsigned long long>(worker_calls));
    int nm = std::min<int>(top_n, static_cast<int>(main_items.size()));
    for (int k = 0; k < nm; ++k) {
        uint32_t id = main_items[k].second;
        std::fprintf(stdout, "  M#%02d %-38s %8.2f ms (%llu calls)\n",
                     k + 1, svc_table_[id].name.c_str(),
                     svc_table_[id].prof_ns / 1e6,
                     static_cast<unsigned long long>(svc_table_[id].prof_calls));
    }
    int nw = std::min<int>(top_n, static_cast<int>(worker_items.size()));
    for (int k = 0; k < nw; ++k) {
        uint32_t id = worker_items[k].second;
        std::fprintf(stdout, "  W#%02d %-38s %8.2f ms (%llu calls)\n",
                     k + 1, svc_table_[id].name.c_str(),
                     svc_table_[id].prof_worker_ns / 1e6,
                     static_cast<unsigned long long>(svc_table_[id].prof_worker_calls));
    }
}

void CpuRuntime::DispatchSvc(uint32_t svc_id, Dynarmic::A64::Jit* jit, uint64_t tpidr_el0) {
    if (svc_id == kSentinelReturnSvc) {
        jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        return;
    }
    if (svc_id == 0 || svc_id >= svc_table_.size() || !svc_table_[svc_id].handler) {
        std::fprintf(stderr, "[CPU FATAL] Unknown SVC #%u at PC=0x%016llx LR=0x%016llx\n",
                     svc_id,
                     static_cast<unsigned long long>(jit->GetPC()),
                     static_cast<unsigned long long>(jit->GetRegister(30)));
        std::abort();
    }
    const SvcEntry& entry = svc_table_[svc_id];

    CpuContext ctx;
    ctx.jit = jit;
    ctx.runtime = this;
    ctx.arch = GuestArch::Arm64;
    ctx.tpidr_el0 = tpidr_el0;

    auto& tls = tls_svc;
    CpuContext* prev_ctx = tls.active_ctx;
    CpuRuntime* prev_rt = tls.active_runtime;
    tls.active_ctx = &ctx;
    tls.active_runtime = this;
    tls.last_svc_name = entry.name.c_str();

    if (profile_svc_enabled_) {
        auto t0 = std::chrono::steady_clock::now();
        entry.handler(ctx);
        auto t1 = std::chrono::steady_clock::now();
        const uint64_t dt = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        if (profile_main_tid_ == 0 || GetCurrentThreadId() == profile_main_tid_) {
            entry.prof_calls += 1;
            entry.prof_ns += dt;
        } else {
            entry.prof_worker_calls += 1;
            entry.prof_worker_ns += dt;
        }
    } else {
        entry.handler(ctx);
    }

    tls.active_ctx = prev_ctx;
    tls.active_runtime = prev_rt;
}

void CpuRuntime::DispatchSvc32(uint32_t svc_id, Dynarmic::A32::Jit* jit32, uint64_t tpidr_el0) {
    if (svc_id == kSentinelReturnSvc) {
        jit32->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        return;
    }
    if (svc_id == 0 || svc_id >= svc_table_.size() || !svc_table_[svc_id].handler) {
        std::fprintf(stderr, "[CPU32 FATAL] Unknown SVC #%u at PC=0x%08x LR=0x%08x\n",
                     svc_id, jit32->Regs()[15], jit32->Regs()[14]);
        std::abort();
    }
    const SvcEntry& entry = svc_table_[svc_id];

    CpuContext ctx;
    ctx.jit32 = jit32;
    ctx.runtime = this;
    ctx.arch = GuestArch::Arm32;
    ctx.tpidr_el0 = tpidr_el0;

    auto& tls = tls_svc;
    CpuContext* prev_ctx = tls.active_ctx;
    CpuRuntime* prev_rt = tls.active_runtime;
    tls.active_ctx = &ctx;
    tls.active_runtime = this;
    tls.last_svc_name = entry.name.c_str();

    if (profile_svc_enabled_) {
        auto t0 = std::chrono::steady_clock::now();
        entry.handler(ctx);
        auto t1 = std::chrono::steady_clock::now();
        const uint64_t dt = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        if (profile_main_tid_ == 0 || GetCurrentThreadId() == profile_main_tid_) {
            entry.prof_calls += 1;
            entry.prof_ns += dt;
        } else {
            entry.prof_worker_calls += 1;
            entry.prof_worker_ns += dt;
        }
    } else {
        entry.handler(ctx);
    }

    tls.active_ctx = prev_ctx;
    tls.active_runtime = prev_rt;
}

CpuContext* CpuRuntime::CurrentContext() { return tls_svc.active_ctx; }
CpuRuntime* CpuRuntime::CurrentRuntime() { return tls_svc.active_runtime; }
const char* CpuRuntime::LastSvcName() { return tls_svc.last_svc_name; }
uint64_t CpuRuntime::LastSvcLR() {
    return tls_svc.active_ctx ? tls_svc.active_ctx->GetLR() : 0ULL;
}

void CpuRuntime::InvalidateCodeRange(uint64_t addr, size_t size) {
    if (!tls_thread_state || tls_thread_state->owner != this || size == 0) return;
    for (auto& slot : tls_thread_state->slots) {
        if (!slot) continue;
        if (arch_ == GuestArch::Arm32) {
            if (slot->jit32) {
                slot->jit32->InvalidateCacheRange(static_cast<uint32_t>(addr & ~1ULL), size);
            }
        } else {
            if (slot->jit) {
                slot->jit->InvalidateCacheRange(addr, size);
            }
        }
    }
}
