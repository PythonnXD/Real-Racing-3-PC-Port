#pragma once

#include "config.h"
#include "cpu_dynarmic.h"
#include "elf_loader.h"
#include "jni_env.h"

#include <SDL.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// Verified ControllerManager.java ordinals (Phase 1 decompilation).
enum class Rr3Axis : int {
    LThumbX = 0,
    LThumbY = 1,
    RThumbX = 2,
    RThumbY = 3,
    LTrigger = 4,
    RTrigger = 5,
    MotionX = 6,
    MotionY = 7,
    Count = 8,
};

enum class Rr3Button : int {
    A = 0,
    B = 1,
    X = 2,
    Y = 3,
    L1 = 4,
    R1 = 5,
    L2 = 6,
    R2 = 7,
    DpadLeft = 8,
    DpadRight = 9,
    DpadUp = 10,
    DpadDown = 11,
    Select = 12,
    Start = 13,
    DpadCenter = 14,
    MediaPlayPause = 15,
    LThumbLeft = 16,
    LThumbRight = 17,
    LThumbUp = 18,
    LThumbDown = 19,
    LThumbPress = 20,
    RThumbLeft = 21,
    RThumbRight = 22,
    RThumbUp = 23,
    RThumbDown = 24,
    RThumbPress = 25,
    Count = 26,
};

struct KeyBindings {
    SDL_Keycode throttle = SDLK_w;
    SDL_Keycode throttle_alt = SDLK_UP;
    SDL_Keycode brake = SDLK_s;
    SDL_Keycode brake_alt = SDLK_SPACE;
    SDL_Keycode steer_left = SDLK_a;
    SDL_Keycode steer_left_alt = SDLK_LEFT;
    SDL_Keycode steer_right = SDLK_d;
    SDL_Keycode steer_right_alt = SDLK_RIGHT;
    SDL_Keycode camera = SDLK_c;
    SDL_Keycode camera_alt = SDLK_UNKNOWN;
    SDL_Keycode rear_view = SDLK_v;
    SDL_Keycode rear_view_alt = SDLK_UNKNOWN;
    SDL_Keycode confirm = SDLK_RETURN;
    SDL_Keycode back = SDLK_ESCAPE;
    SDL_Keycode pause = SDLK_ESCAPE;
    SDL_Keycode pause_alt = SDLK_p;
    SDL_Keycode select_btn = SDLK_TAB;
};

enum class PadInput : int {
    None = -1,
    A = 0,
    B,
    X,
    Y,
    LB,
    RB,
    LT,
    RT,
    L3,
    R3,
    Start,
    Back,
};

struct PadBindings {
    PadInput throttle = PadInput::RT;
    PadInput throttle_alt = PadInput::A;
    PadInput brake = PadInput::LT;
    PadInput brake_alt = PadInput::X;
    PadInput camera = PadInput::Y;
    PadInput camera_alt = PadInput::LB;
    PadInput rear_view = PadInput::B;
    PadInput rear_view_alt = PadInput::RB;
    PadInput pause = PadInput::Start;
};

enum class TouchSynthKind : uint8_t {
    Begin = 0,
    Move = 1,
    End = 2,
};

struct TouchSynthEvent {
    TouchSynthKind kind = TouchSynthKind::Move;
    int32_t pointer_id = 1;
    float x = 0.0f;
    float y = 0.0f;
};

enum class RumbleSoundKind : uint8_t {
    None = 0,
    ImpactHigh,
    ImpactMed,
    ImpactLow,
    Curb,
    OffTrackRough,
    OffTrackGrass,
    Scrape,
    Skid,
    GearShift,
};

class PcInput {
public:
    static constexpr int32_t kKeyboardDeviceId = 1000;
    static constexpr int32_t kFullControllerFlags = 0x3FF;

    PcInput();
    ~PcInput();

    void Init(const PcConfig& cfg);
    void Shutdown();

    void SetBindings(const KeyBindings& bindings) { keys_ = bindings; }
    const KeyBindings& Bindings() const { return keys_; }
    void SetPadBindings(const PadBindings& bindings) { pad_keys_ = bindings; }
    const PadBindings& GetPadBindings() const { return pad_keys_; }
    bool IsKeyBound(SDL_Keycode key) const;

    // Process SDL keyboard/controller events (call from SDL_PollEvent loop).
    void ProcessEvent(const SDL_Event& e);

    // Direct key injection (used by automated tests or synthetic input).
    void SetKeyState(SDL_Keycode key, bool down);
    // Clears all held keyboard/gamepad buttons, axes, mouse steer, and active rumble.
    void ResetAllInputs();
    // Retained for API compatibility; mouse activity does not disconnect the virtual keyboard controller.
    void OnMouseClick();

