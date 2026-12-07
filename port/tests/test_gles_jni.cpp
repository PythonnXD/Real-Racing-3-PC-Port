#include "config.h"
#include "cpu_dynarmic.h"
#include "discord_rpc.h"
#include "elf_loader.h"
#include "gles_bridge.h"
#include "java_firemint.h"
#include "jni_env.h"
#include "movie_player.h"
#include "vfs.h"

#include <SDL.h>
#include <SDL_syswm.h>
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace {

void* AllocExecPage(const std::vector<uint32_t>& insns) {
    void* p = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(p != nullptr);
    std::memcpy(p, insns.data(), insns.size() * sizeof(uint32_t));
    return p;
}

void test_angle_and_guest_gl() {
    SDL_SetMainReady();
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    SDL_Window* win = SDL_CreateWindow("RR3 GL Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                       320, 240, SDL_WINDOW_HIDDEN);
    CHECK(win != nullptr);
    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    CHECK(SDL_GetWindowWMInfo(win, &wm));
    CHECK(wm.info.win.window != nullptr);

    CpuRuntime cpu;
    ElfLoader loader(cpu);
    GlesBridge gles(cpu);

    PcConfig cfg{};
    cfg.width = 320;
    cfg.height = 240;
    cfg.render_scale = 1.0f;
    cfg.anisotropy = 16;
    cfg.msaa_samples = 0;
    cfg.vsync = false;

    CHECK(gles.Init(wm.info.win.window, 320, 240, cfg));
    gles.RegisterSymbols(loader);

    std::string renderer = gles.GlRenderer();
    CHECK(!renderer.empty());
    CHECK(renderer.find("ANGLE") != std::string::npos);

    // Guest AArch64 routine: calls glGetString(GL_RENDERER=0x1F01) passed as function ptr in X0.
    std::vector<uint32_t> code = {
        0xAA0003E1, // mov x1, x0
        0x5283E020, // mov w0, #0x1f01
        0xD61F0020, // br  x1
    };
    void* page = AllocExecPage(code);
    uint64_t gl_get_str = loader.FindHostSymbol("glGetString");
    CHECK(gl_get_str != 0);

    uint64_t ret_ptr = cpu.CallGuest(reinterpret_cast<uint64_t>(page), {gl_get_str});
    CHECK(ret_ptr != 0);
    const char* guest_renderer = reinterpret_cast<const char*>(static_cast<uintptr_t>(ret_ptr));
    CHECK(std::strcmp(guest_renderer, renderer.c_str()) == 0);

    // Verify dynamic eglGetProcAddress returns a guest SVC stub (NOT raw host x86_64 pointer)
    uint64_t egl_gpa = loader.FindHostSymbol("eglGetProcAddress");
    CHECK(egl_gpa != 0);
    const char* ext_name = "glBindVertexArrayOES";
    uint64_t vao_stub = cpu.CallGuest(egl_gpa, {reinterpret_cast<uint64_t>(ext_name)});
    if (vao_stub != 0) {
        uint32_t first_insn = *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(vao_stub));
        CHECK((first_insn & 0xFFE0001Fu) == 0xD4000001u);
    }

    // Verify clear + readback via guest glClearColor(0.0, 1.0, 0.0, 1.0) & glClear(GL_COLOR_BUFFER_BIT)
    uint64_t gl_clear_color = loader.FindHostSymbol("glClearColor");
    uint64_t gl_clear = loader.FindHostSymbol("glClear");
    CHECK(gl_clear_color && gl_clear);
    std::vector<uint32_t> clear_code = {
        0x1E2703E0, // fmov s0, wzr (0.0f)
        0x1E2E1001, // fmov s1, #1.0 (1.0f)
        0x1E2703E2, // fmov s2, wzr (0.0f)
        0x1E2E1003, // fmov s3, #1.0 (1.0f)
        0xD61F0000, // br x0
    };
    void* clear_page = AllocExecPage(clear_code);
    cpu.CallGuest(reinterpret_cast<uint64_t>(clear_page), {gl_clear_color});
    cpu.CallGuest(gl_clear, {0x00004000ULL}); // GL_COLOR_BUFFER_BIT

    std::vector<uint8_t> rgba;
    int rw = 0, rh = 0;
    CHECK(gles.ReadPixelsRgba(rgba, rw, rh));
    CHECK(rw == 320 && rh == 240);
    size_t mid = (static_cast<size_t>(120) * 320 + 160) * 4;
    CHECK(rgba[mid + 0] == 0 && rgba[mid + 1] == 255 && rgba[mid + 2] == 0);

    // Draw the top-left FPS overlay onto the green backbuffer and check both pill background and glyphs.
    gles.SetOverlayText("60.0 FPS | 16.7 ms");
    CHECK(gles.ReadPixelsRgba(rgba, rw, rh, true, true));
    CHECK(rgba[mid + 0] == 0 && rgba[mid + 1] == 255 && rgba[mid + 2] == 0);
    int dark_bg_px = 0, bright_glyph_px = 0;
    for (int y = 12; y < 44; ++y) {
        for (int x = 12; x < 240; ++x) {
            const size_t idx = (static_cast<size_t>(y) * rw + x) * 4;
            if (rgba[idx + 1] < 100 && rgba[idx + 0] < 80) ++dark_bg_px;
            if (rgba[idx + 0] > 200 && rgba[idx + 1] > 200 && rgba[idx + 2] > 200) ++bright_glyph_px;
        }
    }
    CHECK(dark_bg_px > 400);
    CHECK(bright_glyph_px > 120);

    // Clearing the overlay text disables drawing and leaves a fresh clear untouched.
    gles.SetOverlayText("");
    cpu.CallGuest(gl_clear, {0x00004000ULL});
    CHECK(gles.ReadPixelsRgba(rgba, rw, rh, true, true));
    const size_t corner = (static_cast<size_t>(22) * rw + 28) * 4;
    CHECK(rgba[corner + 0] == 0 && rgba[corner + 1] == 255 && rgba[corner + 2] == 0);

    // Bottom-center input telemetry pill: cyan steering bar + red brake + green throttle.
    gles.SetInputTelemetry(true, 0.75f, 1.0f, 0.50f);
    CHECK(gles.ReadPixelsRgba(rgba, rw, rh, true, true));
    int cyan_px = 0, red_px = 0, tel_dark_px = 0;
    for (int y = rh - 64; y < rh - 8; ++y) {
        for (int x = 40; x < rw - 40; ++x) {
            const size_t idx = (static_cast<size_t>(y) * rw + x) * 4;
            if (rgba[idx + 2] > 200 && rgba[idx + 1] > 150 && rgba[idx + 0] < 100) ++cyan_px;
            if (rgba[idx + 0] > 200 && rgba[idx + 1] < 100 && rgba[idx + 2] < 100) ++red_px;
            if (rgba[idx + 0] < 40 && rgba[idx + 1] < 80 && rgba[idx + 2] < 60) ++tel_dark_px;
        }
    }
    CHECK(cyan_px > 200);
    CHECK(red_px > 60);
    CHECK(tel_dark_px > 800);
    gles.SetInputTelemetry(false, 0.0f, 0.0f, 0.0f);

    std::printf("  [PASS] test_angle_and_guest_gl (renderer='%s', aniso=%.0fx, clear_px=(%u,%u,%u), overlay_bg=%d, overlay_glyph=%d)\n",
                renderer.c_str(), gles.AppliedAnisotropy(), rgba[mid], rgba[mid + 1], rgba[mid + 2],
                dark_bg_px, bright_glyph_px);

    VirtualFree(page, 0, MEM_RELEASE);
    VirtualFree(clear_page, 0, MEM_RELEASE);
    gles.Shutdown();
    SDL_DestroyWindow(win);
    SDL_Quit();
}

void test_fake_jvm_roundtrip() {
    CpuRuntime cpu;
    FakeJvm jvm(cpu);

    JniClassDef cls;
    cls.name = "com/firemint/realracing/TestBridge";
    cls.static_methods["compute:(Ljava/lang/String;IF)I"] =
        [](FakeJvm& j, uint64_t, const std::vector<JniVal>& args) {
            CHECK(args.size() == 3);
            std::string s = j.GetStringUtf(args[0].AsObj());
            int32_t k = args[1].AsInt();
            float f = args[2].AsFloat();
            int32_t ans = static_cast<int32_t>(s.size()) * 100 + k + static_cast<int32_t>(f * 10.0f);
            return JniVal::Int(ans);
        };
    jvm.RegisterJniClass(std::move(cls));

    std::vector<uint32_t> code = {
        0xA9BB7BFD, // stp x29, x30, [sp, #-80]!
        0xA90153F3, // stp x19, x20, [sp, #16]
        0xA9025BF5, // stp x21, x22, [sp, #32]
        0xA90363F7, // stp x23, x24, [sp, #48]
        0xAA0003F3, // mov x19, x0 (env)
        0xAA0203F5, // mov x21, x2 (mname)
        0xAA0303F6, // mov x22, x3 (msig)
        0xAA0403F7, // mov x23, x4 (text)
        0xF9400274, // ldr x20, [x19] (vtable = *env)

        // FindClass(env, cls_name) -> x24 = cls
        0xF9401A88, // ldr x8, [x20, #0x30]
        0xD63F0100, // blr x8
        0xAA0003F8, // mov x24, x0

        // GetStaticMethodID(env, cls, mname, msig) -> x21 = mid
        0xAA1303E0, // mov x0, x19
        0xAA1803E1, // mov x1, x24
        0xAA1503E2, // mov x2, x21
        0xAA1603E3, // mov x3, x22
        0xF941C688, // ldr x8, [x20, #0x388]
        0xD63F0100, // blr x8
        0xAA0003F5, // mov x21, x0

        // NewStringUTF(env, text) -> x22 = jstr
        0xAA1303E0, // mov x0, x19
        0xAA1703E1, // mov x1, x23
        0xF9429E88, // ldr x8, [x20, #0x538]
        0xD63F0100, // blr x8
        0xAA0003F6, // mov x22, x0

        // CallStaticIntMethod(env, cls, mid, jstr, 17, (double)2.5)
        0xAA1303E0, // mov x0, x19
        0xAA1803E1, // mov x1, x24
        0xAA1503E2, // mov x2, x21
        0xAA1603E3, // mov x3, x22
        0xD2800224, // mov x4, #17
        0x1E609000, // fmov d0, #2.5
        0xF9420688, // ldr x8, [x20, #0x408]
        0xD63F0100, // blr x8

        // Epilogue
        0xA94363F7, // ldp x23, x24, [sp, #48]
        0xA9425BF5, // ldp x21, x22, [sp, #32]
        0xA94153F3, // ldp x19, x20, [sp, #16]
        0xA8C57BFD, // ldp x29, x30, [sp], #80
        0xD65F03C0, // ret
    };
    void* page = AllocExecPage(code);

    const char* cname = "com/firemint/realracing/TestBridge";
    const char* mname = "compute";
    const char* msig = "(Ljava/lang/String;IF)I";
    const char* text = "RR3PC"; // len=5 -> 5*100 + 17 + 25 = 542

    uint64_t res = cpu.CallGuest(reinterpret_cast<uint64_t>(page), {
        jvm.GetJniEnvGuestPtr(),
        reinterpret_cast<uint64_t>(cname),
        reinterpret_cast<uint64_t>(mname),
        reinterpret_cast<uint64_t>(msig),
        reinterpret_cast<uint64_t>(text),
    });
    CHECK(static_cast<int32_t>(res) == 542);

    // Also test JavaVM->GetEnv(vm, &out_env, JNI_VERSION_1_6)
    uint64_t out_env = 0;
    uint64_t vm_ptr = jvm.GetJavaVmGuestPtr();
    uint64_t* vm_vtable = *reinterpret_cast<uint64_t**>(static_cast<uintptr_t>(vm_ptr));
    uint64_t get_env_stub = vm_vtable[6];
    uint64_t rc = cpu.CallGuest(get_env_stub, {vm_ptr, reinterpret_cast<uint64_t>(&out_env), 0x00010006ULL});
    CHECK(rc == 0 && out_env == jvm.GetJniEnvGuestPtr());

    std::printf("  [PASS] test_fake_jvm_roundtrip (CallStaticIntMethod=%d, JavaVM::GetEnv OK)\n",
                static_cast<int32_t>(res));
    VirtualFree(page, 0, MEM_RELEASE);
}

void test_multi_gpu_extensions_and_decoders() {
    // 1. Verify guest GL_EXTENSIONS curation for all 4 RR3 GPU texture packs
    {
        SDL_SetMainReady();
        CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
        SDL_Window* win = SDL_CreateWindow("RR3 Multi-GPU Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                           160, 120, SDL_WINDOW_HIDDEN);
        CHECK(win != nullptr);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        CHECK(SDL_GetWindowWMInfo(win, &wm));

        PcConfig cfg{};
        cfg.width = 160;
        cfg.height = 120;
        cfg.render_scale = 1.0f;
        cfg.vsync = false;

        auto probe_ext = [&](DepotGpuFormat fmt) -> std::string {
            CpuRuntime cpu;
            GlesBridge gles(cpu);
            gles.SetTargetGpuFormat(fmt);
            CHECK(gles.Init(wm.info.win.window, 160, 120, cfg));
            std::string ext = gles.GuestExtensions();
            gles.Shutdown();
            return ext;
        };

        const std::string ext_atc = probe_ext(DepotGpuFormat::Atc);
        CHECK(ext_atc.find("GL_AMD_compressed_ATC_texture") != std::string::npos);
        CHECK(ext_atc.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);
        CHECK(ext_atc.find("GL_IMG_texture_compression_pvrtc") == std::string::npos);
        CHECK(ext_atc.find("texture_compression_s3tc") == std::string::npos);

        const std::string ext_etc = probe_ext(DepotGpuFormat::Etc);
        CHECK(ext_etc.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);
        CHECK(ext_etc.find("GL_AMD_compressed_ATC_texture") == std::string::npos);
        CHECK(ext_etc.find("GL_IMG_texture_compression_pvrtc") == std::string::npos);
        CHECK(ext_etc.find("texture_compression_s3tc") == std::string::npos);
        CHECK(ext_etc.find("texture_compression_dxt") == std::string::npos);

        const std::string ext_dxt = probe_ext(DepotGpuFormat::Dxt);
        CHECK(ext_dxt.find("GL_EXT_texture_compression_s3tc") != std::string::npos);
        CHECK(ext_dxt.find("GL_EXT_texture_compression_dxt1") != std::string::npos);
        CHECK(ext_dxt.find("GL_ANGLE_texture_compression_dxt3") != std::string::npos);
        CHECK(ext_dxt.find("GL_ANGLE_texture_compression_dxt5") != std::string::npos);
        CHECK(ext_dxt.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);
        CHECK(ext_dxt.find("GL_AMD_compressed_ATC_texture") == std::string::npos);
        CHECK(ext_dxt.find("GL_IMG_texture_compression_pvrtc") == std::string::npos);

        const std::string ext_pvr = probe_ext(DepotGpuFormat::Pvrtc);
        CHECK(ext_pvr.find("GL_IMG_texture_compression_pvrtc") != std::string::npos);
        CHECK(ext_pvr.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);
        CHECK(ext_pvr.find("GL_AMD_compressed_ATC_texture") == std::string::npos);
        CHECK(ext_pvr.find("texture_compression_s3tc") == std::string::npos);

        SDL_DestroyWindow(win);
        SDL_Quit();
    }

    // 2. Verify CPU DXT1 (4-color + punch-through), DXT3, and DXT5 decoders
    {
        std::vector<uint8_t> rgba;
        // DXT1 4-color: c0=0xF800 (red), c1=0x001F (blue), pixels 0..3 -> indices 0,1,2,3
        const uint8_t dxt1_4col[8] = {0x00, 0xF8, 0x1F, 0x00, 0xE4, 0x00, 0x00, 0x00};
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x83F1u, 4, 4, dxt1_4col, 8, rgba));
        CHECK(rgba.size() == 64);
        CHECK(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255);     // idx 0 = red
        CHECK(rgba[4] == 0 && rgba[5] == 0 && rgba[6] == 255 && rgba[7] == 255);     // idx 1 = blue
        CHECK(rgba[8] == 170 && rgba[9] == 0 && rgba[10] == 85 && rgba[11] == 255);  // idx 2 = 2/3 red + 1/3 blue
        CHECK(rgba[12] == 85 && rgba[13] == 0 && rgba[14] == 170 && rgba[15] == 255);// idx 3 = 1/3 red + 2/3 blue

        // DXT1 3-color + punch-through (c0=0x001F <= c1=0xF800): idx 3 = transparent black on RGBA, opaque black on RGB
        const uint8_t dxt1_punch[8] = {0x1F, 0x00, 0x00, 0xF8, 0xE4, 0x00, 0x00, 0x00};
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x83F1u, 4, 4, dxt1_punch, 8, rgba));
        CHECK(rgba[12] == 0 && rgba[13] == 0 && rgba[14] == 0 && rgba[15] == 0);
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x83F0u, 4, 4, dxt1_punch, 8, rgba));
        CHECK(rgba[12] == 0 && rgba[13] == 0 && rgba[14] == 0 && rgba[15] == 255);

        // DXT3: explicit 4-bit alpha (px0=0x0->0, px1=0x8->136, px2=0xF->255) + 4-color RGB
        uint8_t dxt3[16]{};
        dxt3[0] = 0x80; dxt3[1] = 0x0F;
        std::memcpy(dxt3 + 8, dxt1_4col, 8);
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x83F2u, 4, 4, dxt3, 16, rgba));
        CHECK(rgba[3] == 0 && rgba[7] == 136 && rgba[11] == 255 && rgba[0] == 255);

        // DXT5: interpolated alpha (a0=200, a1=60 -> idx0=200, idx1=60, idx2=180)
        uint8_t dxt5[16]{};
        dxt5[0] = 200; dxt5[1] = 60;
        // 3-bit indices for px0=0, px1=1, px2=2: bits = 0 | (1<<3) | (2<<6) = 0x88
        dxt5[2] = 0x88;
        std::memcpy(dxt5 + 8, dxt1_4col, 8);
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x83F3u, 4, 4, dxt5, 16, rgba));
        CHECK(rgba[3] == 200 && rgba[7] == 60 && rgba[11] == 180);
    }

    // 3. Verify CPU PVRTC1 4bpp & 2bpp RGB/RGBA decoders (including small mip & punch-through)
    {
        auto write_u32 = [](uint8_t* p, uint32_t v) {
            p[0] = static_cast<uint8_t>(v & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
        };

        // 4bpp 8x8 (4 blocks = 32 bytes): Color A = opaque red (31,0,0), Color B = opaque blue (0,0,31)
        const uint32_t col_red_blue = 0x8000u | (31u << 10) | 0x80000000u | (31u << 16);
        // First 4 pixels in each block: mod codes 0, 3, 1, 2 -> bits = 0 | (3<<2) | (1<<4) | (2<<6) = 0x9C
        uint8_t pvr4[32]{};
        for (int b = 0; b < 4; ++b) {
            write_u32(pvr4 + b * 8, 0x0000009Cu);
            write_u32(pvr4 + b * 8 + 4, col_red_blue);
        }
        std::vector<uint8_t> rgba;
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x8C02u, 8, 8, pvr4, 32, rgba));
        CHECK(rgba.size() == 8 * 8 * 4);
        CHECK(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255);      // mod 0 -> A (red)
        CHECK(rgba[4] == 0 && rgba[5] == 0 && rgba[6] == 255 && rgba[7] == 255);      // mod 3 -> B (blue)
        CHECK(rgba[8] == 159 && rgba[9] == 0 && rgba[10] == 95 && rgba[11] == 255);   // mod 1 -> 5/8 A + 3/8 B
        CHECK(rgba[12] == 95 && rgba[13] == 0 && rgba[14] == 159 && rgba[15] == 255); // mod 2 -> 3/8 A + 5/8 B

        // 4bpp punch-through mode (bit0=1, code 2 -> alpha=0 on RGBA, alpha=255 on RGB)
        uint8_t pvr4_pt[32]{};
        for (int b = 0; b < 4; ++b) {
            write_u32(pvr4_pt + b * 8, 0x0000009Cu);
            write_u32(pvr4_pt + b * 8 + 4, col_red_blue | 1u);
        }
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x8C02u, 4, 4, pvr4_pt, 32, rgba));
        CHECK(rgba.size() == 4 * 4 * 4);
        CHECK(rgba[12] == 127 && rgba[14] == 127 && rgba[15] == 0);
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x8C00u, 4, 4, pvr4_pt, 32, rgba));
        CHECK(rgba[15] == 255);

        // 2bpp 16x8 (4 blocks = 32 bytes): mode 0, px0=0 (A red), px1=1 (B blue)
        uint8_t pvr2[32]{};
        for (int b = 0; b < 4; ++b) {
            write_u32(pvr2 + b * 8, 0x00000002u);
            write_u32(pvr2 + b * 8 + 4, col_red_blue);
        }
        CHECK(GlesBridge::DecodeCompressedTextureToRgba(0x8C03u, 16, 8, pvr2, 32, rgba));
        CHECK(rgba.size() == 16 * 8 * 4);
        CHECK(rgba[0] == 255 && rgba[2] == 0 && rgba[3] == 255);
        CHECK(rgba[4] == 0 && rgba[6] == 255 && rgba[7] == 255);
    }

    std::printf("  [PASS] test_multi_gpu_extensions_and_decoders (ATC/ETC1/DXT/PVRTC ext curation + DXT1/3/5 & PVRTC1 4bpp/2bpp decoders)\n");
}

