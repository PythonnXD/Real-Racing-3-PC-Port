#include "config.h"
#include "cpu_dynarmic.h"
#include "dist_tools.h"
#include "elf_loader.h"
#include "gles_bridge.h"
#include "input_pc.h"
#include "jni_env.h"
#include "updater.h"
#include "vfs.h"

#include <SDL.h>
#include <SDL_syswm.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

namespace {

void TestKeyboardSmoothSteeringRamp() {
    PcConfig cfg;
    cfg.steer_ramp_rate = 5.0f;   // full lock in 0.2s
    cfg.steer_return_rate = 10.0f; // return in 0.1s

    PcInput in;
    in.Init(cfg);

    // Hold D (steer right) for 100ms -> should be +0.5
    in.SetKeyState(SDLK_d, true);
    in.UpdateFrame(0.05f);
    in.UpdateFrame(0.05f);
    CHECK(std::fabs(in.KeyboardSteer() - 0.5f) < 0.02f);

    // Continue another 150ms -> clamped at +1.0
    in.UpdateFrame(0.05f);
    in.UpdateFrame(0.05f);
    in.UpdateFrame(0.05f);
    CHECK(std::fabs(in.KeyboardSteer() - 1.0f) < 0.01f);

    // Release D for 50ms -> returns at 10.0/s -> 0.5
    in.SetKeyState(SDLK_d, false);
    in.UpdateFrame(0.05f);
    CHECK(std::fabs(in.KeyboardSteer() - 0.5f) < 0.02f);

    // Counter-steer left (A) -> snaps faster across center
    in.SetKeyState(SDLK_a, true);
    in.UpdateFrame(0.05f); // rate = 5 + 10 = 15/s -> step 0.75 -> -0.25
    CHECK(in.KeyboardSteer() < 0.0f);

    // Throttle / Brake mapping
    in.SetKeyState(SDLK_w, true);
    in.SetKeyState(SDLK_s, false);
    in.UpdateFrame(0.016f);
    CHECK(in.KeyboardThrottle() == 1.0f && in.KeyboardBrake() == 0.0f);

    in.SetKeyState(SDLK_w, false);
    in.SetKeyState(SDLK_s, true);
    in.UpdateFrame(0.016f);
    CHECK(in.KeyboardThrottle() == 0.0f && in.KeyboardBrake() == 1.0f);

    // Verify SetButtonValueJNI ABI: (JNIEnv*, jclass, int deviceId, boolean pressed, int buttonOrdinal)
    {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        FakeJvm jvm(cpu);
        JniClassDef cm;
        cm.name = "com/firemint/realracing/ControllerManager";
        jvm.RegisterJniClass(std::move(cm));

        struct BtnCall { int32_t dev; uint32_t pressed; int32_t ord; };
        std::vector<BtnCall> calls;
        int disc_calls = 0;
        int kb_conn_calls = 0;
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_ControllerConnectedJNI",
                                    [&kb_conn_calls](CpuContext& c) {
                                        if (static_cast<int32_t>(c.GetW(4)) == PcInput::kKeyboardDeviceId) ++kb_conn_calls;
                                    });
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_ControllerDisconnectedJNI",
                                    [&disc_calls](CpuContext&) { ++disc_calls; });
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI",
                                    [](CpuContext&) {});
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetButtonValueJNI",
                                    [&calls](CpuContext& c) {
                                        calls.push_back({static_cast<int32_t>(c.GetW(2)),
                                                         c.GetW(3),
                                                         static_cast<int32_t>(c.GetW(4))});
                                    });
        PcInput kb;
        kb.Init(cfg);
        // Must NOT announce virtual keyboard controller before any driving key is pressed
        kb.DispatchToGuest(cpu, loader, jvm, 0);
        CHECK(kb_conn_calls == 0);
        if (kb.ConnectedGamepadCount() == 0) CHECK(!kb.HasAnyControllerAnnounced());
        kb.SetKeyState(SDLK_c, true); // Camera -> Rr3Button::Y (ordinal 3)
        kb.UpdateFrame(0.016f);
        kb.DispatchToGuest(cpu, loader, jvm, 0);
        CHECK(kb_conn_calls == 1 && kb.HasAnyControllerAnnounced());
        CHECK(calls.size() == 1);
        CHECK(calls[0].dev == PcInput::kKeyboardDeviceId);
        CHECK(calls[0].pressed == 1u);
        CHECK(calls[0].ord == static_cast<int32_t>(Rr3Button::Y));

        kb.ResetAllInputs();
        kb.DispatchToGuest(cpu, loader, jvm, 0);
        CHECK(calls.size() == 2 && calls[1].pressed == 0u && calls[1].ord == static_cast<int32_t>(Rr3Button::Y));
        // Mouse clicks/motion must NOT disconnect the virtual keyboard controller once announced
        kb.OnMouseClick();
        kb.DispatchToGuest(cpu, loader, jvm, 0);
        CHECK(kb.HasAnyControllerAnnounced() && disc_calls == 0);
    }

    // Verify keyboard remapping: Space -> Brake (X + L2 + LTrigger, NOT L1 rear_view),
    // V -> Look Back (L1), C -> Camera (Y), Esc -> Pause (Start) + Android Back keycode 4
    {
        CpuRuntime cpu;
        ElfLoader loader(cpu);
        FakeJvm jvm(cpu);
        JniClassDef cm;
        cm.name = "com/firemint/realracing/ControllerManager";
        jvm.RegisterJniClass(std::move(cm));

        struct BtnCall { int32_t dev; uint32_t pressed; int32_t ord; };
        std::vector<BtnCall> btn_calls;
        std::vector<std::pair<int32_t, bool>> android_keys;
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_ControllerConnectedJNI",
                                    [](CpuContext&) {});
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI",
                                    [](CpuContext&) {});
        loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetButtonValueJNI",
                                    [&btn_calls](CpuContext& c) {
                                        btn_calls.push_back({
                                            static_cast<int32_t>(c.GetW(2)),
                                            c.GetW(3),
                                            static_cast<int32_t>(c.GetW(4)),
                                        });
                                    });
        loader.RegisterHostFunction("Java_com_firemint_realracing_MainActivity_onKeyPressed",
                                    [&android_keys](CpuContext& c) {
                                        android_keys.emplace_back(static_cast<int32_t>(c.GetW(2)), true);
                                    });

        PcInput kb;
        kb.Init(cfg);
        // Space -> Brake (X + L2, must NOT trigger L1 rear_view)
        kb.SetKeyState(SDLK_SPACE, true);
        kb.UpdateFrame(0.016f);
        CHECK(kb.KeyboardBrake() == 1.0f);
        kb.DispatchToGuest(cpu, loader, jvm, 1);
        bool saw_x = false, saw_l2 = false, saw_l1 = false;
        for (const auto& b : btn_calls) {
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::X)) saw_x = true;
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::L2)) saw_l2 = true;
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::L1)) saw_l1 = true;
        }
        CHECK(saw_x && saw_l2 && !saw_l1);
        kb.SetKeyState(SDLK_SPACE, false);
        kb.DispatchToGuest(cpu, loader, jvm, 1);
        btn_calls.clear();

        // V -> Look Back (L1 = rear_view), C -> Camera (Y),
        // Esc -> Android Back keycode 4 ONLY (must NOT also assert Start, which causes double-toggle pause/unpause),
        // P -> Start (non-Back secondary pause key)
        kb.SetKeyState(SDLK_v, true);
        kb.SetKeyState(SDLK_c, true);
        kb.SetKeyState(SDLK_ESCAPE, true);
        kb.DispatchToGuest(cpu, loader, jvm, 1);
        bool saw_v_rear = false, saw_c_cam = false, saw_esc_start = false, saw_b = false;
        for (const auto& b : btn_calls) {
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::L1)) saw_v_rear = true;
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::Y)) saw_c_cam = true;
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::Start)) saw_esc_start = true;
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::B)) saw_b = true;
        }
        CHECK(saw_v_rear && saw_c_cam && !saw_esc_start && !saw_b);
        CHECK(android_keys.size() == 1 && android_keys[0].first == 4 && android_keys[0].second);

        btn_calls.clear();
        android_keys.clear();
        kb.SetKeyState(SDLK_p, true);
        kb.DispatchToGuest(cpu, loader, jvm, 1);
        bool saw_p_start = false;
        for (const auto& b : btn_calls) {
            if (b.pressed && b.ord == static_cast<int32_t>(Rr3Button::Start)) saw_p_start = true;
        }
        CHECK(saw_p_start && android_keys.empty());
    }

    std::printf("  [PASS] test_keyboard_smooth_steering_ramp (incl. Space=Brake, V=LookBack, C=Cam, Esc=Pause)\n");
}