    // Analog mouse steering controls (opt-in via cfg.mouse_steering).
    bool IsMouseSteeringEnabled() const { return cfg_.mouse_steering; }
    bool IsMouseSteeringActive() const { return mouse_steer_active_; }
    void SetMouseSteeringActive(bool active);
    void ToggleMouseSteering();
    void OnRelativeMouseMove(int dx);
    float MouseSteer() const { return mouse_steer_; }

    // Mouse-wheel smooth touch-scroll synthesizer for menus and garage carousels.
    void OnMouseWheel(float wheel_x, float wheel_y, bool shift_held,
                      float cursor_rx, float cursor_ry, int render_w, int render_h);
    bool StepWheelScroll(float dt_sec, std::vector<TouchSynthEvent>& out_events);
    void CancelWheelScroll(std::vector<TouchSynthEvent>& out_events);
    bool IsWheelScrollActive() const { return wheel_scroll_.active; }

    // FMOD-driven controller rumble (curbs, off-track surfaces, collisions, scrapes, skids, gear shifts).
    void InstallFmodRumbleHooks(CpuRuntime& cpu, ElfLoader& loader, const LoadedModule* mod_fmod);
    void OnFmodChannelGroupCreated(uint64_t group_ptr, const std::string& name);
    void OnFmodSoundCreated(uint64_t sound_ptr, const std::string& path);
    void OnFmodSoundReleased(uint64_t sound_ptr);
    void OnFmodPlaySound(uint64_t sound_ptr, uint64_t channel_ptr, bool paused);
    void OnFmodChannelSetGroup(uint64_t channel_ptr, uint64_t group_ptr);
    void OnFmodChannelSetVolume(uint64_t channel_ptr, float volume);
    void OnFmodChannelSetPaused(uint64_t channel_ptr, bool paused);
    void OnFmodChannelStopped(uint64_t channel_ptr);
    void OnFmodChannelGroupPaused(uint64_t group_ptr, bool paused);
    void OnFmodChannelGroupStopped(uint64_t group_ptr);
    void TriggerRumblePulse(float low, float high, float duration_sec);
    float CurrentRumbleLow() const { return last_rumble_low_; }
    float CurrentRumbleHigh() const { return last_rumble_high_; }

    // Advances smooth keyboard steering ramp, mouse steering, and gamepad rumble by dt_sec.
    void UpdateFrame(float dt_sec);

    // Dispatches controller connect/disconnect, axis, button, and Back key events to guest libRealRacing3.so.
    void DispatchToGuest(CpuRuntime& cpu, ElfLoader& loader, FakeJvm& jvm, uint64_t main_activity_handle);

    // Telemetry / unit test helpers.
    float KeyboardSteer() const { return kb_steer_; }
    float EffectiveSteer() const;
    float KeyboardThrottle() const { return kb_throttle_; }
    float KeyboardBrake() const { return kb_brake_; }
    bool IsPrecisionHeld() const { return key_precision_left_ || key_precision_right_; }
    void CurrentTelemetry(float& out_steer, float& out_throttle, float& out_brake) const;
    size_t ConnectedGamepadCount() const { return pads_.size() + wheels_.size(); }
    size_t ConnectedWheelCount() const { return wheels_.size(); }
    bool HasAnyControllerAnnounced() const { return !pads_.empty() || !wheels_.empty() || kb_announced_; }
    bool HasAnyKeyboardDriveInput() const;
    std::vector<std::string> ConnectedGamepadNames() const;
    std::vector<std::string> ConnectedWheelNames() const;

    static std::string DetectControllerFamily(const std::string& name, SDL_GameControllerType type);
    static bool IsWheelDeviceName(const std::string& name);
    static float NormalizeWheelPedal(float raw, bool invert, float deadzone);
    static void MapWheelCombinedPedal(float raw, bool invert, float deadzone,
                                      float& out_throttle, float& out_brake);
    static PadInput ParsePadInputName(const std::string& name);
    static float ApplyStickCurve(float v, float deadzone, float sensitivity);
    static RumbleSoundKind ClassifyAudioAsset(const std::string& path);

private:
    struct PadState {
        SDL_GameController* gc = nullptr;
        SDL_JoystickID instance_id = -1;
        int32_t device_id = 0;
        std::string name;
        std::string guid;
        std::string family;
        bool announced = false;
        bool has_rumble = false;
        bool has_trigger_rumble = false;
        uint16_t sent_low = 0;
        uint16_t sent_high = 0;
        double last_rumble_send = -10.0;
        std::array<float, static_cast<size_t>(Rr3Axis::Count)> axes{};
        std::array<float, static_cast<size_t>(Rr3Axis::Count)> prev_axes{};
        std::array<bool, static_cast<size_t>(Rr3Button::Count)> buttons{};
        std::array<bool, static_cast<size_t>(Rr3Button::Count)> prev_buttons{};
        std::array<bool, SDL_CONTROLLER_BUTTON_MAX> raw_buttons{};
        float raw_lt = 0.0f;
        float raw_rt = 0.0f;
    };

