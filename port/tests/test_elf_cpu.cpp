#include "cpu_dynarmic.h"
#include "elf_loader.h"
#include "rr3_patches.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace {
// Helper: allocate executable guest-readable page and copy AArch64 instructions.
uint64_t AllocCode(const std::vector<uint32_t>& insns) {
    void* mem = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(mem != nullptr);
    std::memcpy(mem, insns.data(), insns.size() * sizeof(uint32_t));
    return reinterpret_cast<uint64_t>(mem);
}

void TestTpidrCanaryAndCall() {
    CpuRuntime cpu;
    cpu.EnsureThreadInit();

    // mrs x0, tpidr_el0          -> 0xd53bd040
    // ldr x0, [x0, #0x28]        -> 0xf9401400
    // ret                        -> 0xd65f03c0
    uint64_t fn = AllocCode({0xd53bd040u, 0xf9401400u, 0xd65f03c0u});
    uint64_t canary = cpu.CallGuest(fn);
    uint64_t tpidr = cpu.CurrentThreadTpidr();
    CHECK(tpidr != 0);
    uint64_t expected = *reinterpret_cast<uint64_t*>(tpidr + CpuRuntime::kStackCanaryOffset);
    CHECK(canary != 0);
    CHECK(canary == expected);
    VirtualFree(reinterpret_cast<void*>(fn), 0, MEM_RELEASE);
    std::printf("  [PASS] test_tpidr_canary_and_call (canary=0x%016llx)\n",
                static_cast<unsigned long long>(canary));
}

void TestSvcThunkAndReentrancy() {
    CpuRuntime cpu;
    cpu.EnsureThreadInit();

    // Inner guest function: f(x0, x1) = x0 * 3 + x1
    // add x2, x0, x0    -> 0x8b000002
    // add x2, x2, x0    -> 0x8b000042
    // add x0, x2, x1    -> 0x8b010040
    // ret               -> 0xd65f03c0
    uint64_t inner_fn = AllocCode({0x8b000002u, 0x8b000042u, 0x8b010040u, 0xd65f03c0u});

    // Host SVC thunk: calls inner_fn(x0 + 1, x1 + 2) re-entrantly and returns result + 10.
    uint64_t svc_stub = cpu.AllocateSvcStub("test_reentrant_thunk", [&](CpuContext& ctx) {
        uint64_t a = ctx.GetX(0);
        uint64_t b = ctx.GetX(1);
        uint64_t r = cpu.CallGuest(inner_fn, {a + 1, b + 2});
        ctx.SetX(0, r + 10);
    });

    // Outer guest function: preserves x19, x29, x30 across BLR to host thunk, adds x19 back.
    // stp x29, x30, [sp, #-0x20]! -> 0xa9be7bfd
    // str x19, [sp, #0x10]        -> 0xf9000bf3
    // mov x19, #100               -> 0xd2800c93
    // blr x2                      -> 0xd63f0040  (x2 = svc_stub)
    // add x0, x0, x19             -> 0x8b130000
    // ldr x19, [sp, #0x10]        -> 0xf9400bf3
    // ldp x29, x30, [sp], #0x20   -> 0xa8c27bfd
    // ret                         -> 0xd65f03c0
    uint64_t outer_fn = AllocCode({
        0xa9be7bfdu,
        0xf9000bf3u,
        0xd2800c93u,
        0xd63f0040u,
        0x8b130000u,
        0xf9400bf3u,
        0xa8c27bfdu,
        0xd65f03c0u,
    });

    // inner(5+1, 7+2) = 6*3 + 9 = 27; thunk returns 37; outer adds 100 -> 137.
    uint64_t result = cpu.CallGuest(outer_fn, {5, 7, svc_stub});
    CHECK(result == 137);

    // Verify live code patching + InvalidateCodeRange on ARM64
    uint64_t patch64 = AllocCode({0x91001c00u, 0xd65f03c0u}); // add x0, x0, #7; ret
    CHECK(cpu.CallGuest(patch64, {10}) == 17);
    *reinterpret_cast<uint32_t*>(patch64) = 0xd65f03c0u; // ret
    cpu.InvalidateCodeRange(patch64, 4);
    CHECK(cpu.CallGuest(patch64, {10}) == 10);
    *reinterpret_cast<uint32_t*>(patch64) = 0x91001c00u; // restore add x0, x0, #7
    cpu.InvalidateCodeRange(patch64, 4);
    CHECK(cpu.CallGuest(patch64, {10}) == 17);
    VirtualFree(reinterpret_cast<void*>(patch64), 0, MEM_RELEASE);

    VirtualFree(reinterpret_cast<void*>(inner_fn), 0, MEM_RELEASE);
    VirtualFree(reinterpret_cast<void*>(outer_fn), 0, MEM_RELEASE);
    std::printf("  [PASS] test_svc_thunk_and_reentrancy (result=%llu)\n",
                static_cast<unsigned long long>(result));
}

