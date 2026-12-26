#include "configurator.h"
#include "config.h"
#include "dist_tools.h"
#include "i18n.h"
#include "updater.h"
#include "../assets/rr3_icon.h"
#include "../assets/teto_assets.h"

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <objidl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <gdiplus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

// Theme colors (solid fills, no gradients)
constexpr COLORREF kColSidebar     = RGB(15, 15, 16);    // #0F0F10 sidebar rail
constexpr COLORREF kColBg          = RGB(20, 20, 21);    // #141415 main pane
constexpr COLORREF kColCard        = RGB(26, 26, 28);    // #1A1A1C card surface
constexpr COLORREF kColRaised      = RGB(35, 35, 38);    // #232326 controls / inputs
constexpr COLORREF kColRaisedHov   = RGB(45, 45, 49);    // #2D2D31 hover
constexpr COLORREF kColRaisedPress = RGB(30, 30, 33);    // #1E1E21 pressed
constexpr COLORREF kColSegActive   = RGB(52, 52, 57);    // #343439 active segment
constexpr COLORREF kColAccent      = RGB(47, 129, 247);  // #2F81F7 accent blue
constexpr COLORREF kColAccentHov   = RGB(68, 147, 248);  // #4493F8
constexpr COLORREF kColGreen       = RGB(76, 195, 138);  // #4CC38A ok
constexpr COLORREF kColAmber       = RGB(229, 164, 59);  // #E5A43B warning
constexpr COLORREF kColRed         = RGB(229, 72, 77);   // #E5484D error
constexpr COLORREF kColText        = RGB(237, 237, 237); // #EDEDED primary text
constexpr COLORREF kColSecondary   = RGB(161, 161, 166); // #A1A1A6 secondary text
constexpr COLORREF kColMuted       = RGB(122, 122, 129); // #7A7A81 muted text

// Alternate palette (#ff0045, #06053b, #eda7ba, #d924d5, #3f4750 + blush tints)
constexpr COLORREF kAltCrimson     = RGB(255, 0, 69);    // #ff0045 red accent
constexpr COLORREF kAltNavy        = RGB(6, 5, 59);      // #06053b primary text
constexpr COLORREF kAltPink        = RGB(237, 167, 186); // #eda7ba pink rail
constexpr COLORREF kAltMagenta     = RGB(217, 36, 213);  // #d924d5 hover / listening accent
constexpr COLORREF kAltSlate       = RGB(63, 71, 80);    // #3f4750 secondary text
constexpr COLORREF kAltBlushBg     = RGB(251, 232, 238); // #FBE8EE main background
constexpr COLORREF kAltBlushCard   = RGB(255, 248, 250); // #FFF8FA cards
constexpr COLORREF kAltBlushCtrl   = RGB(246, 217, 226); // #F6D9E2 controls / inputs
constexpr COLORREF kAltBlushCtrlHv = RGB(240, 194, 209); // #F0C2D1 control hover

struct ThemePalette {
    bool alt = false;
    bool light = false;
    bool winter = false;
    bool IsLightMode() const { return alt || light; }
    COLORREF caption = kColSidebar;
    COLORREF sidebar = kColSidebar;
    COLORREF bg = kColBg;
    COLORREF card = kColCard;
    COLORREF raised = kColRaised;
    COLORREF raised_hov = kColRaisedHov;
    COLORREF raised_press = kColRaisedPress;
    COLORREF seg_track = RGB(17, 17, 19);
    COLORREF seg_active = kColSegActive;
    COLORREF seg_active_fg = kColText;
    COLORREF nav_active = RGB(30, 30, 34);
    COLORREF nav_active_fg = kColText;
    COLORREF nav_hov = RGB(23, 23, 26);
    COLORREF nav_ind = kColAccent;
    COLORREF accent = kColAccent;
    COLORREF accent_hov = kColAccentHov;
    COLORREF accent_alt = kColAccent;
    COLORREF primary_bg = RGB(237, 237, 239);
    COLORREF primary_hov = RGB(252, 252, 253);
    COLORREF primary_press = RGB(214, 214, 218);
    COLORREF primary_fg = RGB(17, 17, 19);
    COLORREF toggle_off = RGB(52, 52, 58);
    COLORREF toggle_off_hov = RGB(64, 64, 71);
    COLORREF toggle_on = kColAccent;
    COLORREF toggle_on_hov = kColAccentHov;
    COLORREF toggle_knob = RGB(245, 245, 247);
    COLORREF popup_bg = RGB(30, 30, 34);
    COLORREF popup_hov = RGB(48, 48, 54);
    COLORREF popup_fg = kColText;
    COLORREF text = kColText;           // text on page bg / sidebar
    COLORREF secondary = kColSecondary; // secondary text on page bg / sidebar
    COLORREF muted = kColMuted;         // muted text on page bg / sidebar
    COLORREF card_text = kColText;      // primary text inside grouped cards
    COLORREF card_sub = kColMuted;      // subtitle text inside grouped cards
    COLORREF ctrl_text = kColText;      // text inside buttons / dropdowns / inputs
    COLORREF border_col = RGB(255, 255, 255);
    COLORREF card_border_col = RGB(255, 255, 255);
    COLORREF divider_col = RGB(255, 255, 255);
    BYTE border_alpha = 22;
    BYTE card_border_alpha = 20;
    BYTE divider_alpha = 18;
    BYTE border_hov_alpha = 40;

    static ThemePalette Make(const std::string& theme) {
        ThemePalette p;
        if (theme == "winter") {
            // Keep the standard dark palette; winter mode adds falling snow and music.
            p.winter = true;
            return p;
        }
        if (theme == "light") {
            p.light = true;
            p.caption = RGB(242, 242, 245);
            p.sidebar = RGB(242, 242, 245);
            p.bg = RGB(248, 248, 250);
            p.card = RGB(255, 255, 255);
            p.raised = RGB(236, 236, 240);
            p.raised_hov = RGB(226, 226, 232);
            p.raised_press = RGB(214, 214, 222);
            p.seg_track = RGB(234, 234, 239);
            p.seg_active = RGB(255, 255, 255);
            p.seg_active_fg = RGB(24, 24, 27);
            p.nav_active = RGB(228, 228, 233);
            p.nav_active_fg = RGB(24, 24, 27);
            p.nav_hov = RGB(235, 235, 240);
            p.nav_ind = kColAccent;
            p.accent = kColAccent;
            p.accent_hov = RGB(37, 108, 224);
            p.accent_alt = kColAccent;
            p.primary_bg = RGB(24, 24, 27);
            p.primary_hov = RGB(44, 44, 50);
            p.primary_press = RGB(12, 12, 14);
            p.primary_fg = RGB(255, 255, 255);
            p.toggle_off = RGB(205, 205, 212);
            p.toggle_off_hov = RGB(188, 188, 198);
            p.toggle_on = kColAccent;
            p.toggle_on_hov = RGB(37, 108, 224);
            p.toggle_knob = RGB(255, 255, 255);
            p.popup_bg = RGB(255, 255, 255);
            p.popup_hov = RGB(236, 236, 242);
            p.popup_fg = RGB(24, 24, 27);
            p.text = RGB(24, 24, 27);
            p.secondary = RGB(82, 82, 91);
            p.muted = RGB(113, 113, 122);
            p.card_text = RGB(24, 24, 27);
            p.card_sub = RGB(105, 105, 114);
            p.ctrl_text = RGB(24, 24, 27);
            p.border_col = RGB(0, 0, 0);
            p.card_border_col = RGB(0, 0, 0);
            p.divider_col = RGB(0, 0, 0);
            p.border_alpha = 26;
            p.card_border_alpha = 22;
            p.divider_alpha = 18;
            p.border_hov_alpha = 48;
            return p;
        }
        if (theme != "teto") return p;
        // Alternate pink/red theme: pink rail and titlebar, light blush background,
        // white cards, red accents, dark navy text, slate labels, magenta hover.
        p.alt = true;
        p.caption = kAltPink;
        p.sidebar = kAltPink;
        p.bg = kAltBlushBg;
        p.card = kAltBlushCard;
        p.raised = kAltBlushCtrl;
        p.raised_hov = kAltBlushCtrlHv;
        p.raised_press = kAltPink;
        p.seg_track = kAltBlushCtrl;
        p.seg_active = kAltCrimson;
        p.seg_active_fg = RGB(255, 255, 255);
        p.nav_active = kAltCrimson;
        p.nav_active_fg = RGB(255, 255, 255);
        p.nav_hov = kAltBlushCard;
        p.nav_ind = RGB(255, 255, 255);
        p.accent = kAltCrimson;
        p.accent_hov = kAltMagenta;
        p.accent_alt = kAltMagenta;
        p.primary_bg = kAltCrimson;
        p.primary_hov = kAltMagenta;
        p.primary_press = kAltNavy;
        p.primary_fg = RGB(255, 255, 255);
        p.toggle_off = kAltSlate;
        p.toggle_off_hov = kAltNavy;
        p.toggle_on = kAltCrimson;
        p.toggle_on_hov = kAltMagenta;
        p.toggle_knob = RGB(255, 255, 255);
        p.popup_bg = kAltBlushCard;
        p.popup_hov = kAltCrimson;
        p.popup_fg = kAltNavy;
        p.text = kAltNavy;
        p.secondary = kAltSlate;
        p.muted = kAltSlate;
        p.card_text = kAltNavy;
        p.card_sub = kAltSlate;
        p.ctrl_text = kAltNavy;
        p.border_col = kAltPink;
        p.card_border_col = kAltPink;
        p.divider_col = kAltCrimson;
        p.border_alpha = 200;
        p.card_border_alpha = 215;
        p.divider_alpha = 115;
        p.border_hov_alpha = 255;
        return p;
    }
};

// Base 4px-grid window geometry (800 x 560 default, 800 x 608 when alternate bottom-left art is active)
constexpr int kBaseW     = 800;
constexpr int kBaseH     = 560;
constexpr int kAltBaseH  = 608;
constexpr int kSidebarW  = 216;
constexpr int kContentX  = kSidebarW + 28; // 244
constexpr int kContentW  = kBaseW - kSidebarW - 56; // 528

enum EditId : int {
    IDC_EDIT_CUSTOM_W = 3001,
    IDC_EDIT_CUSTOM_H,
    IDC_EDIT_RAMP,
    IDC_EDIT_RETURN,
    IDC_EDIT_APK,
    IDC_EDIT_DATA,
};

struct ResolutionChoice {
    const wchar_t* label;
    StrId label_id;
    int w;
    int h;
};
constexpr ResolutionChoice kResChoices[] = {
    {nullptr,        StrId::ResFitToScreen, 0, 0},
    {L"1280 x 720",  StrId::Count,          1280, 720},
    {L"1366 x 768",  StrId::Count,          1366, 768},
    {L"1600 x 900",  StrId::Count,          1600, 900},
    {L"1920 x 1080", StrId::Count,          1920, 1080},
    {L"2560 x 1440", StrId::Count,          2560, 1440},
    {nullptr,        StrId::Custom,         -1, -1},
};
const wchar_t* ResChoiceLabel(const ResolutionChoice& c) {
    return c.label ? c.label : Tr(c.label_id);
}

struct FpsChoice {
    const wchar_t* label;
    int fps;
};
constexpr FpsChoice kFpsChoices[] = {
    {nullptr,   0},
    {L"30 FPS", 30},
    {L"60 FPS", 60},
    {L"90 FPS", 90},
    {L"120 FPS", 120},
    {L"144 FPS", 144},
    {L"165 FPS", 165},
    {L"240 FPS", 240},
};
const wchar_t* FpsChoiceLabel(const FpsChoice& c) {
    return c.label ? c.label : Tr(StrId::FpsUncapped);
}

struct ScaleChoice {
    const wchar_t* label;
    float scale;
};
constexpr ScaleChoice kScaleChoices[] = {
    {L"75%",  0.75f},
    {L"100%", 1.0f},
    {L"125%", 1.25f},
    {L"150%", 1.5f},
    {L"200%", 2.0f},
};

struct AnisoChoice {
    const wchar_t* label;
    int aniso;
};
constexpr AnisoChoice kAnisoChoices[] = {
    {nullptr, 1},
    {L"4x",   4},
    {L"8x",   8},
    {L"16x",  16},
};
const wchar_t* AnisoChoiceLabel(const AnisoChoice& c) {
    return c.label ? c.label : Tr(StrId::Off);
}

struct ScalingFilterChoice {
    StrId label_id;
    ScalingFilter filter;
};
constexpr ScalingFilterChoice kScaleFilterChoices[] = {
    {StrId::FilterBilinear, ScalingFilter::Bilinear},
    {StrId::FilterBicubic,  ScalingFilter::Bicubic},
    {StrId::FilterLanczos,  ScalingFilter::Lanczos},
    {StrId::FilterFsr,      ScalingFilter::Fsr},
    {StrId::FilterNearest,  ScalingFilter::Nearest},
};

struct TextureUpscaleChoice {
    StrId label_id;
    TextureUpscaleMode mode;
};
constexpr TextureUpscaleChoice kTexUpscaleChoices[] = {
    {StrId::Off,          TextureUpscaleMode::Off},
    {StrId::TexSharpen1x, TextureUpscaleMode::Sharpen},
    {StrId::Tex2xCrisp,   TextureUpscaleMode::Crisp2x},
    {StrId::Tex2xSmooth,  TextureUpscaleMode::Smooth2x},
    {StrId::Tex2xXbr,     TextureUpscaleMode::Xbr2x},
};

struct KeyActionRow {
    StrId label_id;
    std::string PcConfig::* primary;
    std::string PcConfig::* secondary;
};
const KeyActionRow kKeyActions[] = {
    {StrId::KeyThrottle,   &PcConfig::key_throttle,  &PcConfig::key_throttle_2},
    {StrId::KeyBrake,      &PcConfig::key_brake,     &PcConfig::key_brake_2},
    {StrId::KeySteerLeft,  &PcConfig::key_left,      &PcConfig::key_left_2},
    {StrId::KeySteerRight, &PcConfig::key_right,     &PcConfig::key_right_2},
    {StrId::KeyCamera,     &PcConfig::key_camera,    &PcConfig::key_camera_2},
    {StrId::KeyLookBack,   &PcConfig::key_rear_view, &PcConfig::key_rear_view_2},
    {StrId::KeyPause,      &PcConfig::key_pause,     &PcConfig::key_pause_2},
};

struct PadBindSlot {
    StrId label_id;
    std::string PcConfig::* field;
};
const PadBindSlot kPadSlots[] = {
    {StrId::KeyThrottle,  &PcConfig::pad_throttle},
    {StrId::KeyThrottle2, &PcConfig::pad_throttle_2},
    {StrId::KeyBrake,     &PcConfig::pad_brake},
    {StrId::KeyBrake2,    &PcConfig::pad_brake_2},
    {StrId::KeyCamera,    &PcConfig::pad_camera},
    {StrId::KeyCamera2,   &PcConfig::pad_camera_2},
    {StrId::KeyLookBack,  &PcConfig::pad_rear_view},
    {StrId::KeyLookBack2, &PcConfig::pad_rear_view_2},
    {StrId::KeyPause,     &PcConfig::pad_pause},
};

struct PadButtonChoice {
    const char* token;
    const wchar_t* label;
    StrId label_id;
};
constexpr PadButtonChoice kPadButtonChoices[] = {
    {"RT",    L"RT / R2", StrId::Count},
    {"LT",    L"LT / L2", StrId::Count},
    {"A",     nullptr,    StrId::PadBtnA},
    {"B",     nullptr,    StrId::PadBtnB},
    {"X",     nullptr,    StrId::PadBtnX},
    {"Y",     nullptr,    StrId::PadBtnY},
    {"LB",    L"LB / L1", StrId::Count},
    {"RB",    L"RB / R1", StrId::Count},
    {"L3",    L"L3",      StrId::Count},
    {"R3",    L"R3",      StrId::Count},
    {"Start", nullptr,    StrId::PadBtnStart},
    {"Back",  nullptr,    StrId::PadBtnBack},
    {"",      nullptr,    StrId::Off},
};
const wchar_t* PadChoiceLabel(const PadButtonChoice& c) {
    return c.label ? c.label : Tr(c.label_id);
}

const wchar_t* UsageLevelText(ResourceUsageLevel level) {
    switch (level) {
        case ResourceUsageLevel::Low:      return Tr(StrId::UsageLow);
        case ResourceUsageLevel::Medium:   return Tr(StrId::UsageMedium);
        case ResourceUsageLevel::High:     return Tr(StrId::UsageHigh);
        case ResourceUsageLevel::VeryHigh: return Tr(StrId::UsageVeryHigh);
    }
    return Tr(StrId::UsageMedium);
}

int FindPadChoiceIndex(const std::string& token) {
    std::string low = token;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low == "none" || low == "off") low.clear();
    for (int i = 0; i < static_cast<int>(std::size(kPadButtonChoices)); ++i) {
        std::string ct = kPadButtonChoices[i].token;
        std::transform(ct.begin(), ct.end(), ct.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ct == low) return i;
    }
    return static_cast<int>(std::size(kPadButtonChoices)) - 1;
}

enum class HitKind {
    None,
    Nav,
    WindowMode,
    Quality,
    DropRes,
    DropFps,
    DropScale,
    DropAniso,
    DropVersion,
    DropPadBind,
    DropWheelAxis,
    ToggleVsync,
    ToggleMenuFps,
    ToggleFpsOverlay,
    SelectTheme,
    DropLanguage,
    ToggleExtDraw,
    GraphicsSubTab,
    MsaaSeg,
    AaModeSeg,
    DropScaleFilter,
    DropTexUpscale,
    SliderSharpen,
    SliderGamma,
    SliderContrast,
    SliderVibrance,
    TonemapModeSeg,
    BtnResetPostFx,
    ToggleVerbose,
    ToggleOnlineMode,
    ToggleDiscordRpc,
    ControlsSubTab,
    ToggleSmoothPedals,
    ToggleInputTelemetry,
    ToggleMouseScroll,
    ToggleMouseSteer,
    SliderMouseSens,
    SliderDeadzone,
    SliderGamepadSens,
    ToggleRumble,
    SliderRumbleStrength,
    ToggleWheelEnabled,
    ToggleWheelInvert,
    ToggleWheelCombined,
    SliderWheelDeadzone,
    SliderWheelLinearity,
    SliderCameraFov,
    KeyBind,
    BtnResetKeys,
    BtnNewVersion,
    BtnOpenVersionDir,
    BtnDeleteVersion,
    BtnBrowseApk,
    BtnExtractApk,
    BtnBrowseData,
    BtnImportSave,
    BtnExportSave,
    BtnRestoreBackup,
    BtnOpenSaveDir,
    BtnOpenScreenshotsDir,
    ToggleAutoUpdate,
    BtnCheckUpdate,
    BtnOpenUpdate,
    BtnAboutGithub,
    BtnAboutDonate,
    BtnPlay,
    BtnSave,
    BtnReset,
    TetoMascot,
};

constexpr UINT WM_APP_UPDATE_CHECK_DONE = WM_APP + 10;
constexpr UINT WM_APP_UPDATE_PROGRESS   = WM_APP + 11;
constexpr UINT WM_APP_UPDATE_DONE       = WM_APP + 12;

struct HitZone {
    RECT rc{};
    HitKind kind = HitKind::None;
    int index = 0;
};

struct SpringState {
    float val = 0.0f;
    float vel = 0.0f;
    float target = 0.0f;

    void Snap(float v) { val = v; target = v; vel = 0.0f; }

    // Critically damped Apple-style spring (damping = 1.0, response in seconds).
    // Returns true while still moving.
    bool Step(float dt, float response = 0.22f) {
        float diff = val - target;
        if (std::fabs(diff) < 0.0008f && std::fabs(vel) < 0.004f) {
            val = target;
            vel = 0.0f;
            return false;
        }
        float omega = 6.2831853f / std::max(0.05f, response);
        float e = std::exp(-omega * dt);
        float new_val = target + (diff + (vel + omega * diff) * dt) * e;
        float new_vel = (vel - (vel + omega * diff) * omega * dt) * e;
        val = new_val;
        vel = new_vel;
        return true;
    }
};

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

Gdiplus::Color ToGdip(COLORREF c, BYTE a = 255) {
    return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
}

Gdiplus::Color BlendColor(COLORREF a, COLORREF b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    BYTE r = static_cast<BYTE>(std::round(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t));
    BYTE g = static_cast<BYTE>(std::round(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t));
    BYTE bl = static_cast<BYTE>(std::round(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
    return Gdiplus::Color(255, r, g, bl);
}

void AddRoundRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = std::max(1.0f, std::min(r * 2.0f, std::min(w, h)));
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Brush& br) {
    Gdiplus::GraphicsPath p;
    AddRoundRect(p, x, y, w, h, r);
    g.FillPath(&br, &p);
}

void DrawRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Pen& pen) {
    Gdiplus::GraphicsPath p;
    AddRoundRect(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

std::unique_ptr<Gdiplus::Bitmap> LoadPngBitmapFromMemory(const unsigned char* data, size_t len) {
    if (!data || len == 0) return nullptr;
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!hmem) return nullptr;
    void* dst = GlobalLock(hmem);
    if (!dst) {
        GlobalFree(hmem);
        return nullptr;
    }
    std::memcpy(dst, data, len);
    GlobalUnlock(hmem);

    IStream* stm = nullptr;
    if (FAILED(CreateStreamOnHGlobal(hmem, TRUE, &stm)) || !stm) {
        GlobalFree(hmem);
        return nullptr;
    }
    std::unique_ptr<Gdiplus::Bitmap> decoded(Gdiplus::Bitmap::FromStream(stm));
    if (!decoded || decoded->GetLastStatus() != Gdiplus::Ok) {
        stm->Release();
        return nullptr;
    }
    // Clone into a self-contained 32bpp ARGB bitmap so we can release the backing IStream immediately.
    const UINT w = decoded->GetWidth();
    const UINT h = decoded->GetHeight();
    auto standalone = std::make_unique<Gdiplus::Bitmap>(w, h, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(standalone.get());
        g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        g.DrawImage(decoded.get(), 0, 0, static_cast<INT>(w), static_cast<INT>(h));
    }
    decoded.reset();
    stm->Release();
    return standalone;
}

void DrawBitmapWithOpacity(Gdiplus::Graphics& g, Gdiplus::Bitmap* bmp,
                           float x, float y, float w, float h, float alpha) {
    if (!bmp) return;
    Gdiplus::ImageAttributes attrs;
    Gdiplus::ColorMatrix cm = {{
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, std::clamp(alpha, 0.0f, 1.0f), 0.0f},
        {0.0f, 0.0f, 0.0f, 0.0f, 1.0f}
    }};
    attrs.SetColorMatrix(&cm, Gdiplus::ColorMatrixFlagsDefault, Gdiplus::ColorAdjustTypeBitmap);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.DrawImage(bmp,
                Gdiplus::RectF(x, y, w, h),
                0.0f, 0.0f,
                static_cast<float>(bmp->GetWidth()),
                static_cast<float>(bmp->GetHeight()),
                Gdiplus::UnitPixel, &attrs);
}

// Consistent 16px, 1.5px-stroke vector line icons for sidebar nav
void DrawNavIcon(Gdiplus::Graphics& g, int tab, float cx, float cy, float scale,
                 const Gdiplus::Color& col, COLORREF bg_fill) {
    Gdiplus::Pen pen(col, 1.5f * scale);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    float s = scale;

    if (tab == 0) {
        // Display (monitor)
        DrawRoundRect(g, cx - 7.0f * s, cy - 5.5f * s, 14.0f * s, 9.5f * s, 2.0f * s, pen);
        g.DrawLine(&pen, cx - 3.0f * s, cy + 6.5f * s, cx + 3.0f * s, cy + 6.5f * s);
        g.DrawLine(&pen, cx, cy + 4.0f * s, cx, cy + 6.5f * s);
    } else if (tab == 1) {
        // Graphics (sliders)
        g.DrawLine(&pen, cx - 6.5f * s, cy - 4.0f * s, cx + 6.5f * s, cy - 4.0f * s);
        g.DrawLine(&pen, cx - 6.5f * s, cy,            cx + 6.5f * s, cy);
        g.DrawLine(&pen, cx - 6.5f * s, cy + 4.0f * s, cx + 6.5f * s, cy + 4.0f * s);
        Gdiplus::SolidBrush br(ToGdip(bg_fill));
        g.FillEllipse(&br,  cx + 1.0f * s, cy - 6.0f * s, 4.0f * s, 4.0f * s);
        g.DrawEllipse(&pen, cx + 1.0f * s, cy - 6.0f * s, 4.0f * s, 4.0f * s);
        g.FillEllipse(&br,  cx - 4.5f * s, cy - 2.0f * s, 4.0f * s, 4.0f * s);
        g.DrawEllipse(&pen, cx - 4.5f * s, cy - 2.0f * s, 4.0f * s, 4.0f * s);
        g.FillEllipse(&br,  cx + 0.5f * s, cy + 2.0f * s, 4.0f * s, 4.0f * s);
        g.DrawEllipse(&pen, cx + 0.5f * s, cy + 2.0f * s, 4.0f * s, 4.0f * s);
    } else if (tab == 2) {
        // Controls (gamepad)
        DrawRoundRect(g, cx - 7.5f * s, cy - 4.5f * s, 15.0f * s, 9.0f * s, 4.0f * s, pen);
        g.DrawLine(&pen, cx - 4.5f * s, cy, cx - 1.5f * s, cy);
        g.DrawLine(&pen, cx - 3.0f * s, cy - 1.5f * s, cx - 3.0f * s, cy + 1.5f * s);
        Gdiplus::SolidBrush dot(col);
        g.FillEllipse(&dot, cx + 2.2f * s, cy - 1.8f * s, 1.8f * s, 1.8f * s);
        g.FillEllipse(&dot, cx + 4.2f * s, cy + 0.2f * s, 1.8f * s, 1.8f * s);
    } else if (tab == 3) {
        // Files & saves (folder)
        Gdiplus::PointF pts[6] = {
            {cx - 7.0f * s, cy - 5.0f * s},
            {cx - 2.0f * s, cy - 5.0f * s},
            {cx - 0.5f * s, cy - 3.0f * s},
            {cx + 7.0f * s, cy - 3.0f * s},
            {cx + 7.0f * s, cy + 5.5f * s},
            {cx - 7.0f * s, cy + 5.5f * s},
        };
        g.DrawPolygon(&pen, pts, 6);
    } else if (tab == 4) {
        // Theme (palette circle with swatch dots)
        g.DrawEllipse(&pen, cx - 6.8f * s, cy - 6.8f * s, 13.6f * s, 13.6f * s);
        Gdiplus::SolidBrush dot(col);
        g.FillEllipse(&dot, cx - 3.6f * s, cy - 3.2f * s, 2.0f * s, 2.0f * s);
        g.FillEllipse(&dot, cx + 1.4f * s, cy - 3.2f * s, 2.0f * s, 2.0f * s);
        g.FillEllipse(&dot, cx - 3.2f * s, cy + 1.4f * s, 2.0f * s, 2.0f * s);
        g.FillEllipse(&dot, cx + 1.6f * s, cy + 1.6f * s, 2.4f * s, 2.4f * s);
    } else {
        // About (info circle)
        g.DrawEllipse(&pen, cx - 6.8f * s, cy - 6.8f * s, 13.6f * s, 13.6f * s);
        Gdiplus::SolidBrush dot(col);
        g.FillEllipse(&dot, cx - 1.0f * s, cy - 4.0f * s, 2.0f * s, 2.0f * s);
        g.DrawLine(&pen, cx, cy - 0.6f * s, cx, cy + 3.8f * s);
    }
}

