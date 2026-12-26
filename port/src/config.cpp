#include "config.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>

namespace {

std::atomic<bool> g_verbose_logging{false};

std::string Trim(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ParseBool(const std::string& v) {
    std::string low = ToLower(v);
    return low == "1" || low == "true" || low == "yes" || low == "on";
}

bool IsDevBuildDir(const std::filesystem::path& exe_dir) {
    std::error_code ec;
    return std::filesystem::exists(exe_dir / ".." / "CMakeLists.txt", ec);
}

std::filesystem::path ResolveBaseDir() {
    auto exe_dir = GetExecutableDir();
    if (IsDevBuildDir(exe_dir)) {
        return (exe_dir / "..").lexically_normal();
    }
    return exe_dir;
}

} // namespace

void SetVerboseLogging(bool enabled) {
    g_verbose_logging.store(enabled, std::memory_order_relaxed);
}

bool IsVerboseLogging() {
    return g_verbose_logging.load(std::memory_order_relaxed);
}

std::string PathToUtf8(const std::filesystem::path& p) {
    const std::wstring& w = p.native();
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::filesystem::path Utf8ToPath(const std::string& utf8) {
    if (utf8.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        // Fallback for legacy CP_ACP paths written by older config files.
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, flags, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return std::filesystem::path(std::move(w));
}

std::filesystem::path GetExecutableDir() {
    wchar_t buf[32768]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return std::filesystem::path(buf).parent_path().lexically_normal();
    }
    std::error_code ec;
    return std::filesystem::current_path(ec);
}

std::filesystem::path GetPortBaseDir() {
    return ResolveBaseDir();
}

std::filesystem::path ResolveDefaultConfigPath() {
    auto exe_dir = GetExecutableDir();
    std::error_code ec;
    auto local_ini = exe_dir / "rr3_pc.ini";
    if (std::filesystem::exists(local_ini, ec)) {
        return local_ini;
    }
    if (IsDevBuildDir(exe_dir)) {
        return (exe_dir / ".." / "rr3_pc.ini").lexically_normal();
    }
    return local_ini;
}

void ApplyPortableDefaultPaths(PcConfig& cfg) {
    const auto base_dir = ResolveBaseDir();
    std::error_code ec;

    auto resolve_bins = [&](const std::filesystem::path& root) -> std::filesystem::path {
        const auto p64 = (root / "work_bins" / "lib" / "arm64-v8a").lexically_normal();
        const auto p32 = (root / "work_bins" / "lib" / "armeabi-v7a").lexically_normal();
        if (std::filesystem::is_regular_file(p64 / "libRealRacing3.so", ec)) return p64;
        if (std::filesystem::is_regular_file(p32 / "libRealRacing3.so", ec)) return p32;
        return p64;
    };

    if (!cfg.active_version.empty()) {
        // Guard against unsafe path traversal in active_version
        bool safe = (cfg.active_version != "." && cfg.active_version != "..");
        for (char c : cfg.active_version) {
            if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
                c == '"' || c == '<' || c == '>' || c == '|') {
                safe = false;
                break;
            }
        }
        if (safe) {
            const auto ver_root = (base_dir / "versions" / Utf8ToPath(cfg.active_version)).lexically_normal();
            cfg.userdata_dir = PathToUtf8((ver_root / "userdata").lexically_normal());
            cfg.work_bins_dir = PathToUtf8(resolve_bins(ver_root));
        } else {
            cfg.active_version.clear();
        }
    }

    if (cfg.userdata_dir.empty()) {
        cfg.userdata_dir = PathToUtf8((base_dir / "userdata").lexically_normal());
    }
    if (cfg.work_bins_dir.empty()) {
        cfg.work_bins_dir = PathToUtf8(resolve_bins(base_dir));
    }
    // Only auto-discover legacy root data/APK paths when no versioned profile is active.
    if (!cfg.active_version.empty()) {
        return;
    }
    if (cfg.readonly_files_dir.empty()) {
        const std::filesystem::path candidates[] = {
            base_dir / "com.ea.games.r3_row" / "files",
            base_dir / "game_data" / "files",
            base_dir / ".." / "com.ea.games.r3_row" / "files",
        };
        for (const auto& c : candidates) {
            if (std::filesystem::is_directory(c / ".depot", ec)) {
                cfg.readonly_files_dir = PathToUtf8(c.lexically_normal());
                break;
            }
        }
        if (cfg.readonly_files_dir.empty()) {
            cfg.readonly_files_dir = PathToUtf8((base_dir / "com.ea.games.r3_row" / "files").lexically_normal());
        }
    }
    if (cfg.apk_path.empty()) {
        const std::filesystem::path apk_candidates[] = {
            base_dir / "RR3 14.0.1.apk",
            base_dir / ".." / "RR3 14.0.1.apk",
            Utf8ToPath(cfg.readonly_files_dir).parent_path().parent_path() / "RR3 14.0.1.apk",
        };
        for (const auto& c : apk_candidates) {
            if (std::filesystem::is_regular_file(c, ec)) {
                cfg.apk_path = PathToUtf8(c.lexically_normal());
                break;
            }
        }
        // Fallback: auto-detect any RR3 *.apk (e.g. "RR3 v14.0.1_row.apk") in base/parent/data root.
        if (cfg.apk_path.empty()) {
            const std::filesystem::path search_dirs[] = {
                base_dir,
                base_dir / "..",
                Utf8ToPath(cfg.readonly_files_dir).parent_path().parent_path(),
            };
            std::filesystem::path first_apk;
            std::filesystem::path rr3_apk;
            for (const auto& dir : search_dirs) {
                ec.clear();
                if (!std::filesystem::is_directory(dir, ec)) continue;
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    std::string ext = ToLower(PathToUtf8(entry.path().extension()));
                    if (ext != ".apk") continue;
                    std::string name = ToLower(PathToUtf8(entry.path().filename()));
                    if (name.find("rr3") != std::string::npos ||
                        name.find("r3_row") != std::string::npos ||
                        name.find("realracing") != std::string::npos) {
                        rr3_apk = entry.path().lexically_normal();
                        break;
                    }
                    if (first_apk.empty()) {
                        first_apk = entry.path().lexically_normal();
                    }
                }
                if (!rr3_apk.empty()) break;
            }
            if (!rr3_apk.empty()) {
                cfg.apk_path = PathToUtf8(rr3_apk);
            } else if (!first_apk.empty()) {
                cfg.apk_path = PathToUtf8(first_apk);
            }
        }
    }
}

