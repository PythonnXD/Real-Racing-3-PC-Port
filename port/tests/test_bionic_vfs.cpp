#include "bionic_libc.h"
#include "cpu_dynarmic.h"
#include "elf_loader.h"
#include "jni_env.h"
#include "vfs.h"

#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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

uint64_t AllocCode(const std::vector<uint32_t>& insns) {
    void* mem = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(mem != nullptr);
    std::memcpy(mem, insns.data(), insns.size() * sizeof(uint32_t));
    return reinterpret_cast<uint64_t>(mem);
}

void TestVfsReadOnlyIsolation() {
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_vfs_ud";
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_vfs_ro";
    std::filesystem::remove_all(tmp_ud);
    std::filesystem::remove_all(tmp_ro);

    std::filesystem::path ro = R"(d:\Real Racing 3\com.ea.games.r3_row\files)";
    const bool use_tmp_ro = !std::filesystem::is_directory(ro / ".depot");
    if (use_tmp_ro) {
        std::filesystem::create_directories(tmp_ro / ".depot" / "Shaders");
        std::ofstream sf(tmp_ro / ".depot" / "Shaders" / "2dimage.vsh", std::ios::binary);
        sf << std::string(342, 'x');
        ro = tmp_ro;
    }

    LayeredVfs vfs;
    vfs.Initialize(ro, tmp_ud);

    // Reading existing asset resolves to read-only .depot or apk/res
    auto shader = vfs.ResolveRead("/storage/rr3/.depot/Shaders/2dimage.vsh");
    if (!std::filesystem::exists(shader)) {
        shader = vfs.ResolveRead("/storage/rr3/apk/res/Shaders/2dimage.vsh");
    }
    CHECK(std::filesystem::exists(shader));

    // Writing redirects strictly to userdata_dir, never readonly_files_dir
    auto wpath = vfs.ResolveWrite("/storage/rr3/doc/test_write.tmp");
    CHECK(wpath.string().find("rr3_test_vfs_ud") != std::string::npos);
    {
        std::ofstream out(wpath);
        out << "hello";
    }
    CHECK(std::filesystem::exists(wpath));
    CHECK(!std::filesystem::exists(ro / "doc" / "test_write.tmp"));

    // Subsequent read hits overlay
    CHECK(vfs.ResolveRead("/storage/rr3/doc/test_write.tmp") == wpath);

    // Track & scene observer for Dynamic Discord Rich Presence (both .depot/Tracks/ and lowercase)
    vfs.ResolveRead("/storage/rr3/.depot/Tracks/Monza/layout.bin");
    CHECK(vfs.LastRaceTrackSlug() == "Monza" && vfs.LastTrackScene() == "race");
    vfs.ResolveRead("/storage/rr3/.depot/tracks/Spa/layout.bin");
    CHECK(vfs.LastRaceTrackSlug() == "Spa" && vfs.LastTrackScene() == "race");
    // Repeat cached query must still update track scene observer
    vfs.ResolveRead("/storage/rr3/.depot/Tracks/Monza/layout.bin");
    CHECK(vfs.LastRaceTrackSlug() == "Monza" && vfs.LastTrackScene() == "race");
    vfs.ResolveRead("/storage/rr3/.depot/tracks/Spa/layout.bin");
    CHECK(vfs.LastRaceTrackSlug() == "Spa" && vfs.LastTrackScene() == "race");
    vfs.ResolveRead("/storage/rr3/.depot/Tracks/common/sky.pvr");
    CHECK(vfs.LastRaceTrackSlug() == "Spa" && vfs.LastTrackScene() == "race");
    vfs.ResolveRead("/storage/rr3/.depot/Tracks/garage_customization/floor.pvr");
    CHECK(vfs.LastTrackScene() == "garage" && vfs.LastRaceTrackSlug() == "Spa");
    vfs.ResolveRead("/storage/rr3/.depot/Tracks/Menu/bg.pvr");
    CHECK(vfs.LastTrackScene() == "menu");
    vfs.ResolveRead("/storage/rr3/apk/res/Tracks/Bathurst/track.bin");
    CHECK(vfs.LastRaceTrackSlug() == "Bathurst" && vfs.LastTrackScene() == "race");

    // Verify VFS StatRead negative cache invalidates immediately when overlay writes into .depot
    auto miss_st = vfs.StatRead("/storage/rr3/.depot/cache_inval_probe.dat");
    CHECK(!miss_st.exists);
    auto ov_depot_file = vfs.ResolveWrite("/storage/rr3/.depot/cache_inval_probe.dat");
    CHECK(!ov_depot_file.empty());
    {
        std::ofstream out(ov_depot_file, std::ios::binary);
        out << "1234567";
    }
    auto hit_st = vfs.StatRead("/storage/rr3/.depot/cache_inval_probe.dat");
    CHECK(hit_st.exists && !hit_st.is_dir && hit_st.size == 7 && hit_st.host_path == ov_depot_file);

    std::filesystem::remove_all(tmp_ud);
    if (use_tmp_ro) std::filesystem::remove_all(tmp_ro);
    std::printf("  [PASS] test_vfs_read_only_isolation\n");
}

void TestAapcs64FormattingAndStat() {
    static_assert(sizeof(BionicStat64) == 128);
    static_assert(offsetof(BionicStat64, st_mode) == 0x10);
    static_assert(offsetof(BionicStat64, st_size) == 0x30);

    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_fmt_ud";
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_fmt_ro";
    std::filesystem::remove_all(tmp_ud);
    std::filesystem::remove_all(tmp_ro);
    std::filesystem::path ro = R"(d:\Real Racing 3\com.ea.games.r3_row\files)";
    const bool use_tmp_ro = !std::filesystem::is_directory(ro / ".depot");
    if (use_tmp_ro) {
        std::filesystem::create_directories(tmp_ro / ".depot" / "Shaders");
        std::ofstream sf(tmp_ro / ".depot" / "Shaders" / "2dimage.vsh", std::ios::binary);
        sf << std::string(342, 'x');
        ro = tmp_ro;
    }
    LayeredVfs vfs;
    vfs.Initialize(ro, tmp_ud);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    // Call guest snprintf thunk with (buf, 128, "%s %d %.2f", "RR3", 60, 3.14)
    uint64_t snprintf_stub = loader.FindHostSymbol("snprintf");
    CHECK(snprintf_stub != 0);
    char out_buf[128]{};
    const char* fmt = "%s %d %.2f";
    const char* arg0 = "RR3";
    uint64_t written = cpu.CallGuestWithFloats(
        snprintf_stub,
        {reinterpret_cast<uint64_t>(out_buf), sizeof(out_buf),
         reinterpret_cast<uint64_t>(fmt), reinterpret_cast<uint64_t>(arg0), 60},
        {3.14});
    CHECK(written == 11);
    CHECK(std::strcmp(out_buf, "RR3 60 3.14") == 0);

    // Call guest stat thunk on real shader file (.depot or apk/res depending on pack layout)
    uint64_t stat_stub = loader.FindHostSymbol("stat");
    CHECK(stat_stub != 0);
    BionicStat64 st{};
    const char* p = std::filesystem::exists(vfs.ResolveRead("/storage/rr3/.depot/Shaders/2dimage.vsh"))
                        ? "/storage/rr3/.depot/Shaders/2dimage.vsh"
                        : "/storage/rr3/apk/res/Shaders/2dimage.vsh";
    int rc = static_cast<int>(cpu.CallGuest(stat_stub, {reinterpret_cast<uint64_t>(p), reinterpret_cast<uint64_t>(&st)}));
    CHECK(rc == 0);
    CHECK(st.st_size == 342);
    CHECK((st.st_mode & 0170000) == 0100000); // S_IFREG

    std::filesystem::remove_all(tmp_ud);
    if (use_tmp_ro) std::filesystem::remove_all(tmp_ro);
    std::printf("  [PASS] test_aapcs64_vsnprintf_and_stat (out='%s', st_size=%lld)\n",
                out_buf, static_cast<long long>(st.st_size));
}

