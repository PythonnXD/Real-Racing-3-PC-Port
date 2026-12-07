#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Dynarmic {
class ExclusiveMonitor;
namespace A64 {
class Jit;
}
namespace A32 {
class Jit;
}
} // namespace Dynarmic

enum class GuestArch {
    Arm64,
    Arm32,
};

class CpuRuntime;

struct CpuContext {
    Dynarmic::A64::Jit* jit = nullptr;
    Dynarmic::A32::Jit* jit32 = nullptr;
    CpuRuntime* runtime = nullptr;
    GuestArch arch = GuestArch::Arm64;
    uint64_t tpidr_el0 = 0;

    bool IsArm32() const { return arch == GuestArch::Arm32; }
    size_t PtrSize() const { return IsArm32() ? 4 : 8; }

    // General-purpose argument / return register access.
    // On Arm32, GetX(i) for i >= 4 reads the (i - 4)-th 32-bit stack slot above SP.
    uint64_t GetX(int idx) const;
    void SetX(int idx, uint64_t val);
    inline uint32_t GetW(int idx) const { return static_cast<uint32_t>(GetX(idx)); }
    inline void SetW(int idx, uint32_t val) { SetX(idx, static_cast<uint64_t>(val)); }

    // 64-bit integer return (X0 on Arm64, R0:R1 pair on Arm32).
    void SetU64Ret(uint64_t val);

    // Floating-point access.
    // On Arm64: V0..V7 registers.
    // On Arm32 (softfp): GetS(i) reads float from GPR/stack slot i, GetD(i) reads
    // double from aligned pair (2*i, 2*i+1); SetS(0) writes R0, SetD(0) writes R0:R1.
    double GetD(int idx) const;
    void SetD(int idx, double val);
    float GetS(int idx) const;
    void SetS(int idx, float val);

    uint64_t GetSP() const;
    void SetSP(uint64_t sp);
    uint64_t GetPC() const;
    void SetPC(uint64_t pc);
    uint64_t GetLR() const;
    void SetLR(uint64_t lr);

    // Read nth overflow stack argument (after 8 GPRs on Arm64, or after 4 GPRs + 4 stack words on Arm32).
    uint64_t ReadStackU64(size_t slot) const;
    // Raw 32-bit word at SP + word_idx * 4 (Arm32 helper).
    uint32_t ReadStackU32Raw(size_t word_idx) const;

    // Guest-width pointer read/write at guest address.
    uint64_t ReadPtr(uint64_t addr) const;
    void WritePtr(uint64_t addr, uint64_t val) const;

    void HaltExecution();

    // Sequential AAPCS64 / AAPCS32-softfp argument cursor for mixed int/float/64-bit functions.
    struct ArgCursor {
        const CpuContext* ctx = nullptr;
        int gp = 0;         // A64: X index; A32: word index (0..3 in R0..R3, 4+ on stack)
        int fp = 0;         // A64: V index
        size_t a64_stk = 0; // A64: stack slot index

        explicit ArgCursor(const CpuContext& c, int start_gp = 0, int start_fp = 0)
            : ctx(&c), gp(start_gp), fp(start_fp) {}

        uint32_t NextU32();
        uint64_t NextPtr();
        uint64_t NextU64();
        float NextF32();
        double NextF64();
    };
    ArgCursor Args(int start_gp = 0, int start_fp = 0) const { return ArgCursor(*this, start_gp, start_fp); }
};

using SvcHandlerFn = std::function<void(CpuContext&)>;

struct GuestCallArg {
    enum class Kind { U32, Ptr, U64, F32, F64 };
    Kind kind = Kind::Ptr;
    uint64_t u64 = 0;
    float f32 = 0.0f;
    double f64 = 0.0;

    static GuestCallArg U32(uint32_t v) { GuestCallArg a; a.kind = Kind::U32; a.u64 = v; return a; }
    static GuestCallArg I32(int32_t v) { GuestCallArg a; a.kind = Kind::U32; a.u64 = static_cast<uint32_t>(v); return a; }
    static GuestCallArg Ptr(uint64_t v) { GuestCallArg a; a.kind = Kind::Ptr; a.u64 = v; return a; }
    static GuestCallArg U64(uint64_t v) { GuestCallArg a; a.kind = Kind::U64; a.u64 = v; return a; }
    static GuestCallArg F32(float v) { GuestCallArg a; a.kind = Kind::F32; a.f32 = v; return a; }
    static GuestCallArg F64(double v) { GuestCallArg a; a.kind = Kind::F64; a.f64 = v; return a; }
};

class CpuRuntime {
public:
    static constexpr uint32_t kSentinelReturnSvc = 0xFFFF;
    static constexpr size_t kMaxThreads = 128;

    explicit CpuRuntime(GuestArch arch = GuestArch::Arm64);
    ~CpuRuntime();

    GuestArch Arch() const { return arch_; }
    bool IsArm32() const { return arch_ == GuestArch::Arm32; }
    size_t PtrSize() const { return IsArm32() ? 4 : 8; }

    // Unified guest-accessible memory allocators.
    // On Arm64: delegates to VirtualAlloc / host CRT heap.
    // On Arm32: allocates from a contiguous low-4GB identity-mapped virtual arena (< 0x70000000)
    // so every guest 32-bit pointer is directly usable as a host pointer.
    void* AllocVirtual(size_t bytes);
    void FreeVirtual(void* ptr);
    void* AllocGuestMem(size_t bytes, size_t align = 16);
    void* ReallocGuestMem(void* ptr, size_t new_bytes);
    void FreeGuestMem(void* ptr);
    uint64_t InternGuestString(const char* s);

    uint64_t ReadGuestPtr(uint64_t addr) const;
    void WriteGuestPtr(uint64_t addr, uint64_t val) const;