void test_keyboard_text_input() {
    CpuRuntime cpu;
    ElfLoader loader(cpu);
    GlesBridge gles(cpu);
    FakeJvm jvm(cpu);
    LayeredVfs vfs;
    PcConfig cfg{};
    FiremintRuntime firemint(cpu, loader, gles, jvm, vfs, cfg);
    firemint.RegisterClasses();

    // Register host callbacks standing in for libRealRacing3.so JNI native exports
    std::string last_update, last_done, last_tf;
    int64_t last_ptr = 0;
    loader.RegisterHostFunction("Java_com_firemint_realracing_MainActivity_onKeyboardInputUpdate",
                                [&](CpuContext& c) {
                                    last_update = jvm.GetStringUtf(c.GetX(2));
                                    last_ptr = static_cast<int64_t>(c.GetX(3));
                                });
    loader.RegisterHostFunction("Java_com_firemint_realracing_MainActivity_onKeyboardInputDone",
                                [&](CpuContext& c) {
                                    last_done = jvm.GetStringUtf(c.GetX(2));
                                    last_ptr = static_cast<int64_t>(c.GetX(3));
                                });
    loader.RegisterHostFunction("Java_com_firemint_realracing_TextField_onTextInputChanged",
                                [&](CpuContext& c) {
                                    last_tf = jvm.GetStringUtf(c.GetX(2));
                                    last_ptr = static_cast<int64_t>(c.GetX(3));
                                    c.SetX(0, c.GetX(2));
                                });

    // Invoke MainActivity.showKeyboardInput(ptr=0x1234, maxLen=8, uppercase=true, alnum=true, password=false, init="ab")
    uint64_t act = firemint.MainActivityHandle();
    auto* cls = jvm.FindClassDef("com/firemint/realracing/MainActivity");
    CHECK(cls != nullptr);
    auto it_show = cls->methods.find("showKeyboardInput");
    auto it_shown = cls->methods.find("isKeyboardInputShown");
    auto it_tf = cls->methods.find("createTextField");
    auto it_rm_tf = cls->methods.find("removeTextField");
    CHECK(it_show != cls->methods.end() && it_shown != cls->methods.end() && it_tf != cls->methods.end());

    CHECK(!firemint.IsTextInputActive());
    it_show->second(jvm, act, {
        JniVal::Long(0x1234), JniVal::Int(8), JniVal::Bool(true),
        JniVal::Bool(true), JniVal::Bool(false), JniVal::Obj(jvm.NewStringUtf("ab"))
    });
    CHECK(firemint.IsTextInputActive());
    CHECK(it_shown->second(jvm, act, {}).AsBool());

    // Type mixed symbols/spaces/digits -> alnum filter + uppercase + clamp to 8 chars
    firemint.OnTextInput("c!d 123456");
    CHECK(last_update == "ABCD1234" && last_ptr == 0x1234);

    // Backspace deletes one character
    firemint.OnTextKeyDown(SDLK_BACKSPACE, 0);
    CHECK(last_update == "ABCD123");

    // Ctrl+A then type replaces entire buffer
    firemint.OnTextKeyDown(SDLK_a, KMOD_CTRL);
    firemint.OnTextInput("prr99");
    CHECK(last_update == "PRR99");

    // Enter finishes and fires onKeyboardInputDone
    firemint.OnTextKeyDown(SDLK_RETURN, 0);
    CHECK(!firemint.IsTextInputActive());
    CHECK(last_done == "PRR99" && last_ptr == 0x1234);

    // TextField path: createTextField -> OnTextInput -> onTextInputChanged -> removeTextField
    uint64_t tf = it_tf->second(jvm, act, {JniVal::Long(0x5678), JniVal::Obj(jvm.NewStringUtf("hello"))}).AsObj();
    CHECK(tf != 0 && firemint.IsTextInputActive());
    firemint.OnTextInput(" world");
    CHECK(last_tf == "hello world" && last_ptr == 0x5678);
    it_rm_tf->second(jvm, act, {JniVal::Obj(tf)});
    CHECK(!firemint.IsTextInputActive());

    std::printf("  [PASS] test_keyboard_text_input (showKeyboardInput/alnum/upper/maxLen/Backspace/Ctrl+A/Enter + TextField)\n");
}