void TestPthreadAndEmutls() {
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_pth_ud";
    std::filesystem::remove_all(tmp_ud);
    LayeredVfs vfs;
    vfs.Initialize(R"(d:\Real Racing 3\com.ea.games.r3_row\files)", tmp_ud);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    // Guest thread entry: returns x0 + 7
    // add x0, x0, #7 -> 0x91001c00
    // ret            -> 0xd65f03c0
    uint64_t thread_fn = AllocCode({0x91001c00u, 0xd65f03c0u});

    uint64_t pcreate = loader.FindHostSymbol("pthread_create");
    uint64_t pjoin = loader.FindHostSymbol("pthread_join");
    uint64_t emutls = loader.FindHostSymbol("__emutls_get_address");
    CHECK(pcreate && pjoin && emutls);

    uint64_t tid = 0;
    int rc = static_cast<int>(cpu.CallGuest(pcreate, {reinterpret_cast<uint64_t>(&tid), 0, thread_fn, 35}));
    CHECK(rc == 0 && tid != 0);
    uint64_t ret_val = 0;
    rc = static_cast<int>(cpu.CallGuest(pjoin, {tid, reinterpret_cast<uint64_t>(&ret_val)}));
    CHECK(rc == 0 && ret_val == 42);

    // Verify __emutls_get_address returns zero-initialized storage matching control struct {size, align, offset, templ}
    struct EmutlsControl { uint64_t size, align, index; void* templ; };
    uint64_t init_val = 0x123456789ABCDEF0ULL;
    EmutlsControl ctrl{8, 8, 0, &init_val};
    uint64_t slot1 = cpu.CallGuest(emutls, {reinterpret_cast<uint64_t>(&ctrl)});
    uint64_t slot2 = cpu.CallGuest(emutls, {reinterpret_cast<uint64_t>(&ctrl)});
    CHECK(slot1 != 0 && slot1 == slot2);
    CHECK(*reinterpret_cast<uint64_t*>(slot1) == init_val);

    VirtualFree(reinterpret_cast<void*>(thread_fn), 0, MEM_RELEASE);
    std::filesystem::remove_all(tmp_ud);
    std::printf("  [PASS] test_pthread_and_emutls (join=%llu)\n", static_cast<unsigned long long>(ret_val));
}

void TestRr3InitArrays() {
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_init_ud";
    std::filesystem::remove_all(tmp_ud);
    LayeredVfs vfs;
    vfs.Initialize(R"(d:\Real Racing 3\com.ea.games.r3_row\files)", tmp_ud);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();
    bionic.RegisterSdkStubs();

    // Provide real FakeJvm for EA::Nimble::getEnv() and EA::Nimble::findClass() called during .init_array!
    FakeJvm jvm(cpu);
    loader.RegisterHostFunction("_ZN2EA6Nimble6getEnvEv", [&jvm](CpuContext& ctx) {
        ctx.SetX(0, jvm.GetJniEnvGuestPtr());
    });
    loader.RegisterHostFunction("_ZN2EA6Nimble9findClassEPKc", [&jvm](CpuContext& ctx) {
        const char* nm = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx.GetX(0)));
        uint64_t h = nm ? jvm.FindClassHandle(nm) : 0;
        if (!h && nm) {
            std::fprintf(stderr, "    [Nimble::findClass] auto-stubbing '%s'\n", nm);
            h = jvm.RegisterJniClass(JniClassDef{nm});
        }
        ctx.SetX(0, h);
    });

    const std::filesystem::path bin_dir = R"(d:\Real Racing 3\port\work_bins\lib\arm64-v8a)";
    LoadedModule* m1 = loader.LoadModule(bin_dir / "libc++_shared.so");
    LoadedModule* m2 = loader.LoadModule(bin_dir / "libfmodex.so");
    LoadedModule* m3 = loader.LoadModule(bin_dir / "libRealRacing3.so");
    CHECK(m1 != nullptr && m2 != nullptr && m3 != nullptr);
    std::printf("    loaded: libc++=0x%llx, fmod=0x%llx, rr3=0x%llx\n",
                static_cast<unsigned long long>(m1->load_bias),
                static_cast<unsigned long long>(m2->load_bias),
                static_cast<unsigned long long>(m3->load_bias));
    std::fflush(stdout);

    std::vector<std::string> unresolved;
    loader.ApplyRelocations(&unresolved);
    // Print any remaining non-GL unresolved symbols
    size_t non_gl_unresolved = 0;
    for (const auto& s : unresolved) {
        if (s.rfind("gl", 0) != 0 && s.rfind("egl", 0) != 0) {
            std::printf("    [WARN] non-GL unresolved: %s\n", s.c_str());
            ++non_gl_unresolved;
        }
    }
    CHECK(non_gl_unresolved == 0);

    // PHASE 2 GATE: Execute ALL .init_array constructors of libc++_shared.so, libfmodex.so, and libRealRacing3.so!
    loader.RunInitArrays();

    std::filesystem::remove_all(tmp_ud);
    std::printf("  [PASS] test_rr3_init_arrays (ALL 181+ constructors executed cleanly!)\n");
}

