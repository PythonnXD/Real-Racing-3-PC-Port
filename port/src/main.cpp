#include "audio_opensl.h"
#include "bionic_libc.h"
#include "config.h"
#include "configurator.h"
#include "cpu_dynarmic.h"
#include "discord_rpc.h"
#include "dist_tools.h"
#include "elf_loader.h"
#include "gles_bridge.h"
#include "i18n.h"
#include "input_pc.h"
#include "java_firemint.h"
#include "java_offline_stubs.h"
#include "jni_env.h"
#include "movie_player.h"
#include "rr3_patches.h"
#include "updater.h"
#include "vfs.h"
#include "../assets/rr3_icon.h"

#include <SDL.h>
#include <SDL_syswm.h>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>

// Request the discrete GPU on NVIDIA Optimus and AMD PowerXpress laptops.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

static uint64_t g_rr3_bias = 0;
static CrashReportContext g_crash_ctx{};
static std::filesystem::path g_crash_base_dir;
static std::atomic<bool> g_crash_dialog_allowed{true};
static std::atomic<bool> g_crash_handled{false};

void HandleFatalCrash(uint32_t ex_code, uint64_t ex_addr, const std::string& msg, void* ep_ptr) {
    if (g_crash_handled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    CrashReportContext ctx = g_crash_ctx;
    ctx.rr3_bias = g_rr3_bias;
    ctx.last_svc = CpuRuntime::LastSvcName() ? CpuRuntime::LastSvcName() : "";
    ctx.last_svc_lr = CpuRuntime::LastSvcLR();
    ctx.fault_code = ex_code;
    ctx.fault_addr = ex_addr;
    ctx.message = msg;

    const std::filesystem::path base = g_crash_base_dir.empty() ? GetPortBaseDir() : g_crash_base_dir;
    std::filesystem::path txt_path = WriteCrashReportFile(base, ctx);
    if (!txt_path.empty()) {
        std::filesystem::path dmp_path = txt_path;
        dmp_path.replace_extension(".dmp");
        if (WriteCrashMinidumpFile(dmp_path, ep_ptr)) {
            ctx.minidump_name = PathToUtf8(dmp_path.filename());
            std::ofstream append(txt_path, std::ios::binary | std::ios::app);
            if (append.is_open()) {
                append << "Minidump       : " << ctx.minidump_name << "\n";
            }
        }
        std::fprintf(stderr, "[RR3] Crash report saved to %s\n", PathToUtf8(txt_path).c_str());
        std::fflush(stderr);

        if (g_crash_dialog_allowed.load(std::memory_order_acquire)) {
            std::wstring text = L"Real Racing 3 PC ran into an error and had to close.\n\n"
                                L"A crash report was saved to:\n" + txt_path.wstring() +
                                L"\n\nOpen the crashes folder?";
            int ans = MessageBoxW(nullptr, text.c_str(), L"Real Racing 3 PC Crashed",
                                  MB_YESNO | MB_ICONERROR | MB_DEFBUTTON2);
            if (ans == IDYES) {
                ShellExecuteW(nullptr, L"open", txt_path.parent_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
    }
}

void OnInvalidCrtParam(const wchar_t* expr, const wchar_t* func, const wchar_t* file, unsigned int line, uintptr_t) {
    std::fprintf(stderr, "[CRT INVALID PARAM] last_svc='%s' LR=0x%llx (rr3+0x%llx) func=%ls expr=%ls (%ls:%u)\n",
                 CpuRuntime::LastSvcName(),
                 static_cast<unsigned long long>(CpuRuntime::LastSvcLR()),
                 static_cast<unsigned long long>(CpuRuntime::LastSvcLR() - g_rr3_bias),
                 func ? func : L"(null)", expr ? expr : L"(null)",
                 file ? file : L"(null)", line);
    std::fflush(stderr);
}

void OnTerminate() {
    std::string detail;
    std::fprintf(stderr, "[TERMINATE] last_svc='%s' LR=0x%llx (rr3+0x%llx)",
                 CpuRuntime::LastSvcName(),
                 static_cast<unsigned long long>(CpuRuntime::LastSvcLR()),
                 static_cast<unsigned long long>(CpuRuntime::LastSvcLR() - g_rr3_bias));
    try {
        if (auto ep = std::current_exception()) std::rethrow_exception(ep);
    } catch (const std::exception& e) {
        detail = e.what();
        std::fprintf(stderr, " exception='%s'", e.what());
    } catch (...) {
        detail = "unknown C++ exception";
        std::fprintf(stderr, " exception=(unknown)");
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    HandleFatalCrash(0, 0, detail, nullptr);
    std::_Exit(99);
}

LONG WINAPI OnVehException(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
        code == STATUS_STACK_BUFFER_OVERRUN || code == EXCEPTION_STACK_OVERFLOW) {
        std::fprintf(stderr, "[WIN32 EX 0x%08lx] rip=%p last_svc='%s' LR=0x%llx (rr3+0x%llx)\n",
                     code, ep->ExceptionRecord->ExceptionAddress,
                     CpuRuntime::LastSvcName(),
                     static_cast<unsigned long long>(CpuRuntime::LastSvcLR()),
                     static_cast<unsigned long long>(CpuRuntime::LastSvcLR() - g_rr3_bias));
        std::fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    const uint64_t addr = ep && ep->ExceptionRecord
                              ? reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress)
                              : 0ULL;
    HandleFatalCrash(static_cast<uint32_t>(code), addr, "", ep);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Background PNG encoder so pressing F12 mid-race does not hitch the render loop.
class ScreenshotWorker {
public:
    ~ScreenshotWorker() { Shutdown(); }

    bool Enqueue(std::filesystem::path path, std::vector<uint8_t> rgba, int w, int h) {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_ || queue_.size() >= 4) return false;
        if (!worker_.joinable()) {
            worker_ = std::thread([this]() { Run(); });
        }
        queue_.push_back({std::move(path), std::move(rgba), w, h});
        cv_.notify_one();
        return true;
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

private:
    struct Job {
        std::filesystem::path path;
        std::vector<uint8_t> rgba;
        int w = 0;
        int h = 0;
    };

    void Run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            const bool ok = SaveRgbaPng(job.path, job.rgba.data(), job.w, job.h);
            std::fprintf(stdout, "[RR3] Screenshot (%dx%d) -> %s (%s)\n",
                         job.w, job.h, PathToUtf8(job.path).c_str(), ok ? "OK" : "FAILED");
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> queue_;
    std::thread worker_;
    bool stopping_ = false;
};

// Minimal startup loading screen on pure black with Arial status text and a flat hairline bar.
// Paints via GDI+ DIB before ANGLE owns the swapchain, then via GlesBridge::PresentBgraFrame.
class StartupLoadingScreen {
public:
    ~StartupLoadingScreen() { Shutdown(); }

    void Init(HWND hwnd, const std::string& version_label) {
        Shutdown();
        hwnd_ = hwnd;
        version_w_ = ToWide(version_label);
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&gdip_token_, &input, nullptr) == Gdiplus::Ok) {
            gdip_ready_ = true;
        }
    }

    void Shutdown() {
        pixels_.clear();
        pixels_.shrink_to_fit();
        last_w_ = 0;
        last_h_ = 0;
        if (gdip_ready_) {
            Gdiplus::GdiplusShutdown(gdip_token_);
            gdip_ready_ = false;
            gdip_token_ = 0;
        }
        hwnd_ = nullptr;
    }

    void Show(float progress, const char* status, GlesBridge* gles = nullptr, bool pump_events = true) {
        if (!gdip_ready_ || !hwnd_) return;
        progress = std::clamp(progress, 0.0f, 1.0f);

        int w = 0, h = 0;
        if (gles && gles->WindowWidth() > 0 && gles->WindowHeight() > 0) {
            w = gles->WindowWidth();
            h = gles->WindowHeight();
        } else {
            RECT rc{};
            if (GetClientRect(hwnd_, &rc)) {
                w = rc.right - rc.left;
                h = rc.bottom - rc.top;
            }
        }
        if (w < 64 || h < 64) return;

        if (w != last_w_ || h != last_h_) {
            pixels_.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
            last_w_ = w;
            last_h_ = h;
        }

        const int stride = w * 4;
        Gdiplus::Bitmap bmp(w, h, stride, PixelFormat32bppPARGB, pixels_.data());
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        // Completely dark background.
        g.Clear(Gdiplus::Color(255, 0, 0, 0));

        const float scale = std::clamp(std::min(w / 1280.0f, h / 720.0f), 0.75f, 1.85f);
        const auto snap4 = [](float v) { return std::round(v / 4.0f) * 4.0f; };

        const float bar_w = snap4(std::clamp(static_cast<float>(w) * 0.28f, 280.0f * scale, 440.0f * scale));
        const float bar_h = std::max(2.0f, std::round(2.0f * scale));
        const float bar_x = std::floor((static_cast<float>(w) - bar_w) * 0.5f);
        const float bar_y = std::floor(static_cast<float>(h) * 0.5f);

        Gdiplus::FontFamily fam(L"Arial");
        const float log_px = std::round(13.0f * scale);
        const float row_h = std::round(20.0f * scale);
        const float row_gap = snap4(12.0f * scale);
        const float row_y = bar_y - row_gap - row_h;

        // Left-aligned loading log and right-aligned percentage on the same baseline.
        Gdiplus::Font f_log(&fam, log_px, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        if (status && *status) {
            std::wstring status_w = ToWide(status);
            Gdiplus::StringFormat sf_left;
            sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_left.SetLineAlignment(Gdiplus::StringAlignmentFar);
            Gdiplus::SolidBrush log_br(Gdiplus::Color(255, 229, 229, 229));
            Gdiplus::RectF log_rc(bar_x, row_y, bar_w - 48.0f * scale, row_h);
            g.DrawString(status_w.c_str(), -1, &f_log, log_rc, &sf_left, &log_br);
        }
        {
            const int pct_int = static_cast<int>(std::lround(progress * 100.0f));
            wchar_t pct_buf[16]{};
            std::swprintf(pct_buf, std::size(pct_buf), L"%d%%", pct_int);
            Gdiplus::StringFormat sf_right;
            sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
            sf_right.SetLineAlignment(Gdiplus::StringAlignmentFar);
            Gdiplus::SolidBrush pct_br(Gdiplus::Color(255, 115, 115, 115));
            Gdiplus::RectF pct_rc(bar_x, row_y, bar_w, row_h);
            g.DrawString(pct_buf, -1, &f_log, pct_rc, &sf_right, &pct_br);
        }

        // Flat hairline progress bar (solid fill, no gradient, no glow).
        Gdiplus::SolidBrush track_br(Gdiplus::Color(255, 38, 38, 38));
        g.FillRectangle(&track_br, bar_x, bar_y, bar_w, bar_h);
        const float fill_w = std::floor(bar_w * progress);
        if (fill_w > 0.0f) {
            Gdiplus::SolidBrush fill_br(Gdiplus::Color(255, 229, 229, 229));
            g.FillRectangle(&fill_br, bar_x, bar_y, fill_w, bar_h);
        }

        // Quiet version footer.
        if (!version_w_.empty()) {
            Gdiplus::Font f_ver(&fam, std::round(11.0f * scale), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sf_center;
            sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf_center.SetLineAlignment(Gdiplus::StringAlignmentNear);
            Gdiplus::SolidBrush ver_br(Gdiplus::Color(255, 82, 82, 82));
            Gdiplus::RectF ver_rc(0.0f, static_cast<float>(h) - snap4(32.0f * scale),
                                static_cast<float>(w), 20.0f * scale);
            g.DrawString(version_w_.c_str(), -1, &f_ver, ver_rc, &sf_center, &ver_br);
        }

        if (gles) {
            gles->PresentBgraFrame(pixels_.data(), w, h);
        } else {
            HDC hdc = GetDC(hwnd_);
            if (hdc) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = w;
                bmi.bmiHeader.biHeight = -h; // top-down
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                StretchDIBits(hdc, 0, 0, w, h, 0, 0, w, h, pixels_.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
                ReleaseDC(hwnd_, hdc);
            }
        }
        if (pump_events) SDL_PumpEvents();
    }

private:
    static std::wstring ToWide(const std::string& utf8) {
        if (utf8.empty()) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
        if (len <= 0) return {};
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), len);
        return out;
    }

    HWND hwnd_ = nullptr;
    ULONG_PTR gdip_token_ = 0;
    bool gdip_ready_ = false;
    std::wstring version_w_;
    std::vector<uint8_t> pixels_;
    int last_w_ = 0;
    int last_h_ = 0;
};

void EnableDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using Fn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto fn = reinterpret_cast<Fn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) {
            fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            return;
        }
    }
    SetProcessDPIAware();
}

SDL_Keycode ParseKeyOrDefault(const std::string& name, SDL_Keycode fallback) {
    if (name.empty()) return fallback;
    SDL_Keycode k = SDL_GetKeyFromName(name.c_str());
    return k != SDLK_UNKNOWN ? k : fallback;
}

SDL_Keycode ParseOptionalKey(const std::string& name) {
    if (name.empty()) return SDLK_UNKNOWN;
    return SDL_GetKeyFromName(name.c_str());
}

KeyBindings BuildKeyBindings(const PcConfig& cfg) {
    KeyBindings b;
    b.throttle = ParseKeyOrDefault(cfg.key_throttle, SDLK_w);
    b.throttle_alt = ParseOptionalKey(cfg.key_throttle_2);
    b.brake = ParseKeyOrDefault(cfg.key_brake, SDLK_s);
    b.brake_alt = ParseOptionalKey(cfg.key_brake_2);
    b.steer_left = ParseKeyOrDefault(cfg.key_left, SDLK_a);
    b.steer_left_alt = ParseOptionalKey(cfg.key_left_2);
    b.steer_right = ParseKeyOrDefault(cfg.key_right, SDLK_d);
    b.steer_right_alt = ParseOptionalKey(cfg.key_right_2);
    b.camera = ParseKeyOrDefault(cfg.key_camera, SDLK_c);
    b.camera_alt = ParseOptionalKey(cfg.key_camera_2);
    b.rear_view = ParseKeyOrDefault(cfg.key_rear_view, SDLK_v);
    b.rear_view_alt = ParseOptionalKey(cfg.key_rear_view_2);
    b.confirm = ParseKeyOrDefault(cfg.key_confirm, SDLK_RETURN);
    b.back = ParseKeyOrDefault(cfg.key_back, SDLK_ESCAPE);
    b.pause = ParseKeyOrDefault(cfg.key_pause, SDLK_ESCAPE);
    b.pause_alt = ParseOptionalKey(cfg.key_pause_2);
    return b;
}