void TestElfLoadRealLibs() {
    CpuRuntime cpu;
    ElfLoader loader(cpu);

    const std::filesystem::path bin_dir = R"(d:\Real Racing 3\port\work_bins\lib\arm64-v8a)";
    LoadedModule* libcpp = loader.LoadModule(bin_dir / "libc++_shared.so");
    LoadedModule* fmod = loader.LoadModule(bin_dir / "libfmodex.so");
    LoadedModule* rr3 = loader.LoadModule(bin_dir / "libRealRacing3.so");

    CHECK(libcpp != nullptr && libcpp->base != nullptr);
    CHECK(fmod != nullptr && fmod->base != nullptr);
    CHECK(rr3 != nullptr && rr3->base != nullptr);
    CHECK(rr3->sha256_hex.size() == 64);

    CHECK(loader.FindExport("Java_com_firemint_realracing_MainActivity_onCreateJNI") != 0);
    CHECK(loader.FindExport("Java_com_firemint_realracing_MainActivity_onViewRenderJNI") != 0);
    CHECK(loader.FindExport("Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI") != 0);
    CHECK(loader.FindExport("FMOD_System_Create") != 0);
    CHECK(loader.FindExport("_Znwm") != 0); // operator new from libc++_shared.so

    std::vector<std::string> unresolved;
    loader.ApplyRelocations(&unresolved);
    // All C++ symbols imported by libRealRacing3.so from libc++_shared.so and FMOD symbols from libfmodex.so
    // must now be resolved across modules (only external Android/libc/GL/AR/Anzu/Nimble/Fuel remain).
    for (const auto& name : unresolved) {
        CHECK(name != "_Znwm");
        CHECK(name != "FMOD_System_Create");
    }

    std::printf("  [PASS] test_elf_load_real_libs (rr3_sha256=%s, init_array=%zu, remaining_external=%zu)\n",
                rr3->sha256_hex.c_str(), rr3->init_array.size(), unresolved.size());

    // Check that the scanner finds all 13 known v14.0.1 sites.
    const Rr3PatchSites sites = DiscoverRr3PatchSites(*rr3);
    const uint64_t b = rr3->load_bias;
    std::printf("  [INFO] v14.0.1 universal patches: %s\n", sites.FormatSummary(b).c_str());
    CHECK(!sites.is_arm32);
    CHECK(sites.menu_usleep_lo != 0 && sites.menu_usleep_hi != 0);
    CHECK(b + 0x12af104ULL >= sites.menu_usleep_lo && b + 0x12af104ULL <= sites.menu_usleep_hi);
    CHECK(b + 0x1340fecULL >= sites.race_fov_tanf_lo && b + 0x1340fecULL <= sites.race_fov_tanf_hi);
    CHECK(b + 0x1199890ULL >= sites.render_fov_tanf_lo && b + 0x1199890ULL <= sites.render_fov_tanf_hi);
    CHECK(sites.fn_game_draw_hud == b + 0xb19cb8ULL);
    CHECK(sites.fn_hud_layout_render == b + 0xf682a0ULL);
    CHECK(sites.fn_hud_setup_opponents == b + 0xf690b8ULL);
    CHECK(sites.fn_in_game_show_ui == b + 0xdf5d50ULL);
    CHECK(sites.fn_in_game_hide_ui == b + 0xdf5f3cULL);
    CHECK(sites.resize_skip_insn == b + 0x12ae40cULL);
    CHECK(sites.quality_tier_insns.size() == 2);
    CHECK((sites.quality_tier_insns[0] == b + 0x12ad664ULL && sites.quality_tier_insns[1] == b + 0x12adbd4ULL) ||
          (sites.quality_tier_insns[0] == b + 0x12adbd4ULL && sites.quality_tier_insns[1] == b + 0x12ad664ULL));
    CHECK(sites.skip_2048_insn == b + 0x10f8edcULL);
    CHECK(sites.optimized_logic_flag == b + 0x1f894f8ULL);
    CHECK(sites.dev_cfg_got == b + 0x1f6df48ULL);
    CHECK(sites.dev_cfg_member_off == 0u);
    CHECK(sites.dev_scene_scale_off == 0x74u);
    CHECK(sites.dev_pix_thresh_off == 0x3cu);
    CHECK(sites.dev_prop_cov_off == 0x78u);
    CHECK(sites.dev_opp_lod_off == 0x98u);
    CHECK(sites.dev_wheels_lod_off == 0xc8u);
    CHECK(sites.dev_driver_lod_off == 0x128u);
    CHECK(sites.dev_mipmap_lod_off == 0x158u);
    CHECK(sites.dev_lemans_hack_off == 0x1e8u);
    CHECK(sites.g_screen_got == b + 0x1f6df40ULL);
    CHECK(sites.g_gfx_got == b + 0x1f6df50ULL);
    CHECK(sites.gfx_fbo_cache_off == 0x5a0u);
    CHECK(sites.g_gui_layout_got == b + 0x1f6df18ULL);
    CHECK(sites.fn_gui_set_dims == b + 0x11c07a4ULL);
    CHECK(sites.fn_screen_set_vp == b + 0x11c3260ULL);
    CHECK(sites.fn_screen_set_clip == b + 0x11c32f4ULL);

    // Check that the patch helpers write the expected AArch64 instructions.
    CHECK(sites.ApplyResizeSkipPatch());
    CHECK(*reinterpret_cast<const uint32_t*>(sites.resize_skip_insn) == 0xd503201fu);
    CHECK(sites.ApplyQualityTierPatch(3u) == 2);
    CHECK(*reinterpret_cast<const uint32_t*>(b + 0x12ad664ULL) == (0x52800001u | (3u << 5)));
    CHECK(*reinterpret_cast<const uint32_t*>(b + 0x12adbd4ULL) == (0x52800001u | (3u << 5)));
    CHECK(sites.ApplySkip2048Patch());
    CHECK(*reinterpret_cast<const uint32_t*>(sites.skip_2048_insn) == 0xd503201fu);
    std::printf("  [PASS] test_universal_patch_discovery_14_0_1 (all 13 sites exact)\n");
}