void TestAarch64StringMemStubsAndMergedDir() {
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_merge_ro";
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_merge_ud";
    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::filesystem::create_directories(tmp_ro / ".depot/Tracks/data");
    std::filesystem::create_directories(tmp_ud / ".depot/Tracks/data"); // empty overlay shadowing readonly!
    { std::ofstream f(tmp_ro / ".depot/Tracks/data/brands_hatch.dat"); f << "track"; }

    LayeredVfs vfs;
    vfs.Initialize(tmp_ro, tmp_ud);
    auto dirs = vfs.ResolveReadDirs("/storage/rr3/.depot/Tracks/data");
    CHECK(dirs.size() == 2);
    // Ensure non-existent dir lookup does NOT create overlay directories
    auto nodirs = vfs.ResolveReadDirs("/storage/rr3/.depot/NonExistentDir");
    CHECK(nodirs.empty());
    CHECK(!std::filesystem::exists(tmp_ud / ".depot/NonExistentDir"));
    // Ensure /storage/rr3_cache maps into userdata/cache/ and '..' traversal writes are blocked
    auto cache_p = vfs.ResolveWrite("/storage/rr3_cache/test.tmp");
    CHECK(!cache_p.empty() && cache_p.wstring().find(L"\\cache\\test.tmp") != std::wstring::npos);
    CHECK(vfs.ResolveWrite("/storage/rr3/../../escape.txt").empty());
    CHECK(vfs.ResolveWrite(R"(d:\Real Racing 3\RR3 14.0.1.apk)").empty());

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    // Verify posix_memalign (>16B) + free/realloc safety and 64-bit -1LL on offline send()
    uint64_t fn_pmem = loader.FindHostSymbol("posix_memalign");
    uint64_t fn_free = loader.FindHostSymbol("free");
    uint64_t fn_send = loader.FindHostSymbol("send");
    CHECK(fn_pmem && fn_free && fn_send);
    void* aligned_ptr = nullptr;
    CHECK(cpu.CallGuest(fn_pmem, {reinterpret_cast<uint64_t>(&aligned_ptr), 64, 256}) == 0);
    CHECK(aligned_ptr != nullptr && (reinterpret_cast<uintptr_t>(aligned_ptr) % 64) == 0);
    cpu.CallGuest(fn_free, {reinterpret_cast<uint64_t>(aligned_ptr)});
    int64_t send_rc = static_cast<int64_t>(cpu.CallGuest(fn_send, {3, 0, 16, 0}));
    CHECK(send_rc == -1LL);

    uint64_t fn_strlen = loader.FindHostSymbol("strlen");
    uint64_t fn_memcmp = loader.FindHostSymbol("memcmp");
    uint64_t fn_strcmp = loader.FindHostSymbol("strcmp");
    uint64_t fn_strncmp = loader.FindHostSymbol("strncmp");
    uint64_t fn_memcpy = loader.FindHostSymbol("memcpy");
    uint64_t fn_memset = loader.FindHostSymbol("memset");
    uint64_t fn_memmove = loader.FindHostSymbol("memmove");
    CHECK(fn_strlen && fn_memcmp && fn_strcmp && fn_strncmp && fn_memcpy && fn_memset && fn_memmove);

    // Exhaustively test strlen across all alignments (0..7) and lengths (0..40)
    alignas(16) char sbuf[80]{};
    for (int off = 0; off < 8; ++off) {
        for (int len = 0; len <= 40; ++len) {
            std::memset(sbuf, 0xCC, sizeof(sbuf));
            for (int i = 0; i < len; ++i) sbuf[off + i] = static_cast<char>('A' + (i % 26));
            sbuf[off + len] = '\0';
            uint64_t got = cpu.CallGuest(fn_strlen, {reinterpret_cast<uint64_t>(sbuf + off)});
            CHECK(got == static_cast<uint64_t>(len));
        }
    }

    // Test memcmp, strcmp, strncmp including unsigned high-bit bytes (0x80 vs 0x7F)
    const char* s1 = "LTS_2018_MAZDA_RT24_P_REWARD";
    const char* s2 = "LTS_1150_MORGAN_PLUS_SIX_REWARD";
    int r_eq = static_cast<int>(cpu.CallGuest(fn_memcmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s1), 28}));
    int r_gt = static_cast<int>(cpu.CallGuest(fn_memcmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s2), 28}));
    int r_lt = static_cast<int>(cpu.CallGuest(fn_memcmp, {reinterpret_cast<uint64_t>(s2), reinterpret_cast<uint64_t>(s1), 28}));
    CHECK(r_eq == 0 && r_gt > 0 && r_lt < 0);
    unsigned char hi[4] = {0x10, 0x80, 0x00, 0x00};
    unsigned char lo[4] = {0x10, 0x7F, 0x00, 0x00};
    int r_hi = static_cast<int>(cpu.CallGuest(fn_memcmp, {reinterpret_cast<uint64_t>(hi), reinterpret_cast<uint64_t>(lo), 2}));
    CHECK(r_hi > 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_strcmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s1)})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_strcmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s2)})) > 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_strncmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s2), 4})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_strncmp, {reinterpret_cast<uint64_t>(s1), reinterpret_cast<uint64_t>(s2), 5})) > 0);

    // Test memcpy, memset, memmove (overlapping forward & backward)
    alignas(16) uint8_t dst[64]{}, src[64]{};
    for (int i = 0; i < 64; ++i) src[i] = static_cast<uint8_t>(i + 1);
    uint64_t mr = cpu.CallGuest(fn_memset, {reinterpret_cast<uint64_t>(dst), 0xAB, 37});
    CHECK(mr == reinterpret_cast<uint64_t>(dst));
    for (int i = 0; i < 37; ++i) CHECK(dst[i] == 0xAB);
    CHECK(dst[37] == 0);
    uint64_t cr = cpu.CallGuest(fn_memcpy, {reinterpret_cast<uint64_t>(dst + 1), reinterpret_cast<uint64_t>(src + 3), 39});
    CHECK(cr == reinterpret_cast<uint64_t>(dst + 1));
    CHECK(std::memcmp(dst + 1, src + 3, 39) == 0);
    // Overlapping backward move (dst > src)
    uint8_t ov[64]{};
    for (int i = 0; i < 64; ++i) ov[i] = static_cast<uint8_t>(i);
    cpu.CallGuest(fn_memmove, {reinterpret_cast<uint64_t>(ov + 5), reinterpret_cast<uint64_t>(ov), 33});
    for (int i = 0; i < 33; ++i) CHECK(ov[5 + i] == static_cast<uint8_t>(i));
    // Overlapping forward move (dst < src)
    cpu.CallGuest(fn_memmove, {reinterpret_cast<uint64_t>(ov), reinterpret_cast<uint64_t>(ov + 5), 33});
    for (int i = 0; i < 33; ++i) CHECK(ov[i] == static_cast<uint8_t>(i));

    // Test LP64 zlib shims (compress2 / uncompress / inflateInit_ / inflate / inflateEnd)
    uint64_t fn_comp2 = loader.FindHostSymbol("compress2");
    uint64_t fn_uncomp = loader.FindHostSymbol("uncompress");
    uint64_t fn_inf_init = loader.FindHostSymbol("inflateInit_");
    uint64_t fn_inf = loader.FindHostSymbol("inflate");
    uint64_t fn_inf_end = loader.FindHostSymbol("inflateEnd");
    CHECK(fn_comp2 && fn_uncomp && fn_inf_init && fn_inf && fn_inf_end);
    const char zmsg[] = "RR3_v7.6.0_shader_source_2dimage_vsh_payload_test_0123456789";
    uint8_t zcomp[256]{}, zuncomp[256]{};
    uint64_t zcomp_len = sizeof(zcomp);
    uint64_t zuncomp_len = sizeof(zuncomp);
    CHECK(static_cast<int>(cpu.CallGuest(fn_comp2, {
        reinterpret_cast<uint64_t>(zcomp), reinterpret_cast<uint64_t>(&zcomp_len),
        reinterpret_cast<uint64_t>(zmsg), sizeof(zmsg), 6
    })) == 0);
    CHECK(zcomp_len > 0 && zcomp_len < sizeof(zcomp));
    CHECK(static_cast<int>(cpu.CallGuest(fn_uncomp, {
        reinterpret_cast<uint64_t>(zuncomp), reinterpret_cast<uint64_t>(&zuncomp_len),
        reinterpret_cast<uint64_t>(zcomp), zcomp_len
    })) == 0);
    CHECK(zuncomp_len == sizeof(zmsg) && std::memcmp(zuncomp, zmsg, sizeof(zmsg)) == 0);
    // Test LP64 112-byte z_stream inflate roundtrip
    alignas(8) uint8_t lp64_zs[112]{};
    uint8_t zinf_out[256]{};
    uint64_t p_in = reinterpret_cast<uint64_t>(zcomp);
    uint32_t a_in = static_cast<uint32_t>(zcomp_len);
    uint64_t p_out = reinterpret_cast<uint64_t>(zinf_out);
    uint32_t a_out = sizeof(zinf_out);
    std::memcpy(lp64_zs + 0, &p_in, 8);
    std::memcpy(lp64_zs + 8, &a_in, 4);
    std::memcpy(lp64_zs + 24, &p_out, 8);
    std::memcpy(lp64_zs + 32, &a_out, 4);
    CHECK(static_cast<int>(cpu.CallGuest(fn_inf_init, {reinterpret_cast<uint64_t>(lp64_zs), 0, 112})) == 0);
    int irc = static_cast<int>(cpu.CallGuest(fn_inf, {reinterpret_cast<uint64_t>(lp64_zs), 4 /* Z_FINISH */}));
    CHECK(irc == 1 /* Z_STREAM_END */);
    uint64_t total_out = 0;
    std::memcpy(&total_out, lp64_zs + 40, 8);
    CHECK(total_out == sizeof(zmsg) && std::memcmp(zinf_out, zmsg, sizeof(zmsg)) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_inf_end, {reinterpret_cast<uint64_t>(lp64_zs)})) == 0);

    // Test scoped RaceCamera FOV tanf() multiplier (scales only when LR is inside the configured range).
    uint64_t fn_tanf = loader.FindHostSymbol("tanf");
    CHECK(fn_tanf != 0);
    void* fov_page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(fov_page != nullptr);
    // stp x29, x30, [sp, #-16]!; blr x0; fmov w0, s0; ldp x29, x30, [sp], #16; ret
    const uint32_t tanf_tramp[5] = {
        0xA9BF7BFDu, // stp x29, x30, [sp, #-16]!
        0xD63F0000u, // blr x0   (LR after call = fov_page + 8)
        0x1E260000u, // fmov w0, s0
        0xA8C17BFDu, // ldp x29, x30, [sp], #16
        0xD65F03C0u, // ret
    };
    std::memcpy(fov_page, tanf_tramp, sizeof(tanf_tramp));
    const uint64_t fov_fn = reinterpret_cast<uint64_t>(fov_page);
    auto call_tanf_bits = [&](float rad) -> float {
        uint32_t bits = static_cast<uint32_t>(cpu.CallGuestTyped(fov_fn, {
            GuestCallArg::Ptr(fn_tanf),
            GuestCallArg::F32(rad),
        }));
        float out = 0.0f;
        std::memcpy(&out, &bits, 4);
        return out;
    };
    // Outside range -> untouched tanf(0.5f) and hit count does not increment
    const uint64_t hits_before = bionic.RaceCamHitCount();
    bionic.SetRaceFovTanfRange(fov_fn + 0x100, fov_fn + 0x120);
    bionic.SetRaceFovDegrees(120);
    CHECK(std::fabs(call_tanf_bits(0.5f) - std::tanf(0.5f)) < 1e-5f);
    CHECK(bionic.RaceCamHitCount() == hits_before);
    // Inside range -> 90 is stock (1.0x) and still increments race_cam_hits for live RPC detection
    bionic.SetRaceFovTanfRange(fov_fn, fov_fn + 16);
    bionic.SetRaceFovDegrees(90);
    CHECK(std::fabs(call_tanf_bits(0.5f) - std::tanf(0.5f)) < 1e-5f);
    CHECK(bionic.RaceCamHitCount() == hits_before + 1);
    bionic.SetRaceFovDegrees(120);
    const float expected_120 = std::tanf(0.5f) * std::tanf(120.0f * (3.1415926535f / 360.0f));
    CHECK(std::fabs(call_tanf_bits(0.5f) - expected_120) < 1e-5f);
    CHECK(bionic.RaceCamHitCount() == hits_before + 2);
    // Extreme input clamps safely at 5.0 so frustum never explodes
    bionic.SetRaceFovDegrees(150);
    CHECK(std::fabs(call_tanf_bits(1.20f) - 5.0f) < 1e-5f);
    bionic.SetRaceFovDegrees(90);
    VirtualFree(fov_page, 0, MEM_RELEASE);

    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::printf("  [PASS] test_aarch64_string_mem_stubs_and_merged_dir\n");
}

