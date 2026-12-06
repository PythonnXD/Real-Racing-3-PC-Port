#include "input_pc.h"
#include "bionic_libc.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr float kMouseSteerUnitsPerPixel = 0.0035f;
constexpr uint32_t kFmodModeOpenUser = 0x00000100u;
constexpr uint32_t kFmodModeOpenMemory = 0x00000800u;
constexpr uint32_t kFmodModeOpenMemoryPoint = 0x10000000u;

thread_local bool tls_in_fmod_hook = false;

std::string ToLowerAsciiStr(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool IsOneShotRumble(RumbleSoundKind k) {
    return k == RumbleSoundKind::ImpactHigh ||
           k == RumbleSoundKind::ImpactMed ||
           k == RumbleSoundKind::ImpactLow ||
           k == RumbleSoundKind::GearShift;
}

} // namespace

PcInput::PcInput() = default;

PcInput::~PcInput() {
    Shutdown();
}

void PcInput::Init(const PcConfig& cfg) {
    cfg_ = cfg;
    pad_keys_.throttle = ParsePadInputName(cfg_.pad_throttle);
    pad_keys_.throttle_alt = ParsePadInputName(cfg_.pad_throttle_2);
    pad_keys_.brake = ParsePadInputName(cfg_.pad_brake);
    pad_keys_.brake_alt = ParsePadInputName(cfg_.pad_brake_2);
    pad_keys_.camera = ParsePadInputName(cfg_.pad_camera);
    pad_keys_.camera_alt = ParsePadInputName(cfg_.pad_camera_2);
    pad_keys_.rear_view = ParsePadInputName(cfg_.pad_rear_view);
    pad_keys_.rear_view_alt = ParsePadInputName(cfg_.pad_rear_view_2);
    pad_keys_.pause = ParsePadInputName(cfg_.pad_pause);
    initialized_ = true;
    // Open any already-attached racing wheels (if enabled) and SDL GameControllers.
    int num_joys = SDL_NumJoysticks();
    for (int i = 0; i < num_joys; ++i) {
        if (ShouldOpenAsWheel(i)) {
            OpenWheel(i);
        } else if (SDL_IsGameController(i)) {
            OpenGamepad(i);
        }
    }
}

void PcInput::Shutdown() {
    StopAllPadRumble();
    for (auto& [id, pad] : pads_) {
        if (pad.gc) {
            SDL_GameControllerClose(pad.gc);
            pad.gc = nullptr;
        }
    }
    pads_.clear();
    for (auto& [id, wh] : wheels_) {
        if (wh.joy) {
            SDL_JoystickClose(wh.joy);
            wh.joy = nullptr;
        }
    }
    wheels_.clear();
    {
        std::lock_guard<std::mutex> lk(fmod_mtx_);
        fmod_group_names_.clear();
        fmod_group_paused_.clear();
        fmod_sound_kinds_.clear();
        fmod_channels_.clear();
        rumble_impulses_.clear();
    }
    last_rumble_low_ = 0.0f;
    last_rumble_high_ = 0.0f;
    mouse_steer_active_ = false;
    mouse_steer_ = 0.0f;
    wheel_scroll_ = {};
    initialized_ = false;
}

bool PcInput::IsKeyBound(SDL_Keycode key) const {
    if (key == SDLK_UNKNOWN) return false;
    return key == keys_.throttle || key == keys_.throttle_alt ||
           key == keys_.brake || key == keys_.brake_alt ||
           key == keys_.steer_left || key == keys_.steer_left_alt ||
           key == keys_.steer_right || key == keys_.steer_right_alt ||
           key == keys_.camera || key == keys_.camera_alt ||
           key == keys_.rear_view || key == keys_.rear_view_alt ||
           key == keys_.confirm || key == keys_.back ||
           key == keys_.pause || key == keys_.pause_alt ||
           key == keys_.select_btn;
}

std::string PcInput::DetectControllerFamily(const std::string& name, SDL_GameControllerType type) {
    switch (type) {
        case SDL_CONTROLLER_TYPE_XBOX360:
        case SDL_CONTROLLER_TYPE_XBOXONE: return "Xbox/XInput";
        case SDL_CONTROLLER_TYPE_PS4: return "DualShock 4";
        case SDL_CONTROLLER_TYPE_PS5: return "DualSense";
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return "Switch Pro";
        default: break;
    }
    std::string low = name;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low.find("dualsense") != std::string::npos || low.find("ps5") != std::string::npos) return "DualSense";
    if (low.find("dualshock") != std::string::npos || low.find("ps4") != std::string::npos) return "DualShock 4";
    if (low.find("switch") != std::string::npos || low.find("pro controller") != std::string::npos) return "Switch Pro";
    if (low.find("xbox") != std::string::npos || low.find("xinput") != std::string::npos) return "Xbox/XInput";
    return "Gamepad";
}

bool PcInput::IsWheelDeviceName(const std::string& name) {
    const std::string low = ToLowerAsciiStr(name);
    static constexpr const char* kWheelTokens[] = {
        "wheel", "g29", "g920", "g923", "g27", "g25", "driving force",
        "t300", "t150", "t500", "tmx", "tx racing", "thrustmaster",
        "fanatec", "moza", "simagic", "cammus", "pxn", "racing",
    };
    for (const char* tok : kWheelTokens) {
        if (low.find(tok) != std::string::npos) return true;
    }
    return false;
}

float PcInput::NormalizeWheelPedal(float raw, bool invert, float deadzone) {
    const float clamped = std::clamp(raw, -1.0f, 1.0f);
    const float norm = invert ? ((1.0f - clamped) * 0.5f) : ((clamped + 1.0f) * 0.5f);
    const float dz = std::clamp(deadzone, 0.0f, 0.25f);
    if (norm <= dz) return 0.0f;
    return std::clamp((norm - dz) / std::max(0.05f, 1.0f - dz), 0.0f, 1.0f);
}

void PcInput::MapWheelCombinedPedal(float raw, bool invert, float deadzone,
                                    float& out_throttle, float& out_brake) {
    const float s = std::clamp(invert ? -raw : raw, -1.0f, 1.0f);
    const float dz = std::clamp(deadzone, 0.0f, 0.25f);
    const float denom = std::max(0.05f, 1.0f - dz);
    out_throttle = (s > dz) ? std::clamp((s - dz) / denom, 0.0f, 1.0f) : 0.0f;
    out_brake = (s < -dz) ? std::clamp((-s - dz) / denom, 0.0f, 1.0f) : 0.0f;
}

PadInput PcInput::ParsePadInputName(const std::string& name) {
    const std::string low = ToLowerAsciiStr(name);
    if (low.empty() || low == "none" || low == "off" || low == "-") return PadInput::None;
    if (low == "a" || low == "cross") return PadInput::A;
    if (low == "b" || low == "circle") return PadInput::B;
    if (low == "x" || low == "square") return PadInput::X;
    if (low == "y" || low == "triangle") return PadInput::Y;
    if (low == "lb" || low == "l1" || low == "leftshoulder") return PadInput::LB;
    if (low == "rb" || low == "r1" || low == "rightshoulder") return PadInput::RB;
    if (low == "lt" || low == "l2" || low == "lefttrigger") return PadInput::LT;
    if (low == "rt" || low == "r2" || low == "righttrigger") return PadInput::RT;
    if (low == "l3" || low == "leftstick") return PadInput::L3;
    if (low == "r3" || low == "rightstick") return PadInput::R3;
    if (low == "start" || low == "menu" || low == "options") return PadInput::Start;
    if (low == "back" || low == "select" || low == "view" || low == "share") return PadInput::Back;
    return PadInput::None;
}

float PcInput::ApplyStickCurve(float v, float deadzone, float sensitivity) {
    const float dz = std::clamp(deadzone, 0.0f, 0.45f);
    const float sens = std::clamp(sensitivity, 0.5f, 2.5f);
    const float av = std::fabs(v);
    if (av <= dz) return 0.0f;
    const float denom = std::max(0.05f, 1.0f - dz);
    const float norm = std::clamp((av - dz) / denom, 0.0f, 1.0f);
    const float shaped = (std::fabs(sens - 1.0f) < 1e-4f) ? norm : std::pow(norm, 1.0f / sens);
    return std::clamp(v < 0.0f ? -shaped : shaped, -1.0f, 1.0f);
}

float PcInput::ApplyDeadzone(float v, float dz) {
    return ApplyStickCurve(v, dz, 1.0f);
}