void TestVirtualGamepadProfilesAndDetection() {
    CHECK(PcInput::DetectControllerFamily("Xbox Wireless Controller", SDL_CONTROLLER_TYPE_XBOXONE) == "Xbox/XInput");
    CHECK(PcInput::DetectControllerFamily("PS4 Controller", SDL_CONTROLLER_TYPE_PS4) == "DualShock 4");
    CHECK(PcInput::DetectControllerFamily("DualSense Wireless Controller", SDL_CONTROLLER_TYPE_PS5) == "DualSense");
    CHECK(PcInput::DetectControllerFamily("Nintendo Switch Pro Controller", SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO) == "Switch Pro");

    // Attach a real SDL2 virtual game controller and verify hot-plug + axis + button + disconnect!
    SDL_VirtualJoystickDesc desc{};
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.button_mask = 0xFFFF;
    desc.axis_mask = 0x3F;
    desc.name = "DualSense Virtual Controller";
    int dev_idx = SDL_JoystickAttachVirtualEx(&desc);
    CHECK(dev_idx >= 0);

    SDL_PumpEvents();
    PcConfig cfg;
    PcInput in;
    in.Init(cfg);
    CHECK(in.ConnectedGamepadCount() >= 1);

    auto names = in.ConnectedGamepadNames();
    bool found_ds = false;
    for (const auto& n : names) {
        if (n.find("DualSense") != std::string::npos) found_ds = true;
    }
    CHECK(found_ds);

    // Synthesize controller axis & button SDL events and verify exact remapped RR3 ordinals:
    // RB (RIGHTSHOULDER) -> L1 (rear_view), LB (LEFTSHOULDER) -> R1 (camera), A/RT -> throttle, X/LT -> brake
    CpuRuntime cpu;
    ElfLoader loader(cpu);
    FakeJvm jvm(cpu);
    JniClassDef cm;
    cm.name = "com/firemint/realracing/ControllerManager";
    jvm.RegisterJniClass(std::move(cm));
    std::vector<std::pair<int32_t, int32_t>> pad_btns;
    loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_ControllerConnectedJNI",
                                [](CpuContext&) {});
    loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI",
                                [](CpuContext&) {});
    loader.RegisterHostFunction("Java_com_firemint_realracing_ControllerManager_SetButtonValueJNI",
                                [&pad_btns](CpuContext& c) {
                                    if (c.GetW(3)) {
                                        pad_btns.emplace_back(static_cast<int32_t>(c.GetW(2)),
                                                              static_cast<int32_t>(c.GetW(4)));
                                    }
                                });

    SDL_Event ev{};
    ev.type = SDL_CONTROLLERAXISMOTION;
    ev.caxis.which = SDL_JoystickGetDeviceInstanceID(dev_idx);
    ev.caxis.axis = SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
    ev.caxis.value = 32767;
    in.ProcessEvent(ev);

    auto send_pad_btn = [&](Uint8 sdl_btn) {
        SDL_Event be{};
        be.type = SDL_CONTROLLERBUTTONDOWN;
        be.cbutton.which = SDL_JoystickGetDeviceInstanceID(dev_idx);
        be.cbutton.button = sdl_btn;
        in.ProcessEvent(be);
    };
    send_pad_btn(SDL_CONTROLLER_BUTTON_A);
    send_pad_btn(SDL_CONTROLLER_BUTTON_X);
    send_pad_btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER); // RB / PS R1 -> L1 (rear_view)
    send_pad_btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);  // LB / PS L1 -> R1 (camera)
    in.DispatchToGuest(cpu, loader, jvm, 0);

    bool pad_a = false, pad_x = false, pad_rb_rear = false, pad_lb_cam = false;
    for (auto [dev, ord] : pad_btns) {
        if (dev >= 2000) {
            if (ord == static_cast<int32_t>(Rr3Button::A)) pad_a = true;
            if (ord == static_cast<int32_t>(Rr3Button::X)) pad_x = true;
            if (ord == static_cast<int32_t>(Rr3Button::L1)) pad_rb_rear = true;
            if (ord == static_cast<int32_t>(Rr3Button::R1)) pad_lb_cam = true;
        }
    }
    CHECK(pad_a && pad_x && pad_rb_rear && pad_lb_cam);

    // Detach virtual controller and process removal event
    const size_t before_detach = in.ConnectedGamepadCount();
    SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(dev_idx);
    CHECK(SDL_JoystickDetachVirtual(dev_idx) == 0);
    ev.type = SDL_CONTROLLERDEVICEREMOVED;
    ev.cdevice.which = jid;
    in.ProcessEvent(ev);
    CHECK(in.ConnectedGamepadCount() + 1 == before_detach);

    std::printf("  [PASS] test_virtual_gamepad_profiles_and_detection (Xbox/DS4/DualSense/SwitchPro + SDL virtual hotplug)\n");
}