void test_post_process_fxaa_and_cas() {
    SDL_SetMainReady();
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    SDL_Window* win = SDL_CreateWindow("RR3 PostFX Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                       128, 128, SDL_WINDOW_HIDDEN);
    CHECK(win != nullptr);
    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    CHECK(SDL_GetWindowWMInfo(win, &wm));

    // Guest AArch64 helper: X0 = glClearColor, X1 = float[4] RGBA pointer.
    std::vector<uint32_t> clear_col_code = {
        0xBD400020, // ldr s0, [x1, #0]
        0xBD400421, // ldr s1, [x1, #4]
        0xBD400822, // ldr s2, [x1, #8]
        0xBD400C23, // ldr s3, [x1, #12]
        0xD61F0000, // br  x0
    };
    void* col_page = AllocExecPage(clear_col_code);

    auto run_scene = [&](bool fxaa, float sharpen, float gamma, float vibrance, int scene_mode,
                         std::vector<uint8_t>& out_rgba) {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        PcConfig cfg{};
        cfg.width = 128;
        cfg.height = 128;
        cfg.render_scale = 1.0f;
        cfg.vsync = false;
        cfg.fxaa = fxaa;
        cfg.sharpen = sharpen;
        cfg.gamma = gamma;
        cfg.vibrance = vibrance;
        CHECK(gles.Init(wm.info.win.window, 128, 128, cfg));
        const bool want_fbo = fxaa || sharpen > 0.001f ||
                              std::fabs(gamma - 1.0f) > 0.005f || std::fabs(vibrance) > 0.005f;
        CHECK(gles.HasScaleFbo() == want_fbo);
        gles.RegisterSymbols(loader);

        const uint64_t fn_clear_color = loader.FindHostSymbol("glClearColor");
        const uint64_t fn_clear = loader.FindHostSymbol("glClear");
        const uint64_t fn_enable = loader.FindHostSymbol("glEnable");
        const uint64_t fn_disable = loader.FindHostSymbol("glDisable");
        const uint64_t fn_scissor = loader.FindHostSymbol("glScissor");
        CHECK(fn_clear_color && fn_clear && fn_enable && fn_disable && fn_scissor);

        auto set_color = [&](float r, float g, float b, float a) {
            alignas(16) float rgba[4] = {r, g, b, a};
            cpu.CallGuest(reinterpret_cast<uint64_t>(col_page),
                          {fn_clear_color, reinterpret_cast<uint64_t>(rgba)});
        };

        if (scene_mode == 0) {
            set_color(0.0f, 0.0f, 0.0f, 1.0f);
            cpu.CallGuest(fn_clear, {0x4000ULL});
            set_color(1.0f, 1.0f, 1.0f, 1.0f);
            cpu.CallGuest(fn_enable, {0x0C11ULL}); // GL_SCISSOR_TEST
            for (int y = 16; y < 112; ++y) {
                cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(y), static_cast<uint64_t>(y),
                                           static_cast<uint64_t>(112 - y), 1ULL});
                cpu.CallGuest(fn_clear, {0x4000ULL});
            }
            cpu.CallGuest(fn_disable, {0x0C11ULL});
        } else if (scene_mode == 1) {
            // Soft mid-tone vertical split (0.4 left, 0.6 right) for CAS contrast testing.
            set_color(0.4f, 0.4f, 0.4f, 1.0f);
            cpu.CallGuest(fn_clear, {0x4000ULL});
            set_color(0.6f, 0.6f, 0.6f, 1.0f);
            cpu.CallGuest(fn_enable, {0x0C11ULL});
            cpu.CallGuest(fn_scissor, {64ULL, 0ULL, 64ULL, 128ULL});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_disable, {0x0C11ULL});
        } else {
            // Muted red left (0.6, 0.4, 0.4), neutral gray middle (0.5), pure black right (0.0).
            set_color(0.6f, 0.4f, 0.4f, 1.0f);
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_enable, {0x0C11ULL});
            set_color(0.5f, 0.5f, 0.5f, 1.0f);
            cpu.CallGuest(fn_scissor, {48ULL, 0ULL, 40ULL, 128ULL});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            set_color(0.0f, 0.0f, 0.0f, 1.0f);
            cpu.CallGuest(fn_scissor, {88ULL, 0ULL, 40ULL, 128ULL});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_disable, {0x0C11ULL});
        }

        int rw = 0, rh = 0;
        CHECK(gles.ReadPixelsRgba(out_rgba, rw, rh, true, false));
        CHECK(rw == 128 && rh == 128);
        gles.Shutdown();
    };

    // 1. FXAA anti-aliases a sharp diagonal staircase into smooth intermediate grays.
    std::vector<uint8_t> raw_diag, fxaa_diag;
    run_scene(false, 0.0f, 1.0f, 0.0f, 0, raw_diag);
    run_scene(true, 0.0f, 1.0f, 0.0f, 0, fxaa_diag);
    int raw_mid_grays = 0, fxaa_mid_grays = 0;
    for (size_t i = 0; i < raw_diag.size(); i += 4) {
        if (raw_diag[i] > 15 && raw_diag[i] < 240) ++raw_mid_grays;
        if (fxaa_diag[i] > 15 && fxaa_diag[i] < 240) ++fxaa_mid_grays;
    }
    CHECK(raw_mid_grays == 0);
    CHECK(fxaa_mid_grays > 50);

    // 2. CAS sharpening boosts contrast right along a mid-tone edge while keeping flat areas unchanged.
    std::vector<uint8_t> cas_split;
    run_scene(false, 1.0f, 1.0f, 0.0f, 1, cas_split);
    auto px_r = [](const std::vector<uint8_t>& buf, int x, int y) {
        return static_cast<int>(buf[(static_cast<size_t>(y) * 128 + x) * 4 + 0]);
    };
    auto px_g = [](const std::vector<uint8_t>& buf, int x, int y) {
        return static_cast<int>(buf[(static_cast<size_t>(y) * 128 + x) * 4 + 1]);
    };
    const int flat_left = px_r(cas_split, 20, 64);
    const int edge_left = px_r(cas_split, 63, 64);
    const int edge_right = px_r(cas_split, 64, 64);
    const int flat_right = px_r(cas_split, 108, 64);
    CHECK(flat_left >= 100 && flat_left <= 104);
    CHECK(flat_right >= 151 && flat_right <= 155);
    CHECK(edge_left < flat_left - 4);
    CHECK(edge_right > flat_right + 4);

    // 3. Gamma brightens midtones while keeping pure black at 0; vibrance boosts muted chroma without tinting gray.
    std::vector<uint8_t> gam_buf, vib_buf;
    run_scene(false, 0.0f, 1.40f, 0.0f, 2, gam_buf);
    CHECK(px_r(gam_buf, 64, 64) > 150); // 0.5^(1/1.4) ~ 0.61 (~155)
    CHECK(px_r(gam_buf, 110, 64) == 0); // pure black stays exact 0

    run_scene(false, 0.0f, 1.0f, 0.80f, 2, vib_buf);
    const int vib_r = px_r(vib_buf, 20, 64);
    const int vib_g = px_g(vib_buf, 20, 64);
    CHECK((vib_r - vib_g) > 70); // stock 153-102=51 boosted cleanly
    CHECK(std::abs(px_r(vib_buf, 64, 64) - 128) <= 2); // neutral gray stays neutral

    // 4. FXAA + CAS 2-pass separation, scaling filters (Nearest/Bilinear/Bicubic/Lanczos/FSR), contrast, and tonemap.
    auto run_ext = [&](float scale, bool fxaa, ScalingFilter sf, float sharpen, float contrast, TonemapMode tm,
                       int scene_mode, std::vector<uint8_t>& out_rgba) {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        PcConfig cfg{};
        cfg.width = 128;
        cfg.height = 128;
        cfg.render_scale = scale;
        cfg.vsync = false;
        cfg.fxaa = fxaa;
        cfg.scaling_filter = sf;
        cfg.sharpen = sharpen;
        cfg.contrast = contrast;
        cfg.tonemap = tm;
        CHECK(gles.Init(wm.info.win.window, 128, 128, cfg));
        CHECK(gles.HasScaleFbo());
        gles.RegisterSymbols(loader);
        const uint64_t fn_clear_color = loader.FindHostSymbol("glClearColor");
        const uint64_t fn_clear = loader.FindHostSymbol("glClear");
        const uint64_t fn_enable = loader.FindHostSymbol("glEnable");
        const uint64_t fn_disable = loader.FindHostSymbol("glDisable");
        const uint64_t fn_scissor = loader.FindHostSymbol("glScissor");
        auto set_color = [&](float r, float g, float b, float a) {
            alignas(16) float rgba[4] = {r, g, b, a};
            cpu.CallGuest(reinterpret_cast<uint64_t>(col_page),
                          {fn_clear_color, reinterpret_cast<uint64_t>(rgba)});
        };
        const int rw = gles.RenderWidth();
        const int rh = gles.RenderHeight();
        if (scene_mode == 0) {
            // Crisp 1px horizontal + vertical white cross (UI text stem) on dark gray background.
            set_color(0.25f, 0.25f, 0.25f, 1.0f);
            cpu.CallGuest(fn_clear, {0x4000ULL});
            set_color(1.0f, 1.0f, 1.0f, 1.0f);
            cpu.CallGuest(fn_enable, {0x0C11ULL});
            cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(rw / 4), static_cast<uint64_t>(rh / 2),
                                       static_cast<uint64_t>(rw / 2), 1ULL});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(rw / 2), static_cast<uint64_t>(rh / 4),
                                       1ULL, static_cast<uint64_t>(rh / 2)});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_disable, {0x0C11ULL});
        } else {
            // Left = dark midtone (0.35), middle = bright highlight (0.95), right = midtone (0.70).
            set_color(0.35f, 0.35f, 0.35f, 1.0f);
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_enable, {0x0C11ULL});
            set_color(0.95f, 0.95f, 0.95f, 1.0f);
            cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(rw / 3), 0ULL, static_cast<uint64_t>(rw / 3), static_cast<uint64_t>(rh)});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            set_color(0.70f, 0.70f, 0.70f, 1.0f);
            cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(2 * rw / 3), 0ULL, static_cast<uint64_t>(rw - 2 * rw / 3), static_cast<uint64_t>(rh)});
            cpu.CallGuest(fn_clear, {0x4000ULL});
            cpu.CallGuest(fn_disable, {0x0C11ULL});
        }
        int ow = 0, oh = 0;
        CHECK(gles.ReadPixelsRgba(out_rgba, ow, oh, true, false));
        CHECK(ow == 128 && oh == 128);
        gles.Shutdown();
    };

    // FXAA + CAS together must keep 1px axis-aligned white text strokes bright (no broken/darkened strokes).
    std::vector<uint8_t> fxaa_cas_txt;
    run_ext(1.0f, true, ScalingFilter::Bilinear, 1.0f, 1.0f, TonemapMode::Off, 0, fxaa_cas_txt);
    CHECK(px_r(fxaa_cas_txt, 64, 63) > 200); // center of 1px cross stays crisp white

    // All 5 scaling filters execute cleanly on 0.5x upscale + 1.5x downscale without black/NaN output.
    for (ScalingFilter sf : {ScalingFilter::Nearest, ScalingFilter::Bilinear, ScalingFilter::Bicubic,
                             ScalingFilter::Lanczos, ScalingFilter::Fsr}) {
        std::vector<uint8_t> up_buf, dn_buf;
        run_ext(0.5f, false, sf, 0.5f, 1.0f, TonemapMode::Off, 1, up_buf);
        run_ext(1.5f, true, sf, 0.5f, 1.0f, TonemapMode::Off, 1, dn_buf);
        CHECK(px_r(up_buf, 64, 64) > 220 && px_r(dn_buf, 64, 64) > 220);
        CHECK(px_r(up_buf, 16, 64) > 60 && px_r(up_buf, 16, 64) < 120);
    }

    // Contrast widens dark vs bright split; ACES & Filmic smoothly compress near-white highlights.
    std::vector<uint8_t> con_buf, aces_buf, film_buf;
    run_ext(1.0f, false, ScalingFilter::Bilinear, 0.0f, 1.40f, TonemapMode::Off, 1, con_buf);
    CHECK(px_r(con_buf, 16, 64) < 80);  // 0.35 pushed darker by contrast 1.4
    CHECK(px_r(con_buf, 110, 64) > 190); // 0.70 pushed brighter by contrast 1.4
    run_ext(1.0f, false, ScalingFilter::Bilinear, 0.0f, 1.0f, TonemapMode::Aces, 1, aces_buf);
    run_ext(1.0f, false, ScalingFilter::Bilinear, 0.0f, 1.0f, TonemapMode::Filmic, 1, film_buf);
    CHECK(px_r(aces_buf, 64, 64) > 190 && px_r(aces_buf, 64, 64) < 245);
    CHECK(px_r(film_buf, 64, 64) > 180 && px_r(film_buf, 64, 64) < 245);

    // 5. SMAA 1x (smooths 45-degree diagonal while preserving 1px axis-aligned white text cross at 255)
    //    and Hardware MSAA 4x FBO (resolves cleanly on both ReadPixelsRgba and backbuffer blit).
    std::vector<uint8_t> smaa_diag, smaa_txt, msaa_buf;
    {
        auto run_aa = [&](int msaa_samples, AntiAliasingMode aa_mode, int scene_mode, std::vector<uint8_t>& out_rgba) {
            CpuRuntime cpu;
            ElfLoader loader(cpu);
            GlesBridge gles(cpu);
            PcConfig cfg{};
            cfg.width = 128;
            cfg.height = 128;
            cfg.render_scale = 1.0f;
            cfg.vsync = false;
            cfg.msaa_samples = msaa_samples;
            cfg.aa_mode = aa_mode;
            CHECK(gles.Init(wm.info.win.window, 128, 128, cfg));
            CHECK(gles.HasScaleFbo());
            if (msaa_samples >= 2) {
                CHECK(gles.AppliedMsaaSamples() >= 2);
            }
            gles.RegisterSymbols(loader);
            const uint64_t fn_clear_color = loader.FindHostSymbol("glClearColor");
            const uint64_t fn_clear = loader.FindHostSymbol("glClear");
            const uint64_t fn_enable = loader.FindHostSymbol("glEnable");
            const uint64_t fn_disable = loader.FindHostSymbol("glDisable");
            const uint64_t fn_scissor = loader.FindHostSymbol("glScissor");
            auto set_color = [&](float r, float g, float b, float a) {
                alignas(16) float rgba[4] = {r, g, b, a};
                cpu.CallGuest(reinterpret_cast<uint64_t>(col_page),
                              {fn_clear_color, reinterpret_cast<uint64_t>(rgba)});
            };
            if (scene_mode == 0) {
                // 45-degree diagonal staircase
                set_color(0.0f, 0.0f, 0.0f, 1.0f);
                cpu.CallGuest(fn_clear, {0x4000ULL});
                set_color(1.0f, 1.0f, 1.0f, 1.0f);
                cpu.CallGuest(fn_enable, {0x0C11ULL});
                for (int y = 16; y < 112; ++y) {
                    cpu.CallGuest(fn_scissor, {static_cast<uint64_t>(y), static_cast<uint64_t>(y),
                                               static_cast<uint64_t>(112 - y), 1ULL});
                    cpu.CallGuest(fn_clear, {0x4000ULL});
                }
                cpu.CallGuest(fn_disable, {0x0C11ULL});
            } else {
                // Crisp 1px white cross on dark gray background
                set_color(0.25f, 0.25f, 0.25f, 1.0f);
                cpu.CallGuest(fn_clear, {0x4000ULL});
                set_color(1.0f, 1.0f, 1.0f, 1.0f);
                cpu.CallGuest(fn_enable, {0x0C11ULL});
                cpu.CallGuest(fn_scissor, {32ULL, 64ULL, 64ULL, 1ULL});
                cpu.CallGuest(fn_clear, {0x4000ULL});
                cpu.CallGuest(fn_scissor, {64ULL, 32ULL, 1ULL, 64ULL});
                cpu.CallGuest(fn_clear, {0x4000ULL});
                cpu.CallGuest(fn_disable, {0x0C11ULL});
            }
            int ow = 0, oh = 0;
            CHECK(gles.ReadPixelsRgba(out_rgba, ow, oh, true, false));
            CHECK(ow == 128 && oh == 128);
            if (msaa_samples >= 2) {
                // Also verify non-backbuffer ReadPixelsRgba resolves MSAA cleanly.
                std::vector<uint8_t> raw_msaa;
                int mw = 0, mh = 0;
                CHECK(gles.ReadPixelsRgba(raw_msaa, mw, mh, false, false));
                CHECK(mw == 128 && mh == 128);
                CHECK(px_r(raw_msaa, 64, 63) == 255);
            }
            gles.Shutdown();
        };
        run_aa(0, AntiAliasingMode::Smaa, 0, smaa_diag);
        run_aa(0, AntiAliasingMode::Smaa, 1, smaa_txt);
        run_aa(4, AntiAliasingMode::Off, 1, msaa_buf);
    }
    int smaa_mid_grays = 0;
    for (size_t i = 0; i < smaa_diag.size(); i += 4) {
        if (smaa_diag[i] > 15 && smaa_diag[i] < 240) ++smaa_mid_grays;
    }
    CHECK(smaa_mid_grays > 50);
    CHECK(px_r(smaa_txt, 64, 63) == 255); // SMAA preserves 1px UI text stems with zero blur
    CHECK(px_r(msaa_buf, 64, 63) == 255); // MSAA 4x resolves 1px UI text cleanly

    std::printf("  [PASS] test_post_process_fxaa_and_cas (fxaa=%d, smaa=%d, cas=%d/%d vs %d/%d, gamma_mid=%d, vib_rg=%d/%d, txt=%d/%d/%d, con=%d/%d, tm=%d/%d)\n",
                fxaa_mid_grays, smaa_mid_grays, edge_left, edge_right, flat_left, flat_right,
                px_r(gam_buf, 64, 64), vib_r, vib_g,
                px_r(fxaa_cas_txt, 64, 63), px_r(smaa_txt, 64, 63), px_r(msaa_buf, 64, 63),
                px_r(con_buf, 16, 64), px_r(con_buf, 110, 64),
                px_r(aces_buf, 64, 64), px_r(film_buf, 64, 64));

    VirtualFree(col_page, 0, MEM_RELEASE);
    SDL_DestroyWindow(win);
    SDL_Quit();
}