RumbleSoundKind PcInput::ClassifyAudioAsset(const std::string& path) {
    if (path.empty()) return RumbleSoundKind::None;
    const std::string low = ToLowerAsciiStr(path);
    if (low.find("menu_") != std::string::npos ||
        low.find("/music/") != std::string::npos ||
        low.find("\\music\\") != std::string::npos ||
        low.find("crowd") != std::string::npos ||
        low.find("award_") != std::string::npos ||
        low.find("ambience") != std::string::npos ||
        low.find("asphalt_roll") != std::string::npos) {
        return RumbleSoundKind::None;
    }
    if (low.find("impact_wall_high") != std::string::npos ||
        low.find("impact_car_high") != std::string::npos ||
        low.find("impact_glass_shatter") != std::string::npos) {
        return RumbleSoundKind::ImpactHigh;
    }
    if (low.find("impact_wall_med") != std::string::npos ||
        low.find("impact_car_med") != std::string::npos ||
        low.find("impact_glass_crack") != std::string::npos) {
        return RumbleSoundKind::ImpactMed;
    }
    if (low.find("impact_wall_low") != std::string::npos ||
        low.find("impact_car_low") != std::string::npos ||
        low.find("impact_bodyflap") != std::string::npos ||
        low.find("impact_") != std::string::npos) {
        return RumbleSoundKind::ImpactLow;
    }
    if (low.find("ripplestrip") != std::string::npos ||
        low.find("kerb") != std::string::npos ||
        low.find("curb") != std::string::npos) {
        return RumbleSoundKind::Curb;
    }
    if (low.find("gravel") != std::string::npos ||
        low.find("dirt") != std::string::npos) {
        return RumbleSoundKind::OffTrackRough;
    }
    if (low.find("grass") != std::string::npos) {
        return RumbleSoundKind::OffTrackGrass;
    }
    if (low.find("scrape_wall") != std::string::npos ||
        low.find("scrape_metal") != std::string::npos) {
        return RumbleSoundKind::Scrape;
    }
    if (low.find("asphalt_skid") != std::string::npos) {
        return RumbleSoundKind::Skid;
    }
    if (low.find("gear_shift") != std::string::npos ||
        low.find("race_upshift") != std::string::npos ||
        low.find("race_downshift") != std::string::npos ||
        low.find("backfire") != std::string::npos) {
        return RumbleSoundKind::GearShift;
    }
    return RumbleSoundKind::None;
}

bool PcInput::ShouldOpenAsWheel(int joystick_index) const {
    if (!cfg_.wheel_enabled) return false;
    if (SDL_JoystickGetDeviceType(joystick_index) == SDL_JOYSTICK_TYPE_WHEEL) return true;
    const char* nm = SDL_JoystickNameForIndex(joystick_index);
    if (nm && IsWheelDeviceName(nm)) return true;
    return !SDL_IsGameController(joystick_index);
}

void PcInput::OpenGamepad(int joystick_index) {
    if (ShouldOpenAsWheel(joystick_index)) return;
    SDL_GameController* gc = SDL_GameControllerOpen(joystick_index);
    if (!gc) return;
    SDL_Joystick* joy = SDL_GameControllerGetJoystick(gc);
    if (!joy) {
        SDL_GameControllerClose(gc);
        return;
    }
    SDL_JoystickID inst_id = SDL_JoystickInstanceID(joy);
    if (inst_id < 0 || pads_.count(inst_id)) {
        SDL_GameControllerClose(gc);
        return;
    }

    PadState st;
    st.gc = gc;
    st.instance_id = inst_id;
    st.device_id = next_pad_dev_id_++;
    const char* nm = SDL_GameControllerName(gc);
    st.name = nm ? nm : "PC Gamepad";
    char guid_buf[64]{};
    SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joy), guid_buf, sizeof(guid_buf));
    st.guid = guid_buf;
    st.family = DetectControllerFamily(st.name, SDL_GameControllerGetType(gc));
    st.has_rumble = (SDL_GameControllerHasRumble(gc) == SDL_TRUE);
    st.has_trigger_rumble = (SDL_GameControllerHasRumbleTriggers(gc) == SDL_TRUE);

    std::fprintf(stdout, "[INPUT] Gamepad connected: '%s' [%s] (devId=%d, rumble=%s, guid=%s)\n",
                 st.name.c_str(), st.family.c_str(), st.device_id,
                 st.has_rumble ? "yes" : "no", st.guid.c_str());
    pads_[inst_id] = std::move(st);
}

void PcInput::CloseGamepad(SDL_JoystickID instance_id) {
    auto it = pads_.find(instance_id);
    if (it == pads_.end()) return;
    std::fprintf(stdout, "[INPUT] Gamepad disconnected: '%s' (devId=%d)\n",
                 it->second.name.c_str(), it->second.device_id);
    if (it->second.announced) {
        pending_disconnects_.push_back(it->second.device_id);
    }
    if (it->second.gc) {
        if (it->second.has_rumble) SDL_GameControllerRumble(it->second.gc, 0, 0, 0);
        if (it->second.has_trigger_rumble) SDL_GameControllerRumbleTriggers(it->second.gc, 0, 0, 0);
        SDL_GameControllerClose(it->second.gc);
    }
    pads_.erase(it);
}

void PcInput::OpenWheel(int joystick_index) {
    SDL_Joystick* joy = SDL_JoystickOpen(joystick_index);
    if (!joy) return;
    SDL_JoystickID inst_id = SDL_JoystickInstanceID(joy);
    if (inst_id < 0 || wheels_.count(inst_id) || pads_.count(inst_id)) {
        SDL_JoystickClose(joy);
        return;
    }

    WheelState st;
    st.joy = joy;
    st.instance_id = inst_id;
    st.device_id = next_pad_dev_id_++;
    const char* nm = SDL_JoystickName(joy);
    st.name = nm ? nm : "PC Racing Wheel";
    char guid_buf[64]{};
    SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joy), guid_buf, sizeof(guid_buf));
    st.guid = guid_buf;
    const int naxes = std::max(0, SDL_JoystickNumAxes(joy));
    st.raw_axes.assign(static_cast<size_t>(naxes), 0.0f);
    st.axis_seen.assign(static_cast<size_t>(naxes), false);
    for (int a = 0; a < naxes; ++a) {
        Sint16 init_val = 0;
        if (SDL_JoystickGetAxisInitialState(joy, a, &init_val) == SDL_TRUE && init_val != 0) {
            st.raw_axes[static_cast<size_t>(a)] = std::clamp(
                static_cast<float>(init_val) / 32767.0f, -1.0f, 1.0f);
            st.axis_seen[static_cast<size_t>(a)] = true;
        }
    }

    std::fprintf(stdout, "[INPUT] Racing wheel connected: '%s' (devId=%d, axes=%d, btns=%d, guid=%s)\n",
                 st.name.c_str(), st.device_id, naxes, SDL_JoystickNumButtons(joy), st.guid.c_str());
    wheels_[inst_id] = std::move(st);
}

void PcInput::CloseWheel(SDL_JoystickID instance_id) {
    auto it = wheels_.find(instance_id);
    if (it == wheels_.end()) return;
    std::fprintf(stdout, "[INPUT] Racing wheel disconnected: '%s' (devId=%d)\n",
                 it->second.name.c_str(), it->second.device_id);
    if (it->second.announced) {
        pending_disconnects_.push_back(it->second.device_id);
    }
    if (it->second.joy) {
        SDL_JoystickClose(it->second.joy);
    }
    wheels_.erase(it);
}

std::vector<std::string> PcInput::ConnectedWheelNames() const {
    std::vector<std::string> out;
    out.reserve(wheels_.size());
    for (const auto& [id, w] : wheels_) {
        out.push_back(w.name);
    }
    return out;
}

std::vector<std::string> PcInput::ConnectedGamepadNames() const {
    std::vector<std::string> out;
    out.reserve(pads_.size());
    for (const auto& [id, p] : pads_) {
        out.push_back(p.name + " [" + p.family + "]");
    }
    return out;
}

void PcInput::ResetAllInputs() {
    key_left_pri_ = key_left_alt_ = false;
    key_right_pri_ = key_right_alt_ = false;
    key_throttle_pri_ = key_throttle_alt_ = false;
    key_brake_pri_ = key_brake_alt_ = false;
    key_camera_pri_ = key_camera_alt_ = false;
    key_rear_view_pri_ = key_rear_view_alt_ = false;
    key_pause_pri_ = key_pause_alt_ = false;
    key_precision_left_ = key_precision_right_ = false;
    kb_steer_ = kb_throttle_ = kb_brake_ = 0.0f;
    mouse_steer_active_ = false;
    mouse_steer_ = 0.0f;
    kb_buttons.fill(false);
    for (auto& [id, p] : pads_) {
        p.axes.fill(0.0f);
        p.buttons.fill(false);
        p.raw_buttons.fill(false);
        p.raw_lt = 0.0f;
        p.raw_rt = 0.0f;
    }
    for (auto& [id, w] : wheels_) {
        w.axes.fill(0.0f);
        w.buttons.fill(false);
    }
    {
        std::lock_guard<std::mutex> lk(fmod_mtx_);
        rumble_impulses_.clear();
        for (auto& [ch, st] : fmod_channels_) {
            st.volume = 0.0f;
        }
    }
    StopAllPadRumble();
}

bool PcInput::HasAnyKeyboardDriveInput() const {
    if (mouse_steer_active_) return true;
    if (std::fabs(kb_steer_) > 1e-4f || kb_throttle_ > 1e-4f || kb_brake_ > 1e-4f) return true;
    for (bool b : kb_buttons) {
        if (b) return true;
    }
    return false;
}

float PcInput::EffectiveSteer() const {
    const bool kb_held = key_left_pri_ || key_left_alt_ || key_right_pri_ || key_right_alt_;
    if (kb_held || !mouse_steer_active_) {
        return kb_steer_;
    }
    return std::clamp(mouse_steer_, -1.0f, 1.0f);
}

