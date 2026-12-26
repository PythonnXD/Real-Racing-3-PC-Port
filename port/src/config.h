#pragma once

#include <filesystem>
#include <string>

inline constexpr const char* kPortVersion = "1.6.0";
inline constexpr const char* kGithubRepoSlug = "PythonnXD/Real-Racing-3-PC-Port";
inline constexpr const char* kDonationUrl = "https://buymeacoffee.com/paithon_xd";

enum class WindowMode {
    Windowed,
    Borderless,
    Fullscreen,
};

enum class QualityPreset {
    Low,
    Medium,
    High,
    Ultra,
};

enum class ScalingFilter {
    Bilinear,
    Bicubic,
    Lanczos,
    Fsr,
    Nearest,
};

enum class TonemapMode {
    Off,
    Aces,
    Filmic,
};

enum class AntiAliasingMode {
    Off,
    Fxaa,
    Smaa,
};

enum class TextureUpscaleMode {
    Off,
    Sharpen,
    Crisp2x,
    Smooth2x,
    Xbr2x,
};

enum class ResourceUsageLevel {
    Low,
    Medium,
    High,
    VeryHigh,
};

struct WindowGeometry {
    int x = 0;
    int y = 0;
    int w = 1280;
    int h = 720;
};

struct PcConfig {
    int width = 0;  // 0 = auto-detect best fit inside monitor usable bounds
    int height = 0; // 0 = auto-detect best fit inside monitor usable bounds
    WindowMode window_mode = WindowMode::Windowed;
    bool fullscreen = false; // legacy alias (honored when window_mode is not set)
    bool borderless = false; // legacy alias (honored when window_mode is not set)
    float render_scale = 1.0f;
    int anisotropy = 16;
    int msaa_samples = 0;
    bool vsync = true;
    int fps_cap = 0; // 0 = uncapped / monitor vsync
    bool unlock_menu_fps = true;
    bool show_fps_overlay = false;
    QualityPreset quality_preset = QualityPreset::Ultra;
    bool high_quality_preset = true; // legacy alias (true -> Ultra, false -> High)
    bool extended_draw_distance = false;
    int camera_fov = 90; // 70..150 horizontal FOV scale (90 = game default)
    bool fxaa = false; // legacy alias (synced with aa_mode == AntiAliasingMode::Fxaa)
    AntiAliasingMode aa_mode = AntiAliasingMode::Off;
    ScalingFilter scaling_filter = ScalingFilter::Bilinear;
    TextureUpscaleMode texture_upscale = TextureUpscaleMode::Off;
    float sharpen = 0.0f; // 0.0..1.0 CAS/RCAS sharpening strength
    float gamma = 1.0f;   // 0.50..1.80 display gamma (>1 brightens midtones)
    float contrast = 1.0f; // 0.50..1.50 display contrast
    float vibrance = 0.0f; // -0.50..1.00 adaptive color vibrance
    TonemapMode tonemap = TonemapMode::Off;
    bool verbose_logs = false;
    bool android_tv_mode = false;
    float steer_ramp_rate = 4.5f;
    float steer_return_rate = 7.0f;
    bool smooth_pedals = false;
    bool show_input_telemetry = false;
    bool mouse_wheel_scroll = true;
    bool mouse_steering = false;
    float mouse_steer_sensitivity = 1.0f;
    float gamepad_deadzone = 0.12f;
    float gamepad_sensitivity = 1.0f;
    bool gamepad_rumble = true;
    float gamepad_rumble_strength = 0.80f;
    std::string pad_throttle = "RT";
    std::string pad_throttle_2 = "A";
    std::string pad_brake = "LT";
    std::string pad_brake_2 = "X";
    std::string pad_camera = "Y";
    std::string pad_camera_2 = "LB";
    std::string pad_rear_view = "B";
    std::string pad_rear_view_2 = "RB";
    std::string pad_pause = "Start";
    bool wheel_enabled = false;
    int wheel_steer_axis = 0;
    int wheel_throttle_axis = 1;
    int wheel_brake_axis = 2;
    bool wheel_invert_pedals = true;
    bool wheel_combined_pedals = false;
    float wheel_deadzone = 0.03f;
    float wheel_linearity = 1.0f;
    std::string key_throttle = "W";
    std::string key_throttle_2 = "Up";
    std::string key_brake = "S";
    std::string key_brake_2 = "Space";
    std::string key_left = "A";
    std::string key_left_2 = "Left";
    std::string key_right = "D";
    std::string key_right_2 = "Right";
    std::string key_camera = "C";
    std::string key_camera_2;
    std::string key_rear_view = "V";
    std::string key_rear_view_2;
    std::string key_confirm = "Return";
    std::string key_back = "Escape";
    std::string key_pause = "Escape";
    std::string key_pause_2 = "P";
    // Paths (empty = auto-resolved portably relative to executable / dev workspace)
    std::string active_version; // Optional version profile folder under <base>/versions/<active_version>/
    std::string apk_path;
    std::string readonly_files_dir;
    std::string userdata_dir;
    std::string work_bins_dir;
    // Updater & network settings
    bool auto_check_updates = true;
    bool auto_install_updates = false;
    std::string skipped_update_version;
    bool online_mode = false;
    // Discord Rich Presence
    bool discord_rpc = true;
    std::string discord_app_id;
    // Launcher appearance
    std::string ui_theme;
    std::string ui_lang;
};