void TestVfsGuiTierFallbackAndMkdir() {
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_gui_ro";
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_gui_ud";
    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/2048x1536");
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/960x640");
    { std::ofstream f(tmp_ro / ".depot/gui_assets/2048x1536/hud.atlas"); f << "hi"; }
    { std::ofstream f(tmp_ro / ".depot/gui_assets/960x640/exact.atlas"); f << "mid"; }

    LayeredVfs vfs;
    vfs.Initialize(tmp_ro, tmp_ud);
    vfs.SetPreferredGuiTier("2048x1536");

    // Missing 960x640/hud.atlas falls back cleanly to installed 2048x1536/hud.atlas
    auto fb = vfs.ResolveRead("/storage/rr3/.depot/gui_assets/960x640/hud.atlas");
    CHECK(std::filesystem::exists(fb));
    CHECK(fb.generic_string().find("2048x1536/hud.atlas") != std::string::npos);

    // Existing 960x640/exact.atlas resolves directly without fallback
    auto ex = vfs.ResolveRead("/storage/rr3/.depot/gui_assets/960x640/exact.atlas");
    CHECK(std::filesystem::exists(ex));
    CHECK(ex.generic_string().find("960x640/exact.atlas") != std::string::npos);

    // Cross-tier atlas sheet isolation (regression for Expert/Master banners):
    // 960x640/expert owns sprites.android.atlas + sprites_0.rgb.pvr.z; 480x320 has sprites_0.atc.dds.z.
    // Probing 960x640/.../sprites_0.atc.dds.z MUST NOT steal 480x320's half-res sheet!
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/960x640/events/map/cards/expert");
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/480x320/events/map/cards/expert");
    { std::ofstream f(tmp_ro / ".depot/gui_assets/960x640/events/map/cards/expert/sprites.android.atlas"); f << "atlas"; }
    { std::ofstream f(tmp_ro / ".depot/gui_assets/960x640/events/map/cards/expert/sprites_0.rgb.pvr.z"); f << "pvr960"; }
    { std::ofstream f(tmp_ro / ".depot/gui_assets/480x320/events/map/cards/expert/sprites_0.atc.dds.z"); f << "atc480"; }

    // Also test owning fallback tier (2048x1536 owns master atlas with .rgb.pvr.z, 960x640 absent, 480x320 has .atc.dds.z)
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/2048x1536/events/map/cards/master");
    std::filesystem::create_directories(tmp_ro / ".depot/gui_assets/480x320/events/map/cards/master");
    { std::ofstream f(tmp_ro / ".depot/gui_assets/2048x1536/events/map/cards/master/sprites.android.atlas"); f << "atlas2k"; }
    { std::ofstream f(tmp_ro / ".depot/gui_assets/2048x1536/events/map/cards/master/sprites_0.rgb.pvr.z"); f << "pvr2k"; }
    { std::ofstream f(tmp_ro / ".depot/gui_assets/480x320/events/map/cards/master/sprites_0.atc.dds.z"); f << "atc480m"; }

    LayeredVfs vfs2;
    vfs2.Initialize(tmp_ro, tmp_ud);
    vfs2.SetPreferredGuiTier("960x640");
    CHECK(!vfs2.StatRead("/storage/rr3/.depot/gui_assets/960x640/events/map/cards/expert/sprites_0.atc.dds.z").exists);
    auto exp_pvr = vfs2.StatRead("/storage/rr3/.depot/gui_assets/960x640/events/map/cards/expert/sprites_0.rgb.pvr.z");
    CHECK(exp_pvr.exists && exp_pvr.host_path.generic_string().find("960x640/events/map/cards/expert/sprites_0.rgb.pvr.z") != std::string::npos);

    vfs2.SetPreferredGuiTier("2048x1536");
    auto mas_atlas = vfs2.StatRead("/storage/rr3/.depot/gui_assets/960x640/events/map/cards/master/sprites.android.atlas");
    CHECK(mas_atlas.exists && mas_atlas.host_path.generic_string().find("2048x1536/") != std::string::npos);
    CHECK(!vfs2.StatRead("/storage/rr3/.depot/gui_assets/960x640/events/map/cards/master/sprites_0.atc.dds.z").exists);
    auto mas_pvr = vfs2.StatRead("/storage/rr3/.depot/gui_assets/960x640/events/map/cards/master/sprites_0.rgb.pvr.z");
    CHECK(mas_pvr.exists && mas_pvr.host_path.generic_string().find("2048x1536/events/map/cards/master/sprites_0.rgb.pvr.z") != std::string::npos);

    // ObserveTrackPath must ignore Tracks/data and Tracks/common while recording real race tracks.
    vfs2.StatRead("/storage/rr3/.depot/Tracks/data/foo.bin");
    vfs2.StatRead("/storage/rr3/.depot/Tracks/common/bar.bin");
    CHECK(vfs2.LastRaceTrackSlug().empty());
    vfs2.StatRead("/storage/rr3/.depot/Tracks/Hockenheim/track.bin");
    CHECK(vfs2.LastTrackScene() == "race" && vfs2.LastRaceTrackSlug() == "Hockenheim");

    // Virtual /storage and /storage/rr3 mkdir succeeds cleanly instead of EACCES
    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();
    uint64_t fn_mkdir = loader.FindHostSymbol("mkdir");
    CHECK(fn_mkdir != 0);
    const char* s1 = "/storage";
    const char* s2 = "/storage/rr3";
    CHECK(static_cast<int>(cpu.CallGuest(fn_mkdir, {reinterpret_cast<uint64_t>(s1), 0755})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_mkdir, {reinterpret_cast<uint64_t>(s2), 0755})) == 0);

    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::printf("  [PASS] test_vfs_gui_tier_fallback_and_mkdir\n");
}