void TestDynamicResizeAndSupersamplingFbo() {
    SDL_Window* win = SDL_CreateWindow("RR3 Resize Test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                       1280, 720, SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
    CHECK(win != nullptr);
    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    CHECK(SDL_GetWindowWMInfo(win, &wm));

    CpuRuntime cpu;
    GlesBridge gles(cpu);
    PcConfig cfg;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.render_scale = 1.5f; // 1920x1080 supersampled!
    cfg.anisotropy = 16;
    cfg.vsync = false;

    CHECK(gles.Init(wm.info.win.window, 1280, 720, cfg));
    CHECK(gles.RenderWidth() == 1920 && gles.RenderHeight() == 1080);

    // Minimized 0x0 resize must be safely ignored
    gles.Resize(0, 0);
    CHECK(gles.RenderWidth() == 1920 && gles.RenderHeight() == 1080);

    // Resize to 1600x900 -> 2400x1350 supersampled FBO
    gles.Resize(1600, 900);
    CHECK(gles.RenderWidth() == 2400 && gles.RenderHeight() == 1350);
    gles.SwapBuffers();

    std::vector<uint8_t> px;
    int rw = 0, rh = 0;
    CHECK(gles.ReadPixelsRgba(px, rw, rh));
    CHECK(rw == 2400 && rh == 1350);

    gles.Shutdown();

    // Fixed-height dynamic-aspect render FBO mode: keeps UI scale fixed (900p) while eliminating
    // black bars on ANY landscape window shape (1312x738, 1600x829 maximized, 1200x800, 1600x900)
    cfg.render_scale = 1.0f;
    CHECK(gles.Init(wm.info.win.window, 1312, 738, cfg, 900));
    CHECK(gles.IsFixedHeightDynamicAspect());
    CHECK(gles.RenderWidth() == 1600 && gles.RenderHeight() == 900);
    int vx = 0, vy = 0, vw = 0, vh = 0;
    gles.GetPresentRect(vx, vy, vw, vh);
    CHECK(vx == 0 && vy == 0 && vw == 1312 && vh == 738);

    // Fullscreen 1600x900 (same 16:9 aspect) -> no FBO resize needed, zero black bars
    CHECK(!gles.Resize(1600, 900));
    CHECK(gles.RenderWidth() == 1600 && gles.RenderHeight() == 900);
    gles.GetPresentRect(vx, vy, vw, vh);
    CHECK(vx == 0 && vy == 0 && vw == 1600 && vh == 900);

    // Maximized window 1600x829 (1.93:1) -> render_w adapts to 1736x900, ZERO black bars!
    CHECK(gles.Resize(1600, 829));
    CHECK(gles.RenderWidth() == 1736 && gles.RenderHeight() == 900);
    gles.GetPresentRect(vx, vy, vw, vh);
    CHECK(vx == 0 && vy == 0 && vw == 1600 && vh == 829);

    // Narrow 3:2 window 1200x800 -> render_w adapts to 1350x900, ZERO black bars!
    CHECK(gles.Resize(1200, 800));
    CHECK(gles.RenderWidth() == 1350 && gles.RenderHeight() == 900);
    gles.GetPresentRect(vx, vy, vw, vh);
    CHECK(vx == 0 && vy == 0 && vw == 1200 && vh == 800);
    gles.Shutdown();

    SDL_DestroyWindow(win);
    std::printf("  [PASS] test_dynamic_resize_and_supersampling_fbo (fixed-height 900p dynamic aspect: 1600x829->1738x900, 1200x800->1350x900, zero black bars)\n");
}

void TestWindowAutoFitAndModes() {
    // 1. User's 1600x900 screen with 40px taskbar (usable=1600x860) and Windows frame borders (31,8,8,8):
    //    Even if config requests 1920x1080, Windowed mode must clamp strictly inside usable bounds!
    WindowGeometry clamped = ComputeSafeWindowGeometry(
        WindowMode::Windowed, 1920, 1080,
        0, 0, 1600, 900,
        0, 0, 1600, 860,
        31, 8, 8, 8);
    CHECK(clamped.w + 16 <= 1600);
    CHECK(clamped.h + 39 <= 860);
    CHECK(clamped.x - 8 >= 0);
    CHECK(clamped.y - 31 >= 0);
    CHECK(clamped.x + clamped.w + 8 <= 1600);
    CHECK(clamped.y + clamped.h + 8 <= 860);
    CHECK(clamped.w > clamped.h);

    // 2. Auto-detect (0x0) on 1600x900 fits comfortably inside usable bounds at 16:9
    WindowGeometry autog = ComputeSafeWindowGeometry(
        WindowMode::Windowed, 0, 0,
        0, 0, 1600, 900,
        0, 0, 1600, 860,
        31, 8, 8, 8);
    CHECK(autog.w >= 640 && autog.h >= 360);
    CHECK(autog.w + 16 <= 1600 && autog.h + 39 <= 860);
    CHECK(autog.x - 8 >= 0 && autog.y - 31 >= 0);

    // 3. Borderless & Fullscreen fill full display bounds (1600x900 at 0,0)
    WindowGeometry bl = ComputeSafeWindowGeometry(
        WindowMode::Borderless, 0, 0,
        0, 0, 1600, 900,
        0, 0, 1600, 860,
        31, 8, 8, 8);
    CHECK(bl.x == 0 && bl.y == 0 && bl.w == 1600 && bl.h == 900);

    WindowGeometry fs = ComputeSafeWindowGeometry(
        WindowMode::Fullscreen, 1920, 1080,
        0, 0, 1600, 900,
        0, 0, 1600, 860,
        31, 8, 8, 8);
    CHECK(fs.x == 0 && fs.y == 0 && fs.w == 1600 && fs.h == 900);

    // 4. ParseWindowMode covers all three modes + aliases
    CHECK(ParseWindowMode("windowed") == WindowMode::Windowed);
    CHECK(ParseWindowMode("borderless") == WindowMode::Borderless);
    CHECK(ParseWindowMode("borderless_windowed") == WindowMode::Borderless);
    CHECK(ParseWindowMode("fullscreen") == WindowMode::Fullscreen);

    // 5. Verify on real Windows HWND that SDL_SetWindowPosition/Size stays strictly inside usable work area!
    SDL_Rect full_b{0, 0, 1280, 720}, usable_b{0, 0, 1280, 720};
    SDL_GetDisplayBounds(0, &full_b);
    SDL_GetDisplayUsableBounds(0, &usable_b);
    SDL_Window* w = SDL_CreateWindow("RR3 Fit Test", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     1280, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN);
    CHECK(w != nullptr);
    int bt = 31, bl_px = 8, bb = 8, br = 8;
    SDL_GetWindowBordersSize(w, &bt, &bl_px, &bb, &br);
    WindowGeometry real_g = ComputeSafeWindowGeometry(
        WindowMode::Windowed, 3840, 2160,
        full_b.x, full_b.y, full_b.w, full_b.h,
        usable_b.x, usable_b.y, usable_b.w, usable_b.h,
        bt, bl_px, bb, br);
    SDL_SetWindowSize(w, real_g.w, real_g.h);
    SDL_SetWindowPosition(w, real_g.x, real_g.y);
    SDL_ShowWindow(w);
    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    CHECK(SDL_GetWindowWMInfo(w, &wm) && wm.info.win.window != nullptr);
    RECT outer{};
    CHECK(GetWindowRect(wm.info.win.window, &outer) != 0);
    // Allow DWM invisible shadow tolerance, never overflowing usable screen
    CHECK(outer.left >= usable_b.x - 10 && outer.top >= usable_b.y - 2);
    CHECK(outer.right <= usable_b.x + usable_b.w + 10 && outer.bottom <= usable_b.y + usable_b.h + 10);

    // 6. Verify Borderless and Fullscreen transitions reach exact native display pixel dimensions
    SDL_SetWindowBordered(w, SDL_FALSE);
    SDL_SetWindowResizable(w, SDL_FALSE);
    SDL_SetWindowSize(w, full_b.w, full_b.h);
    SDL_SetWindowPosition(w, full_b.x, full_b.y);
    SDL_PumpEvents();
    int bw = 0, bh = 0;
    SDL_GetWindowSizeInPixels(w, &bw, &bh);
    CHECK(bw == full_b.w && bh == full_b.h);

    SDL_DisplayMode dm{};
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0) {
        SDL_SetWindowDisplayMode(w, &dm);
    }
    if (SDL_SetWindowFullscreen(w, SDL_WINDOW_FULLSCREEN) != 0) {
        CHECK(SDL_SetWindowFullscreen(w, SDL_WINDOW_FULLSCREEN_DESKTOP) == 0);
    }
    SDL_PumpEvents();
    int fw = 0, fh = 0;
    SDL_GetWindowSizeInPixels(w, &fw, &fh);
    CHECK(fw == full_b.w && fh == full_b.h);
    SDL_SetWindowFullscreen(w, 0);
    SDL_DestroyWindow(w);

    std::printf("  [PASS] test_window_autofit_and_modes (1600x900 clamp=%dx%d auto=%dx%d, host outer=%ldx%ld within usable=%dx%d, borderless=%dx%d, fullscreen=%dx%d)\n",
                clamped.w, clamped.h, autog.w, autog.h,
                outer.right - outer.left, outer.bottom - outer.top, usable_b.w, usable_b.h,
                bw, bh, fw, fh);
}