struct TimedDump { double sec = 0.0; std::string path; bool done = false; };
struct TimedTap  { double sec = 0.0; float nx = 0.5f; float ny = 0.5f; int state = 0; };
struct TimedKey  { double start_sec = 0.0; double end_sec = 0.0; SDL_Keycode key = SDLK_UNKNOWN; int state = 0; };

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    _set_invalid_parameter_handler(OnInvalidCrtParam);
    g_crash_ctx.port_version = kPortVersion;
    g_crash_base_dir = GetPortBaseDir();
    std::set_terminate(OnTerminate);
    AddVectoredExceptionHandler(1, OnVehException);
    SetUnhandledExceptionFilter(OnUnhandledException);
    EnableDpiAwareness();

    std::vector<std::pair<int, std::string>> dump_frames;
    std::vector<TimedDump> timed_dumps;
    std::vector<TimedTap> timed_taps;
    std::vector<TimedKey> timed_keys;
    int max_frames = -1;
    double max_seconds = -1.0;
    int resize_frame = -1, resize_w = 0, resize_h = 0;
    double resize_sec = -1.0;
    bool resize_sec_done = false;
    std::string renderer_override;
    bool cli_has_renderer = false;
    std::filesystem::path config_path = ResolveDefaultConfigPath();
    const auto proc_start = std::chrono::steady_clock::now();
    bool cli_no_vsync = false;
    bool cli_profile_slow = false;
    bool cli_profile_load = false;
    bool cli_profile_svc = false;
    bool cli_has_verbose = false;
    bool cli_verbose = false;
    bool cli_has_online = false;
    bool cli_online = false;
    bool cli_has_quality = false;
    QualityPreset cli_quality = QualityPreset::Ultra;
    bool cli_has_tex_upscale = false;
    TextureUpscaleMode cli_tex_upscale = TextureUpscaleMode::Off;
    bool cli_config_ui = false;
    bool cli_play = false;
    bool cli_check_update = false;
    bool cli_no_update_check = false;
    int cli_tab = 0;
    int cli_subtab = 0;
    std::filesystem::path cli_screenshot;
    std::filesystem::path cli_update_popup_screenshot;
    std::string cli_simulate_version;
    float cli_render_scale = 0.0f;
    bool cli_has_mode = false;
    WindowMode cli_mode = WindowMode::Windowed;
    int cli_width = -1, cli_height = -1;
    double switch_mode_sec = 0.0;
    WindowMode switch_mode_target = WindowMode::Fullscreen;
    bool switch_mode_done = false;
    bool cli_dump_backbuffer = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dump-frame" && i + 2 < argc) {
            int f = std::atoi(argv[++i]);
            std::string p = argv[++i];
            dump_frames.emplace_back(f, std::move(p));
        } else if (arg == "--dump-at-sec" && i + 2 < argc) {
            TimedDump td;
            td.sec = std::atof(argv[++i]);
            td.path = argv[++i];
            timed_dumps.push_back(std::move(td));
        } else if (arg == "--tap-at-sec" && i + 3 < argc) {
            TimedTap tt;
            tt.sec = std::atof(argv[++i]);
            tt.nx = static_cast<float>(std::atof(argv[++i]));
            tt.ny = static_cast<float>(std::atof(argv[++i]));
            timed_taps.push_back(tt);
        } else if (arg == "--key-at-sec" && i + 3 < argc) {
            TimedKey tk;
            tk.start_sec = std::atof(argv[++i]);
            tk.key = SDL_GetKeyFromName(argv[++i]);
            tk.end_sec = tk.start_sec + std::atof(argv[++i]);
            timed_keys.push_back(tk);
        } else if (arg == "--max-frames" && i + 1 < argc) {
            max_frames = std::atoi(argv[++i]);
        } else if (arg == "--max-seconds" && i + 1 < argc) {
            max_seconds = std::atof(argv[++i]);
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--config-ui") {
            cli_config_ui = true;
        } else if (arg == "--play") {
            cli_play = true;
        } else if (arg == "--tab" && i + 1 < argc) {
            cli_tab = std::atoi(argv[++i]);
        } else if (arg == "--subtab" && i + 1 < argc) {
            cli_subtab = std::atoi(argv[++i]);
        } else if (arg == "--screenshot" && i + 1 < argc) {
            cli_screenshot = argv[++i];
        } else if (arg == "--test-update-popup" && i + 1 < argc) {
            cli_update_popup_screenshot = argv[++i];
        } else if (arg == "--simulate-old-version" && i + 1 < argc) {
            cli_simulate_version = argv[++i];
        } else if (arg == "--check-update") {
            cli_check_update = true;
        } else if (arg == "--no-update-check") {
            cli_no_update_check = true;
        } else if (arg == "--verbose") {
            cli_has_verbose = true;
            cli_verbose = true;
        } else if (arg == "--quiet") {
            cli_has_verbose = true;
            cli_verbose = false;
        } else if (arg == "--online") {
            cli_has_online = true;
            cli_online = true;
        } else if (arg == "--offline") {
            cli_has_online = true;
            cli_online = false;
        } else if (arg == "--quality" && i + 1 < argc) {
            cli_has_quality = true;
            cli_quality = ParseQualityPreset(argv[++i], QualityPreset::Ultra);
        } else if (arg == "--renderer" && i + 1 < argc) {
            renderer_override = argv[++i];
            cli_has_renderer = true;
        } else if (arg == "--no-vsync") {
            cli_no_vsync = true;
        } else if (arg == "--profile-slow") {
            cli_profile_slow = true;
        } else if (arg == "--profile-load") {
            cli_profile_load = true;
        } else if (arg == "--profile-svc") {
            cli_profile_svc = true;
        } else if (arg == "--windowed") {
            cli_has_mode = true;
            cli_mode = WindowMode::Windowed;
        } else if (arg == "--borderless") {
            cli_has_mode = true;
            cli_mode = WindowMode::Borderless;
        } else if (arg == "--fullscreen") {
            cli_has_mode = true;
            cli_mode = WindowMode::Fullscreen;
        } else if (arg == "--window-mode" && i + 1 < argc) {
            cli_has_mode = true;
            cli_mode = ParseWindowMode(argv[++i], WindowMode::Windowed);
        } else if (arg == "--width" && i + 1 < argc) {
            cli_width = std::atoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            cli_height = std::atoi(argv[++i]);
        } else if (arg == "--render-scale" && i + 1 < argc) {
            cli_render_scale = static_cast<float>(std::atof(argv[++i]));
        } else if (arg == "--texture-upscale" && i + 1 < argc) {
            cli_has_tex_upscale = true;
            cli_tex_upscale = ParseTextureUpscaleMode(argv[++i], TextureUpscaleMode::Off);
        } else if (arg == "--resize-at" && i + 3 < argc) {
            resize_frame = std::atoi(argv[++i]);
            resize_w = std::atoi(argv[++i]);
            resize_h = std::atoi(argv[++i]);
        } else if (arg == "--resize-at-sec" && i + 3 < argc) {
            resize_sec = std::atof(argv[++i]);
            resize_w = std::atoi(argv[++i]);
            resize_h = std::atoi(argv[++i]);
        } else if (arg == "--switch-mode-at-sec" && i + 2 < argc) {
            switch_mode_sec = std::atof(argv[++i]);
            switch_mode_target = ParseWindowMode(argv[++i], WindowMode::Fullscreen);
        } else if (arg == "--dump-backbuffer") {
            cli_dump_backbuffer = true;
        }
    }

    if (max_frames > 0 || max_seconds > 0.0 || !cli_screenshot.empty() ||
        !cli_update_popup_screenshot.empty() || !dump_frames.empty() || !timed_dumps.empty()) {
        g_crash_dialog_allowed.store(false, std::memory_order_release);
    }

    PcConfig cfg = LoadConfig(config_path);
    SetActiveUiLang(ParseUiLang(cfg.ui_lang));
    g_crash_ctx.active_version = cfg.active_version;
    SaveDefaultConfigIfMissing(config_path, cfg);

    if (cli_check_update) {
        std::string cur_v = cli_simulate_version.empty() ? kPortVersion : cli_simulate_version;
        ReleaseInfo rel = CheckForUpdates(cur_v, kGithubRepoSlug);
        if (!rel.ok) {
            std::fprintf(stderr, "[UPDATE] Check failed: %s\n", rel.error.c_str());
            return 1;
        }
        std::fprintf(stdout, "[UPDATE] current=v%s latest=v%s available=%s asset=%s (%llu bytes)\n",
                     rel.current_version.c_str(), rel.latest_version.c_str(),
                     rel.update_available ? "YES" : "NO",
                     rel.asset_name.c_str(),
                     static_cast<unsigned long long>(rel.asset_size));
        return 0;
    }

    // Interactive double-click launches the built-in Launcher & Configurator UI;
    // passing --play or any direct game/test CLI flag jumps straight into the game.
    const bool direct_game_launch =
        cli_play || cli_has_mode || cli_no_vsync || cli_has_verbose || cli_has_quality ||
        cli_render_scale > 0.0f || cli_width >= 0 || cli_height >= 0 ||
        max_frames >= 0 || max_seconds >= 0.0 || !dump_frames.empty() || !timed_dumps.empty();
    const bool open_launcher = cli_config_ui || !cli_screenshot.empty() ||
                               !cli_update_popup_screenshot.empty() || !direct_game_launch;

    if (open_launcher) {
        LauncherOptions opts;
        opts.config_path = config_path;
        opts.initial_tab = cli_tab;
        opts.initial_controls_subtab = cli_subtab;
        opts.screenshot_out = cli_screenshot;
        opts.update_popup_screenshot = cli_update_popup_screenshot;
        opts.simulate_version = cli_simulate_version;
        opts.disable_update_check = cli_no_update_check;
        if (!RunLauncherUi(opts, cfg)) {
            return 0;
        }
    } else {
        GameDataStatus data_st = CheckGameDataStatus(cfg);
        if (!data_st.CanLaunch()) {
            std::fprintf(stderr, "[RR3] %s\n", data_st.summary.c_str());
            if (max_frames < 0 && max_seconds < 0.0) {
                LauncherOptions opts;
                opts.config_path = config_path;
                opts.initial_tab = 3; // Files & saves
                if (!RunLauncherUi(opts, cfg)) {
                    return 0;
                }
            } else {
                return 1;
            }
        }
    }

    g_crash_ctx.active_version = cfg.active_version;

    {
        GameDataStatus launch_st = CheckGameDataStatus(cfg);
        if (launch_st.is_project_resurrection && !launch_st.has_depot && !cli_has_online && !cfg.online_mode) {
            std::fprintf(stdout, "[RR3] Project Resurrection has no local .depot and Online mode is OFF; enable Online mode in Graphics to download assets.\n");
        }
    }

    if (cli_no_vsync) cfg.vsync = false;
    if (cli_has_verbose) cfg.verbose_logs = cli_verbose;
    if (cli_has_online) cfg.online_mode = cli_online;
    if (cli_has_quality) cfg.quality_preset = cli_quality;
    if (cli_has_tex_upscale) cfg.texture_upscale = cli_tex_upscale;
    if (cli_render_scale > 0.0f) cfg.render_scale = std::clamp(cli_render_scale, 0.5f, 2.0f);
    if (cli_has_mode) cfg.window_mode = cli_mode;
    if (cli_width >= 0) cfg.width = cli_width;
    if (cli_height >= 0) cfg.height = cli_height;
    cfg.high_quality_preset = (cfg.quality_preset == QualityPreset::Ultra);
    cfg.fullscreen = (cfg.window_mode == WindowMode::Fullscreen);
    cfg.borderless = (cfg.window_mode == WindowMode::Borderless);

    SetVerboseLogging(cfg.verbose_logs);

    // If launched with Verbose Logs enabled (no redirected stdout pipe/file),
    // allocate a live console window so the user can watch engine/JNI/GLES logs in real time.
    if (cfg.verbose_logs) {
        HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD ftype = (h_out && h_out != INVALID_HANDLE_VALUE) ? GetFileType(h_out) : FILE_TYPE_UNKNOWN;
        if (ftype == FILE_TYPE_UNKNOWN && !GetConsoleWindow()) {
            if (AllocConsole()) {
                SetConsoleTitleW(L"Real Racing 3 PC — Verbose Logs");
                FILE* fp = nullptr;
                freopen_s(&fp, "CONOUT$", "w", stdout);
                freopen_s(&fp, "CONOUT$", "w", stderr);
                setvbuf(stdout, nullptr, _IONBF, 0);
                setvbuf(stderr, nullptr, _IONBF, 0);
            }
        }
    }

    SDL_SetMainReady();
    // Enable HIDAPI drivers for DualShock 4, DualSense, Switch Pro, and XInput controllers.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "1");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "[RR3] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // Create hidden so we can measure window borders, fit inside monitor usable bounds,
    // and apply the requested window mode before showing.
    SDL_Window* win = SDL_CreateWindow("Real Racing 3 PC",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       1280, 720,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN);
    if (!win) {
        std::fprintf(stderr, "[RR3] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    WindowMode active_mode = cfg.window_mode;
    int saved_win_w = cfg.width;
    int saved_win_h = cfg.height;

    auto apply_window_mode = [&](WindowMode target_mode) {
        int disp_idx = SDL_GetWindowDisplayIndex(win);
        if (disp_idx < 0) disp_idx = 0;

        SDL_Rect full_bounds{0, 0, 1280, 720};
        SDL_Rect usable_bounds{0, 0, 1280, 720};
        SDL_GetDisplayBounds(disp_idx, &full_bounds);
        if (SDL_GetDisplayUsableBounds(disp_idx, &usable_bounds) != 0) {
            usable_bounds = full_bounds;
        }

        // Measure Win32 frame/titlebar borders while in bordered windowed state
        int bt = 31, bl = 8, bb = 8, br = 8;
        if (target_mode == WindowMode::Windowed) {
            SDL_SetWindowFullscreen(win, 0);
            SDL_SetWindowBordered(win, SDL_TRUE);
            SDL_SetWindowResizable(win, SDL_TRUE);
            int q_bt = 0, q_bl = 0, q_bb = 0, q_br = 0;
            if (SDL_GetWindowBordersSize(win, &q_bt, &q_bl, &q_bb, &q_br) == 0 &&
                (q_bt > 0 || q_bl > 0 || q_bb > 0 || q_br > 0)) {
                bt = q_bt; bl = q_bl; bb = q_bb; br = q_br;
            }
        }

        WindowGeometry geom = ComputeSafeWindowGeometry(
            target_mode, saved_win_w, saved_win_h,
            full_bounds.x, full_bounds.y, full_bounds.w, full_bounds.h,
            usable_bounds.x, usable_bounds.y, usable_bounds.w, usable_bounds.h,
            bt, bl, bb, br);

        const Uint32 flags = SDL_GetWindowFlags(win);
        if (target_mode == WindowMode::Windowed) {
            if (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) {
                SDL_RestoreWindow(win);
            }
            SDL_SetWindowSize(win, geom.w, geom.h);
            SDL_SetWindowPosition(win, geom.x, geom.y);
            if (flags & SDL_WINDOW_HIDDEN) {
                SDL_ShowWindow(win);
            }
        } else if (target_mode == WindowMode::Borderless) {
            SDL_SetWindowFullscreen(win, 0);
            if (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) {
                SDL_RestoreWindow(win);
            }
            SDL_SetWindowBordered(win, SDL_FALSE);
            SDL_SetWindowResizable(win, SDL_FALSE);
            SDL_SetWindowSize(win, geom.w, geom.h);
            SDL_SetWindowPosition(win, geom.x, geom.y);
            if (flags & SDL_WINDOW_HIDDEN) {
                SDL_ShowWindow(win);
            }
        } else { // WindowMode::Fullscreen
            SDL_SetWindowBordered(win, SDL_FALSE);
            SDL_SetWindowSize(win, geom.w, geom.h);
            SDL_SetWindowPosition(win, geom.x, geom.y);
            if (flags & SDL_WINDOW_HIDDEN) {
                SDL_ShowWindow(win);
            }
            SDL_RaiseWindow(win);
            SDL_DisplayMode desktop_mode{};
            if (SDL_GetDesktopDisplayMode(disp_idx, &desktop_mode) == 0) {
                SDL_SetWindowDisplayMode(win, &desktop_mode);
            }
            if (SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN) != 0) {
                SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
            }
        }

        SDL_PumpEvents();
        active_mode = target_mode;
        int actual_w = geom.w, actual_h = geom.h;
        SDL_GetWindowSizeInPixels(win, &actual_w, &actual_h);
        std::fprintf(stdout,
                     "[RR3] Display #%d: full=%dx%d usable=%dx%d -> mode=%s client=%dx%d at (%d,%d)\n",
                     disp_idx, full_bounds.w, full_bounds.h, usable_bounds.w, usable_bounds.h,
                     WindowModeToString(active_mode), actual_w, actual_h, geom.x, geom.y);
    };

    apply_window_mode(active_mode);
    SDL_RaiseWindow(win);

    SDL_SysWMinfo wm{};
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(win, &wm) || !wm.info.win.window) {
        std::fprintf(stderr, "[RR3] SDL_GetWindowWMInfo failed\n");
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    // Apply embedded multi-resolution Real Racing 3 app icon to window titlebar, taskbar, and Alt+Tab.
    {
        HINSTANCE hinst = GetModuleHandleW(nullptr);
        if (HICON h_big = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                                        IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR))) {
            SendMessageW(wm.info.win.window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(h_big));
        }
        if (HICON h_small = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                                          IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR))) {
            SendMessageW(wm.info.win.window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(h_small));
        }
    }

    int cur_w = 1280, cur_h = 720;
    SDL_GetWindowSizeInPixels(win, &cur_w, &cur_h);
    if (cur_w <= cur_h) cur_w = cur_h + 16;

    // Keep render height anchored to monitor height (times render_scale) and adjust
    // width to match the window aspect ratio so there are no black bars or UI scaling shifts.
    int init_disp = SDL_GetWindowDisplayIndex(win);
    if (init_disp < 0) init_disp = 0;
    SDL_Rect native_disp{0, 0, cur_w, cur_h};
    if (SDL_GetDisplayBounds(init_disp, &native_disp) != 0 || native_disp.w <= 0 || native_disp.h <= 0) {
        native_disp = {0, 0, cur_w, cur_h};
    }
    int fixed_render_h = std::max(360, native_disp.h);

    // Core subsystems
    auto stamp_load = [&](const char* stage, std::chrono::steady_clock::time_point& prev) {
        auto now = std::chrono::steady_clock::now();
        if (cli_profile_load) {
            double step_ms = std::chrono::duration<double, std::milli>(now - prev).count();
            double total_ms = std::chrono::duration<double, std::milli>(now - proc_start).count();
            std::fprintf(stdout, "[LOAD] %-24s +%7.1f ms (total %7.1f ms)\n", stage, step_ms, total_ms);
        }
        prev = now;
    };
    auto load_t = proc_start;
    stamp_load("sdl_window_ready", load_t);

    StartupLoadingScreen loading_screen;
    loading_screen.Init(wm.info.win.window, std::string("v") + kPortVersion);
    loading_screen.Show(0.06f, TrUtf8(StrId::LoadPreparing).c_str());

    // Prevent stale userdata/.depot caches from shadowing a newly selected RR3 version/data folder
    const std::filesystem::path apk_fs = Utf8ToPath(cfg.apk_path);
    const std::filesystem::path ro_fs = Utf8ToPath(cfg.readonly_files_dir);
    const std::filesystem::path ud_fs = Utf8ToPath(cfg.userdata_dir);
    const std::filesystem::path bin_dir = Utf8ToPath(cfg.work_bins_dir);
    {
        std::string dep_st;
        EnsureDepotOverlayConsistent(ro_fs, ud_fs, dep_st);
        if (!dep_st.empty()) {
            std::fprintf(stdout, "[RR3] %s\n", dep_st.c_str());
        }
    }
    stamp_load("depot_overlay", load_t);
    // Ensure Android APK res/ (shaders, asset lists, core gui) exists in readonly or userdata overlay
    {
        std::string apk_res_status;
        if (!EnsureApkResExtracted(apk_fs, ro_fs, ud_fs, apk_res_status)) {
            std::fprintf(stderr, "[RR3] Warning: %s\n", apk_res_status.c_str());
        } else if (apk_res_status.rfind("Unpacked ", 0) == 0) {
            std::fprintf(stdout, "[RR3] %s\n", apk_res_status.c_str());
        }
    }
    stamp_load("apk_res_check", load_t);
    loading_screen.Show(0.20f, TrUtf8(StrId::LoadScanning).c_str());

    const DepotProfile depot_profile = DetectDepotProfile(ro_fs, ud_fs);
    stamp_load("detect_depot_profile", load_t);
    std::fprintf(stdout,
                 "[RR3] Depot profile: gpu=%s (atc=%zu etc=%zu dxt=%zu pvrtc=%zu) | gui=%s (2048=%zu 960=%zu 480=%zu) | apk_res=%s | cache_build=%s\n",
                 DepotGpuFormatToString(depot_profile.gpu_format),
                 depot_profile.atc_count, depot_profile.etc_count, depot_profile.dxt_count, depot_profile.pvrtc_count,
                 DepotGuiTierToDirName(depot_profile.gui_tier),
                 depot_profile.gui_2048_count, depot_profile.gui_960_count, depot_profile.gui_480_count,
                 depot_profile.has_apk_res ? "OK" : "MISSING",
                 depot_profile.cache_build_id.empty() ? "none" : depot_profile.cache_build_id.c_str());

    if (!cli_has_renderer) {
        renderer_override = DepotGpuDefaultRenderer(depot_profile.gpu_format);
    }

    GuestArch guest_arch = GuestArch::Arm64;
    if (!ElfLoader::DetectElfArch(bin_dir / "libRealRacing3.so", guest_arch)) {
        std::fprintf(stderr, "[RR3] Failed to detect ELF architecture of %s\n",
                     PathToUtf8(bin_dir / "libRealRacing3.so").c_str());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    LayeredVfs vfs;
    vfs.Initialize(ro_fs, ud_fs, guest_arch == GuestArch::Arm32);
    {
        std::string bak_st;
        if (CreateRollingSaveBackup(ud_fs, 5, bak_st) && !bak_st.empty()) {
            std::fprintf(stdout, "[RR3] %s\n", bak_st.c_str());
        }
    }
    stamp_load("vfs_and_backup", load_t);
    vfs.SetQualityPreset(cfg.quality_preset);
    if (depot_profile.gui_tier != DepotGuiTier::Auto) {
        vfs.SetPreferredGuiTier(DepotGuiTierToDirName(depot_profile.gui_tier));
    }
    if (!apk_fs.empty()) {
        vfs.SetApkPath(apk_fs);
    }

    CpuRuntime cpu(guest_arch);
    ElfLoader loader(cpu);
    BionicRuntime bionic(cpu, loader, vfs);
    bionic.SetOnlineMode(cfg.online_mode);
    bionic.RegisterAll();
    bionic.RegisterSdkStubs();

    OpenSlBridge audio(cpu);
    audio.Init();
    bionic.SetCustomDlResolver([&audio](const std::string& lib, const std::string& sym) {
        return audio.ResolveSymbol(lib, sym);
    });

    GlesBridge gles(cpu);
    gles.SetTargetGpuFormat(depot_profile.gpu_format);
    gles.SetShaderCachePath(ud_fs / "cache" / "angle_shader_cache.bin");
    loading_screen.Show(0.34f, TrUtf8(StrId::LoadInitGraphics).c_str());
    if (!gles.Init(wm.info.win.window, cur_w, cur_h, cfg, fixed_render_h)) {
        loading_screen.Shutdown();
        std::fprintf(stderr, "[RR3] GlesBridge::Init failed\n");
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }
    stamp_load("gles_init", load_t);
    loading_screen.Show(0.46f, TrUtf8(StrId::LoadLibraries).c_str(), &gles);
    if (!renderer_override.empty()) {
        gles.SetRendererOverride(renderer_override);
    }
    gles.RegisterSymbols(loader);
    g_crash_ctx.gpu_renderer = gles.GlRenderer();

    FakeJvm jvm(cpu);
    FiremintRuntime firemint(cpu, loader, gles, jvm, vfs, cfg);
    firemint.RegisterClasses();
    RegisterOfflineStubs(loader, jvm, firemint, cfg);

    PcInput input;
    input.Init(cfg);
    input.SetBindings(BuildKeyBindings(cfg));
    firemint.SetControllerConnectedQuery([&input]() { return input.HasAnyControllerAnnounced(); });

    LoadedModule* mod_cpp = nullptr;
    {
        std::error_code ec;
        const auto cpp_path = bin_dir / "libc++_shared.so";
        if (std::filesystem::is_regular_file(cpp_path, ec)) {
            mod_cpp = loader.LoadModule(cpp_path);
        }
    }
    LoadedModule* mod_fmod = loader.LoadModule(bin_dir / "libfmodex.so");
    {
        std::error_code ec;
        const auto nimble_path = bin_dir / "libNimble.so";
        if (std::filesystem::is_regular_file(nimble_path, ec)) {
            loader.LoadModule(nimble_path);
        }
    }
    LoadedModule* mod_rr3 = loader.LoadModule(bin_dir / "libRealRacing3.so");
    stamp_load("elf_load_modules", load_t);
    const bool libs_ok = cpu.IsArm32() ? (mod_fmod && mod_rr3) : (mod_cpp && mod_fmod && mod_rr3);
    if (!libs_ok) {
        std::fprintf(stderr, "[RR3] Failed to load guest %s libraries from %s\n",
                     cpu.IsArm32() ? "ARMv7" : "ARM64", cfg.work_bins_dir.c_str());
        return 1;
    }
    g_rr3_bias = mod_rr3->load_bias;

    const bool exact_stock_14_0_1 =
        !cpu.IsArm32() && (mod_rr3->sha256_hex == kExpectedRr3SoSha256);
    const bool patched_14_0_1 =
        !cpu.IsArm32() && !exact_stock_14_0_1 && IsCompatibleRr3_14_0_1So(bin_dir / "libRealRacing3.so");
    stamp_load("compat_check", load_t);

    if (cfg.gamepad_rumble && mod_fmod) {
        input.InstallFmodRumbleHooks(cpu, loader, mod_fmod);
    }

    std::vector<std::string> unresolved;
    loader.ApplyRelocations(&unresolved);
    stamp_load("apply_relocations", load_t);

    // Scan libRealRacing3.so for patch sites so stock, modded, and older builds work without fixed offsets.
    const Rr3PatchSites patches = DiscoverRr3PatchSites(*mod_rr3);
    stamp_load("discover_patches", load_t);
    if (patches.menu_usleep_lo && patches.menu_usleep_hi) {
        bionic.SetMenuUsleepRange(patches.menu_usleep_lo, patches.menu_usleep_hi);
        bionic.SetSkipMenuUsleep(cfg.unlock_menu_fps);
    }
    int camera_fov = std::clamp(cfg.camera_fov, 70, 150);
    if (patches.race_fov_tanf_lo && patches.race_fov_tanf_hi) {
        bionic.SetRaceFovTanfRange(patches.race_fov_tanf_lo, patches.race_fov_tanf_hi);
    }
    if (patches.render_fov_tanf_lo && patches.render_fov_tanf_hi) {
        bionic.SetRenderFovTanfRange(patches.render_fov_tanf_lo, patches.render_fov_tanf_hi);
    }
    bionic.SetRaceFovDegrees(camera_fov);
    patches.ApplyResizeSkipPatch();
    {
        // Native RR3 quality tier selection (ApplyPlatformSettings / ndActivity::loadSettings):
        // 0=AndroidLow, 1=AndroidMid, 2=AndroidMid2, 3=AndroidHigh, 4=AndroidXtraHigh.
        uint32_t tier = 4u;
        switch (cfg.quality_preset) {
            case QualityPreset::Low:    tier = 0u; break;
            case QualityPreset::Medium: tier = 1u; break;
            case QualityPreset::High:   tier = 3u; break;
            case QualityPreset::Ultra:  tier = 4u; break;
        }
        patches.ApplyQualityTierPatch(tier);
    }
    // Prevent GuiResourceManager::Init from rejecting 2048x1536 if it re-runs
    // after boot/races on <2048px monitors when 960x640 is missing or only partially present.
    if (depot_profile.gui_tier == DepotGuiTier::Res2048x1536 &&
        !IsDepotGuiTierInstalled(depot_profile, DepotGuiTier::Res960x640)) {
        patches.ApplySkip2048Patch();
    }

    g_rr3_bias = mod_rr3->load_bias;
    g_crash_ctx.guest_arch = cpu.IsArm32() ? "ARMv7" : "ARM64";
    g_crash_ctx.rr3_sha256 = mod_rr3->sha256_hex;
    g_crash_ctx.patch_summary = patches.FormatSummary(mod_rr3->load_bias);
    std::fprintf(stdout, "[RR3] Loaded libRealRacing3.so (arch=%s, bias=0x%llx, sha256=%.16s..., build=%s, unresolved=%zu, quality=%s, online=%s, verbose=%s)\n",
                 cpu.IsArm32() ? "ARMv7" : "ARM64",
                 static_cast<unsigned long long>(mod_rr3->load_bias),
                 mod_rr3->sha256_hex.c_str(),
                 exact_stock_14_0_1 ? "stock-14.0.1" : (patched_14_0_1 ? "patched-14.0.1" : (cpu.IsArm32() ? "armv7" : "universal")),
                 unresolved.size(),
                 QualityPresetToDisplayName(cfg.quality_preset),
                 cfg.online_mode ? "ON" : "OFF",
                 cfg.verbose_logs ? "ON" : "OFF");
    std::fprintf(stdout, "[RR3] Universal patches: %s\n",
                 patches.FormatSummary(mod_rr3->load_bias).c_str());

    loading_screen.Show(0.62f, TrUtf8(StrId::LoadInitEngine).c_str(), &gles);
    loader.RunInitArrays();
    stamp_load("run_init_arrays", load_t);

    // Locate FrontEnd2::JoystickHighlight::Update and ::Render so the red gamepad glove cursor
    // stays hidden while playing with keyboard/mouse and re-enables automatically when a real
    // physical gamepad is connected (works on unstripped ARM32/ARM64 and stripped ARM64 builds).
    struct GuestPatchSite {
        uint64_t addr = 0;
        uint32_t orig_insn = 0;
        bool is_thumb = false;
    };
    std::vector<GuestPatchSite> highlight_hooks;
    {
        uint64_t upd_va = 0;
        uint64_t rnd_va = 0;
        for (const auto& [nm, va] : mod_rr3->exports) {
            if (nm == "_ZN9FrontEnd217JoystickHighlight6RenderER17fmJoystickManager") {
                rnd_va = va;
            } else if (nm.rfind("_ZN9FrontEnd217JoystickHighlight6UpdateE", 0) == 0) {
                upd_va = va;
            }
        }
        if (!mod_rr3->is_elf32 && (!upd_va || !rnd_va) && mod_rr3->base && mod_rr3->map_size > 64) {
            static constexpr char kNeedle[] = "party_play/pp_red_cursor.png";
            constexpr size_t kNeedleLen = sizeof(kNeedle) - 1;
            const uint8_t* m_begin = mod_rr3->base;
            const uint8_t* found = nullptr;
            size_t pos = 0;
            while (pos + kNeedleLen <= mod_rr3->map_size) {
                const void* hit = std::memchr(m_begin + pos, 'p', mod_rr3->map_size - pos - kNeedleLen + 1);
                if (!hit) break;
                const auto* hp = static_cast<const uint8_t*>(hit);
                if (std::memcmp(hp, kNeedle, kNeedleLen) == 0) {
                    found = hp;
                    break;
                }
                pos = static_cast<size_t>(hp - m_begin) + 1;
            }
            if (found != nullptr) {
                const uint64_t str_va = reinterpret_cast<uint64_t>(found);
                const uint64_t str_page = str_va & ~0xFFFULL;
                const uint32_t str_lo = static_cast<uint32_t>(str_va & 0xFFFULL);
                uint64_t init_ref = 0;
                uint64_t init_seg_end = 0;
                for (const auto& ph : mod_rr3->phdrs) {
                    if (ph.p_type != 1 || (ph.p_flags & 1u) == 0 || ph.p_filesz < 16) continue;
                    const uint64_t seg_lo = mod_rr3->load_bias + ph.p_vaddr;
                    const uint64_t seg_hi = seg_lo + ph.p_filesz;
                    for (uint64_t pc = seg_lo; pc + 8 <= seg_hi; pc += 4) {
                        uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
                        if ((w & 0x9F000000u) != 0x90000000u) continue; // ADRP
                        int64_t imm = static_cast<int64_t>((((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u));
                        if (imm & (1LL << 20)) imm -= (1LL << 21);
                        if ((pc & ~0xFFFULL) + static_cast<uint64_t>(imm << 12) != str_page) continue;
                        for (int k = 1; k <= 6 && pc + static_cast<uint64_t>(k * 4) < seg_hi; ++k) {
                            uint32_t w2 = *reinterpret_cast<const uint32_t*>(pc + static_cast<uint64_t>(k * 4));
                            if ((w2 & 0x7FC00000u) == 0x11000000u && ((w2 >> 10) & 0xFFFu) == str_lo) {
                                init_ref = pc;
                                init_seg_end = seg_hi;
                                break;
                            }
                        }
                        if (init_ref) break;
                    }
                    if (init_ref) break;
                }
                if (init_ref && init_seg_end > init_ref + 16) {
                    const uint64_t scan_end = std::min(init_seg_end - 8, init_ref + 0x2400ULL);
                    for (uint64_t pc = init_ref; pc <= scan_end; pc += 4) {
                        uint32_t w0 = *reinterpret_cast<const uint32_t*>(pc);
                        uint32_t w1 = *reinterpret_cast<const uint32_t*>(pc + 4);
                        if (w0 != 0xF9400D08u || w1 != 0xD63F0100u) continue; // ldr x8,[x8,#0x18]; blr x8
                        uint64_t fn = 0;
                        const uint64_t back_lim = (pc > init_ref + 0x80ULL) ? (pc - 0x80ULL) : init_ref;
                        for (uint64_t b = pc - 4; b >= back_lim; b -= 4) {
                            uint32_t wb = *reinterpret_cast<const uint32_t*>(b);
                            if (wb == 0xD65F03C0u || (wb & 0xFC000000u) == 0x14000000u) break; // ret / b
                            if ((wb & 0xFFC003FFu) == 0xD10003FFu ||
                                (wb & 0x7FC003E0u) == 0x298003E0u ||
                                (wb & 0xFFE00FE0u) == 0xF8000FE0u) {
                                fn = b;
                            }
                            if (b == back_lim) break;
                        }
                        if (!fn) continue;
                        bool has_1e = false;
                        for (uint64_t q = pc; q < std::min(init_seg_end, pc + 0x40ULL); q += 4) {
                            if (*reinterpret_cast<const uint32_t*>(q) == 0x528003C1u) { has_1e = true; break; }
                        }
                        bool has_3f = false;
                        for (uint64_t q = (pc > init_ref + 0x40ULL ? pc - 0x40ULL : init_ref); q < pc; q += 4) {
                            if (*reinterpret_cast<const uint32_t*>(q) == 0x528007E1u) { has_3f = true; break; }
                        }
                        if (has_1e && !upd_va) upd_va = fn;
                        else if (has_3f && !rnd_va) rnd_va = fn;
                    }
                }
            }
        }
        auto add_site = [&](uint64_t va) {
            if (!va) return;
            GuestPatchSite s;
            s.is_thumb = cpu.IsArm32() && ((va & 1ULL) != 0);
            s.addr = va & ~1ULL;
            s.orig_insn = *reinterpret_cast<const uint32_t*>(s.addr);
            highlight_hooks.push_back(s);
        };
        add_site(upd_va);
        add_site(rnd_va);
        if (!highlight_hooks.empty()) {
            std::fprintf(stdout,
                         "[RR3] JoystickHighlight hooks: Update=0x%llx Render=0x%llx (hidden on keyboard/mouse, auto-enabled on gamepad)\n",
                         static_cast<unsigned long long>(upd_va),
                         static_cast<unsigned long long>(rnd_va));
        }
    }

    bool highlight_suppressed = false;
    auto sync_joystick_highlight = [&](bool force) {
        if (highlight_hooks.empty()) return;
        const bool want_suppress =
            (input.ConnectedGamepadCount() == 0 && input.ConnectedWheelCount() == 0);
        if (!force && want_suppress == highlight_suppressed) return;
        highlight_suppressed = want_suppress;
        for (const auto& s : highlight_hooks) {
            uint32_t insn = s.orig_insn;
            if (want_suppress) {
                if (cpu.IsArm32()) {
                    insn = s.is_thumb ? 0xBF004770u : 0xE12FFF1Eu; // bx lr (+ nop for Thumb)
                } else {
                    insn = 0xD65F03C0u; // ret
                }
            }
            *reinterpret_cast<uint32_t*>(s.addr) = insn;
            cpu.InvalidateCodeRange(s.addr, 4);
        }
    };
    sync_joystick_highlight(/*force=*/true);

    // Live F9 toggle to hide/show the in-race HUD (HudLayout + opponent tags + InGameScreen top bar + touch HUD)
    // while leaving pause and career menus untouched.
    struct RaceHudHookSite {
        uint64_t addr = 0;
        uint32_t orig_insn = 0;
        uint32_t hidden_insn = 0;
    };
    std::vector<RaceHudHookSite> race_hud_hooks;
    auto add_ret_hook = [&](uint64_t fn_va) {
        if (!fn_va) return;
        const bool is_thumb = cpu.IsArm32() && ((fn_va & 1ULL) != 0);
        const uint64_t addr = fn_va & ~1ULL;
        const uint32_t ret_insn = cpu.IsArm32() ? (is_thumb ? 0xBF004770u : 0xE12FFF1Eu) : 0xD65F03C0u;
        race_hud_hooks.push_back({addr, *reinterpret_cast<const uint32_t*>(addr), ret_insn});
    };
    bool hide_race_hud = false;
    std::atomic<uint64_t> race_hud_hits{0};
    std::atomic<uint64_t> race_draw_hud_hits{0};
    // Probe HudLayout::Render (and CGlobal::game_DrawHUD) at function entry so Discord Rich Presence
    // detects active racing across all camera angles and even while F9 hides the HUD, without ever
    // false-triggering on the Main Menu's 3D Brands Hatch background.
    const bool hud_layout_probed = patches.fn_hud_layout_render &&
        cpu.InstallFunctionEntryProbe(patches.fn_hud_layout_render, "probe:HudLayout::Render",
            [&](CpuContext&) -> bool {
                race_hud_hits.fetch_add(1, std::memory_order_relaxed);
                return !hide_race_hud;
            });
    const bool game_draw_hud_probed = patches.fn_game_draw_hud &&
        cpu.InstallFunctionEntryProbe(patches.fn_game_draw_hud, "probe:CGlobal::game_DrawHUD",
            [&](CpuContext&) -> bool {
                race_draw_hud_hits.fetch_add(1, std::memory_order_relaxed);
                if (hide_race_hud) {
                    // When F9 skips game_DrawHUD, HudLayout::Render is not reached; count it here.
                    race_hud_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return !hide_race_hud;
            });
    const bool hud_probe_installed = hud_layout_probed || game_draw_hud_probed;
    if (!game_draw_hud_probed) add_ret_hook(patches.fn_game_draw_hud);
    if (!hud_layout_probed) add_ret_hook(patches.fn_hud_layout_render);
    add_ret_hook(patches.fn_hud_setup_opponents);
    if (patches.fn_in_game_show_ui && patches.fn_in_game_hide_ui) {
        const bool show_thumb = cpu.IsArm32() && ((patches.fn_in_game_show_ui & 1ULL) != 0);
        const bool hide_thumb = cpu.IsArm32() && ((patches.fn_in_game_hide_ui & 1ULL) != 0);
        const uint64_t src = patches.fn_in_game_show_ui & ~1ULL;
        const uint64_t dst = patches.fn_in_game_hide_ui & ~1ULL;
        if (!cpu.IsArm32()) {
            const int64_t delta = static_cast<int64_t>(dst) - static_cast<int64_t>(src);
            if (delta >= -(128LL << 20) && delta < (128LL << 20)) {
                const uint32_t br = 0x14000000u | (static_cast<uint32_t>(delta >> 2) & 0x03FFFFFFu);
                race_hud_hooks.push_back({src, *reinterpret_cast<const uint32_t*>(src), br});
            }
        } else if (!show_thumb && !hide_thumb) {
            const int64_t delta = static_cast<int64_t>(dst) - static_cast<int64_t>(src + 8ULL);
            if (delta >= -(32LL << 20) && delta < (32LL << 20)) {
                const uint32_t br = 0xEA000000u | (static_cast<uint32_t>(delta >> 2) & 0x00FFFFFFu);
                race_hud_hooks.push_back({src, *reinterpret_cast<const uint32_t*>(src), br});
            }
        } else if (show_thumb && hide_thumb) {
            const int64_t delta = static_cast<int64_t>(dst) - static_cast<int64_t>(src + 4ULL);
            if ((delta & 1LL) == 0 && delta >= -(16LL << 20) && delta < (16LL << 20)) {
                const uint32_t s = static_cast<uint32_t>((delta >> 24) & 1LL);
                const uint32_t i1 = static_cast<uint32_t>((delta >> 23) & 1LL);
                const uint32_t i2 = static_cast<uint32_t>((delta >> 22) & 1LL);
                const uint32_t j1 = (~(i1 ^ s)) & 1u;
                const uint32_t j2 = (~(i2 ^ s)) & 1u;
                const uint32_t imm10 = static_cast<uint32_t>((delta >> 12) & 0x3FFLL);
                const uint32_t imm11 = static_cast<uint32_t>((delta >> 1) & 0x7FFLL);
                const uint32_t hw1 = 0xF000u | (s << 10) | imm10;
                const uint32_t hw2 = 0x9000u | (j1 << 13) | (j2 << 11) | imm11;
                race_hud_hooks.push_back({src, *reinterpret_cast<const uint32_t*>(src), (hw2 << 16) | hw1});
            }
        }
    }
    auto apply_race_hud_visibility = [&]() {
        for (const auto& s : race_hud_hooks) {
            *reinterpret_cast<uint32_t*>(s.addr) = hide_race_hud ? s.hidden_insn : s.orig_insn;
            cpu.InvalidateCodeRange(s.addr, 4);
        }
    };

    auto req_export = [&](const char* name) -> uint64_t {
        uint64_t addr = loader.FindExport(name);
        if (!addr) std::fprintf(stderr, "[RR3] Missing required export: %s\n", name);
        return addr;
    };

    const uint64_t fn_set_tv = req_export("Java_com_firemint_realracing_MainActivity_SetRunningOnAndroidTv");
    const uint64_t fn_on_create = req_export("Java_com_firemint_realracing_MainActivity_onCreateJNI");
    const uint64_t fn_on_start = req_export("Java_com_firemint_realracing_MainActivity_onStartJNI");
    const uint64_t fn_on_resume = req_export("Java_com_firemint_realracing_MainActivity_onResumeJNI");
    const uint64_t fn_on_focus = req_export("Java_com_firemint_realracing_MainActivity_onWindowFocusChangedJNI");
    const uint64_t fn_view_created = req_export("Java_com_firemint_realracing_MainActivity_onViewCreatedJNI");
    const uint64_t fn_view_changed = req_export("Java_com_firemint_realracing_MainActivity_onViewChangedJNI");
    const uint64_t fn_view_render = req_export("Java_com_firemint_realracing_MainActivity_onViewRenderJNI");
    const uint64_t fn_touch_begin = req_export("Java_com_firemint_realracing_MainActivity_onTouchBeginJNI");
    const uint64_t fn_touch_move = req_export("Java_com_firemint_realracing_MainActivity_onTouchMoveJNI");
    const uint64_t fn_touch_end = req_export("Java_com_firemint_realracing_MainActivity_onTouchEndJNI");

    if (!fn_on_create || !fn_view_created || !fn_view_changed || !fn_view_render) {
        return 1;
    }

    const uint64_t env_ptr = jvm.GetJniEnvGuestPtr();
    const uint64_t act = firemint.MainActivityHandle();

    std::fprintf(stdout, "[RR3] Booting MainActivity lifecycle (%dx%d, render=%dx%d, vsync=%s, aniso=%dx)...\n",
                 cur_w, cur_h, gles.RenderWidth(), gles.RenderHeight(),
                 cfg.vsync ? "ON" : "OFF", cfg.anisotropy);

    int boot_w = gles.RenderWidth();
    int boot_h = gles.RenderHeight();
    bool need_post_boot_promote =
        ComputeBootGuiView(gles.RenderWidth(), gles.RenderHeight(), depot_profile, boot_w, boot_h);
    if (need_post_boot_promote) {
        std::fprintf(stdout, "[RR3] Boot GUI-tier view=%dx%d -> will promote to render=%dx%d after init\n",
                     boot_w, boot_h, gles.RenderWidth(), gles.RenderHeight());
    }

    if (cli_profile_load && cli_profile_svc) {
        cpu.SetProfileMainThreadId(GetCurrentThreadId());
        cpu.ResetSvcProfile();
        cpu.SetSvcProfileEnabled(true);
    }
    loading_screen.Show(0.78f, TrUtf8(StrId::LoadStarting).c_str(), &gles);
    const auto boot_jni_t0 = std::chrono::steady_clock::now();
    if (fn_set_tv) cpu.CallGuest(fn_set_tv, {env_ptr, act, cfg.android_tv_mode ? 1ULL : 0ULL});
    cpu.CallGuest(fn_on_create, {env_ptr, act});
    if (fn_on_start) cpu.CallGuest(fn_on_start, {env_ptr, act});
    if (fn_on_resume) cpu.CallGuest(fn_on_resume, {env_ptr, act});
    if (fn_on_focus) cpu.CallGuest(fn_on_focus, {env_ptr, act, 1ULL});
    cpu.CallGuest(fn_view_created, {env_ptr, act});
    cpu.CallGuest(fn_view_changed, {
        env_ptr, act,
        static_cast<uint64_t>(boot_w),
        static_cast<uint64_t>(boot_h),
        2ULL, 0ULL
    });
    stamp_load("boot_activity_jni", load_t);
    loading_screen.Show(0.90f, TrUtf8(StrId::LoadShadersAssets).c_str(), &gles);

    if (cli_profile_load && cli_profile_svc) {
        const double bjni_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - boot_jni_t0).count();
        cpu.DumpPhaseSvcs("BOOT_JNI", bjni_ms, 10);
        cpu.ResetSvcProfile();
    }
    const auto loop_start = std::chrono::steady_clock::now();
    bool prof_home_logged = false;
    bool prof_race_loading = false;
    bool prof_race_loaded = false;
    bool prof_steady_started = false;
    auto prof_race_tap_t = loop_start;
    auto prof_steady_t = loop_start;
    int prof_boot_frames = 0;
    int prof_load_frames = 0;
    int prof_steady_frames = 0;
    double prof_guest_ms = 0.0;
    double prof_swap_ms = 0.0;
    std::string prof_prev_scene;
    std::string prof_prev_slug;
    int prof_dc_bucket = -1;
    std::vector<double> prof_race_frame_ms;

    std::fprintf(stdout, "[RR3] Entering render loop...\n");
    DiscordRpcClient discord_rpc;
    Rr3PresenceState rpc_state = Rr3PresenceState::Menus;
    std::string rpc_track;
    uint64_t prev_race_hud_hits = 0;
    uint64_t prev_race_cam_hits = bionic.RaceCamHitCount();
    uint64_t prev_menu_usleep_hits = bionic.MenuUsleepHitCount();
    int race_idle_ticks = 0;
    bool last_frame_was_menu = true;
    if (cfg.discord_rpc) {
        discord_rpc.Start(cfg.discord_app_id, BuildRr3DiscordActivity(rpc_state, ""));
    }
    bool running = true;
    bool loading_screen_active = true;
    auto last_loading_paint = std::chrono::steady_clock::now();
    bool mouse_down = false;
    float last_touch_x = 0.0f;
    float last_touch_y = 0.0f;
    int frame = 0;
    const auto run_start = std::chrono::steady_clock::now();
    auto last_frame_t = run_start;
    auto fps_t0 = run_start;
    int fps_frames = 0;
    std::vector<double> steady_frame_ms; // frame durations after initial load (frame > 60)
    ScreenshotWorker screenshot_worker;
    bool pending_screenshot = false;
    bool show_fps_overlay = cfg.show_fps_overlay;
    bool show_input_telemetry = cfg.show_input_telemetry;
    double overlay_ring[120] = {};
    size_t overlay_ring_n = 0;
    size_t overlay_ring_idx = 0;
    auto overlay_t0 = run_start;
    std::string overlay_fps_line;
    std::string overlay_toast;
    auto overlay_toast_until = run_start;
    auto apply_overlay_text = [&]() {
        const bool has_toast = !overlay_toast.empty() &&
            std::chrono::steady_clock::now() < overlay_toast_until;
        if (!has_toast) overlay_toast.clear();
        if (show_fps_overlay && has_toast) {
            gles.SetOverlayText(overlay_fps_line + "\n" + overlay_toast);
        } else if (show_fps_overlay) {
            gles.SetOverlayText(overlay_fps_line);
        } else if (has_toast) {
            gles.SetOverlayText(overlay_toast);
        } else {
            gles.SetOverlayText("");
        }
    };
    auto show_overlay_toast = [&](const std::string& msg, double sec = 2.5) {
        overlay_toast = msg;
        overlay_toast_until = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<int>(sec * 1000.0));
        apply_overlay_text();
    };
    auto refresh_fps_overlay = [&](bool force) {
        if (!show_fps_overlay) {
            overlay_fps_line.clear();
            apply_overlay_text();
            return;
        }
        if (!force && overlay_ring_n == 0) return;
        if (overlay_ring_n == 0) {
            overlay_fps_line = "FPS -- | --.- ms | 1% --";
            apply_overlay_text();
            return;
        }
        double samples[120];
        double sum = 0.0;
        for (size_t i = 0; i < overlay_ring_n; ++i) {
            samples[i] = overlay_ring[i];
            sum += samples[i];
        }
        std::sort(samples, samples + overlay_ring_n);
        const double avg_ms = std::max(0.05, sum / static_cast<double>(overlay_ring_n));
        const size_t p99_i = std::min(overlay_ring_n - 1,
                                      static_cast<size_t>(static_cast<double>(overlay_ring_n) * 0.99));
        const double p99_ms = std::max(0.05, samples[p99_i]);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%.1f FPS | %.1f ms | 1%% %.1f",
                      1000.0 / avg_ms, avg_ms, 1000.0 / p99_ms);
        overlay_fps_line = buf;
        apply_overlay_text();
    };
    if (show_fps_overlay) {
        refresh_fps_overlay(true);
    }

    bool pending_post_resize_sync = false;
    uint64_t pre_resize_scr = 0;
    uint8_t pre_resize_hdr = 0;
    int pending_resize_frames = 0;
    uint64_t tuned_dev_cfg = 0;

    auto do_resize = [&](int target_w, int target_h, const char* tag) {
        if (target_w <= 0 || target_h <= 0) return;
        cur_w = target_w;
        cur_h = target_h;
        bool render_changed = gles.Resize(cur_w, cur_h);
        std::fprintf(stdout, "[RR3] %s -> window=%dx%d (render=%dx%d, aspectChanged=%s)\n",
                     tag, cur_w, cur_h, gles.RenderWidth(), gles.RenderHeight(),
                     render_changed ? "YES" : "NO");
        if (render_changed) {
            if (!cpu.IsArm32() && patches.g_screen_got) {
                auto* pp_scr = *reinterpret_cast<uint64_t**>(patches.g_screen_got);
                pre_resize_scr = pp_scr ? *pp_scr : 0;
                pre_resize_hdr = pre_resize_scr
                    ? *reinterpret_cast<uint8_t*>(pre_resize_scr + patches.scr_hdr_flag_off)
                    : 0;
                pending_post_resize_sync = true;
                pending_resize_frames = 0;
            }
            cpu.CallGuest(fn_view_changed, {
                env_ptr, act,
                static_cast<uint64_t>(gles.RenderWidth()),
                static_cast<uint64_t>(gles.RenderHeight()),
                2ULL, 0ULL
            });
        }
    };

    auto map_mouse_to_render = [&](int mx, int my, float& out_x, float& out_y) {
        int lw = cur_w, lh = cur_h;
        SDL_GetWindowSize(win, &lw, &lh);
        int pw = gles.WindowWidth(), ph = gles.WindowHeight();
        float px = static_cast<float>(mx) * pw / std::max(1, lw);
        float py = static_cast<float>(my) * ph / std::max(1, lh);
        int vx = 0, vy = 0, vw = pw, vh = ph;
        gles.GetPresentRect(vx, vy, vw, vh);
        // Convert top-down pixel coords against present rect (note vy is GL bottom-up; symmetrical for centered rect)
        float nx = std::clamp((px - static_cast<float>(vx)) / std::max(1, vw), 0.0f, 1.0f);
        float ny = std::clamp((py - static_cast<float>(vy)) / std::max(1, vh), 0.0f, 1.0f);
        out_x = nx * gles.RenderWidth();
        out_y = ny * gles.RenderHeight();
    };

    std::vector<TouchSynthEvent> synth_touches;
    auto dispatch_synth_touches = [&](const std::vector<TouchSynthEvent>& evs) {
        for (const auto& ev : evs) {
            if (ev.kind == TouchSynthKind::Begin && fn_touch_begin) {
                cpu.CallGuestTyped(fn_touch_begin, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(ev.pointer_id), GuestCallArg::F32(ev.x), GuestCallArg::F32(ev.y)
                });
            } else if (ev.kind == TouchSynthKind::Move && fn_touch_move) {
                cpu.CallGuestTyped(fn_touch_move, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(ev.pointer_id), GuestCallArg::F32(ev.x), GuestCallArg::F32(ev.y)
                });
            } else if (ev.kind == TouchSynthKind::End && fn_touch_end) {
                cpu.CallGuestTyped(fn_touch_end, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(ev.pointer_id), GuestCallArg::F32(ev.x), GuestCallArg::F32(ev.y), GuestCallArg::I32(1)
                });
            }
        }
    };
    auto sync_mouse_steer_cursor = [&]() {
        SDL_SetRelativeMouseMode(input.IsMouseSteeringActive() ? SDL_TRUE : SDL_FALSE);
    };

    MoviePlayerWin movie_player;
    std::function<void()> movie_on_complete;
    auto finish_movie = [&](bool fire_completion) {
        movie_player.Close();
        audio.SetHostPaused(false);
        auto cb = std::move(movie_on_complete);
        movie_on_complete = nullptr;
        if (fire_completion && cb) cb();
    };
    firemint.SetMoviePlayerCallbacks(
        [&](const std::filesystem::path& host_path, std::function<void()> on_done) -> bool {
            if (movie_player.IsPlaying()) return false;
            if (!movie_player.Open(host_path, true)) return false;
            audio.SetHostPaused(true);
            movie_on_complete = std::move(on_done);
            mouse_down = false;
            input.CancelWheelScroll(synth_touches);
            dispatch_synth_touches(synth_touches);
            input.ResetAllInputs();
            sync_mouse_steer_cursor();
            return true;
        },
        [&]() { finish_movie(false); },
        [&](bool p) { movie_player.SetPaused(p); });

    while (running && !firemint.ShouldExit()) {
        if (movie_player.IsPlaying()) {
            SDL_Event me;
            while (SDL_PollEvent(&me)) {
                if (me.type == SDL_QUIT) {
                    running = false;
                    finish_movie(false);
                    break;
                } else if (me.type == SDL_WINDOWEVENT &&
                           (me.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                            me.window.event == SDL_WINDOWEVENT_RESIZED)) {
                    int nw = 0, nh = 0;
                    SDL_GetWindowSizeInPixels(win, &nw, &nh);
                    if (nw > 0 && nh > 0 && (nw != cur_w || nh != cur_h) && !need_post_boot_promote) {
                        do_resize(nw, nh, "Window resized");
                    }
                } else if (me.type == SDL_MOUSEBUTTONUP && me.button.button == SDL_BUTTON_LEFT) {
                    mouse_down = false;
                } else if (movie_player.ElapsedSeconds() >= 0.35) {
                    if (me.type == SDL_KEYDOWN && !me.key.repeat &&
                        (me.key.keysym.sym == SDLK_ESCAPE ||
                         me.key.keysym.sym == SDLK_SPACE ||
                         me.key.keysym.sym == SDLK_RETURN)) {
                        finish_movie(true);
                        break;
                    } else if (me.type == SDL_MOUSEBUTTONDOWN && me.button.button == SDL_BUTTON_LEFT) {
                        finish_movie(true);
                        break;
                    } else if (me.type == SDL_CONTROLLERBUTTONDOWN &&
                               (me.cbutton.button == SDL_CONTROLLER_BUTTON_A ||
                                me.cbutton.button == SDL_CONTROLLER_BUTTON_B ||
                                me.cbutton.button == SDL_CONTROLLER_BUTTON_START)) {
                        finish_movie(true);
                        break;
                    }
                }
            }
            if (movie_player.IsPlaying()) {
                if (!movie_player.Update()) {
                    finish_movie(true);
                } else if (movie_player.FrameBgra()) {
                    gles.PresentBgraFrame(movie_player.FrameBgra(), movie_player.Width(), movie_player.Height());
                }
                SDL_Delay(4);
            }
            last_frame_t = std::chrono::steady_clock::now();
            continue;
        }

        auto frame_start = std::chrono::steady_clock::now();
        double dt_sec = std::chrono::duration<double>(frame_start - last_frame_t).count();
        double elapsed_total = std::chrono::duration<double>(frame_start - run_start).count();
        last_frame_t = frame_start;

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                running = false;
            } else if (e.type == SDL_WINDOWEVENT &&
                       (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                        e.window.event == SDL_WINDOWEVENT_RESIZED)) {
                int nw = 0, nh = 0;
                SDL_GetWindowSizeInPixels(win, &nw, &nh);
                if (nw > 0 && nh > 0 && (nw != cur_w || nh != cur_h) && !need_post_boot_promote) {
                    do_resize(nw, nh, "Window resized");
                }
            } else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                if (mouse_down && fn_touch_end) {
                    cpu.CallGuestTyped(fn_touch_end, {
                        GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                        GuestCallArg::I32(0), GuestCallArg::F32(last_touch_x), GuestCallArg::F32(last_touch_y), GuestCallArg::I32(1)
                    });
                }
                mouse_down = false;
                input.CancelWheelScroll(synth_touches);
                dispatch_synth_touches(synth_touches);
                input.ResetAllInputs();
                sync_mouse_steer_cursor();
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_MIDDLE &&
                       input.IsMouseSteeringEnabled() && !firemint.IsTextInputActive()) {
                input.CancelWheelScroll(synth_touches);
                dispatch_synth_touches(synth_touches);
                input.ToggleMouseSteering();
                sync_mouse_steer_cursor();
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT && fn_touch_begin) {
                if (!input.IsMouseSteeringActive()) {
                    input.CancelWheelScroll(synth_touches);
                    dispatch_synth_touches(synth_touches);
                    mouse_down = true;
                    float sx = 0.0f, sy = 0.0f;
                    map_mouse_to_render(e.button.x, e.button.y, sx, sy);
                    last_touch_x = sx;
                    last_touch_y = sy;
                    cpu.CallGuestTyped(fn_touch_begin, {
                        GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                        GuestCallArg::I32(0), GuestCallArg::F32(sx), GuestCallArg::F32(sy)
                    });
                }
            } else if (e.type == SDL_MOUSEMOTION) {
                if (input.IsMouseSteeringActive()) {
                    input.OnRelativeMouseMove(e.motion.xrel);
                } else if (mouse_down && fn_touch_move) {
                    float sx = 0.0f, sy = 0.0f;
                    map_mouse_to_render(e.motion.x, e.motion.y, sx, sy);
                    last_touch_x = sx;
                    last_touch_y = sy;
                    cpu.CallGuestTyped(fn_touch_move, {
                        GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                        GuestCallArg::I32(0), GuestCallArg::F32(sx), GuestCallArg::F32(sy)
                    });
                }
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT && mouse_down && fn_touch_end) {
                mouse_down = false;
                float sx = 0.0f, sy = 0.0f;
                map_mouse_to_render(e.button.x, e.button.y, sx, sy);
                cpu.CallGuestTyped(fn_touch_end, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(0), GuestCallArg::F32(sx), GuestCallArg::F32(sy), GuestCallArg::I32(1)
                });
            } else if (e.type == SDL_MOUSEWHEEL) {
                if (cfg.mouse_wheel_scroll && !mouse_down && !input.IsMouseSteeringActive() && !firemint.IsTextInputActive()) {
                    float wx = e.wheel.preciseX;
                    float wy = e.wheel.preciseY;
                    if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                        wx = -wx;
                        wy = -wy;
                    }
                    int mx = 0, my = 0;
                    SDL_GetMouseState(&mx, &my);
                    float sx = 0.0f, sy = 0.0f;
                    map_mouse_to_render(mx, my, sx, sy);
                    input.OnMouseWheel(wx, wy, (SDL_GetModState() & KMOD_SHIFT) != 0,
                                       sx, sy, gles.RenderWidth(), gles.RenderHeight());
                }
            } else if (e.type == SDL_TEXTINPUT && firemint.IsTextInputActive()) {
                firemint.OnTextInput(e.text.text);
            } else if (e.type == SDL_KEYDOWN && firemint.IsTextInputActive() &&
                       e.key.keysym.sym != SDLK_F3 && e.key.keysym.sym != SDLK_F4 &&
                       e.key.keysym.sym != SDLK_F9 && e.key.keysym.sym != SDLK_F10 &&
                       e.key.keysym.sym != SDLK_F11 && e.key.keysym.sym != SDLK_F12) {
                firemint.OnTextKeyDown(e.key.keysym.sym, e.key.keysym.mod);
            } else if (e.type == SDL_KEYUP && firemint.IsTextInputActive()) {
                // Swallow key releases while typing in an in-game text box
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F3) {
                show_fps_overlay = !show_fps_overlay;
                refresh_fps_overlay(true);
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F4) {
                show_input_telemetry = !show_input_telemetry;
                if (!show_input_telemetry) gles.SetInputTelemetry(false, 0.0f, 0.0f, 0.0f);
                show_overlay_toast(show_input_telemetry ? "Input telemetry on" : "Input telemetry off", 1.8);
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F9 &&
                       (!race_hud_hooks.empty() || hud_probe_installed)) {
                hide_race_hud = !hide_race_hud;
                apply_race_hud_visibility();
                show_overlay_toast(hide_race_hud ? "Race HUD hidden" : "Race HUD shown", 1.8);
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F12) {
                pending_screenshot = true;
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                       (e.key.keysym.sym == SDLK_F11 ||
                        (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
                // F11 / Alt+Enter: toggle Fullscreen <-> Windowed
                if (active_mode == WindowMode::Windowed) {
                    SDL_GetWindowSize(win, &saved_win_w, &saved_win_h);
                    apply_window_mode(WindowMode::Fullscreen);
                } else {
                    apply_window_mode(WindowMode::Windowed);
                }
                int nw = 0, nh = 0;
                SDL_GetWindowSizeInPixels(win, &nw, &nh);
                if (nw > 0 && nh > 0 && (nw != cur_w || nh != cur_h)) {
                    do_resize(nw, nh, "Mode toggled");
                }
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F10) {
                // F10: cycle Windowed -> Borderless -> Fullscreen -> Windowed
                if (active_mode == WindowMode::Windowed) {
                    SDL_GetWindowSize(win, &saved_win_w, &saved_win_h);
                    apply_window_mode(WindowMode::Borderless);
                } else if (active_mode == WindowMode::Borderless) {
                    apply_window_mode(WindowMode::Fullscreen);
                } else {
                    apply_window_mode(WindowMode::Windowed);
                }
                int nw = 0, nh = 0;
                SDL_GetWindowSizeInPixels(win, &nw, &nh);
                if (nw > 0 && nh > 0 && (nw != cur_w || nh != cur_h)) {
                    do_resize(nw, nh, "Mode cycled");
                }
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                       patches.race_fov_tanf_lo &&
                       (e.key.keysym.sym == SDLK_LEFTBRACKET ||
                        e.key.keysym.sym == SDLK_RIGHTBRACKET ||
                        e.key.keysym.sym == SDLK_BACKSLASH) &&
                       !input.IsKeyBound(e.key.keysym.sym)) {
                if (e.key.keysym.sym == SDLK_LEFTBRACKET) {
                    camera_fov = std::clamp(camera_fov - 5, 70, 150);
                } else if (e.key.keysym.sym == SDLK_RIGHTBRACKET) {
                    camera_fov = std::clamp(camera_fov + 5, 70, 150);
                } else {
                    camera_fov = 90;
                }
                bionic.SetRaceFovDegrees(camera_fov);
                char fov_msg[48];
                std::snprintf(fov_msg, sizeof(fov_msg), "FOV %d", camera_fov);
                show_overlay_toast(fov_msg, 1.8);
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                       input.IsMouseSteeringEnabled() &&
                       e.key.keysym.sym == SDLK_m && !input.IsKeyBound(SDLK_m)) {
                input.CancelWheelScroll(synth_touches);
                dispatch_synth_touches(synth_touches);
                input.ToggleMouseSteering();
                sync_mouse_steer_cursor();
            } else {
                if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                    e.key.keysym.sym == SDLK_ESCAPE && input.IsMouseSteeringActive()) {
                    input.SetMouseSteeringActive(false);
                    sync_mouse_steer_cursor();
                }
                input.ProcessEvent(e);
            }
        }

        // Scripted test taps / keys / resizes (for automated verification)
        for (auto& tt : timed_taps) {
            float tx = tt.nx * gles.RenderWidth();
            float ty = tt.ny * gles.RenderHeight();
            if (tt.state == 0 && elapsed_total >= tt.sec && fn_touch_begin) {
                std::fprintf(stdout, "[RR3] Auto-tap DOWN at %.1fs (%.0f, %.0f)\n", elapsed_total, tx, ty);
                cpu.CallGuestTyped(fn_touch_begin, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(0), GuestCallArg::F32(tx), GuestCallArg::F32(ty)
                });
                tt.state = 1;
            } else if (tt.state == 1 && elapsed_total >= tt.sec + 0.08 && fn_touch_end) {
                cpu.CallGuestTyped(fn_touch_end, {
                    GuestCallArg::Ptr(env_ptr), GuestCallArg::Ptr(act),
                    GuestCallArg::I32(0), GuestCallArg::F32(tx), GuestCallArg::F32(ty), GuestCallArg::I32(1)
                });
                tt.state = 2;
            }
        }
        for (auto& tk : timed_keys) {
            if (tk.state == 0 && elapsed_total >= tk.start_sec) {
                if (tk.key == SDLK_F3 || tk.key == SDLK_F4 || tk.key == SDLK_F9) {
                    SDL_Event ev{};
                    ev.type = SDL_KEYDOWN;
                    ev.key.keysym.sym = tk.key;
                    SDL_PushEvent(&ev);
                } else {
                    input.SetKeyState(tk.key, true);
                }
                tk.state = 1;
            } else if (tk.state == 1 && elapsed_total >= tk.end_sec) {
                if (tk.key != SDLK_F3 && tk.key != SDLK_F4 && tk.key != SDLK_F9) {
                    input.SetKeyState(tk.key, false);
                }
                tk.state = 2;
            }
        }
        if (switch_mode_sec > 0.0 && !switch_mode_done && elapsed_total >= switch_mode_sec) {
            switch_mode_done = true;
            if (active_mode == WindowMode::Windowed) {
                SDL_GetWindowSize(win, &saved_win_w, &saved_win_h);
            }
            apply_window_mode(switch_mode_target);
            int nw = 0, nh = 0;
            SDL_GetWindowSizeInPixels(win, &nw, &nh);
            if (nw > 0 && nh > 0) {
                do_resize(nw, nh, "Automated mode switch");
            }
        }
        if ((resize_frame > 0 && frame == resize_frame) ||
            (resize_sec > 0.0 && !resize_sec_done && elapsed_total >= resize_sec)) {
            resize_sec_done = true;
            if (resize_w > 0 && resize_h > 0) {
                SDL_SetWindowSize(win, resize_w, resize_h);
                int nw = 0, nh = 0;
                SDL_GetWindowSizeInPixels(win, &nw, &nh);
                do_resize(nw > 0 ? nw : resize_w, nh > 0 ? nh : resize_h, "Automated resize");
            }
        }

        // Newer LTS builds check "enable_optimized_logic" to cache expired LTS event lookups.
        // Leaving it 0 causes millions of per-frame string scans (~16 FPS).
        if (patches.optimized_logic_flag) {
            auto* opt_flag = reinterpret_cast<uint8_t*>(patches.optimized_logic_flag);
            if (*opt_flag == 0) *opt_flag = 1;
        }

        // Pin 3D_SCENE_SCALE to 1.0f so EnterRaceScale keeps native resolution during races
        // and does not shrink menu UI afterward. When Extended Draw Distance is enabled on
        // High or Ultra, also lower pixel/prop thresholds and extend opponent car LOD ranges.
        if (!cpu.IsArm32() && patches.dev_cfg_got && patches.dev_scene_scale_off) {
            const uint64_t dev_cfg = patches.ResolveDeviceSettingsPtr();
            if (dev_cfg && dev_cfg != tuned_dev_cfg) {
                auto* scene_scale = reinterpret_cast<float*>(dev_cfg + patches.dev_scene_scale_off);
                // Wait until DeviceSettings::Init has populated valid values (scene_scale > 0).
                if (*scene_scale > 0.0f && *scene_scale <= 2.0f) {
                    tuned_dev_cfg = dev_cfg;
                    auto* pix_norm = patches.dev_pix_thresh_off
                        ? reinterpret_cast<int32_t*>(dev_cfg + patches.dev_pix_thresh_off)
                        : nullptr;
                    auto* pix_cm_n = patches.dev_pix_thresh_off
                        ? reinterpret_cast<int32_t*>(dev_cfg + patches.dev_pix_thresh_off + 4ULL)
                        : nullptr;
                    auto* pix_cm_h = patches.dev_pix_thresh_off
                        ? reinterpret_cast<int32_t*>(dev_cfg + patches.dev_pix_thresh_off + 8ULL)
                        : nullptr;
                    auto* pix_cm_l = patches.dev_pix_thresh_off
                        ? reinterpret_cast<int32_t*>(dev_cfg + patches.dev_pix_thresh_off + 12ULL)
                        : nullptr;
                    auto* prop_cov = patches.dev_prop_cov_off
                        ? reinterpret_cast<float*>(dev_cfg + patches.dev_prop_cov_off)
                        : nullptr;
                    auto* lemans_hack = patches.dev_lemans_hack_off
                        ? reinterpret_cast<uint8_t*>(dev_cfg + patches.dev_lemans_hack_off)
                        : nullptr;

                    const int32_t orig_pn = pix_norm ? *pix_norm : 0;
                    const float orig_ss = *scene_scale;
                    const float orig_pc = prop_cov ? *prop_cov : 0.0f;

                    *scene_scale = 1.0f;
                    // Each CarLodMapping is {int32_t count, pad, int32_t* lod, int32_t* thr}
                    // ending with sentinel (lod=7 'H', thr=0).
                    struct GuestCarLodMapping {
                        int32_t count;
                        int32_t pad;
                        uint64_t lod_ptr;
                        uint64_t thr_ptr;
                    };
                    auto format_lod_map = [&](uint32_t off) -> std::string {
                        if (!off) return "n/a";
                        auto* m = reinterpret_cast<const GuestCarLodMapping*>(dev_cfg + off);
                        if (m->count < 2 || m->count > 16 || m->lod_ptr < 0x10000ULL || m->thr_ptr < 0x10000ULL) {
                            return "n/a";
                        }
                        const auto* lods = reinterpret_cast<const int32_t*>(m->lod_ptr);
                        const auto* thrs = reinterpret_cast<const int32_t*>(m->thr_ptr);
                        if (lods[m->count - 1] != 7 || thrs[m->count - 1] != 0) return "uninit";
                        std::string s;
                        for (int32_t i = 0; i < m->count - 1; ++i) {
                            if (i > 0) s += ' ';
                            char ch = (lods[i] >= 0 && lods[i] <= 7) ? static_cast<char>('A' + lods[i]) : '?';
                            s += ch;
                            s += ':';
                            s += std::to_string(thrs[i]);
                        }
                        return s;
                    };
                    auto boost_lod_map = [&](uint32_t off, bool ultra_full_detail) -> bool {
                        if (!off) return false;
                        auto* m = reinterpret_cast<GuestCarLodMapping*>(dev_cfg + off);
                        if (m->count < 2 || m->count > 16 || m->lod_ptr < 0x10000ULL || m->thr_ptr < 0x10000ULL) {
                            return false;
                        }
                        auto* lods = reinterpret_cast<int32_t*>(m->lod_ptr);
                        auto* thrs = reinterpret_cast<int32_t*>(m->thr_ptr);
                        if (lods[m->count - 1] != 7 || thrs[m->count - 1] != 0) return false;
                        const int32_t real_cnt = m->count - 1;
                        if (ultra_full_detail || real_cnt == 1) {
                            thrs[0] = 0;
                        } else {
                            thrs[0] = std::max<int32_t>(0, thrs[0] / 4);
                            thrs[1] = 0;
                        }
                        return true;
                    };

                    const std::string orig_opp_lod = format_lod_map(patches.dev_opp_lod_off);
                    if (cfg.extended_draw_distance && cfg.quality_preset == QualityPreset::High) {
                        if (pix_norm) {
                            *pix_norm = std::min(*pix_norm, 2);
                            *pix_cm_n = std::min(*pix_cm_n, 8);
                            *pix_cm_h = std::min(*pix_cm_h, 6);
                            *pix_cm_l = std::min(*pix_cm_l, 12);
                        }
                        if (prop_cov && *prop_cov > 0.002f) *prop_cov = 0.002f;
                        boost_lod_map(patches.dev_opp_lod_off, false);
                        boost_lod_map(patches.dev_wheels_lod_off, false);
                        boost_lod_map(patches.dev_driver_lod_off, false);
                        boost_lod_map(patches.dev_mipmap_lod_off, false);
                    } else if (cfg.extended_draw_distance && cfg.quality_preset == QualityPreset::Ultra) {
                        if (pix_norm) {
                            *pix_norm = 1;
                            *pix_cm_n = std::min(*pix_cm_n, 4);
                            *pix_cm_h = std::min(*pix_cm_h, 3);
                            *pix_cm_l = std::min(*pix_cm_l, 6);
                        }
                        if (prop_cov && *prop_cov > 0.0005f) *prop_cov = 0.0005f;
                        if (lemans_hack) *lemans_hack = 0;
                        boost_lod_map(patches.dev_opp_lod_off, true);
                        boost_lod_map(patches.dev_wheels_lod_off, true);
                        boost_lod_map(patches.dev_driver_lod_off, true);
                        boost_lod_map(patches.dev_mipmap_lod_off, true);
                    }
                    const std::string new_opp_lod = format_lod_map(patches.dev_opp_lod_off);
                    std::fprintf(stdout,
                                 "[RR3] DeviceSettings tuned (%s, extDraw=%s): 3D_SCENE_SCALE %.2f->%.2f, "
                                 "PIXEL_THRESHOLD %d->%d, PROP_MIN_COVERAGE %.4f->%.4f, "
                                 "OPP_LOD [%s] -> [%s], WHEELS [%s]\n",
                                 QualityPresetToDisplayName(cfg.quality_preset),
                                 cfg.extended_draw_distance ? "ON" : "OFF",
                                 orig_ss, *scene_scale,
                                 orig_pn, pix_norm ? *pix_norm : 0,
                                 orig_pc, prop_cov ? *prop_cov : 0.0f,
                                 orig_opp_lod.c_str(), new_opp_lod.c_str(),
                                 format_lod_map(patches.dev_wheels_lod_off).c_str());
                }
            }
        }

        // Promote boot GUI-tier view to actual render_w x render_h after AssetDownloadService finishes (frame 12)
        if (need_post_boot_promote && frame == 12) {
            need_post_boot_promote = false;
            std::fprintf(stdout, "[RR3] Post-boot promote -> render=%dx%d\n", gles.RenderWidth(), gles.RenderHeight());
            if (!cpu.IsArm32() && patches.g_screen_got) {
                auto* pp_scr = *reinterpret_cast<uint64_t**>(patches.g_screen_got);
                pre_resize_scr = pp_scr ? *pp_scr : 0;
                pre_resize_hdr = pre_resize_scr
                    ? *reinterpret_cast<uint8_t*>(pre_resize_scr + patches.scr_hdr_flag_off)
                    : 0;
                pending_post_resize_sync = true;
                pending_resize_frames = 0;
            }
            cpu.CallGuest(fn_view_changed, {
                env_ptr, act,
                static_cast<uint64_t>(gles.RenderWidth()),
                static_cast<uint64_t>(gles.RenderHeight()),
                2ULL, 0ULL
            });
        }

        // Update keyboard steering ramp, wheel scroll, gamepad rumble, and dispatch inputs
        sync_joystick_highlight(/*force=*/false);
        input.UpdateFrame(static_cast<float>(dt_sec));
        if (frame >= 5) {
            if (input.StepWheelScroll(static_cast<float>(dt_sec), synth_touches)) {
                dispatch_synth_touches(synth_touches);
            }
            input.DispatchToGuest(cpu, loader, jvm, act);
        }

        firemint.PumpGlCallbacks();

        if (cli_profile_slow) {
            cpu.SetSvcProfileEnabled(true);
            cpu.ResetSvcProfile();
        }
        gles.ResetFrameCounters();
        const uint64_t pre_menu_hits = bionic.MenuUsleepHitCount();
        bionic.SetRaceFovActive(!last_frame_was_menu && vfs.LastTrackScene() == "race");
        const auto guest_t0 = std::chrono::steady_clock::now();
        cpu.CallGuest(fn_view_render, {env_ptr, act, 2ULL, 0ULL});
        const auto guest_t1 = std::chrono::steady_clock::now();
        last_frame_was_menu = (bionic.MenuUsleepHitCount() != pre_menu_hits);
        if (pending_post_resize_sync && !cpu.IsArm32() && patches.g_screen_got) {
            ++pending_resize_frames;
            auto* pp_scr = *reinterpret_cast<uint64_t**>(patches.g_screen_got);
            uint64_t cur_scr = pp_scr ? *pp_scr : 0;
            // onViewChangedJNI executes Display::SetScreen asynchronously during fn_view_render.
            // Wait until Display::SetScreen has replaced mtScreenGL with the new render width,
            // then sync graphics viewport, FBO cache, HDR flag, and drop any stale pause-blur RT.
            int scr_w = cur_scr ? *reinterpret_cast<int32_t*>(cur_scr + 8ULL) : 0;
            if ((cur_scr && scr_w == gles.RenderWidth()) || pending_resize_frames >= 600) {
                pending_post_resize_sync = false;
                if (cur_scr) {
                    if (pre_resize_hdr) {
                        *reinterpret_cast<uint8_t*>(cur_scr + patches.scr_hdr_flag_off) = pre_resize_hdr;
                    }
                    // Free any pause-blur RT captured during the transitional resize frame
                    // so MainMenuManager::Render recreates it at the new viewport size next frame.
                    uint64_t scr_vt = *reinterpret_cast<uint64_t*>(cur_scr);
                    uint64_t fn_clear_blur = scr_vt
                        ? *reinterpret_cast<uint64_t*>(scr_vt + patches.scr_clear_blur_vtable_off)
                        : 0;
                    uint64_t blur_rt = *reinterpret_cast<uint64_t*>(cur_scr + patches.scr_blur_rt_off);
                    if (blur_rt && fn_clear_blur) {
                        cpu.CallGuest(fn_clear_blur, {cur_scr});
                    }
                }
                if (patches.g_gfx_got) {
                    auto* pp_gfx = *reinterpret_cast<uint64_t**>(patches.g_gfx_got);
                    uint64_t g_gfx = pp_gfx ? *pp_gfx : 0;
                    if (g_gfx) {
                        if (patches.gfx_fbo_cache_off) {
                            *reinterpret_cast<uint64_t*>(g_gfx + patches.gfx_fbo_cache_off) = 0;
                            *reinterpret_cast<uint64_t*>(g_gfx + patches.gfx_fbo_cache_off + 8ULL) = 0;
                            *reinterpret_cast<uint32_t*>(g_gfx + patches.gfx_fbo_cache_off + 16ULL) = 0;
                        }
                        uint64_t vtable = *reinterpret_cast<uint64_t*>(g_gfx);
                        uint64_t fn_set_vp = vtable
                            ? *reinterpret_cast<uint64_t*>(vtable + patches.gfx_set_vp_vtable_off)
                            : 0;
                        if (fn_set_vp) {
                            cpu.CallGuest(fn_set_vp, {
                                g_gfx, 0ULL, 0ULL,
                                static_cast<uint64_t>(gles.RenderWidth()),
                                static_cast<uint64_t>(gles.RenderHeight())
                            });
                        }
                    }
                }
            }
        }
        if (!cpu.IsArm32() && patches.g_gui_layout_got && patches.g_screen_got &&
            patches.fn_gui_set_dims && patches.fn_screen_set_vp && patches.fn_screen_set_clip &&
            !need_post_boot_promote && !pending_post_resize_sync && frame > 20) {
            // Guard against post-race / mid-race controller-connect GuiLayout shrink:
            // keep GuiLayout dimensions synced to the active render viewport.
            auto* pp_layout = *reinterpret_cast<uint64_t**>(patches.g_gui_layout_got);
            auto* pp_scr = *reinterpret_cast<uint64_t**>(patches.g_screen_got);
            uint64_t layout = pp_layout ? *pp_layout : 0;
            uint64_t cur_scr = pp_scr ? *pp_scr : 0;
            if (layout && cur_scr) {
                const int lw = *reinterpret_cast<int32_t*>(layout + 8ULL);
                const int lh = *reinterpret_cast<int32_t*>(layout + 12ULL);
                const int rw = gles.RenderWidth();
                const int rh = gles.RenderHeight();
                if (lw > 0 && lh > 0 && (lw != rw || lh != rh)) {
                    cpu.CallGuest(patches.fn_gui_set_dims,
                                  {layout, static_cast<uint64_t>(rw), static_cast<uint64_t>(rh)});
                    cpu.CallGuest(patches.fn_screen_set_vp,
                                  {cur_scr, 0ULL, 0ULL, static_cast<uint64_t>(rw), static_cast<uint64_t>(rh)});
                    cpu.CallGuest(patches.fn_screen_set_clip,
                                  {cur_scr, 0ULL, 0ULL, static_cast<uint64_t>(rw), static_cast<uint64_t>(rh)});
                    if (IsVerboseLogging()) {
                        std::fprintf(stdout, "[RR3] Restored drifted GuiLayout %dx%d -> %dx%d\n", lw, lh, rw, rh);
                    }
                }
            }
        }
        ++frame;
        ++fps_frames;

        auto dump_now = [&](const std::string& p) {
            std::vector<uint8_t> rgba;
            int dw = 0, dh = 0;
            if (gles.ReadPixelsRgba(rgba, dw, dh, cli_dump_backbuffer)) {
                bool ok = SaveRgbaPng(p, rgba.data(), dw, dh);
                std::fprintf(stdout, "[RR3] Dumped frame %d @%.1fs (%dx%d, drawCalls=%llu) -> %s (%s)\n",
                             frame, elapsed_total, dw, dh,
                             static_cast<unsigned long long>(gles.DrawCallCount()),
                             p.c_str(), ok ? "OK" : "FAILED");
            }
        };
        for (const auto& [df, dp] : dump_frames) {
            if (df == frame && !dp.empty()) dump_now(dp);
        }
        for (auto& td : timed_dumps) {
            if (!td.done && elapsed_total >= td.sec) {
                td.done = true;
                dump_now(td.path);
            }
        }
        if (pending_screenshot) {
            pending_screenshot = false;
            std::vector<uint8_t> rgba;
            int sw = 0, sh = 0;
            if (gles.ReadPixelsRgba(rgba, sw, sh, true, false)) {
                const auto shot_path = MakeScreenshotPath(GetPortBaseDir());
                if (screenshot_worker.Enqueue(shot_path, std::move(rgba), sw, sh)) {
                    show_overlay_toast("Saved " + shot_path.filename().string());
                } else {
                    show_overlay_toast("Screenshot queue busy");
                }
            } else {
                show_overlay_toast("Screenshot failed");
            }
        }

        if (show_input_telemetry) {
            float tel_steer = 0.0f, tel_throttle = 0.0f, tel_brake = 0.0f;
            input.CurrentTelemetry(tel_steer, tel_throttle, tel_brake);
            gles.SetInputTelemetry(true, tel_steer, tel_throttle, tel_brake);
        }

        const auto swap_t0 = std::chrono::steady_clock::now();
        if (loading_screen_active) {
            const bool game_ready = !need_post_boot_promote && gles.DrawCallCount() >= 1 && frame >= 13;
            if (game_ready) {
                loading_screen_active = false;
                loading_screen.Shutdown();
                gles.SwapBuffers();
            } else if (std::chrono::duration<double>(swap_t0 - last_loading_paint).count() >= 0.05) {
                const float pct = std::min(0.99f, 0.90f + 0.09f * (static_cast<float>(std::min(frame, 13)) / 13.0f));
                loading_screen.Show(pct, TrUtf8(StrId::LoadShadersAssets).c_str(), &gles, false);
                last_loading_paint = swap_t0;
            }
        } else {
            gles.SwapBuffers();
        }
        auto frame_end = std::chrono::steady_clock::now();
        double frame_ms = std::chrono::duration<double, std::milli>(frame_end - frame_start).count();
        if (cli_profile_load) {
            const double g_ms = std::chrono::duration<double, std::milli>(guest_t1 - guest_t0).count();
            const double s_ms = std::chrono::duration<double, std::milli>(frame_end - swap_t0).count();
            prof_guest_ms += g_ms;
            prof_swap_ms += s_ms;
            const std::string cur_scene = vfs.LastTrackScene();
            const std::string cur_slug = vfs.LastRaceTrackSlug();
            const uint64_t cur_dc = gles.DrawCallCount();
            const double t_proc = std::chrono::duration<double>(frame_end - proc_start).count();
            const int dc_bucket = (cur_dc >= 400) ? 2 : (cur_dc >= 80 ? 1 : 0);
            if (cur_scene != prof_prev_scene || cur_slug != prof_prev_slug || dc_bucket != prof_dc_bucket) {
                std::fprintf(stdout, "[LOAD] t=%.3fs frame=%d scene=%s slug=%s dc=%llu\n",
                             t_proc, frame, cur_scene.c_str(), cur_slug.c_str(),
                             static_cast<unsigned long long>(cur_dc));
                prof_prev_scene = cur_scene;
                prof_prev_slug = cur_slug;
                prof_dc_bucket = dc_bucket;
            }
            if (!prof_home_logged) {
                ++prof_boot_frames;
                if (cur_dc >= 80 && frame > 100) {
                    prof_home_logged = true;
                    const double boot_wall_ms = std::chrono::duration<double, std::milli>(frame_end - loop_start).count();
                    std::fprintf(stdout, "[LOAD] HOME_READY t_proc=%.3fs loop=%.1fms frames=%d guest=%.1fms swap=%.1fms dc=%llu\n",
                                 t_proc, boot_wall_ms, prof_boot_frames, prof_guest_ms, prof_swap_ms,
                                 static_cast<unsigned long long>(cur_dc));
                    if (cli_profile_svc) {
                        cpu.DumpPhaseSvcs("BOOT_TO_HOME", boot_wall_ms, 15);
                        cpu.ResetSvcProfile();
                    }
                    prof_guest_ms = 0.0;
                    prof_swap_ms = 0.0;
                }
            } else if (!prof_race_loading && !prof_race_loaded && elapsed_total >= 39.0) {
                prof_race_loading = true;
                prof_race_tap_t = frame_end;
                prof_load_frames = 0;
                prof_guest_ms = 0.0;
                prof_swap_ms = 0.0;
                if (cli_profile_svc) cpu.ResetSvcProfile();
            } else if (prof_race_loading && !prof_race_loaded) {
                ++prof_load_frames;
                if (cur_slug == "cota" && cur_dc >= 400) {
                    prof_race_loaded = true;
                    prof_race_loading = false;
                    const double load_ms = std::chrono::duration<double, std::milli>(frame_end - prof_race_tap_t).count();
                    std::fprintf(stdout, "[LOAD] TRACK_READY t_proc=%.3fs track_load=%.1fms frames=%d guest=%.1fms swap=%.1fms dc=%llu\n",
                                 t_proc, load_ms, prof_load_frames, prof_guest_ms, prof_swap_ms,
                                 static_cast<unsigned long long>(cur_dc));
                    if (cli_profile_svc) {
                        cpu.DumpPhaseSvcs("TRACK_LOAD", load_ms, 15);
                        cpu.ResetSvcProfile();
                    }
                    prof_guest_ms = 0.0;
                    prof_swap_ms = 0.0;
                }
            } else if (prof_race_loaded && elapsed_total >= 55.0 && cur_dc >= 400) {
                if (!prof_steady_started) {
                    prof_steady_started = true;
                    prof_steady_t = frame_end;
                    prof_steady_frames = 0;
                    prof_guest_ms = 0.0;
                    prof_swap_ms = 0.0;
                    prof_race_frame_ms.clear();
                    if (cli_profile_svc) cpu.ResetSvcProfile();
                } else {
                    ++prof_steady_frames;
                    prof_race_frame_ms.push_back(frame_ms);
                }
            }
        }
        if (cli_profile_slow && frame_ms >= 200.0 && frame >= 20) {
            cpu.DumpTopSvcs(frame, frame_ms, 8);
        }
        if (cfg.fps_cap > 0) {
            double target_ms = 1000.0 / cfg.fps_cap;
            if (frame_ms < target_ms) {
                double rem = target_ms - frame_ms;
                if (rem > 2.0) std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(rem - 1.0)));
                while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frame_start).count() < target_ms) {
                    std::this_thread::yield();
                }
                frame_end = std::chrono::steady_clock::now();
                frame_ms = std::chrono::duration<double, std::milli>(frame_end - frame_start).count();
            }
        }
        if (frame > 60 && frame_ms < 250.0) {
            steady_frame_ms.push_back(frame_ms);
        }
        overlay_ring[overlay_ring_idx] = std::max(0.05, frame_ms);
        overlay_ring_idx = (overlay_ring_idx + 1) % 120;
        if (overlay_ring_n < 120) ++overlay_ring_n;
        if (show_fps_overlay &&
            std::chrono::duration<double>(frame_end - overlay_t0).count() >= 0.25) {
            refresh_fps_overlay(false);
            overlay_t0 = frame_end;
        } else if (!overlay_toast.empty() && frame_end >= overlay_toast_until) {
            apply_overlay_text();
        }

        double elapsed = std::chrono::duration<double>(frame_end - fps_t0).count();
        if (elapsed >= 1.0) {
            double fps = fps_frames / elapsed;
            char title[192];
            std::snprintf(title, sizeof(title),
                          "Real Racing 3 PC [%s]%s | F3:FPS F4:Input F9:HUD F10:Mode F11:FS F12:Shot",
                          WindowModeToString(active_mode),
                          input.IsMouseSteeringActive() ? " | MouseSteer:ON (M/MidClick)" : "");
            SDL_SetWindowTitle(win, title);
            if (cfg.discord_rpc) {
                const uint64_t cur_hud_hits = race_hud_hits.load(std::memory_order_relaxed);
                const uint64_t cur_draw_hud_hits = race_draw_hud_hits.load(std::memory_order_relaxed);
                const uint64_t cur_cam_hits = bionic.RaceCamHitCount();
                const uint64_t cur_menu_hits = bionic.MenuUsleepHitCount();
                const bool hud_active = (cur_hud_hits != prev_race_hud_hits);
                const bool cam_active = (cur_cam_hits != prev_race_cam_hits);
                const bool menu_active = (cur_menu_hits != prev_menu_usleep_hits);
                const std::string scene = vfs.LastTrackScene();
                const bool race_active = hud_probe_installed
                    ? (hud_layout_probed ? hud_active : (cur_draw_hud_hits != prev_race_hud_hits))
                    : cam_active;
                if (race_active) {
                    race_idle_ticks = 0;
                } else if (rpc_state == Rr3PresenceState::Racing) {
                    ++race_idle_ticks;
                }
                prev_race_hud_hits = hud_layout_probed ? cur_hud_hits : cur_draw_hud_hits;
                prev_race_cam_hits = cur_cam_hits;
                prev_menu_usleep_hits = cur_menu_hits;

                Rr3PresenceState next_state = rpc_state;
                if (race_active) {
                    next_state = Rr3PresenceState::Racing;
                } else if (scene == "garage") {
                    next_state = Rr3PresenceState::Garage;
                } else if (menu_active || scene == "menu" ||
                           (hud_probe_installed && rpc_state == Rr3PresenceState::Racing && race_idle_ticks >= 2)) {
                    next_state = Rr3PresenceState::Menus;
                }
                const std::string next_track =
                    (next_state == Rr3PresenceState::Racing) ? vfs.LastRaceTrackSlug() : std::string();
                if (next_state != rpc_state || next_track != rpc_track) {
                    const bool reset_timer = (next_state == Rr3PresenceState::Racing) &&
                                             (rpc_state != Rr3PresenceState::Racing || next_track != rpc_track);
                    rpc_state = next_state;
                    rpc_track = next_track;
                    auto act = BuildRr3DiscordActivity(rpc_state, rpc_track);
                    if (IsVerboseLogging() || cli_profile_load) {
                        std::fprintf(stdout, "[DISCORD] Presence -> %s (scene=%s track=%s hud=%llu drawHud=%llu cam=%llu menu=%d dc=%llu)\n",
                                     act.state.c_str(), scene.c_str(), next_track.c_str(),
                                     static_cast<unsigned long long>(cur_hud_hits),
                                     static_cast<unsigned long long>(cur_draw_hud_hits),
                                     static_cast<unsigned long long>(cur_cam_hits),
                                     menu_active ? 1 : 0,
                                     static_cast<unsigned long long>(gles.DrawCallCount()));
                    }
                    discord_rpc.UpdateActivity(act, reset_timer);
                }
            }
            if (IsVerboseLogging()) {
                std::fprintf(stdout, "[RR3] t=%.1fs frame=%d fps=%.1f drawCalls=%llu\n",
                             elapsed_total, frame, fps, static_cast<unsigned long long>(gles.DrawCallCount()));
            }
            fps_t0 = frame_end;
            fps_frames = 0;
        }

        if ((max_frames > 0 && frame >= max_frames) ||
            (max_seconds > 0.0 && elapsed_total >= max_seconds)) {
            std::fprintf(stdout, "[RR3] Reached stop limit (frame=%d, t=%.1fs), exiting cleanly.\n",
                         frame, elapsed_total);
            break;
        }
    }

    if (cli_profile_load && prof_steady_started && !prof_race_frame_ms.empty()) {
        const double steady_wall = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - prof_steady_t).count();
        std::vector<double> rs = prof_race_frame_ms;
        std::sort(rs.begin(), rs.end());
        double rsum = 0.0;
        for (double v : rs) rsum += v;
        double ravg = rsum / rs.size();
        double rp99 = rs[static_cast<size_t>(rs.size() * 0.99)];
        std::fprintf(stdout,
                     "[LOAD] STEADY_RACE (%zu frames, %.1fms): avg=%.1f FPS (%.2fms), 1%% low=%.1f FPS (%.2fms) | guest=%.2fms/f swap=%.2fms/f\n",
                     rs.size(), steady_wall, 1000.0 / ravg, ravg, 1000.0 / rp99, rp99,
                     prof_guest_ms / rs.size(), prof_swap_ms / rs.size());
        if (cli_profile_svc) {
            cpu.DumpPhaseSvcs("STEADY_RACE", steady_wall, 15);
        }
    }
    if (!steady_frame_ms.empty()) {
        std::vector<double> sorted = steady_frame_ms;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;
        for (double v : sorted) sum += v;
        double avg_ms = sum / sorted.size();
        double p99_ms = sorted[static_cast<size_t>(sorted.size() * 0.99)];
        std::fprintf(stdout, "[RR3] Benchmark (%zu steady frames): avg=%.1f FPS (%.2f ms), 1%% low=%.1f FPS (%.2f ms), best=%.2f ms\n",
                     sorted.size(), 1000.0 / avg_ms, avg_ms, 1000.0 / p99_ms, p99_ms, sorted.front());
    }
    std::fprintf(stdout, "[RR3] Audio summary: OpenSL framesPlayed=%llu enqueues=%llu (%dHz %dch)\n",
                 static_cast<unsigned long long>(audio.FramesPlayed()),
                 static_cast<unsigned long long>(audio.EnqueueCount()),
                 audio.SampleRate(), audio.Channels());

    movie_player.Close();
    audio.SetHostPaused(false);
    SDL_SetRelativeMouseMode(SDL_FALSE);
    screenshot_worker.Shutdown();
    discord_rpc.Shutdown();
    input.Shutdown();
    audio.Shutdown();
    gles.Shutdown();
    SDL_DestroyWindow(win);
    SDL_Quit();
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(0);
}