void PcInput::CurrentTelemetry(float& out_steer, float& out_throttle, float& out_brake) const {
    out_steer = EffectiveSteer();
    out_throttle = std::clamp(kb_throttle_, 0.0f, 1.0f);
    out_brake = std::clamp(kb_brake_, 0.0f, 1.0f);
    for (const auto& [id, p] : pads_) {
        const float ps = std::clamp(p.axes[static_cast<size_t>(Rr3Axis::LThumbX)], -1.0f, 1.0f);
        float pt = std::clamp(p.axes[static_cast<size_t>(Rr3Axis::RTrigger)], 0.0f, 1.0f);
        if (p.buttons[static_cast<size_t>(Rr3Button::A)]) pt = 1.0f;
        float pb = std::clamp(p.axes[static_cast<size_t>(Rr3Axis::LTrigger)], 0.0f, 1.0f);
        if (p.buttons[static_cast<size_t>(Rr3Button::X)]) pb = 1.0f;
        if (std::fabs(ps) > std::fabs(out_steer)) out_steer = ps;
        if (pt > out_throttle) out_throttle = pt;
        if (pb > out_brake) out_brake = pb;
    }
    for (const auto& [id, w] : wheels_) {
        const float ws = std::clamp(w.axes[static_cast<size_t>(Rr3Axis::LThumbX)], -1.0f, 1.0f);
        const float wt = std::clamp(w.axes[static_cast<size_t>(Rr3Axis::RTrigger)], 0.0f, 1.0f);
        const float wb = std::clamp(w.axes[static_cast<size_t>(Rr3Axis::LTrigger)], 0.0f, 1.0f);
        if (std::fabs(ws) > std::fabs(out_steer)) out_steer = ws;
        if (wt > out_throttle) out_throttle = wt;
        if (wb > out_brake) out_brake = wb;
    }
}

void PcInput::SetMouseSteeringActive(bool active) {
    if (!cfg_.mouse_steering) active = false;
    if (mouse_steer_active_ != active) {
        mouse_steer_active_ = active;
        mouse_steer_ = 0.0f;
    }
}

void PcInput::ToggleMouseSteering() {
    SetMouseSteeringActive(!mouse_steer_active_);
}

void PcInput::OnRelativeMouseMove(int dx) {
    if (!mouse_steer_active_ || dx == 0) return;
    const float sens = std::clamp(cfg_.mouse_steer_sensitivity, 0.2f, 3.0f);
    mouse_steer_ = std::clamp(mouse_steer_ + static_cast<float>(dx) * kMouseSteerUnitsPerPixel * sens, -1.0f, 1.0f);
}

void PcInput::OnMouseWheel(float wheel_x, float wheel_y, bool shift_held,
                           float cursor_rx, float cursor_ry, int render_w, int render_h) {
    if (!cfg_.mouse_wheel_scroll || mouse_steer_active_) return;
    if (std::fabs(wheel_x) < 1e-4f && std::fabs(wheel_y) < 1e-4f) return;
    render_w = std::max(320, render_w);
    render_h = std::max(240, render_h);

    const float step = std::clamp(static_cast<float>(render_h) * 0.38f, 200.0f, 640.0f);
    float dx = 0.0f;
    float dy = 0.0f;
    if (std::fabs(wheel_x) > 1e-3f) {
        dx = -wheel_x * step;
    } else if (shift_held) {
        dx = wheel_y * step;
    } else {
        // Horizontal RR3 carousels respond to dx and vertical scrollers respond to dy with the same sign.
        dx = wheel_y * step;
        dy = wheel_y * step * 0.85f;
    }
    const float margin_x = std::min(48.0f, render_w * 0.10f);
    const float margin_y = std::min(48.0f, render_h * 0.10f);
    const float min_x = margin_x, max_x = static_cast<float>(render_w) - margin_x;
    const float min_y = margin_y, max_y = static_cast<float>(render_h) - margin_y;

    wheel_scroll_.render_w = render_w;
    wheel_scroll_.render_h = render_h;

    if (!wheel_scroll_.active) {
        float sx = std::clamp(cursor_rx, min_x, max_x);
        float sy = std::clamp(cursor_ry, min_y, max_y);
        // Ensure full swipe travel even when the cursor rests near the edge we are swiping toward.
        if (dx < 0.0f && sx + dx < 16.0f) sx = std::min(max_x, 16.0f - dx);
        else if (dx > 0.0f && sx + dx > static_cast<float>(render_w) - 16.0f) sx = std::max(min_x, static_cast<float>(render_w) - 16.0f - dx);
        if (dy < 0.0f && sy + dy < 16.0f) sy = std::min(max_y, 16.0f - dy);
        else if (dy > 0.0f && sy + dy > static_cast<float>(render_h) - 16.0f) sy = std::max(min_y, static_cast<float>(render_h) - 16.0f - dy);
        wheel_scroll_.active = true;
        wheel_scroll_.need_begin = true;
        wheel_scroll_.start_x = sx;
        wheel_scroll_.start_y = sy;
        wheel_scroll_.cur_x = sx;
        wheel_scroll_.cur_y = sy;
        wheel_scroll_.target_x = std::clamp(sx + dx, 12.0f, static_cast<float>(render_w) - 12.0f);
        wheel_scroll_.target_y = std::clamp(sy + dy, 12.0f, static_cast<float>(render_h) - 12.0f);
        wheel_scroll_.elapsed = 0.0f;
        wheel_scroll_.duration = 0.065f;
    } else {
        const float next_tx = std::clamp(wheel_scroll_.target_x + dx, 12.0f, static_cast<float>(render_w) - 12.0f);
        const float next_ty = std::clamp(wheel_scroll_.target_y + dy, 12.0f, static_cast<float>(render_h) - 12.0f);
        wheel_scroll_.start_x = wheel_scroll_.cur_x;
        wheel_scroll_.start_y = wheel_scroll_.cur_y;
        wheel_scroll_.target_x = next_tx;
        wheel_scroll_.target_y = next_ty;
        wheel_scroll_.elapsed = 0.0f;
        wheel_scroll_.duration = 0.065f;
    }
}

bool PcInput::StepWheelScroll(float dt_sec, std::vector<TouchSynthEvent>& out_events) {
    out_events.clear();
    if (!wheel_scroll_.active) return false;
    const float dt = std::clamp(dt_sec, 0.001f, 0.05f);
    if (wheel_scroll_.need_begin) {
        wheel_scroll_.need_begin = false;
        out_events.push_back(TouchSynthEvent{TouchSynthKind::Begin, 1, wheel_scroll_.start_x, wheel_scroll_.start_y});
    }
    wheel_scroll_.elapsed += dt;
    const float t = std::clamp(wheel_scroll_.elapsed / std::max(0.01f, wheel_scroll_.duration), 0.0f, 1.0f);
    // Keep velocity brisk into TouchEnd so RR3's touch-scroller inertia glides naturally.
    const float progress = t * (0.75f + 0.25f * t);
    wheel_scroll_.cur_x = wheel_scroll_.start_x + (wheel_scroll_.target_x - wheel_scroll_.start_x) * progress;
    wheel_scroll_.cur_y = wheel_scroll_.start_y + (wheel_scroll_.target_y - wheel_scroll_.start_y) * progress;
    out_events.push_back(TouchSynthEvent{TouchSynthKind::Move, 1, wheel_scroll_.cur_x, wheel_scroll_.cur_y});

    if (t >= 1.0f) {
        out_events.push_back(TouchSynthEvent{TouchSynthKind::End, 1, wheel_scroll_.cur_x, wheel_scroll_.cur_y});
        wheel_scroll_.active = false;
    }
    return !out_events.empty();
}

void PcInput::CancelWheelScroll(std::vector<TouchSynthEvent>& out_events) {
    out_events.clear();
    if (!wheel_scroll_.active) return;
    if (!wheel_scroll_.need_begin) {
        out_events.push_back(TouchSynthEvent{TouchSynthKind::End, 1, wheel_scroll_.cur_x, wheel_scroll_.cur_y});
    }
    wheel_scroll_.active = false;
    wheel_scroll_.need_begin = false;
}

void PcInput::OnMouseClick() {
    // Keep the virtual keyboard controller connected once active so mouse movement or clicks
    // never cause mid-race disconnect/reconnect banners or cursor resets.
}