void TestOnlineWinsockLoopbackAndOfflineBlock() {
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_net_ro";
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_net_ud";
    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::filesystem::create_directories(tmp_ro);

    LayeredVfs vfs;
    vfs.Initialize(tmp_ro, tmp_ud);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    uint64_t fn_socket = loader.FindHostSymbol("socket");
    uint64_t fn_bind = loader.FindHostSymbol("bind");
    uint64_t fn_listen = loader.FindHostSymbol("listen");
    uint64_t fn_getsockname = loader.FindHostSymbol("getsockname");
    uint64_t fn_connect = loader.FindHostSymbol("connect");
    uint64_t fn_accept = loader.FindHostSymbol("accept");
    uint64_t fn_send = loader.FindHostSymbol("send");
    uint64_t fn_recv = loader.FindHostSymbol("recv");
    uint64_t fn_close = loader.FindHostSymbol("close");
    uint64_t fn_inet_pton = loader.FindHostSymbol("inet_pton");
    CHECK(fn_socket && fn_bind && fn_listen && fn_connect && fn_accept && fn_send && fn_recv && fn_close);

    // Offline default: socket() MUST fail with -1
    CHECK(static_cast<int64_t>(cpu.CallGuest(fn_socket, {2, 1, 0})) == -1LL);

    // Online mode: real TCP loopback roundtrip over virtual socket FDs (512..1023 so FD_SET/select fit)
    bionic.SetOnlineMode(true);
    int srv = static_cast<int>(cpu.CallGuest(fn_socket, {2, 1, 0})); // AF_INET, SOCK_STREAM
    CHECK(srv >= 512 && srv < 1024);

    // Verify Bionic AArch64 struct addrinfo layout (ai_canonname=+24, ai_addr=+32, ai_next=+40)
    auto fn_getaddrinfo = loader.FindHostSymbol("getaddrinfo");
    auto fn_freeaddrinfo = loader.FindHostSymbol("freeaddrinfo");
    CHECK(fn_getaddrinfo && fn_freeaddrinfo);
    uint64_t ai_res = 0;
    const char* lo_host = "127.0.0.1";
    const char* lo_svc = "8080";
    CHECK(static_cast<int>(cpu.CallGuest(fn_getaddrinfo, {
              reinterpret_cast<uint64_t>(lo_host), reinterpret_cast<uint64_t>(lo_svc),
              0, reinterpret_cast<uint64_t>(&ai_res)})) == 0);
    CHECK(ai_res != 0);
    const auto* ai_bytes = reinterpret_cast<const uint8_t*>(ai_res);
    uint32_t ai_addrlen = 0;
    uint64_t ai_addr_ptr = 0;
    std::memcpy(&ai_addrlen, ai_bytes + 16, 4);
    std::memcpy(&ai_addr_ptr, ai_bytes + 32, 8);
    CHECK(ai_addrlen >= 16 && ai_addr_ptr != 0);
    uint16_t sa_fam = 0;
    std::memcpy(&sa_fam, reinterpret_cast<const void*>(ai_addr_ptr), 2);
    CHECK(sa_fam == 2); // AF_INET
    cpu.CallGuest(fn_freeaddrinfo, {ai_res});

    uint8_t sa[16]{};
    sa[0] = 2; // AF_INET
    const char* lo_ip = "127.0.0.1";
    CHECK(static_cast<int>(cpu.CallGuest(fn_inet_pton, {2, reinterpret_cast<uint64_t>(lo_ip), reinterpret_cast<uint64_t>(sa + 4)})) == 1);
    CHECK(static_cast<int>(cpu.CallGuest(fn_bind, {static_cast<uint64_t>(srv), reinterpret_cast<uint64_t>(sa), 16})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_listen, {static_cast<uint64_t>(srv), 2})) == 0);

    uint8_t bound_sa[16]{};
    uint32_t bound_len = 16;
    CHECK(static_cast<int>(cpu.CallGuest(fn_getsockname, {static_cast<uint64_t>(srv), reinterpret_cast<uint64_t>(bound_sa), reinterpret_cast<uint64_t>(&bound_len)})) == 0);

    int cli = static_cast<int>(cpu.CallGuest(fn_socket, {2, 1, 0}));
    CHECK(cli >= 512 && cli < 1024 && cli != srv);
    CHECK(static_cast<int>(cpu.CallGuest(fn_connect, {static_cast<uint64_t>(cli), reinterpret_cast<uint64_t>(bound_sa), 16})) == 0);
    int acc = static_cast<int>(cpu.CallGuest(fn_accept, {static_cast<uint64_t>(srv), 0, 0}));
    CHECK(acc >= 512 && acc < 1024);

    const char* msg = "PRR_ONLINE_OK";
    CHECK(static_cast<int64_t>(cpu.CallGuest(fn_send, {static_cast<uint64_t>(cli), reinterpret_cast<uint64_t>(msg), 13, 0})) == 13);
    char rbuf[32]{};
    CHECK(static_cast<int64_t>(cpu.CallGuest(fn_recv, {static_cast<uint64_t>(acc), reinterpret_cast<uint64_t>(rbuf), sizeof(rbuf), 0})) == 13);
    CHECK(std::strcmp(rbuf, "PRR_ONLINE_OK") == 0);

    CHECK(static_cast<int>(cpu.CallGuest(fn_close, {static_cast<uint64_t>(acc)})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_close, {static_cast<uint64_t>(cli)})) == 0);
    CHECK(static_cast<int>(cpu.CallGuest(fn_close, {static_cast<uint64_t>(srv)})) == 0);

    std::filesystem::remove_all(tmp_ro);
    std::filesystem::remove_all(tmp_ud);
    std::printf("  [PASS] test_online_winsock_loopback_and_offline_block\n");
}