    struct WheelState {
        SDL_Joystick* joy = nullptr;
        SDL_JoystickID instance_id = -1;
        int32_t device_id = 0;
        std::string name;
        std::string guid;
        bool announced = false;
        std::vector<float> raw_axes;
        std::vector<bool> axis_seen;
        std::array<float, static_cast<size_t>(Rr3Axis::Count)> axes{};
        std::array<float, static_cast<size_t>(Rr3Axis::Count)> prev_axes{};
        std::array<bool, static_cast<size_t>(Rr3Button::Count)> buttons{};
        std::array<bool, static_cast<size_t>(Rr3Button::Count)> prev_buttons{};
    };

    struct WheelScrollState {
        bool active = false;
        bool need_begin = false;
        float start_x = 0.0f;
        float start_y = 0.0f;
        float cur_x = 0.0f;
        float cur_y = 0.0f;
        float target_x = 0.0f;
        float target_y = 0.0f;
        float elapsed = 0.0f;
        float duration = 0.085f;
        int render_w = 1280;
        int render_h = 720;
    };

    struct FmodChanState {
        RumbleSoundKind kind = RumbleSoundKind::None;
        uint64_t group_ptr = 0;
        float volume = 1.0f;
        bool paused = false;
        double last_touched = 0.0;
    };

    struct RumbleImpulse {
        float low = 0.0f;
        float high = 0.0f;
        float remaining = 0.0f;
        float total = 0.0f;
    };

    bool ShouldOpenAsWheel(int joystick_index) const;
    void OpenGamepad(int joystick_index);
    void CloseGamepad(SDL_JoystickID instance_id);
    void OpenWheel(int joystick_index);
    void CloseWheel(SDL_JoystickID instance_id);
    void ApplyPadBindings(PadState& p) const;
    void ApplyWheelAxes(WheelState& w) const;
    void UpdateGamepadRumble(float dt);
    void StopAllPadRumble();
    void FireOneShotLocked(RumbleSoundKind kind, float volume);
    static float ApplyDeadzone(float v, float dz = 0.12f);

    PcConfig cfg_{};
    KeyBindings keys_{};
    PadBindings pad_keys_{};
    bool initialized_ = false;
    bool kb_announced_ = false;
    int32_t next_pad_dev_id_ = 2000;

    // Track primary and secondary keys separately so releasing one does not drop the other.
    bool key_left_pri_ = false;
    bool key_left_alt_ = false;
    bool key_right_pri_ = false;
    bool key_right_alt_ = false;
    bool key_throttle_pri_ = false;
    bool key_throttle_alt_ = false;
    bool key_brake_pri_ = false;
    bool key_brake_alt_ = false;
    bool key_camera_pri_ = false;
    bool key_camera_alt_ = false;
    bool key_rear_view_pri_ = false;
    bool key_rear_view_alt_ = false;
    bool key_pause_pri_ = false;
    bool key_pause_alt_ = false;
    bool key_precision_left_ = false;
    bool key_precision_right_ = false;
    float kb_steer_ = 0.0f;
    float kb_throttle_ = 0.0f;
    float kb_brake_ = 0.0f;
    bool mouse_steer_active_ = false;
    float mouse_steer_ = 0.0f;
    std::array<float, static_cast<size_t>(Rr3Axis::Count)> kb_prev_axes{};
    std::array<bool, static_cast<size_t>(Rr3Button::Count)> kb_buttons{};
    std::array<bool, static_cast<size_t>(Rr3Button::Count)> kb_prev_buttons{};

    WheelScrollState wheel_scroll_{};

    // FMOD rumble telemetry (guarded by fmod_mtx_ for guest audio/main threads).
    mutable std::mutex fmod_mtx_;
    double sim_clock_sec_ = 0.0;
    std::unordered_map<uint64_t, std::string> fmod_group_names_;
    std::unordered_map<uint64_t, bool> fmod_group_paused_;
    std::unordered_map<uint64_t, RumbleSoundKind> fmod_sound_kinds_;
    std::unordered_map<uint64_t, FmodChanState> fmod_channels_;
    std::vector<RumbleImpulse> rumble_impulses_;
    float last_rumble_low_ = 0.0f;
    float last_rumble_high_ = 0.0f;

    // Queued Android keycodes (e.g. Back = 4) and disconnected pad IDs
    std::vector<std::pair<int32_t, bool>> pending_android_keys_;
    std::vector<int32_t> pending_disconnects_;

    std::unordered_map<SDL_JoystickID, PadState> pads_;
    std::unordered_map<SDL_JoystickID, WheelState> wheels_;
};