void PcInput::SetKeyState(SDL_Keycode key, bool down) {
    if (key == SDLK_UNKNOWN) return;
    if ((key == SDLK_LSHIFT || key == SDLK_RSHIFT) && !IsKeyBound(key)) {
        if (key == SDLK_LSHIFT) key_precision_left_ = down;
        else key_precision_right_ = down;
        if (IsPrecisionHeld()) {
            kb_buttons[static_cast<size_t>(Rr3Button::R2)] = false;
            kb_buttons[static_cast<size_t>(Rr3Button::L2)] = false;
            kb_buttons[static_cast<size_t>(Rr3Button::X)] = false;
        }
        return;
    }
    if (key == keys_.steer_left) key_left_pri_ = down;
    if (key == keys_.steer_left_alt) key_left_alt_ = down;
    if (key == keys_.steer_left || key == keys_.steer_left_alt) {
        kb_buttons[static_cast<size_t>(Rr3Button::DpadLeft)] = (key_left_pri_ || key_left_alt_);
    }
    if (key == keys_.steer_right) key_right_pri_ = down;
    if (key == keys_.steer_right_alt) key_right_alt_ = down;
    if (key == keys_.steer_right || key == keys_.steer_right_alt) {
        kb_buttons[static_cast<size_t>(Rr3Button::DpadRight)] = (key_right_pri_ || key_right_alt_);
    }
    if (key == keys_.throttle) key_throttle_pri_ = down;
    if (key == keys_.throttle_alt) key_throttle_alt_ = down;
    if (key == keys_.throttle || key == keys_.throttle_alt) {
        const bool held = (key_throttle_pri_ || key_throttle_alt_);
        if (!cfg_.smooth_pedals && !IsPrecisionHeld()) {
            kb_buttons[static_cast<size_t>(Rr3Button::R2)] = held;
        } else if (!held) {
            kb_buttons[static_cast<size_t>(Rr3Button::R2)] = false;
        }
        if (key == SDLK_UP) kb_buttons[static_cast<size_t>(Rr3Button::DpadUp)] = down;
    }
    if (key == keys_.brake) key_brake_pri_ = down;
    if (key == keys_.brake_alt) key_brake_alt_ = down;
    if (key == keys_.brake || key == keys_.brake_alt) {
        const bool braking = (key_brake_pri_ || key_brake_alt_);
        if (!cfg_.smooth_pedals && !IsPrecisionHeld()) {
            kb_buttons[static_cast<size_t>(Rr3Button::L2)] = braking;
            kb_buttons[static_cast<size_t>(Rr3Button::X)] = braking;
        } else if (!braking) {
            kb_buttons[static_cast<size_t>(Rr3Button::L2)] = false;
            kb_buttons[static_cast<size_t>(Rr3Button::X)] = false;
        }
        if (key == SDLK_DOWN) kb_buttons[static_cast<size_t>(Rr3Button::DpadDown)] = down;
    }
    if (key == keys_.camera) key_camera_pri_ = down;
    if (key == keys_.camera_alt) key_camera_alt_ = down;
    if (key == keys_.camera || key == keys_.camera_alt) {
        // [Android Gamepad Extended]: camera = button 3 (Y)
        kb_buttons[static_cast<size_t>(Rr3Button::Y)] = (key_camera_pri_ || key_camera_alt_);
    }
    if (key == keys_.rear_view) key_rear_view_pri_ = down;
    if (key == keys_.rear_view_alt) key_rear_view_alt_ = down;
    if (key == keys_.rear_view || key == keys_.rear_view_alt) {
        // Button 4 (L1) triggers look back in race without acting as menu Back.
        kb_buttons[static_cast<size_t>(Rr3Button::L1)] = (key_rear_view_pri_ || key_rear_view_alt_);
    }
    if (key == keys_.confirm) {
        kb_buttons[static_cast<size_t>(Rr3Button::A)] = down;
    }
    if (key == keys_.back) {
        // Android KEYCODE_BACK (4) pauses on key release during a race, closes the pause menu
        // while paused, and navigates back in menus across all RR3 versions.
        // Skip Rr3Button::Start on the same key so press does not pause and release immediately unpause.
        pending_android_keys_.emplace_back(4, down);
    } else if (key == keys_.pause || key == keys_.pause_alt) {
        if (key == keys_.pause) key_pause_pri_ = down;
        if (key == keys_.pause_alt) key_pause_alt_ = down;
        // Button 13 (Start) pauses and resumes during a race for non-Back pause keys (e.g. P).
        kb_buttons[static_cast<size_t>(Rr3Button::Start)] = (key_pause_pri_ || key_pause_alt_);
    }
    if (key == keys_.select_btn) {
        kb_buttons[static_cast<size_t>(Rr3Button::Select)] = down;
    }
}

void PcInput::ProcessEvent(const SDL_Event& e) {
    if (e.type == SDL_KEYDOWN && !e.key.repeat) {
        SetKeyState(e.key.keysym.sym, true);
    } else if (e.type == SDL_KEYUP) {
        SetKeyState(e.key.keysym.sym, false);
    } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
        if (!ShouldOpenAsWheel(e.cdevice.which)) {
            OpenGamepad(e.cdevice.which);
        }
    } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
        CloseGamepad(e.cdevice.which);
    } else if (e.type == SDL_JOYDEVICEADDED) {
        if (ShouldOpenAsWheel(e.jdevice.which)) {
            OpenWheel(e.jdevice.which);
        }
    } else if (e.type == SDL_JOYDEVICEREMOVED) {
        CloseWheel(e.jdevice.which);
    } else if (e.type == SDL_JOYAXISMOTION) {
        auto it = wheels_.find(e.jaxis.which);
        if (it == wheels_.end()) return;
        auto& w = it->second;
        const size_t ax = static_cast<size_t>(e.jaxis.axis);
        if (ax >= w.raw_axes.size()) {
            w.raw_axes.resize(ax + 1, 0.0f);
            w.axis_seen.resize(ax + 1, false);
        }
        w.raw_axes[ax] = std::clamp(static_cast<float>(e.jaxis.value) / 32767.0f, -1.0f, 1.0f);
        w.axis_seen[ax] = true;
        ApplyWheelAxes(w);
    } else if (e.type == SDL_JOYBUTTONDOWN || e.type == SDL_JOYBUTTONUP) {
        auto it = wheels_.find(e.jbutton.which);
        if (it == wheels_.end()) return;
        auto& w = it->second;
        const bool down = (e.type == SDL_JOYBUTTONDOWN);
        auto set_wb = [&](Rr3Button b) { w.buttons[static_cast<size_t>(b)] = down; };
        switch (e.jbutton.button) {
            case 0: set_wb(Rr3Button::A); break;     // Confirm / primary face button
            case 1: set_wb(Rr3Button::B); break;     // Back / look back
            case 2: set_wb(Rr3Button::X); break;     // Secondary face
            case 3: set_wb(Rr3Button::Y); break;     // Camera
            case 4: set_wb(Rr3Button::R1); break;    // Left paddle -> Camera
            case 5: set_wb(Rr3Button::L1); break;    // Right paddle -> Look back
            case 6:
            case 7:
            case 8:
            case 9: set_wb(Rr3Button::Start); break; // Menu / pause
            default: break;
        }
    } else if (e.type == SDL_JOYHATMOTION) {
        auto it = wheels_.find(e.jhat.which);
        if (it == wheels_.end()) return;
        auto& w = it->second;
        const uint8_t hv = e.jhat.value;
        w.buttons[static_cast<size_t>(Rr3Button::DpadUp)]    = (hv & SDL_HAT_UP) != 0;
        w.buttons[static_cast<size_t>(Rr3Button::DpadDown)]  = (hv & SDL_HAT_DOWN) != 0;
        w.buttons[static_cast<size_t>(Rr3Button::DpadLeft)]  = (hv & SDL_HAT_LEFT) != 0;
        w.buttons[static_cast<size_t>(Rr3Button::DpadRight)] = (hv & SDL_HAT_RIGHT) != 0;
    } else if (e.type == SDL_CONTROLLERAXISMOTION) {
        auto it = pads_.find(e.caxis.which);
        if (it == pads_.end()) return;
        auto& p = it->second;
        float v = static_cast<float>(e.caxis.value) / 32767.0f;
        const float stick_dz = cfg_.gamepad_deadzone;
        const float stick_sens = cfg_.gamepad_sensitivity;
        const float trig_dz = std::clamp(stick_dz * 0.5f, 0.02f, 0.15f);
        switch (e.caxis.axis) {
            case SDL_CONTROLLER_AXIS_LEFTX:
                p.axes[static_cast<size_t>(Rr3Axis::LThumbX)] = ApplyStickCurve(v, stick_dz, stick_sens);
                p.buttons[static_cast<size_t>(Rr3Button::LThumbLeft)] = (v < -0.5f);
                p.buttons[static_cast<size_t>(Rr3Button::LThumbRight)] = (v > 0.5f);
                break;
            case SDL_CONTROLLER_AXIS_LEFTY:
                p.axes[static_cast<size_t>(Rr3Axis::LThumbY)] = ApplyStickCurve(v, stick_dz, stick_sens);
                p.buttons[static_cast<size_t>(Rr3Button::LThumbUp)] = (v < -0.5f);
                p.buttons[static_cast<size_t>(Rr3Button::LThumbDown)] = (v > 0.5f);
                break;
            case SDL_CONTROLLER_AXIS_RIGHTX:
                p.axes[static_cast<size_t>(Rr3Axis::RThumbX)] = ApplyStickCurve(v, stick_dz, stick_sens);
                p.buttons[static_cast<size_t>(Rr3Button::RThumbLeft)] = (v < -0.5f);
                p.buttons[static_cast<size_t>(Rr3Button::RThumbRight)] = (v > 0.5f);
                break;
            case SDL_CONTROLLER_AXIS_RIGHTY:
                p.axes[static_cast<size_t>(Rr3Axis::RThumbY)] = ApplyStickCurve(v, stick_dz, stick_sens);
                p.buttons[static_cast<size_t>(Rr3Button::RThumbUp)] = (v < -0.5f);
                p.buttons[static_cast<size_t>(Rr3Button::RThumbDown)] = (v > 0.5f);
                break;
            case SDL_CONTROLLER_AXIS_TRIGGERLEFT: {
                float t = std::clamp(v, 0.0f, 1.0f);
                p.raw_lt = t <= trig_dz ? 0.0f : std::clamp((t - trig_dz) / (1.0f - trig_dz), 0.0f, 1.0f);
                ApplyPadBindings(p);
                break;
            }
            case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: {
                float t = std::clamp(v, 0.0f, 1.0f);
                p.raw_rt = t <= trig_dz ? 0.0f : std::clamp((t - trig_dz) / (1.0f - trig_dz), 0.0f, 1.0f);
                ApplyPadBindings(p);
                break;
            }
            default: break;
        }
    } else if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) {
        auto it = pads_.find(e.cbutton.which);
        if (it == pads_.end()) return;
        auto& p = it->second;
        const bool down = (e.type == SDL_CONTROLLERBUTTONDOWN);
        const auto btn = static_cast<SDL_GameControllerButton>(e.cbutton.button);
        if (btn >= 0 && btn < SDL_CONTROLLER_BUTTON_MAX) {
            p.raw_buttons[static_cast<size_t>(btn)] = down;
        }
        ApplyPadBindings(p);
    }
}