WindowMode ParseWindowMode(const std::string& val, WindowMode fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "windowed" || low == "window") return WindowMode::Windowed;
    if (low == "borderless" || low == "borderless_windowed" || low == "borderless-windowed") return WindowMode::Borderless;
    if (low == "fullscreen" || low == "full" || low == "exclusive") return WindowMode::Fullscreen;
    return fallback;
}

const char* WindowModeToString(WindowMode mode) {
    switch (mode) {
        case WindowMode::Windowed:   return "windowed";
        case WindowMode::Borderless: return "borderless";
        case WindowMode::Fullscreen: return "fullscreen";
    }
    return "windowed";
}

QualityPreset ParseQualityPreset(const std::string& val, QualityPreset fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "low" || low == "androidlow") return QualityPreset::Low;
    if (low == "medium" || low == "med" || low == "mid" || low == "androidmid") return QualityPreset::Medium;
    if (low == "high" || low == "androidhigh") return QualityPreset::High;
    if (low == "ultra" || low == "xtrahigh" || low == "extrahigh" || low == "max" || low == "androidxtrahigh") {
        return QualityPreset::Ultra;
    }
    return fallback;
}

const char* QualityPresetToString(QualityPreset preset) {
    switch (preset) {
        case QualityPreset::Low:    return "low";
        case QualityPreset::Medium: return "medium";
        case QualityPreset::High:   return "high";
        case QualityPreset::Ultra:  return "ultra";
    }
    return "ultra";
}

const char* QualityPresetToDisplayName(QualityPreset preset) {
    switch (preset) {
        case QualityPreset::Low:    return "Low";
        case QualityPreset::Medium: return "Medium";
        case QualityPreset::High:   return "High";
        case QualityPreset::Ultra:  return "Ultra";
    }
    return "Ultra";
}

const char* QualityPresetToAndroidStem(QualityPreset preset) {
    switch (preset) {
        case QualityPreset::Low:    return "AndroidLow";
        case QualityPreset::Medium: return "AndroidMid";
        case QualityPreset::High:   return "AndroidHigh";
        case QualityPreset::Ultra:  return "AndroidXtraHigh";
    }
    return "AndroidXtraHigh";
}

ScalingFilter ParseScalingFilter(const std::string& val, ScalingFilter fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "bilinear" || low == "linear") return ScalingFilter::Bilinear;
    if (low == "bicubic" || low == "cubic" || low == "catmull" || low == "catmull-rom") return ScalingFilter::Bicubic;
    if (low == "lanczos" || low == "lanczos2" || low == "lanczos-2") return ScalingFilter::Lanczos;
    if (low == "fsr" || low == "fsr1" || low == "fsr 1.0" || low == "easu") return ScalingFilter::Fsr;
    if (low == "nearest" || low == "point" || low == "pixel") return ScalingFilter::Nearest;
    return fallback;
}

const char* ScalingFilterToString(ScalingFilter filter) {
    switch (filter) {
        case ScalingFilter::Bilinear: return "bilinear";
        case ScalingFilter::Bicubic:  return "bicubic";
        case ScalingFilter::Lanczos:  return "lanczos";
        case ScalingFilter::Fsr:      return "fsr";
        case ScalingFilter::Nearest:  return "nearest";
    }
    return "bilinear";
}

const char* ScalingFilterToDisplayName(ScalingFilter filter) {
    switch (filter) {
        case ScalingFilter::Bilinear: return "Bilinear";
        case ScalingFilter::Bicubic:  return "Bicubic";
        case ScalingFilter::Lanczos:  return "Lanczos";
        case ScalingFilter::Fsr:      return "FSR 1.0";
        case ScalingFilter::Nearest:  return "Nearest";
    }
    return "Bilinear";
}