void TestArm32JitThumbCp15AndReentrancy() {
    CpuRuntime cpu(GuestArch::Arm32);
    cpu.EnsureThreadInit();

    // ARM32 helper in low-4GB arena: read TPIDRURO stack canary at [tls + 0x14]
    // mrc p15, 0, r0, c13, c0, 3 -> 0xee1d0f70
    // ldr r0, [r0, #0x14]        -> 0xe5900014
    // bx lr                      -> 0xe12fff1e
    void* arm_mem = cpu.AllocVirtual(4096);
    CHECK(arm_mem != nullptr);
    const uint32_t arm_code[] = {0xee1d0f70u, 0xe5900014u, 0xe12fff1eu};
    std::memcpy(arm_mem, arm_code, sizeof(arm_code));
    uint64_t canary = cpu.CallGuest(reinterpret_cast<uint64_t>(arm_mem));
    uint64_t tpidr = cpu.CurrentThreadTpidr();
    CHECK(tpidr != 0 && tpidr < 0x100000000ull);
    uint32_t expected = *reinterpret_cast<uint32_t*>(tpidr + 0x14);
    CHECK(canary != 0 && static_cast<uint32_t>(canary) == expected);

    // Thumb-2 inner function: f(r0, r1) = r0 + r1 + 5
    // adds r0, r0, r1 -> 0x1840
    // adds r0, #5     -> 0x3005
    // bx lr           -> 0x4770
    auto* thumb_mem = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(arm_mem) + 64);
    thumb_mem[0] = 0x1840u;
    thumb_mem[1] = 0x3005u;
    thumb_mem[2] = 0x4770u;
    uint64_t thumb_fn = reinterpret_cast<uint64_t>(thumb_mem) | 1ull;
    CHECK(cpu.CallGuest(thumb_fn, {10, 20}) == 35);

    // SVC thunk exercising re-entrancy + AAPCS32 softfp float and 8-byte aligned int64 args
    uint64_t observed_u64 = 0;
    uint64_t svc_stub = cpu.AllocateSvcStub("arm32_reentrant", [&](CpuContext& ctx) {
        auto a = ctx.Args();
        int32_t i0 = static_cast<int32_t>(a.NextU32());
        float f1 = a.NextF32();
        observed_u64 = a.NextU64();
        uint64_t sub = cpu.CallGuest(thumb_fn, {static_cast<uint64_t>(i0), static_cast<uint64_t>(static_cast<int>(f1 * 10.0f))});
        ctx.SetU64Ret(sub + (observed_u64 & 0xFFFFFFFFull) + (observed_u64 >> 32));
    });
    uint64_t r = cpu.CallGuestTyped(svc_stub, {
        GuestCallArg::U32(7),
        GuestCallArg::F32(1.5f),
        GuestCallArg::U64(0x0000000200000010ull),
    });
    // thumb_fn(7, 15) = 27; + 0x10 + 0x2 = 45
    CHECK(observed_u64 == 0x0000000200000010ull);
    CHECK(r == 45);

    // Verify live code patching + InvalidateCodeRange on ARM32 (toggle add #7 vs early bx lr)
    auto* patch_arm = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(arm_mem) + 128);
    patch_arm[0] = 0xe2800007u; // add r0, r0, #7
    patch_arm[1] = 0xe12fff1eu; // bx lr
    uint64_t patch_va = reinterpret_cast<uint64_t>(patch_arm);
    CHECK(cpu.CallGuest(patch_va, {10}) == 17);
    patch_arm[0] = 0xe12fff1eu; // bx lr (early return)
    cpu.InvalidateCodeRange(patch_va, 4);
    CHECK(cpu.CallGuest(patch_va, {10}) == 10);
    patch_arm[0] = 0xe2800007u; // restore add r0, r0, #7
    cpu.InvalidateCodeRange(patch_va, 4);
    CHECK(cpu.CallGuest(patch_va, {10}) == 17);

    cpu.FreeVirtual(arm_mem);
    std::printf("  [PASS] test_arm32_jit_thumb_cp15_and_reentrancy (canary=0x%08x)\n", expected);
}
void TestArm64AlignedAllocAndNonFatalFault() {
    CpuRuntime cpu(GuestArch::Arm64);
    void* p = cpu.AllocGuestMem(64, 64);
    CHECK(p != nullptr && (reinterpret_cast<uintptr_t>(p) % 64) == 0);
    std::memset(p, 0x5A, 64);
    void* p2 = cpu.ReallocGuestMem(p, 256);
    CHECK(p2 != nullptr && (reinterpret_cast<uintptr_t>(p2) % 64) == 0);
    for (int i = 0; i < 64; ++i) CHECK(static_cast<uint8_t*>(p2)[i] == 0x5A);
    cpu.FreeGuestMem(p2);

    // Non-fatal null read halts cleanly without host AV.
    cpu.SetFaultFatal(false);
    void* code = cpu.AllocVirtual(4096);
    CHECK(code != nullptr);
    const uint32_t null_read_code[] = {
        0xD2800200u, // mov x0, #0x10
        0xF9400000u, // ldr x0, [x0]
        0xD65F03C0u, // ret
    };
    std::memcpy(code, null_read_code, sizeof(null_read_code));
    (void)cpu.CallGuest(reinterpret_cast<uint64_t>(code));
    cpu.FreeVirtual(code);
    cpu.SetFaultFatal(true);

    std::printf("  [PASS] test_arm64_aligned_alloc_and_non_fatal_fault\n");
}