void PcInput::ApplyPadBindings(PadState& p) const {
    auto btn_for = [](PadInput inp) -> SDL_GameControllerButton {
        switch (inp) {
            case PadInput::A:     return SDL_CONTROLLER_BUTTON_A;
            case PadInput::B:     return SDL_CONTROLLER_BUTTON_B;
            case PadInput::X:     return SDL_CONTROLLER_BUTTON_X;
            case PadInput::Y:     return SDL_CONTROLLER_BUTTON_Y;
            case PadInput::LB:    return SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
            case PadInput::RB:    return SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
            case PadInput::L3:    return SDL_CONTROLLER_BUTTON_LEFTSTICK;
            case PadInput::R3:    return SDL_CONTROLLER_BUTTON_RIGHTSTICK;
            case PadInput::Start: return SDL_CONTROLLER_BUTTON_START;
            case PadInput::Back:  return SDL_CONTROLLER_BUTTON_BACK;
            default:              return SDL_CONTROLLER_BUTTON_INVALID;
        }
    };
    auto raw_btn = [&](SDL_GameControllerButton b) {
        return b >= 0 && b < SDL_CONTROLLER_BUTTON_MAX && p.raw_buttons[static_cast<size_t>(b)];
    };
    auto trigger_val = [&](PadInput inp) -> float {
        if (inp == PadInput::LT) return p.raw_lt;
        if (inp == PadInput::RT) return p.raw_rt;
        return 0.0f;
    };
    auto input_down = [&](PadInput inp) -> bool {
        if (inp == PadInput::LT) return p.raw_lt > 0.25f;
        if (inp == PadInput::RT) return p.raw_rt > 0.25f;
        return raw_btn(btn_for(inp));
    };
    auto btn_only_down = [&](PadInput inp) -> bool {
        if (inp == PadInput::LT || inp == PadInput::RT) return false;
        return raw_btn(btn_for(inp));
    };
    auto is_remapped = [&](PadInput inp) {
        return inp == pad_keys_.throttle || inp == pad_keys_.throttle_alt ||
               inp == pad_keys_.brake || inp == pad_keys_.brake_alt ||
               inp == pad_keys_.camera || inp == pad_keys_.camera_alt ||
               inp == pad_keys_.rear_view || inp == pad_keys_.rear_view_alt ||
               inp == pad_keys_.pause;
    };

    // Analog trigger bindings keep smooth 0..1 modulation; digital bindings assert the face button.
    const float gas_trig = std::max(trigger_val(pad_keys_.throttle), trigger_val(pad_keys_.throttle_alt));
    const float brk_trig = std::max(trigger_val(pad_keys_.brake), trigger_val(pad_keys_.brake_alt));
    p.axes[static_cast<size_t>(Rr3Axis::RTrigger)] = gas_trig;
    p.axes[static_cast<size_t>(Rr3Axis::LTrigger)] = brk_trig;
    p.buttons[static_cast<size_t>(Rr3Button::R2)]  = (gas_trig > 0.25f);
    p.buttons[static_cast<size_t>(Rr3Button::L2)]  = (brk_trig > 0.25f);
    p.buttons[static_cast<size_t>(Rr3Button::A)]   = btn_only_down(pad_keys_.throttle) || btn_only_down(pad_keys_.throttle_alt);
    p.buttons[static_cast<size_t>(Rr3Button::X)]   = btn_only_down(pad_keys_.brake) || btn_only_down(pad_keys_.brake_alt);

    // Camera, look back, and pause accept either buttons or triggers.
    p.buttons[static_cast<size_t>(Rr3Button::Y)]     = input_down(pad_keys_.camera);
    p.buttons[static_cast<size_t>(Rr3Button::R1)]    = input_down(pad_keys_.camera_alt);
    p.buttons[static_cast<size_t>(Rr3Button::B)]     = input_down(pad_keys_.rear_view);
    p.buttons[static_cast<size_t>(Rr3Button::L1)]    = input_down(pad_keys_.rear_view_alt);
    p.buttons[static_cast<size_t>(Rr3Button::Start)] = input_down(pad_keys_.pause);

    // Always keep D-Pad active, plus Select/L3/R3 when not reassigned to a driving action.
    p.buttons[static_cast<size_t>(Rr3Button::DpadLeft)]  = raw_btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    p.buttons[static_cast<size_t>(Rr3Button::DpadRight)] = raw_btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    p.buttons[static_cast<size_t>(Rr3Button::DpadUp)]    = raw_btn(SDL_CONTROLLER_BUTTON_DPAD_UP);
    p.buttons[static_cast<size_t>(Rr3Button::DpadDown)]  = raw_btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    p.buttons[static_cast<size_t>(Rr3Button::Select)] =
        !is_remapped(PadInput::Back) && raw_btn(SDL_CONTROLLER_BUTTON_BACK);
    p.buttons[static_cast<size_t>(Rr3Button::LThumbPress)] =
        !is_remapped(PadInput::L3) && raw_btn(SDL_CONTROLLER_BUTTON_LEFTSTICK);
    p.buttons[static_cast<size_t>(Rr3Button::RThumbPress)] =
        !is_remapped(PadInput::R3) && raw_btn(SDL_CONTROLLER_BUTTON_RIGHTSTICK);
}

void PcInput::ApplyWheelAxes(WheelState& w) const {
    auto axis_seen = [&](int idx) -> bool {
        if (idx < 0 || static_cast<size_t>(idx) >= w.axis_seen.size()) return false;
        return w.axis_seen[static_cast<size_t>(idx)];
    };
    auto axis_val = [&](int idx) -> float {
        if (idx < 0 || static_cast<size_t>(idx) >= w.raw_axes.size()) return 0.0f;
        return w.raw_axes[static_cast<size_t>(idx)];
    };
    const float raw_steer = axis_seen(cfg_.wheel_steer_axis) ? axis_val(cfg_.wheel_steer_axis) : 0.0f;
    w.axes[static_cast<size_t>(Rr3Axis::LThumbX)] =
        ApplyStickCurve(raw_steer, cfg_.wheel_deadzone, cfg_.wheel_linearity);

    float gas = 0.0f;
    float brk = 0.0f;
    if (cfg_.wheel_combined_pedals) {
        if (axis_seen(cfg_.wheel_throttle_axis)) {
            MapWheelCombinedPedal(axis_val(cfg_.wheel_throttle_axis),
                                  cfg_.wheel_invert_pedals, cfg_.wheel_deadzone, gas, brk);
        }
    } else {
        // Untouched DirectInput pedal axes start at 0 before first event; avoid phantom 50% pedal.
        if (axis_seen(cfg_.wheel_throttle_axis)) {
            gas = NormalizeWheelPedal(axis_val(cfg_.wheel_throttle_axis),
                                      cfg_.wheel_invert_pedals, cfg_.wheel_deadzone);
        }
        if (axis_seen(cfg_.wheel_brake_axis)) {
            brk = NormalizeWheelPedal(axis_val(cfg_.wheel_brake_axis),
                                      cfg_.wheel_invert_pedals, cfg_.wheel_deadzone);
        }
    }
    w.axes[static_cast<size_t>(Rr3Axis::RTrigger)] = gas;
    w.axes[static_cast<size_t>(Rr3Axis::LTrigger)] = brk;
    w.buttons[static_cast<size_t>(Rr3Button::R2)]  = (gas > 0.25f);
    w.buttons[static_cast<size_t>(Rr3Button::L2)]  = (brk > 0.25f);
}

void PcInput::UpdateFrame(float dt_sec) {
    float dt = std::clamp(dt_sec, 0.0f, 0.1f);
    bool left = key_left_pri_ || key_left_alt_;
    bool right = key_right_pri_ || key_right_alt_;
    bool throttle = key_throttle_pri_ || key_throttle_alt_;
    bool brake = key_brake_pri_ || key_brake_alt_;
    const bool precision = IsPrecisionHeld();
    const float steer_cap = precision ? 0.50f : 1.0f;
    const float pedal_cap = precision ? 0.55f : 1.0f;
    float target_steer = ((right ? 1.0f : 0.0f) - (left ? 1.0f : 0.0f)) * steer_cap;
    if (target_steer != 0.0f) {
        // Faster snap when reversing steering direction across center.
        float rate = (kb_steer_ * target_steer < 0.0f)
                         ? (cfg_.steer_ramp_rate + cfg_.steer_return_rate)
                         : cfg_.steer_ramp_rate;
        float step = rate * dt;
        if (kb_steer_ < target_steer) kb_steer_ = std::min(target_steer, kb_steer_ + step);
        else kb_steer_ = std::max(target_steer, kb_steer_ - step);
    } else {
        float step = cfg_.steer_return_rate * dt;
        if (kb_steer_ > 0.0f) kb_steer_ = std::max(0.0f, kb_steer_ - step);
        else if (kb_steer_ < 0.0f) kb_steer_ = std::min(0.0f, kb_steer_ + step);
    }
    const float target_throttle = throttle ? pedal_cap : 0.0f;
    const float target_brake = brake ? pedal_cap : 0.0f;
    if (cfg_.smooth_pedals) {
        auto ramp_pedal = [&](float cur, float target, float up_rate, float down_rate) {
            if (cur < target) return std::min(target, cur + up_rate * dt);
            if (cur > target) return std::max(target, cur - down_rate * dt);
            return cur;
        };
        kb_throttle_ = ramp_pedal(kb_throttle_, target_throttle, 4.0f, 8.0f);
        kb_brake_ = ramp_pedal(kb_brake_, target_brake, 5.0f, 10.0f);
        kb_buttons[static_cast<size_t>(Rr3Button::R2)] = (!precision && kb_throttle_ >= 0.99f);
        kb_buttons[static_cast<size_t>(Rr3Button::L2)] = (!precision && kb_brake_ >= 0.99f);
        kb_buttons[static_cast<size_t>(Rr3Button::X)] = (!precision && kb_brake_ >= 0.99f);
    } else {
        kb_throttle_ = target_throttle;
        kb_brake_ = target_brake;
        kb_buttons[static_cast<size_t>(Rr3Button::R2)] = (throttle && !precision);
        kb_buttons[static_cast<size_t>(Rr3Button::L2)] = (brake && !precision);
        kb_buttons[static_cast<size_t>(Rr3Button::X)] = (brake && !precision);
    }
    if (left || right) {
        // Gently decay mouse steering back to zero while keyboard steering keys take over.
        float decay = std::min(1.0f, cfg_.steer_return_rate * dt);
        mouse_steer_ *= (1.0f - decay);
        if (std::fabs(mouse_steer_) < 1e-3f) mouse_steer_ = 0.0f;
    }
    UpdateGamepadRumble(dt);
}