TonemapMode ParseTonemapMode(const std::string& val, TonemapMode fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "off" || low == "none" || low == "0" || low == "false") return TonemapMode::Off;
    if (low == "aces") return TonemapMode::Aces;
    if (low == "filmic" || low == "uncharted2") return TonemapMode::Filmic;
    return fallback;
}

const char* TonemapModeToString(TonemapMode mode) {
    switch (mode) {
        case TonemapMode::Off:    return "off";
        case TonemapMode::Aces:   return "aces";
        case TonemapMode::Filmic: return "filmic";
    }
    return "off";
}

AntiAliasingMode ParseAntiAliasingMode(const std::string& val, AntiAliasingMode fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "off" || low == "none" || low == "0" || low == "false") return AntiAliasingMode::Off;
    if (low == "fxaa") return AntiAliasingMode::Fxaa;
    if (low == "smaa" || low == "smaa1x" || low == "smaa_1x") return AntiAliasingMode::Smaa;
    return fallback;
}

const char* AntiAliasingModeToString(AntiAliasingMode mode) {
    switch (mode) {
        case AntiAliasingMode::Off:  return "off";
        case AntiAliasingMode::Fxaa: return "fxaa";
        case AntiAliasingMode::Smaa: return "smaa";
    }
    return "off";
}

const char* AntiAliasingModeToDisplayName(AntiAliasingMode mode) {
    switch (mode) {
        case AntiAliasingMode::Off:  return "Off";
        case AntiAliasingMode::Fxaa: return "FXAA";
        case AntiAliasingMode::Smaa: return "SMAA";
    }
    return "Off";
}

TextureUpscaleMode ParseTextureUpscaleMode(const std::string& val, TextureUpscaleMode fallback) {
    std::string low = ToLower(Trim(val));
    if (low == "off" || low == "none" || low == "0" || low == "false") return TextureUpscaleMode::Off;
    if (low == "sharpen" || low == "sharpen1x" || low == "sharpen_1x" || low == "1x") return TextureUpscaleMode::Sharpen;
    if (low == "2x_crisp" || low == "2x-crisp" || low == "crisp" || low == "bicubic" || low == "2x") return TextureUpscaleMode::Crisp2x;
    if (low == "2x_smooth" || low == "2x-smooth" || low == "smooth" || low == "edge" || low == "easu") return TextureUpscaleMode::Smooth2x;
    if (low == "2x_xbr" || low == "2x-xbr" || low == "xbr" || low == "xbr2x" || low == "contour") return TextureUpscaleMode::Xbr2x;
    return fallback;
}

const char* TextureUpscaleModeToString(TextureUpscaleMode mode) {
    switch (mode) {
        case TextureUpscaleMode::Off:      return "off";
        case TextureUpscaleMode::Sharpen:  return "sharpen";
        case TextureUpscaleMode::Crisp2x:  return "2x_crisp";
        case TextureUpscaleMode::Smooth2x: return "2x_smooth";
        case TextureUpscaleMode::Xbr2x:    return "2x_xbr";
    }
    return "off";
}

const char* TextureUpscaleModeToDisplayName(TextureUpscaleMode mode) {
    switch (mode) {
        case TextureUpscaleMode::Off:      return "Off";
        case TextureUpscaleMode::Sharpen:  return "Sharpen 1x";
        case TextureUpscaleMode::Crisp2x:  return "2x Crisp";
        case TextureUpscaleMode::Smooth2x: return "2x Smooth";
        case TextureUpscaleMode::Xbr2x:    return "2x xBR";
    }
    return "Off";
}

int EstimateGraphicsResourceScore(const PcConfig& cfg) {
    int score = 0;

    switch (cfg.quality_preset) {
        case QualityPreset::Low:    score += 0; break;
        case QualityPreset::Medium: score += 10; break;
        case QualityPreset::High:   score += 20; break;
        case QualityPreset::Ultra:  score += 30; break;
    }

    const float rs = std::clamp(cfg.render_scale, 0.5f, 2.0f);
    if (rs < 0.99f) {
        score -= static_cast<int>(std::lround((1.0f - rs) * 40.0f));
    } else if (rs > 1.01f) {
        score += static_cast<int>(std::lround((rs * rs - 1.0f) * 22.0f));
    }

    if (cfg.width > 0 && cfg.height > 0) {
        const int64_t pixels = static_cast<int64_t>(cfg.width) * cfg.height;
        if (pixels >= 3840LL * 2160LL) score += 24;
        else if (pixels >= 2560LL * 1440LL) score += 12;
    }

    if (cfg.msaa_samples >= 8) score += 42;
    else if (cfg.msaa_samples >= 4) score += 24;
    else if (cfg.msaa_samples >= 2) score += 12;

    if (cfg.extended_draw_distance) score += 24;

    switch (cfg.texture_upscale) {
        case TextureUpscaleMode::Off:      break;
        case TextureUpscaleMode::Sharpen:  score += 4; break;
        case TextureUpscaleMode::Crisp2x:
        case TextureUpscaleMode::Smooth2x: score += 16; break;
        case TextureUpscaleMode::Xbr2x:    score += 20; break;
    }

    const AntiAliasingMode eff_aa =
        (cfg.aa_mode != AntiAliasingMode::Off)
            ? cfg.aa_mode
            : (cfg.fxaa ? AntiAliasingMode::Fxaa : AntiAliasingMode::Off);
    switch (eff_aa) {
        case AntiAliasingMode::Off:  break;
        case AntiAliasingMode::Fxaa: score += 5; break;
        case AntiAliasingMode::Smaa: score += 10; break;
    }

    switch (cfg.scaling_filter) {
        case ScalingFilter::Bilinear:
        case ScalingFilter::Nearest: break;
        case ScalingFilter::Bicubic:
        case ScalingFilter::Lanczos: score += 4; break;
        case ScalingFilter::Fsr:     score += 6; break;
    }

    if (cfg.anisotropy >= 16) score += 6;
    else if (cfg.anisotropy >= 8) score += 4;
    else if (cfg.anisotropy >= 4) score += 2;

    if (cfg.sharpen > 0.01f) score += 2;
    if (cfg.tonemap != TonemapMode::Off) score += 2;

    return std::max(0, score);
}