void TestFunctionEntryProbe() {
    // ARM64: sub sp, sp, #0x20; add x0, x0, #5; add sp, sp, #0x20; ret
    {
        CpuRuntime cpu(GuestArch::Arm64);
        cpu.EnsureThreadInit();
        uint64_t fn = AllocCode({0xD10083FFu, 0x91001400u, 0x910083FFu, 0xD65F03C0u});
        CHECK(cpu.CallGuest(fn, {10}) == 15);
        int hits = 0;
        bool allow_body = true;
        CHECK(cpu.InstallFunctionEntryProbe(fn, "test:probe64", [&](CpuContext&) -> bool {
            ++hits;
            return allow_body;
        }));
        CHECK(cpu.CallGuest(fn, {10}) == 15);
        CHECK(hits == 1);
        allow_body = false;
        CHECK(cpu.CallGuest(fn, {10}) == 10); // skipped body cleanly without corrupting SP
        CHECK(hits == 2);
        allow_body = true;
        CHECK(cpu.CallGuest(fn, {20}) == 25);
        CHECK(hits == 3);
        VirtualFree(reinterpret_cast<void*>(fn), 0, MEM_RELEASE);
    }
    // ARM32: stmdb sp!, {r4, lr}; add r0, r0, #5; ldmia sp!, {r4, pc}
    {
        CpuRuntime cpu(GuestArch::Arm32);
        cpu.EnsureThreadInit();
        void* mem = cpu.AllocVirtual(4096);
        CHECK(mem != nullptr);
        auto* code = reinterpret_cast<uint32_t*>(mem);
        code[0] = 0xE92D4010u;
        code[1] = 0xE2800005u;
        code[2] = 0xE8BD8010u;
        uint64_t fn = reinterpret_cast<uint64_t>(code);
        CHECK(cpu.CallGuest(fn, {10}) == 15);
        int hits = 0;
        bool allow_body = true;
        CHECK(cpu.InstallFunctionEntryProbe(fn, "test:probe32", [&](CpuContext&) -> bool {
            ++hits;
            return allow_body;
        }));
        CHECK(cpu.CallGuest(fn, {10}) == 15);
        CHECK(hits == 1);
        allow_body = false;
        CHECK(cpu.CallGuest(fn, {10}) == 10);
        CHECK(hits == 2);
        allow_body = true;
        CHECK(cpu.CallGuest(fn, {20}) == 25);
        CHECK(hits == 3);
        cpu.FreeVirtual(mem);
    }
    std::printf("  [PASS] test_function_entry_probe (arm64 + arm32)\n");
}
} // namespace

int main() {
    TestTpidrCanaryAndCall();
    TestSvcThunkAndReentrancy();
    TestElfLoadRealLibs();
    TestArm32JitThumbCp15AndReentrancy();
    TestArm64AlignedAllocAndNonFatalFault();
    TestFunctionEntryProbe();
    std::printf("test_elf_cpu ALL PASSED\n");
    return 0;
}
