#include "config.h"
#include "cpu_dynarmic.h"
#include "dist_tools.h"
#include "elf_loader.h"
#include "gles_bridge.h"
#include "input_pc.h"
#include "jni_env.h"
#include "rr3_patches.h"
#include "updater.h"
#include "vfs.h"

#include <SDL.h>
#include <SDL_syswm.h>
#include <zlib.h>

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

    // Smooth pedals ramp + Shift precision modifier + telemetry snapshot
    {
        PcConfig sm_cfg = cfg;
        sm_cfg.smooth_pedals = true;
        PcInput sm;
        sm.Init(sm_cfg);
        sm.SetKeyState(SDLK_w, true);
        sm.UpdateFrame(0.10f); // 4.0/s -> 0.40
        CHECK(sm.KeyboardThrottle() > 0.35f && sm.KeyboardThrottle() < 0.45f);
        sm.UpdateFrame(0.10f);
        sm.UpdateFrame(0.10f);
        CHECK(sm.KeyboardThrottle() > 0.99f);

        // Hold Left Shift: steering clamps to 0.50 and throttle/brake target softens to 0.55.
        sm.SetKeyState(SDLK_LSHIFT, true);
        CHECK(sm.IsPrecisionHeld());
        sm.SetKeyState(SDLK_d, true);
        for (int i = 0; i < 6; ++i) sm.UpdateFrame(0.05f);
        CHECK(std::fabs(sm.KeyboardSteer() - 0.50f) < 0.02f);
        CHECK(std::fabs(sm.KeyboardThrottle() - 0.55f) < 0.02f);

        float ts = 0.0f, tt = 0.0f, tb = 0.0f;
        sm.CurrentTelemetry(ts, tt, tb);
        CHECK(std::fabs(ts - 0.50f) < 0.02f && std::fabs(tt - 0.55f) < 0.02f && tb == 0.0f);
    }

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

    // Verify custom gamepad button & trigger remapping (including swapping LT/RT triggers and assigning triggers to actions)
    CHECK(PcInput::ParsePadInputName("B") == PadInput::B);
    CHECK(PcInput::ParsePadInputName("L1") == PadInput::LB);
    CHECK(PcInput::ParsePadInputName("R1") == PadInput::RB);
    CHECK(PcInput::ParsePadInputName("LT") == PadInput::LT);
    CHECK(PcInput::ParsePadInputName("R2") == PadInput::RT);
    CHECK(PcInput::ParsePadInputName("None") == PadInput::None);
    {
        in.ResetAllInputs();
        in.DispatchToGuest(cpu, loader, jvm, 0);
        pad_btns.clear();

        PadBindings custom{};
        custom.throttle = PadInput::LT;       // left-handed trigger swap: LT -> analog gas
        custom.throttle_alt = PadInput::None;
        custom.brake = PadInput::B;           // B -> digital brake
        custom.brake_alt = PadInput::None;
        custom.camera = PadInput::RT;         // RT trigger -> Camera (Y)
        custom.camera_alt = PadInput::None;
        custom.rear_view = PadInput::LB;      // LB -> Look back (B)
        custom.rear_view_alt = PadInput::None;
        custom.pause = PadInput::Start;
        in.SetPadBindings(custom);

        SDL_Event te{};
        te.type = SDL_CONTROLLERAXISMOTION;
        te.caxis.which = SDL_JoystickGetDeviceInstanceID(dev_idx);
        te.caxis.axis = SDL_CONTROLLER_AXIS_TRIGGERLEFT;
        te.caxis.value = 26214; // ~0.80 -> remapped to analog throttle (RTrigger)
        in.ProcessEvent(te);
        te.caxis.axis = SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
        te.caxis.value = 32767; // 1.00 -> remapped to Camera (Y)
        in.ProcessEvent(te);
        send_pad_btn(SDL_CONTROLLER_BUTTON_B);             // remapped -> Brake (Rr3Button::X)
        send_pad_btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);  // remapped -> Look back (Rr3Button::B)
        in.DispatchToGuest(cpu, loader, jvm, 0);

        bool got_brake_x = false, got_cam_y = false, got_rear_b = false, got_old_l1 = false;
        for (auto [dev, ord] : pad_btns) {
            if (dev >= 2000) {
                if (ord == static_cast<int32_t>(Rr3Button::X)) got_brake_x = true;
                if (ord == static_cast<int32_t>(Rr3Button::Y)) got_cam_y = true;
                if (ord == static_cast<int32_t>(Rr3Button::B)) got_rear_b = true;
                if (ord == static_cast<int32_t>(Rr3Button::L1)) got_old_l1 = true;
            }
        }
        CHECK(got_brake_x && got_cam_y && got_rear_b && !got_old_l1);
        float ts = 0.0f, tt = 0.0f, tb = 0.0f;
        in.CurrentTelemetry(ts, tt, tb);
        CHECK(tt > 0.70f && tt < 0.90f && tb == 1.0f);
    }

    // Detach virtual controller and process removal event
    const size_t before_detach = in.ConnectedGamepadCount();
    SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(dev_idx);
    CHECK(SDL_JoystickDetachVirtual(dev_idx) == 0);
    ev.type = SDL_CONTROLLERDEVICEREMOVED;
    ev.cdevice.which = jid;
    in.ProcessEvent(ev);
    CHECK(in.ConnectedGamepadCount() + 1 == before_detach);

    // Racing wheel & pedal unit checks (DirectInput inverted split pedals, combined pedals, virtual wheel hotplug)
    CHECK(PcInput::IsWheelDeviceName("Logitech G29 Driving Force Racing Wheel"));
    CHECK(PcInput::IsWheelDeviceName("MOZA R5 Base"));
    CHECK(!PcInput::IsWheelDeviceName("Xbox Wireless Controller"));
    CHECK(PcInput::NormalizeWheelPedal(1.0f, true, 0.03f) == 0.0f);   // inverted resting (+32767)
    CHECK(PcInput::NormalizeWheelPedal(-1.0f, true, 0.03f) == 1.0f);  // inverted full press (-32768)
    CHECK(PcInput::NormalizeWheelPedal(-1.0f, false, 0.03f) == 0.0f); // non-inverted resting
    CHECK(PcInput::NormalizeWheelPedal(1.0f, false, 0.03f) == 1.0f);  // non-inverted full press
    {
        float cg = 0.0f, cb = 0.0f;
        PcInput::MapWheelCombinedPedal(-0.6f, true, 0.04f, cg, cb);
        CHECK(cg > 0.55f && cb == 0.0f);
        PcInput::MapWheelCombinedPedal(0.8f, true, 0.04f, cg, cb);
        CHECK(cg == 0.0f && cb > 0.75f);
    }
    {
        SDL_VirtualJoystickDesc wdesc{};
        wdesc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
        wdesc.type = SDL_JOYSTICK_TYPE_WHEEL;
        wdesc.naxes = 4;
        wdesc.nbuttons = 8;
        wdesc.nhats = 1;
        wdesc.name = "Logitech G29 Racing Wheel";
        int w_idx = SDL_JoystickAttachVirtualEx(&wdesc);
        CHECK(w_idx >= 0);
        SDL_PumpEvents();

        PcConfig wcfg;
        wcfg.wheel_enabled = true;
        wcfg.wheel_steer_axis = 0;
        wcfg.wheel_throttle_axis = 1;
        wcfg.wheel_brake_axis = 2;
        wcfg.wheel_invert_pedals = true;
        wcfg.wheel_deadzone = 0.02f;
        wcfg.wheel_linearity = 1.0f;
        PcInput winp;
        winp.Init(wcfg);
        CHECK(winp.ConnectedWheelCount() == 1);

        SDL_JoystickID wjid = SDL_JoystickGetDeviceInstanceID(w_idx);
        SDL_Event je{};
        je.type = SDL_JOYAXISMOTION;
        je.jaxis.which = wjid;
        je.jaxis.axis = 0; je.jaxis.value = 16384; // +0.50 steer right (pedals untouched!)
        winp.ProcessEvent(je);
        {
            // Untouched DirectInput pedal axes must stay at 0 instead of phantom 50% gas + brake.
            float s0 = 0.0f, t0 = 0.0f, b0 = 0.0f;
            winp.CurrentTelemetry(s0, t0, b0);
            CHECK(s0 > 0.45f && s0 < 0.55f);
            CHECK(t0 == 0.0f && b0 == 0.0f);
        }
        je.jaxis.axis = 1; je.jaxis.value = -32767; // full inverted gas -> 1.0
        winp.ProcessEvent(je);
        je.jaxis.axis = 2; je.jaxis.value = 0; // half inverted brake -> 0.5
        winp.ProcessEvent(je);
        je.type = SDL_JOYHATMOTION;
        je.jhat.which = wjid;
        je.jhat.hat = 0;
        je.jhat.value = SDL_HAT_RIGHT;
        winp.ProcessEvent(je);

        float ws = 0.0f, wt = 0.0f, wb = 0.0f;
        winp.CurrentTelemetry(ws, wt, wb);
        CHECK(ws > 0.45f && ws < 0.55f);
        CHECK(wt > 0.98f);
        CHECK(wb > 0.45f && wb < 0.55f);

        pad_btns.clear();
        winp.DispatchToGuest(cpu, loader, jvm, 0);
        bool saw_hat_right = false;
        for (auto [dev, ord] : pad_btns) {
            if (ord == static_cast<int32_t>(Rr3Button::DpadRight)) saw_hat_right = true;
        }
        CHECK(saw_hat_right);

        CHECK(SDL_JoystickDetachVirtual(w_idx) == 0);
        je.type = SDL_JOYDEVICEREMOVED;
        je.jdevice.which = wjid;
        winp.ProcessEvent(je);
        CHECK(winp.ConnectedWheelCount() == 0);
    }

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
    CHECK(!out_cfg.show_fps_overlay);
    CHECK(out_cfg.camera_fov == 90);
    CHECK(!out_cfg.fxaa);
    CHECK(out_cfg.aa_mode == AntiAliasingMode::Off);
    CHECK(out_cfg.msaa_samples == 0);
    CHECK(out_cfg.scaling_filter == ScalingFilter::Bilinear);
    CHECK(std::fabs(out_cfg.sharpen) < 0.001f);
    CHECK(std::fabs(out_cfg.gamma - 1.0f) < 0.001f);
    CHECK(std::fabs(out_cfg.contrast - 1.0f) < 0.001f);
    CHECK(std::fabs(out_cfg.vibrance) < 0.001f);
    CHECK(out_cfg.tonemap == TonemapMode::Off);
    CHECK(!out_cfg.smooth_pedals);
    CHECK(!out_cfg.show_input_telemetry);
    out_cfg.show_fps_overlay = true;
    out_cfg.camera_fov = 115;
    out_cfg.msaa_samples = 4;
    out_cfg.aa_mode = AntiAliasingMode::Smaa;
    out_cfg.fxaa = false;
    out_cfg.scaling_filter = ScalingFilter::Fsr;
    out_cfg.sharpen = 0.65f;
    out_cfg.gamma = 1.25f;
    out_cfg.contrast = 1.15f;
    out_cfg.vibrance = 0.35f;
    out_cfg.tonemap = TonemapMode::Aces;
    out_cfg.smooth_pedals = true;
    out_cfg.show_input_telemetry = true;
    out_cfg.pad_throttle = "LT";
    out_cfg.pad_throttle_2 = "";
    out_cfg.pad_brake = "RT";
    out_cfg.pad_brake_2 = "B";
    out_cfg.pad_camera_2 = "";
    out_cfg.pad_rear_view = "LB";
    out_cfg.wheel_enabled = true;
    out_cfg.wheel_steer_axis = 0;
    out_cfg.wheel_throttle_axis = 2;
    out_cfg.wheel_brake_axis = 3;
    out_cfg.wheel_invert_pedals = false;
    out_cfg.wheel_combined_pedals = true;
    out_cfg.wheel_deadzone = 0.05f;
    out_cfg.wheel_linearity = 1.25f;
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
    CHECK(in_cfg.show_fps_overlay);
    CHECK(in_cfg.camera_fov == 115);
    CHECK(in_cfg.msaa_samples == 4);
    CHECK(in_cfg.aa_mode == AntiAliasingMode::Smaa);
    CHECK(!in_cfg.fxaa);
    CHECK(in_cfg.scaling_filter == ScalingFilter::Fsr);
    CHECK(std::fabs(in_cfg.sharpen - 0.65f) < 0.01f);
    CHECK(std::fabs(in_cfg.gamma - 1.25f) < 0.01f);
    CHECK(std::fabs(in_cfg.contrast - 1.15f) < 0.01f);
    CHECK(std::fabs(in_cfg.vibrance - 0.35f) < 0.01f);
    CHECK(in_cfg.tonemap == TonemapMode::Aces);
    CHECK(in_cfg.smooth_pedals);
    CHECK(in_cfg.show_input_telemetry);
    CHECK(in_cfg.pad_throttle == "LT");
    CHECK(in_cfg.pad_throttle_2.empty());
    CHECK(in_cfg.pad_brake == "RT");
    CHECK(in_cfg.pad_brake_2 == "B");
    CHECK(in_cfg.pad_camera_2.empty());
    CHECK(in_cfg.pad_rear_view == "LB");
    CHECK(in_cfg.wheel_enabled);
    CHECK(in_cfg.wheel_steer_axis == 0);
    CHECK(in_cfg.wheel_throttle_axis == 2);
    CHECK(in_cfg.wheel_brake_axis == 3);
    CHECK(!in_cfg.wheel_invert_pedals);
    CHECK(in_cfg.wheel_combined_pedals);
    CHECK(std::fabs(in_cfg.wheel_deadzone - 0.05f) < 0.005f);
    CHECK(std::fabs(in_cfg.wheel_linearity - 1.25f) < 0.01f);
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
        CHECK(!IsTrustedGithubUrl("https://evil.com?.github.com/foo.zip"));
        CHECK(!IsTrustedGithubUrl("https://evil.com#.github.com/foo.zip"));
        CHECK(!IsTrustedGithubUrl("https://github.com@evil.com/foo.zip"));

        const std::string sample_json = R"({
            "tag_name": "v1.2.0",
            "name": "Real Racing 3 PC Port v1.2.0",
            "draft": false,
            "prerelease": false,
            "html_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/tag/v1.2.0",
            "body": "Line 1\r\n- Fix A\r\n- Fix \"B\" \uD83D\uDE80",
            "assets": [
                {"name": "checksums.txt", "size": 128, "browser_download_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/download/v1.2.0/checksums.txt"},
                {"name": "RealRacing3-PC-Port.zip", "size": 7458423, "browser_download_url": "https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases/download/v1.2.0/RealRacing3-PC-Port.zip"}
            ]
        })";
        ReleaseInfo rel = ParseLatestReleaseJson(sample_json, "1.1.0");
        CHECK(rel.ok && rel.update_available);
        CHECK(rel.latest_version == "1.2.0" && rel.asset_name == "RealRacing3-PC-Port.zip" && rel.asset_size == 7458423);
        CHECK(rel.release_notes.find("Fix \"B\"") != std::string::npos);
        // UTF-16 surrogate pair \uD83D\uDE80 must decode to valid 4-byte UTF-8 U+1F680 (F0 9F 9A 80).
        CHECK(rel.release_notes.find("\xF0\x9F\x9A\x80") != std::string::npos);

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

        // UTF-8 path roundtrip (Latin, Cyrillic, CJK), INI '#' / ';' / '-' preservation,
        // version folders with spaces, online_mode isolation, and single-file self-import safety.
        {
            const fs::path uni_dir = tmp / L"Jos\u00E9_\u0418\u0432\u0430\u043D_\u6E38\u620F #2";
            fs::create_directories(uni_dir, ec);
            const std::string uni_u8 = PathToUtf8(uni_dir);
            CHECK(!uni_u8.empty());
            CHECK(Utf8ToPath(uni_u8) == uni_dir);

            PcConfig sc;
            sc.apk_path = PathToUtf8(uni_dir / "RR3 #2.apk");
            sc.key_camera = ";";
            sc.key_camera_2 = "-";
            const fs::path sini = uni_dir / "special.ini";
            CHECK(SaveConfig(sini, sc));
            PcConfig sc2 = LoadConfig(sini);
            CHECK(sc2.apk_path == sc.apk_path);
            CHECK(sc2.key_camera == ";");
            CHECK(sc2.key_camera_2 == "-");

            // Version folder with space in name must load and delete without mismatching sanitized ID.
            const fs::path sp_base = tmp / "space_ver_base";
            const fs::path sp_dir = sp_base / "versions" / "RR3 14.0.1";
            fs::create_directories(sp_dir / "userdata", ec);
            {
                std::ofstream pf(sp_dir / "profile.ini");
                pf << "apk_path=C:\\test.apk\nreadonly_files_dir=C:\\data\n";
            }
            PcConfig sp_cfg;
            sp_cfg.online_mode = true; // must reset to false when profile.ini omits online_mode
            CHECK(LoadVersionProfileMeta(sp_base, "RR3 14.0.1", sp_cfg));
            CHECK(sp_cfg.active_version == "RR3 14.0.1");
            CHECK(!sp_cfg.online_mode);
            std::string del_st;
            CHECK(DeleteVersionProfile(sp_base, "RR3 14.0.1", {}, del_st));
            CHECK(!fs::exists(sp_dir, ec));

            // Single-file self-import from inside userdata/doc must succeed without self-copy error.
            const fs::path self_ud = tmp / "self_import_ud";
            fs::create_directories(self_ud / "doc", ec);
            const fs::path self_save = self_ud / "doc" / "character.2.dat";
            { std::ofstream sf(self_save, std::ios::binary); sf << "SAVE_DATA"; }
            std::string imp_st;
            CHECK(ImportUserData(self_save, self_ud, imp_st));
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

bool ExtractSingleZipMember(const std::filesystem::path& zip_path,
                            const std::string& target_member,
                            const std::filesystem::path& out_path) {
    std::ifstream f(zip_path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto fsize = static_cast<size_t>(f.tellg());
    if (fsize < 22) return false;
    const size_t tail = std::min<size_t>(fsize, 65557);
    std::vector<uint8_t> buf(tail);
    f.seekg(static_cast<std::streamoff>(fsize - tail));
    f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(tail));
    size_t eocd = std::string::npos;
    for (size_t i = tail - 22; ; --i) {
        if (buf[i] == 0x50 && buf[i + 1] == 0x4b && buf[i + 2] == 0x05 && buf[i + 3] == 0x06) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) return false;
    auto rd16 = [](const uint8_t* p) -> uint16_t { return static_cast<uint16_t>(p[0] | (p[1] << 8)); };
    auto rd32 = [](const uint8_t* p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    const uint32_t cd_size = rd32(buf.data() + eocd + 12);
    const uint32_t cd_off = rd32(buf.data() + eocd + 16);
    if (static_cast<uint64_t>(cd_off) + cd_size > fsize) return false;

    std::vector<uint8_t> cd(cd_size);
    f.seekg(static_cast<std::streamoff>(cd_off));
    f.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_size));

    size_t pos = 0;
    while (pos + 46 <= cd_size) {
        if (rd32(cd.data() + pos) != 0x02014b50u) break;
        const uint16_t method = rd16(cd.data() + pos + 10);
        const uint32_t comp_sz = rd32(cd.data() + pos + 20);
        const uint32_t uncomp_sz = rd32(cd.data() + pos + 24);
        const uint16_t name_len = rd16(cd.data() + pos + 28);
        const uint16_t extra_len = rd16(cd.data() + pos + 30);
        const uint16_t cmt_len = rd16(cd.data() + pos + 32);
        const uint32_t lfh_off = rd32(cd.data() + pos + 42);
        std::string name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46u + name_len + extra_len + cmt_len;
        if (name != target_member) continue;

        uint8_t lfh[30];
        f.seekg(static_cast<std::streamoff>(lfh_off));
        f.read(reinterpret_cast<char*>(lfh), 30);
        if (rd32(lfh) != 0x04034b50u) return false;
        const uint64_t data_off = static_cast<uint64_t>(lfh_off) + 30u + rd16(lfh + 26) + rd16(lfh + 28);
        std::vector<uint8_t> comp(comp_sz);
        f.seekg(static_cast<std::streamoff>(data_off));
        f.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp_sz));

        std::vector<uint8_t> raw;
        if (method == 0) {
            raw = std::move(comp);
        } else if (method == 8) {
            raw.resize(uncomp_sz);
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            zs.next_in = comp.data();
            zs.avail_in = comp_sz;
            zs.next_out = raw.data();
            zs.avail_out = uncomp_sz;
            int rc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (rc != Z_STREAM_END) return false;
        } else {
            return false;
        }
        std::ofstream out(out_path, std::ios::binary);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        return out.good();
    }
    return false;
}