void TestConfigQualityVerboseAndDistTools() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "rr3_pc_dist_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // 1. Config save + reload round-trip (QualityPreset Low/Med/High/Ultra + Verbose + VSync)
    PcConfig out_cfg;
    out_cfg.window_mode = WindowMode::Borderless;
    out_cfg.vsync = false;
    out_cfg.quality_preset = QualityPreset::Medium;
    out_cfg.verbose_logs = true;
    out_cfg.fps_cap = 144;
    out_cfg.render_scale = 1.25f;
    out_cfg.anisotropy = 8;
    const fs::path ini = tmp / "test_rr3.ini";
    CHECK(SaveConfig(ini, out_cfg));
    PcConfig in_cfg = LoadConfig(ini);
    CHECK(in_cfg.window_mode == WindowMode::Borderless);
    CHECK(!in_cfg.vsync);
    CHECK(in_cfg.quality_preset == QualityPreset::Medium);
    CHECK(in_cfg.verbose_logs);
    CHECK(in_cfg.fps_cap == 144);
    CHECK(std::fabs(in_cfg.render_scale - 1.25f) < 0.01f);
    CHECK(in_cfg.anisotropy == 8);

    // 2. Verify all 4 native Android quality profile files exist in stock .depot or apk/res
    const fs::path stock_ro = R"(d:\Real Racing 3\com.ea.games.r3_row\files)";
    if (fs::is_directory(stock_ro / ".depot", ec)) {
        LayeredVfs vfs;
        vfs.Initialize(stock_ro, tmp / "vfs_ud");
        for (QualityPreset qp : {QualityPreset::Low, QualityPreset::Medium, QualityPreset::High, QualityPreset::Ultra}) {
            std::string stem = QualityPresetToAndroidStem(qp);
            auto p1 = vfs.ResolveRead("/storage/rr3/.depot/eds/" + stem + ".plist");
            if (!fs::is_regular_file(p1, ec)) p1 = vfs.ResolveRead("/storage/rr3/apk/res/eds/" + stem + ".plist");
            auto p2 = vfs.ResolveRead("/storage/rr3/.depot/feats/" + stem + ".feats");
            if (!fs::is_regular_file(p2, ec)) p2 = vfs.ResolveRead("/storage/rr3/apk/res/feats/" + stem + ".feats");
            CHECK(fs::is_regular_file(p1, ec));
            CHECK(fs::is_regular_file(p2, ec));
        }
    }

    // 3. Export & Import user save data + safety auto-backup verification
    const fs::path ud = tmp / "userdata";
    fs::create_directories(ud / "doc", ec);
    {
        std::ofstream f(ud / "doc" / "character.2.dat", std::ios::binary);
        f << "SAVE_V1_ORIGINAL";
    }
    const fs::path exp_dir = tmp / "exported";
    std::string msg;
    CHECK(ExportUserData(ud, exp_dir, msg));
    CHECK(fs::is_regular_file(exp_dir / "character.2.dat", ec));

    // Modify import source to V2 and import -> must overwrite doc AND create doc_backup_* with V1!
    const fs::path imp_dir = tmp / "incoming" / "files" / "doc";
    fs::create_directories(imp_dir, ec);
    {
        std::ofstream f(imp_dir / "character.2.dat", std::ios::binary);
        f << "SAVE_V2_IMPORTED";
    }
    CHECK(ImportUserData(tmp / "incoming", ud, msg));
    {
        std::ifstream f(ud / "doc" / "character.2.dat", std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(f)), {});
        CHECK(content == "SAVE_V2_IMPORTED");
    }
    bool found_backup = false;
    for (const auto& entry : fs::directory_iterator(ud, ec)) {
        if (entry.is_directory() && entry.path().filename().string().rfind("doc_backup_", 0) == 0) {
            std::ifstream bf(entry.path() / "character.2.dat", std::ios::binary);
            std::string bcontent((std::istreambuf_iterator<char>(bf)), {});
            if (bcontent == "SAVE_V1_ORIGINAL") found_backup = true;
        }
    }
    CHECK(found_backup);

    // 3b. Single-file ExportSaveFile (.dat & .zip) + ImportSaveFiles (.dat & .zip) round-trip
    const fs::path exp_dat = tmp / "character_copy.dat";
    const fs::path exp_zip = tmp / "full_backup.zip";
    CHECK(ExportSaveFile(ud, exp_dat, msg));
    CHECK(fs::is_regular_file(exp_dat, ec));
    CHECK(ExportSaveFile(ud, exp_zip, msg));
    CHECK(fs::is_regular_file(exp_zip, ec));

    const fs::path ud2 = tmp / "userdata_restore";
    CHECK(ImportSaveFiles({exp_zip}, ud2, msg));
    {
        std::ifstream f(ud2 / "doc" / "character.2.dat", std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(f)), {});
        CHECK(content == "SAVE_V2_IMPORTED");
    }

    // 4. APK extractor + BCrypt SHA-256 + res/xR.zip extraction against stock read-only APK
    fs::path stock_apk = R"(d:\Real Racing 3\RR3 14.0.1.apk)";
    if (!fs::is_regular_file(stock_apk, ec)) {
        stock_apk = R"(d:\Real Racing 3\RR3 v14.0.1_row.apk)";
    }
    if (fs::is_regular_file(stock_apk, ec)) {
        const fs::path ext_dir = tmp / "extracted_libs";
        CHECK(ExtractArm64LibsFromApk(stock_apk, ext_dir, msg));
        CHECK(ComputeFileSha256Hex(ext_dir / "libRealRacing3.so") == kExpectedRr3SoSha256);

        // Verify res/xR.zip auto-unpacks into userdata/apk/res without touching readonly_files_dir
        const fs::path empty_ro = tmp / "empty_ro";
        const fs::path res_ud = tmp / "res_ud";
        fs::create_directories(empty_ro / ".depot", ec);
        CHECK(EnsureApkResExtracted(stock_apk, empty_ro, res_ud, msg));
        CHECK(fs::is_regular_file(res_ud / "apk" / "res" / "asset_list_base.txt", ec));
        CHECK(fs::is_regular_file(res_ud / "apk" / "res" / "Shaders" / "2dimage.vsh", ec));
        CHECK(fs::file_size(res_ud / "apk" / "res" / "Shaders" / "2dimage.vsh", ec) == 342);
        CHECK(!fs::exists(empty_ro / "apk", ec));
    }

    // 5. DetectDepotProfile across all 4 GPU packs (Adreno/Mali/Xclipse/PowerVR) and 3 GUI tiers
    {
        auto make_pack = [&](const char* name, const char* tex_ext, const char* gui_tier) -> DepotProfile {
            const fs::path root = tmp / name;
            fs::create_directories(root / ".depot" / "gui_assets" / gui_tier, ec);
            fs::create_directories(root / ".depot" / "vehicles", ec);
            for (int i = 0; i < 6; ++i) {
                std::ofstream f(root / ".depot" / "gui_assets" / gui_tier / ("ui_" + std::to_string(i) + tex_ext));
                f << "x";
            }
            {
                std::ofstream cf(root / ".depot" / "asset_list_base.txtCache.txt", std::ios::binary);
                const uint8_t hdr[8] = {0x9d, 0xf3, 0xf6, 0xa4, 0x04, 0x00, 0x00, 0x00};
                cf.write(reinterpret_cast<const char*>(hdr), 8);
                cf << "7469\n";
            }
            return DetectDepotProfile(root, tmp / (std::string(name) + "_ud"));
        };
        auto p_atc = make_pack("pack_adreno", ".atc.dds.z", "2048x1536");
        CHECK(p_atc.gpu_format == DepotGpuFormat::Atc && p_atc.gui_tier == DepotGuiTier::Res2048x1536 && p_atc.cache_build_id == "7469");
        auto p_etc = make_pack("pack_mali", ".etc.dds.z", "960x640");
        CHECK(p_etc.gpu_format == DepotGpuFormat::Etc && p_etc.gui_tier == DepotGuiTier::Res960x640);
        auto p_dxt = make_pack("pack_xclipse", ".dxt.dds.z", "480x320");
        CHECK(p_dxt.gpu_format == DepotGpuFormat::Dxt && p_dxt.gui_tier == DepotGuiTier::Res480x320);
        auto p_pvr = make_pack("pack_powervr", ".ptc.pvr.z", "2048x1536");
        CHECK(p_pvr.gpu_format == DepotGpuFormat::Pvrtc && p_pvr.gui_tier == DepotGuiTier::Res2048x1536);

        // Older RR3 builds (e.g. v3.6.0) use .depot/assets_<tier>/ instead of gui_assets/<tier>/.
        const fs::path legacy_root = tmp / "pack_legacy_360";
        fs::create_directories(legacy_root / ".depot" / "assets_2048x1536", ec);
        for (int i = 0; i < 6; ++i) {
            std::ofstream f(legacy_root / ".depot" / "assets_2048x1536" / ("ui_" + std::to_string(i) + ".atc.dds.z"));
            f << "x";
        }
        auto p_leg = DetectDepotProfile(legacy_root, tmp / "pack_legacy_360_ud");
        CHECK(p_leg.gui_tier == DepotGuiTier::Res2048x1536 && p_leg.gui_2048_count == 6);

        // Partial/leftover 960x640 files next to a full 2048x1536 pack must NOT bypass 2048 boot match at 100% (1920x1080).
        DepotProfile p_partial_2048;
        p_partial_2048.gui_tier = DepotGuiTier::Res2048x1536;
        p_partial_2048.gui_2048_count = 500;
        p_partial_2048.gui_960_count = 18;
        CHECK(IsDepotGuiTierInstalled(p_partial_2048, DepotGuiTier::Res2048x1536));
        CHECK(!IsDepotGuiTierInstalled(p_partial_2048, DepotGuiTier::Res960x640));
        int bw = 0, bh = 0;
        CHECK(ComputeBootGuiView(1920, 1080, p_partial_2048, bw, bh));
        CHECK(bw == 2048 && bh == 1152);
        CHECK(!ComputeBootGuiView(2880, 1620, p_partial_2048, bw, bh));
        CHECK(bw == 2880 && bh == 1620);

        // Partial leftover 2048x1536 files next to a full 960x640 pack must clamp 150% (2880x1620) boot to <=1920x1080.
        DepotProfile p_partial_960;
        p_partial_960.gui_tier = DepotGuiTier::Res960x640;
        p_partial_960.gui_960_count = 500;
        p_partial_960.gui_2048_count = 12;
        CHECK(IsDepotGuiTierInstalled(p_partial_960, DepotGuiTier::Res960x640));
        CHECK(!IsDepotGuiTierInstalled(p_partial_960, DepotGuiTier::Res2048x1536));
        CHECK(ComputeBootGuiView(2880, 1620, p_partial_960, bw, bh));
        CHECK(bw == 1920 && bh == 1080);
        CHECK(!ComputeBootGuiView(1920, 1080, p_partial_960, bw, bh));

        // Full multi-tier depots boot directly at native resolution with no post-boot resize.
        DepotProfile p_multi;
        p_multi.gui_tier = DepotGuiTier::Res2048x1536;
        p_multi.gui_2048_count = 500;
        p_multi.gui_960_count = 500;
        CHECK(IsDepotGuiTierInstalled(p_multi, DepotGuiTier::Res960x640));
        CHECK(!ComputeBootGuiView(1920, 1080, p_multi, bw, bh));
        CHECK(bw == 1920 && bh == 1080);
    }

    // 6. Updater: semver comparison, trusted URL check, GitHub JSON parsing, and safe zip staging
    {
        CHECK(CompareSemver("1.0.0", "v1.1.0") < 0);
        CHECK(CompareSemver("v1.1.0", "1.1.0") == 0);
        CHECK(CompareSemver("1.10.0", "1.2.0") > 0);
        CHECK(CompareSemver("2.0.0", "1.9.9") > 0);

        CHECK(IsTrustedGithubUrl("https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/download/v1.1.0/RealRacing3-PC-Port.zip"));
        CHECK(IsTrustedGithubUrl("https://objects.githubusercontent.com/github-production-release-asset/foo.zip"));
        CHECK(!IsTrustedGithubUrl("http://github.com/foo.zip"));
        CHECK(!IsTrustedGithubUrl("https://evil-github.com.attacker.test/foo.zip"));

        const std::string sample_json = R"({
            "tag_name": "v1.2.0",
            "name": "Real Racing 3 PC Port v1.2.0",
            "draft": false,
            "prerelease": false,
            "html_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/tag/v1.2.0",
            "body": "Line 1\r\n- Fix A\r\n- Fix \"B\"",
            "assets": [
                {"name": "checksums.txt", "size": 128, "browser_download_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/download/v1.2.0/checksums.txt"},
                {"name": "RealRacing3-PC-Port.zip", "size": 7458423, "browser_download_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/download/v1.2.0/RealRacing3-PC-Port.zip"}
            ]
        })";
        ReleaseInfo rel = ParseLatestReleaseJson(sample_json, "1.1.0");
        CHECK(rel.ok && rel.update_available);
        CHECK(rel.latest_version == "1.2.0" && rel.asset_name == "RealRacing3-PC-Port.zip" && rel.asset_size == 7458423);
        CHECK(rel.release_notes.find("Fix \"B\"") != std::string::npos);

        ReleaseInfo same = ParseLatestReleaseJson(sample_json, "1.2.0");
        CHECK(same.ok && !same.update_available);

        // Stage extraction from our real packaged dist zip into temp install dir:
        // verify rr3_pc.exe extracts AND existing rr3_pc.ini is preserved (not overwritten in staging)!
        const fs::path dist_zip = R"(d:\Real Racing 3\dist\RealRacing3-PC-Port-Win64.zip)";
        if (fs::is_regular_file(dist_zip, ec)) {
            const fs::path inst = tmp / "fake_install";
            const fs::path stage = inst / "_update_staging";
            fs::create_directories(inst, ec);
            { std::ofstream ini_f(inst / "rr3_pc.ini"); ini_f << "custom_user_setting=1\n"; }
            std::string uerr;
            CHECK(ExtractUpdateZipToStaging(dist_zip, stage, inst, uerr));
            CHECK(fs::is_regular_file(stage / "rr3_pc.exe", ec));
            CHECK(fs::is_regular_file(stage / "SDL2.dll", ec));
            CHECK(!fs::exists(stage / "rr3_pc.ini", ec)); // user's existing INI must NOT be overwritten!
        }

        // Config round-trip for updater & online_mode flags
        PcConfig uc;
        CHECK(!uc.extended_draw_distance);
        uc.extended_draw_distance = true;
        uc.auto_check_updates = true;
        uc.auto_install_updates = true;
        uc.skipped_update_version = "1.1.0";
        uc.online_mode = true;
        const fs::path uini = tmp / "upd_cfg.ini";
        CHECK(SaveConfig(uini, uc));
        PcConfig uc2 = LoadConfig(uini);
        CHECK(uc2.extended_draw_distance && uc2.auto_check_updates && uc2.auto_install_updates &&
              uc2.skipped_update_version == "1.1.0" && uc2.online_mode);

        // Verify patched Project Resurrection APK (rr3-b62.apk) is recognized version-independently
        // and allows launching without a separate readonly com.ea.games.r3_row data folder!
        const fs::path prr_apk = R"(d:\Real Racing 3\rr3-b62.apk)";
        if (fs::is_regular_file(prr_apk, ec)) {
            const fs::path prr_dir = tmp / "prr_work" / "work_bins" / "lib" / "arm64-v8a";
            std::string pmsg;
            CHECK(ExtractArm64LibsFromApk(prr_apk, prr_dir, pmsg));
            CHECK(IsCompatibleRr3_14_0_1So(prr_dir / "libRealRacing3.so"));
            CHECK(IsProjectResurrectionSo(prr_dir / "libRealRacing3.so"));
            CHECK(pmsg.find("Project Resurrection") != std::string::npos);

            PcConfig prr_cfg;
            prr_cfg.work_bins_dir = prr_dir.string();
            prr_cfg.userdata_dir = (tmp / "prr_work" / "userdata").string();
            prr_cfg.readonly_files_dir = (tmp / "nonexistent_data").string();
            GameDataStatus prr_st = CheckGameDataStatus(prr_cfg);
            CHECK(prr_st.has_libs && prr_st.is_project_resurrection && !prr_st.has_depot && prr_st.CanLaunch());

            // Once assets are downloaded into userdata/.depot, CheckGameDataStatus recognizes it as a local depot.
            fs::create_directories(fs::path(prr_cfg.userdata_dir) / ".depot" / "gui_assets" / "2048x1536", ec);
            {
                std::ofstream df(fs::path(prr_cfg.userdata_dir) / ".depot" / "gui_assets" / "2048x1536" / "ui_0.atc.dds.z");
                df << "x";
            }
            GameDataStatus prr_dl = CheckGameDataStatus(prr_cfg);
            CHECK(prr_dl.has_libs && prr_dl.is_project_resurrection && prr_dl.has_depot &&
                  prr_dl.depot_profile.gui_tier == DepotGuiTier::Res2048x1536);

            // ClearPortRuntimeFolders deletes top-level work_bins and userdata cleanly
            fs::create_directories(fs::path(prr_cfg.userdata_dir) / "doc", ec);
            std::string cmsg;
            CHECK(ClearPortRuntimeFolders(prr_cfg.userdata_dir, prr_cfg.work_bins_dir, prr_cfg.readonly_files_dir, cmsg));
            CHECK(!fs::exists(prr_cfg.userdata_dir, ec));
            CHECK(!fs::exists(tmp / "prr_work" / "work_bins", ec));

            // Versioned extraction isolates PRR and stock v14.0.1 under versions/<id>.
            const fs::path ver_base = tmp / "ver_base";
            PcConfig vcfg;
            std::string pid_prr, vmsg;
            CHECK(ExtractApkToVersionProfile(prr_apk, ver_base, vcfg, pid_prr, vmsg));
            CHECK(pid_prr == "Project-Resurrection");
            CHECK(vcfg.active_version == "Project-Resurrection");
            CHECK(vcfg.apk_path == prr_apk.string());
            CHECK(vcfg.online_mode);
            CHECK(vcfg.readonly_files_dir.empty());
            CHECK(fs::is_regular_file(ver_base / "versions" / "Project-Resurrection" / "work_bins" / "lib" / "arm64-v8a" / "libRealRacing3.so", ec));
            fs::create_directories(fs::path(vcfg.userdata_dir) / "doc", ec);
            { std::ofstream sv(fs::path(vcfg.userdata_dir) / "doc" / "prr.dat"); sv << "PRR_SAVE"; }

            const fs::path stock_apk = R"(d:\Real Racing 3\RR3 v14.0.1_row.apk)";
            if (fs::is_regular_file(stock_apk, ec)) {
                std::string pid_stock;
                CHECK(ExtractApkToVersionProfile(stock_apk, ver_base, vcfg, pid_stock, vmsg));
                CHECK(pid_stock == "RR3-v14.0.1");
                CHECK(vcfg.active_version == "RR3-v14.0.1");
                CHECK(vcfg.apk_path == stock_apk.string());
                const fs::path stock_data = tmp / "stock_data_ro";
                fs::create_directories(stock_data / ".depot", ec);
                vcfg.readonly_files_dir = stock_data.string();
                vcfg.online_mode = false;
                CHECK(SaveVersionProfileMeta(ver_base, "RR3-v14.0.1", vcfg));

                // Failed extraction of an invalid or 32-bit-only APK must not touch the active profile.
                const fs::path bad_apk = tmp / "not_arm64.apk";
                { std::ofstream bf(bad_apk, std::ios::binary); bf << "not a zip"; }
                std::string pid_bad;
                CHECK(!ExtractApkToVersionProfile(bad_apk, ver_base, vcfg, pid_bad, vmsg));
                CHECK(vcfg.active_version == "RR3-v14.0.1");
                CHECK(vcfg.apk_path == stock_apk.string());
                CHECK(vcfg.readonly_files_dir == stock_data.string());

                // PRR save and profile.ini must remain untouched with its own APK and empty data folder.
                CHECK(fs::is_regular_file(ver_base / "versions" / "Project-Resurrection" / "userdata" / "doc" / "prr.dat", ec));
                auto profiles = ListVersionProfiles(ver_base);
                CHECK(profiles.size() == 2);
                CHECK(LoadVersionProfileMeta(ver_base, "Project-Resurrection", vcfg));
                CHECK(vcfg.active_version == "Project-Resurrection");
                CHECK(vcfg.apk_path == prr_apk.string());
                CHECK(vcfg.readonly_files_dir.empty());
                CHECK(vcfg.online_mode);
                CHECK(fs::is_regular_file(fs::path(vcfg.userdata_dir) / "doc" / "prr.dat", ec));

                // Switch back to RR3-v14.0.1 and verify its APK and data folder are restored.
                CHECK(LoadVersionProfileMeta(ver_base, "RR3-v14.0.1", vcfg));
                CHECK(vcfg.active_version == "RR3-v14.0.1");
                CHECK(vcfg.apk_path == stock_apk.string());
                CHECK(vcfg.readonly_files_dir == stock_data.string());
                CHECK(!vcfg.online_mode);

                // Creating a custom named snapshot and extracting into it keeps the custom folder name.
                std::string pid_custom;
                CHECK(CreateVersionProfile(ver_base, "My PRR Snapshot", vcfg, pid_custom, vmsg));
                CHECK(pid_custom == "My-PRR-Snapshot");
                CHECK(vcfg.active_version == "My-PRR-Snapshot");
                CHECK(vcfg.apk_path.empty());
                CHECK(vcfg.readonly_files_dir.empty());
                CHECK(!vcfg.online_mode);
                std::string pid_ext_custom;
                CHECK(ExtractApkToVersionProfile(prr_apk, ver_base, vcfg, pid_ext_custom, vmsg));
                CHECK(pid_ext_custom == "My-PRR-Snapshot");
                CHECK(vcfg.active_version == "My-PRR-Snapshot");
                CHECK(vcfg.apk_path == prr_apk.string());
                CHECK(vcfg.online_mode);
                CHECK(fs::is_regular_file(ver_base / "versions" / "My-PRR-Snapshot" / "work_bins" / "lib" / "arm64-v8a" / "libRealRacing3.so", ec));

                // Turning Online mode OFF on an existing PRR profile must stay OFF on re-extract.
                vcfg.online_mode = false;
                CHECK(SaveVersionProfileMeta(ver_base, "My-PRR-Snapshot", vcfg));
                CHECK(ExtractApkToVersionProfile(prr_apk, ver_base, vcfg, pid_ext_custom, vmsg));
                CHECK(!vcfg.online_mode);

                // Delete RR3-v14.0.1 while keeping PRR intact.
                CHECK(DeleteVersionProfile(ver_base, "RR3-v14.0.1", {}, vmsg));
                CHECK(!fs::exists(ver_base / "versions" / "RR3-v14.0.1", ec));
                CHECK(fs::is_regular_file(ver_base / "versions" / "Project-Resurrection" / "userdata" / "doc" / "prr.dat", ec));
            }
            // Verify DetectInstalledGameVersion reads APK manifest versionName + active_version fallback
            {
                PcConfig vc;
                vc.apk_path = R"(d:\Real Racing 3\RR3 v14.0.1_row.apk)";
                if (fs::is_regular_file(vc.apk_path, ec)) {
                    CHECK(DetectInstalledGameVersion(vc) == "14.0.1");
                }
                const fs::path apk76 = R"(d:\Real Racing 3\Real_Racing_3_7.6.0-ROW_[min4.1(16)][targ9(28)][ES2.0][ARMv7-8].apk)";
                if (fs::is_regular_file(apk76, ec)) {
                    vc.apk_path = apk76.string();
                    CHECK(DetectInstalledGameVersion(vc) == "7.6.0");
                }
                vc.apk_path.clear();
                vc.active_version = "RR3-v7.6.0-Premium";
                CHECK(DetectInstalledGameVersion(vc) == "7.6.0");
            }
        }

        // Manual version snapshot creation and per-profile path isolation (runs without external APKs)
        {
            const fs::path snap_base = tmp / "snap_base";
            PcConfig sc;
            std::string sid, smsg;
            CHECK(!CreateVersionProfile(snap_base, "", sc, sid, smsg));
            CHECK(!CreateVersionProfile(snap_base, "   ---   ", sc, sid, smsg));
            CHECK(CreateVersionProfile(snap_base, "7.6.0 Clean", sc, sid, smsg));
            CHECK(sid == "7.6.0-Clean");
            CHECK(sc.active_version == "7.6.0-Clean");
            CHECK(sc.apk_path.empty() && sc.readonly_files_dir.empty() && !sc.online_mode);
            CHECK(!CreateVersionProfile(snap_base, "7.6.0 Clean", sc, sid, smsg)); // duplicate rejected

            sc.apk_path = R"(C:\apks\rr3_760.apk)";
            sc.readonly_files_dir = R"(C:\data\760\files)";
            sc.online_mode = false;
            CHECK(SaveVersionProfileMeta(snap_base, "7.6.0-Clean", sc));

            CHECK(CreateVersionProfile(snap_base, "PRR Fresh", sc, sid, smsg));
            CHECK(sid == "PRR-Fresh");
            CHECK(sc.apk_path.empty() && sc.readonly_files_dir.empty());
            sc.apk_path = R"(C:\apks\prr.apk)";
            sc.online_mode = true;
            CHECK(SaveVersionProfileMeta(snap_base, "PRR-Fresh", sc));

            // Legacy root profile also stores and restores its own paths cleanly.
            fs::create_directories(snap_base / "userdata", ec);
            PcConfig leg;
            leg.apk_path = R"(C:\apks\legacy_1401.apk)";
            leg.readonly_files_dir = R"(C:\data\legacy\files)";
            leg.online_mode = false;
            CHECK(SaveVersionProfileMeta(snap_base, "", leg));

            CHECK(LoadVersionProfileMeta(snap_base, "7.6.0-Clean", sc));
            CHECK(sc.apk_path == R"(C:\apks\rr3_760.apk)");
            CHECK(sc.readonly_files_dir == R"(C:\data\760\files)");
            CHECK(!sc.online_mode);

            CHECK(LoadVersionProfileMeta(snap_base, "PRR-Fresh", sc));
            CHECK(sc.apk_path == R"(C:\apks\prr.apk)");
            CHECK(sc.readonly_files_dir.empty());
            CHECK(sc.online_mode);

            CHECK(LoadVersionProfileMeta(snap_base, "", sc));
            CHECK(sc.active_version.empty());
            CHECK(sc.apk_path == R"(C:\apks\legacy_1401.apk)");
            CHECK(sc.readonly_files_dir == R"(C:\data\legacy\files)");
        }

        // Secondary keybinding INI roundtrip (incl. cleared "None" secondary & legacy key_handbrake migration)
        {
            const fs::path kb_ini = tmp / "keybinds_v131.ini";
            PcConfig kc;
            kc.key_throttle = "I";
            kc.key_throttle_2 = "Up";
            kc.key_brake = "K";
            kc.key_brake_2 = "";
            kc.key_camera_2 = "Tab";
            kc.key_rear_view_2 = "B";
            kc.key_pause_2 = "";
            CHECK(SaveConfig(kb_ini, kc));
            PcConfig loaded = LoadConfig(kb_ini);
            CHECK(loaded.key_throttle == "I" && loaded.key_throttle_2 == "Up");
            CHECK(loaded.key_brake == "K" && loaded.key_brake_2.empty());
            CHECK(loaded.key_camera_2 == "Tab" && loaded.key_rear_view_2 == "B");
            CHECK(loaded.key_pause_2.empty());

            // Legacy v1.3.0 INI with key_handbrake migrates into key_brake_2
            const fs::path leg_ini = tmp / "legacy_v130.ini";
            {
                std::ofstream f(leg_ini);
                f << "[input]\nkey_brake=S\nkey_handbrake=Left Shift\n";
            }
            PcConfig mig = LoadConfig(leg_ini);
            CHECK(mig.key_brake == "S" && mig.key_brake_2 == "Left Shift");

            // PcInput secondary keys: camera_alt / rear_view_alt work, and SDLK_UNKNOWN never triggers
            PcInput sec_in;
            sec_in.Init(loaded);
            KeyBindings sb;
            sb.camera = SDLK_c;
            sb.camera_alt = SDLK_TAB;
            sb.rear_view = SDLK_v;
            sb.rear_view_alt = SDLK_UNKNOWN;
            sb.brake = SDLK_k;
            sb.brake_alt = SDLK_UNKNOWN;
            sec_in.SetBindings(sb);
            sec_in.SetKeyState(SDLK_UNKNOWN, true);
            sec_in.UpdateFrame(0.016f);
            CHECK(!sec_in.HasAnyKeyboardDriveInput());
            sec_in.SetKeyState(SDLK_TAB, true);
            sec_in.UpdateFrame(0.016f);
            CHECK(sec_in.HasAnyKeyboardDriveInput());
        }

        // Verify EnsureDepotOverlayConsistent clears stale mismatched userdata/.depot cache while keeping doc/ saves
        {
            const fs::path ro_v7 = tmp / "ro_v7";
            const fs::path ud_ov = tmp / "ud_ov";
            fs::create_directories(ro_v7 / ".depot", ec);
            fs::create_directories(ud_ov / ".depot", ec);
            fs::create_directories(ud_ov / "doc", ec);
            auto write_cache = [](const fs::path& p, const char* build) {
                std::ofstream f(p, std::ios::binary);
                const uint8_t hdr[8] = {0x9d, 0xf3, 0xf6, 0xa4, 0x04, 0x00, 0x00, 0x00};
                f.write(reinterpret_cast<const char*>(hdr), 8);
                f << build << "\n/0.dat\tdeadbeef\n";
            };
            write_cache(ro_v7 / ".depot" / "asset_list_base.txtCache.txt", "5452");
            write_cache(ud_ov / ".depot" / "asset_list_base.txtCache.txt", "140100");
            { std::ofstream sv(ud_ov / "doc" / "character.2.dat"); sv << "KEEP"; }
            std::string dmsg;
            CHECK(EnsureDepotOverlayConsistent(ro_v7, ud_ov, dmsg));
            CHECK(!fs::exists(ud_ov / ".depot" / "asset_list_base.txtCache.txt", ec));
            CHECK(fs::is_regular_file(ud_ov / "doc" / "character.2.dat", ec));
        }

        // Verify 32-bit ARMv7 APK extraction + status detection when v3.6.0 APK is present locally
        const fs::path apk360(R"(D:\Real Racing 3\com.ea.games.r3_row. 3.6.0 .apk)");
        const fs::path data360(R"(D:\Real Racing 3\com.ea.games.r3_row)");
        if (fs::is_regular_file(apk360, ec) && fs::is_directory(data360 / ".depot", ec)) {
            const fs::path base32 = tmp / "port_arm32";
            fs::create_directories(base32, ec);
            PcConfig c32;
            c32.readonly_files_dir = data360.string();
            std::string prof_id, emsg;
            CHECK(ExtractApkToVersionProfile(apk360, base32, c32, prof_id, emsg));
            CHECK(fs::is_regular_file(base32 / "versions" / prof_id / "work_bins" / "lib" / "armeabi-v7a" / "libRealRacing3.so", ec));
            GuestArch detected = GuestArch::Arm64;
            CHECK(ElfLoader::DetectElfArch(base32 / "versions" / prof_id / "work_bins" / "lib" / "armeabi-v7a" / "libRealRacing3.so", detected));
            CHECK(detected == GuestArch::Arm32);

            GameDataStatus st32 = CheckGameDataStatus(c32);
            CHECK(st32.CanLaunch() && st32.is_arm32);
            CHECK(st32.summary.find("32-bit") != std::string::npos);
        }
    }

    fs::remove_all(tmp, ec);
    std::printf("  [PASS] test_config_quality_verbose_and_dist_tools (Quality Low..Ultra VFS, Verbose INI, Save Import/Export+Backup, APK libs+res, 4-GPU DepotProfile, Updater)\n");
}