std::string VkToSdlKeyName(WPARAM vk, LPARAM lparam) {
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return "Keypad " + std::to_string(vk - VK_NUMPAD0);
    }
    switch (vk) {
        case VK_SPACE:    return "Space";
        case VK_RETURN:   return (lparam & (1 << 24)) ? "Keypad Enter" : "Return";
        case VK_ESCAPE:   return "Escape";
        case VK_TAB:      return "Tab";
        case VK_BACK:     return "Backspace";
        case VK_DELETE:   return "Delete";
        case VK_INSERT:   return "Insert";
        case VK_HOME:     return "Home";
        case VK_END:      return "End";
        case VK_PRIOR:    return "PageUp";
        case VK_NEXT:     return "PageDown";
        case VK_CAPITAL:  return "CapsLock";
        case VK_MULTIPLY: return "Keypad *";
        case VK_ADD:      return "Keypad +";
        case VK_SUBTRACT: return "Keypad -";
        case VK_DECIMAL:  return "Keypad .";
        case VK_DIVIDE:   return "Keypad /";
        case VK_UP:       return "Up";
        case VK_DOWN:     return "Down";
        case VK_LEFT:     return "Left";
        case VK_RIGHT:    return "Right";
        case VK_SHIFT:    return ((MapVirtualKeyW((lparam >> 16) & 0xFF, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT) ? "Right Shift" : "Left Shift");
        case VK_CONTROL:  return ((lparam & (1 << 24)) ? "Right Ctrl" : "Left Ctrl");
        case VK_MENU:     return ((lparam & (1 << 24)) ? "Right Alt" : "Left Alt");
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_PLUS:   return "=";
        case VK_OEM_3:      return "`";
        case VK_OEM_4:      return "[";
        case VK_OEM_6:      return "]";
        case VK_OEM_1:      return ";";
        case VK_OEM_7:      return "'";
        case VK_OEM_2:      return "/";
        case VK_OEM_5:      return "\\";
        default: break;
    }
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    wchar_t name[64]{};
    if (GetKeyNameTextW(static_cast<LONG>(lparam), name, static_cast<int>(std::size(name))) > 0) {
        return WideToUtf8(name);
    }
    return {};
}

bool PickFileDialog(HWND owner, const wchar_t* title, const wchar_t* filter, std::filesystem::path& out_path) {
    wchar_t buf[32768]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    out_path = buf;
    return true;
}

bool PickSaveFilesDialog(HWND owner, const wchar_t* title, const wchar_t* filter,
                         std::vector<std::filesystem::path>& out_paths) {
    out_paths.clear();
    std::vector<wchar_t> buf(65536, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;

    const wchar_t* p = buf.data();
    std::wstring first(p);
    p += first.size() + 1;
    if (*p == L'\0') {
        out_paths.emplace_back(first);
    } else {
        std::filesystem::path dir(first);
        while (*p != L'\0') {
            std::wstring name(p);
            out_paths.push_back(dir / name);
            p += name.size() + 1;
        }
    }
    return !out_paths.empty();
}

bool SaveFileDialog(HWND owner, const wchar_t* title, const wchar_t* filter,
                    const wchar_t* default_name, std::filesystem::path& out_path) {
    IFileSaveDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        if (title) dlg->SetTitle(title);
        static const COMDLG_FILTERSPEC kSaveFilters[] = {
            {L"RR3 Save File (*.dat)", L"*.dat"},
            {L"Full Save Backup (*.zip)", L"*.zip"},
        };
        dlg->SetFileTypes(2, kSaveFilters);
        dlg->SetFileTypeIndex(1);
        dlg->SetDefaultExtension(L"dat");
        if (default_name) dlg->SetFileName(default_name);
        bool ok = false;
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    out_path = path;
                    CoTaskMemFree(path);
                    ok = true;
                }
                item->Release();
            }
        }
        dlg->Release();
        return ok;
    }

    wchar_t buf[32768]{};
    if (default_name) wcscpy_s(buf, default_name);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return false;
    out_path = buf;
    if (ofn.nFilterIndex == 2 && _wcsicmp(out_path.extension().c_str(), L".zip") != 0) {
        out_path.replace_extension(L".zip");
    } else if (!out_path.has_extension()) {
        out_path += L".dat";
    }
    return true;
}

bool PickFolderDialog(HWND owner, const wchar_t* title, std::filesystem::path& out_dir) {
    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                out_dir = path;
                CoTaskMemFree(path);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

bool GetPngEncoderClsid(CLSID& out_clsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return false;
    std::vector<uint8_t> buf(size);
    auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    Gdiplus::GetImageEncoders(num, size, codecs);
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(codecs[i].MimeType, L"image/png") == 0) {
            out_clsid = codecs[i].Clsid;
            return true;
        }
    }
    return false;
}

bool CaptureWindowToPng(HWND hwnd, const std::filesystem::path& out_png) {
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;
    HDC hdc_win = GetDC(nullptr);
    HDC hdc_mem = CreateCompatibleDC(hdc_win);
    HBITMAP hbm = CreateCompatibleBitmap(hdc_win, w, h);
    HGDIOBJ old = SelectObject(hdc_mem, hbm);
    BOOL ok = PrintWindow(hwnd, hdc_mem, 0x00000002u);
    if (!ok) ok = PrintWindow(hwnd, hdc_mem, 0);
    SelectObject(hdc_mem, old);
    DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_win);
    bool saved = false;
    if (ok) {
        CLSID clsid{};
        if (GetPngEncoderClsid(clsid)) {
            std::error_code ec;
            if (out_png.has_parent_path()) std::filesystem::create_directories(out_png.parent_path(), ec);
            Gdiplus::Bitmap bmp(hbm, nullptr);
            saved = (bmp.Save(out_png.c_str(), &clsid, nullptr) == Gdiplus::Ok);
        }
    }
    DeleteObject(hbm);
    return saved;
}

// Custom rounded dropdown popup (avoids default Win32 combo box chrome)
struct PopupState {
    std::vector<std::wstring> items;
    int selected = 0;
    int hovered = -1;
    int chosen = -1;
    UINT dpi = 96;
    ThemePalette pal;
    bool done = false;
    HWND hwnd = nullptr;

    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }
    float Sf(float px) const { return px * static_cast<float>(dpi) / 96.0f; }

    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* st = reinterpret_cast<PopupState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            st = static_cast<PopupState*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = h;
            return TRUE;
        }
        if (!st) return DefWindowProcW(h, msg, wp, lp);

        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                RECT rc{};
                GetClientRect(h, &rc);
                int cw = rc.right - rc.left;
                int ch = rc.bottom - rc.top;

                HDC mdc = CreateCompatibleDC(hdc);
                HBITMAP mbm = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ old = SelectObject(mdc, mbm);

                {
                    Gdiplus::Graphics g(mdc);
                    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                    Gdiplus::SolidBrush br_bg(ToGdip(st->pal.popup_bg));
                    g.FillRectangle(&br_bg, 0, 0, cw, ch);
                    Gdiplus::Pen pen_bd(ToGdip(st->pal.border_col, st->pal.alt ? 150 : 36), 1.0f);
                    g.DrawRectangle(&pen_bd, 0.5f, 0.5f, static_cast<float>(cw) - 1.0f, static_cast<float>(ch) - 1.0f);

                    Gdiplus::FontFamily ff(L"Segoe UI");
                    Gdiplus::Font font(&ff, st->Sf(13.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                    Gdiplus::StringFormat sf;
                    sf.SetAlignment(Gdiplus::StringAlignmentNear);
                    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

                    int pad = st->S(4);
                    int row_h = st->S(30);
                    for (int i = 0; i < static_cast<int>(st->items.size()); ++i) {
                        int y = pad + i * row_h;
                        if (i == st->hovered) {
                            Gdiplus::SolidBrush br_h(ToGdip(st->pal.popup_hov));
                            FillRoundRect(g, static_cast<float>(pad), static_cast<float>(y),
                                          static_cast<float>(cw - pad * 2), static_cast<float>(row_h),
                                          st->Sf(6.0f), br_h);
                        }
                        if (i == st->selected) {
                            COLORREF ck_col = (st->pal.alt && i == st->hovered) ? RGB(255, 255, 255) : st->pal.accent;
                            Gdiplus::Pen ck(ToGdip(ck_col), 1.7f * st->dpi / 96.0f);
                            ck.SetStartCap(Gdiplus::LineCapRound);
                            ck.SetEndCap(Gdiplus::LineCapRound);
                            ck.SetLineJoin(Gdiplus::LineJoinRound);
                            float x0 = static_cast<float>(pad + st->S(10));
                            float y0 = static_cast<float>(y + row_h / 2);
                            float sc = static_cast<float>(st->dpi) / 96.0f;
                            g.DrawLine(&ck, x0, y0, x0 + 3.0f * sc, y0 + 3.0f * sc);
                            g.DrawLine(&ck, x0 + 3.0f * sc, y0 + 3.0f * sc, x0 + 8.5f * sc, y0 - 3.5f * sc);
                        }
                        COLORREF row_fg = (st->pal.alt && i == st->hovered)
                                              ? RGB(255, 255, 255)
                                              : (i == st->selected ? st->pal.popup_fg : st->pal.secondary);
                        Gdiplus::SolidBrush br_t(ToGdip(row_fg));
                        Gdiplus::RectF tr(static_cast<float>(pad + st->S(26)), static_cast<float>(y),
                                          static_cast<float>(cw - pad * 2 - st->S(32)), static_cast<float>(row_h));
                        g.DrawString(st->items[i].c_str(), -1, &font, tr, &sf, &br_t);
                    }
                }

                BitBlt(hdc, 0, 0, cw, ch, mdc, 0, 0, SRCCOPY);
                SelectObject(mdc, old);
                DeleteObject(mbm);
                DeleteDC(mdc);
                EndPaint(h, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                RECT rc{};
                GetClientRect(h, &rc);
                POINT pt{mx, my};
                int idx = -1;
                if (PtInRect(&rc, pt) && my >= st->S(4)) {
                    idx = (my - st->S(4)) / st->S(30);
                    if (idx < 0 || idx >= static_cast<int>(st->items.size())) idx = -1;
                }
                if (idx != st->hovered) {
                    st->hovered = idx;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                RECT rc{};
                GetClientRect(h, &rc);
                POINT pt{mx, my};
                if (PtInRect(&rc, pt)) {
                    int idx = (my - st->S(4)) / st->S(30);
                    if (idx >= 0 && idx < static_cast<int>(st->items.size())) {
                        st->chosen = idx;
                    }
                }
                st->done = true;
                return 0;
            }
            case WM_LBUTTONDOWN: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                RECT rc{};
                GetClientRect(h, &rc);
                POINT pt{mx, my};
                if (!PtInRect(&rc, pt)) {
                    st->done = true;
                }
                return 0;
            }
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) st->done = true;
                return 0;
            case WM_KILLFOCUS:
            case WM_ACTIVATE:
                if (msg == WM_KILLFOCUS || LOWORD(wp) == WA_INACTIVE) {
                    st->done = true;
                }
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

int ShowCustomDropdown(HWND owner, HINSTANCE hinst, UINT dpi, RECT anchor_client,
                       const std::vector<std::wstring>& items, int current_idx,
                       const ThemePalette& pal) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = PopupState::Proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"RR3DropdownPopup";
        RegisterClassExW(&wc);
        registered = true;
    }

    PopupState st;
    st.items = items;
    st.selected = current_idx;
    st.hovered = current_idx;
    st.dpi = dpi;
    st.pal = pal;

    POINT pt{anchor_client.left, anchor_client.bottom + st.S(4)};
    ClientToScreen(owner, &pt);
    int w = std::max<int>(anchor_client.right - anchor_client.left, st.S(140));
    int h = st.S(8) + static_cast<int>(items.size()) * st.S(30);

    // Clamp inside monitor work area (flip upward if near screen bottom)
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(mon, &mi)) {
        if (pt.y + h > mi.rcWork.bottom) {
            POINT top_pt{anchor_client.left, anchor_client.top - h - st.S(4)};
            ClientToScreen(owner, &top_pt);
            pt.y = std::max<LONG>(mi.rcWork.top, top_pt.y);
        }
    }

    HWND popup = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"RR3DropdownPopup", L"",
                                 WS_POPUP, pt.x, pt.y, w, h, owner, nullptr, hinst, &st);
    if (!popup) return -1;

    // Windows 11 rounded popup corners
    DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(popup, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));

    ShowWindow(popup, SW_SHOW);
    SetFocus(popup);
    SetCapture(popup);

    MSG msg{};
    while (!st.done) {
        BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (gm < 0) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (GetCapture() == popup) ReleaseCapture();
    DestroyWindow(popup);
    return IsWindow(owner) ? st.chosen : -1;
}

// Modal GDI+ dialog for creating a named version folder under versions/<name>/
struct NewVersionPopupState {
    HWND hwnd = nullptr;
    HWND ed_name = nullptr;
    HFONT h_font = nullptr;
    HBRUSH h_br_input = nullptr;
    UINT dpi = 96;
    ThemePalette pal;
    std::string result_name;
    std::wstring error_text;
    bool accepted = false;
    bool closed = false;