void test_batch3_gles_jni_and_text_regressions() {
    // 1. GLES 4K + 200% scale clamp (no std::clamp UB, stays landscape) + glDeleteFramebuffers keeps scale_fbo_ bound.
    {
        SDL_SetMainReady();
        CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
        SDL_Window* win = SDL_CreateWindow("RR3 Batch3 GL Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                           256, 144, SDL_WINDOW_HIDDEN);
        CHECK(win != nullptr);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        CHECK(SDL_GetWindowWMInfo(win, &wm));

        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        PcConfig cfg{};
        cfg.width = 3840;
        cfg.height = 2160;
        cfg.render_scale = 2.0f;
        cfg.vsync = false;
        CHECK(gles.Init(wm.info.win.window, 3840, 2160, cfg, 2160));
        CHECK(gles.HasScaleFbo());
        CHECK(gles.RenderWidth() <= 4096 && gles.RenderHeight() <= 4080);
        CHECK(gles.RenderWidth() > gles.RenderHeight());
        gles.Resize(5120, 1440);
        CHECK(gles.RenderWidth() <= 4096 && gles.RenderHeight() <= 4080);
        CHECK(gles.RenderWidth() > gles.RenderHeight());
        gles.Shutdown();

        // Deleting currently bound guest FBO must rebind scale_fbo_, not real backbuffer 0.
        PcConfig cfg2{};
        cfg2.width = 128;
        cfg2.height = 128;
        cfg2.render_scale = 1.0f;
        cfg2.fxaa = true; // forces scale_fbo_
        cfg2.vsync = false;
        CHECK(gles.Init(wm.info.win.window, 128, 128, cfg2));
        CHECK(gles.HasScaleFbo());
        gles.RegisterSymbols(loader);

        const uint64_t fn_gen_fb = loader.FindHostSymbol("glGenFramebuffers");
        const uint64_t fn_bind_fb = loader.FindHostSymbol("glBindFramebuffer");
        const uint64_t fn_del_fb = loader.FindHostSymbol("glDeleteFramebuffers");
        const uint64_t fn_clear_col = loader.FindHostSymbol("glClearColor");
        const uint64_t fn_clear = loader.FindHostSymbol("glClear");
        CHECK(fn_gen_fb && fn_bind_fb && fn_del_fb && fn_clear_col && fn_clear);

        uint32_t guest_fbo = 0;
        cpu.CallGuest(fn_gen_fb, {1ULL, reinterpret_cast<uint64_t>(&guest_fbo)});
        CHECK(guest_fbo != 0);
        cpu.CallGuest(fn_bind_fb, {0x8D40ULL, static_cast<uint64_t>(guest_fbo)});
        cpu.CallGuest(fn_del_fb, {1ULL, reinterpret_cast<uint64_t>(&guest_fbo)});

        // Clear to bright green: must land in scale_fbo_ (not backbuffer 0) so post-processed readback is green.
        std::vector<uint32_t> clear_code = {
            0x1E2703E0, // fmov s0, wzr
            0x1E2E1001, // fmov s1, #1.0
            0x1E2703E2, // fmov s2, wzr
            0x1E2E1003, // fmov s3, #1.0
            0xD61F0000, // br x0
        };
        void* clear_page = AllocExecPage(clear_code);
        cpu.CallGuest(reinterpret_cast<uint64_t>(clear_page), {fn_clear_col});
        cpu.CallGuest(fn_clear, {0x4000ULL});
        std::vector<uint8_t> rgba;
        int rw = 0, rh = 0;
        CHECK(gles.ReadPixelsRgba(rgba, rw, rh, true, false));
        const size_t mid = (static_cast<size_t>(rh / 2) * rw + (rw / 2)) * 4;
        CHECK(rgba[mid + 0] < 10 && rgba[mid + 1] > 240 && rgba[mid + 2] < 10);

        VirtualFree(clear_page, 0, MEM_RELEASE);
        gles.Shutdown();
        SDL_DestroyWindow(win);
        SDL_Quit();
    }

    // 2. JNI regressions: empty UTF16 length, GetStringUTFRegion multi-byte, PopLocalFrame + GlobalRef,
    //    SetByteField narrowing, and virtual dispatch on Map->HashMap.
    {
        CpuRuntime cpu;
        FakeJvm jvm(cpu);
        const uint64_t env = jvm.GetJniEnvGuestPtr();
        auto* vt = *reinterpret_cast<uint64_t**>(static_cast<uintptr_t>(env));

        // Empty string EnsureGuestUtf16 must keep GetStringLength == 0.
        uint64_t empty_s = jvm.NewStringUtf("");
        uint64_t chars_ptr = cpu.CallGuest(vt[165], {env, empty_s, 0});
        CHECK(chars_ptr != 0);
        CHECK(*reinterpret_cast<const uint16_t*>(static_cast<uintptr_t>(chars_ptr)) == 0);
        CHECK(cpu.CallGuest(vt[164], {env, empty_s}) == 0);

        // GetStringUTFRegion slices UTF-16 code units and emits full UTF-8 bytes.
        const std::string cafe = "Caf\xC3\xA9"; // 4 UTF-16 code units, 5 UTF-8 bytes
        uint64_t cafe_s = jvm.NewStringUtf(cafe);
        char region_buf[16]{};
        cpu.CallGuest(vt[221], {env, cafe_s, 0, 4, reinterpret_cast<uint64_t>(region_buf)});
        CHECK(std::strcmp(region_buf, cafe.c_str()) == 0);

        // PopLocalFrame decrements local_refs even while global_refs > 0, so DeleteGlobalRef frees object.
        jvm.PushLocalFrame();
        uint64_t tmp_s = jvm.NewStringUtf("transient");
        CHECK(cpu.CallGuest(vt[21], {env, tmp_s}) == tmp_s); // NewGlobalRef
        jvm.PopLocalFrame(0);
        CHECK(jvm.GetJniObject(tmp_s) != nullptr);
        cpu.CallGuest(vt[22], {env, tmp_s}); // DeleteGlobalRef
        CHECK(jvm.GetJniObject(tmp_s) == nullptr);

        // SetByteField masks/sign-extends narrow value instead of storing garbage upper bits.
        JniClassDef box_cls;
        box_cls.name = "com/test/Box";
        box_cls.default_fields["b"] = JniVal::Int(0);
        uint64_t box_cls_h = jvm.RegisterJniClass(std::move(box_cls));
        uint64_t box_obj = jvm.NewObjectInstance("com/test/Box");
        const char* fn_b = "b";
        const char* fs_b = "B";
        uint64_t fid_b = cpu.CallGuest(vt[94], {env, box_cls_h, reinterpret_cast<uint64_t>(fn_b),
                                                reinterpret_cast<uint64_t>(fs_b)});
        CHECK(fid_b != 0);
        cpu.CallGuest(vt[106], {env, box_obj, fid_b, 0x1234567800000080ULL}); // SetByteField -> -128
        CHECK(static_cast<int64_t>(jvm.GetInstanceField(box_obj, "b").u64) == -128);

        // Virtual dispatch: calling java/util/Map.get on a java/util/HashMap instance invokes HashMap.get.
        uint64_t hm = jvm.NewObjectInstance("java/util/HashMap");
        uint64_t hm_cls = jvm.FindClassHandle("java/util/HashMap");
        uint64_t map_cls = jvm.FindClassHandle("java/util/Map");
        const char* m_put = "put";
        const char* s_put = "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;";
        const char* m_get = "get";
        const char* s_get = "(Ljava/lang/Object;)Ljava/lang/Object;";
        uint64_t mid_put = cpu.CallGuest(vt[33], {env, hm_cls, reinterpret_cast<uint64_t>(m_put),
                                                  reinterpret_cast<uint64_t>(s_put)});
        uint64_t mid_map_get = cpu.CallGuest(vt[33], {env, map_cls, reinterpret_cast<uint64_t>(m_get),
                                                      reinterpret_cast<uint64_t>(s_get)});
        uint64_t k_s = jvm.NewStringUtf("key");
        uint64_t v_s = jvm.NewStringUtf("val");
        cpu.CallGuest(vt[34], {env, hm, mid_put, k_s, v_s});
        uint64_t got = cpu.CallGuest(vt[34], {env, hm, mid_map_get, k_s});
        CHECK(jvm.GetStringUtf(got) == "val");
    }

    // 3. Firemint text input: UTF-8 codepoint truncation + TextField.show() reloads callbackptr & text.
    {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        FakeJvm jvm(cpu);
        LayeredVfs vfs;
        PcConfig cfg{};
        FiremintRuntime firemint(cpu, loader, gles, jvm, vfs, cfg);
        firemint.RegisterClasses();

        std::string last_kb, last_tf;
        int64_t last_ptr = 0;
        loader.RegisterHostFunction("Java_com_firemint_realracing_MainActivity_onKeyboardInputUpdate",
                                    [&](CpuContext& c) {
                                        last_kb = jvm.GetStringUtf(c.GetX(2));
                                        last_ptr = static_cast<int64_t>(c.GetX(3));
                                    });
        loader.RegisterHostFunction("Java_com_firemint_realracing_TextField_onTextInputChanged",
                                    [&](CpuContext& c) {
                                        last_tf = jvm.GetStringUtf(c.GetX(2));
                                        last_ptr = static_cast<int64_t>(c.GetX(3));
                                        c.SetX(0, c.GetX(2));
                                    });

        uint64_t act = firemint.MainActivityHandle();
        auto* act_cls = jvm.FindClassDef("com/firemint/realracing/MainActivity");
        auto* tf_cls = jvm.FindClassDef("com/firemint/realracing/TextField");
        CHECK(act_cls && tf_cls);

        act_cls->methods["showKeyboardInput"](jvm, act, {
            JniVal::Long(0x1111), JniVal::Int(4), JniVal::Bool(false),
            JniVal::Bool(false), JniVal::Bool(false), JniVal::Obj(jvm.NewStringUtf(""))
        });
        firemint.OnTextInput("Caf\xC3\xA9X");
        CHECK(last_kb == "Caf\xC3\xA9"); // 4 UTF-8 codepoints = 5 valid bytes
        act_cls->methods["hideKeyboardInput"](jvm, act, {});

        uint64_t tf1 = act_cls->methods["createTextField"](jvm, act, {
            JniVal::Long(0x1001), JniVal::Obj(jvm.NewStringUtf("one"))
        }).AsObj();
        uint64_t tf2 = act_cls->methods["createTextField"](jvm, act, {
            JniVal::Long(0x2002), JniVal::Obj(jvm.NewStringUtf("two"))
        }).AsObj();
        tf_cls->methods["show"](jvm, tf1, {});
        firemint.OnTextInput("!");
        CHECK(last_tf == "one!" && last_ptr == 0x1001);
        act_cls->methods["removeTextField"](jvm, act, {JniVal::Obj(tf1)});
        act_cls->methods["removeTextField"](jvm, act, {JniVal::Obj(tf2)});
    }

    std::printf("  [PASS] test_batch3_gles_jni_and_text_regressions\n");
}

void test_atc_fast_decoder_and_shader_cache() {
    // 1. Verify fast 32-bit ATC RGB / Explicit / Interpolated decoders match textbook reference bit-for-bit.
    auto ref_atc_block = [](uint32_t fmt, const uint8_t* blk, uint8_t out_rgba[16][4]) {
        const uint8_t* cblk = (fmt == 0x8C92u) ? blk : (blk + 8);
        uint16_t c0 = static_cast<uint16_t>(cblk[0] | (cblk[1] << 8));
        uint16_t c1 = static_cast<uint16_t>(cblk[2] | (cblk[3] << 8));
        uint32_t idx = static_cast<uint32_t>(cblk[4]) | (static_cast<uint32_t>(cblk[5]) << 8) |
                       (static_cast<uint32_t>(cblk[6]) << 16) | (static_cast<uint32_t>(cblk[7]) << 24);
        int r0 = (c0 >> 10) & 0x1F; r0 = (r0 << 3) | (r0 >> 2);
        int g0 = (c0 >> 5) & 0x1F;  g0 = (g0 << 3) | (g0 >> 2);
        int b0 = c0 & 0x1F;         b0 = (b0 << 3) | (b0 >> 2);
        int r1 = (c1 >> 11) & 0x1F; r1 = (r1 << 3) | (r1 >> 2);
        int g1 = (c1 >> 5) & 0x3F;  g1 = (g1 << 2) | (g1 >> 4);
        int b1 = c1 & 0x1F;         b1 = (b1 << 3) | (b1 >> 2);
        auto clamp8 = [](int v) -> uint8_t { return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); };
        uint8_t pal[4][3];
        if ((c0 & 0x8000u) == 0) {
            pal[0][0] = static_cast<uint8_t>(r0); pal[0][1] = static_cast<uint8_t>(g0); pal[0][2] = static_cast<uint8_t>(b0);
            pal[3][0] = static_cast<uint8_t>(r1); pal[3][1] = static_cast<uint8_t>(g1); pal[3][2] = static_cast<uint8_t>(b1);
            pal[1][0] = static_cast<uint8_t>((5 * r0 + 3 * r1) / 8);
            pal[1][1] = static_cast<uint8_t>((5 * g0 + 3 * g1) / 8);
            pal[1][2] = static_cast<uint8_t>((5 * b0 + 3 * b1) / 8);
            pal[2][0] = static_cast<uint8_t>((3 * r0 + 5 * r1) / 8);
            pal[2][1] = static_cast<uint8_t>((3 * g0 + 5 * g1) / 8);
            pal[2][2] = static_cast<uint8_t>((3 * b0 + 5 * b1) / 8);
        } else {
            pal[0][0] = 0; pal[0][1] = 0; pal[0][2] = 0;
            pal[1][0] = clamp8(r0 - (r1 >> 2));
            pal[1][1] = clamp8(g0 - (g1 >> 2));
            pal[1][2] = clamp8(b0 - (b1 >> 2));
            pal[2][0] = static_cast<uint8_t>(r0); pal[2][1] = static_cast<uint8_t>(g0); pal[2][2] = static_cast<uint8_t>(b0);
            pal[3][0] = static_cast<uint8_t>(r1); pal[3][1] = static_cast<uint8_t>(g1); pal[3][2] = static_cast<uint8_t>(b1);
        }
        uint8_t alpha[16];
        if (fmt == 0x8C92u) {
            std::memset(alpha, 255, 16);
        } else if (fmt == 0x8C93u) {
            uint64_t ab = 0;
            std::memcpy(&ab, blk, 8);
            for (int i = 0; i < 16; ++i) {
                uint8_t a4 = static_cast<uint8_t>((ab >> (4 * i)) & 0xFu);
                alpha[i] = static_cast<uint8_t>((a4 << 4) | a4);
            }
        } else {
            uint8_t a[8];
            a[0] = blk[0]; a[1] = blk[1];
            if (a[0] > a[1]) {
                for (int k = 1; k <= 6; ++k) a[k + 1] = static_cast<uint8_t>(((7 - k) * a[0] + k * a[1]) / 7);
            } else {
                for (int k = 1; k <= 4; ++k) a[k + 1] = static_cast<uint8_t>(((5 - k) * a[0] + k * a[1]) / 5);
                a[6] = 0; a[7] = 255;
            }
            uint64_t ab = 0;
            for (int b = 0; b < 6; ++b) ab |= static_cast<uint64_t>(blk[2 + b]) << (8 * b);
            for (int i = 0; i < 16; ++i) alpha[i] = a[(ab >> (3 * i)) & 7u];
        }
        for (int i = 0; i < 16; ++i) {
            uint32_t s = (idx >> (2 * i)) & 3u;
            out_rgba[i][0] = pal[s][0];
            out_rgba[i][1] = pal[s][1];
            out_rgba[i][2] = pal[s][2];
            out_rgba[i][3] = alpha[i];
        }
    };

    const uint32_t fmts[3] = {0x8C92u, 0x8C93u, 0x87EEu};
    const int dims[4][2] = {{1, 1}, {2, 3}, {7, 5}, {16, 12}};
    uint32_t rng = 0x12345678u;
    auto next_u8 = [&]() -> uint8_t {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<uint8_t>(rng >> 24);
    };
    for (uint32_t fmt : fmts) {
        const size_t bsz = (fmt == 0x8C92u) ? 8 : 16;
        for (const auto& d : dims) {
            const int w = d[0], h = d[1];
            const int bw = (w + 3) / 4, bh = (h + 3) / 4;
            std::vector<uint8_t> src(static_cast<size_t>(bw) * bh * bsz);
            for (auto& b : src) b = next_u8();
            std::vector<uint8_t> got;
            CHECK(GlesBridge::DecodeCompressedTextureToRgba(fmt, w, h, src.data(), static_cast<int>(src.size()), got));
            CHECK(got.size() == static_cast<size_t>(w) * h * 4);

            std::vector<uint8_t> ref(got.size(), 0);
            for (int by = 0; by < bh; ++by) {
                for (int bx = 0; bx < bw; ++bx) {
                    uint8_t blk_px[16][4];
                    ref_atc_block(fmt, src.data() + (static_cast<size_t>(by) * bw + bx) * bsz, blk_px);
                    for (int py = 0; py < 4; ++py) {
                        int y = by * 4 + py;
                        if (y >= h) continue;
                        for (int px = 0; px < 4; ++px) {
                            int x = bx * 4 + px;
                            if (x >= w) continue;
                            std::memcpy(ref.data() + (static_cast<size_t>(y) * w + x) * 4, blk_px[py * 4 + px], 4);
                        }
                    }
                }
            }
            CHECK(got == ref);
        }
    }

    // 2. Verify ANGLE persistent shader cache round-trip writes and reloads cleanly.
    auto cache_file = std::filesystem::temp_directory_path() / "rr3_test_angle_shader_cache.bin";
    std::error_code ec;
    std::filesystem::remove(cache_file, ec);
    {
        SDL_SetMainReady();
        CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
        SDL_Window* win = SDL_CreateWindow("RR3 Cache Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                           128, 128, SDL_WINDOW_HIDDEN);
        CHECK(win != nullptr);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        CHECK(SDL_GetWindowWMInfo(win, &wm));

        PcConfig cfg{};
        cfg.width = 128;
        cfg.height = 128;
        cfg.render_scale = 1.0f;
        cfg.aa_mode = AntiAliasingMode::Fxaa;
        cfg.vsync = false;

        for (int pass = 0; pass < 2; ++pass) {
            CpuRuntime cpu;
            GlesBridge gles(cpu);
            gles.SetShaderCachePath(cache_file);
            CHECK(gles.Init(wm.info.win.window, 128, 128, cfg));
            gles.SwapBuffers();
            gles.Shutdown();
            CHECK(std::filesystem::is_regular_file(cache_file, ec));
            CHECK(std::filesystem::file_size(cache_file, ec) > 32);
        }

        SDL_DestroyWindow(win);
        SDL_Quit();
    }
    const auto cache_bytes = std::filesystem::file_size(cache_file, ec);
    std::filesystem::remove(cache_file, ec);
    std::printf("  [PASS] test_atc_fast_decoder_and_shader_cache (ATC bit-exact + ANGLE cache=%llu bytes)\n",
                static_cast<unsigned long long>(cache_bytes));
}

void test_gpu_texture_upscale_modes() {
    // 1. Config INI round-trip for all 4 texture_upscale modes.
    auto tmp_ini = std::filesystem::temp_directory_path() / "rr3_test_tex_upscale.ini";
    std::error_code ec;
    for (TextureUpscaleMode m : {TextureUpscaleMode::Off, TextureUpscaleMode::Sharpen,
                                 TextureUpscaleMode::Crisp2x, TextureUpscaleMode::Smooth2x,
                                 TextureUpscaleMode::Xbr2x}) {
        PcConfig out_cfg{};
        out_cfg.texture_upscale = m;
        CHECK(SaveConfig(tmp_ini, out_cfg));
        PcConfig in_cfg = LoadConfig(tmp_ini);
        CHECK(in_cfg.texture_upscale == m);
        CHECK(ParseTextureUpscaleMode(TextureUpscaleModeToString(m)) == m);
    }
    CHECK(ParseTextureUpscaleMode("xbr") == TextureUpscaleMode::Xbr2x);
    CHECK(ParseTextureUpscaleMode("contour") == TextureUpscaleMode::Xbr2x);
    std::filesystem::remove(tmp_ini, ec);

    // 1b. Graphics resource usage level estimation across Low / Medium / High / Very High.
    {
        PcConfig low_cfg{};
        low_cfg.quality_preset = QualityPreset::Medium;
        low_cfg.render_scale = 0.75f;
        low_cfg.anisotropy = 4;
        CHECK(EstimateGraphicsResourceUsage(low_cfg) == ResourceUsageLevel::Low);

        PcConfig med_cfg{}; // factory defaults: Ultra + 100% + Aniso 16x
        CHECK(EstimateGraphicsResourceUsage(med_cfg) == ResourceUsageLevel::Medium);

        PcConfig high_cfg = med_cfg;
        high_cfg.extended_draw_distance = true;
        high_cfg.texture_upscale = TextureUpscaleMode::Xbr2x;
        CHECK(EstimateGraphicsResourceUsage(high_cfg) == ResourceUsageLevel::High);
        CHECK(EstimateGraphicsResourceScore(high_cfg) > EstimateGraphicsResourceScore(med_cfg));

        PcConfig vhigh_cfg = high_cfg;
        vhigh_cfg.render_scale = 1.5f;
        vhigh_cfg.msaa_samples = 4;
        CHECK(EstimateGraphicsResourceUsage(vhigh_cfg) == ResourceUsageLevel::VeryHigh);
        CHECK(EstimateGraphicsResourceScore(vhigh_cfg) > EstimateGraphicsResourceScore(high_cfg));
    }

    // 2. Normal-map heuristic classification (true for tangent normals, false for color/sky/asphalt).
    auto make_solid = [](uint8_t r, uint8_t g, uint8_t b) {
        std::vector<uint8_t> buf(64 * 64 * 4);
        for (size_t i = 0; i < buf.size(); i += 4) {
            buf[i + 0] = r; buf[i + 1] = g; buf[i + 2] = b; buf[i + 3] = 255;
        }
        return buf;
    };
    auto norm_img = make_solid(128, 128, 255);
    CHECK(GlesBridge::LooksLikeNormalMapRgba(norm_img.data(), 64, 64));
    auto sky_img = make_solid(80, 140, 220);
    CHECK(!GlesBridge::LooksLikeNormalMapRgba(sky_img.data(), 64, 64));
    auto livery_img = make_solid(20, 60, 200);
    CHECK(!GlesBridge::LooksLikeNormalMapRgba(livery_img.data(), 64, 64));
    auto asphalt_img = make_solid(122, 124, 126);
    CHECK(!GlesBridge::LooksLikeNormalMapRgba(asphalt_img.data(), 64, 64));

    // 3. Live ANGLE GPU texture enhancement across Sharpen, 2x Crisp, and 2x Smooth.
    // Build a 64x64 ATC RGB diagonal red/white stripe texture and a 64x64 ATC RGB normal map.
    auto make_atc_block = [](uint16_t c0, uint16_t c1, uint32_t idx, uint8_t out[8]) {
        out[0] = static_cast<uint8_t>(c0 & 0xFFu);
        out[1] = static_cast<uint8_t>((c0 >> 8) & 0x7Fu); // mode 0
        out[2] = static_cast<uint8_t>(c1 & 0xFFu);
        out[3] = static_cast<uint8_t>(c1 >> 8);
        out[4] = static_cast<uint8_t>(idx & 0xFFu);
        out[5] = static_cast<uint8_t>((idx >> 8) & 0xFFu);
        out[6] = static_cast<uint8_t>((idx >> 16) & 0xFFu);
        out[7] = static_cast<uint8_t>((idx >> 24) & 0xFFu);
    };
    std::vector<uint8_t> atc_color(16 * 16 * 8, 0);
    std::vector<uint8_t> atc_norm(16 * 16 * 8, 0);
    std::vector<uint8_t> atc_mip1(8 * 8 * 8, 0);
    for (int by = 0; by < 16; ++by) {
        for (int bx = 0; bx < 16; ++bx) {
            uint8_t* dst_c = atc_color.data() + (by * 16 + bx) * 8;
            // Diagonal red (0x7C00 in RGB555) vs white (0xFFFF in RGB565)
            const uint32_t idx = (bx == by) ? 0xE4E4E4E4u : ((bx > by) ? 0xFFFFFFFFu : 0x00000000u);
            make_atc_block(0x7C00u, 0xFFFFu, idx, dst_c);
            uint8_t* dst_n = atc_norm.data() + (by * 16 + bx) * 8;
            // Tangent-space flat normal RGB555/565: R=16(128), G=16(128), B=31(255)
            const uint16_t n555 = (16u << 10) | (16u << 5) | 31u;
            const uint16_t n565 = (16u << 11) | (32u << 5) | 31u;
            make_atc_block(n555, n565, 0x00000000u, dst_n);
        }
    }

    SDL_SetMainReady();
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    SDL_Window* win = SDL_CreateWindow("RR3 TexUp Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                       128, 128, SDL_WINDOW_HIDDEN);
    CHECK(win != nullptr);
    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    CHECK(SDL_GetWindowWMInfo(win, &wm));

    for (TextureUpscaleMode mode : {TextureUpscaleMode::Sharpen, TextureUpscaleMode::Crisp2x,
                                    TextureUpscaleMode::Smooth2x, TextureUpscaleMode::Xbr2x}) {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        PcConfig cfg{};
        cfg.width = 128;
        cfg.height = 128;
        cfg.render_scale = 1.0f;
        cfg.vsync = false;
        cfg.texture_upscale = mode;
        CHECK(gles.Init(wm.info.win.window, 128, 128, cfg));
        gles.RegisterSymbols(loader);

        const uint64_t fn_gen_tex = loader.FindHostSymbol("glGenTextures");
        const uint64_t fn_bind_tex = loader.FindHostSymbol("glBindTexture");
        const uint64_t fn_comp_tex = loader.FindHostSymbol("glCompressedTexImage2D");
        const uint64_t fn_del_tex = loader.FindHostSymbol("glDeleteTextures");
        const uint64_t fn_get_err = loader.FindHostSymbol("glGetError");
        const uint64_t fn_viewport = loader.FindHostSymbol("glViewport");
        const uint64_t fn_get_iv = loader.FindHostSymbol("glGetIntegerv");
        CHECK(fn_gen_tex && fn_bind_tex && fn_comp_tex && fn_del_tex && fn_get_err && fn_viewport && fn_get_iv);

        cpu.CallGuest(fn_viewport, {7, 9, 111, 97});

        uint32_t tids[2]{};
        cpu.CallGuest(fn_gen_tex, {2ULL, reinterpret_cast<uint64_t>(tids)});
        CHECK(tids[0] != 0 && tids[1] != 0);

        // Color texture level 0 + level 1 (must be enhanced once, level 1 skipped cleanly)
        cpu.CallGuest(fn_bind_tex, {0x0DE1ULL, tids[0]});
        cpu.CallGuest(fn_comp_tex, {0x0DE1ULL, 0, 0x8C92ULL, 64, 64, 0,
                                    static_cast<uint64_t>(atc_color.size()),
                                    reinterpret_cast<uint64_t>(atc_color.data())});
        cpu.CallGuest(fn_comp_tex, {0x0DE1ULL, 1, 0x8C92ULL, 32, 32, 0,
                                    static_cast<uint64_t>(atc_mip1.size()),
                                    reinterpret_cast<uint64_t>(atc_mip1.data())});
        CHECK(gles.EnhancedTextureCount() == 1);

        // Normal map level 0 (must be skipped by normal-map detector)
        cpu.CallGuest(fn_bind_tex, {0x0DE1ULL, tids[1]});
        cpu.CallGuest(fn_comp_tex, {0x0DE1ULL, 0, 0x8C92ULL, 64, 64, 0,
                                    static_cast<uint64_t>(atc_norm.size()),
                                    reinterpret_cast<uint64_t>(atc_norm.data())});
        CHECK(gles.EnhancedTextureCount() == 1);

        // Guest viewport and GL error state must remain untouched.
        int32_t vp[4]{};
        cpu.CallGuest(fn_get_iv, {0x0BA2ULL /* GL_VIEWPORT */, reinterpret_cast<uint64_t>(vp)});
        CHECK(vp[0] == 7 && vp[1] == 9 && vp[2] == 111 && vp[3] == 97);
        CHECK(cpu.CallGuest(fn_get_err, {}) == 0);

        cpu.CallGuest(fn_del_tex, {2ULL, reinterpret_cast<uint64_t>(tids)});
        gles.Shutdown();
    }

    SDL_DestroyWindow(win);
    SDL_Quit();
    std::printf("  [PASS] test_gpu_texture_upscale_modes (Sharpen/2xCrisp/2xSmooth/2xXbr + resource usage + normal-map skip)\n");
}

void test_movie_player_and_discord_tracks() {
    // 1. Verify Discord Rich Presence track formatting across v14.0.1 track slugs.
    CHECK(FormatRr3TrackName("Hockenheim") == "Hockenheimring");
    CHECK(FormatRr3TrackName("YasMarina") == "Yas Marina");
    CHECK(FormatRr3TrackName("redbull") == "Red Bull Ring");
    CHECK(FormatRr3TrackName("brazil") == "Interlagos");
    CHECK(FormatRr3TrackName("sebring") == "Sebring");
    CHECK(FormatRr3TrackName("limerock") == "Lime Rock Park");
    CHECK(FormatRr3TrackName("NewYork2021") == "New York");
    CHECK(FormatRr3TrackName("r3Berlin") == "Berlin");

    // 2. Decode real SpeedRush_TV_commercial.mp4 via Media Foundation and present frame through ANGLE.
    const std::filesystem::path mp4_candidates[] = {
        R"(d:\Real Racing 3\com.ea.games.r3_row\.depot\SpeedRush_TV_commercial.mp4)",
        R"(D:\RR3 14.0.1\com.ea.games.r3_row\files\.depot\SpeedRush_TV_commercial.mp4)",
    };
    std::filesystem::path mp4;
    std::error_code ec;
    for (const auto& c : mp4_candidates) {
        if (std::filesystem::is_regular_file(c, ec)) { mp4 = c; break; }
    }
    if (!mp4.empty()) {
        MoviePlayerWin mp;
        CHECK(mp.Open(mp4, /*enable_audio=*/false));
        CHECK(mp.IsPlaying());
        CHECK(mp.Width() >= 320 && mp.Height() >= 180);
        CHECK(mp.FrameBgra() != nullptr);
        CHECK(mp.HasAudio() && mp.AudioSampleRate() >= 22050 && mp.AudioChannels() >= 1);
        CHECK(mp.AudioBytesDecoded() > 0);

        SDL_SetMainReady();
        CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
        SDL_Window* win = SDL_CreateWindow("RR3 Movie Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                           320, 180, SDL_WINDOW_HIDDEN);
        CHECK(win != nullptr);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        CHECK(SDL_GetWindowWMInfo(win, &wm));
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        GlesBridge gles(cpu);
        PcConfig cfg{};
        cfg.width = 320;
        cfg.height = 180;
        cfg.vsync = false;
        CHECK(gles.Init(wm.info.win.window, 320, 180, cfg));
        gles.RegisterSymbols(loader);
        gles.PresentBgraFrame(mp.FrameBgra(), mp.Width(), mp.Height());
        const uint64_t fn_get_err = loader.FindHostSymbol("glGetError");
        CHECK(fn_get_err && cpu.CallGuest(fn_get_err, {}) == 0);
        gles.Shutdown();
        SDL_DestroyWindow(win);
        SDL_Quit();

        const int mw = mp.Width(), mh = mp.Height(), ar = mp.AudioSampleRate(), ac = mp.AudioChannels();
        const size_t ab = mp.AudioBytesDecoded();
        mp.Close();
        CHECK(!mp.IsPlaying());
        std::printf("  [PASS] test_movie_player_and_discord_tracks (MF %dx%d audio=%dHz/%dch %zuB + GL present OK)\n",
                    mw, mh, ar, ac, ab);
    } else {
        std::printf("  [PASS] test_movie_player_and_discord_tracks (Discord slugs OK; no local MP4)\n");
    }
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    test_angle_and_guest_gl();
    test_fake_jvm_roundtrip();
    test_multi_gpu_extensions_and_decoders();
    test_keyboard_text_input();
    test_post_process_fxaa_and_cas();
    test_batch3_gles_jni_and_text_regressions();
    test_atc_fast_decoder_and_shader_cache();
    test_gpu_texture_upscale_modes();
    test_movie_player_and_discord_tracks();
    std::printf("test_gles_jni ALL PASSED\n");
    return 0;
}