void PcInput::StopAllPadRumble() {
    for (auto& [id, p] : pads_) {
        if (!p.gc) continue;
        if (p.has_rumble && (p.sent_low != 0 || p.sent_high != 0)) {
            SDL_GameControllerRumble(p.gc, 0, 0, 0);
        }
        if (p.has_trigger_rumble && (p.sent_low != 0 || p.sent_high != 0)) {
            SDL_GameControllerRumbleTriggers(p.gc, 0, 0, 0);
        }
        p.sent_low = 0;
        p.sent_high = 0;
    }
    last_rumble_low_ = 0.0f;
    last_rumble_high_ = 0.0f;
}

void PcInput::FireOneShotLocked(RumbleSoundKind kind, float volume) {
    const float v = std::clamp(volume, 0.0f, 1.0f);
    if (v <= 0.03f) return;
    RumbleImpulse imp{};
    switch (kind) {
        case RumbleSoundKind::ImpactHigh:
            imp = {1.00f * v, 0.85f * v, 0.24f, 0.24f};
            break;
        case RumbleSoundKind::ImpactMed:
            imp = {0.72f * v, 0.55f * v, 0.16f, 0.16f};
            break;
        case RumbleSoundKind::ImpactLow:
            imp = {0.46f * v, 0.30f * v, 0.11f, 0.11f};
            break;
        case RumbleSoundKind::GearShift:
            imp = {0.26f * v, 0.18f * v, 0.055f, 0.055f};
            break;
        default:
            return;
    }
    if (rumble_impulses_.size() >= 16) {
        rumble_impulses_.erase(rumble_impulses_.begin());
    }
    rumble_impulses_.push_back(imp);
}

void PcInput::TriggerRumblePulse(float low, float high, float duration_sec) {
    if (duration_sec <= 0.0f) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    RumbleImpulse imp{};
    imp.low = std::clamp(low, 0.0f, 1.0f);
    imp.high = std::clamp(high, 0.0f, 1.0f);
    imp.remaining = std::clamp(duration_sec, 0.01f, 1.5f);
    imp.total = imp.remaining;
    if (rumble_impulses_.size() >= 16) rumble_impulses_.erase(rumble_impulses_.begin());
    rumble_impulses_.push_back(imp);
}