    // Allocates an 8-byte SVC stub (Arm64: SVC #id; RET | Arm32: SVC #id; BX LR)
    // and registers its host handler. Returns the stub's guest virtual address.
    uint64_t AllocateSvcStub(const std::string& debug_name, SvcHandlerFn handler);

    // Allocates guest machine code instructions directly in guest-readable memory.
    uint64_t AllocateCodeStub(const std::vector<uint32_t>& insns);

    // Replaces a guest function's first instruction (when it is a safe non-PC-relative prologue)
    // with an SVC hook invoking on_enter(ctx). Returning true executes the saved prologue and
    // resumes the function body; returning false returns immediately to LR.
    bool InstallFunctionEntryProbe(uint64_t fn_va,
                                   const std::string& debug_name,
                                   std::function<bool(CpuContext&)> on_enter);

    // Invalidates cached JIT blocks on the current thread after patching guest instructions in memory.
    void InvalidateCodeRange(uint64_t addr, size_t size);

    // Registers an immutable read-only guest memory range (e.g. ELF .rodata) for JIT constant folding.
    void AddReadOnlyRange(uint64_t lo, uint64_t hi);
    bool IsReadOnlyAddr(uint64_t addr) const;

    // Sentinel stub address (SVC #0xFFFF; RET / BX LR) used as LR for CallGuest.
    uint64_t SentinelReturnAddr() const { return sentinel_stub_addr_; }

    // Ensures current OS thread has a guest stack, TLS block, and Dynarmic JIT pool.
    void EnsureThreadInit();

    // Calls a guest function on the current thread (supports arbitrary nested re-entrancy).
    uint64_t CallGuest(uint64_t addr, std::initializer_list<uint64_t> x_args = {});
    uint64_t CallGuestWithFloats(uint64_t addr,
                                 std::initializer_list<uint64_t> x_args,
                                 std::initializer_list<double> d_args);
    uint64_t CallGuestWithF32(uint64_t addr,
                              std::initializer_list<uint64_t> x_args,
                              std::initializer_list<float> s_args);
    // Typed ABI call handling interleaved int/ptr/jlong/float/double args on both A64 and A32 softfp.
    uint64_t CallGuestTyped(uint64_t addr, std::initializer_list<GuestCallArg> args);

    // Access current thread's active CpuContext (only valid inside an SVC handler).
    static CpuContext* CurrentContext();
    static CpuRuntime* CurrentRuntime();

    // Thread TLS / canary / errno helpers.
    uint64_t CurrentThreadTpidr() const;
    int* CurrentThreadErrnoPtr();
    static constexpr uint64_t kStackCanaryOffset = 0x28;
    static constexpr uint64_t kArm32ErrnoOffset = 0x40;
    static constexpr uint64_t kArm32TmOffset = 0x80; // 64 bytes reserved for thread-local struct tm

    // Dispatches an SVC from a Dynarmic UserCallbacks instance.
    void DispatchSvc(uint32_t svc_id, Dynarmic::A64::Jit* jit, uint64_t tpidr_el0);
    void DispatchSvc32(uint32_t svc_id, Dynarmic::A32::Jit* jit32, uint64_t tpidr_el0);

    // Memory diagnostics hook.
    void SetFaultFatal(bool fatal) { fault_fatal_ = fatal; }
    bool IsFaultFatal() const { return fault_fatal_; }
    std::shared_ptr<std::atomic<bool>> AliveToken() const { return alive_; }
    void SetSvcProfileEnabled(bool enabled) { profile_svc_enabled_ = enabled; }
    void SetProfileMainThreadId(uint32_t tid) { profile_main_tid_ = tid; }
    void ResetSvcProfile();
    void DumpTopSvcs(int frame_num, double frame_ms, int top_n = 8) const;
    void DumpPhaseSvcs(const char* label, double wall_ms, int top_n = 15) const;

    static const char* LastSvcName();
    static uint64_t LastSvcLR();

    struct ThreadState;
    struct Arena32;
    struct ProcIdPool;

private:
    ThreadState& GetOrCreateThreadState();
    uint64_t CallGuestA64(uint64_t addr,
                          const uint64_t* gp_args, size_t n_gp,
                          const uint64_t* fp_bits, size_t n_fp,
                          const uint64_t* stack_args, size_t n_stack);
    uint64_t CallGuestA32(uint64_t addr, const uint32_t* words, size_t n_words);

    GuestArch arch_ = GuestArch::Arm64;
    std::unique_ptr<Arena32> arena32_;

    uint8_t* trampoline_page_ = nullptr;
    size_t trampoline_capacity_ = 0;
    uint8_t* code_stub_page_ = nullptr;
    size_t code_stub_capacity_ = 0;
    size_t code_stub_used_ = 0;
    uint32_t next_svc_id_ = 1;
    uint64_t sentinel_stub_addr_ = 0;

    struct SvcEntry {
        std::string name;
        SvcHandlerFn handler;
        mutable uint64_t prof_calls = 0;
        mutable uint64_t prof_ns = 0;
        mutable uint64_t prof_worker_calls = 0;
        mutable uint64_t prof_worker_ns = 0;
    };
    std::vector<SvcEntry> svc_table_;
    std::unique_ptr<Dynarmic::ExclusiveMonitor> exclusive_monitor_;
    std::shared_ptr<ProcIdPool> proc_ids_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::mutex aligned_mtx64_;
    std::unordered_map<void*, size_t> aligned_allocs64_;
    std::atomic<size_t> aligned_count64_{0};
    std::vector<std::pair<uint64_t, uint64_t>> ro_ranges_;
    bool fault_fatal_ = true;
    bool profile_svc_enabled_ = false;
    uint32_t profile_main_tid_ = 0;
};