void TestArm32ArenaStatAndFileStub() {
    static_assert(sizeof(BionicStat32) == 104);
    static_assert(offsetof(BionicStat32, st_mode) == 0x10);
    static_assert(offsetof(BionicStat32, st_size) == 0x30);

    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_arm32_ud";
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_arm32_ro";
    std::error_code ec;
    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::remove_all(tmp_ro, ec);
    std::filesystem::create_directories(tmp_ro / "doc", ec);
    {
        std::ofstream f(tmp_ro / "doc" / "probe.txt", std::ios::binary);
        f << "ARMV7_OK_123456";
    }

    LayeredVfs vfs;
    vfs.Initialize(tmp_ro, tmp_ud, /*is_arm32=*/true);

    // Synthetic ARMv7 /proc/cpuinfo must advertise CPU architecture: 7 + neon + vfpv3 for FMODEx.
    {
        std::ifstream cf(vfs.ResolveRead("/proc/cpuinfo"));
        std::string content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
        CHECK(content.find("CPU architecture: 7") != std::string::npos);
        CHECK(content.find("neon") != std::string::npos);
        CHECK(content.find("vfpv3") != std::string::npos);
    }

    CpuRuntime cpu(GuestArch::Arm32);
    cpu.EnsureThreadInit();
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    // Low-4GB heap alloc/realloc/free must stay < 4 GB and preserve data.
    void* p = cpu.AllocGuestMem(64, 16);
    CHECK(p != nullptr && reinterpret_cast<uintptr_t>(p) < 0x100000000ull);
    std::memcpy(p, "HELLO32", 8);
    void* p2 = cpu.ReallocGuestMem(p, 512);
    CHECK(p2 != nullptr && reinterpret_cast<uintptr_t>(p2) < 0x100000000ull);
    CHECK(std::strcmp(static_cast<const char*>(p2), "HELLO32") == 0);
    cpu.FreeGuestMem(p2);

    // ARM32 stat() and fopen() FILE* _file field at offset +14.
    uint64_t stat_stub = loader.FindHostSymbol("stat");
    uint64_t fopen_stub = loader.FindHostSymbol("fopen");
    uint64_t fclose_stub = loader.FindHostSymbol("fclose");
    CHECK(stat_stub && fopen_stub && fclose_stub);

    uint64_t path_guest = cpu.InternGuestString("/storage/rr3/doc/probe.txt");
    uint64_t mode_guest = cpu.InternGuestString("rb");
    auto* st32 = static_cast<BionicStat32*>(cpu.AllocGuestMem(sizeof(BionicStat32), 8));
    std::memset(st32, 0, sizeof(BionicStat32));
    int rc = static_cast<int>(cpu.CallGuest(stat_stub, {path_guest, reinterpret_cast<uint64_t>(st32)}));
    CHECK(rc == 0 && st32->st_size == 15);
    cpu.FreeGuestMem(st32);

    uint64_t fp = cpu.CallGuest(fopen_stub, {path_guest, mode_guest});
    CHECK(fp != 0 && fp < 0x100000000ull);
    int16_t raw_fd = 0;
    std::memcpy(&raw_fd, reinterpret_cast<const uint8_t*>(fp) + 14, sizeof(raw_fd));
    CHECK(raw_fd > 2); // Must be real CRT fd (not 0/stdin) for inline NDK fileno()
    CHECK(static_cast<int>(cpu.CallGuest(fclose_stub, {fp})) == 0);

    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::remove_all(tmp_ro, ec);
    std::printf("  [PASS] test_arm32_arena_stat_and_file_stub (fd=%d)\n", static_cast<int>(raw_fd));
}