void PcInput::OnFmodChannelGroupCreated(uint64_t group_ptr, const std::string& name) {
    if (!group_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    fmod_group_names_[group_ptr] = ToLowerAsciiStr(name);
    fmod_group_paused_[group_ptr] = false;
}

void PcInput::OnFmodSoundCreated(uint64_t sound_ptr, const std::string& path) {
    if (!sound_ptr) return;
    const RumbleSoundKind kind = ClassifyAudioAsset(path);
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    if (kind != RumbleSoundKind::None) {
        fmod_sound_kinds_[sound_ptr] = kind;
    } else {
        fmod_sound_kinds_.erase(sound_ptr);
    }
}

void PcInput::OnFmodSoundReleased(uint64_t sound_ptr) {
    if (!sound_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    fmod_sound_kinds_.erase(sound_ptr);
}

void PcInput::OnFmodPlaySound(uint64_t sound_ptr, uint64_t channel_ptr, bool paused) {
    if (!channel_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    RumbleSoundKind kind = RumbleSoundKind::None;
    if (auto it = fmod_sound_kinds_.find(sound_ptr); it != fmod_sound_kinds_.end()) {
        kind = it->second;
    }
    FmodChanState st;
    st.kind = kind;
    st.group_ptr = 0;
    st.volume = 1.0f;
    st.paused = paused;
    st.last_touched = sim_clock_sec_;
    fmod_channels_[channel_ptr] = st;
    if (!paused && IsOneShotRumble(kind)) {
        FireOneShotLocked(kind, st.volume);
    }
}

void PcInput::OnFmodChannelSetGroup(uint64_t channel_ptr, uint64_t group_ptr) {
    if (!channel_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    auto it = fmod_channels_.find(channel_ptr);
    if (it == fmod_channels_.end()) return;
    it->second.group_ptr = group_ptr;
    it->second.last_touched = sim_clock_sec_;
    if (auto git = fmod_group_names_.find(group_ptr); git != fmod_group_names_.end()) {
        const std::string& gname = git->second;
        if (gname.find("music") != std::string::npos || gname.find("menu") != std::string::npos) {
            it->second.kind = RumbleSoundKind::None;
        } else if (it->second.kind == RumbleSoundKind::None && gname.find("collision") != std::string::npos) {
            it->second.kind = RumbleSoundKind::ImpactMed;
        }
    }
}

void PcInput::OnFmodChannelSetVolume(uint64_t channel_ptr, float volume) {
    if (!channel_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    auto it = fmod_channels_.find(channel_ptr);
    if (it == fmod_channels_.end()) return;
    it->second.volume = std::clamp(volume, 0.0f, 1.0f);
    it->second.last_touched = sim_clock_sec_;
}

void PcInput::OnFmodChannelSetPaused(uint64_t channel_ptr, bool paused) {
    if (!channel_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    auto it = fmod_channels_.find(channel_ptr);
    if (it == fmod_channels_.end()) return;
    const bool was_paused = it->second.paused;
    it->second.paused = paused;
    it->second.last_touched = sim_clock_sec_;
    if (was_paused && !paused && IsOneShotRumble(it->second.kind)) {
        FireOneShotLocked(it->second.kind, it->second.volume);
    }
}

void PcInput::OnFmodChannelStopped(uint64_t channel_ptr) {
    if (!channel_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    fmod_channels_.erase(channel_ptr);
}

void PcInput::OnFmodChannelGroupPaused(uint64_t group_ptr, bool paused) {
    if (!group_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    fmod_group_paused_[group_ptr] = paused;
}

void PcInput::OnFmodChannelGroupStopped(uint64_t group_ptr) {
    if (!group_ptr) return;
    std::lock_guard<std::mutex> lk(fmod_mtx_);
    for (auto it = fmod_channels_.begin(); it != fmod_channels_.end();) {
        if (it->second.group_ptr == group_ptr) it = fmod_channels_.erase(it);
        else ++it;
    }
}

void PcInput::UpdateGamepadRumble(float dt) {
    float raw_low = 0.0f;
    float raw_high = 0.0f;
    {
        std::lock_guard<std::mutex> lk(fmod_mtx_);
        sim_clock_sec_ += static_cast<double>(dt);

        // 1. Decay active one-shot collision / gear-shift impulses
        for (auto it = rumble_impulses_.begin(); it != rumble_impulses_.end();) {
            const float env = (it->total > 1e-4f) ? std::clamp(it->remaining / it->total, 0.0f, 1.0f) : 0.0f;
            raw_low = std::max(raw_low, it->low * env);
            raw_high = std::max(raw_high, it->high * env);
            it->remaining -= dt;
            if (it->remaining <= 0.0f) it = rumble_impulses_.erase(it);
            else ++it;
        }

        // 2. Mix continuous surface / curb / scrape / skid channels (auto-expire stale handles after 0.65s)
        for (auto it = fmod_channels_.begin(); it != fmod_channels_.end();) {
            const auto& st = it->second;
            const double age = sim_clock_sec_ - st.last_touched;
            if (age > 0.65) {
                it = fmod_channels_.erase(it);
                continue;
            }
            ++it;
            if (st.paused || st.kind == RumbleSoundKind::None || IsOneShotRumble(st.kind)) continue;
            if (st.group_ptr != 0) {
                auto git = fmod_group_paused_.find(st.group_ptr);
                if (git != fmod_group_paused_.end() && git->second) continue;
            }
            const float vol = st.volume;
            if (vol <= 0.04f) continue;
            switch (st.kind) {
                case RumbleSoundKind::Curb:
                    raw_low = std::max(raw_low, 0.44f * vol);
                    raw_high = std::max(raw_high, 0.72f * vol);
                    break;
                case RumbleSoundKind::OffTrackRough:
                    raw_low = std::max(raw_low, 0.58f * vol);
                    raw_high = std::max(raw_high, 0.36f * vol);
                    break;
                case RumbleSoundKind::OffTrackGrass:
                    raw_low = std::max(raw_low, 0.36f * vol);
                    raw_high = std::max(raw_high, 0.24f * vol);
                    break;
                case RumbleSoundKind::Scrape:
                    raw_low = std::max(raw_low, 0.30f * vol);
                    raw_high = std::max(raw_high, 0.76f * vol);
                    break;
                case RumbleSoundKind::Skid:
                    raw_low = std::max(raw_low, 0.14f * vol);
                    raw_high = std::max(raw_high, 0.34f * vol);
                    break;
                default:
                    break;
            }
        }
    }

    const float master = cfg_.gamepad_rumble ? std::clamp(cfg_.gamepad_rumble_strength, 0.0f, 1.0f) : 0.0f;
    const float out_low = std::clamp(raw_low * master, 0.0f, 1.0f);
    const float out_high = std::clamp(raw_high * master, 0.0f, 1.0f);
    last_rumble_low_ = out_low;
    last_rumble_high_ = out_high;

    const uint16_t lo_u16 = static_cast<uint16_t>(std::lround(out_low * 65535.0f));
    const uint16_t hi_u16 = static_cast<uint16_t>(std::lround(out_high * 65535.0f));
    for (auto& [id, p] : pads_) {
        if (!p.gc || !p.has_rumble) continue;
        const bool silent = (lo_u16 == 0 && hi_u16 == 0);
        const bool was_silent = (p.sent_low == 0 && p.sent_high == 0);
        if (silent && was_silent) continue;
        const bool changed = std::abs(static_cast<int>(lo_u16) - static_cast<int>(p.sent_low)) > 1200 ||
                             std::abs(static_cast<int>(hi_u16) - static_cast<int>(p.sent_high)) > 1200 ||
                             silent != was_silent;
        const bool refresh_due = !silent && (sim_clock_sec_ - p.last_rumble_send) >= 0.075;
        if (!changed && !refresh_due) continue;

        SDL_GameControllerRumble(p.gc, lo_u16, hi_u16, silent ? 0u : 140u);
        if (p.has_trigger_rumble) {
            const uint16_t trig = static_cast<uint16_t>(hi_u16 / 2);
            SDL_GameControllerRumbleTriggers(p.gc, trig, trig, silent ? 0u : 140u);
        }
        p.sent_low = lo_u16;
        p.sent_high = hi_u16;
        p.last_rumble_send = sim_clock_sec_;
    }
}

void PcInput::InstallFmodRumbleHooks(CpuRuntime& cpu, ElfLoader& loader, const LoadedModule* mod_fmod) {
    if (!mod_fmod) return;
    auto find_fmod = [&](const char* sym) -> uint64_t {
        auto it = mod_fmod->exports.find(sym);
        return (it != mod_fmod->exports.end()) ? it->second : 0ULL;
    };

    const uint64_t real_create_sound = find_fmod("_ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE");
    const uint64_t real_create_group = find_fmod("_ZN4FMOD6System18createChannelGroupEPKcPPNS_12ChannelGroupE");
    const uint64_t real_play_sound   = find_fmod("_ZN4FMOD6System9playSoundE17FMOD_CHANNELINDEXPNS_5SoundEbPPNS_7ChannelE");
    const uint64_t real_sound_rel    = find_fmod("_ZN4FMOD5Sound7releaseEv");
    const uint64_t real_ch_set_grp   = find_fmod("_ZN4FMOD7Channel15setChannelGroupEPNS_12ChannelGroupE");
    const uint64_t real_ch_set_vol   = find_fmod("_ZN4FMOD7Channel9setVolumeEf");
    const uint64_t real_ch_set_pause = find_fmod("_ZN4FMOD7Channel9setPausedEb");
    const uint64_t real_ch_stop      = find_fmod("_ZN4FMOD7Channel4stopEv");
    const uint64_t real_grp_pause    = find_fmod("_ZN4FMOD12ChannelGroup9setPausedEb");
    const uint64_t real_grp_stop     = find_fmod("_ZN4FMOD12ChannelGroup4stopEv");

    struct HookGuard {
        bool entered = false;
        HookGuard() {
            if (!tls_in_fmod_hook) {
                tls_in_fmod_hook = true;
                entered = true;
            }
        }
        ~HookGuard() {
            if (entered) tls_in_fmod_hook = false;
        }
    };

    if (real_create_sound) {
        loader.RegisterHostAddress(
            "_ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE",
            cpu.AllocateSvcStub("FMOD::System::createSound", [this, &cpu, real_create_sound](CpuContext& c) {
                auto a = c.Args();
                const uint64_t sys = a.NextPtr();
                const uint64_t name_or_data = a.NextPtr();
                const uint32_t mode = a.NextU32();
                const uint64_t exinfo = a.NextPtr();
                const uint64_t out_sound = a.NextPtr();

                std::string path;
                if (name_or_data && !(mode & (kFmodModeOpenMemory | kFmodModeOpenMemoryPoint | kFmodModeOpenUser))) {
                    path = reinterpret_cast<const char*>(static_cast<uintptr_t>(name_or_data));
                } else {
                    path = BionicRuntime::LastOpenedAudioPath();
                }

                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_create_sound, {
                    GuestCallArg::Ptr(sys),
                    GuestCallArg::Ptr(name_or_data),
                    GuestCallArg::U32(mode),
                    GuestCallArg::Ptr(exinfo),
                    GuestCallArg::Ptr(out_sound),
                });
                if (g.entered && static_cast<uint32_t>(res) == 0 && out_sound) {
                    OnFmodSoundCreated(cpu.ReadGuestPtr(out_sound), path);
                }
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_create_group) {
        loader.RegisterHostAddress(
            "_ZN4FMOD6System18createChannelGroupEPKcPPNS_12ChannelGroupE",
            cpu.AllocateSvcStub("FMOD::System::createChannelGroup", [this, &cpu, real_create_group](CpuContext& c) {
                auto a = c.Args();
                const uint64_t sys = a.NextPtr();
                const uint64_t name_ptr = a.NextPtr();
                const uint64_t out_grp = a.NextPtr();
                std::string name = name_ptr ? std::string(reinterpret_cast<const char*>(static_cast<uintptr_t>(name_ptr))) : std::string();

                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_create_group, {
                    GuestCallArg::Ptr(sys),
                    GuestCallArg::Ptr(name_ptr),
                    GuestCallArg::Ptr(out_grp),
                });
                if (g.entered && static_cast<uint32_t>(res) == 0 && out_grp) {
                    OnFmodChannelGroupCreated(cpu.ReadGuestPtr(out_grp), name);
                }
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_play_sound) {
        loader.RegisterHostAddress(
            "_ZN4FMOD6System9playSoundE17FMOD_CHANNELINDEXPNS_5SoundEbPPNS_7ChannelE",
            cpu.AllocateSvcStub("FMOD::System::playSound", [this, &cpu, real_play_sound](CpuContext& c) {
                auto a = c.Args();
                const uint64_t sys = a.NextPtr();
                const int32_t ch_idx = static_cast<int32_t>(a.NextU32());
                const uint64_t sound = a.NextPtr();
                const uint32_t paused = a.NextU32();
                const uint64_t out_ch = a.NextPtr();

                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_play_sound, {
                    GuestCallArg::Ptr(sys),
                    GuestCallArg::I32(ch_idx),
                    GuestCallArg::Ptr(sound),
                    GuestCallArg::U32(paused),
                    GuestCallArg::Ptr(out_ch),
                });
                if (g.entered && static_cast<uint32_t>(res) == 0 && out_ch) {
                    OnFmodPlaySound(sound, cpu.ReadGuestPtr(out_ch), (paused & 1u) != 0);
                }
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_sound_rel) {
        loader.RegisterHostAddress(
            "_ZN4FMOD5Sound7releaseEv",
            cpu.AllocateSvcStub("FMOD::Sound::release", [this, &cpu, real_sound_rel](CpuContext& c) {
                const uint64_t snd = c.Args().NextPtr();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_sound_rel, {GuestCallArg::Ptr(snd)});
                if (g.entered) OnFmodSoundReleased(snd);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_ch_set_grp) {
        loader.RegisterHostAddress(
            "_ZN4FMOD7Channel15setChannelGroupEPNS_12ChannelGroupE",
            cpu.AllocateSvcStub("FMOD::Channel::setChannelGroup", [this, &cpu, real_ch_set_grp](CpuContext& c) {
                auto a = c.Args();
                const uint64_t ch = a.NextPtr();
                const uint64_t grp = a.NextPtr();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_ch_set_grp, {GuestCallArg::Ptr(ch), GuestCallArg::Ptr(grp)});
                if (g.entered && static_cast<uint32_t>(res) == 0) OnFmodChannelSetGroup(ch, grp);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_ch_set_vol) {
        loader.RegisterHostAddress(
            "_ZN4FMOD7Channel9setVolumeEf",
            cpu.AllocateSvcStub("FMOD::Channel::setVolume", [this, &cpu, real_ch_set_vol](CpuContext& c) {
                auto a = c.Args();
                const uint64_t ch = a.NextPtr();
                const float vol = a.NextF32();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_ch_set_vol, {GuestCallArg::Ptr(ch), GuestCallArg::F32(vol)});
                if (g.entered && static_cast<uint32_t>(res) == 0) OnFmodChannelSetVolume(ch, vol);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_ch_set_pause) {
        loader.RegisterHostAddress(
            "_ZN4FMOD7Channel9setPausedEb",
            cpu.AllocateSvcStub("FMOD::Channel::setPaused", [this, &cpu, real_ch_set_pause](CpuContext& c) {
                auto a = c.Args();
                const uint64_t ch = a.NextPtr();
                const uint32_t paused = a.NextU32();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_ch_set_pause, {GuestCallArg::Ptr(ch), GuestCallArg::U32(paused)});
                if (g.entered && static_cast<uint32_t>(res) == 0) OnFmodChannelSetPaused(ch, (paused & 1u) != 0);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_ch_stop) {
        loader.RegisterHostAddress(
            "_ZN4FMOD7Channel4stopEv",
            cpu.AllocateSvcStub("FMOD::Channel::stop", [this, &cpu, real_ch_stop](CpuContext& c) {
                const uint64_t ch = c.Args().NextPtr();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_ch_stop, {GuestCallArg::Ptr(ch)});
                if (g.entered) OnFmodChannelStopped(ch);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_grp_pause) {
        loader.RegisterHostAddress(
            "_ZN4FMOD12ChannelGroup9setPausedEb",
            cpu.AllocateSvcStub("FMOD::ChannelGroup::setPaused", [this, &cpu, real_grp_pause](CpuContext& c) {
                auto a = c.Args();
                const uint64_t grp = a.NextPtr();
                const uint32_t paused = a.NextU32();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_grp_pause, {GuestCallArg::Ptr(grp), GuestCallArg::U32(paused)});
                if (g.entered && static_cast<uint32_t>(res) == 0) OnFmodChannelGroupPaused(grp, (paused & 1u) != 0);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }

    if (real_grp_stop) {
        loader.RegisterHostAddress(
            "_ZN4FMOD12ChannelGroup4stopEv",
            cpu.AllocateSvcStub("FMOD::ChannelGroup::stop", [this, &cpu, real_grp_stop](CpuContext& c) {
                const uint64_t grp = c.Args().NextPtr();
                HookGuard g;
                const uint64_t res = cpu.CallGuestTyped(real_grp_stop, {GuestCallArg::Ptr(grp)});
                if (g.entered) OnFmodChannelGroupStopped(grp);
                c.SetW(0, static_cast<uint32_t>(res));
            }));
    }
}

void PcInput::DispatchToGuest(CpuRuntime& cpu, ElfLoader& loader, FakeJvm& jvm, uint64_t main_activity_handle) {
    const uint64_t env_ptr = jvm.GetJniEnvGuestPtr();
    const uint64_t cm_cls = jvm.FindClassHandle("com/firemint/realracing/ControllerManager");
    const uint64_t fn_conn = loader.FindExport("Java_com_firemint_realracing_ControllerManager_ControllerConnectedJNI");
    const uint64_t fn_disc = loader.FindExport("Java_com_firemint_realracing_ControllerManager_ControllerDisconnectedJNI");
    const uint64_t fn_axis = loader.FindExport("Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI");
    const uint64_t fn_btn  = loader.FindExport("Java_com_firemint_realracing_ControllerManager_SetButtonValueJNI");
    const uint64_t fn_kdown = loader.FindExport("Java_com_firemint_realracing_MainActivity_onKeyPressed");
    const uint64_t fn_kup   = loader.FindExport("Java_com_firemint_realracing_MainActivity_onKeyReleased");

    // Announce the virtual keyboard controller once when a driving key is first pressed,
    // and keep it connected for the rest of the session so mouse activity never spams
    // controller disconnect/reconnect notifications.
    const bool kb_active = HasAnyKeyboardDriveInput();
    if (!kb_announced_ && kb_active && fn_conn && cm_cls) {
        uint64_t jname = jvm.NewStringUtf("PC Keyboard Controller");
        uint64_t jdesc = jvm.NewStringUtf("pc-keyboard-virtual-0001");
        cpu.CallGuest(fn_conn, {
            env_ptr, cm_cls, jname, jdesc,
            static_cast<uint64_t>(kKeyboardDeviceId),
            static_cast<uint64_t>(kFullControllerFlags)
        });
        kb_announced_ = true;
    }

    // 2. Dispatch keyboard / mouse-steer analog axes & buttons on change
    if (kb_announced_ && fn_axis && cm_cls) {
        std::array<float, static_cast<size_t>(Rr3Axis::Count)> cur{};
        cur[static_cast<size_t>(Rr3Axis::LThumbX)] = EffectiveSteer();
        cur[static_cast<size_t>(Rr3Axis::LTrigger)] = kb_brake_;
        cur[static_cast<size_t>(Rr3Axis::RTrigger)] = kb_throttle_;
        for (size_t i = 0; i < cur.size(); ++i) {
            if (std::fabs(cur[i] - kb_prev_axes[i]) > 1e-4f) {
                cpu.CallGuestTyped(fn_axis, {
                    GuestCallArg::Ptr(env_ptr),
                    GuestCallArg::Ptr(cm_cls),
                    GuestCallArg::I32(kKeyboardDeviceId),
                    GuestCallArg::F32(cur[i]),
                    GuestCallArg::I32(static_cast<int32_t>(i))
                });
                kb_prev_axes[i] = cur[i];
            }
        }
    }
    if (kb_announced_ && fn_btn && cm_cls) {
        // ControllerManager.java:87: SetButtonValueJNI(int deviceId, boolean pressed, int buttonOrdinal)
        for (size_t i = 0; i < kb_buttons.size(); ++i) {
            if (kb_buttons[i] != kb_prev_buttons[i]) {
                cpu.CallGuest(fn_btn, {
                    env_ptr, cm_cls,
                    static_cast<uint64_t>(kKeyboardDeviceId),
                    kb_buttons[i] ? 1ULL : 0ULL,
                    static_cast<uint64_t>(i)
                });
                kb_prev_buttons[i] = kb_buttons[i];
            }
        }
    }

    // 3. Dispatch disconnected physical gamepads
    if (fn_disc && cm_cls) {
        for (int32_t dev_id : pending_disconnects_) {
            cpu.CallGuest(fn_disc, {env_ptr, cm_cls, static_cast<uint64_t>(dev_id)});
        }
    }
    pending_disconnects_.clear();

    // 4. Announce and dispatch physical gamepads
    for (auto& [inst_id, pad] : pads_) {
        if (!pad.announced && fn_conn && cm_cls) {
            uint64_t jname = jvm.NewStringUtf(pad.name);
            uint64_t jdesc = jvm.NewStringUtf(pad.guid);
            cpu.CallGuest(fn_conn, {
                env_ptr, cm_cls, jname, jdesc,
                static_cast<uint64_t>(pad.device_id),
                static_cast<uint64_t>(kFullControllerFlags)
            });
            pad.announced = true;
        }
        if (fn_axis && cm_cls) {
            for (size_t i = 0; i < pad.axes.size(); ++i) {
                if (std::fabs(pad.axes[i] - pad.prev_axes[i]) > 1e-4f) {
                    cpu.CallGuestTyped(fn_axis, {
                        GuestCallArg::Ptr(env_ptr),
                        GuestCallArg::Ptr(cm_cls),
                        GuestCallArg::I32(pad.device_id),
                        GuestCallArg::F32(pad.axes[i]),
                        GuestCallArg::I32(static_cast<int32_t>(i))
                    });
                    pad.prev_axes[i] = pad.axes[i];
                }
            }
        }
        if (fn_btn && cm_cls) {
            // ControllerManager.java:87: SetButtonValueJNI(int deviceId, boolean pressed, int buttonOrdinal)
            for (size_t i = 0; i < pad.buttons.size(); ++i) {
                if (pad.buttons[i] != pad.prev_buttons[i]) {
                    cpu.CallGuest(fn_btn, {
                        env_ptr, cm_cls,
                        static_cast<uint64_t>(pad.device_id),
                        pad.buttons[i] ? 1ULL : 0ULL,
                        static_cast<uint64_t>(i)
                    });
                    pad.prev_buttons[i] = pad.buttons[i];
                }
            }
        }
    }

    // 4b. Announce and dispatch physical racing wheels
    for (auto& [inst_id, wh] : wheels_) {
        if (!wh.announced && fn_conn && cm_cls) {
            uint64_t jname = jvm.NewStringUtf(wh.name);
            uint64_t jdesc = jvm.NewStringUtf(wh.guid);
            cpu.CallGuest(fn_conn, {
                env_ptr, cm_cls, jname, jdesc,
                static_cast<uint64_t>(wh.device_id),
                static_cast<uint64_t>(kFullControllerFlags)
            });
            wh.announced = true;
        }
        if (fn_axis && cm_cls) {
            for (size_t i = 0; i < wh.axes.size(); ++i) {
                if (std::fabs(wh.axes[i] - wh.prev_axes[i]) > 1e-4f) {
                    cpu.CallGuestTyped(fn_axis, {
                        GuestCallArg::Ptr(env_ptr),
                        GuestCallArg::Ptr(cm_cls),
                        GuestCallArg::I32(wh.device_id),
                        GuestCallArg::F32(wh.axes[i]),
                        GuestCallArg::I32(static_cast<int32_t>(i))
                    });
                    wh.prev_axes[i] = wh.axes[i];
                }
            }
        }
        if (fn_btn && cm_cls) {
            for (size_t i = 0; i < wh.buttons.size(); ++i) {
                if (wh.buttons[i] != wh.prev_buttons[i]) {
                    cpu.CallGuest(fn_btn, {
                        env_ptr, cm_cls,
                        static_cast<uint64_t>(wh.device_id),
                        wh.buttons[i] ? 1ULL : 0ULL,
                        static_cast<uint64_t>(i)
                    });
                    wh.prev_buttons[i] = wh.buttons[i];
                }
            }
        }
    }

    // 5. Dispatch Android keycodes (e.g. Back = 4)
    for (auto [kc, down] : pending_android_keys_) {
        uint64_t fn = down ? fn_kdown : fn_kup;
        if (fn && main_activity_handle) {
            cpu.CallGuest(fn, {env_ptr, main_activity_handle, static_cast<uint64_t>(kc)});
        }
    }
    pending_android_keys_.clear();
}