void TestMouseScrollSteerStickCurveAndRumble() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path() / "rr3_test_controls_feel";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // 1. INI round-trip + clamping for all new mouse & gamepad tuning fields
    {
        PcConfig c;
        c.mouse_wheel_scroll = false;
        c.mouse_steering = true;
        c.mouse_steer_sensitivity = 1.75f;
        c.gamepad_deadzone = 0.22f;
        c.gamepad_sensitivity = 1.60f;
        c.gamepad_rumble = false;
        c.gamepad_rumble_strength = 0.45f;
        const fs::path ini = tmp / "ctrl.ini";
        CHECK(SaveConfig(ini, c));
        PcConfig r = LoadConfig(ini);
        CHECK(!r.mouse_wheel_scroll);
        CHECK(r.mouse_steering);
        CHECK(std::fabs(r.mouse_steer_sensitivity - 1.75f) < 1e-3f);
        CHECK(std::fabs(r.gamepad_deadzone - 0.22f) < 1e-3f);
        CHECK(std::fabs(r.gamepad_sensitivity - 1.60f) < 1e-3f);
        CHECK(!r.gamepad_rumble);
        CHECK(std::fabs(r.gamepad_rumble_strength - 0.45f) < 1e-3f);
    }

    // 2. Gamepad stick deadzone & sensitivity response curve invariants
    {
        CHECK(PcInput::ApplyStickCurve(0.11f, 0.12f, 1.0f) == 0.0f);
        CHECK(PcInput::ApplyStickCurve(-0.11f, 0.12f, 1.0f) == 0.0f);
        CHECK(std::fabs(PcInput::ApplyStickCurve(1.0f, 0.12f, 1.0f) - 1.0f) < 1e-5f);
        CHECK(std::fabs(PcInput::ApplyStickCurve(-1.0f, 0.12f, 1.0f) + 1.0f) < 1e-5f);

        const float mid_lin  = PcInput::ApplyStickCurve(0.56f, 0.12f, 1.0f);
        const float mid_soft = PcInput::ApplyStickCurve(0.56f, 0.12f, 0.6f);
        const float mid_fast = PcInput::ApplyStickCurve(0.56f, 0.12f, 1.8f);
        CHECK(std::fabs(mid_lin - 0.5f) < 1e-4f);
        CHECK(mid_soft > 0.0f && mid_soft < mid_lin);
        CHECK(mid_fast > mid_lin && mid_fast < 1.0f);
        CHECK(std::fabs(PcInput::ApplyStickCurve(-0.56f, 0.12f, 1.8f) + mid_fast) < 1e-5f);
    }

    // 3. Analog mouse steering (opt-in, sensitivity scaling, keyboard priority, clean reset)
    {
        PcConfig c;
        c.mouse_steering = false;
        PcInput in;
        in.Init(c);
        in.SetMouseSteeringActive(true);
        CHECK(!in.IsMouseSteeringActive());

        c.mouse_steering = true;
        c.mouse_steer_sensitivity = 1.5f;
        in.Init(c);
        in.ToggleMouseSteering();
        CHECK(in.IsMouseSteeringActive());
        CHECK(in.HasAnyKeyboardDriveInput());
        in.OnRelativeMouseMove(100);
        CHECK(in.MouseSteer() > 0.4f && in.MouseSteer() < 0.7f);
        CHECK(std::fabs(in.EffectiveSteer() - in.MouseSteer()) < 1e-5f);
        in.OnRelativeMouseMove(1000);
        CHECK(std::fabs(in.MouseSteer() - 1.0f) < 1e-5f);

        // Holding keyboard steer takes priority and decays mouse_steer back toward center
        in.SetKeyState(SDLK_a, true);
        in.UpdateFrame(0.05f);
        CHECK(in.EffectiveSteer() < 0.0f);
        in.SetKeyState(SDLK_a, false);

        in.ResetAllInputs();
        CHECK(!in.IsMouseSteeringActive());
        CHECK(in.MouseSteer() == 0.0f);
    }

    // 4. Mouse-wheel smooth touch-scroll synthesizer
    {
        PcConfig c;
        c.mouse_wheel_scroll = true;
        PcInput in;
        in.Init(c);
        std::vector<TouchSynthEvent> evs;
        in.OnMouseWheel(0.0f, -1.0f, false, 640.0f, 360.0f, 1280, 720);
        CHECK(in.IsWheelScrollActive());

        int begins = 0, moves = 0, ends = 0;
        float first_x = 0.0f, last_x = 0.0f;
        for (int step = 0; step < 12; ++step) {
            if (in.StepWheelScroll(0.016f, evs)) {
                for (const auto& ev : evs) {
                    CHECK(ev.pointer_id == 1);
                    if (ev.kind == TouchSynthKind::Begin) { ++begins; first_x = ev.x; }
                    else if (ev.kind == TouchSynthKind::Move) { ++moves; last_x = ev.x; }
                    else if (ev.kind == TouchSynthKind::End) { ++ends; last_x = ev.x; }
                }
            }
        }
        CHECK(begins == 1 && moves >= 3 && ends == 1);
        CHECK(!in.IsWheelScrollActive());
        CHECK(last_x < first_x - 140.0f); // strong wheel swipe -> advance carousel right with inertia

        // Shift + wheel produces pure horizontal swipe (dy == 0)
        in.OnMouseWheel(0.0f, 1.0f, true, 640.0f, 360.0f, 1280, 720);
        CHECK(in.StepWheelScroll(0.02f, evs));
        for (const auto& ev : evs) {
            CHECK(std::fabs(ev.y - 360.0f) < 1e-3f);
        }
        // Canceling mid-swipe cleanly emits End so touch pointer never sticks
        in.CancelWheelScroll(evs);
        CHECK(evs.size() == 1 && evs[0].kind == TouchSynthKind::End);
        CHECK(!in.IsWheelScrollActive());
    }

    // 5. FMOD rumble asset classifier & dual-motor mixer
    {
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/tyre_surface/tyres_ripplestrip.wav") == RumbleSoundKind::Curb);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/tyre_surface/tyres_gravel_roll.wav") == RumbleSoundKind::OffTrackRough);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/tyre_surface/tyres_grass_roll.wav") == RumbleSoundKind::OffTrackGrass);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/car_damage/impact_wall_high_1.wav") == RumbleSoundKind::ImpactHigh);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/car_damage/scrape_wall.wav") == RumbleSoundKind::Scrape);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/gearshifts/gear_shift_up1.wav") == RumbleSoundKind::GearShift);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/menu_sfx/menu_click.wav") == RumbleSoundKind::None);
        CHECK(PcInput::ClassifyAudioAsset("audio/music/Menu_Music.mp3") == RumbleSoundKind::None);
        CHECK(PcInput::ClassifyAudioAsset("audio/sfx/tyre_surface/tyres_asphalt_roll.wav") == RumbleSoundKind::None);

        PcConfig c;
        c.gamepad_rumble = true;
        c.gamepad_rumble_strength = 0.80f;
        PcInput in;
        in.Init(c);

        // Continuous curb channel scales with volume and stops on pause/stop
        in.OnFmodChannelGroupCreated(0x9001, "Tyres");
        in.OnFmodSoundCreated(0x1001, "audio/sfx/tyre_surface/tyres_ripplestrip.wav");
        in.OnFmodPlaySound(0x1001, 0x2001, true);
        in.OnFmodChannelSetGroup(0x2001, 0x9001);
        in.OnFmodChannelSetVolume(0x2001, 0.75f);
        in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() == 0.0f && in.CurrentRumbleHigh() == 0.0f); // still paused

        in.OnFmodChannelSetPaused(0x2001, false);
        in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() > 0.2f && in.CurrentRumbleHigh() > 0.4f);

        in.OnFmodChannelGroupPaused(0x9001, true);
        in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() == 0.0f && in.CurrentRumbleHigh() == 0.0f);
        in.OnFmodChannelStopped(0x2001);

        // One-shot wall impact triggers on unpause and decays cleanly back to zero
        in.OnFmodSoundCreated(0x1002, "audio/sfx/car_damage/impact_wall_high_2.wav");
        in.OnFmodPlaySound(0x1002, 0x2002, true);
        in.OnFmodChannelSetVolume(0x2002, 1.0f);
        in.OnFmodChannelSetPaused(0x2002, false);
        in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() > 0.7f && in.CurrentRumbleHigh() > 0.6f);
        for (int i = 0; i < 30; ++i) in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() == 0.0f && in.CurrentRumbleHigh() == 0.0f);

        // Respects gamepad_rumble = false
        c.gamepad_rumble = false;
        in.Init(c);
        in.TriggerRumblePulse(1.0f, 1.0f, 0.2f);
        in.UpdateFrame(0.016f);
        CHECK(in.CurrentRumbleLow() == 0.0f && in.CurrentRumbleHigh() == 0.0f);
    }

    fs::remove_all(tmp, ec);
    std::printf("  [PASS] test_mouse_scroll_steer_stick_curve_and_rumble (INI, StickCurve, MouseSteer, WheelScroll, FMOD Rumble)\n");
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SDL_SetMainReady();
    CHECK(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) == 0);

    TestKeyboardSmoothSteeringRamp();
    TestVirtualGamepadProfilesAndDetection();
    TestDynamicResizeAndSupersamplingFbo();
    TestWindowAutoFitAndModes();
    TestConfigQualityVerboseAndDistTools();
    TestMouseScrollSteerStickCurveAndRumble();

    SDL_Quit();
    std::printf("test_input_resize ALL PASSED\n");
    return 0;
}