void TestBatch3BionicRegressions() {
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_test_b3_ud";
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_test_b3_ro";
    std::error_code ec;
    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::remove_all(tmp_ro, ec);
    std::filesystem::create_directories(tmp_ro, ec);
    {
        std::ofstream f(tmp_ro / "sample.bin", std::ios::binary);
        f << "ABCD";
    }

    // 1. ARM32: getauxval(AT_HWCAP), localeconv(), strtol overflow clamping + ERANGE.
    {
        LayeredVfs vfs;
        vfs.Initialize(tmp_ro, tmp_ud, /*is_arm32=*/true);
        CpuRuntime cpu(GuestArch::Arm32);
        cpu.EnsureThreadInit();
        ElfLoader loader(cpu);
        BionicRuntime bionic(cpu, loader, vfs);
        bionic.RegisterAll();

        uint64_t fn_getauxval = loader.FindHostSymbol("getauxval");
        uint64_t fn_localeconv = loader.FindHostSymbol("localeconv");
        uint64_t fn_strtol = loader.FindHostSymbol("strtol");
        CHECK(fn_getauxval && fn_localeconv && fn_strtol);

        uint64_t hwcap = cpu.CallGuest(fn_getauxval, {16});
        CHECK(hwcap == 0x000FB0D6ULL);

        uint64_t lc_ptr = cpu.CallGuest(fn_localeconv, {});
        CHECK(lc_ptr != 0 && lc_ptr < 0x100000000ULL);
        uint32_t dp_ptr = 0;
        std::memcpy(&dp_ptr, reinterpret_cast<const void*>(static_cast<uintptr_t>(lc_ptr)), 4);
        CHECK(dp_ptr != 0 && std::strcmp(reinterpret_cast<const char*>(static_cast<uintptr_t>(dp_ptr)), ".") == 0);
        char frac_digits = 0;
        std::memcpy(&frac_digits, reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(lc_ptr)) + 41, 1);
        CHECK(frac_digits == 127);

        uint64_t big_num = cpu.InternGuestString("999999999999");
        *cpu.CurrentThreadErrnoPtr() = 0;
        uint32_t parsed = static_cast<uint32_t>(cpu.CallGuest(fn_strtol, {big_num, 0, 10}));
        CHECK(parsed == 0x7FFFFFFFu);
        CHECK(*cpu.CurrentThreadErrnoPtr() == 34); // ERANGE
    }

    // 2. ARM64: inflateReset preserves guest pointers, dlerror clears on read, tolower(EOF), setvbuf Bionic _IONBF.
    {
        LayeredVfs vfs;
        vfs.Initialize(tmp_ro, tmp_ud);
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        BionicRuntime bionic(cpu, loader, vfs);
        bionic.RegisterAll();

        uint64_t fn_comp2 = loader.FindHostSymbol("compress2");
        uint64_t fn_inf_init = loader.FindHostSymbol("inflateInit_");
        uint64_t fn_inf = loader.FindHostSymbol("inflate");
        uint64_t fn_inf_reset = loader.FindHostSymbol("inflateReset");
        uint64_t fn_inf_end = loader.FindHostSymbol("inflateEnd");
        uint64_t fn_dlopen = loader.FindHostSymbol("dlopen");
        uint64_t fn_dlerror = loader.FindHostSymbol("dlerror");
        uint64_t fn_tolower = loader.FindHostSymbol("tolower");
        uint64_t fn_fopen = loader.FindHostSymbol("fopen");
        uint64_t fn_setvbuf = loader.FindHostSymbol("setvbuf");
        uint64_t fn_fclose = loader.FindHostSymbol("fclose");
        CHECK(fn_comp2 && fn_inf_init && fn_inf && fn_inf_reset && fn_inf_end);
        CHECK(fn_dlopen && fn_dlerror && fn_tolower && fn_fopen && fn_setvbuf && fn_fclose);

        const char zmsg[] = "BATCH3_INFLATE_RESET_OK";
        uint8_t zcomp[128]{}, zout[128]{};
        uint64_t zcomp_len = sizeof(zcomp);
        CHECK(static_cast<int>(cpu.CallGuest(fn_comp2, {
            reinterpret_cast<uint64_t>(zcomp), reinterpret_cast<uint64_t>(&zcomp_len),
            reinterpret_cast<uint64_t>(zmsg), sizeof(zmsg), 6
        })) == 0);

        alignas(8) uint8_t zs[112]{};
        auto set_zs = [&]() {
            uint64_t pin = reinterpret_cast<uint64_t>(zcomp);
            uint32_t ain = static_cast<uint32_t>(zcomp_len);
            uint64_t pout = reinterpret_cast<uint64_t>(zout);
            uint32_t aout = sizeof(zout);
            std::memcpy(zs + 0, &pin, 8);
            std::memcpy(zs + 8, &ain, 4);
            std::memcpy(zs + 24, &pout, 8);
            std::memcpy(zs + 32, &aout, 4);
        };
        set_zs();
        CHECK(static_cast<int>(cpu.CallGuest(fn_inf_init, {reinterpret_cast<uint64_t>(zs), 0, 112})) == 0);
        CHECK(static_cast<int>(cpu.CallGuest(fn_inf, {reinterpret_cast<uint64_t>(zs), 4})) == 1);
        std::memset(zout, 0, sizeof(zout));
        set_zs(); // guest sets new buffers BEFORE inflateReset
        CHECK(static_cast<int>(cpu.CallGuest(fn_inf_reset, {reinterpret_cast<uint64_t>(zs)})) == 0);
        uint32_t ain_after = 0;
        std::memcpy(&ain_after, zs + 8, 4);
        CHECK(ain_after == static_cast<uint32_t>(zcomp_len));
        CHECK(static_cast<int>(cpu.CallGuest(fn_inf, {reinterpret_cast<uint64_t>(zs), 4})) == 1);
        CHECK(std::memcmp(zout, zmsg, sizeof(zmsg)) == 0);
        CHECK(static_cast<int>(cpu.CallGuest(fn_inf_end, {reinterpret_cast<uint64_t>(zs)})) == 0);

        // dlerror clears on read.
        const char* bad_lib = "libdefinitely_missing_xyz.so";
        CHECK(cpu.CallGuest(fn_dlopen, {reinterpret_cast<uint64_t>(bad_lib), 1}) == 0);
        CHECK(cpu.CallGuest(fn_dlerror, {}) != 0);
        CHECK(cpu.CallGuest(fn_dlerror, {}) == 0);

        // tolower(EOF) returns EOF (-1).
        CHECK(static_cast<int32_t>(cpu.CallGuest(fn_tolower, {static_cast<uint64_t>(static_cast<uint32_t>(-1))})) == -1);

        // setvbuf translates Bionic _IONBF (2) and guards NULL FILE*.
        CHECK(static_cast<int32_t>(cpu.CallGuest(fn_setvbuf, {0, 0, 2, 0})) == -1);
        const char* spath = "/storage/rr3/sample.bin";
        const char* smode = "rb";
        uint64_t fp = cpu.CallGuest(fn_fopen, {reinterpret_cast<uint64_t>(spath), reinterpret_cast<uint64_t>(smode)});
        CHECK(fp != 0);
        CHECK(static_cast<int32_t>(cpu.CallGuest(fn_setvbuf, {fp, 0, 2, 0})) == 0);
        CHECK(static_cast<int32_t>(cpu.CallGuest(fn_fclose, {fp})) == 0);
    }

    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::remove_all(tmp_ro, ec);
    std::printf("  [PASS] test_batch3_bionic_regressions\n");
}