void TestUniversalPatchDiscoveryCrossVersion() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "rr3_test_universal_patches";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    int verified_binaries = 0;

    auto scan_apk_so = [&](const fs::path& apk, const std::string& member,
                           const char* label, GuestArch arch, auto&& verify_fn) {
        if (!fs::is_regular_file(apk, ec)) return;
        const fs::path so_path = tmp / (std::string(label) + ".so");
        if (!ExtractSingleZipMember(apk, member, so_path)) return;
        CpuRuntime cpu(arch);
        ElfLoader loader(cpu);
        LoadedModule* mod = loader.LoadModule(so_path);
        CHECK(mod != nullptr);
        std::vector<std::string> unres;
        loader.ApplyRelocations(&unres);
        const Rr3PatchSites s = DiscoverRr3PatchSites(*mod);
        std::printf("  [INFO] %-18s: %s\n", label, s.FormatSummary(mod->load_bias).c_str());
        verify_fn(*mod, s);
        ++verified_binaries;
        fs::remove(so_path, ec);
    };

    // v7.6.0 ARM64 (unstripped, 2-level DeviceSettings pointer, FBO cache at +0x578)
    scan_apk_so(
        R"(d:\Real Racing 3\Real_Racing_3_7.6.0-ROW_[min4.1(16)][targ9(28)][ES2.0][ARMv7-8].apk)",
        "lib/arm64-v8a/libRealRacing3.so", "v7.6.0-arm64", GuestArch::Arm64,
        [](const LoadedModule& mod, const Rr3PatchSites& s) {
            const uint64_t b = mod.load_bias;
            CHECK(!s.is_arm32);
            CHECK(s.menu_usleep_lo != 0 && s.menu_usleep_hi > s.menu_usleep_lo);
            CHECK(b + 0x11e371cULL >= s.race_fov_tanf_lo && b + 0x11e371cULL <= s.race_fov_tanf_hi);
            CHECK(s.fn_game_draw_hud == b + 0xa5fe80ULL);
            CHECK(s.resize_skip_insn == b + 0x117f7ccULL);
            CHECK(s.quality_tier_insns.size() == 2);
            CHECK(s.skip_2048_insn == b + 0xfde1a4ULL);
            CHECK(s.optimized_logic_flag == 0); // v7.6.0 does not have LTS optimized_logic flag
            CHECK(s.dev_cfg_got == b + 0x1a6a6e8ULL);
            CHECK(s.dev_cfg_member_off == 0x78u);
            CHECK(s.dev_scene_scale_off == 0x74u);
            CHECK(s.dev_pix_thresh_off == 0x3cu);
            CHECK(s.dev_prop_cov_off == 0x78u);
            CHECK(s.dev_opp_lod_off == 0x98u);
            CHECK(s.g_screen_got == b + 0x1a6aa38ULL);
            CHECK(s.g_gfx_got == b + 0x1a6aa40ULL);
            CHECK(s.gfx_fbo_cache_off == 0x578u);
            CHECK(s.g_gui_layout_got == b + 0x1a6aa10ULL);
            CHECK(s.fn_gui_set_dims != 0);
            CHECK(s.fn_screen_set_vp == b + 0x1088824ULL);
            CHECK(s.fn_screen_set_clip == b + 0x10888b8ULL);
            CHECK(s.ApplyResizeSkipPatch());
            CHECK(s.ApplyQualityTierPatch(3u) == 2);
            CHECK(s.ApplySkip2048Patch());
        });

    // v7.6.0 ARM32 (ARM mode, unstripped)
    scan_apk_so(
        R"(d:\Real Racing 3\Real_Racing_3_7.6.0-ROW_[min4.1(16)][targ9(28)][ES2.0][ARMv7-8].apk)",
        "lib/armeabi-v7a/libRealRacing3.so", "v7.6.0-arm32", GuestArch::Arm32,
        [](const LoadedModule& mod, const Rr3PatchSites& s) {
            const uint64_t b = mod.load_bias;
            CHECK(s.is_arm32 && !s.is_thumb);
            CHECK(b + 0xfad738ULL >= s.menu_usleep_lo && b + 0xfad738ULL <= s.menu_usleep_hi);
            CHECK(b + 0x101c674ULL >= s.race_fov_tanf_lo && b + 0x101c674ULL <= s.race_fov_tanf_hi);
            CHECK(s.fn_game_draw_hud == b + 0x7dd188ULL);
            CHECK(s.resize_skip_insn == b + 0xfaca04ULL);
            CHECK(s.quality_tier_insns.size() == 2);
            CHECK(s.ApplyResizeSkipPatch());
            CHECK(*reinterpret_cast<const uint32_t*>(s.resize_skip_insn) == 0xE320F000u);
            CHECK(s.ApplyQualityTierPatch(3u) == 2);
            CHECK(*reinterpret_cast<const uint32_t*>(s.quality_tier_insns[0]) == 0xE3A01003u);
        });

    // Project Resurrection b62 ARM64 (modded stripped 14.0.1)
    scan_apk_so(
        R"(d:\Real Racing 3\rr3-b62.apk)",
        "lib/arm64-v8a/libRealRacing3.so", "rr3-b62-arm64", GuestArch::Arm64,
        [](const LoadedModule&, const Rr3PatchSites& s) {
            CHECK(!s.is_arm32);
            CHECK(s.menu_usleep_lo != 0 && s.race_fov_tanf_lo != 0 && s.fn_game_draw_hud != 0 && s.resize_skip_insn != 0);
            CHECK(s.quality_tier_insns.size() == 2);
            CHECK(s.skip_2048_insn != 0 && s.optimized_logic_flag != 0);
            CHECK(s.dev_cfg_got != 0 && s.dev_scene_scale_off != 0);
            CHECK(s.g_screen_got != 0 && s.g_gfx_got != 0 && s.g_gui_layout_got != 0);
            CHECK(s.fn_gui_set_dims != 0 && s.fn_screen_set_vp != 0 && s.fn_screen_set_clip != 0);
        });

    // Project Resurrection b62 ARM32 (stripped Thumb-2)
    scan_apk_so(
        R"(d:\Real Racing 3\rr3-b62.apk)",
        "lib/armeabi-v7a/libRealRacing3.so", "rr3-b62-thumb2", GuestArch::Arm32,
        [](const LoadedModule& mod, const Rr3PatchSites& s) {
            const uint64_t b = mod.load_bias;
            CHECK(s.is_arm32 && s.is_thumb);
            CHECK(b + 0xb05130ULL >= s.menu_usleep_lo && b + 0xb05130ULL <= s.menu_usleep_hi);
            CHECK(b + 0xb7361eULL >= s.race_fov_tanf_lo && b + 0xb7361eULL <= s.race_fov_tanf_hi);
            CHECK(s.resize_skip_insn == b + 0xb04722ULL && s.resize_skip_is_thumb32);
            CHECK(s.ApplyResizeSkipPatch());
            uint32_t patched = 0;
            std::memcpy(&patched, reinterpret_cast<const void*>(s.resize_skip_insn), 4);
            CHECK(patched == 0xBF00BF00u);
        });

    // Premium Experience 7.6 ARM64 (modded v7.6)
    scan_apk_so(
        R"(d:\Real Racing 3\RR3_PremiumExperience_7-6.apk)",
        "lib/arm64-v8a/libRealRacing3.so", "PE-7.6-arm64", GuestArch::Arm64,
        [](const LoadedModule&, const Rr3PatchSites& s) {
            CHECK(!s.is_arm32);
            CHECK(s.menu_usleep_lo != 0 && s.race_fov_tanf_lo != 0 && s.fn_game_draw_hud != 0 && s.resize_skip_insn != 0);
            CHECK(s.quality_tier_insns.size() == 2 && s.skip_2048_insn != 0);
            CHECK(s.dev_cfg_got != 0 && s.g_screen_got != 0 && s.g_gfx_got != 0 && s.fn_gui_set_dims != 0);
        });

    // Classic v3.6.0 ARM32 (ARM mode)
    scan_apk_so(
        R"(d:\Real Racing 3\com.ea.games.r3_row. 3.6.0 .apk)",
        "lib/armeabi-v7a/libRealRacing3.so", "v3.6.0-arm32", GuestArch::Arm32,
        [](const LoadedModule& mod, const Rr3PatchSites& s) {
            const uint64_t b = mod.load_bias;
            CHECK(s.is_arm32 && !s.is_thumb);
            CHECK(b + 0xb3a8ccULL >= s.menu_usleep_lo && b + 0xb3a8ccULL <= s.menu_usleep_hi);
            CHECK(s.fn_game_draw_hud == b + 0x508e58ULL);
        });

    // Screenshot path naming and opaque 24-bit RGB PNG encoding
    {
        const fs::path shot1 = MakeScreenshotPath(tmp);
        CHECK(shot1.parent_path().filename() == "screenshots");
        CHECK(shot1.extension() == ".png");
        CHECK(shot1.filename().string().rfind("RR3_", 0) == 0);

        const int w = 8, h = 4;
        std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4, 0);
        for (int i = 0; i < w * h; ++i) {
            rgba[i * 4 + 0] = static_cast<uint8_t>(i * 7);
            rgba[i * 4 + 1] = 128;
            rgba[i * 4 + 2] = 255;
            rgba[i * 4 + 3] = 0; // translucent alpha in framebuffer must not leak into saved PNG
        }
        CHECK(SaveRgbaPng(shot1, rgba.data(), w, h));
        CHECK(fs::is_regular_file(shot1, ec));

        std::ifstream f(shot1, std::ios::binary);
        std::vector<uint8_t> png((std::istreambuf_iterator<char>(f)), {});
        CHECK(png.size() > 40);
        CHECK(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
        CHECK(png[12] == 'I' && png[13] == 'H' && png[14] == 'D' && png[15] == 'R');
        CHECK(png[19] == w && png[23] == h);
        CHECK(png[24] == 8 && png[25] == 2); // 8-bit truecolor RGB (opaque)

        // Calling MakeScreenshotPath when a file already exists must never collide.
        const fs::path shot2 = MakeScreenshotPath(tmp);
        CHECK(shot2 != shot1);
    }

    // Launcher drag-and-drop classification (.apk, save files, data folder, unknown)
    {
        const fs::path drop_dir = tmp / "drop_data";
        fs::create_directories(drop_dir, ec);

        auto c_apk = ClassifyDroppedPaths({tmp / "RealRacing3.APK"});
        CHECK(c_apk.kind == DroppedItemKind::Apk);
        CHECK(c_apk.single_path.filename() == "RealRacing3.APK");

        auto c_saves = ClassifyDroppedPaths({tmp / "character.2.dat", tmp / "backup.ZIP", tmp / "notes.txt"});
        CHECK(c_saves.kind == DroppedItemKind::SaveFiles);
        CHECK(c_saves.save_files.size() == 2);

        auto c_dir = ClassifyDroppedPaths({drop_dir});
        CHECK(c_dir.kind == DroppedItemKind::DataFolder);
        CHECK(c_dir.single_path == drop_dir);

        auto c_none = ClassifyDroppedPaths({tmp / "readme.txt"});
        CHECK(c_none.kind == DroppedItemKind::None);
    }

    // Rolling auto-save backups (dedup, max_keep pruning, safety-backed restore)
    {
        const fs::path ud = tmp / "rolling_ud";
        const fs::path doc = ud / "doc";
        fs::create_directories(doc, ec);
        auto write_save = [&](const std::string& body) {
            std::ofstream f(doc / "character.2.dat", std::ios::binary | std::ios::trunc);
            f << body;
        };
        auto read_save = [&]() {
            std::ifstream f(doc / "character.2.dat", std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(f)), {});
        };

        std::string st;
        // Empty doc produces no backup.
        CHECK(!CreateRollingSaveBackup(ud, 3, st));
        CHECK(ListSaveBackups(ud).empty());

        // First non-empty save creates snapshot 1; repeating unchanged save dedups.
        write_save("career_v1");
        CHECK(CreateRollingSaveBackup(ud, 3, st));
        CHECK(!CreateRollingSaveBackup(ud, 3, st));
        CHECK(ListSaveBackups(ud).size() == 1);

        // Creating v2, v3, v4 with max_keep=3 keeps only the newest 3 snapshots.
        write_save("career_v2");
        CHECK(CreateRollingSaveBackup(ud, 3, st));
        write_save("career_v3");
        CHECK(CreateRollingSaveBackup(ud, 3, st));
        write_save("career_v4");
        CHECK(CreateRollingSaveBackup(ud, 3, st));
        auto list = ListSaveBackups(ud);
        CHECK(list.size() == 3);

        // Overwrite live save, restore oldest retained snapshot (career_v2), verify safety pre_restore backup.
        write_save("corrupted_save");
        CHECK(RestoreSaveBackup(list.back().path, ud, st));
        CHECK(read_save() == "career_v2");
        auto after_restore = ListSaveBackups(ud);
        CHECK(after_restore.size() == 4);
        bool saw_pre_restore = false;
        for (const auto& b : after_restore) {
            if (b.id.rfind("pre_restore_", 0) == 0) saw_pre_restore = true;
        }
        CHECK(saw_pre_restore);
    }

    // Crash report text file + Windows MDMP minidump generation
    {
        CrashReportContext cctx{};
        cctx.port_version = kPortVersion;
        cctx.guest_arch = "ARM64";
        cctx.rr3_sha256 = "57edb6314fb1f739";
        cctx.gpu_renderer = "ANGLE D3D11 Test";
        cctx.active_version = "v14.0.1";
        cctx.patch_summary = "arch=arm64 hud=0xb19cb8";
        cctx.last_svc = "bionic::tanf";
        cctx.rr3_bias = 0x10000000ULL;
        cctx.last_svc_lr = 0x10b19cb8ULL;
        cctx.fault_code = 0xC0000005u;
        cctx.fault_addr = 0x7ff612345678ULL;
        cctx.message = "synthetic test fault";

        const fs::path txt = WriteCrashReportFile(tmp, cctx);
        CHECK(!txt.empty() && fs::is_regular_file(txt, ec));
        CHECK(txt.parent_path().filename() == "crashes");
        std::ifstream rf(txt, std::ios::binary);
        const std::string body((std::istreambuf_iterator<char>(rf)), {});
        CHECK(body.find(kPortVersion) != std::string::npos);
        CHECK(body.find("ACCESS_VIOLATION") != std::string::npos);
        CHECK(body.find("rr3+0xb19cb8") != std::string::npos);
        CHECK(body.find("ANGLE D3D11 Test") != std::string::npos);
        CHECK(body.find("bionic::tanf") != std::string::npos);

        const fs::path dmp = tmp / "crashes" / "test_dump.dmp";
        CHECK(WriteCrashMinidumpFile(dmp, nullptr));
        CHECK(fs::is_regular_file(dmp, ec));
        std::ifstream df(dmp, std::ios::binary);
        char magic[4]{};
        df.read(magic, 4);
        CHECK(df.gcount() == 4 && magic[0] == 'M' && magic[1] == 'D' && magic[2] == 'M' && magic[3] == 'P');

        // Also test non-null EXCEPTION_POINTERS to verify 4-byte-packed MINIDUMP_EXCEPTION_INFORMATION on x64.
        CONTEXT seh_ctx{};
        RtlCaptureContext(&seh_ctx);
        EXCEPTION_RECORD seh_rec{};
        seh_rec.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
        seh_rec.ExceptionAddress = reinterpret_cast<PVOID>(seh_ctx.Rip);
        EXCEPTION_POINTERS seh_ep{};
        seh_ep.ExceptionRecord = &seh_rec;
        seh_ep.ContextRecord = &seh_ctx;
        const fs::path dmp_seh = tmp / "crashes" / "test_dump_seh.dmp";
        CHECK(WriteCrashMinidumpFile(dmp_seh, &seh_ep));
        CHECK(fs::is_regular_file(dmp_seh, ec));
        std::ifstream df2(dmp_seh, std::ios::binary);
        char magic2[4]{};
        df2.read(magic2, 4);
        CHECK(df2.gcount() == 4 && magic2[0] == 'M' && magic2[1] == 'D' && magic2[2] == 'M' && magic2[3] == 'P');
    }

    fs::remove_all(tmp, ec);
    std::printf("  [PASS] test_universal_patch_discovery_cross_version (verified=%d binaries)\n", verified_binaries);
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
    TestUniversalPatchDiscoveryCrossVersion();

    SDL_Quit();
    std::printf("test_input_resize ALL PASSED\n");
    return 0;
}