    enum class Btn { None, Cancel, Create };
    struct Zone { RECT rc{}; Btn btn = Btn::None; };
    std::vector<Zone> zones;
    Btn hovered = Btn::None;
    Btn pressed = Btn::None;

    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }
    float Sf(float px) const { return px * static_cast<float>(dpi) / 96.0f; }

    std::string ReadInput() const {
        if (!ed_name) return {};
        int len = GetWindowTextLengthW(ed_name);
        if (len <= 0) return {};
        std::wstring w(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(ed_name, w.data(), len + 1);
        w.resize(static_cast<size_t>(len));
        return WideToUtf8(w);
    }

    bool TryAccept() {
        std::string raw = ReadInput();
        auto not_sp = [](unsigned char c) { return c > ' '; };
        raw.erase(raw.begin(), std::find_if(raw.begin(), raw.end(), not_sp));
        raw.erase(std::find_if(raw.rbegin(), raw.rend(), not_sp).base(), raw.end());
        bool has_alnum = false;
        for (unsigned char c : raw) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                has_alnum = true;
                break;
            }
        }
        if (raw.empty() || !has_alnum) {
            error_text = Tr(StrId::NewVerErrInvalid);
            InvalidateRect(hwnd, nullptr, FALSE);
            SetFocus(ed_name);
            return false;
        }
        std::string id = SanitizeVersionProfileId(raw);
        std::error_code ec;
        if (std::filesystem::exists(GetPortBaseDir() / "versions" / id, ec)) {
            error_text = TrFmt(StrId::NewVerErrExistsFmt, Utf8ToWide(id).c_str());
            InvalidateRect(hwnd, nullptr, FALSE);
            SetFocus(ed_name);
            return false;
        }
        result_name = raw;
        accepted = true;
        closed = true;
        return true;
    }

    Btn HitTest(int mx, int my) const {
        POINT pt{mx, my};
        for (const auto& z : zones) {
            if (PtInRect(&z.rc, pt)) return z.btn;
        }
        return Btn::None;
    }

    void Paint(HDC hdc) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int cw = rc.right - rc.left;
        int ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return;

        HDC mdc = CreateCompatibleDC(hdc);
        HBITMAP mbm = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ old = SelectObject(mdc, mbm);
        zones.clear();

        {
            Gdiplus::Graphics g(mdc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            Gdiplus::SolidBrush br_bg(ToGdip(pal.bg));
            g.FillRectangle(&br_bg, 0, 0, cw, ch);

            Gdiplus::FontFamily ff(L"Segoe UI");
            Gdiplus::FontFamily ff_mono(L"Consolas");
            Gdiplus::Font f_title(&ff, Sf(17.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_sub(&ff, Sf(12.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_semi(&ff, Sf(13.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_body(&ff, Sf(13.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_mono(&ff_mono, Sf(11.5f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

            Gdiplus::SolidBrush br_txt(ToGdip(pal.text));
            Gdiplus::SolidBrush br_sec(ToGdip(pal.secondary));
            Gdiplus::SolidBrush br_err(ToGdip(pal.alt ? kAltCrimson : kColRed));
            Gdiplus::StringFormat sf_left;
            sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            sf_left.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            sf_left.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
            Gdiplus::StringFormat sf_wrap;
            sf_wrap.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_wrap.SetLineAlignment(Gdiplus::StringAlignmentNear);
            Gdiplus::StringFormat sf_center;
            sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);

            g.DrawString(Tr(StrId::NewVerTitle), -1, &f_title,
                         Gdiplus::RectF(Sf(20.0f), Sf(14.0f), Sf(340.0f), Sf(26.0f)), &sf_left, &br_txt);
            g.DrawString(Tr(StrId::NewVerDesc),
                         -1, &f_sub,
                         Gdiplus::RectF(Sf(20.0f), Sf(42.0f), Sf(340.0f), Sf(32.0f)), &sf_wrap, &br_sec);

            // Input box shell (y=80..112)
            {
                Gdiplus::SolidBrush br_in(ToGdip(pal.raised));
                Gdiplus::Pen bd_in(ToGdip(pal.accent, 220), 1.0f);
                FillRoundRect(g, Sf(20.0f), Sf(80.0f), Sf(340.0f), Sf(32.0f), Sf(8.0f), br_in);
                DrawRoundRect(g, Sf(20.0f), Sf(80.0f), Sf(340.0f), Sf(32.0f), Sf(8.0f), bd_in);
            }

            // Folder preview or validation error (y=118..136)
            if (!error_text.empty()) {
                g.DrawString(error_text.c_str(), -1, &f_sub,
                             Gdiplus::RectF(Sf(20.0f), Sf(116.0f), Sf(340.0f), Sf(20.0f)), &sf_left, &br_err);
            } else {
                std::string cur = ReadInput();
                bool has_alnum = false;
                for (unsigned char c : cur) {
                    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                        has_alnum = true;
                        break;
                    }
                }
                std::wstring prev = has_alnum
                                        ? TrFmt(StrId::NewVerFolderFmt, Utf8ToWide(SanitizeVersionProfileId(cur)).c_str())
                                        : std::wstring(Tr(StrId::NewVerPlaceholder));
                g.DrawString(prev.c_str(), -1, has_alnum ? &f_mono : &f_sub,
                             Gdiplus::RectF(Sf(20.0f), Sf(116.0f), Sf(340.0f), Sf(20.0f)), &sf_left, &br_sec);
            }

            // Buttons (y=144..176)
            auto draw_btn = [&](int x, int y, int w, int h, const wchar_t* txt, Btn b, bool primary) {
                zones.push_back({{S(x), S(y), S(x + w), S(y + h)}, b});
                bool hov = (hovered == b);
                bool prs = (pressed == b);
                COLORREF bg = primary ? (prs ? pal.primary_press : (hov ? pal.primary_hov : pal.primary_bg))
                                      : (prs ? pal.raised_press : (hov ? pal.raised_hov : pal.raised));
                COLORREF fg = primary ? pal.primary_fg : pal.ctrl_text;
                Gdiplus::SolidBrush br(ToGdip(bg));
                FillRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                              Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), br);
                if (!primary) {
                    Gdiplus::Pen bd(ToGdip(pal.border_col, hov ? pal.border_hov_alpha : pal.border_alpha), 1.0f);
                    DrawRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                                  Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), bd);
                }
                Gdiplus::SolidBrush tb(ToGdip(fg));
                g.DrawString(txt, -1, primary ? &f_semi : &f_body,
                             Gdiplus::RectF(Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                                            Sf(static_cast<float>(w)), Sf(static_cast<float>(h))),
                             &sf_center, &tb);
            };
            draw_btn(174, 144, 92, 32, Tr(StrId::BtnCancel), Btn::Cancel, false);
            draw_btn(274, 144, 86, 32, Tr(StrId::BtnCreate), Btn::Create, true);
        }

        BitBlt(hdc, 0, 0, cw, ch, mdc, 0, 0, SRCCOPY);
        SelectObject(mdc, old);
        DeleteObject(mbm);
        DeleteDC(mdc);
    }

    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* st = reinterpret_cast<NewVersionPopupState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            st = static_cast<NewVersionPopupState*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = h;
            return TRUE;
        }
        if (!st) return DefWindowProcW(h, msg, wp, lp);

        switch (msg) {
            case WM_CREATE: {
                BOOL dark = st->pal.IsLightMode() ? FALSE : TRUE;
                DwmSetWindowAttribute(h, 20, &dark, sizeof(dark));
                COLORREF cap = st->pal.caption;
                DwmSetWindowAttribute(h, 35, &cap, sizeof(cap));
                COLORREF ctxt = st->pal.IsLightMode() ? st->pal.text : kColText;
                DwmSetWindowAttribute(h, 36, &ctxt, sizeof(ctxt));

                LOGFONTW lf{};
                lf.lfHeight = -st->S(13);
                lf.lfWeight = FW_NORMAL;
                lf.lfQuality = CLEARTYPE_QUALITY;
                wcscpy_s(lf.lfFaceName, L"Segoe UI");
                st->h_font = CreateFontIndirectW(&lf);
                st->h_br_input = CreateSolidBrush(st->pal.raised);

                st->ed_name = CreateWindowExW(
                    0, WC_EDITW, L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                    st->S(28), st->S(87), st->S(324), st->S(18),
                    h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(4001)),
                    GetModuleHandleW(nullptr), nullptr);
                SendMessageW(st->ed_name, WM_SETFONT, reinterpret_cast<WPARAM>(st->h_font), TRUE);
                SendMessageW(st->ed_name, EM_SETLIMITTEXT, 48, 0);
                SetFocus(st->ed_name);
                return 0;
            }
            case WM_COMMAND:
                if (LOWORD(wp) == 4001 && HIWORD(wp) == EN_CHANGE) {
                    st->error_text.clear();
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, st->pal.ctrl_text);
                SetBkColor(hdc, st->pal.raised);
                return reinterpret_cast<LRESULT>(st->h_br_input);
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                st->Paint(hdc);
                EndPaint(h, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                Btn nb = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (nb != st->hovered) {
                    st->hovered = nb;
                    InvalidateRect(h, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, nb != Btn::None ? IDC_HAND : IDC_ARROW));
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (st->hovered != Btn::None) {
                    st->hovered = Btn::None;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN:
                st->pressed = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (st->pressed != Btn::None) {
                    SetCapture(h);
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONUP: {
                Btn pb = st->pressed;
                st->pressed = Btn::None;
                if (GetCapture() == h) ReleaseCapture();
                Btn hb = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (pb != Btn::None && pb == hb) {
                    if (pb == Btn::Create) st->TryAccept();
                    else if (pb == Btn::Cancel) st->closed = true;
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            case WM_CLOSE:
                st->closed = true;
                return 0;
            case WM_DESTROY:
                if (st->h_font) { DeleteObject(st->h_font); st->h_font = nullptr; }
                if (st->h_br_input) { DeleteObject(st->h_br_input); st->h_br_input = nullptr; }
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

bool ShowNewVersionPopup(HWND owner, HINSTANCE hinst, UINT dpi, const ThemePalette& pal, std::string& out_name) {
    out_name.clear();
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = NewVersionPopupState::Proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"RR3NewVersionPopupWnd";
        RegisterClassExW(&wc);
        registered = true;
    }

    NewVersionPopupState st;
    st.dpi = dpi;
    st.pal = pal;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    RECT rc{0, 0, st.S(380), st.S(192)};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;

    RECT orc{};
    GetWindowRect(owner, &orc);
    int x = orc.left + ((orc.right - orc.left) - w) / 2;
    int y = orc.top + ((orc.bottom - orc.top) - h) / 2;

    EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RR3NewVersionPopupWnd", Tr(StrId::NewVerTitle),
                               style, x, y, w, h, owner, nullptr, hinst, &st);
    if (!dlg) {
        EnableWindow(owner, TRUE);
        return false;
    }
    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);
    if (st.ed_name) SetFocus(st.ed_name);

    MSG msg{};
    while (!st.closed) {
        BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (gm < 0) break;
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                st.TryAccept();
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                st.closed = true;
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DestroyWindow(dlg);
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    if (st.accepted) {
        out_name = st.result_name;
        return true;
    }
    return false;
}

// GDI+ update popup (download, progress bar, install, self-replace)
enum class UpdatePopupResult {
    Later,
    SkipVersion,
    ApplyingUpdate,
};

struct UpdatePopupState {
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    HINSTANCE hinst = nullptr;
    UINT dpi = 96;
    ReleaseInfo rel;
    bool auto_start = false;
    std::filesystem::path screenshot_out;

    enum class Phase { Idle, Downloading, Extracting, Error, Done };
    Phase phase = Phase::Idle;
    int progress_pct = 0;
    std::wstring status_text;
    UpdatePopupResult result = UpdatePopupResult::Later;
    bool closed = false;

    std::atomic<bool> cancel_flag{false};
    std::atomic<bool> helper_launched{false};
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::thread worker;

    enum class Btn { None, UpdateNow, Later, Skip, ReleaseLink, Cancel };
    struct Zone { RECT rc{}; Btn btn = Btn::None; };
    std::vector<Zone> zones;
    Btn hovered = Btn::None;
    Btn pressed = Btn::None;

    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }
    float Sf(float px) const { return px * static_cast<float>(dpi) / 96.0f; }

    static std::wstring FormatBytes(uint64_t b) {
        wchar_t buf[48]{};
        if (b >= 1024ULL * 1024ULL) {
            swprintf_s(buf, L"%.1f MB", static_cast<double>(b) / (1024.0 * 1024.0));
        } else if (b >= 1024ULL) {
            swprintf_s(buf, L"%.0f KB", static_cast<double>(b) / 1024.0);
        } else {
            swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(b));
        }
        return buf;
    }

    void StartDownload() {
        if (phase == Phase::Downloading || phase == Phase::Extracting) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        phase = Phase::Downloading;
        progress_pct = 0;
        status_text = Tr(StrId::UpdateConnecting);
        InvalidateRect(hwnd, nullptr, FALSE);

        HWND target = hwnd;
        auto alive_tok = alive;
        std::string url = rel.download_url;
        std::string asset_name = rel.asset_name.empty() ? "RealRacing3-PC-Port.zip" : rel.asset_name;
        uint64_t expected_sz = rel.asset_size;
        std::filesystem::path install_dir = GetExecutableDir();
        std::filesystem::path zip_path = install_dir / "_update_download.zip";
        std::filesystem::path staging_dir = install_dir / "_update_staging";

        worker = std::thread([this, target, alive_tok, url, asset_name, expected_sz, install_dir, zip_path, staging_dir]() {
            auto post_progress = [&](int pct, const std::wstring& txt) {
                if (!alive_tok->load(std::memory_order_acquire)) return;
                auto* msg = new std::wstring(txt);
                if (!PostMessageW(target, WM_APP_UPDATE_PROGRESS, static_cast<WPARAM>(pct),
                                  reinterpret_cast<LPARAM>(msg))) {
                    delete msg;
                }
            };
            auto post_done = [&](bool ok, const std::wstring& txt) {
                if (!alive_tok->load(std::memory_order_acquire)) return;
                auto* msg = new std::wstring(txt);
                if (!PostMessageW(target, WM_APP_UPDATE_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(msg))) {
                    delete msg;
                }
            };

            std::string err;
            int last_pct = -1;
            bool ok = DownloadFileWithProgress(
                url, zip_path,
                [&](uint64_t got, uint64_t total) {
                    uint64_t denom = total > 0 ? total : expected_sz;
                    int pct = denom > 0 ? static_cast<int>(std::min<uint64_t>(100, (got * 100) / denom)) : 0;
                    if (pct != last_pct) {
                        last_pct = pct;
                        std::wstring s = std::wstring(Tr(StrId::UpdateDownloading)) + Utf8ToWide(asset_name) + L" (" + FormatBytes(got);
                        if (denom > 0) s += L" / " + FormatBytes(denom);
                        s += L")";
                        post_progress(pct, s);
                    }
                },
                &cancel_flag, err);
            if (!ok || cancel_flag.load(std::memory_order_acquire)) {
                std::error_code ec;
                std::filesystem::remove(zip_path, ec);
                post_done(false, ok ? std::wstring(Tr(StrId::UpdateCancelled)) : Utf8ToWide(err));
                return;
            }

            post_progress(101, Tr(StrId::UpdateUnpacking));
            if (!ExtractUpdateZipToStaging(zip_path, staging_dir, install_dir, err)) {
                std::error_code ec;
                std::filesystem::remove(zip_path, ec);
                std::filesystem::remove_all(staging_dir, ec);
                post_done(false, Utf8ToWide(err));
                return;
            }

            if (cancel_flag.load(std::memory_order_acquire)) {
                std::error_code ec;
                std::filesystem::remove(zip_path, ec);
                std::filesystem::remove_all(staging_dir, ec);
                post_done(false, Tr(StrId::UpdateCancelled));
                return;
            }

            post_progress(101, Tr(StrId::UpdateRestarting));
            if (!LaunchUpdateApplyHelper(staging_dir, zip_path, install_dir, err)) {
                post_done(false, Utf8ToWide(err));
                return;
            }
            helper_launched.store(true, std::memory_order_release);
            post_done(true, Tr(StrId::UpdateInstalling));
        });
    }

    Btn HitTest(int mx, int my) const {
        POINT pt{mx, my};
        for (const auto& z : zones) {
            if (PtInRect(&z.rc, pt)) return z.btn;
        }
        return Btn::None;
    }

    void Paint(HDC hdc) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int cw = rc.right - rc.left;
        int ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return;

        HDC mdc = CreateCompatibleDC(hdc);
        HBITMAP mbm = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ old = SelectObject(mdc, mbm);
        zones.clear();

        {
            Gdiplus::Graphics g(mdc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            Gdiplus::SolidBrush br_bg(ToGdip(kColBg));
            g.FillRectangle(&br_bg, 0, 0, cw, ch);

            Gdiplus::FontFamily ff(L"Segoe UI");
            Gdiplus::FontFamily ff_mono(L"Consolas");
            Gdiplus::Font f_title(&ff, Sf(18.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_body(&ff, Sf(13.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_semi(&ff, Sf(13.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_sub(&ff, Sf(12.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_mono(&ff_mono, Sf(11.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

            Gdiplus::SolidBrush br_txt(ToGdip(kColText));
            Gdiplus::SolidBrush br_sec(ToGdip(kColSecondary));
            Gdiplus::SolidBrush br_mut(ToGdip(kColMuted));
            Gdiplus::StringFormat sf_left;
            sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            Gdiplus::StringFormat sf_center;
            sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);

            // Header + Version Pill
            g.DrawString(Tr(StrId::UpdateTitle), -1, &f_title,
                         Gdiplus::RectF(Sf(22.0f), Sf(16.0f), Sf(260.0f), Sf(28.0f)), &sf_left, &br_txt);

            std::wstring pill_txt = L"v" + Utf8ToWide(rel.current_version) + L"  ->  v" + Utf8ToWide(rel.latest_version);
            {
                float px = Sf(290.0f), py = Sf(18.0f), pw = Sf(148.0f), ph = Sf(24.0f);
                Gdiplus::SolidBrush pbg(Gdiplus::Color(44, 47, 129, 247));
                Gdiplus::Pen pbd(Gdiplus::Color(110, 47, 129, 247), 1.0f);
                FillRoundRect(g, px, py, pw, ph, Sf(12.0f), pbg);
                DrawRoundRect(g, px, py, pw, ph, Sf(12.0f), pbd);
                Gdiplus::SolidBrush ptxt(ToGdip(RGB(130, 184, 255)));
                g.DrawString(pill_txt.c_str(), -1, &f_mono, Gdiplus::RectF(px, py, pw, ph), &sf_center, &ptxt);
            }

            std::wstring sub = Utf8ToWide(rel.release_name);
            if (rel.asset_size > 0) sub += L"  ·  " + FormatBytes(rel.asset_size);
            g.DrawString(sub.c_str(), -1, &f_sub,
                         Gdiplus::RectF(Sf(22.0f), Sf(46.0f), Sf(416.0f), Sf(20.0f)), &sf_left, &br_sec);

            // Release notes card (y=76..252)
            {
                Gdiplus::SolidBrush cbg(ToGdip(kColCard));
                Gdiplus::Pen cbd(Gdiplus::Color(22, 255, 255, 255), 1.0f);
                FillRoundRect(g, Sf(22.0f), Sf(76.0f), Sf(416.0f), Sf(174.0f), Sf(10.0f), cbg);
                DrawRoundRect(g, Sf(22.0f), Sf(76.0f), Sf(416.0f), Sf(174.0f), Sf(10.0f), cbd);

                std::wstring notes = rel.release_notes.empty()
                                         ? std::wstring(Tr(StrId::UpdateDefaultNotes))
                                         : Utf8ToWide(rel.release_notes);
                Gdiplus::StringFormat sf_wrap;
                sf_wrap.SetAlignment(Gdiplus::StringAlignmentNear);
                sf_wrap.SetLineAlignment(Gdiplus::StringAlignmentNear);
                sf_wrap.SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
                sf_wrap.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);
                g.DrawString(notes.c_str(), -1, &f_sub,
                             Gdiplus::RectF(Sf(36.0f), Sf(88.0f), Sf(388.0f), Sf(150.0f)), &sf_wrap, &br_sec);
            }

            // Progress / Status row (y=262..294)
            if (phase == Phase::Downloading || phase == Phase::Extracting) {
                g.DrawString(status_text.c_str(), -1, &f_sub,
                             Gdiplus::RectF(Sf(22.0f), Sf(260.0f), Sf(416.0f), Sf(18.0f)), &sf_left, &br_txt);
                Gdiplus::SolidBrush trk(ToGdip(kColRaised));
                FillRoundRect(g, Sf(22.0f), Sf(284.0f), Sf(416.0f), Sf(6.0f), Sf(3.0f), trk);
                float frac = (phase == Phase::Extracting) ? 1.0f : std::clamp(progress_pct / 100.0f, 0.04f, 1.0f);
                Gdiplus::SolidBrush fill(ToGdip(phase == Phase::Extracting ? kColGreen : kColAccent));
                FillRoundRect(g, Sf(22.0f), Sf(284.0f), Sf(416.0f * frac), Sf(6.0f), Sf(3.0f), fill);
            } else if (phase == Phase::Error) {
                Gdiplus::SolidBrush br_err(ToGdip(kColRed));
                g.DrawString(status_text.c_str(), -1, &f_sub,
                             Gdiplus::RectF(Sf(22.0f), Sf(264.0f), Sf(416.0f), Sf(24.0f)), &sf_left, &br_err);
            } else if (!rel.html_url.empty()) {
                zones.push_back({{S(22), S(264), S(260), S(288)}, Btn::ReleaseLink});
                Gdiplus::SolidBrush br_lnk(ToGdip(hovered == Btn::ReleaseLink ? kColAccentHov : kColAccent));
                g.DrawString(Tr(StrId::UpdateOpenGithub), -1, &f_sub,
                             Gdiplus::RectF(Sf(22.0f), Sf(264.0f), Sf(238.0f), Sf(24.0f)), &sf_left, &br_lnk);
            }

            // Bottom action buttons (y=304..338)
            auto draw_btn = [&](int x, int y, int w, int h, const wchar_t* txt, Btn b, bool primary) {
                zones.push_back({{S(x), S(y), S(x + w), S(y + h)}, b});
                bool hov = (hovered == b);
                bool prs = (pressed == b);
                COLORREF bg = primary ? (prs ? RGB(214, 214, 218) : (hov ? RGB(252, 252, 253) : RGB(237, 237, 239)))
                                      : (prs ? kColRaisedPress : (hov ? kColRaisedHov : kColRaised));
                COLORREF fg = primary ? RGB(17, 17, 19) : kColText;
                Gdiplus::SolidBrush br(ToGdip(bg));
                FillRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                              Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), br);
                if (!primary) {
                    Gdiplus::Pen bd(Gdiplus::Color(hov ? 38 : 22, 255, 255, 255), 1.0f);
                    DrawRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                                  Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), bd);
                }
                Gdiplus::SolidBrush tb(ToGdip(fg));
                g.DrawString(txt, -1, primary ? &f_semi : &f_body,
                             Gdiplus::RectF(Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                                            Sf(static_cast<float>(w)), Sf(static_cast<float>(h))),
                             &sf_center, &tb);
            };

            if (phase == Phase::Downloading || phase == Phase::Extracting) {
                draw_btn(336, 304, 102, 34, Tr(StrId::BtnCancel), Btn::Cancel, false);
            } else {
                draw_btn(22, 304, 128, 34, Tr(StrId::UpdateSkipVersion), Btn::Skip, false);
                draw_btn(226, 304, 84, 34, Tr(StrId::UpdateLater), Btn::Later, false);
                draw_btn(318, 304, 120, 34, phase == Phase::Error ? Tr(StrId::UpdateRetry) : Tr(StrId::UpdateNow), Btn::UpdateNow, true);
            }
        }

        BitBlt(hdc, 0, 0, cw, ch, mdc, 0, 0, SRCCOPY);
        SelectObject(mdc, old);
        DeleteObject(mbm);
        DeleteDC(mdc);
    }

    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* st = reinterpret_cast<UpdatePopupState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            st = static_cast<UpdatePopupState*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = h;
            return TRUE;
        }
        if (!st) return DefWindowProcW(h, msg, wp, lp);

        switch (msg) {
            case WM_CREATE: {
                BOOL dark = TRUE;
                DwmSetWindowAttribute(h, 20, &dark, sizeof(dark));
                COLORREF cap = kColBg;
                DwmSetWindowAttribute(h, 35, &cap, sizeof(cap));
                if (!st->screenshot_out.empty()) {
                    SetTimer(h, 1, 180, nullptr);
                } else if (st->auto_start) {
                    st->StartDownload();
                }
                return 0;
            }
            case WM_TIMER:
                if (wp == 1) {
                    KillTimer(h, 1);
                    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                    CaptureWindowToPng(h, st->screenshot_out);
                    st->closed = true;
                }
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                st->Paint(hdc);
                EndPaint(h, &ps);
                return 0;
            }
            case WM_APP_UPDATE_PROGRESS: {
                auto* txt = reinterpret_cast<std::wstring*>(lp);
                if (wp >= 101) {
                    st->phase = Phase::Extracting;
                    st->progress_pct = 100;
                } else {
                    st->phase = Phase::Downloading;
                    st->progress_pct = static_cast<int>(wp);
                }
                if (txt) { st->status_text = *txt; delete txt; }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            case WM_APP_UPDATE_DONE: {
                auto* txt = reinterpret_cast<std::wstring*>(lp);
                std::wstring m = txt ? *txt : L"";
                delete txt;
                if (wp != 0) {
                    st->phase = Phase::Done;
                    st->result = UpdatePopupResult::ApplyingUpdate;
                    st->closed = true;
                } else {
                    st->phase = Phase::Error;
                    st->status_text = m.empty() ? std::wstring(Tr(StrId::UpdateFailed)) : m;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSEMOVE: {
                Btn nb = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (nb != st->hovered) {
                    st->hovered = nb;
                    InvalidateRect(h, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, nb != Btn::None ? IDC_HAND : IDC_ARROW));
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (st->hovered != Btn::None) { st->hovered = Btn::None; InvalidateRect(h, nullptr, FALSE); }
                return 0;
            case WM_LBUTTONDOWN:
                st->pressed = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (st->pressed != Btn::None) { SetCapture(h); InvalidateRect(h, nullptr, FALSE); }
                return 0;
            case WM_LBUTTONUP: {
                Btn pb = st->pressed;
                st->pressed = Btn::None;
                if (GetCapture() == h) ReleaseCapture();
                Btn hb = st->HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (pb != Btn::None && pb == hb) {
                    if (pb == Btn::UpdateNow) {
                        st->StartDownload();
                    } else if (pb == Btn::Later) {
                        st->result = UpdatePopupResult::Later;
                        st->closed = true;
                    } else if (pb == Btn::Skip) {
                        st->result = UpdatePopupResult::SkipVersion;
                        st->closed = true;
                    } else if (pb == Btn::Cancel) {
                        st->cancel_flag.store(true, std::memory_order_relaxed);
                        st->status_text = Tr(StrId::UpdateCancelling);
                        InvalidateRect(h, nullptr, FALSE);
                    } else if (pb == Btn::ReleaseLink && !st->rel.html_url.empty()) {
                        ShellExecuteW(h, L"open", Utf8ToWide(st->rel.html_url).c_str(),
                                      nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE && st->phase != Phase::Downloading && st->phase != Phase::Extracting) {
                    st->result = UpdatePopupResult::Later;
                    st->closed = true;
                }
                return 0;
            case WM_CLOSE:
                if (st->phase == Phase::Downloading || st->phase == Phase::Extracting) {
                    st->cancel_flag.store(true, std::memory_order_release);
                }
                st->closed = true;
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

UpdatePopupResult ShowUpdatePopup(HWND owner, HINSTANCE hinst, UINT dpi,
                                  const ReleaseInfo& rel, bool auto_start,
                                  const std::filesystem::path& screenshot_out = {}) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = UpdatePopupState::Proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"RR3UpdatePopupWnd";
        RegisterClassExW(&wc);
        registered = true;
    }

    UpdatePopupState st;
    st.owner = owner;
    st.hinst = hinst;
    st.dpi = dpi;
    st.rel = rel;
    st.auto_start = auto_start;
    st.screenshot_out = screenshot_out;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT rc{0, 0, st.S(460), st.S(356)};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;

    RECT orc{};
    GetWindowRect(owner, &orc);
    int x = orc.left + ((orc.right - orc.left) - w) / 2;
    int y = orc.top + ((orc.bottom - orc.top) - h) / 2;

    EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RR3UpdatePopupWnd", Tr(StrId::UpdateWinTitle),
                               style, x, y, w, h, owner, nullptr, hinst, &st);
    if (!dlg) {
        EnableWindow(owner, TRUE);
        return UpdatePopupResult::Later;
    }
    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);

    MSG msg{};
    while (!st.closed) {
        BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (gm < 0) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    st.alive->store(false, std::memory_order_release);
    st.cancel_flag.store(true, std::memory_order_release);
    if (st.worker.joinable()) st.worker.join();
    if (st.helper_launched.load(std::memory_order_acquire)) {
        st.result = UpdatePopupResult::ApplyingUpdate;
    }
    DestroyWindow(dlg);
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    return st.result;
}

class ConfiguratorApp {
public:
    HWND hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    UINT dpi = 96;
    bool reduced_motion = false;

    std::filesystem::path config_path;
    PcConfig cfg;
    GameDataStatus data_status;

    int active_tab = 0; // 0=Display, 1=Graphics, 2=Controls, 3=Files & saves, 4=Theme, 5=About
    int graphics_subtab = 0; // 0=Rendering, 1=Post-processing
    int controls_subtab = 0; // 0=Keyboard, 1=Mouse & Gamepad
    int res_idx = 0;
    int fps_idx = 0;
    int scale_idx = 1;
    int aniso_idx = 3;
    std::vector<VersionProfileInfo> version_profiles;
    int version_idx = 0;

    int listening_key_slot = -1;
    HitKind hover_kind = HitKind::None;
    int hover_index = -1;
    HitKind pressed_kind = HitKind::None;
    int pressed_index = -1;
    HitKind dragging_slider = HitKind::None;
    std::vector<HitZone> hit_zones;

    std::wstring status_toast;
    COLORREF status_toast_col = kColSecondary;
    bool dirty = false;

    ThemePalette pal;
    std::unique_ptr<Gdiplus::Bitmap> bmp_teto_full;

    // UI springs (animation timer stops once settled)
    SpringState sp_nav_y;
    SpringState sp_winmode;
    SpringState sp_quality;
    SpringState sp_vsync;
    SpringState sp_menu_fps;
    SpringState sp_fps_overlay;
    SpringState sp_ext_draw;
    SpringState sp_gfx_subtab;
    SpringState sp_msaa;
    SpringState sp_aa_mode;
    SpringState sp_tonemap;
    SpringState sp_verbose;
    SpringState sp_online_mode;
    SpringState sp_discord_rpc;
    SpringState sp_ctrl_subtab;
    SpringState sp_smooth_pedals;
    SpringState sp_input_tel;
    SpringState sp_mouse_scroll;
    SpringState sp_mouse_steer;
    SpringState sp_rumble;
    SpringState sp_wheel_enabled;
    SpringState sp_wheel_invert;
    SpringState sp_wheel_combined;
    SpringState sp_auto_update;
    SpringState sp_press;
    SpringState sp_mascot_bounce;
    bool anim_timer_on = false;
    LARGE_INTEGER qpc_freq{};
    LARGE_INTEGER qpc_last{};

    struct Snowflake {
        float x = 0.0f;
        float y = 0.0f;
        float radius = 2.0f;
        float vy = 30.0f;
        float drift_amp = 10.0f;
        float drift_freq = 1.0f;
        float phase = 0.0f;
        BYTE alpha = 220;
    };
    std::vector<Snowflake> snowflakes;
    float snow_time = 0.0f;
    bool winter_music_playing = false;
    std::wstring winter_bgm_temp_path;

    // Background update state
    ReleaseInfo latest_release;
    bool update_checking = false;
    bool update_restarting = false;
    std::wstring update_status_line;
    std::string effective_version = kPortVersion;
    bool disable_update_check = false;
    std::filesystem::path update_popup_screenshot;
    std::shared_ptr<std::atomic<bool>> alive_flag = std::make_shared<std::atomic<bool>>(true);

    HICON h_icon_large = nullptr;
    HICON h_icon_small = nullptr;
    HFONT h_ui_font = nullptr;
    HFONT h_mono_font = nullptr;
    HBRUSH h_br_input = nullptr;

    // Borderless native edits embedded inside anti-aliased GDI+ rounded shells
    HWND ed_custom_w = nullptr;
    HWND ed_custom_h = nullptr;
    HWND ed_ramp = nullptr;
    HWND ed_return = nullptr;
    HWND ed_apk = nullptr;
    HWND ed_data = nullptr;

    std::filesystem::path screenshot_out;
    bool launch_requested = false;

    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }
    float Sf(float px) const { return px * static_cast<float>(dpi) / 96.0f; }
    bool IsAltTheme() const { return pal.alt; }
    bool IsWinterTheme() const { return pal.winter; }
    int BaseHeight() const { return IsAltTheme() ? kAltBaseH : kBaseH; }

    void InitSnowflakes() {
        if (!snowflakes.empty()) return;
        constexpr int kFlakeCount = 68;
        snowflakes.reserve(kFlakeCount);
        uint32_t rng = 0x51A7F00Du;
        auto next_f = [&]() -> float {
            rng = rng * 1664525u + 1013904223u;
            return static_cast<float>((rng >> 8) & 0xFFFFFFu) / 16777216.0f;
        };
        for (int i = 0; i < kFlakeCount; ++i) {
            Snowflake f;
            f.x = next_f() * static_cast<float>(kBaseW);
            f.y = next_f() * static_cast<float>(kBaseH);
            const float depth = next_f(); // 0 = far/small, 1 = near/large
            f.radius = 0.85f + depth * 1.2f;
            f.vy = 18.0f + depth * 40.0f;
            f.drift_amp = 6.0f + next_f() * 14.0f;
            f.drift_freq = 0.7f + next_f() * 1.1f;
            f.phase = next_f() * 6.283185f;
            f.alpha = static_cast<BYTE>(135 + static_cast<int>(depth * 115.0f));
            snowflakes.push_back(f);
        }
    }

    void StepSnowflakes(float dt) {
        if (!IsWinterTheme() || reduced_motion) return;
        InitSnowflakes();
        snow_time += dt;
        const float max_w = static_cast<float>(kBaseW);
        const float max_h = static_cast<float>(BaseHeight());
        for (size_t i = 0; i < snowflakes.size(); ++i) {
            auto& f = snowflakes[i];
            f.y += f.vy * dt;
            f.x += std::sin(snow_time * f.drift_freq + f.phase) * f.drift_amp * dt;
            if (f.y > max_h - 6.0f) {
                f.y = -4.0f - static_cast<float>(i % 7) * 2.0f;
                f.x = std::fmod(f.x + 137.5f + static_cast<float>(i) * 19.3f, max_w);
            }
            if (f.x < -10.0f) f.x += max_w + 20.0f;
            if (f.x > max_w + 10.0f) f.x -= max_w + 20.0f;
        }
    }

    void PaintSnowpile(Gdiplus::Graphics& g, int cw, int ch) const {
        if (!IsWinterTheme()) return;
        const float fw = static_cast<float>(cw);
        const float fh = static_cast<float>(ch);
        constexpr int kSteps = 240;

        struct Dip { float center; float width; float depth; };
        static constexpr Dip kDips[] = {
            {0.110f, 0.013f, 1.5f},
            {0.178f, 0.012f, 1.2f},
            {0.268f, 0.018f, 2.9f},
            {0.365f, 0.015f, 1.7f},
            {0.505f, 0.027f, 3.1f},
            {0.595f, 0.013f, 4.5f},
            {0.654f, 0.010f, 1.6f},
            {0.760f, 0.019f, 1.3f},
            {0.860f, 0.017f, 2.7f},
            {0.924f, 0.015f, 4.1f},
        };

        const float max_h = 8.8f;
        std::vector<Gdiplus::PointF> pts;
        pts.reserve(kSteps + 3);
        for (int i = 0; i <= kSteps; ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(kSteps);
            const float edge_l = std::clamp(u / 0.055f, 0.0f, 1.0f);
            const float edge_r = std::clamp((1.0f - u) / 0.055f, 0.0f, 1.0f);
            const float end_taper = std::sin(edge_l * 1.5707963f) * std::sin(edge_r * 1.5707963f);

            float h = max_h + std::sin(u * 17.0f + 0.6f) * 0.45f + std::sin(u * 39.0f + 2.1f) * 0.25f;
            for (const auto& d : kDips) {
                const float dx = (u - d.center) / d.width;
                if (std::fabs(dx) < 2.8f) {
                    h -= d.depth * std::exp(-dx * dx * 1.7f);
                }
            }
            const float mound = std::max(0.0f, h * end_taper);
            pts.emplace_back(u * fw, fh - Sf(mound));
        }
        pts.emplace_back(fw, fh + 2.0f);
        pts.emplace_back(0.0f, fh + 2.0f);

        Gdiplus::LinearGradientBrush br(
            Gdiplus::PointF(0.0f, fh - Sf(max_h + 1.0f)),
            Gdiplus::PointF(0.0f, fh + 1.0f),
            Gdiplus::Color(255, 253, 254, 255),
            Gdiplus::Color(255, 224, 236, 248));
        g.FillPolygon(&br, pts.data(), static_cast<INT>(pts.size()));
    }

    void PaintSnowflakes(Gdiplus::Graphics& g) const {
        if (!IsWinterTheme() || snowflakes.empty()) return;
        const float max_h = static_cast<float>(BaseHeight());
        for (const auto& f : snowflakes) {
            if (f.y <= 0.0f) continue;
            const float top_fade = std::clamp(f.y / 72.0f, 0.0f, 1.0f);
            const float bot_fade = std::clamp((max_h - 6.0f - f.y) / 22.0f, 0.0f, 1.0f);
            const BYTE a = static_cast<BYTE>(static_cast<float>(f.alpha) * top_fade * bot_fade);
            if (a < 2) continue;
            const float cx = Sf(f.x);
            const float cy = Sf(f.y);
            const float r = Sf(f.radius);
            Gdiplus::SolidBrush drop(Gdiplus::Color(a, 255, 255, 255));
            g.FillEllipse(&drop, cx - r, cy - r, r * 2.0f, r * 2.0f);
        }
    }

    void StartWinterMusic() {
        if (winter_music_playing || !screenshot_out.empty() || !update_popup_screenshot.empty()) return;
        HRSRC res = FindResourceW(hinst, MAKEINTRESOURCEW(IDR_WINTER_BGM), RT_RCDATA);
        if (!res) return;
        const DWORD sz = SizeofResource(hinst, res);
        HGLOBAL hres = LoadResource(hinst, res);
        if (!hres || sz == 0) return;
        const void* bytes = LockResource(hres);
        if (!bytes) return;

        if (winter_bgm_temp_path.empty()) {
            wchar_t tmp_dir[MAX_PATH]{};
            if (GetTempPathW(MAX_PATH, tmp_dir) == 0) return;
            winter_bgm_temp_path = std::wstring(tmp_dir) + L"rr3_winter_bgm_" +
                                   std::to_wstring(GetCurrentProcessId()) + L".mp3";
            HANDLE hf = CreateFileW(winter_bgm_temp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (hf == INVALID_HANDLE_VALUE) {
                winter_bgm_temp_path.clear();
                return;
            }
            DWORD written = 0;
            BOOL ok = WriteFile(hf, bytes, sz, &written, nullptr);
            CloseHandle(hf);
            if (!ok || written != sz) {
                DeleteFileW(winter_bgm_temp_path.c_str());
                winter_bgm_temp_path.clear();
                return;
            }
        }

        mciSendStringW(L"close rr3_winter", nullptr, 0, nullptr);
        std::wstring open_cmd = L"open \"" + winter_bgm_temp_path + L"\" type mpegvideo alias rr3_winter";
        if (mciSendStringW(open_cmd.c_str(), nullptr, 0, nullptr) == 0) {
            mciSendStringW(L"setaudio rr3_winter volume to 450", nullptr, 0, nullptr);
            mciSendStringW(L"play rr3_winter repeat", nullptr, 0, nullptr);
            winter_music_playing = true;
        }
    }

    void StopWinterMusic(bool delete_temp) {
        if (winter_music_playing) {
            mciSendStringW(L"stop rr3_winter", nullptr, 0, nullptr);
            mciSendStringW(L"close rr3_winter", nullptr, 0, nullptr);
            winter_music_playing = false;
        }
        if (delete_temp && !winter_bgm_temp_path.empty()) {
            DeleteFileW(winter_bgm_temp_path.c_str());
            winter_bgm_temp_path.clear();
        }
    }

    void SyncWinterMusic() {
        if (IsWinterTheme()) StartWinterMusic();
        else StopWinterMusic(false);
    }

    void ApplyThemeChrome(bool resize_window) {
        pal = ThemePalette::Make(cfg.ui_theme);
        if (IsWinterTheme()) {
            InitSnowflakes();
        }
        SyncWinterMusic();
        if (h_br_input) {
            DeleteObject(h_br_input);
            h_br_input = nullptr;
        }
        h_br_input = CreateSolidBrush(pal.raised);
        if (hwnd) {
            BOOL dark = pal.IsLightMode() ? FALSE : TRUE;
            DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            COLORREF caption_col = pal.caption;
            DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption_col, sizeof(caption_col));
            COLORREF caption_txt = pal.IsLightMode() ? pal.text : kColText;
            DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &caption_txt, sizeof(caption_txt));
            if (resize_window) {
                DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
                RECT rc{0, 0, S(kBaseW), S(BaseHeight())};
                AdjustWindowRectEx(&rc, style, FALSE, 0);
                int nw = rc.right - rc.left;
                int nh = rc.bottom - rc.top;
                RECT cur{};
                GetWindowRect(hwnd, &cur);
                RECT work{};
                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(mon, &mi)) {
                    work = mi.rcWork;
                } else {
                    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
                }
                int nx = std::clamp<int>(cur.left, work.left, std::max<int>(work.left, work.right - nw));
                int ny = std::clamp<int>(cur.top, work.top, std::max<int>(work.top, work.bottom - nh));
                SetWindowPos(hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (IsWinterTheme()) StartAnimTimer();
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        }
    }

    void StartAnimTimer() {
        if (reduced_motion) {
            SnapSprings();
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        if (!anim_timer_on && hwnd) {
            QueryPerformanceCounter(&qpc_last);
            SetTimer(hwnd, 2, 12, nullptr);
            anim_timer_on = true;
        }
    }

    void SnapSprings() {
        sp_nav_y.Snap(static_cast<float>(active_tab));
        sp_winmode.Snap(static_cast<float>(static_cast<int>(cfg.window_mode)));
        sp_quality.Snap(static_cast<float>(static_cast<int>(cfg.quality_preset)));
        sp_vsync.Snap(cfg.vsync ? 1.0f : 0.0f);
        sp_menu_fps.Snap(cfg.unlock_menu_fps ? 1.0f : 0.0f);
        sp_fps_overlay.Snap(cfg.show_fps_overlay ? 1.0f : 0.0f);
        sp_ext_draw.Snap(cfg.extended_draw_distance ? 1.0f : 0.0f);
        auto msaa_to_seg = [](int s) -> int {
            if (s >= 8) return 3;
            if (s >= 4) return 2;
            if (s >= 2) return 1;
            return 0;
        };
        sp_gfx_subtab.Snap(static_cast<float>(graphics_subtab));
        sp_msaa.Snap(static_cast<float>(msaa_to_seg(cfg.msaa_samples)));
        sp_aa_mode.Snap(static_cast<float>(static_cast<int>(cfg.aa_mode)));
        sp_tonemap.Snap(static_cast<float>(static_cast<int>(cfg.tonemap)));
        sp_verbose.Snap(cfg.verbose_logs ? 1.0f : 0.0f);
        sp_online_mode.Snap(cfg.online_mode ? 1.0f : 0.0f);
        sp_discord_rpc.Snap(cfg.discord_rpc ? 1.0f : 0.0f);
        sp_ctrl_subtab.Snap(static_cast<float>(controls_subtab));
        sp_smooth_pedals.Snap(cfg.smooth_pedals ? 1.0f : 0.0f);
        sp_input_tel.Snap(cfg.show_input_telemetry ? 1.0f : 0.0f);
        sp_mouse_scroll.Snap(cfg.mouse_wheel_scroll ? 1.0f : 0.0f);
        sp_mouse_steer.Snap(cfg.mouse_steering ? 1.0f : 0.0f);
        sp_rumble.Snap(cfg.gamepad_rumble ? 1.0f : 0.0f);
        sp_wheel_enabled.Snap(cfg.wheel_enabled ? 1.0f : 0.0f);
        sp_wheel_invert.Snap(cfg.wheel_invert_pedals ? 1.0f : 0.0f);
        sp_wheel_combined.Snap(cfg.wheel_combined_pedals ? 1.0f : 0.0f);
        sp_auto_update.Snap(cfg.auto_install_updates ? 1.0f : 0.0f);
        sp_press.Snap(1.0f);
        sp_mascot_bounce.Snap(1.0f);
    }

    void StepAnimations() {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        float dt = static_cast<float>(now.QuadPart - qpc_last.QuadPart) / static_cast<float>(qpc_freq.QuadPart);
        qpc_last = now;
        dt = std::clamp(dt, 0.001f, 0.05f);

        bool moving = false;
        moving |= sp_nav_y.Step(dt, 0.22f);
        moving |= sp_winmode.Step(dt, 0.22f);
        moving |= sp_quality.Step(dt, 0.22f);
        moving |= sp_vsync.Step(dt, 0.18f);
        moving |= sp_menu_fps.Step(dt, 0.18f);
        moving |= sp_fps_overlay.Step(dt, 0.18f);
        moving |= sp_ext_draw.Step(dt, 0.18f);
        moving |= sp_gfx_subtab.Step(dt, 0.22f);
        moving |= sp_msaa.Step(dt, 0.22f);
        moving |= sp_aa_mode.Step(dt, 0.22f);
        moving |= sp_tonemap.Step(dt, 0.22f);
        moving |= sp_verbose.Step(dt, 0.18f);
        moving |= sp_online_mode.Step(dt, 0.18f);
        moving |= sp_discord_rpc.Step(dt, 0.18f);
        moving |= sp_ctrl_subtab.Step(dt, 0.22f);
        moving |= sp_smooth_pedals.Step(dt, 0.18f);
        moving |= sp_input_tel.Step(dt, 0.18f);
        moving |= sp_mouse_scroll.Step(dt, 0.18f);
        moving |= sp_mouse_steer.Step(dt, 0.18f);
        moving |= sp_rumble.Step(dt, 0.18f);
        moving |= sp_wheel_enabled.Step(dt, 0.18f);
        moving |= sp_wheel_invert.Step(dt, 0.18f);
        moving |= sp_wheel_combined.Step(dt, 0.18f);
        moving |= sp_auto_update.Step(dt, 0.18f);
        moving |= sp_press.Step(dt, 0.14f);
        moving |= sp_mascot_bounce.Step(dt, 0.18f);
        if (IsWinterTheme() && !reduced_motion) {
            StepSnowflakes(dt);
            moving = true;
        }

        InvalidateRect(hwnd, nullptr, FALSE);
        if (!moving && anim_timer_on) {
            KillTimer(hwnd, 2);
            anim_timer_on = false;
        }
    }

    void StartUpdateCheckAsync(bool manual) {
        if (update_checking || !hwnd) return;
        update_checking = true;
        update_status_line = L"v" + Utf8ToWide(effective_version) + L" · " + Tr(StrId::UpdateStatusChecking);
        if (manual) SetToast(Tr(StrId::ToastCheckingUpdates));
        InvalidateRect(hwnd, nullptr, FALSE);

        HWND target = hwnd;
        auto alive = alive_flag;
        std::string ver = effective_version;
        std::thread([target, alive, ver, manual]() {
            ReleaseInfo info = CheckForUpdates(ver, kGithubRepoSlug);
            if (!alive->load(std::memory_order_acquire)) return;
            auto* heap_info = new ReleaseInfo(std::move(info));
            if (!PostMessageW(target, WM_APP_UPDATE_CHECK_DONE, manual ? 1 : 0,
                              reinterpret_cast<LPARAM>(heap_info))) {
                delete heap_info;
            }
        }).detach();
    }

    void OpenUpdateDialog(bool auto_start) {
        if (!latest_release.update_available) return;
        UpdatePopupResult res = ShowUpdatePopup(hwnd, hinst, dpi, latest_release,
                                                auto_start, update_popup_screenshot);
        if (!update_popup_screenshot.empty()) {
            DestroyWindow(hwnd);
            return;
        }
        if (res == UpdatePopupResult::SkipVersion) {
            cfg.skipped_update_version = latest_release.latest_version;
            SaveConfig(config_path, cfg);
            SetToast(TrFmt(StrId::ToastSkippedFmt, Utf8ToWide(latest_release.latest_version).c_str()));
        } else if (res == UpdatePopupResult::ApplyingUpdate) {
            update_restarting = true;
            launch_requested = false;
            DestroyWindow(hwnd);
        }
    }

    void SetToast(const std::wstring& msg, COLORREF col = kColSecondary) {
        status_toast = msg;
        status_toast_col = col;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void CreateControls() {
        QueryPerformanceFrequency(&qpc_freq);
        BOOL client_anim = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &client_anim, 0)) {
            reduced_motion = !client_anim;
        }

        LOGFONTW lf{};
        lf.lfHeight = -S(13);
        lf.lfWeight = FW_NORMAL;
        lf.lfQuality = CLEARTYPE_QUALITY;
        wcscpy_s(lf.lfFaceName, L"Segoe UI");
        h_ui_font = CreateFontIndirectW(&lf);

        LOGFONTW mf = lf;
        wcscpy_s(mf.lfFaceName, L"Consolas");
        h_mono_font = CreateFontIndirectW(&mf);

        bmp_teto_full = LoadPngBitmapFromMemory(kTetoFullPng, sizeof(kTetoFullPng));
        ApplyThemeChrome(false);

        auto mk_edit = [&](int id, int x, int y, int w, int h, HFONT fnt, DWORD extra = 0) {
            HWND e = CreateWindowExW(0, WC_EDITW, L"",
                                     WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP | extra,
                                     S(x), S(y), S(w), S(h), hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
            SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(fnt), TRUE);
            return e;
        };

        // Tab 0 custom resolution inputs (borderless inside GDI+ rounded boxes)
        ed_custom_w = mk_edit(IDC_EDIT_CUSTOM_W, 608, 138, 52, 18, h_mono_font, ES_NUMBER | ES_CENTER);
        ed_custom_h = mk_edit(IDC_EDIT_CUSTOM_H, 682, 138, 52, 18, h_mono_font, ES_NUMBER | ES_CENTER);

        // Tab 2 steering rates (compact 44px card at y=92..136)
        ed_ramp   = mk_edit(IDC_EDIT_RAMP,   440, 105, 50, 18, h_mono_font, ES_CENTER);
        ed_return = mk_edit(IDC_EDIT_RETURN, 700, 105, 50, 18, h_mono_font, ES_CENTER);

        // Tab 3 game paths (Group 1 rows 1 & 2 at y=140..190 and y=190..240)
        ed_apk  = mk_edit(IDC_EDIT_APK,  358, 156, 232, 18, h_ui_font);
        ed_data = mk_edit(IDC_EDIT_DATA, 358, 206, 312, 18, h_ui_font);

        // Seed legacy userdata/profile.ini once so switching away from Default (legacy) and back
        // restores its original APK and data paths.
        {
            const auto base = GetPortBaseDir();
            std::error_code ec;
            if (cfg.active_version.empty()) {
                const auto leg_ud = base / "userdata";
                const auto leg_meta = leg_ud / "profile.ini";
                if ((std::filesystem::is_directory(leg_ud, ec) ||
                     std::filesystem::is_directory(base / "work_bins", ec)) &&
                    !std::filesystem::exists(leg_meta, ec)) {
                    SaveVersionProfileMeta(base, "", cfg);
                }
            } else {
                const auto ver_meta = base / "versions" / Utf8ToPath(cfg.active_version) / "profile.ini";
                if (std::filesystem::is_regular_file(ver_meta, ec)) {
                    LoadVersionProfileMeta(base, cfg.active_version, cfg);
                }
            }
        }

        RefreshVersionProfiles();
        SyncIndicesFromConfig();
        PopulateEditsFromConfig();
        SnapSprings();
        UpdateTabVisibility();
        DragAcceptFiles(hwnd, TRUE);
    }

    void RefreshVersionProfiles() {
        version_profiles = ListVersionProfiles(GetPortBaseDir());
        if (version_profiles.empty()) {
            VersionProfileInfo cur;
            cur.id = cfg.active_version;
            cur.display_name = cfg.active_version.empty() ? TrUtf8(StrId::Default) : cfg.active_version;
            cur.userdata_dir = Utf8ToPath(cfg.userdata_dir);
            cur.work_bins_dir = Utf8ToPath(cfg.work_bins_dir);
            cur.is_legacy = cfg.active_version.empty();
            version_profiles.push_back(std::move(cur));
        }
        version_idx = 0;
        for (size_t i = 0; i < version_profiles.size(); ++i) {
            if (version_profiles[i].id == cfg.active_version) {
                version_idx = static_cast<int>(i);
                return;
            }
        }
        // Active version not yet on disk: show it as first entry
        if (!cfg.active_version.empty()) {
            VersionProfileInfo cur;
            cur.id = cfg.active_version;
            cur.display_name = cfg.active_version;
            cur.root_dir = GetPortBaseDir() / "versions" / Utf8ToPath(cfg.active_version);
            cur.userdata_dir = Utf8ToPath(cfg.userdata_dir);
            cur.work_bins_dir = Utf8ToPath(cfg.work_bins_dir);
            version_profiles.insert(version_profiles.begin(), std::move(cur));
            version_idx = 0;
        }
    }

    void SyncIndicesFromConfig() {
        res_idx = static_cast<int>(std::size(kResChoices)) - 1;
        for (size_t i = 0; i + 1 < std::size(kResChoices); ++i) {
            if (cfg.width == kResChoices[i].w && cfg.height == kResChoices[i].h) {
                res_idx = static_cast<int>(i);
                break;
            }
        }
        fps_idx = 0;
        for (size_t i = 0; i < std::size(kFpsChoices); ++i) {
            if (cfg.fps_cap == kFpsChoices[i].fps) { fps_idx = static_cast<int>(i); break; }
        }
        scale_idx = 1;
        float best = 999.0f;
        for (size_t i = 0; i < std::size(kScaleChoices); ++i) {
            float d = std::fabs(cfg.render_scale - kScaleChoices[i].scale);
            if (d < best) { best = d; scale_idx = static_cast<int>(i); }
        }
        aniso_idx = 3;
        for (size_t i = 0; i < std::size(kAnisoChoices); ++i) {
            if (cfg.anisotropy <= kAnisoChoices[i].aniso) { aniso_idx = static_cast<int>(i); break; }
        }
    }

    void PopulateEditsFromConfig() {
        SetWindowTextW(ed_custom_w, std::to_wstring(cfg.width > 0 ? cfg.width : 1280).c_str());
        SetWindowTextW(ed_custom_h, std::to_wstring(cfg.height > 0 ? cfg.height : 720).c_str());
        wchar_t buf[32]{};
        swprintf_s(buf, L"%.1f", cfg.steer_ramp_rate);
        SetWindowTextW(ed_ramp, buf);
        swprintf_s(buf, L"%.1f", cfg.steer_return_rate);
        SetWindowTextW(ed_return, buf);
        SetWindowTextW(ed_apk, Utf8ToWide(cfg.apk_path).c_str());
        SetWindowTextW(ed_data, Utf8ToWide(cfg.readonly_files_dir).c_str());
        data_status = CheckGameDataStatus(cfg);
    }

    bool IsCustomRes() const {
        return res_idx == static_cast<int>(std::size(kResChoices)) - 1;
    }

    static std::string ReadEditText(HWND h) {
        if (!h) return {};
        int len = GetWindowTextLengthW(h);
        if (len <= 0) return {};
        std::wstring w(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(h, w.data(), len + 1);
        w.resize(static_cast<size_t>(len));
        return WideToUtf8(w);
    }

    void ReadEditsToConfig() {
        if (!IsCustomRes()) {
            cfg.width = kResChoices[res_idx].w;
            cfg.height = kResChoices[res_idx].h;
        } else {
            try {
                int w = std::stoi(ReadEditText(ed_custom_w));
                int h = std::stoi(ReadEditText(ed_custom_h));
                cfg.width = (w <= 0) ? 0 : std::max(640, w);
                cfg.height = (h <= 0) ? 0 : std::max(360, h);
            } catch (...) {}
        }
        // Leave cfg.fps_cap, cfg.render_scale, and cfg.anisotropy alone here so custom INI values
        // are preserved until the user explicitly picks a preset from their dropdowns.

        try { cfg.steer_ramp_rate = std::clamp(std::stof(ReadEditText(ed_ramp)), 0.5f, 20.0f); } catch (...) {}
        try { cfg.steer_return_rate = std::clamp(std::stof(ReadEditText(ed_return)), 0.5f, 30.0f); } catch (...) {}

        // Do not overwrite cfg.apk_path with an unextracted Browse path; BtnExtractApk commits it on success.
        cfg.readonly_files_dir = ReadEditText(ed_data);

        cfg.key_back = cfg.key_pause;
        cfg.high_quality_preset = (cfg.quality_preset == QualityPreset::Ultra);
        cfg.fullscreen = (cfg.window_mode == WindowMode::Fullscreen);
        cfg.borderless = (cfg.window_mode == WindowMode::Borderless);
        ApplyPortableDefaultPaths(cfg);
    }

    void UpdateTabVisibility() {
        auto show = [](HWND h, bool v) { ShowWindow(h, v ? SW_SHOW : SW_HIDE); };
        show(ed_custom_w, active_tab == 0 && IsCustomRes());
        show(ed_custom_h, active_tab == 0 && IsCustomRes());
        show(ed_ramp,     active_tab == 2 && controls_subtab == 0);
        show(ed_return,   active_tab == 2 && controls_subtab == 0);
        show(ed_apk,      active_tab == 3);
        show(ed_data,     active_tab == 3);
        listening_key_slot = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void AddZone(int x, int y, int w, int h, HitKind kind, int idx = 0) {
        HitZone z;
        z.rc = {S(x), S(y), S(x + w), S(y + h)};
        z.kind = kind;
        z.index = idx;
        hit_zones.push_back(z);
    }

    RECT FindZoneRect(HitKind kind, int idx = 0) const {
        for (const auto& z : hit_zones) {
            if (z.kind == kind && z.index == idx) return z.rc;
        }
        return {};
    }

    bool IsHovered(HitKind k, int idx = 0) const { return hover_kind == k && hover_index == idx; }
    bool IsPressed(HitKind k, int idx = 0) const { return pressed_kind == k && pressed_index == idx; }

    void DrawInputShell(Gdiplus::Graphics& g, int x, int y, int w, int h, bool focused = false) {
        Gdiplus::SolidBrush br(ToGdip(pal.raised));
        Gdiplus::Pen bd(focused ? ToGdip(pal.accent, 230) : ToGdip(pal.border_col, pal.alt ? 195 : 24), 1.0f);
        FillRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                      Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), br);
        DrawRoundRect(g, Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                      Sf(static_cast<float>(w)), Sf(static_cast<float>(h)), Sf(8.0f), bd);
    }

    void DrawButton(Gdiplus::Graphics& g, const Gdiplus::Font& font,
                    int x, int y, int w, int h, const wchar_t* text,
                    HitKind kind, int idx = 0, bool primary = false, bool highlight_amber = false) {
        AddZone(x, y, w, h, kind, idx);
        bool hov = IsHovered(kind, idx);
        bool prs = IsPressed(kind, idx);

        float scale = prs ? sp_press.val : 1.0f;
        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        Gdiplus::GraphicsState gs = g.Save();
        if (std::fabs(scale - 1.0f) > 0.001f) {
            float cx = fx + fw * 0.5f;
            float cy = fy + fh * 0.5f;
            g.TranslateTransform(cx, cy);
            g.ScaleTransform(scale, scale);
            g.TranslateTransform(-cx, -cy);
        }

        COLORREF bg = primary ? (prs ? pal.primary_press : (hov ? pal.primary_hov : pal.primary_bg))
                              : (highlight_amber ? (pal.alt ? kAltMagenta : (pal.light ? RGB(254, 243, 219) : RGB(54, 40, 18)))
                                                 : (prs ? pal.raised_press : (hov ? pal.raised_hov : pal.raised)));
        COLORREF fg = primary ? pal.primary_fg
                              : (highlight_amber ? (pal.alt ? RGB(255, 255, 255) : (pal.light ? RGB(154, 92, 6) : RGB(248, 215, 134)))
                                                 : pal.ctrl_text);

        Gdiplus::SolidBrush br_bg(ToGdip(bg));
        FillRoundRect(g, fx, fy, fw, fh, Sf(8.0f), br_bg);

        if (!primary) {
            Gdiplus::Pen bd(highlight_amber ? ToGdip(pal.alt ? kAltPink : (pal.light ? RGB(217, 152, 46) : kColAmber), 200)
                                            : (pal.alt && hov ? ToGdip(kAltMagenta, 220)
                                                              : ToGdip(pal.border_col, hov ? pal.border_hov_alpha : pal.border_alpha)),
                            1.0f);
            DrawRoundRect(g, fx, fy, fw, fh, Sf(8.0f), bd);
            if (!pal.IsLightMode()) {
                Gdiplus::Pen rim(Gdiplus::Color(24, 255, 255, 255), 1.0f);
                g.DrawLine(&rim, fx + Sf(8.0f), fy + 1.0f, fx + fw - Sf(8.0f), fy + 1.0f);
            }
        }

        Gdiplus::SolidBrush br_txt(ToGdip(fg));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(text, -1, &font, Gdiplus::RectF(fx, fy, fw, fh), &sf, &br_txt);
        g.Restore(gs);
    }

    // Keycap-style button for key bindings in the Controls tab
    void DrawKeycapButton(Gdiplus::Graphics& g, const Gdiplus::Font& font,
                          int x, int y, int w, int h, const wchar_t* text,
                          HitKind kind, int idx, bool listening, bool muted_empty = false) {
        AddZone(x, y, w, h, kind, idx);
        bool hov = IsHovered(kind, idx);
        bool prs = IsPressed(kind, idx);

        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y)) + (prs ? Sf(1.0f) : 0.0f);
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        if (!prs) {
            Gdiplus::SolidBrush lip(pal.alt ? ToGdip(kAltPink) : (pal.light ? Gdiplus::Color(255, 206, 206, 214) : Gdiplus::Color(255, 11, 11, 13)));
            FillRoundRect(g, fx, fy + Sf(1.5f), fw, fh, Sf(6.0f), lip);
        }

        COLORREF bg = listening ? (pal.alt ? kAltMagenta : (pal.light ? RGB(254, 243, 219) : RGB(52, 38, 17)))
                                : (hov ? pal.raised_hov : pal.raised);
        Gdiplus::SolidBrush br(ToGdip(bg));
        FillRoundRect(g, fx, fy, fw, fh, Sf(6.0f), br);

        Gdiplus::Pen bd(listening ? ToGdip(pal.alt ? kAltPink : (pal.light ? RGB(217, 152, 46) : kColAmber), 210)
                                  : (pal.alt && hov ? ToGdip(kAltMagenta, 220)
                                                    : ToGdip(pal.border_col, hov ? pal.border_hov_alpha : pal.border_alpha)),
                        1.0f);
        DrawRoundRect(g, fx, fy, fw, fh, Sf(6.0f), bd);

        if (!pal.IsLightMode()) {
            Gdiplus::Pen top(Gdiplus::Color(28, 255, 255, 255), 1.0f);
            g.DrawLine(&top, fx + Sf(6.0f), fy + 1.0f, fx + fw - Sf(6.0f), fy + 1.0f);
        }

        COLORREF txt_col = listening ? (pal.alt ? RGB(255, 255, 255) : (pal.light ? RGB(154, 92, 6) : RGB(248, 215, 134)))
                                     : (muted_empty ? pal.card_sub : pal.ctrl_text);
        Gdiplus::SolidBrush br_t(ToGdip(txt_col));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(text, -1, &font, Gdiplus::RectF(fx, fy, fw, fh), &sf, &br_t);
    }

    void DrawDropdownButton(Gdiplus::Graphics& g, const Gdiplus::Font& font,
                            int x, int y, int w, int h, const wchar_t* text, HitKind kind, int index = 0) {
        AddZone(x, y, w, h, kind, index);
        bool hov = IsHovered(kind, index);
        bool prs = IsPressed(kind, index);

        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        Gdiplus::SolidBrush br(ToGdip(prs ? pal.raised_press : (hov ? pal.raised_hov : pal.raised)));
        Gdiplus::Pen bd(pal.alt && hov ? ToGdip(kAltMagenta, 220)
                                       : ToGdip(pal.border_col, hov ? pal.border_hov_alpha : pal.border_alpha),
                        1.0f);
        FillRoundRect(g, fx, fy, fw, fh, Sf(8.0f), br);
        DrawRoundRect(g, fx, fy, fw, fh, Sf(8.0f), bd);

        Gdiplus::SolidBrush br_t(ToGdip(pal.ctrl_text));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentNear);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        g.DrawString(text, -1, &font, Gdiplus::RectF(fx + Sf(12.0f), fy, fw - Sf(32.0f), fh), &sf, &br_t);

        // Dropdown chevron
        float cx = fx + fw - Sf(16.0f);
        float cy = fy + fh * 0.5f;
        float sc = static_cast<float>(dpi) / 96.0f;
        Gdiplus::Pen ch(ToGdip(pal.alt ? kAltCrimson : pal.muted), 1.5f * sc);
        ch.SetStartCap(Gdiplus::LineCapRound);
        ch.SetEndCap(Gdiplus::LineCapRound);
        ch.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawLine(&ch, cx - 3.5f * sc, cy - 1.5f * sc, cx, cy + 2.0f * sc);
        g.DrawLine(&ch, cx, cy + 2.0f * sc, cx + 3.5f * sc, cy - 1.5f * sc);
    }

    void DrawSegmented(Gdiplus::Graphics& g, const Gdiplus::Font& font,
                       int x, int y, int w, int h,
                       const std::vector<const wchar_t*>& labels,
                       int selected, float animated_pos, HitKind kind) {
        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        Gdiplus::SolidBrush track(ToGdip(pal.seg_track));
        Gdiplus::Pen bd(ToGdip(pal.border_col, pal.alt ? 195 : 20), 1.0f);
        FillRoundRect(g, fx, fy, fw, fh, Sf(8.0f), track);
        DrawRoundRect(g, fx, fy, fw, fh, Sf(8.0f), bd);

        int n = static_cast<int>(labels.size());
        float pad = Sf(3.0f);
        float seg_w = (fw - pad * 2.0f) / static_cast<float>(n);

        // Spring-sliding solid active pill (nested radius 8 - 3 = 5)
        float pill_x = fx + pad + animated_pos * seg_w;
        Gdiplus::SolidBrush pill_bg(ToGdip(pal.seg_active));
        FillRoundRect(g, pill_x, fy + pad, seg_w, fh - pad * 2.0f, Sf(5.5f), pill_bg);
        if (!pal.alt) {
            Gdiplus::Pen pill_bd(pal.light ? Gdiplus::Color(28, 0, 0, 0) : Gdiplus::Color(30, 255, 255, 255), 1.0f);
            DrawRoundRect(g, pill_x, fy + pad, seg_w, fh - pad * 2.0f, Sf(5.5f), pill_bd);
            if (!pal.light) {
                Gdiplus::Pen top_hl(Gdiplus::Color(30, 255, 255, 255), 1.0f);
                g.DrawLine(&top_hl, pill_x + Sf(5.0f), fy + pad + 1.0f, pill_x + seg_w - Sf(5.0f), fy + pad + 1.0f);
            }
        }

        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        for (int i = 0; i < n; ++i) {
            int zx = x + static_cast<int>(std::round(3.0f + i * (w - 6.0f) / n));
            int zw = static_cast<int>(std::round((w - 6.0f) / n));
            AddZone(zx, y + 2, zw, h - 4, kind, i);

            bool sel = (i == selected);
            bool hov = IsHovered(kind, i);
            Gdiplus::SolidBrush txt(ToGdip(sel ? pal.seg_active_fg : (hov ? pal.ctrl_text : (pal.alt ? kAltSlate : pal.muted))));
            Gdiplus::RectF r(fx + pad + i * seg_w, fy, seg_w, fh);
            g.DrawString(labels[i], -1, &font, r, &sf, &txt);
        }
    }

    void DrawToggleSwitch(Gdiplus::Graphics& g, int x, int y, float t, HitKind kind) {
        const int w = 44;
        const int h = 24;
        AddZone(x - 4, y - 4, w + 8, h + 8, kind, 0);

        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        bool hov = IsHovered(kind, 0);
        COLORREF off_col = hov ? pal.toggle_off_hov : pal.toggle_off;
        COLORREF on_col  = hov ? pal.toggle_on_hov : pal.toggle_on;
        Gdiplus::SolidBrush track(BlendColor(off_col, on_col, t));
        FillRoundRect(g, fx, fy, fw, fh, fh * 0.5f, track);
        if (pal.alt) {
            Gdiplus::Pen bd(ToGdip(t > 0.5f ? kAltCrimson : kAltNavy, 140), 1.0f);
            DrawRoundRect(g, fx, fy, fw, fh, fh * 0.5f, bd);
        }

        float pad = Sf(3.0f);
        float d = fh - pad * 2.0f;
        float kx = fx + pad + (fw - pad * 2.0f - d) * std::clamp(t, 0.0f, 1.0f);
        Gdiplus::SolidBrush knob(ToGdip(pal.toggle_knob));
        g.FillEllipse(&knob, kx, fy + pad, d, d);
        if (pal.light) {
            Gdiplus::Pen knob_bd(Gdiplus::Color(36, 0, 0, 0), 1.0f);
            g.DrawEllipse(&knob_bd, kx, fy + pad, d, d);
        }
    }

    static bool IsSliderKind(HitKind k) {
        return k == HitKind::SliderMouseSens || k == HitKind::SliderDeadzone ||
               k == HitKind::SliderGamepadSens || k == HitKind::SliderRumbleStrength ||
               k == HitKind::SliderWheelDeadzone || k == HitKind::SliderWheelLinearity ||
               k == HitKind::SliderCameraFov || k == HitKind::SliderSharpen ||
               k == HitKind::SliderGamma || k == HitKind::SliderContrast ||
               k == HitKind::SliderVibrance;
    }

    void ApplySliderAtX(HitKind k, int mx) {
        RECT rc = FindZoneRect(k, 0);
        if (rc.right <= rc.left) return;
        const int pad = S(6);
        const float span = static_cast<float>(std::max<int>(1, (rc.right - rc.left) - pad * 2));
        const float t = std::clamp(static_cast<float>(mx - rc.left - pad) / span, 0.0f, 1.0f);
        switch (k) {
            case HitKind::SliderMouseSens: {
                float v = 0.2f + t * (3.0f - 0.2f);
                cfg.mouse_steer_sensitivity = std::clamp(std::round(v * 20.0f) / 20.0f, 0.2f, 3.0f);
                break;
            }
            case HitKind::SliderDeadzone: {
                float v = t * 0.40f;
                cfg.gamepad_deadzone = std::clamp(std::round(v * 100.0f) / 100.0f, 0.0f, 0.40f);
                break;
            }
            case HitKind::SliderGamepadSens: {
                float v = 0.5f + t * (2.5f - 0.5f);
                cfg.gamepad_sensitivity = std::clamp(std::round(v * 20.0f) / 20.0f, 0.5f, 2.5f);
                break;
            }
            case HitKind::SliderRumbleStrength: {
                cfg.gamepad_rumble_strength = std::clamp(std::round(t * 20.0f) / 20.0f, 0.0f, 1.0f);
                break;
            }
            case HitKind::SliderWheelDeadzone: {
                float v = t * 0.25f;
                cfg.wheel_deadzone = std::clamp(std::round(v * 100.0f) / 100.0f, 0.0f, 0.25f);
                break;
            }
            case HitKind::SliderWheelLinearity: {
                float v = 0.5f + t * (2.0f - 0.5f);
                cfg.wheel_linearity = std::clamp(std::round(v * 20.0f) / 20.0f, 0.5f, 2.0f);
                break;
            }
            case HitKind::SliderCameraFov: {
                const int v = static_cast<int>(std::lround(70.0f + t * (150.0f - 70.0f)));
                cfg.camera_fov = std::clamp(v, 70, 150);
                break;
            }
            case HitKind::SliderSharpen: {
                cfg.sharpen = std::clamp(std::round(t * 20.0f) / 20.0f, 0.0f, 1.0f);
                break;
            }
            case HitKind::SliderGamma: {
                const float g = 0.50f + t * (1.80f - 0.50f);
                cfg.gamma = std::clamp(std::round(g * 20.0f) / 20.0f, 0.50f, 1.80f);
                break;
            }
            case HitKind::SliderContrast: {
                const float c = 0.50f + t * (1.50f - 0.50f);
                cfg.contrast = std::clamp(std::round(c * 20.0f) / 20.0f, 0.50f, 1.50f);
                break;
            }
            case HitKind::SliderVibrance: {
                const float v = -0.50f + t * (1.00f - (-0.50f));
                cfg.vibrance = std::clamp(std::round(v * 20.0f) / 20.0f, -0.50f, 1.00f);
                break;
            }
            default:
                return;
        }
        dirty = true;
        SetToast(Tr(StrId::ToastUnsaved));
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void DrawSlider(Gdiplus::Graphics& g, const Gdiplus::Font& f_mono,
                    int x, int y, int w, int h, float norm, const wchar_t* value_txt,
                    HitKind kind, bool muted = false) {
        const int val_w = 52;
        const int track_w = std::max(40, w - val_w - 10);
        AddZone(x - 6, y, track_w + 12, h, kind, 0);

        const float tx = Sf(static_cast<float>(x));
        const float tw = Sf(static_cast<float>(track_w));
        const float cy = Sf(static_cast<float>(y) + static_cast<float>(h) * 0.5f);
        const float th = Sf(4.0f);
        const float t = std::clamp(norm, 0.0f, 1.0f);

        Gdiplus::SolidBrush track_bg(ToGdip(pal.toggle_off));
        FillRoundRect(g, tx, cy - th * 0.5f, tw, th, th * 0.5f, track_bg);

        const float fill_w = std::max(th, tw * t);
        COLORREF fill_col = muted ? pal.muted : pal.accent;
        Gdiplus::SolidBrush track_fill(ToGdip(fill_col, muted ? 140 : 255));
        FillRoundRect(g, tx, cy - th * 0.5f, fill_w, th, th * 0.5f, track_fill);

        const bool active = (dragging_slider == kind) || IsHovered(kind, 0);
        const float kd = Sf(active ? 15.0f : 13.0f);
        const float kx = tx + tw * t - kd * 0.5f;
        Gdiplus::SolidBrush knob(ToGdip(pal.toggle_knob, muted ? 175 : 255));
        Gdiplus::Pen knob_bd(ToGdip(pal.alt ? kAltCrimson : (pal.light ? RGB(0, 0, 0) : pal.border_col), pal.alt ? 180 : 60), 1.0f);
        g.FillEllipse(&knob, kx, cy - kd * 0.5f, kd, kd);
        g.DrawEllipse(&knob_bd, kx, cy - kd * 0.5f, kd, kd);

        Gdiplus::SolidBrush vbr(ToGdip(muted ? pal.muted : pal.ctrl_text));
        Gdiplus::StringFormat sf_r;
        sf_r.SetAlignment(Gdiplus::StringAlignmentFar);
        sf_r.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(value_txt, -1, &f_mono,
                     Gdiplus::RectF(Sf(static_cast<float>(x + track_w + 8)), Sf(static_cast<float>(y)),
                                    Sf(static_cast<float>(val_w)), Sf(static_cast<float>(h))),
                     &sf_r, &vbr);
    }

    void DrawGroupedContainer(Gdiplus::Graphics& g, int x, int y, int w, int h,
                              const std::vector<int>& divider_ys = {}) {
        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(static_cast<float>(h));

        Gdiplus::SolidBrush bg(ToGdip(pal.card));
        Gdiplus::Pen bd(ToGdip(pal.card_border_col, pal.card_border_alpha), 1.0f);
        FillRoundRect(g, fx, fy, fw, fh, Sf(12.0f), bg);
        DrawRoundRect(g, fx, fy, fw, fh, Sf(12.0f), bd);

        Gdiplus::Pen div(ToGdip(pal.alt ? kAltPink : pal.border_col, pal.alt ? 135 : (pal.light ? 18 : 15)), 1.0f);
        for (int dy : divider_ys) {
            float y_line = Sf(static_cast<float>(dy));
            g.DrawLine(&div, fx + Sf(16.0f), y_line, fx + fw - Sf(16.0f), y_line);
        }
    }

    void DrawMiniKeycap(Gdiplus::Graphics& g, const Gdiplus::Font& f_mono, int x, int y, int w, const wchar_t* key) {
        float fx = Sf(static_cast<float>(x));
        float fy = Sf(static_cast<float>(y));
        float fw = Sf(static_cast<float>(w));
        float fh = Sf(22.0f);
        Gdiplus::SolidBrush bg(ToGdip(pal.alt ? kAltBlushCard : pal.raised));
        Gdiplus::Pen bd(ToGdip(pal.alt ? kAltCrimson : pal.border_col, pal.alt ? 190 : 28), 1.0f);
        FillRoundRect(g, fx, fy, fw, fh, Sf(5.0f), bg);
        DrawRoundRect(g, fx, fy, fw, fh, Sf(5.0f), bd);
        Gdiplus::SolidBrush txt(ToGdip(pal.alt ? kAltCrimson : pal.secondary));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(key, -1, &f_mono, Gdiplus::RectF(fx, fy, fw, fh), &sf, &txt);
    }

    void Paint(HDC hdc) {
        RECT client{};
        GetClientRect(hwnd, &client);
        int cw = client.right - client.left;
        int ch = client.bottom - client.top;
        if (cw <= 0 || ch <= 0) return;

        HDC mem_dc = CreateCompatibleDC(hdc);
        HBITMAP mem_bm = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ old_bm = SelectObject(mem_dc, mem_bm);

        hit_zones.clear();

        {
        Gdiplus::Graphics g(mem_dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        // Clean type scale: Segoe UI (weights 400 & 600) + Consolas for figures/keycaps
        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::FontFamily ff_mono(L"Consolas");
        Gdiplus::Font f_page_title(&ff, Sf(20.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font f_brand(&ff, Sf(15.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font f_body(&ff, Sf(13.5f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font f_body_semi(&ff, Sf(13.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font f_sub(&ff, Sf(12.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font f_sub_semi(&ff, Sf(12.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font f_mono(&ff_mono, Sf(12.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font f_mono_semi(&ff_mono, Sf(12.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

        Gdiplus::SolidBrush br_text(ToGdip(pal.text));
        Gdiplus::SolidBrush br_sec(ToGdip(pal.secondary));
        Gdiplus::SolidBrush br_mut(ToGdip(pal.muted));
        Gdiplus::SolidBrush br_card_txt(ToGdip(pal.card_text));
        Gdiplus::SolidBrush br_card_sub(ToGdip(pal.card_sub));
        Gdiplus::StringFormat sf_left;
        sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
        sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::StringFormat sf_right;
        sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
        sf_right.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        auto draw_txt = [&](int x, int y, int w, int h, const wchar_t* s, const Gdiplus::Font& f,
                            const Gdiplus::Brush& b, const Gdiplus::StringFormat* fmt = nullptr) {
            g.DrawString(s, -1, &f,
                         Gdiplus::RectF(Sf(static_cast<float>(x)), Sf(static_cast<float>(y)),
                                        Sf(static_cast<float>(w)), Sf(static_cast<float>(h))),
                         fmt ? fmt : &sf_left, &b);
        };

        // Main background and left rail
        Gdiplus::SolidBrush br_bg(ToGdip(pal.bg));
        g.FillRectangle(&br_bg, 0, 0, cw, ch);

        Gdiplus::SolidBrush br_rail(ToGdip(pal.sidebar));
        g.FillRectangle(&br_rail, 0.0f, 0.0f, Sf(static_cast<float>(kSidebarW)), static_cast<float>(ch));
        Gdiplus::Pen rail_div(ToGdip(pal.divider_col, pal.divider_alpha), pal.alt ? 2.0f : 1.0f);
        g.DrawLine(&rail_div, Sf(static_cast<float>(kSidebarW)), 0.0f,
                   Sf(static_cast<float>(kSidebarW)), static_cast<float>(ch));

        // Sidebar title and version
        if (h_icon_large) {
            HDC gdc = g.GetHDC();
            DrawIconEx(gdc, S(20), S(18), h_icon_large, S(40), S(40), 0, nullptr, DI_NORMAL);
            g.ReleaseHDC(gdc);
        }
        draw_txt(72, 18, 132, 22, L"Real Racing 3", f_brand, br_text);
        std::wstring ver_sub = L"v" + Utf8ToWide(effective_version);
        draw_txt(72, 40, 132, 18, ver_sub.c_str(), f_mono, br_mut);

        // Sidebar navigation (6 rows at 30px height, 2px gap -> y=72..262)
        const wchar_t* nav_labels[] = {
            Tr(StrId::NavDisplay),
            Tr(StrId::NavGraphics),
            Tr(StrId::NavControls),
            Tr(StrId::NavFiles),
            Tr(StrId::NavTheme),
            Tr(StrId::NavAbout),
        };
        const int nav_top = 72;
        const int nav_h = 30;
        const int nav_step = 32;

        // Animated active row pill
        {
            float ay = Sf(static_cast<float>(nav_top) + sp_nav_y.val * static_cast<float>(nav_step));
            Gdiplus::SolidBrush br_act(ToGdip(pal.nav_active));
            FillRoundRect(g, Sf(12.0f), ay, Sf(static_cast<float>(kSidebarW - 24)), Sf(static_cast<float>(nav_h)),
                          Sf(8.0f), br_act);
            if (!pal.alt) {
                Gdiplus::Pen rim(ToGdip(pal.border_col, 22), 1.0f);
                DrawRoundRect(g, Sf(12.0f), ay, Sf(static_cast<float>(kSidebarW - 24)), Sf(static_cast<float>(nav_h)),
                              Sf(8.0f), rim);
            }
            // 3px accent selection indicator
            Gdiplus::SolidBrush ind(ToGdip(pal.nav_ind));
            FillRoundRect(g, Sf(12.0f), ay + Sf(7.0f), Sf(3.0f), Sf(18.0f), Sf(1.5f), ind);
        }

        for (int i = 0; i < 6; ++i) {
            int ry = nav_top + i * nav_step;
            AddZone(12, ry, kSidebarW - 24, nav_h, HitKind::Nav, i);
            bool active = (active_tab == i);
            bool hov = IsHovered(HitKind::Nav, i);
            if (hov && !active) {
                Gdiplus::SolidBrush br_h(ToGdip(pal.nav_hov));
                FillRoundRect(g, Sf(12.0f), Sf(static_cast<float>(ry)),
                              Sf(static_cast<float>(kSidebarW - 24)), Sf(static_cast<float>(nav_h)),
                              Sf(8.0f), br_h);
            }
            COLORREF icon_col = active ? pal.nav_active_fg
                                       : (hov ? (pal.alt ? kAltCrimson : pal.text) : (pal.alt ? kAltNavy : pal.muted));
            DrawNavIcon(g, i, Sf(32.0f), Sf(static_cast<float>(ry + nav_h / 2)),
                        static_cast<float>(dpi) / 96.0f, ToGdip(icon_col),
                        active ? pal.nav_active : (hov ? pal.nav_hov : pal.sidebar));
            COLORREF lbl_col = active ? pal.nav_active_fg
                                      : (hov ? (pal.alt ? kAltCrimson : pal.text) : (pal.alt ? kAltNavy : pal.secondary));
            Gdiplus::SolidBrush tbr(ToGdip(lbl_col));
            draw_txt(50, ry, kSidebarW - 68, nav_h, nav_labels[i], active ? f_body_semi : f_body, tbr);
        }

        // Bottom actions (default: bottom-left rail; alt theme: right footer + bottom-left art)
        const bool ready = data_status.CanLaunch();
        if (!IsAltTheme()) {
            if (latest_release.update_available) {
                std::wstring up_lbl = std::wstring(Tr(StrId::BtnUpdate)) + L" v" + Utf8ToWide(latest_release.latest_version);
                DrawButton(g, f_sub_semi, 16, 388, kSidebarW - 32, 28, up_lbl.c_str(),
                           HitKind::BtnOpenUpdate, 0, false, true);
            }
            g.DrawLine(&rail_div, Sf(16.0f), Sf(428.0f), Sf(static_cast<float>(kSidebarW - 16)), Sf(428.0f));
            Gdiplus::SolidBrush dot(ToGdip(ready ? (pal.light ? RGB(20, 135, 80) : kColGreen) : (pal.light ? RGB(178, 112, 8) : kColAmber)));
            g.FillEllipse(&dot, Sf(20.0f), Sf(447.0f), Sf(7.0f), Sf(7.0f));
            draw_txt(35, 440, 165, 22, ready ? Tr(StrId::ReadyToPlay) : Tr(StrId::MissingGameFiles), f_sub, br_sec);

            DrawButton(g, f_body_semi, 16, 470, kSidebarW - 32, 38, Tr(StrId::BtnPlay), HitKind::BtnPlay, 0, true);
            DrawButton(g, f_sub, 16, 516, 88, 28, Tr(StrId::BtnSave), HitKind::BtnSave);
            DrawButton(g, f_sub, 112, 516, 88, 28, Tr(StrId::BtnReset), HitKind::BtnReset);
        } else {
            if (latest_release.update_available) {
                std::wstring up_lbl = std::wstring(Tr(StrId::BtnUpdate)) + L" v" + Utf8ToWide(latest_release.latest_version);
                DrawButton(g, f_sub_semi, 16, 268, kSidebarW - 32, 26, up_lbl.c_str(),
                           HitKind::BtnOpenUpdate, 0, false, true);
            }
            // Bottom-left area (y=302..600) kept clear of nav items and buttons
            if (bmp_teto_full) {
                const int mx = 45;
                const int my = 302;
                const int mw = 127;
                const int mh = 298;
                AddZone(mx, my, mw, mh, HitKind::TetoMascot, 0);
                float sc = sp_mascot_bounce.val;
                Gdiplus::GraphicsState gs = g.Save();
                if (std::fabs(sc - 1.0f) > 0.001f) {
                    float cx = Sf(static_cast<float>(mx) + mw * 0.5f);
                    float cy = Sf(static_cast<float>(my + mh));
                    g.TranslateTransform(cx, cy);
                    g.ScaleTransform(sc, sc);
                    g.TranslateTransform(-cx, -cy);
                }
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                g.DrawImage(bmp_teto_full.get(),
                            Sf(static_cast<float>(mx)), Sf(static_cast<float>(my)),
                            Sf(static_cast<float>(mw)), Sf(static_cast<float>(mh)));
                g.Restore(gs);
            }
            // Right-pane bottom footer bar (y=544..600, completely clear of all 4 tabs)
            g.DrawLine(&rail_div, Sf(static_cast<float>(kContentX)), Sf(544.0f),
                       Sf(static_cast<float>(kContentX + kContentW)), Sf(544.0f));
            Gdiplus::SolidBrush dot(ToGdip(ready ? kAltCrimson : kAltMagenta));
            g.FillEllipse(&dot, Sf(static_cast<float>(kContentX + 2)), Sf(572.0f), Sf(8.0f), Sf(8.0f));
            draw_txt(kContentX + 18, 560, 210, 32, ready ? Tr(StrId::ReadyToPlay) : Tr(StrId::MissingGameFiles), f_sub_semi, br_text);

            DrawButton(g, f_sub,       kContentX + 230, 558, 84,  34, Tr(StrId::BtnReset), HitKind::BtnReset);
            DrawButton(g, f_sub,       kContentX + 322, 558, 84,  34, Tr(StrId::BtnSave),  HitKind::BtnSave);
            DrawButton(g, f_body_semi, kContentX + 414, 558, 114, 34, Tr(StrId::BtnPlay),  HitKind::BtnPlay, 0, true);
        }

        // Page header
        draw_txt(kContentX, 22, 260, 28, nav_labels[active_tab], f_page_title, br_text);
        int gfx_toast_off = 286;
        if (active_tab == 1) {
            const ResourceUsageLevel usage = EstimateGraphicsResourceUsage(cfg);
            const std::wstring lvl_txt = UsageLevelText(usage);
            COLORREF lvl_col = kColAmber;
            switch (usage) {
                case ResourceUsageLevel::Low:
                    lvl_col = pal.IsLightMode() ? RGB(20, 135, 80) : kColGreen;
                    break;
                case ResourceUsageLevel::Medium:
                    lvl_col = pal.IsLightMode() ? RGB(178, 112, 8) : kColAmber;
                    break;
                case ResourceUsageLevel::High:
                    lvl_col = pal.IsLightMode() ? RGB(204, 82, 16) : RGB(242, 122, 54);
                    break;
                case ResourceUsageLevel::VeryHigh:
                    lvl_col = pal.IsLightMode() ? RGB(202, 32, 46) : kColRed;
                    break;
            }
            const wchar_t* prefix = Tr(StrId::ResourceUsagePrefix);
            Gdiplus::StringFormat sf_meas(Gdiplus::StringFormat::GenericTypographic());
            sf_meas.SetFormatFlags(sf_meas.GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
            Gdiplus::RectF r_title{}, r_pref{}, r_lvl{};
            g.MeasureString(nav_labels[active_tab], -1, &f_page_title, Gdiplus::PointF(0.0f, 0.0f), &sf_meas, &r_title);
            g.MeasureString(prefix, -1, &f_sub, Gdiplus::PointF(0.0f, 0.0f), &sf_meas, &r_pref);
            g.MeasureString(lvl_txt.c_str(), -1, &f_sub_semi, Gdiplus::PointF(0.0f, 0.0f), &sf_meas, &r_lvl);

            const float tx = Sf(static_cast<float>(kContentX)) + std::max(Sf(100.0f), r_title.Width + Sf(14.0f));
            const float ty = Sf(25.0f);
            const float th = Sf(24.0f);
            Gdiplus::StringFormat sf_inline(Gdiplus::StringFormat::GenericTypographic());
            sf_inline.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_inline.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            Gdiplus::SolidBrush br_pref(ToGdip(pal.alt ? pal.card_text : pal.secondary));
            Gdiplus::SolidBrush br_lvl(ToGdip(lvl_col));
            g.DrawString(prefix, -1, &f_sub,
                         Gdiplus::RectF(tx, ty, r_pref.Width + Sf(4.0f), th), &sf_inline, &br_pref);
            g.DrawString(lvl_txt.c_str(), -1, &f_sub_semi,
                         Gdiplus::RectF(tx + r_pref.Width, ty, r_lvl.Width + Sf(6.0f), th), &sf_inline, &br_lvl);
            gfx_toast_off = static_cast<int>(std::ceil(((tx + r_pref.Width + r_lvl.Width + Sf(12.0f)) - Sf(static_cast<float>(kContentX))) * 96.0f / static_cast<float>(dpi)));
        }
        if (!status_toast.empty()) {
            COLORREF tcol = (pal.alt && status_toast_col == kColSecondary) ? kAltCrimson
                          : (pal.light && status_toast_col == kColSecondary) ? pal.secondary
                          : (pal.light && status_toast_col == kColGreen) ? RGB(20, 135, 80)
                          : (pal.light && status_toast_col == kColAmber) ? RGB(178, 112, 8)
                          : (pal.light && status_toast_col == kColRed) ? RGB(202, 32, 46)
                          : status_toast_col;
            Gdiplus::SolidBrush br_toast(ToGdip(tcol));
            const int toast_off = (active_tab == 1) ? std::max(286, gfx_toast_off) : 240;
            if (toast_off < kContentW - 40) {
                draw_txt(kContentX + toast_off, 24, kContentW - toast_off, 24, status_toast.c_str(), f_sub_semi, br_toast, &sf_right);
            }
        }

        // Active tab body
        if (active_tab == 0) {
            // Group 1: Windowing (2 rows x 52px = 104px, y=68..172)
            DrawGroupedContainer(g, kContentX, 68, kContentW, 104, {120});
            draw_txt(kContentX + 16, 68, 190, 52, Tr(StrId::WindowMode), pal.alt ? f_body_semi : f_body, br_card_txt);
            DrawSegmented(g, f_sub_semi, kContentX + 216, 78, 296, 32,
                          {Tr(StrId::Windowed), Tr(StrId::Borderless), Tr(StrId::Fullscreen)},
                          static_cast<int>(cfg.window_mode), sp_winmode.val, HitKind::WindowMode);

            draw_txt(kContentX + 16, 120, 190, 52, Tr(StrId::Resolution), pal.alt ? f_body_semi : f_body, br_card_txt);
            if (IsCustomRes()) {
                DrawDropdownButton(g, f_body, kContentX + 216, 130, 132, 32, ResChoiceLabel(kResChoices[res_idx]), HitKind::DropRes);
                DrawInputShell(g, 602, 131, 64, 30);
                draw_txt(668, 131, 12, 30, L"x", f_sub, br_card_sub);
                DrawInputShell(g, 676, 131, 64, 30);
                draw_txt(744, 131, 20, 30, L"px", f_sub, br_card_sub);
            } else {
                DrawDropdownButton(g, f_body, kContentX + 296, 130, 216, 32, ResChoiceLabel(kResChoices[res_idx]), HitKind::DropRes);
            }

            // Group 2: Frame pacing (4 rows x 52px = 208px, y=188..396)
            DrawGroupedContainer(g, kContentX, 188, kContentW, 208, {240, 292, 344});
            draw_txt(kContentX + 16, 188, 240, 52, Tr(StrId::Vsync), pal.alt ? f_body_semi : f_body, br_card_txt);
            DrawToggleSwitch(g, kContentX + kContentW - 60, 202, sp_vsync.val, HitKind::ToggleVsync);

            draw_txt(kContentX + 16, 240, 240, 52, Tr(StrId::FpsLimit), pal.alt ? f_body_semi : f_body, br_card_txt);
            std::wstring fps_lbl = (cfg.fps_cap == kFpsChoices[fps_idx].fps)
                                       ? std::wstring(FpsChoiceLabel(kFpsChoices[fps_idx]))
                                       : (std::to_wstring(cfg.fps_cap) + L" FPS");
            DrawDropdownButton(g, f_body, kContentX + 336, 250, 176, 32, fps_lbl.c_str(), HitKind::DropFps);

            draw_txt(kContentX + 16, 298, 360, 20, Tr(StrId::UnlockMenuFps), pal.alt ? f_body_semi : f_body, br_card_txt);
            draw_txt(kContentX + 16, 318, 420, 18, Tr(StrId::UnlockMenuFpsSub), f_sub, br_card_sub);
            DrawToggleSwitch(g, kContentX + kContentW - 60, 306, sp_menu_fps.val, HitKind::ToggleMenuFps);

            draw_txt(kContentX + 16, 350, 360, 20, Tr(StrId::ShowFpsOverlay), pal.alt ? f_body_semi : f_body, br_card_txt);
            draw_txt(kContentX + 16, 370, 420, 18, Tr(StrId::ShowFpsOverlaySub), f_sub, br_card_sub);
            DrawToggleSwitch(g, kContentX + kContentW - 60, 358, sp_fps_overlay.val, HitKind::ToggleFpsOverlay);

            // In-game shortcut hints
            DrawMiniKeycap(g, f_mono, kContentX, 418, 26, L"F3");
            draw_txt(kContentX + 32, 418, 38, 22, L"FPS", f_sub, pal.alt ? br_text : br_mut);
            DrawMiniKeycap(g, f_mono, kContentX + 74, 418, 26, L"F9");
            draw_txt(kContentX + 106, 418, 44, 22, L"HUD", f_sub, pal.alt ? br_text : br_mut);
            DrawMiniKeycap(g, f_mono, kContentX + 154, 418, 34, L"F10");
            draw_txt(kContentX + 194, 418, 52, 22, Tr(StrId::HintMode), f_sub, pal.alt ? br_text : br_mut);
            DrawMiniKeycap(g, f_mono, kContentX + 250, 418, 34, L"F11");
            draw_txt(kContentX + 290, 418, 76, 22, Tr(StrId::Fullscreen), f_sub, pal.alt ? br_text : br_mut);
            DrawMiniKeycap(g, f_mono, kContentX + 370, 418, 34, L"F12");
            draw_txt(kContentX + 410, 418, 118, 22, Tr(StrId::HintScreenshot), f_sub, pal.alt ? br_text : br_mut);
        } else if (active_tab == 1) {
            // Graphics sub-tab switcher (y=54..84)
            DrawSegmented(g, f_sub_semi, kContentX, 54, 286, 30,
                          {Tr(StrId::GfxSubRendering), Tr(StrId::GfxSubPostFx)},
                          graphics_subtab, sp_gfx_subtab.val, HitKind::GraphicsSubTab);
            if (graphics_subtab == 1) {
                DrawButton(g, f_sub, kContentX + kContentW - 124, 55, 124, 28,
                           Tr(StrId::BtnResetDefaults), HitKind::BtnResetPostFx);
            }

            if (graphics_subtab == 0) {
                // Group 1: Rendering (y=96..348)
                DrawGroupedContainer(g, kContentX, 96, kContentW, 252, {146, 196, 246, 296});
                draw_txt(kContentX + 16, 96, 170, 50, Tr(StrId::Quality), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSegmented(g, f_sub_semi, kContentX + 196, 105, 316, 32,
                              {Tr(StrId::UsageLow), Tr(StrId::UsageMedium), Tr(StrId::UsageHigh), L"Ultra"},
                              static_cast<int>(cfg.quality_preset), sp_quality.val, HitKind::Quality);

                draw_txt(kContentX + 16, 146, 310, 50, Tr(StrId::RenderScale), pal.alt ? f_body_semi : f_body, br_card_txt);
                std::wstring scale_lbl = (std::fabs(cfg.render_scale - kScaleChoices[scale_idx].scale) < 0.01f)
                                             ? std::wstring(kScaleChoices[scale_idx].label)
                                             : (std::to_wstring(static_cast<int>(std::lround(cfg.render_scale * 100.0f))) + L"%");
                DrawDropdownButton(g, f_body, kContentX + 372, 155, 140, 32, scale_lbl.c_str(), HitKind::DropScale);

                draw_txt(kContentX + 16, 196, 310, 50, Tr(StrId::Anisotropic), pal.alt ? f_body_semi : f_body, br_card_txt);
                std::wstring aniso_lbl = (cfg.anisotropy == kAnisoChoices[aniso_idx].aniso)
                                             ? std::wstring(AnisoChoiceLabel(kAnisoChoices[aniso_idx]))
                                             : (cfg.anisotropy <= 1 ? std::wstring(Tr(StrId::Off)) : (std::to_wstring(cfg.anisotropy) + L"x"));
                DrawDropdownButton(g, f_body, kContentX + 372, 205, 140, 32, aniso_lbl.c_str(), HitKind::DropAniso);

                draw_txt(kContentX + 16, 246, 224, 50, Tr(StrId::RaceCameraFov), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    wchar_t fov_buf[16];
                    std::swprintf(fov_buf, std::size(fov_buf), L"%d", cfg.camera_fov);
                    const float fov_norm = static_cast<float>(cfg.camera_fov - 70) / (150.0f - 70.0f);
                    DrawSlider(g, f_mono, kContentX + 250, 247, kContentW - 266, 48, fov_norm, fov_buf, HitKind::SliderCameraFov);
                }

                draw_txt(kContentX + 16, 302, 360, 20, Tr(StrId::ExtDrawDist), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 323, 430, 18, Tr(StrId::ExtDrawDistSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 311, sp_ext_draw.val, HitKind::ToggleExtDraw);

                // Group 2: Verbose logs + Online mode + Discord Rich Presence (3 rows: y=360..526)
                DrawGroupedContainer(g, kContentX, 360, kContentW, 166, {410, 468});
                draw_txt(kContentX + 16, 360, 320, 50, Tr(StrId::VerboseLogs), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 373, sp_verbose.val, HitKind::ToggleVerbose);

                draw_txt(kContentX + 16, 418, 360, 20, Tr(StrId::OnlineMode), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 440, 430, 18, Tr(StrId::OnlineModeSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 428, sp_online_mode.val, HitKind::ToggleOnlineMode);

                draw_txt(kContentX + 16, 476, 360, 20, Tr(StrId::DiscordRpc), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 498, 430, 18, Tr(StrId::DiscordRpcSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 486, sp_discord_rpc.val, HitKind::ToggleDiscordRpc);
            } else {
                // Sub-tab 1: Anti-aliasing, scaling & textures (y=92..322, 5 rows x 46px)
                DrawGroupedContainer(g, kContentX, 92, kContentW, 230, {138, 184, 230, 276});

                const int msaa_seg = (cfg.msaa_samples >= 8) ? 3 : ((cfg.msaa_samples >= 4) ? 2 : ((cfg.msaa_samples >= 2) ? 1 : 0));
                draw_txt(kContentX + 16, 92, 180, 46, Tr(StrId::Msaa), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSegmented(g, f_sub_semi, kContentX + 250, 99, kContentW - 266, 32,
                              {Tr(StrId::Off), L"2x", L"4x", L"8x"},
                              msaa_seg, sp_msaa.val, HitKind::MsaaSeg);

                draw_txt(kContentX + 16, 138, 180, 46, Tr(StrId::PostAa), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSegmented(g, f_sub_semi, kContentX + 250, 145, kContentW - 266, 32,
                              {Tr(StrId::Off), L"FXAA", L"SMAA"},
                              static_cast<int>(cfg.aa_mode), sp_aa_mode.val, HitKind::AaModeSeg);

                draw_txt(kContentX + 16, 184, 280, 46, Tr(StrId::ScalingFilter), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    const int sf_idx = std::clamp(static_cast<int>(cfg.scaling_filter), 0,
                                                  static_cast<int>(std::size(kScaleFilterChoices)) - 1);
                    DrawDropdownButton(g, f_body, kContentX + 356, 191, 156, 32,
                                       Tr(kScaleFilterChoices[sf_idx].label_id), HitKind::DropScaleFilter);
                }

                draw_txt(kContentX + 16, 230, 280, 46, Tr(StrId::TextureUpscale), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    const int tu_idx = std::clamp(static_cast<int>(cfg.texture_upscale), 0,
                                                  static_cast<int>(std::size(kTexUpscaleChoices)) - 1);
                    DrawDropdownButton(g, f_body, kContentX + 356, 237, 156, 32,
                                       Tr(kTexUpscaleChoices[tu_idx].label_id), HitKind::DropTexUpscale);
                }

                draw_txt(kContentX + 16, 276, 220, 46, Tr(StrId::Sharpening), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    wchar_t shp_buf[16];
                    const int shp_pct = static_cast<int>(std::lround(cfg.sharpen * 100.0f));
                    if (shp_pct <= 0) {
                        wcscpy_s(shp_buf, Tr(StrId::Off));
                    } else {
                        std::swprintf(shp_buf, std::size(shp_buf), L"%d%%", shp_pct);
                    }
                    DrawSlider(g, f_mono, kContentX + 250, 277, kContentW - 266, 44,
                               cfg.sharpen, shp_buf, HitKind::SliderSharpen);
                }

                // Group 2: Color & tone (y=332..516, 4 rows x 46px)
                DrawGroupedContainer(g, kContentX, 332, kContentW, 184, {378, 424, 470});

                draw_txt(kContentX + 16, 332, 220, 46, Tr(StrId::Gamma), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    wchar_t gam_buf[16];
                    std::swprintf(gam_buf, std::size(gam_buf), L"%.2f", cfg.gamma);
                    const float gam_norm = (cfg.gamma - 0.50f) / (1.80f - 0.50f);
                    DrawSlider(g, f_mono, kContentX + 250, 333, kContentW - 266, 44,
                               gam_norm, gam_buf, HitKind::SliderGamma);
                }

                draw_txt(kContentX + 16, 378, 220, 46, Tr(StrId::Contrast), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    wchar_t con_buf[16];
                    std::swprintf(con_buf, std::size(con_buf), L"%.2f", cfg.contrast);
                    const float con_norm = (cfg.contrast - 0.50f) / (1.50f - 0.50f);
                    DrawSlider(g, f_mono, kContentX + 250, 379, kContentW - 266, 44,
                               con_norm, con_buf, HitKind::SliderContrast);
                }

                draw_txt(kContentX + 16, 424, 220, 46, Tr(StrId::Vibrance), pal.alt ? f_body_semi : f_body, br_card_txt);
                {
                    wchar_t vib_buf[16];
                    const int vib_pct = static_cast<int>(std::lround(cfg.vibrance * 100.0f));
                    if (vib_pct > 0) {
                        std::swprintf(vib_buf, std::size(vib_buf), L"+%d%%", vib_pct);
                    } else {
                        std::swprintf(vib_buf, std::size(vib_buf), L"%d%%", vib_pct);
                    }
                    const float vib_norm = (cfg.vibrance - (-0.50f)) / (1.00f - (-0.50f));
                    DrawSlider(g, f_mono, kContentX + 250, 425, kContentW - 266, 44,
                               vib_norm, vib_buf, HitKind::SliderVibrance);
                }

                draw_txt(kContentX + 16, 470, 180, 46, Tr(StrId::Tonemap), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSegmented(g, f_sub_semi, kContentX + 250, 477, kContentW - 266, 32,
                              {Tr(StrId::Off), L"ACES", Tr(StrId::TonemapFilmic)},
                              static_cast<int>(cfg.tonemap), sp_tonemap.val, HitKind::TonemapModeSeg);
            }
        } else if (active_tab == 2) {
            // Controls sub-tab switcher + Reset button (y=54..84)
            DrawSegmented(g, f_sub_semi, kContentX, 54, 348, 30,
                          {Tr(StrId::CtrlSubKeyboard), Tr(StrId::CtrlSubGamepad), Tr(StrId::CtrlSubMouseWheel)},
                          controls_subtab, sp_ctrl_subtab.val, HitKind::ControlsSubTab);
            DrawButton(g, f_sub, kContentX + kContentW - 124, 55, 124, 28,
                       controls_subtab == 0 ? Tr(StrId::BtnResetKeys) : Tr(StrId::BtnResetDefaults), HitKind::BtnResetKeys);

            if (controls_subtab == 0) {
                // Steering tuning + smooth pedals / input telemetry card (y=92..176)
                DrawGroupedContainer(g, kContentX, 92, kContentW, 84, {136});
                draw_txt(kContentX + 16, 92, 168, 44, Tr(StrId::SteerSpeed), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawInputShell(g, 434, 99, 62, 30);
                draw_txt(kContentX + 276, 92, 168, 44, Tr(StrId::SteerReturn), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawInputShell(g, 694, 99, 62, 30);

                draw_txt(kContentX + 16, 136, 176, 40, Tr(StrId::SmoothPedals), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawToggleSwitch(g, kContentX + 206, 144, sp_smooth_pedals.val, HitKind::ToggleSmoothPedals);
                draw_txt(kContentX + 276, 136, 180, 40, Tr(StrId::InputBarF4), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 144, sp_input_tel.val, HitKind::ToggleInputTelemetry);

                // Keybind table: Action | Primary | Secondary (y=186..446: 28px header + 7 rows x 33px)
                std::vector<int> key_divs = {214, 247, 280, 313, 346, 379, 412};
                DrawGroupedContainer(g, kContentX, 186, kContentW, 260, key_divs);
                Gdiplus::StringFormat sf_center;
                sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
                sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                draw_txt(kContentX + 16,  186, 136, 28, Tr(StrId::ColAction),    f_sub_semi, br_card_sub);
                draw_txt(kContentX + 164, 186, 166, 28, Tr(StrId::ColPrimary),   f_sub_semi, br_card_sub, &sf_center);
                draw_txt(kContentX + 344, 186, 166, 28, Tr(StrId::ColSecondary), f_sub_semi, br_card_sub, &sf_center);

                for (int r = 0; r < static_cast<int>(std::size(kKeyActions)); ++r) {
                    int ry = 214 + r * 33;
                    draw_txt(kContentX + 16, ry, 142, 33, Tr(kKeyActions[r].label_id), pal.alt ? f_body_semi : f_body, br_card_txt);

                    const int pri_slot = r * 2;
                    const bool pri_wait = (listening_key_slot == pri_slot);
                    const std::string& pri_val = cfg.*(kKeyActions[r].primary);
                    std::wstring pri_txt = pri_wait ? std::wstring(Tr(StrId::PressKey)) : (pri_val.empty() ? L"-" : Utf8ToWide(pri_val));
                    DrawKeycapButton(g, f_mono_semi, kContentX + 164, ry + 4, 166, 25,
                                     pri_txt.c_str(), HitKind::KeyBind, pri_slot, pri_wait, !pri_wait && pri_val.empty());

                    const int sec_slot = r * 2 + 1;
                    const bool sec_wait = (listening_key_slot == sec_slot);
                    const std::string& sec_val = cfg.*(kKeyActions[r].secondary);
                    std::wstring sec_txt = sec_wait ? std::wstring(Tr(StrId::PressKeyDel)) : (sec_val.empty() ? L"-" : Utf8ToWide(sec_val));
                    DrawKeycapButton(g, f_mono_semi, kContentX + 344, ry + 4, 166, 25,
                                     sec_txt.c_str(), HitKind::KeyBind, sec_slot, sec_wait, !sec_wait && sec_val.empty());
                }

                draw_txt(kContentX, 458, kContentW, 24,
                         Tr(StrId::ShiftHint),
                         f_sub, pal.alt ? br_sec : br_mut);
            } else if (controls_subtab == 1) {
                // Sub-tab 1: Gamepad button & trigger remapping + tuning
                draw_txt(kContentX, 92, 220, 18, Tr(StrId::PadSectionButtons), f_sub_semi, pal.alt ? br_text : br_sec);
                draw_txt(kContentX + 180, 92, kContentW - 180, 18, L"Xbox · PlayStation · Switch Pro", f_sub, pal.alt ? br_sec : br_mut, &sf_right);

                DrawGroupedContainer(g, kContentX, 112, kContentW, 170, {146, 180, 214, 248});
                auto draw_pad_drop = [&](int x, int y, int slot_idx) {
                    const auto& slot = kPadSlots[slot_idx];
                    const int ci = FindPadChoiceIndex(cfg.*(slot.field));
                    draw_txt(x, y, 94, 34, Tr(slot.label_id), f_sub_semi, br_card_txt);
                    DrawDropdownButton(g, f_sub, x + 96, y + 4, 142, 26,
                                       PadChoiceLabel(kPadButtonChoices[ci]), HitKind::DropPadBind, slot_idx);
                };
                draw_pad_drop(kContentX + 16,  112, 0); // Throttle
                draw_pad_drop(kContentX + 274, 112, 1); // Throttle 2
                draw_pad_drop(kContentX + 16,  146, 2); // Brake
                draw_pad_drop(kContentX + 274, 146, 3); // Brake 2
                draw_pad_drop(kContentX + 16,  180, 4); // Camera
                draw_pad_drop(kContentX + 274, 180, 5); // Camera 2
                draw_pad_drop(kContentX + 16,  214, 6); // Look back
                draw_pad_drop(kContentX + 274, 214, 7); // Look back 2
                draw_pad_drop(kContentX + 16,  248, 8); // Pause

                draw_txt(kContentX, 292, 220, 18, Tr(StrId::PadSectionTuning), f_sub_semi, pal.alt ? br_text : br_sec);
                DrawGroupedContainer(g, kContentX, 312, kContentW, 198, {360, 408, 460});

                wchar_t val_buf[32]{};
                swprintf_s(val_buf, L"%d%%", static_cast<int>(std::lround(cfg.gamepad_deadzone * 100.0f)));
                draw_txt(kContentX + 16, 312, 216, 48, Tr(StrId::StickDeadzone), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSlider(g, f_mono, kContentX + 240, 312, kContentW - 256, 48,
                           cfg.gamepad_deadzone / 0.40f, val_buf, HitKind::SliderDeadzone, false);

                swprintf_s(val_buf, L"%d%%", static_cast<int>(std::lround(cfg.gamepad_sensitivity * 100.0f)));
                draw_txt(kContentX + 16, 360, 216, 48, Tr(StrId::StickSensitivity), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawSlider(g, f_mono, kContentX + 240, 360, kContentW - 256, 48,
                           (cfg.gamepad_sensitivity - 0.5f) / (2.5f - 0.5f), val_buf, HitKind::SliderGamepadSens, false);

                draw_txt(kContentX + 16, 415, 360, 20, Tr(StrId::Vibration), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 435, 420, 18, Tr(StrId::VibrationSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 422, sp_rumble.val, HitKind::ToggleRumble);

                swprintf_s(val_buf, L"%d%%", static_cast<int>(std::lround(cfg.gamepad_rumble_strength * 100.0f)));
                draw_txt(kContentX + 16, 460, 216, 50, Tr(StrId::VibrationStrength), pal.alt ? f_body_semi : f_body,
                         cfg.gamepad_rumble ? br_card_txt : br_card_sub);
                DrawSlider(g, f_mono, kContentX + 240, 460, kContentW - 256, 50,
                           cfg.gamepad_rumble_strength, val_buf, HitKind::SliderRumbleStrength, !cfg.gamepad_rumble);
            } else {
                // Sub-tab 2: Mouse & Steering wheel
                draw_txt(kContentX, 92, 220, 18, Tr(StrId::MouseSection), f_sub_semi, pal.alt ? br_text : br_sec);
                DrawGroupedContainer(g, kContentX, 112, kContentW, 142, {160, 208});

                draw_txt(kContentX + 16, 117, 360, 20, Tr(StrId::ScrollWheel), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 137, 420, 18, Tr(StrId::ScrollWheelSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 124, sp_mouse_scroll.val, HitKind::ToggleMouseScroll);

                draw_txt(kContentX + 16, 165, 360, 20, Tr(StrId::MouseSteering), pal.alt ? f_body_semi : f_body, br_card_txt);
                draw_txt(kContentX + 16, 185, 420, 18, Tr(StrId::MouseSteeringSub), f_sub, br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 172, sp_mouse_steer.val, HitKind::ToggleMouseSteer);

                wchar_t val_buf[32]{};
                swprintf_s(val_buf, L"%.2fx", cfg.mouse_steer_sensitivity);
                draw_txt(kContentX + 16, 208, 216, 46, Tr(StrId::MouseSensitivity), pal.alt ? f_body_semi : f_body,
                         cfg.mouse_steering ? br_card_txt : br_card_sub);
                DrawSlider(g, f_mono, kContentX + 240, 208, kContentW - 256, 46,
                           (cfg.mouse_steer_sensitivity - 0.2f) / (3.0f - 0.2f),
                           val_buf, HitKind::SliderMouseSens, !cfg.mouse_steering);

                draw_txt(kContentX, 264, 240, 18, Tr(StrId::WheelSection), f_sub_semi, pal.alt ? br_text : br_sec);
                draw_txt(kContentX + 220, 264, kContentW - 220, 18, L"DirectInput · G29 · T300 · Moza", f_sub, pal.alt ? br_sec : br_mut, &sf_right);
                DrawGroupedContainer(g, kContentX, 284, kContentW, 234, {328, 376, 422, 470});

                draw_txt(kContentX + 16, 284, 320, 44, Tr(StrId::WheelSupport), pal.alt ? f_body_semi : f_body, br_card_txt);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 294, sp_wheel_enabled.val, HitKind::ToggleWheelEnabled);

                wchar_t ax_lbl[24]{};
                auto draw_ax_drop = [&](int x, int lbl_w, int drop_w, const wchar_t* name, int ax_num, int slot, bool dim, bool combined_brake = false) {
                    swprintf_s(ax_lbl, Tr(StrId::WheelAxisFmt), ax_num);
                    draw_txt(x, 328, lbl_w, 48, name, f_sub_semi, dim ? br_card_sub : br_card_txt);
                    DrawDropdownButton(g, f_sub, x + lbl_w + 2, 338, drop_w, 28,
                                       combined_brake ? Tr(StrId::WheelCombined) : ax_lbl, HitKind::DropWheelAxis, slot);
                };
                draw_ax_drop(kContentX + 16,  52, 100, Tr(StrId::WheelSteer), cfg.wheel_steer_axis,    0, !cfg.wheel_enabled);
                draw_ax_drop(kContentX + 186, 42, 102, Tr(StrId::WheelGas),   cfg.wheel_throttle_axis, 1, !cfg.wheel_enabled);
                draw_ax_drop(kContentX + 348, 52, 108, Tr(StrId::WheelBrake), cfg.wheel_brake_axis,    2, !cfg.wheel_enabled || cfg.wheel_combined_pedals, cfg.wheel_combined_pedals);

                draw_txt(kContentX + 16, 376, 180, 46, Tr(StrId::InvertPedals), pal.alt ? f_body_semi : f_body,
                         cfg.wheel_enabled ? br_card_txt : br_card_sub);
                DrawToggleSwitch(g, kContentX + 206, 387, sp_wheel_invert.val, HitKind::ToggleWheelInvert);
                draw_txt(kContentX + 276, 376, 180, 46, Tr(StrId::CombinedPedals), pal.alt ? f_body_semi : f_body,
                         cfg.wheel_enabled ? br_card_txt : br_card_sub);
                DrawToggleSwitch(g, kContentX + kContentW - 60, 387, sp_wheel_combined.val, HitKind::ToggleWheelCombined);

                swprintf_s(val_buf, L"%d%%", static_cast<int>(std::lround(cfg.wheel_deadzone * 100.0f)));
                draw_txt(kContentX + 16, 422, 216, 48, Tr(StrId::WheelDeadzone), pal.alt ? f_body_semi : f_body,
                         cfg.wheel_enabled ? br_card_txt : br_card_sub);
                DrawSlider(g, f_mono, kContentX + 240, 422, kContentW - 256, 48,
                           cfg.wheel_deadzone / 0.25f, val_buf, HitKind::SliderWheelDeadzone, !cfg.wheel_enabled);

                swprintf_s(val_buf, L"%d%%", static_cast<int>(std::lround(cfg.wheel_linearity * 100.0f)));
                draw_txt(kContentX + 16, 470, 216, 48, Tr(StrId::SteerLinearity), pal.alt ? f_body_semi : f_body,
                         cfg.wheel_enabled ? br_card_txt : br_card_sub);
                DrawSlider(g, f_mono, kContentX + 240, 470, kContentW - 256, 48,
                           (cfg.wheel_linearity - 0.5f) / (2.0f - 0.5f), val_buf, HitKind::SliderWheelLinearity, !cfg.wheel_enabled);
            }
        } else if (active_tab == 3) {
            // Pane 3: Files & saves
            Gdiplus::StringFormat sf_wrap;
            sf_wrap.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_wrap.SetLineAlignment(Gdiplus::StringAlignmentNear);
            g.DrawString(Tr(StrId::FilesHint),
                         -1, &f_sub,
                         Gdiplus::RectF(Sf(static_cast<float>(kContentX)), Sf(56.0f),
                                        Sf(static_cast<float>(kContentW)), Sf(34.0f)),
                         &sf_wrap, pal.alt ? &br_text : &br_sec);

            // Group 1: Version selector + Android APK + Data folder + status row (y=92..294)
            DrawGroupedContainer(g, kContentX, 92, kContentW, 202, {140, 190, 240});
            draw_txt(kContentX + 16, 92, 92, 48, Tr(StrId::Version), pal.alt ? f_body_semi : f_body, br_card_txt);
            std::wstring ver_lbl = Tr(StrId::Default);
            if (version_idx >= 0 && version_idx < static_cast<int>(version_profiles.size())) {
                ver_lbl = Utf8ToWide(version_profiles[version_idx].display_name);
            } else if (!cfg.active_version.empty()) {
                ver_lbl = Utf8ToWide(cfg.active_version);
            }
            DrawDropdownButton(g, f_body, 352, 101, 204, 30, ver_lbl.c_str(), HitKind::DropVersion);
            DrawButton(g, f_sub_semi, 564, 101, 56, 30, Tr(StrId::BtnNew), HitKind::BtnNewVersion);
            DrawButton(g, f_sub, 626, 101, 60, 30, Tr(StrId::BtnOpen), HitKind::BtnOpenVersionDir);
            DrawButton(g, f_sub, 692, 101, 64, 30, Tr(StrId::BtnDelete), HitKind::BtnDeleteVersion);

            draw_txt(kContentX + 16, 140, 96, 50, Tr(StrId::AndroidApk), pal.alt ? f_body_semi : f_body, br_card_txt);
            DrawInputShell(g, 352, 150, 244, 30);
            DrawButton(g, f_sub, 604, 150, 70, 30, Tr(StrId::BtnBrowse), HitKind::BtnBrowseApk);
            DrawButton(g, f_sub_semi, 682, 150, 74, 30, Tr(StrId::BtnExtract), HitKind::BtnExtractApk);

            draw_txt(kContentX + 16, 190, 96, 50, Tr(StrId::DataFolder), pal.alt ? f_body_semi : f_body, br_card_txt);
            DrawInputShell(g, 352, 200, 324, 30);
            DrawButton(g, f_sub, 684, 200, 72, 30, Tr(StrId::BtnBrowse), HitKind::BtnBrowseData);

            Gdiplus::SolidBrush dot(ToGdip(pal.alt ? (ready ? kAltCrimson : kAltNavy) : (pal.light ? (ready ? RGB(20, 135, 80) : RGB(178, 112, 8)) : (ready ? kColGreen : kColAmber))));
            g.FillEllipse(&dot, Sf(static_cast<float>(kContentX + 18)), Sf(263.0f), Sf(7.0f), Sf(7.0f));
            std::wstring st_main = Utf8ToWide(data_status.summary);
            draw_txt(kContentX + 34, 245, kContentW - 48, 44, st_main.c_str(), f_sub, ready ? br_card_txt : br_card_sub);

            // Section: Save data (y=306..454)
            draw_txt(kContentX, 306, 200, 20, Tr(StrId::SaveData), f_sub_semi, pal.alt ? br_text : br_sec);
            std::wstring cnt = std::to_wstring(data_status.save_file_count) +
                               (data_status.save_file_count == 1 ? Tr(StrId::SaveFileSingular) : Tr(StrId::SaveFilePlural));
            draw_txt(kContentX + 200, 306, kContentW - 200, 20, cnt.c_str(), f_mono, pal.alt ? br_sec : br_mut, &sf_right);

            DrawGroupedContainer(g, kContentX, 330, kContentW, 124, {392});
            std::wstring save_path = (Utf8ToPath(cfg.userdata_dir) / "doc").wstring();
            Gdiplus::StringFormat sf_path;
            sf_path.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_path.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            sf_path.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            sf_path.SetTrimming(Gdiplus::StringTrimmingEllipsisPath);
            draw_txt(kContentX + 16, 338, kContentW - 154, 20, save_path.c_str(), f_mono, br_card_txt, &sf_path);
            draw_txt(kContentX + 16, 360, kContentW - 154, 20,
                     Tr(StrId::SaveBackupHint), f_sub, br_card_sub);
            DrawButton(g, f_sub, kContentX + 394, 346, 118, 30, Tr(StrId::BtnRestore), HitKind::BtnRestoreBackup);

            DrawButton(g, f_sub_semi, kContentX + 16,  406, 118, 34, Tr(StrId::BtnImportSave), HitKind::BtnImportSave);
            DrawButton(g, f_sub_semi, kContentX + 142, 406, 118, 34, Tr(StrId::BtnExportSave), HitKind::BtnExportSave);
            DrawButton(g, f_sub,      kContentX + 268, 406, 118, 34, Tr(StrId::BtnSaveFolder), HitKind::BtnOpenSaveDir);
            DrawButton(g, f_sub,      kContentX + 394, 406, 118, 34, Tr(StrId::BtnScreenshots), HitKind::BtnOpenScreenshotsDir);

            // Section: Port updates (y=468..530)
            DrawGroupedContainer(g, kContentX, 468, kContentW, 62);
            draw_txt(kContentX + 16, 477, 220, 20, Tr(StrId::Updates), pal.alt ? f_body_semi : f_body, br_card_txt);
            std::wstring ust = update_status_line.empty()
                                   ? (L"v" + Utf8ToWide(effective_version))
                                   : update_status_line;
            Gdiplus::SolidBrush br_ust(ToGdip(latest_release.update_available ? (pal.alt ? kAltCrimson : (pal.light ? RGB(178, 112, 8) : kColAmber)) : pal.card_sub));
            draw_txt(kContentX + 16, 499, 224, 18, ust.c_str(), f_sub, br_ust);

            draw_txt(kContentX + 232, 468, 104, 62, Tr(StrId::AutoUpdate), f_sub, pal.alt ? br_card_txt : br_sec, &sf_right);
            DrawToggleSwitch(g, kContentX + 346, 487, sp_auto_update.val, HitKind::ToggleAutoUpdate);

            const wchar_t* chk_lbl = update_checking ? Tr(StrId::BtnChecking)
                                                     : (latest_release.update_available ? Tr(StrId::BtnUpdate) : Tr(StrId::BtnCheckNow));
            DrawButton(g, f_sub_semi, kContentX + 412, 483, 100, 32, chk_lbl,
                       HitKind::BtnCheckUpdate, 0, false, latest_release.update_available);
        } else if (active_tab == 4) {
            // Pane 4: Theme selector (4 rows x 52px = 208px, y=68..276)
            struct ThemeChoice {
                StrId name_id;
                bool has_note;
            };
            static constexpr ThemeChoice kThemes[] = {
                {StrId::ThemeDark,   false},
                {StrId::ThemeLight,  false},
                {StrId::ThemeTeto,   false},
                {StrId::ThemeWinter, true},
            };
            const int row_h = 52;
            const int top_y = 68;
            const int cur_theme_idx =
                (cfg.ui_theme == "light") ? 1 :
                (cfg.ui_theme == "teto") ? 2 :
                (cfg.ui_theme == "winter") ? 3 : 0;
            DrawGroupedContainer(g, kContentX, top_y, kContentW, row_h * 4,
                                 {top_y + row_h, top_y + row_h * 2, top_y + row_h * 3});
            Gdiplus::SolidBrush br_warn(ToGdip(pal.alt ? kAltCrimson : (pal.light ? RGB(178, 112, 8) : kColAmber)));
            for (int i = 0; i < 4; ++i) {
                const int ry = top_y + i * row_h;
                AddZone(kContentX, ry, kContentW, row_h, HitKind::SelectTheme, i);
                const bool sel = (i == cur_theme_idx);
                const bool hov = IsHovered(HitKind::SelectTheme, i);
                if (hov || sel) {
                    const COLORREF row_bg = sel ? (pal.alt ? pal.raised : pal.nav_active) : pal.nav_hov;
                    Gdiplus::SolidBrush rbg(ToGdip(row_bg, sel ? (pal.alt ? 220 : 140) : 120));
                    FillRoundRect(g, Sf(static_cast<float>(kContentX + 6)), Sf(static_cast<float>(ry + 5)),
                                  Sf(static_cast<float>(kContentW - 12)), Sf(static_cast<float>(row_h - 10)),
                                  Sf(8.0f), rbg);
                }
                // Radio ring on left
                const float rcx = Sf(static_cast<float>(kContentX + 26));
                const float rcy = Sf(static_cast<float>(ry + row_h / 2));
                const float rr = Sf(7.0f);
                Gdiplus::Pen rpen(ToGdip(sel ? pal.accent : pal.muted, sel ? 255 : 180), Sf(1.6f));
                g.DrawEllipse(&rpen, rcx - rr, rcy - rr, rr * 2.0f, rr * 2.0f);
                if (sel) {
                    const float ir = Sf(3.5f);
                    Gdiplus::SolidBrush rdot(ToGdip(pal.accent));
                    g.FillEllipse(&rdot, rcx - ir, rcy - ir, ir * 2.0f, ir * 2.0f);
                }

                if (kThemes[i].has_note) {
                    draw_txt(kContentX + 46, ry + 7, 420, 20, Tr(kThemes[i].name_id),
                             (sel || pal.alt) ? f_body_semi : f_body, br_card_txt);
                    draw_txt(kContentX + 46, ry + 27, 420, 18, Tr(StrId::ThemeWinterNote), f_sub, br_warn);
                } else {
                    draw_txt(kContentX + 46, ry, 420, row_h, Tr(kThemes[i].name_id),
                             (sel || pal.alt) ? f_body_semi : f_body, br_card_txt);
                }
            }

            // Language selector card right below theme selector (y=292..344)
            DrawGroupedContainer(g, kContentX, 292, kContentW, 52);
            draw_txt(kContentX + 16, 292, 260, 52, Tr(StrId::LanguageLabel), pal.alt ? f_body_semi : f_body, br_card_txt);
            const LangInfo& cur_lang = GetLangInfo(GetActiveUiLang());
            DrawDropdownButton(g, f_body, kContentX + kContentW - 216, 302, 200, 32,
                               cur_lang.native_name, HitKind::DropLanguage);
        } else {
            // Pane 5: About (y=68..528)
            // Card 1: Project info + GitHub & Buy Me a Coffee links (y=68..194)
            DrawGroupedContainer(g, kContentX, 68, kContentW, 126, {136});
            if (h_icon_large) {
                HDC gdc = g.GetHDC();
                DrawIconEx(gdc, S(kContentX + 16), S(82), h_icon_large, S(40), S(40), 0, nullptr, DI_NORMAL);
                g.ReleaseHDC(gdc);
            }
            std::wstring app_hdr = L"Real Racing 3 PC Port  v" + Utf8ToWide(effective_version);
            draw_txt(kContentX + 68, 80, kContentW - 84, 22, app_hdr.c_str(), f_brand, br_card_txt);
            draw_txt(kContentX + 68, 104, kContentW - 84, 18,
                     Tr(StrId::AboutByline), f_sub, br_card_sub);

            DrawButton(g, f_sub_semi, kContentX + 16,  148, 244, 34, Tr(StrId::BtnViewGithub), HitKind::BtnAboutGithub);
            DrawButton(g, f_sub_semi, kContentX + 268, 148, 244, 34, Tr(StrId::BtnBuyCoffee), HitKind::BtnAboutDonate, 0, false, true);

            // Section: Open-source credits (y=208..496)
            draw_txt(kContentX, 208, 280, 20, Tr(StrId::OpenSourceCredits), f_sub_semi, pal.alt ? br_text : br_sec);

            struct CreditRow {
                const wchar_t* name;
                StrId role_id;
                const wchar_t* license;
            };
            static constexpr CreditRow kCredits[] = {
                {L"Dynarmic",      StrId::CreditDynarmic, L"BSD-0 / MIT"},
                {L"ANGLE",         StrId::CreditAngle,    L"BSD-3"},
                {L"SDL2",          StrId::CreditSdl2,     L"zlib"},
                {L"zlib",          StrId::CreditZlib,     L"zlib"},
                {L"Boost",         StrId::CreditBoost,    L"BSL-1.0"},
                {L"rg_etc1 & stb", StrId::CreditEtcStb,   L"Public Domain"},
            };
            const int cred_top = 234;
            const int cred_row_h = 44;
            std::vector<int> cred_divs;
            for (int i = 1; i < static_cast<int>(std::size(kCredits)); ++i) {
                cred_divs.push_back(cred_top + i * cred_row_h);
            }
            DrawGroupedContainer(g, kContentX, cred_top, kContentW, cred_row_h * static_cast<int>(std::size(kCredits)), cred_divs);
            for (int i = 0; i < static_cast<int>(std::size(kCredits)); ++i) {
                int ry = cred_top + i * cred_row_h;
                draw_txt(kContentX + 16,  ry + 4,  136, 20, kCredits[i].name,           f_body_semi, br_card_txt);
                draw_txt(kContentX + 16,  ry + 23, 396, 16, Tr(kCredits[i].role_id),    f_sub,       br_card_sub);
                draw_txt(kContentX + 412, ry,      100, cred_row_h, kCredits[i].license, f_mono, br_card_sub, &sf_right);
            }

            draw_txt(kContentX, 506, kContentW, 24,
                     Tr(StrId::AboutTrademark),
                     f_sub, pal.alt ? br_sec : br_mut);
        }

        // Snowpile along the bottom edge and falling snow overlay across the launcher
        if (IsWinterTheme()) {
            PaintSnowpile(g, cw, ch);
            PaintSnowflakes(g);
        }
        }

        BitBlt(hdc, 0, 0, cw, ch, mem_dc, 0, 0, SRCCOPY);
        SelectObject(mem_dc, old_bm);
        DeleteObject(mem_bm);
        DeleteDC(mem_dc);
    }

    const HitZone* HitTest(int mx, int my) const {
        POINT pt{mx, my};
        for (const auto& z : hit_zones) {
            if (PtInRect(&z.rc, pt)) return &z;
        }
        return nullptr;
    }

    void HandleAction(HitKind kind, int idx) {
        if (listening_key_slot >= 0 && kind != HitKind::KeyBind) {
            listening_key_slot = -1;
        }
        switch (kind) {
            case HitKind::Nav:
                if (active_tab != idx) {
                    ReadEditsToConfig();
                    active_tab = idx;
                    sp_nav_y.target = static_cast<float>(active_tab);
                    UpdateTabVisibility();
                    StartAnimTimer();
                }
                break;
            case HitKind::WindowMode:
                cfg.window_mode = static_cast<WindowMode>(idx);
                sp_winmode.target = static_cast<float>(idx);
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::Quality:
                cfg.quality_preset = static_cast<QualityPreset>(idx);
                sp_quality.target = static_cast<float>(idx);
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::DropRes: {
                std::vector<std::wstring> items;
                for (const auto& r : kResChoices) items.emplace_back(ResChoiceLabel(r));
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, res_idx, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick != res_idx) {
                    res_idx = pick;
                    if (!IsCustomRes()) {
                        cfg.width = kResChoices[res_idx].w;
                        cfg.height = kResChoices[res_idx].h;
                    }
                    dirty = true;
                    UpdateTabVisibility();
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::DropFps: {
                std::vector<std::wstring> items;
                for (const auto& f : kFpsChoices) items.emplace_back(FpsChoiceLabel(f));
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, fps_idx, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && (pick != fps_idx || cfg.fps_cap != kFpsChoices[pick].fps)) {
                    fps_idx = pick;
                    cfg.fps_cap = kFpsChoices[fps_idx].fps;
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::DropScale: {
                std::vector<std::wstring> items;
                for (const auto& s : kScaleChoices) items.emplace_back(s.label);
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, scale_idx, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && (pick != scale_idx || std::fabs(cfg.render_scale - kScaleChoices[pick].scale) >= 0.01f)) {
                    scale_idx = pick;
                    cfg.render_scale = kScaleChoices[scale_idx].scale;
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::DropAniso: {
                std::vector<std::wstring> items;
                for (const auto& a : kAnisoChoices) items.emplace_back(AnisoChoiceLabel(a));
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, aniso_idx, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && (pick != aniso_idx || cfg.anisotropy != kAnisoChoices[pick].aniso)) {
                    aniso_idx = pick;
                    cfg.anisotropy = kAnisoChoices[aniso_idx].aniso;
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::DropVersion: {
                RefreshVersionProfiles();
                std::vector<std::wstring> items;
                for (const auto& vp : version_profiles) {
                    items.push_back(Utf8ToWide(vp.display_name));
                }
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, version_idx, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick < static_cast<int>(version_profiles.size()) && pick != version_idx) {
                    ReadEditsToConfig();
                    const auto base = GetPortBaseDir();
                    std::error_code ec;
                    // Persist current profile settings without reading unextracted text from ed_apk.
                    if (!cfg.active_version.empty() ||
                        std::filesystem::is_directory(base / "userdata", ec) ||
                        std::filesystem::is_directory(base / "work_bins", ec)) {
                        SaveVersionProfileMeta(base, cfg.active_version, cfg);
                    }
                    LoadVersionProfileMeta(base, version_profiles[pick].id, cfg);
                    version_idx = pick;
                    sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
                    PopulateEditsFromConfig();
                    SaveConfig(config_path, cfg);
                    SetToast(TrFmt(StrId::ToastSwitchedToFmt, Utf8ToWide(version_profiles[pick].display_name).c_str()), kColGreen);
                    StartAnimTimer();
                }
                break;
            }
            case HitKind::BtnNewVersion: {
                std::string raw_name;
                if (ShowNewVersionPopup(hwnd, hinst, dpi, pal, raw_name)) {
                    if (!IsWindow(hwnd)) break;
                    ReadEditsToConfig();
                    const auto base = GetPortBaseDir();
                    std::error_code ec;
                    if (!cfg.active_version.empty() ||
                        std::filesystem::is_directory(base / "userdata", ec) ||
                        std::filesystem::is_directory(base / "work_bins", ec)) {
                        SaveVersionProfileMeta(base, cfg.active_version, cfg);
                    }
                    std::string created_id;
                    std::string st;
                    if (CreateVersionProfile(base, raw_name, cfg, created_id, st)) {
                        RefreshVersionProfiles();
                        sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
                        PopulateEditsFromConfig();
                        SaveConfig(config_path, cfg);
                        SetToast(TrFmt(StrId::ToastCreatedFmt, Utf8ToWide(created_id).c_str()), kColGreen);
                        StartAnimTimer();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else {
                        SetToast(Utf8ToWide(st), kColRed);
                    }
                }
                break;
            }
            case HitKind::ToggleVsync:
                cfg.vsync = !cfg.vsync;
                sp_vsync.target = cfg.vsync ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleMenuFps:
                cfg.unlock_menu_fps = !cfg.unlock_menu_fps;
                sp_menu_fps.target = cfg.unlock_menu_fps ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleFpsOverlay:
                cfg.show_fps_overlay = !cfg.show_fps_overlay;
                sp_fps_overlay.target = cfg.show_fps_overlay ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::SelectTheme: {
                ReadEditsToConfig();
                static constexpr const char* kIds[] = {"", "light", "teto", "winter"};
                static constexpr StrId kNames[] = {StrId::ToastThemeDark, StrId::ToastThemeLight, StrId::ToastThemeTeto, StrId::ToastThemeWinter};
                const int ti = std::clamp(idx, 0, 3);
                cfg.ui_theme = kIds[ti];
                ApplyThemeChrome(true);
                SaveConfig(config_path, cfg);
                dirty = false;
                SetToast(Tr(kNames[ti]));
                StartAnimTimer();
                break;
            }
            case HitKind::DropLanguage: {
                const auto& langs = AvailableLanguages();
                std::vector<std::wstring> items;
                items.reserve(langs.size());
                int cur = 0;
                const UiLang active = GetActiveUiLang();
                for (size_t i = 0; i < langs.size(); ++i) {
                    items.emplace_back(GetLangInfo(langs[i]).native_name);
                    if (langs[i] == active) cur = static_cast<int>(i);
                }
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, cur, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick < static_cast<int>(langs.size()) && langs[pick] != active) {
                    ReadEditsToConfig();
                    SetActiveUiLang(langs[pick]);
                    cfg.ui_lang = UiLangToCode(langs[pick]);
                    SetWindowTextW(hwnd, Tr(StrId::AppWindowTitle));
                    SaveConfig(config_path, cfg);
                    dirty = false;
                    SetToast(TrFmt(StrId::ToastLanguageFmt, GetLangInfo(langs[pick]).native_name));
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                break;
            }
            case HitKind::ToggleExtDraw:
                cfg.extended_draw_distance = !cfg.extended_draw_distance;
                sp_ext_draw.target = cfg.extended_draw_distance ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::GraphicsSubTab:
                if (graphics_subtab != idx) {
                    graphics_subtab = std::clamp(idx, 0, 1);
                    sp_gfx_subtab.target = static_cast<float>(graphics_subtab);
                    StartAnimTimer();
                }
                break;
            case HitKind::MsaaSeg: {
                static constexpr int kMsaaVals[4] = {0, 2, 4, 8};
                const int clamped = std::clamp(idx, 0, 3);
                if (cfg.msaa_samples != kMsaaVals[clamped]) {
                    cfg.msaa_samples = kMsaaVals[clamped];
                    sp_msaa.target = static_cast<float>(clamped);
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                    StartAnimTimer();
                }
                break;
            }
            case HitKind::AaModeSeg: {
                const int clamped = std::clamp(idx, 0, 2);
                const auto next_aa = static_cast<AntiAliasingMode>(clamped);
                if (cfg.aa_mode != next_aa) {
                    cfg.aa_mode = next_aa;
                    cfg.fxaa = (next_aa == AntiAliasingMode::Fxaa);
                    sp_aa_mode.target = static_cast<float>(clamped);
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                    StartAnimTimer();
                }
                break;
            }
            case HitKind::DropScaleFilter: {
                std::vector<std::wstring> items;
                for (const auto& f : kScaleFilterChoices) items.emplace_back(Tr(f.label_id));
                const int cur = std::clamp(static_cast<int>(cfg.scaling_filter), 0,
                                           static_cast<int>(std::size(kScaleFilterChoices)) - 1);
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, cur, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick != cur) {
                    cfg.scaling_filter = kScaleFilterChoices[pick].filter;
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::DropTexUpscale: {
                std::vector<std::wstring> items;
                for (const auto& t : kTexUpscaleChoices) items.emplace_back(Tr(t.label_id));
                const int cur = std::clamp(static_cast<int>(cfg.texture_upscale), 0,
                                           static_cast<int>(std::size(kTexUpscaleChoices)) - 1);
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind), items, cur, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick != cur) {
                    cfg.texture_upscale = kTexUpscaleChoices[pick].mode;
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                }
                break;
            }
            case HitKind::TonemapModeSeg: {
                const int clamped = std::clamp(idx, 0, 2);
                const auto next_tm = static_cast<TonemapMode>(clamped);
                if (cfg.tonemap != next_tm) {
                    cfg.tonemap = next_tm;
                    sp_tonemap.target = static_cast<float>(clamped);
                    dirty = true;
                    SetToast(Tr(StrId::ToastUnsaved));
                    StartAnimTimer();
                }
                break;
            }
            case HitKind::BtnResetPostFx: {
                PcConfig def;
                cfg.msaa_samples = def.msaa_samples;
                cfg.aa_mode = def.aa_mode;
                cfg.fxaa = def.fxaa;
                cfg.scaling_filter = def.scaling_filter;
                cfg.texture_upscale = def.texture_upscale;
                cfg.sharpen = def.sharpen;
                cfg.gamma = def.gamma;
                cfg.contrast = def.contrast;
                cfg.vibrance = def.vibrance;
                cfg.tonemap = def.tonemap;
                sp_msaa.target = 0.0f;
                sp_aa_mode.target = static_cast<float>(static_cast<int>(cfg.aa_mode));
                sp_tonemap.target = static_cast<float>(static_cast<int>(cfg.tonemap));
                dirty = true;
                SetToast(Tr(StrId::ToastPostFxReset), kColGreen);
                StartAnimTimer();
                break;
            }
            case HitKind::ToggleVerbose:
                cfg.verbose_logs = !cfg.verbose_logs;
                sp_verbose.target = cfg.verbose_logs ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleOnlineMode:
                cfg.online_mode = !cfg.online_mode;
                sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleDiscordRpc:
                cfg.discord_rpc = !cfg.discord_rpc;
                sp_discord_rpc.target = cfg.discord_rpc ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::DropPadBind: {
                if (idx >= 0 && idx < static_cast<int>(std::size(kPadSlots))) {
                    std::vector<std::wstring> items;
                    items.reserve(std::size(kPadButtonChoices));
                    for (const auto& c : kPadButtonChoices) items.emplace_back(PadChoiceLabel(c));
                    const int cur = FindPadChoiceIndex(cfg.*(kPadSlots[idx].field));
                    int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind, idx), items, cur, pal);
                    if (!IsWindow(hwnd)) break;
                    if (pick >= 0 && pick < static_cast<int>(std::size(kPadButtonChoices)) && pick != cur) {
                        const std::string chosen = kPadButtonChoices[pick].token;
                        const std::string prev = cfg.*(kPadSlots[idx].field);
                        if (!chosen.empty()) {
                            for (int j = 0; j < static_cast<int>(std::size(kPadSlots)); ++j) {
                                if (j != idx && cfg.*(kPadSlots[j].field) == chosen) {
                                    cfg.*(kPadSlots[j].field) = prev;
                                }
                            }
                        }
                        cfg.*(kPadSlots[idx].field) = chosen;
                        dirty = true;
                        SetToast(std::wstring(Tr(kPadSlots[idx].label_id)) + L" -> " + PadChoiceLabel(kPadButtonChoices[pick]), kColGreen);
                    }
                }
                break;
            }
            case HitKind::DropWheelAxis: {
                if (idx >= 0 && idx <= 2) {
                    if (idx == 2 && cfg.wheel_combined_pedals) break;
                    std::vector<std::wstring> items;
                    wchar_t ax_buf[24]{};
                    for (int a = 0; a < 8; ++a) {
                        swprintf_s(ax_buf, Tr(StrId::WheelAxisFmt), a);
                        items.emplace_back(ax_buf);
                    }
                    int* field = (idx == 0) ? &cfg.wheel_steer_axis
                                            : ((idx == 1) ? &cfg.wheel_throttle_axis : &cfg.wheel_brake_axis);
                    int pick = ShowCustomDropdown(hwnd, hinst, dpi, FindZoneRect(kind, idx), items, *field, pal);
                    if (!IsWindow(hwnd)) break;
                    if (pick >= 0 && pick < 8 && pick != *field) {
                        *field = pick;
                        dirty = true;
                        SetToast(Tr(StrId::ToastUnsaved));
                    }
                }
                break;
            }
            case HitKind::ToggleWheelEnabled:
                cfg.wheel_enabled = !cfg.wheel_enabled;
                sp_wheel_enabled.target = cfg.wheel_enabled ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleWheelInvert:
                cfg.wheel_invert_pedals = !cfg.wheel_invert_pedals;
                sp_wheel_invert.target = cfg.wheel_invert_pedals ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleWheelCombined:
                cfg.wheel_combined_pedals = !cfg.wheel_combined_pedals;
                sp_wheel_combined.target = cfg.wheel_combined_pedals ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ControlsSubTab:
                if (controls_subtab != idx) {
                    ReadEditsToConfig();
                    controls_subtab = std::clamp(idx, 0, 2);
                    sp_ctrl_subtab.target = static_cast<float>(controls_subtab);
                    UpdateTabVisibility();
                    StartAnimTimer();
                }
                break;
            case HitKind::ToggleSmoothPedals:
                cfg.smooth_pedals = !cfg.smooth_pedals;
                sp_smooth_pedals.target = cfg.smooth_pedals ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleInputTelemetry:
                cfg.show_input_telemetry = !cfg.show_input_telemetry;
                sp_input_tel.target = cfg.show_input_telemetry ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleMouseScroll:
                cfg.mouse_wheel_scroll = !cfg.mouse_wheel_scroll;
                sp_mouse_scroll.target = cfg.mouse_wheel_scroll ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleMouseSteer:
                cfg.mouse_steering = !cfg.mouse_steering;
                sp_mouse_steer.target = cfg.mouse_steering ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::ToggleRumble:
                cfg.gamepad_rumble = !cfg.gamepad_rumble;
                sp_rumble.target = cfg.gamepad_rumble ? 1.0f : 0.0f;
                dirty = true;
                SetToast(Tr(StrId::ToastUnsaved));
                StartAnimTimer();
                break;
            case HitKind::TetoMascot:
                PlaySoundW(reinterpret_cast<LPCWSTR>(kTetoVoiceWav), nullptr,
                           SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
                sp_mascot_bounce.val = 1.05f;
                sp_mascot_bounce.target = 1.0f;
                StartAnimTimer();
                break;
            case HitKind::KeyBind: {
                listening_key_slot = (listening_key_slot == idx) ? -1 : idx;
                if (listening_key_slot >= 0) {
                    const bool is_sec = (listening_key_slot % 2) == 1;
                    SetToast(is_sec ? Tr(StrId::ToastPressAnyKeyDel) : Tr(StrId::ToastPressAnyKey), kColAmber);
                } else {
                    SetToast(L"");
                }
                SetFocus(hwnd);
                break;
            }
            case HitKind::BtnResetKeys: {
                PcConfig def;
                if (controls_subtab == 0) {
                    cfg.steer_ramp_rate = def.steer_ramp_rate;
                    cfg.steer_return_rate = def.steer_return_rate;
                    cfg.smooth_pedals = def.smooth_pedals;
                    cfg.show_input_telemetry = def.show_input_telemetry;
                    sp_smooth_pedals.target = cfg.smooth_pedals ? 1.0f : 0.0f;
                    sp_input_tel.target = cfg.show_input_telemetry ? 1.0f : 0.0f;
                    cfg.key_throttle = def.key_throttle;
                    cfg.key_throttle_2 = def.key_throttle_2;
                    cfg.key_brake = def.key_brake;
                    cfg.key_brake_2 = def.key_brake_2;
                    cfg.key_left = def.key_left;
                    cfg.key_left_2 = def.key_left_2;
                    cfg.key_right = def.key_right;
                    cfg.key_right_2 = def.key_right_2;
                    cfg.key_camera = def.key_camera;
                    cfg.key_camera_2 = def.key_camera_2;
                    cfg.key_rear_view = def.key_rear_view;
                    cfg.key_rear_view_2 = def.key_rear_view_2;
                    cfg.key_confirm = def.key_confirm;
                    cfg.key_back = def.key_back;
                    cfg.key_pause = def.key_pause;
                    cfg.key_pause_2 = def.key_pause_2;
                    PopulateEditsFromConfig();
                    SetToast(Tr(StrId::ToastKeysReset), kColGreen);
                    StartAnimTimer();
                } else if (controls_subtab == 1) {
                    cfg.pad_throttle = def.pad_throttle;
                    cfg.pad_throttle_2 = def.pad_throttle_2;
                    cfg.pad_brake = def.pad_brake;
                    cfg.pad_brake_2 = def.pad_brake_2;
                    cfg.pad_camera = def.pad_camera;
                    cfg.pad_camera_2 = def.pad_camera_2;
                    cfg.pad_rear_view = def.pad_rear_view;
                    cfg.pad_rear_view_2 = def.pad_rear_view_2;
                    cfg.pad_pause = def.pad_pause;
                    cfg.gamepad_deadzone = def.gamepad_deadzone;
                    cfg.gamepad_sensitivity = def.gamepad_sensitivity;
                    cfg.gamepad_rumble = def.gamepad_rumble;
                    cfg.gamepad_rumble_strength = def.gamepad_rumble_strength;
                    sp_rumble.target = cfg.gamepad_rumble ? 1.0f : 0.0f;
                    SetToast(Tr(StrId::ToastGamepadReset), kColGreen);
                    StartAnimTimer();
                } else {
                    cfg.mouse_wheel_scroll = def.mouse_wheel_scroll;
                    cfg.mouse_steering = def.mouse_steering;
                    cfg.mouse_steer_sensitivity = def.mouse_steer_sensitivity;
                    cfg.wheel_enabled = def.wheel_enabled;
                    cfg.wheel_steer_axis = def.wheel_steer_axis;
                    cfg.wheel_throttle_axis = def.wheel_throttle_axis;
                    cfg.wheel_brake_axis = def.wheel_brake_axis;
                    cfg.wheel_invert_pedals = def.wheel_invert_pedals;
                    cfg.wheel_combined_pedals = def.wheel_combined_pedals;
                    cfg.wheel_deadzone = def.wheel_deadzone;
                    cfg.wheel_linearity = def.wheel_linearity;
                    sp_mouse_scroll.target = cfg.mouse_wheel_scroll ? 1.0f : 0.0f;
                    sp_mouse_steer.target = cfg.mouse_steering ? 1.0f : 0.0f;
                    sp_wheel_enabled.target = cfg.wheel_enabled ? 1.0f : 0.0f;
                    sp_wheel_invert.target = cfg.wheel_invert_pedals ? 1.0f : 0.0f;
                    sp_wheel_combined.target = cfg.wheel_combined_pedals ? 1.0f : 0.0f;
                    SetToast(Tr(StrId::ToastMouseWheelReset), kColGreen);
                    StartAnimTimer();
                }
                dirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                break;
            }
            case HitKind::BtnBrowseApk: {
                std::filesystem::path p;
                if (PickFileDialog(hwnd, Tr(StrId::DlgPickApk),
                                   L"Android APK (*.apk)\0*.apk\0All Files (*.*)\0*.*\0", p)) {
                    SetWindowTextW(ed_apk, p.c_str());
                    SetToast(Tr(StrId::ToastClickExtract));
                }
                break;
            }
            case HitKind::BtnExtractApk: {
                ExtractApkFromPath(ReadEditText(ed_apk));
                break;
            }
            case HitKind::BtnBrowseData: {
                std::filesystem::path dir;
                if (PickFolderDialog(hwnd, Tr(StrId::DlgPickData), dir)) {
                    std::filesystem::path norm;
                    std::string st;
                    if (NormalizeGameDataDir(dir, norm, st)) {
                        cfg.readonly_files_dir = PathToUtf8(norm);
                        SetWindowTextW(ed_data, norm.c_str());
                        SaveVersionProfileMeta(GetPortBaseDir(), cfg.active_version, cfg);
                        data_status = CheckGameDataStatus(cfg);
                        SaveConfig(config_path, cfg);
                        SetToast(Tr(StrId::ToastDataFolderSet), kColGreen);
                    } else {
                        SetToast(Tr(StrId::ToastNoDepot), kColRed);
                        MessageBoxW(hwnd, Utf8ToWide(st).c_str(), Tr(StrId::DataFolder), MB_OK | MB_ICONWARNING);
                    }
                }
                break;
            }
            case HitKind::BtnOpenVersionDir: {
                std::filesystem::path dir = cfg.active_version.empty()
                                                ? GetPortBaseDir()
                                                : (GetPortBaseDir() / "versions" / Utf8ToPath(cfg.active_version));
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case HitKind::BtnDeleteVersion: {
                const std::string target_id = cfg.active_version;
                const std::wstring target_disp = target_id.empty() ? std::wstring(Tr(StrId::DefaultLegacy)) : Utf8ToWide(target_id);
                const std::filesystem::path target_root = target_id.empty()
                                                              ? GetPortBaseDir()
                                                              : (GetPortBaseDir() / "versions" / Utf8ToPath(target_id));
                const std::wstring rm_list = target_id.empty()
                                                 ? (Utf8ToWide(cfg.userdata_dir) + L"\n" +
                                                    (GetPortBaseDir() / "work_bins").wstring())
                                                 : target_root.wstring();
                std::wstring msg = TrFmt(StrId::DlgDeleteVerFmt, target_disp.c_str(), rm_list.c_str());
                int ans = MessageBoxW(hwnd, msg.c_str(), Tr(StrId::DlgDeleteVerTitle),
                                      MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                if (ans == IDYES) {
                    std::string st;
                    bool ok = DeleteVersionProfile(GetPortBaseDir(), target_id, Utf8ToPath(cfg.readonly_files_dir), st);
                    if (ok) {
                        auto remaining = ListVersionProfiles(GetPortBaseDir());
                        if (!remaining.empty()) {
                            LoadVersionProfileMeta(GetPortBaseDir(), remaining.front().id, cfg);
                        } else {
                            cfg.active_version.clear();
                            cfg.apk_path.clear();
                            cfg.readonly_files_dir.clear();
                            cfg.userdata_dir.clear();
                            cfg.work_bins_dir.clear();
                            cfg.online_mode = false;
                            ApplyPortableDefaultPaths(cfg);
                        }
                        SaveConfig(config_path, cfg);
                    }
                    RefreshVersionProfiles();
                    sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
                    PopulateEditsFromConfig();
                    SetToast(ok ? Tr(StrId::ToastVersionDeleted) : Tr(StrId::ToastDeleteFailed), ok ? kColGreen : kColRed);
                    MessageBoxW(hwnd, Utf8ToWide(st).c_str(), ok ? Tr(StrId::ToastVersionDeleted) : Tr(StrId::ToastDeleteFailed),
                                MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
                    StartAnimTimer();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                break;
            }
            case HitKind::BtnAboutGithub: {
                std::wstring url = L"https://github.com/" + Utf8ToWide(kGithubRepoSlug);
                ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case HitKind::BtnAboutDonate: {
                std::wstring url = Utf8ToWide(kDonationUrl);
                ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case HitKind::BtnImportSave: {
                ReadEditsToConfig();
                std::vector<std::filesystem::path> files;
                if (PickSaveFilesDialog(hwnd, Tr(StrId::DlgImportSave),
                                        L"RR3 Save Files (*.dat;*.zip)\0*.dat;*.zip\0All Files (*.*)\0*.*\0", files)) {
                    std::string st;
                    bool ok = ImportSaveFiles(files, Utf8ToPath(cfg.userdata_dir), st);
                    data_status = CheckGameDataStatus(cfg);
                    SetToast(ok ? Tr(StrId::ToastSaveImported) : Tr(StrId::ToastImportFailed), ok ? kColGreen : kColRed);
                    MessageBoxW(hwnd, Utf8ToWide(st).c_str(), ok ? Tr(StrId::ToastImportComplete) : Tr(StrId::ToastImportFailed),
                                MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
                }
                break;
            }
            case HitKind::BtnExportSave: {
                ReadEditsToConfig();
                std::filesystem::path dst;
                if (SaveFileDialog(hwnd, Tr(StrId::DlgExportSave),
                                   L"RR3 Save File (*.dat)\0*.dat\0Full Save Backup (*.zip)\0*.zip\0",
                                   L"character.2.dat", dst)) {
                    std::string st;
                    bool ok = ExportSaveFile(Utf8ToPath(cfg.userdata_dir), dst, st);
                    SetToast(ok ? Tr(StrId::ToastSaveExported) : Tr(StrId::ToastExportFailed), ok ? kColGreen : kColRed);
                    MessageBoxW(hwnd, Utf8ToWide(st).c_str(), ok ? Tr(StrId::ToastExportComplete) : Tr(StrId::ToastExportFailed),
                                MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
                }
                break;
            }
            case HitKind::BtnRestoreBackup: {
                ReadEditsToConfig();
                const auto ud_p = Utf8ToPath(cfg.userdata_dir);
                const auto backups = ListSaveBackups(ud_p);
                if (backups.empty()) {
                    SetToast(Tr(StrId::ToastNoBackups), kColAmber);
                    break;
                }
                std::vector<std::wstring> items;
                items.reserve(backups.size());
                for (const auto& b : backups) {
                    items.push_back(Utf8ToWide(b.display_label));
                }
                RECT anchor = FindZoneRect(kind);
                anchor.left = anchor.right - S(280);
                int pick = ShowCustomDropdown(hwnd, hinst, dpi, anchor, items, 0, pal);
                if (!IsWindow(hwnd)) break;
                if (pick >= 0 && pick < static_cast<int>(backups.size())) {
                    const auto& sel = backups[pick];
                    std::wstring msg = TrFmt(StrId::DlgRestoreFmt, Utf8ToWide(sel.display_label).c_str());
                    if (MessageBoxW(hwnd, msg.c_str(), Tr(StrId::DlgRestoreTitle),
                                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
                        std::string st;
                        bool ok = RestoreSaveBackup(sel.path, ud_p, st);
                        data_status = CheckGameDataStatus(cfg);
                        SetToast(ok ? Tr(StrId::ToastSaveRestored) : Tr(StrId::ToastRestoreFailed), ok ? kColGreen : kColRed);
                        MessageBoxW(hwnd, Utf8ToWide(st).c_str(),
                                    ok ? Tr(StrId::ToastRestoreComplete) : Tr(StrId::ToastRestoreFailed),
                                    MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
                    }
                }
                break;
            }
            case HitKind::BtnOpenSaveDir: {
                ReadEditsToConfig();
                auto doc = Utf8ToPath(cfg.userdata_dir) / "doc";
                std::error_code ec;
                std::filesystem::create_directories(doc, ec);
                ShellExecuteW(hwnd, L"open", doc.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case HitKind::BtnOpenScreenshotsDir: {
                auto shots = GetPortBaseDir() / "screenshots";
                std::error_code ec;
                std::filesystem::create_directories(shots, ec);
                ShellExecuteW(hwnd, L"open", shots.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case HitKind::ToggleAutoUpdate:
                ReadEditsToConfig();
                cfg.auto_install_updates = !cfg.auto_install_updates;
                sp_auto_update.target = cfg.auto_install_updates ? 1.0f : 0.0f;
                dirty = !SaveConfig(config_path, cfg);
                SetToast(cfg.auto_install_updates ? Tr(StrId::ToastAutoUpdateOn) : Tr(StrId::ToastAutoUpdateOff), kColGreen);
                StartAnimTimer();
                break;
            case HitKind::BtnCheckUpdate:
                if (latest_release.update_available) {
                    OpenUpdateDialog(false);
                } else {
                    StartUpdateCheckAsync(true);
                }
                break;
            case HitKind::BtnOpenUpdate:
                OpenUpdateDialog(false);
                break;
            case HitKind::BtnReset: {
                std::string k_ver = cfg.active_version;
                std::string k_apk = cfg.apk_path, k_ro = cfg.readonly_files_dir;
                std::string k_ud = cfg.userdata_dir, k_wb = cfg.work_bins_dir;
                std::string k_theme = cfg.ui_theme, k_lang = cfg.ui_lang, k_dapp = cfg.discord_app_id;
                cfg = PcConfig{};
                cfg.active_version = k_ver;
                cfg.apk_path = k_apk;
                cfg.readonly_files_dir = k_ro;
                cfg.userdata_dir = k_ud;
                cfg.work_bins_dir = k_wb;
                cfg.ui_theme = k_theme;
                cfg.ui_lang = k_lang;
                cfg.discord_app_id = k_dapp;
                ApplyPortableDefaultPaths(cfg);
                RefreshVersionProfiles();
                SyncIndicesFromConfig();
                PopulateEditsFromConfig();
                sp_winmode.target = static_cast<float>(static_cast<int>(cfg.window_mode));
                sp_quality.target = static_cast<float>(static_cast<int>(cfg.quality_preset));
                sp_vsync.target = cfg.vsync ? 1.0f : 0.0f;
                sp_menu_fps.target = cfg.unlock_menu_fps ? 1.0f : 0.0f;
                sp_fps_overlay.target = cfg.show_fps_overlay ? 1.0f : 0.0f;
                sp_ext_draw.target = cfg.extended_draw_distance ? 1.0f : 0.0f;
                sp_msaa.target = 0.0f;
                sp_aa_mode.target = static_cast<float>(static_cast<int>(cfg.aa_mode));
                sp_tonemap.target = static_cast<float>(static_cast<int>(cfg.tonemap));
                sp_verbose.target = cfg.verbose_logs ? 1.0f : 0.0f;
                sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
                sp_discord_rpc.target = cfg.discord_rpc ? 1.0f : 0.0f;
                sp_smooth_pedals.target = cfg.smooth_pedals ? 1.0f : 0.0f;
                sp_input_tel.target = cfg.show_input_telemetry ? 1.0f : 0.0f;
                sp_mouse_scroll.target = cfg.mouse_wheel_scroll ? 1.0f : 0.0f;
                sp_mouse_steer.target = cfg.mouse_steering ? 1.0f : 0.0f;
                sp_rumble.target = cfg.gamepad_rumble ? 1.0f : 0.0f;
                sp_wheel_enabled.target = cfg.wheel_enabled ? 1.0f : 0.0f;
                sp_wheel_invert.target = cfg.wheel_invert_pedals ? 1.0f : 0.0f;
                sp_wheel_combined.target = cfg.wheel_combined_pedals ? 1.0f : 0.0f;
                sp_auto_update.target = cfg.auto_install_updates ? 1.0f : 0.0f;
                dirty = true;
                UpdateTabVisibility();
                SetToast(Tr(StrId::ToastResetDefaults), kColGreen);
                StartAnimTimer();
                break;
            }
            case HitKind::BtnSave: {
                ReadEditsToConfig();
                const auto base = GetPortBaseDir();
                std::error_code ec;
                if (!cfg.active_version.empty() ||
                    std::filesystem::is_directory(base / "userdata", ec) ||
                    std::filesystem::is_directory(base / "work_bins", ec)) {
                    SaveVersionProfileMeta(base, cfg.active_version, cfg);
                }
                bool ok = SaveConfig(config_path, cfg);
                PopulateEditsFromConfig();
                dirty = !ok;
                SetToast(ok ? Tr(StrId::ToastSaved) : Tr(StrId::ToastSaveFailed), ok ? kColGreen : kColRed);
                break;
            }
            case HitKind::BtnPlay: {
                ReadEditsToConfig();
                const auto base = GetPortBaseDir();
                std::error_code ec;
                if (!cfg.active_version.empty() ||
                    std::filesystem::is_directory(base / "userdata", ec) ||
                    std::filesystem::is_directory(base / "work_bins", ec)) {
                    SaveVersionProfileMeta(base, cfg.active_version, cfg);
                }
                SaveConfig(config_path, cfg);
                data_status = CheckGameDataStatus(cfg);
                if (!data_status.CanLaunch()) {
                    active_tab = 3;
                    sp_nav_y.target = 3.0f;
                    UpdateTabVisibility();
                    StartAnimTimer();
                    SetToast(Tr(StrId::ToastSetupFilesFirst), kColAmber);
                    break;
                }
                StopWinterMusic(true);
                launch_requested = true;
                DestroyWindow(hwnd);
                break;
            }
            default: break;
        }
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        ConfiguratorApp* app = nullptr;
        if (msg == WM_NCCREATE) {
            app = static_cast<ConfiguratorApp*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            app->hwnd = hwnd;
        } else {
            app = reinterpret_cast<ConfiguratorApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return app ? app->WndProc(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    void ExtractApkFromPath(const std::string& chosen_apk) {
        const std::string chosen_data = ReadEditText(ed_data);
        if (chosen_apk.empty()) {
            SetToast(Tr(StrId::ToastPickApkFirst), kColRed);
            return;
        }
        const std::string saved_apk = cfg.apk_path;
        const std::string saved_ro = cfg.readonly_files_dir;
        cfg.readonly_files_dir = chosen_data;

        SetToast(Tr(StrId::ToastUnpackingApk));
        UpdateWindow(hwnd);
        std::string profile_id;
        std::string st;
        bool ok = ExtractApkToVersionProfile(Utf8ToPath(chosen_apk), GetPortBaseDir(), cfg, profile_id, st);
        if (!ok) {
            cfg.apk_path = saved_apk;
            cfg.readonly_files_dir = saved_ro;
        }
        RefreshVersionProfiles();
        sp_online_mode.target = cfg.online_mode ? 1.0f : 0.0f;
        PopulateEditsFromConfig();
        if (ok) {
            SaveConfig(config_path, cfg);
            SetToast(TrFmt(StrId::ToastReadyFmt, Utf8ToWide(profile_id).c_str()), kColGreen);
            MessageBoxW(hwnd, Utf8ToWide(st).c_str(), Tr(StrId::ToastApkUnpacked), MB_OK | MB_ICONINFORMATION);
        } else {
            SetToast(Tr(StrId::ToastApkUnpackFailed), kColRed);
            MessageBoxW(hwnd, Utf8ToWide(st).c_str(), Tr(StrId::ToastApkUnpackFailed), MB_OK | MB_ICONERROR);
        }
        StartAnimTimer();
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void HandleDroppedFiles(HDROP hdrop) {
        const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
        std::vector<std::filesystem::path> dropped;
        dropped.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
            if (len == 0) continue;
            std::wstring buf(len + 1, L'\0');
            if (DragQueryFileW(hdrop, i, buf.data(), len + 1) > 0) {
                buf.resize(len);
                dropped.emplace_back(buf);
            }
        }
        DragFinish(hdrop);

        const DropClassification cls = ClassifyDroppedPaths(dropped);
        if (cls.kind == DroppedItemKind::None) {
            SetToast(Tr(StrId::ToastDropHint), kColAmber);
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }

        ReadEditsToConfig();
        if (active_tab != 3) {
            active_tab = 3;
            sp_nav_y.target = 3.0f;
            UpdateTabVisibility();
            StartAnimTimer();
        }

        if (cls.kind == DroppedItemKind::Apk) {
            SetWindowTextW(ed_apk, cls.single_path.c_str());
            ExtractApkFromPath(PathToUtf8(cls.single_path));
        } else if (cls.kind == DroppedItemKind::SaveFiles) {
            std::string st;
            bool ok = ImportSaveFiles(cls.save_files, Utf8ToPath(cfg.userdata_dir), st);
            data_status = CheckGameDataStatus(cfg);
            SetToast(ok ? Tr(StrId::ToastSaveImported) : Tr(StrId::ToastImportFailed), ok ? kColGreen : kColRed);
            MessageBoxW(hwnd, Utf8ToWide(st).c_str(), ok ? Tr(StrId::ToastImportComplete) : Tr(StrId::ToastImportFailed),
                        MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (cls.kind == DroppedItemKind::DataFolder) {
            std::filesystem::path norm;
            std::string st;
            if (NormalizeGameDataDir(cls.single_path, norm, st)) {
                cfg.readonly_files_dir = PathToUtf8(norm);
                SetWindowTextW(ed_data, norm.c_str());
                SaveVersionProfileMeta(GetPortBaseDir(), cfg.active_version, cfg);
                data_status = CheckGameDataStatus(cfg);
                SaveConfig(config_path, cfg);
                SetToast(Tr(StrId::ToastDataFolderSet), kColGreen);
            } else {
                SetToast(Tr(StrId::ToastNoDepot), kColRed);
                MessageBoxW(hwnd, Utf8ToWide(st).c_str(), Tr(StrId::DataFolder), MB_OK | MB_ICONWARNING);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_CREATE: {
                BOOL dark = TRUE;
                DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
                COLORREF caption_col = kColSidebar;
                DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption_col, sizeof(caption_col));
                SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(h_icon_large));
                SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(h_icon_small));
                CreateControls();
                CleanupLeftoverUpdateFiles(GetExecutableDir());
                if (!screenshot_out.empty()) {
                    SetTimer(hwnd, 1, 200, nullptr);
                } else if (!disable_update_check && (cfg.auto_check_updates || !update_popup_screenshot.empty())) {
                    StartUpdateCheckAsync(!update_popup_screenshot.empty());
                }
                return 0;
            }
            case WM_APP_UPDATE_CHECK_DONE: {
                update_checking = false;
                bool manual = (wp != 0);
                auto* info = reinterpret_cast<ReleaseInfo*>(lp);
                if (info) {
                    latest_release = std::move(*info);
                    delete info;
                }
                if (!latest_release.ok) {
                    update_status_line = L"v" + Utf8ToWide(effective_version) + L" · " + Tr(StrId::UpdateStatusOffline);
                    if (manual) SetToast(Utf8ToWide(latest_release.error), kColAmber);
                } else if (latest_release.update_available) {
                    update_status_line = TrFmt(StrId::UpdateStatusAvailFmt, Utf8ToWide(latest_release.latest_version).c_str());
                    SetToast(TrFmt(StrId::ToastUpdateAvailFmt, Utf8ToWide(latest_release.latest_version).c_str()), kColAmber);
                    bool skipped = (!manual && !cfg.skipped_update_version.empty() &&
                                    latest_release.latest_version == cfg.skipped_update_version);
                    if (!skipped) {
                        OpenUpdateDialog(cfg.auto_install_updates && !manual && update_popup_screenshot.empty());
                    }
                } else {
                    update_status_line = L"v" + Utf8ToWide(effective_version) + L" · " + Tr(StrId::UpdateStatusUpToDate);
                    if (manual) SetToast(TrFmt(StrId::ToastUpToDateFmt, Utf8ToWide(effective_version).c_str()), kColGreen);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_TIMER: {
                if (wp == 1) {
                    KillTimer(hwnd, 1);
                    SnapSprings();
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
                    CaptureWindowToPng(hwnd, screenshot_out);
                    PostQuitMessage(0);
                } else if (wp == 2) {
                    StepAnimations();
                }
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                Paint(hdc);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, pal.ctrl_text);
                SetBkColor(hdc, pal.raised);
                return reinterpret_cast<LRESULT>(h_br_input);
            }
            case WM_MOUSEMOVE: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                if (dragging_slider != HitKind::None) {
                    ApplySliderAtX(dragging_slider, mx);
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return 0;
                }
                const HitZone* z = HitTest(mx, my);
                HitKind nk = z ? z->kind : HitKind::None;
                int ni = z ? z->index : -1;
                if (nk != hover_kind || ni != hover_index) {
                    hover_kind = nk;
                    hover_index = ni;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, nk != HitKind::None ? IDC_HAND : IDC_ARROW));
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (hover_kind != HitKind::None) {
                    hover_kind = HitKind::None;
                    hover_index = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                if (const HitZone* z = HitTest(mx, my)) {
                    if (IsSliderKind(z->kind)) {
                        dragging_slider = z->kind;
                        SetCapture(hwnd);
                        ApplySliderAtX(z->kind, mx);
                        return 0;
                    }
                    pressed_kind = z->kind;
                    pressed_index = z->index;
                    sp_press.target = 0.97f;
                    SetCapture(hwnd);
                    StartAnimTimer();
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                int mx = GET_X_LPARAM(lp);
                int my = GET_Y_LPARAM(lp);
                if (dragging_slider != HitKind::None) {
                    ApplySliderAtX(dragging_slider, mx);
                    dragging_slider = HitKind::None;
                    if (GetCapture() == hwnd) ReleaseCapture();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                HitKind pk = pressed_kind;
                int pi = pressed_index;
                pressed_kind = HitKind::None;
                pressed_index = -1;
                sp_press.target = 1.0f;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (const HitZone* z = HitTest(mx, my)) {
                    if (z->kind == pk && z->index == pi) {
                        HandleAction(pk, pi);
                    }
                }
                if (IsWindow(hwnd)) {
                    StartAnimTimer();
                }
                return 0;
            }
            case WM_CAPTURECHANGED:
            case WM_CANCELMODE: {
                if (dragging_slider != HitKind::None || pressed_kind != HitKind::None) {
                    dragging_slider = HitKind::None;
                    pressed_kind = HitKind::None;
                    pressed_index = -1;
                    sp_press.target = 1.0f;
                    if (IsWindow(hwnd)) {
                        StartAnimTimer();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                const int total_slots = static_cast<int>(std::size(kKeyActions)) * 2;
                if (listening_key_slot >= 0 && listening_key_slot < total_slots) {
                    const int row = listening_key_slot / 2;
                    const bool is_sec = (listening_key_slot % 2) == 1;
                    if (is_sec && (wp == VK_DELETE || wp == VK_BACK)) {
                        cfg.*(kKeyActions[row].secondary) = "";
                        dirty = true;
                        SetToast(TrFmt(StrId::ToastSecClearedFmt, Tr(kKeyActions[row].label_id)), kColGreen);
                        listening_key_slot = -1;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    std::string kn = VkToSdlKeyName(wp, lp);
                    if (!kn.empty()) {
                        if (is_sec) {
                            cfg.*(kKeyActions[row].secondary) = kn;
                        } else {
                            cfg.*(kKeyActions[row].primary) = kn;
                            if (row == 6) cfg.key_back = kn; // Pause primary also syncs Back
                        }
                        dirty = true;
                        SetToast(std::wstring(Tr(kKeyActions[row].label_id)) + (is_sec ? L" (2nd) -> " : L" -> ") + Utf8ToWide(kn), kColGreen);
                        listening_key_slot = -1;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                break;
            }
            case WM_DROPFILES:
                HandleDroppedFiles(reinterpret_cast<HDROP>(wp));
                return 0;
            case WM_DESTROY:
                alive_flag->store(false, std::memory_order_release);
                StopWinterMusic(true);
                if (anim_timer_on) KillTimer(hwnd, 2);
                bmp_teto_full.reset();
                if (h_ui_font) DeleteObject(h_ui_font);
                if (h_mono_font) DeleteObject(h_mono_font);
                if (h_br_input) DeleteObject(h_br_input);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

} // namespace

bool RunLauncherUi(const LauncherOptions& opts, PcConfig& out_cfg) {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    ULONG_PTR gdip_token = 0;
    Gdiplus::GdiplusStartupInput gdip_in;
    Gdiplus::GdiplusStartup(&gdip_token, &gdip_in, nullptr);

    ConfiguratorApp app;
    app.hinst = hinst;
    app.config_path = opts.config_path.empty() ? ResolveDefaultConfigPath() : opts.config_path;
    app.active_tab = std::clamp(opts.initial_tab, 0, 5);
    app.graphics_subtab = (app.active_tab == 1) ? std::clamp(opts.initial_controls_subtab, 0, 1) : 0;
    app.controls_subtab = (app.active_tab == 2) ? std::clamp(opts.initial_controls_subtab, 0, 2) : 0;
    app.screenshot_out = opts.screenshot_out;
    app.update_popup_screenshot = opts.update_popup_screenshot;
    app.disable_update_check = opts.disable_update_check;
    if (!opts.simulate_version.empty()) {
        app.effective_version = opts.simulate_version;
    }

    app.cfg = LoadConfig(app.config_path);
    SaveDefaultConfigIfMissing(app.config_path, app.cfg);
    SetActiveUiLang(ParseUiLang(app.cfg.ui_lang));
    app.pal = ThemePalette::Make(app.cfg.ui_theme);
    app.data_status = CheckGameDataStatus(app.cfg);

    HDC screen_dc = GetDC(nullptr);
    app.dpi = static_cast<UINT>(GetDeviceCaps(screen_dc, LOGPIXELSX));
    ReleaseDC(nullptr, screen_dc);
    if (app.dpi < 96) app.dpi = 96;

    app.h_icon_large = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                                     IMAGE_ICON, 64, 64, LR_DEFAULTCOLOR));
    app.h_icon_small = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                                     IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));

    static bool class_registered = false;
    if (!class_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = ConfiguratorApp::StaticWndProc;
        wc.hInstance = hinst;
        wc.hIcon = app.h_icon_large;
        wc.hIconSm = app.h_icon_small;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"RR3PcConfiguratorWnd";
        RegisterClassExW(&wc);
        class_registered = true;
    }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rc{0, 0, app.S(kBaseW), app.S(app.BaseHeight())};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int win_w = rc.right - rc.left;
    int win_h = rc.bottom - rc.top;

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int wx = work.left + std::max(0L, (work.right - work.left - win_w) / 2);
    int wy = work.top + std::max(0L, (work.bottom - work.top - win_h) / 2);

    HWND hwnd = CreateWindowExW(0, L"RR3PcConfiguratorWnd", Tr(StrId::AppWindowTitle),
                                style, wx, wy, win_w, win_h, nullptr, nullptr, hinst, &app);
    if (!hwnd) {
        if (app.h_icon_large) DestroyIcon(app.h_icon_large);
        if (app.h_icon_small) DestroyIcon(app.h_icon_small);
        Gdiplus::GdiplusShutdown(gdip_token);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return false;
    }

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (app.listening_key_slot < 0 && IsDialogMessageW(hwnd, &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    bool should_launch = app.launch_requested;
    if (should_launch) {
        out_cfg = app.cfg;
    }

    app.bmp_teto_full.reset();
    if (app.h_icon_large) DestroyIcon(app.h_icon_large);
    if (app.h_icon_small) DestroyIcon(app.h_icon_small);
    Gdiplus::GdiplusShutdown(gdip_token);
    if (SUCCEEDED(com_hr)) CoUninitialize();
    return should_launch;
}