ResourceUsageLevel EstimateGraphicsResourceUsage(const PcConfig& cfg) {
    const int s = EstimateGraphicsResourceScore(cfg);
    if (s < 30) return ResourceUsageLevel::Low;
    if (s < 65) return ResourceUsageLevel::Medium;
    if (s < 105) return ResourceUsageLevel::High;
    return ResourceUsageLevel::VeryHigh;
}

const char* ResourceUsageLevelToDisplayName(ResourceUsageLevel level) {
    switch (level) {
        case ResourceUsageLevel::Low:      return "Low";
        case ResourceUsageLevel::Medium:   return "Medium";
        case ResourceUsageLevel::High:     return "High";
        case ResourceUsageLevel::VeryHigh: return "Very High";
    }
    return "Medium";
}

WindowGeometry ComputeSafeWindowGeometry(WindowMode mode,
                                         int req_w, int req_h,
                                         int display_x, int display_y, int display_w, int display_h,
                                         int usable_x, int usable_y, int usable_w, int usable_h,
                                         int border_top, int border_left, int border_bottom, int border_right) {
    display_w = std::max(640, display_w);
    display_h = std::max(360, display_h);
    if (usable_w <= 0 || usable_h <= 0) {
        usable_x = display_x;
        usable_y = display_y;
        usable_w = display_w;
        usable_h = display_h;
    }

    if (mode == WindowMode::Borderless || mode == WindowMode::Fullscreen) {
        WindowGeometry g;
        g.x = display_x;
        g.y = display_y;
        g.w = display_w;
        g.h = display_h;
        if (g.w <= g.h) g.w = g.h + 16;
        return g;
    }

    border_top = std::max(0, border_top);
    border_left = std::max(0, border_left);
    border_bottom = std::max(0, border_bottom);
    border_right = std::max(0, border_right);

    int max_w = std::max(640, usable_w - border_left - border_right);
    int max_h = std::max(360, usable_h - border_top - border_bottom);

    int w = req_w;
    int h = req_h;
    if (w <= 0 || h <= 0) {
        // Default size: 16:9 landscape at ~90% of usable screen area.
        double avail_w = std::max(640.0, max_w * 0.90);
        double avail_h = std::max(360.0, max_h * 0.90);
        double aspect = 16.0 / 9.0;
        if (avail_w / avail_h > aspect) {
            h = static_cast<int>(std::floor(avail_h));
            w = static_cast<int>(std::floor(h * aspect));
        } else {
            w = static_cast<int>(std::floor(avail_w));
            h = static_cast<int>(std::floor(w / aspect));
        }
    } else if (w > max_w || h > max_h) {
        // Clamp oversized requested dimensions proportionally so nothing extends off-screen.
        double s = std::min(static_cast<double>(max_w) / w, static_cast<double>(max_h) / h);
        w = static_cast<int>(std::floor(w * s));
        h = static_cast<int>(std::floor(h * s));
    }

    // Even pixels, within [640..max_w] x [360..max_h], and always landscape (RR3 requirement).
    w = std::clamp(w & ~1, std::min(640, max_w), max_w);
    h = std::clamp(h & ~1, std::min(360, max_h), max_h);
    if (w <= h) {
        h = std::max(360, (w - 16) & ~1);
    }

    int outer_w = w + border_left + border_right;
    int outer_h = h + border_top + border_bottom;
    int cx = usable_x + std::max(0, (usable_w - outer_w) / 2) + border_left;
    int cy = usable_y + std::max(0, (usable_h - outer_h) / 2) + border_top;
    cx = std::max(cx, usable_x + border_left);
    cy = std::max(cy, usable_y + border_top);

    return WindowGeometry{cx, cy, w, h};
}