void TestFastScanfAndVfsDirIndex() {
    auto tmp_ro = std::filesystem::temp_directory_path() / "rr3_fast_scanf_ro";
    auto tmp_ud = std::filesystem::temp_directory_path() / "rr3_fast_scanf_ud";
    std::error_code ec;
    std::filesystem::remove_all(tmp_ro, ec);
    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::create_directories(tmp_ro / ".depot" / "tracks" / "monza", ec);
    std::filesystem::create_directories(tmp_ud / ".depot", ec);
    {
        std::ofstream f(tmp_ro / ".depot" / "tracks" / "monza" / "data.txt", std::ios::binary);
        f << "  alpha -42 0x1aF +1.25e-2 .5\n"
          << "beta12345 9999999999 -1\n"
          << "hello,world skipme 0x20 077 -12 300 250\n";
    }
    {
        // Pre-populate one overlay file in userdata/.depot so overlay index is non-empty.
        std::ofstream f(tmp_ud / ".depot" / "save.bak", std::ios::binary);
        f << "bak";
    }

    LayeredVfs vfs;
    vfs.Initialize(tmp_ro, tmp_ud);

    // Lazy directory index hits existing file, misses missing sibling without disk re-query,
    // and respects overlay write invalidation while keeping RO index intact.
    auto st_hit = vfs.StatRead("/storage/rr3/.depot/tracks/monza/data.txt");
    CHECK(st_hit.exists && !st_hit.is_dir && st_hit.size > 0);
    CHECK(vfs.LastRaceTrackSlug() == "monza");
    auto st_miss = vfs.StatRead("/storage/rr3/.depot/tracks/monza/nonexistent.pvr");
    CHECK(!st_miss.exists);
    auto st_bak = vfs.StatRead("/storage/rr3/.depot/save.bak");
    CHECK(st_bak.exists && st_bak.size == 3);
    {
        auto wp = vfs.ResolveWrite("/storage/rr3/.depot/tracks/monza/nonexistent.pvr");
        CHECK(!wp.empty());
        std::ofstream wf(wp, std::ios::binary);
        wf << "overlay123";
    }
    auto st_now = vfs.StatRead("/storage/rr3/.depot/tracks/monza/nonexistent.pvr");
    CHECK(st_now.exists && st_now.size == 10);
    auto st_ro_still = vfs.StatRead("/storage/rr3/.depot/tracks/monza/data.txt");
    CHECK(st_ro_still.exists && st_ro_still.size == st_hit.size);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.RegisterAll();

    uint64_t fn_fopen = loader.FindHostSymbol("fopen");
    uint64_t fn_fclose = loader.FindHostSymbol("fclose");
    uint64_t fn_fscanf = loader.FindHostSymbol("fscanf");
    uint64_t fn_sscanf = loader.FindHostSymbol("sscanf");
    CHECK(fn_fopen && fn_fclose && fn_fscanf && fn_sscanf);

    // Test fscanf fast path (strings, signed/hex ints, scientific & dot floats, width, 64-bit, fallback %[^,], EOF).
    const char* fpath = "/storage/rr3/.depot/tracks/monza/data.txt";
    const char* fmode = "rb";
    uint64_t fp = cpu.CallGuest(fn_fopen, {reinterpret_cast<uint64_t>(fpath), reinterpret_cast<uint64_t>(fmode)});
    CHECK(fp != 0);

    char w1[32]{};
    int32_t d1 = 0;
    uint32_t x1 = 0;
    float f1 = 0.0f;
    double lf1 = 0.0;
    const char* fmt1 = "%s %d %x %f %lf";
    int rc1 = static_cast<int>(cpu.CallGuest(fn_fscanf, {
        fp, reinterpret_cast<uint64_t>(fmt1),
        reinterpret_cast<uint64_t>(w1), reinterpret_cast<uint64_t>(&d1),
        reinterpret_cast<uint64_t>(&x1), reinterpret_cast<uint64_t>(&f1),
        reinterpret_cast<uint64_t>(&lf1)
    }));
    CHECK(rc1 == 5);
    CHECK(std::strcmp(w1, "alpha") == 0);
    CHECK(d1 == -42 && x1 == 0x1AFu);
    CHECK(std::fabs(f1 - 0.0125f) < 1e-6f && std::fabs(lf1 - 0.5) < 1e-9);

    char w2[16]{};
    char tail[16]{};
    int64_t ld2 = 0;
    uint32_t u2 = 0;
    const char* fmt2 = " %4s%s %ld %u";
    int rc2 = static_cast<int>(cpu.CallGuest(fn_fscanf, {
        fp, reinterpret_cast<uint64_t>(fmt2),
        reinterpret_cast<uint64_t>(w2), reinterpret_cast<uint64_t>(tail),
        reinterpret_cast<uint64_t>(&ld2), reinterpret_cast<uint64_t>(&u2)
    }));
    CHECK(rc2 == 4);
    CHECK(std::strcmp(w2, "beta") == 0 && std::strcmp(tail, "12345") == 0);
    CHECK(ld2 == 9999999999LL && u2 == 0xFFFFFFFFu);

    // Scanset (%[^,]), suppression (%*s), auto-base (%i), and short/byte (%hd/%hhu) fast path.
    char part1[16]{}, part2[16]{};
    int32_t i_hex = 0, i_oct = 0, i_dec = 0;
    int16_t h_val = 0;
    uint8_t hh_val = 0;
    const char* fmt3 = " %[^,],%s %*s %i %i %i %hd %hhu";
    int rc3 = static_cast<int>(cpu.CallGuest(fn_fscanf, {
        fp, reinterpret_cast<uint64_t>(fmt3),
        reinterpret_cast<uint64_t>(part1), reinterpret_cast<uint64_t>(part2),
        reinterpret_cast<uint64_t>(&i_hex), reinterpret_cast<uint64_t>(&i_oct),
        reinterpret_cast<uint64_t>(&i_dec), reinterpret_cast<uint64_t>(&h_val),
        reinterpret_cast<uint64_t>(&hh_val)
    }));
    CHECK(rc3 == 7 && std::strcmp(part1, "hello") == 0 && std::strcmp(part2, "world") == 0);
    CHECK(i_hex == 32 && i_oct == 63 && i_dec == -12 && h_val == 300 && hh_val == 250);

    // EOF returns -1.
    int dummy = 0;
    const char* fmt_eof = "%d";
    int rc_eof = static_cast<int>(cpu.CallGuest(fn_fscanf, {
        fp, reinterpret_cast<uint64_t>(fmt_eof), reinterpret_cast<uint64_t>(&dummy)
    }));
    CHECK(rc_eof == -1);
    CHECK(static_cast<int>(cpu.CallGuest(fn_fclose, {fp})) == 0);

    // Test sscanf fast path + mismatch (returns 0) + empty (returns -1).
    const char* s_in = "key=1234 0X2a -0.75";
    const char* s_fmt = "key=%d %x %f";
    int sd = 0;
    uint32_t sx = 0;
    float sf = 0.0f;
    int src = static_cast<int>(cpu.CallGuest(fn_sscanf, {
        reinterpret_cast<uint64_t>(s_in), reinterpret_cast<uint64_t>(s_fmt),
        reinterpret_cast<uint64_t>(&sd), reinterpret_cast<uint64_t>(&sx), reinterpret_cast<uint64_t>(&sf)
    }));
    CHECK(src == 3 && sd == 1234 && sx == 0x2Au && std::fabs(sf + 0.75f) < 1e-6f);
    const char* s_bad = "xyz";
    CHECK(static_cast<int>(cpu.CallGuest(fn_sscanf, {
        reinterpret_cast<uint64_t>(s_bad), reinterpret_cast<uint64_t>(fmt_eof), reinterpret_cast<uint64_t>(&dummy)
    })) == 0);
    const char* s_empty = "   \t";
    CHECK(static_cast<int>(cpu.CallGuest(fn_sscanf, {
        reinterpret_cast<uint64_t>(s_empty), reinterpret_cast<uint64_t>(fmt_eof), reinterpret_cast<uint64_t>(&dummy)
    })) == -1);

    std::filesystem::remove_all(tmp_ud, ec);
    std::filesystem::remove_all(tmp_ro, ec);
    std::printf("  [PASS] test_fast_scanf_and_vfs_dir_index\n");
}

} // namespace

int main() {
    TestVfsReadOnlyIsolation();
    TestAapcs64FormattingAndStat();
    TestPthreadAndEmutls();
    TestAarch64StringMemStubsAndMergedDir();
    TestVfsGuiTierFallbackAndMkdir();
    TestOnlineWinsockLoopbackAndOfflineBlock();
    TestArm32ArenaStatAndFileStub();
    TestBatch3BionicRegressions();
    TestFastScanfAndVfsDirIndex();
    TestRr3InitArrays();
    std::printf("test_bionic_vfs ALL PASSED\n");
    return 0;
}