WindowMode ParseWindowMode(const std::string& val, WindowMode fallback = WindowMode::Windowed);
const char* WindowModeToString(WindowMode mode);

QualityPreset ParseQualityPreset(const std::string& val, QualityPreset fallback = QualityPreset::Ultra);
const char* QualityPresetToString(QualityPreset preset);
const char* QualityPresetToDisplayName(QualityPreset preset);
const char* QualityPresetToAndroidStem(QualityPreset preset);

ScalingFilter ParseScalingFilter(const std::string& val, ScalingFilter fallback = ScalingFilter::Bilinear);
const char* ScalingFilterToString(ScalingFilter filter);
const char* ScalingFilterToDisplayName(ScalingFilter filter);

TonemapMode ParseTonemapMode(const std::string& val, TonemapMode fallback = TonemapMode::Off);
const char* TonemapModeToString(TonemapMode mode);

AntiAliasingMode ParseAntiAliasingMode(const std::string& val, AntiAliasingMode fallback = AntiAliasingMode::Off);
const char* AntiAliasingModeToString(AntiAliasingMode mode);
const char* AntiAliasingModeToDisplayName(AntiAliasingMode mode);

TextureUpscaleMode ParseTextureUpscaleMode(const std::string& val, TextureUpscaleMode fallback = TextureUpscaleMode::Off);
const char* TextureUpscaleModeToString(TextureUpscaleMode mode);
const char* TextureUpscaleModeToDisplayName(TextureUpscaleMode mode);

int EstimateGraphicsResourceScore(const PcConfig& cfg);
ResourceUsageLevel EstimateGraphicsResourceUsage(const PcConfig& cfg);
const char* ResourceUsageLevelToDisplayName(ResourceUsageLevel level);

// Global lock-free verbose logging flag shared across all runtime subsystems.
void SetVerboseLogging(bool enabled);
bool IsVerboseLogging();

// Portable path resolution (works in both standalone release folder and dev port/build/ tree).
std::string PathToUtf8(const std::filesystem::path& p);
std::filesystem::path Utf8ToPath(const std::string& utf8);
std::filesystem::path GetExecutableDir();
std::filesystem::path GetPortBaseDir();
std::filesystem::path ResolveDefaultConfigPath();
void ApplyPortableDefaultPaths(PcConfig& cfg);

// Computes safe client-area geometry so the window (including titlebar & frame borders in Windowed mode)
// never overflows the monitor bounds.
WindowGeometry ComputeSafeWindowGeometry(WindowMode mode,
                                         int req_w, int req_h,
                                         int display_x, int display_y, int display_w, int display_h,
                                         int usable_x, int usable_y, int usable_w, int usable_h,
                                         int border_top, int border_left, int border_bottom, int border_right);

PcConfig LoadConfig(const std::filesystem::path& path);
bool SaveConfig(const std::filesystem::path& path, const PcConfig& cfg);
void SaveDefaultConfigIfMissing(const std::filesystem::path& path, const PcConfig& cfg);