PcConfig LoadConfig(const std::filesystem::path& path) {
    PcConfig cfg;
    std::ifstream in(path);
    if (!in.is_open()) {
        ApplyPortableDefaultPaths(cfg);
        return cfg;
    }
    bool explicit_window_mode = false;
    bool explicit_quality = false;
    bool explicit_aa_mode = false;
    bool explicit_brake_2 = false;
    std::string legacy_handbrake;
    auto parse_opt_key = [](const std::string& v) -> std::string {
        std::string low = ToLower(Trim(v));
        if (low.empty() || low == "none" || low == "unbound") return {};
        return v;
    };
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line.front() == '#' || line.front() == ';' || line.front() == '[') {
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        const bool allow_empty =
            key == "key_throttle_2" || key == "key_brake_2" || key == "key_left_2" ||
            key == "key_right_2" || key == "key_camera_2" || key == "key_rear_view_2" ||
            key == "key_pause_2" || key == "active_version" || key == "readonly_files_dir";
        if (val.empty() && !allow_empty) continue;
        try {
            if (key == "width") {
                int v = std::stoi(val);
                cfg.width = (v <= 0) ? 0 : std::max(640, v);
            } else if (key == "height") {
                int v = std::stoi(val);
                cfg.height = (v <= 0) ? 0 : std::max(360, v);
            } else if (key == "window_mode") {
                cfg.window_mode = ParseWindowMode(val, cfg.window_mode);
                explicit_window_mode = true;
            } else if (key == "fullscreen") {
                cfg.fullscreen = ParseBool(val);
            } else if (key == "borderless") {
                cfg.borderless = ParseBool(val);
            } else if (key == "render_scale") cfg.render_scale = std::clamp(std::stof(val), 0.5f, 2.0f);
            else if (key == "anisotropy") cfg.anisotropy = std::clamp(std::stoi(val), 1, 16);
            else if (key == "msaa_samples") cfg.msaa_samples = std::clamp(std::stoi(val), 0, 8);
            else if (key == "vsync") cfg.vsync = ParseBool(val);
            else if (key == "fps_cap") cfg.fps_cap = std::max(0, std::stoi(val));
            else if (key == "unlock_menu_fps") cfg.unlock_menu_fps = ParseBool(val);
            else if (key == "show_fps_overlay") cfg.show_fps_overlay = ParseBool(val);
            else if (key == "quality_preset" || key == "quality") {
                cfg.quality_preset = ParseQualityPreset(val, cfg.quality_preset);
                explicit_quality = true;
            } else if (key == "high_quality_preset") {
                cfg.high_quality_preset = ParseBool(val);
            } else if (key == "extended_draw_distance") {
                cfg.extended_draw_distance = ParseBool(val);
            } else if (key == "camera_fov") {
                cfg.camera_fov = std::clamp(std::stoi(val), 70, 150);
            } else if (key == "fxaa") {
                cfg.fxaa = ParseBool(val);
            } else if (key == "aa_mode") {
                cfg.aa_mode = ParseAntiAliasingMode(val, cfg.aa_mode);
                explicit_aa_mode = true;
            } else if (key == "scaling_filter") {
                cfg.scaling_filter = ParseScalingFilter(val, cfg.scaling_filter);
            } else if (key == "texture_upscale") {
                cfg.texture_upscale = ParseTextureUpscaleMode(val, cfg.texture_upscale);
            } else if (key == "sharpen") {
                cfg.sharpen = std::clamp(std::stof(val), 0.0f, 1.0f);
            } else if (key == "gamma") {
                cfg.gamma = std::clamp(std::stof(val), 0.50f, 1.80f);
            } else if (key == "contrast") {
                cfg.contrast = std::clamp(std::stof(val), 0.50f, 1.50f);
            } else if (key == "vibrance") {
                cfg.vibrance = std::clamp(std::stof(val), -0.50f, 1.0f);
            } else if (key == "tonemap") {
                cfg.tonemap = ParseTonemapMode(val, cfg.tonemap);
            } else if (key == "verbose_logs" || key == "verbose") {
                cfg.verbose_logs = ParseBool(val);
            } else if (key == "android_tv_mode") cfg.android_tv_mode = ParseBool(val);
            else if (key == "steer_ramp_rate") cfg.steer_ramp_rate = std::clamp(std::stof(val), 0.5f, 20.0f);
            else if (key == "steer_return_rate") cfg.steer_return_rate = std::clamp(std::stof(val), 0.5f, 30.0f);
            else if (key == "smooth_pedals") cfg.smooth_pedals = ParseBool(val);
            else if (key == "show_input_telemetry") cfg.show_input_telemetry = ParseBool(val);
            else if (key == "mouse_wheel_scroll") cfg.mouse_wheel_scroll = ParseBool(val);
            else if (key == "mouse_steering") cfg.mouse_steering = ParseBool(val);
            else if (key == "mouse_steer_sensitivity") cfg.mouse_steer_sensitivity = std::clamp(std::stof(val), 0.2f, 3.0f);
            else if (key == "gamepad_deadzone") cfg.gamepad_deadzone = std::clamp(std::stof(val), 0.0f, 0.40f);
            else if (key == "gamepad_sensitivity") cfg.gamepad_sensitivity = std::clamp(std::stof(val), 0.5f, 2.5f);
            else if (key == "gamepad_rumble") cfg.gamepad_rumble = ParseBool(val);
            else if (key == "gamepad_rumble_strength") cfg.gamepad_rumble_strength = std::clamp(std::stof(val), 0.0f, 1.0f);
            else if (key == "pad_throttle") cfg.pad_throttle = parse_opt_key(val);
            else if (key == "pad_throttle_2") cfg.pad_throttle_2 = parse_opt_key(val);
            else if (key == "pad_brake") cfg.pad_brake = parse_opt_key(val);
            else if (key == "pad_brake_2") cfg.pad_brake_2 = parse_opt_key(val);
            else if (key == "pad_camera") cfg.pad_camera = parse_opt_key(val);
            else if (key == "pad_camera_2") cfg.pad_camera_2 = parse_opt_key(val);
            else if (key == "pad_rear_view") cfg.pad_rear_view = parse_opt_key(val);
            else if (key == "pad_rear_view_2") cfg.pad_rear_view_2 = parse_opt_key(val);
            else if (key == "pad_pause") cfg.pad_pause = parse_opt_key(val);
            else if (key == "wheel_enabled") cfg.wheel_enabled = ParseBool(val);
            else if (key == "wheel_steer_axis") cfg.wheel_steer_axis = std::clamp(std::stoi(val), 0, 7);
            else if (key == "wheel_throttle_axis") cfg.wheel_throttle_axis = std::clamp(std::stoi(val), 0, 7);
            else if (key == "wheel_brake_axis") cfg.wheel_brake_axis = std::clamp(std::stoi(val), 0, 7);
            else if (key == "wheel_invert_pedals") cfg.wheel_invert_pedals = ParseBool(val);
            else if (key == "wheel_combined_pedals") cfg.wheel_combined_pedals = ParseBool(val);
            else if (key == "wheel_deadzone") cfg.wheel_deadzone = std::clamp(std::stof(val), 0.0f, 0.25f);
            else if (key == "wheel_linearity") cfg.wheel_linearity = std::clamp(std::stof(val), 0.5f, 2.0f);
            else if (key == "key_throttle") cfg.key_throttle = val;
            else if (key == "key_throttle_2") cfg.key_throttle_2 = parse_opt_key(val);
            else if (key == "key_brake") cfg.key_brake = val;
            else if (key == "key_brake_2") {
                cfg.key_brake_2 = parse_opt_key(val);
                explicit_brake_2 = true;
            } else if (key == "key_left") cfg.key_left = val;
            else if (key == "key_left_2") cfg.key_left_2 = parse_opt_key(val);
            else if (key == "key_right") cfg.key_right = val;
            else if (key == "key_right_2") cfg.key_right_2 = parse_opt_key(val);
            else if (key == "key_handbrake") legacy_handbrake = parse_opt_key(val);
            else if (key == "key_camera") cfg.key_camera = val;
            else if (key == "key_camera_2") cfg.key_camera_2 = parse_opt_key(val);
            else if (key == "key_rear_view") cfg.key_rear_view = val;
            else if (key == "key_rear_view_2") cfg.key_rear_view_2 = parse_opt_key(val);
            else if (key == "key_confirm") cfg.key_confirm = val;
            else if (key == "key_back") cfg.key_back = val;
            else if (key == "key_pause") cfg.key_pause = val;
            else if (key == "key_pause_2") cfg.key_pause_2 = parse_opt_key(val);
            else if (key == "active_version") cfg.active_version = val;
            else if (key == "apk_path") cfg.apk_path = val;
            else if (key == "readonly_files_dir") cfg.readonly_files_dir = val;
            else if (key == "userdata_dir") cfg.userdata_dir = val;
            else if (key == "work_bins_dir") cfg.work_bins_dir = val;
            else if (key == "auto_check_updates") cfg.auto_check_updates = ParseBool(val);
            else if (key == "auto_install_updates") cfg.auto_install_updates = ParseBool(val);
            else if (key == "skipped_update_version") cfg.skipped_update_version = val;
            else if (key == "online_mode") cfg.online_mode = ParseBool(val);
            else if (key == "discord_rpc") cfg.discord_rpc = ParseBool(val);
            else if (key == "discord_app_id") cfg.discord_app_id = val;
            else if (key == "ui_theme") cfg.ui_theme = val;
            else if (key == "ui_lang") cfg.ui_lang = val;
        } catch (const std::exception&) {
            // Keep default value on malformed numeric INI entry
        }
    }
    if (!explicit_brake_2 && !legacy_handbrake.empty()) {
        cfg.key_brake_2 = legacy_handbrake;
    }
    if (!explicit_window_mode) {
        if (cfg.fullscreen) cfg.window_mode = WindowMode::Fullscreen;
        else if (cfg.borderless) cfg.window_mode = WindowMode::Borderless;
        else cfg.window_mode = WindowMode::Windowed;
    }
    if (!explicit_quality) {
        cfg.quality_preset = cfg.high_quality_preset ? QualityPreset::Ultra : QualityPreset::High;
    }
    cfg.high_quality_preset = (cfg.quality_preset == QualityPreset::Ultra);
    if (!explicit_aa_mode) {
        cfg.aa_mode = cfg.fxaa ? AntiAliasingMode::Fxaa : AntiAliasingMode::Off;
    }
    cfg.fxaa = (cfg.aa_mode == AntiAliasingMode::Fxaa);
    cfg.fullscreen = (cfg.window_mode == WindowMode::Fullscreen);
    cfg.borderless = (cfg.window_mode == WindowMode::Borderless);
    ApplyPortableDefaultPaths(cfg);
    return cfg;
}

bool SaveConfig(const std::filesystem::path& path, const PcConfig& cfg) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    const AntiAliasingMode eff_aa = (cfg.aa_mode != AntiAliasingMode::Off)
                                        ? cfg.aa_mode
                                        : (cfg.fxaa ? AntiAliasingMode::Fxaa : AntiAliasingMode::Off);
    out << "[display]\n"
        << "# window_mode: windowed | borderless | fullscreen\n"
        << "window_mode=" << WindowModeToString(cfg.window_mode) << "\n"
        << "# 0 = auto-detect best size fitting your monitor without overflowing\n"
        << "width=" << cfg.width << "\n"
        << "height=" << cfg.height << "\n"
        << "vsync=" << (cfg.vsync ? "true" : "false") << "\n"
        << "fps_cap=" << cfg.fps_cap << "\n"
        << "unlock_menu_fps=" << (cfg.unlock_menu_fps ? "true" : "false") << "\n"
        << "show_fps_overlay=" << (cfg.show_fps_overlay ? "true" : "false") << "\n"
        << "\n[graphics]\n"
        << "# quality_preset: low | medium | high | ultra\n"
        << "quality_preset=" << QualityPresetToString(cfg.quality_preset) << "\n"
        << "render_scale=" << cfg.render_scale << "\n"
        << "anisotropy=" << cfg.anisotropy << "\n"
        << "msaa_samples=" << cfg.msaa_samples << "\n"
        << "extended_draw_distance=" << (cfg.extended_draw_distance ? "true" : "false") << "\n"
        << "camera_fov=" << cfg.camera_fov << "\n"
        << "# aa_mode: off | fxaa | smaa\n"
        << "aa_mode=" << AntiAliasingModeToString(eff_aa) << "\n"
        << "# scaling_filter: bilinear | bicubic | lanczos | fsr | nearest\n"
        << "scaling_filter=" << ScalingFilterToString(cfg.scaling_filter) << "\n"
        << "# texture_upscale: off | sharpen | 2x_crisp | 2x_smooth | 2x_xbr\n"
        << "texture_upscale=" << TextureUpscaleModeToString(cfg.texture_upscale) << "\n"
        << "sharpen=" << cfg.sharpen << "\n"
        << "gamma=" << cfg.gamma << "\n"
        << "contrast=" << cfg.contrast << "\n"
        << "vibrance=" << cfg.vibrance << "\n"
        << "# tonemap: off | aces | filmic\n"
        << "tonemap=" << TonemapModeToString(cfg.tonemap) << "\n"
        << "\n[logging]\n"
        << "# verbose_logs: true opens a live console window with detailed engine/JNI/GLES logs\n"
        << "verbose_logs=" << (cfg.verbose_logs ? "true" : "false") << "\n"
        << "\n[input]\n"
        << "android_tv_mode=" << (cfg.android_tv_mode ? "true" : "false") << "\n"
        << "steer_ramp_rate=" << cfg.steer_ramp_rate << "\n"
        << "steer_return_rate=" << cfg.steer_return_rate << "\n"
        << "smooth_pedals=" << (cfg.smooth_pedals ? "true" : "false") << "\n"
        << "show_input_telemetry=" << (cfg.show_input_telemetry ? "true" : "false") << "\n"
        << "mouse_wheel_scroll=" << (cfg.mouse_wheel_scroll ? "true" : "false") << "\n"
        << "mouse_steering=" << (cfg.mouse_steering ? "true" : "false") << "\n"
        << "mouse_steer_sensitivity=" << cfg.mouse_steer_sensitivity << "\n"
        << "gamepad_deadzone=" << cfg.gamepad_deadzone << "\n"
        << "gamepad_sensitivity=" << cfg.gamepad_sensitivity << "\n"
        << "gamepad_rumble=" << (cfg.gamepad_rumble ? "true" : "false") << "\n"
        << "gamepad_rumble_strength=" << cfg.gamepad_rumble_strength << "\n"
        << "pad_throttle=" << (cfg.pad_throttle.empty() ? "None" : cfg.pad_throttle) << "\n"
        << "pad_throttle_2=" << (cfg.pad_throttle_2.empty() ? "None" : cfg.pad_throttle_2) << "\n"
        << "pad_brake=" << (cfg.pad_brake.empty() ? "None" : cfg.pad_brake) << "\n"
        << "pad_brake_2=" << (cfg.pad_brake_2.empty() ? "None" : cfg.pad_brake_2) << "\n"
        << "pad_camera=" << (cfg.pad_camera.empty() ? "None" : cfg.pad_camera) << "\n"
        << "pad_camera_2=" << (cfg.pad_camera_2.empty() ? "None" : cfg.pad_camera_2) << "\n"
        << "pad_rear_view=" << (cfg.pad_rear_view.empty() ? "None" : cfg.pad_rear_view) << "\n"
        << "pad_rear_view_2=" << (cfg.pad_rear_view_2.empty() ? "None" : cfg.pad_rear_view_2) << "\n"
        << "pad_pause=" << (cfg.pad_pause.empty() ? "None" : cfg.pad_pause) << "\n"
        << "wheel_enabled=" << (cfg.wheel_enabled ? "true" : "false") << "\n"
        << "wheel_steer_axis=" << cfg.wheel_steer_axis << "\n"
        << "wheel_throttle_axis=" << cfg.wheel_throttle_axis << "\n"
        << "wheel_brake_axis=" << cfg.wheel_brake_axis << "\n"
        << "wheel_invert_pedals=" << (cfg.wheel_invert_pedals ? "true" : "false") << "\n"
        << "wheel_combined_pedals=" << (cfg.wheel_combined_pedals ? "true" : "false") << "\n"
        << "wheel_deadzone=" << cfg.wheel_deadzone << "\n"
        << "wheel_linearity=" << cfg.wheel_linearity << "\n"
        << "key_throttle=" << cfg.key_throttle << "\n"
        << "key_throttle_2=" << (cfg.key_throttle_2.empty() ? "None" : cfg.key_throttle_2) << "\n"
        << "key_brake=" << cfg.key_brake << "\n"
        << "key_brake_2=" << (cfg.key_brake_2.empty() ? "None" : cfg.key_brake_2) << "\n"
        << "key_left=" << cfg.key_left << "\n"
        << "key_left_2=" << (cfg.key_left_2.empty() ? "None" : cfg.key_left_2) << "\n"
        << "key_right=" << cfg.key_right << "\n"
        << "key_right_2=" << (cfg.key_right_2.empty() ? "None" : cfg.key_right_2) << "\n"
        << "key_camera=" << cfg.key_camera << "\n"
        << "key_camera_2=" << (cfg.key_camera_2.empty() ? "None" : cfg.key_camera_2) << "\n"
        << "key_rear_view=" << cfg.key_rear_view << "\n"
        << "key_rear_view_2=" << (cfg.key_rear_view_2.empty() ? "None" : cfg.key_rear_view_2) << "\n"
        << "key_confirm=" << cfg.key_confirm << "\n"
        << "key_back=" << cfg.key_back << "\n"
        << "key_pause=" << cfg.key_pause << "\n"
        << "key_pause_2=" << (cfg.key_pause_2.empty() ? "None" : cfg.key_pause_2) << "\n"
        << "\n[updates]\n"
        << "auto_check_updates=" << (cfg.auto_check_updates ? "true" : "false") << "\n"
        << "auto_install_updates=" << (cfg.auto_install_updates ? "true" : "false") << "\n";
    if (!cfg.skipped_update_version.empty()) {
        out << "skipped_update_version=" << cfg.skipped_update_version << "\n";
    }
    out << "\n[network]\n"
        << "# online_mode: true enables Cloudcell HTTP and sockets (needed for Project Resurrection online)\n"
        << "online_mode=" << (cfg.online_mode ? "true" : "false") << "\n"
        << "\n[discord]\n"
        << "discord_rpc=" << (cfg.discord_rpc ? "true" : "false") << "\n";
    if (!cfg.discord_app_id.empty()) {
        out << "discord_app_id=" << cfg.discord_app_id << "\n";
    }
    if (!cfg.ui_theme.empty() || !cfg.ui_lang.empty()) {
        out << "\n[ui]\n";
        if (!cfg.ui_theme.empty()) out << "ui_theme=" << cfg.ui_theme << "\n";
        if (!cfg.ui_lang.empty()) out << "ui_lang=" << cfg.ui_lang << "\n";
    }

    if (!cfg.active_version.empty() || !cfg.apk_path.empty() || !cfg.readonly_files_dir.empty() ||
        !cfg.userdata_dir.empty() || !cfg.work_bins_dir.empty()) {
        out << "\n[paths]\n";
        if (!cfg.active_version.empty()) out << "active_version=" << cfg.active_version << "\n";
        if (!cfg.apk_path.empty()) out << "apk_path=" << cfg.apk_path << "\n";
        if (!cfg.readonly_files_dir.empty()) out << "readonly_files_dir=" << cfg.readonly_files_dir << "\n";
        if (!cfg.userdata_dir.empty()) out << "userdata_dir=" << cfg.userdata_dir << "\n";
        if (!cfg.work_bins_dir.empty()) out << "work_bins_dir=" << cfg.work_bins_dir << "\n";
    }
    return out.good();
}

void SaveDefaultConfigIfMissing(const std::filesystem::path& path, const PcConfig& cfg) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        return;
    }
    SaveConfig(path, cfg);
}
