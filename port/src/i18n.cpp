#include "i18n.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>

namespace {

constexpr std::array<LangInfo, static_cast<size_t>(UiLang::Count)> kLangInfos = {{
    {UiLang::En,     "en",      L"English",  "en", "US", "USA", "en_US"},
    {UiLang::Fr,     "fr",      L"Français", "fr", "FR", "FRA", "fr_FR"},
    {UiLang::De,     "de",      L"Deutsch",  "de", "DE", "DEU", "de_DE"},
    {UiLang::Es,     "es",      L"Español",  "es", "ES", "ESP", "es_ES"},
    {UiLang::It,     "it",      L"Italiano", "it", "IT", "ITA", "it_IT"},
    {UiLang::Ja,     "ja",      L"日本語",    "ja", "JP", "JPN", "ja_JP"},
    {UiLang::ZhHans, "zh-Hans", L"简体中文",  "zh", "CN", "CHN", "zh_CN"},
    {UiLang::ZhHant, "zh-Hant", L"繁體中文",  "zh", "TW", "TWN", "zh_TW"},
    {UiLang::Ko,     "ko",      L"한국어",    "ko", "KR", "KOR", "ko_KR"},
}};

constexpr const wchar_t* kStringsEn[] = {
    // Common
    L"Real Racing 3 PC",
    L"Ready to play",
    L"Missing game files",
    L"Play",
    L"Save",
    L"Reset",
    L"Cancel",
    L"Create",
    L"Reset defaults",
    L"Off",
    L"Default",
    L"Default (legacy)",
    L"Custom",
    L"Unsaved changes",
    L"Settings saved",
    L"Couldn't save settings",
    L"Reset to defaults",

    // Sidebar nav
    L"Display",
    L"Graphics",
    L"Controls",
    L"Files & saves",
    L"Theme",
    L"About",

    // Display tab
    L"Window mode",
    L"Windowed",
    L"Borderless",
    L"Fullscreen",
    L"Resolution",
    L"Fit to screen",
    L"V-Sync",
    L"FPS limit",
    L"Uncapped",
    L"Unlock menu FPS",
    L"Lift the 30 FPS cap in menus",
    L"Show FPS overlay",
    L"Show live FPS and frame time in the corner (F3)",
    L"Mode",
    L"Screenshot",

    // Graphics tab
    L"Resource usage: ",
    L"Low",
    L"Medium",
    L"High",
    L"Very High",
    L"Rendering",
    L"Post-processing",
    L"Quality",
    L"Render scale",
    L"Anisotropic filtering",
    L"Race camera FOV",
    L"Extended draw distance",
    L"(uses more resources)",
    L"Verbose logs",
    L"Online mode",
    L"Connect to custom servers like Project Resurrection",
    L"Discord Rich Presence",
    L"Show what you're playing on your Discord profile",
    L"MSAA",
    L"Post AA",
    L"Scaling filter",
    L"Bilinear",
    L"Bicubic",
    L"Lanczos",
    L"FSR 1.0",
    L"Nearest",
    L"Texture upscale",
    L"Sharpen 1x",
    L"2x Crisp",
    L"2x Smooth",
    L"2x xBR",
    L"Sharpening",
    L"Gamma",
    L"Contrast",
    L"Vibrance",
    L"Tonemap",
    L"Filmic",
    L"Post-processing reset",

    // Controls tab
    L"Keyboard",
    L"Gamepad",
    L"Mouse & Wheel",
    L"Reset keys",
    L"Steering speed",
    L"Steering return",
    L"Smooth pedals",
    L"Input bar (F4)",
    L"Action",
    L"Primary",
    L"Secondary",
    L"Throttle",
    L"Throttle 2",
    L"Brake",
    L"Brake 2",
    L"Steer left",
    L"Steer right",
    L"Camera",
    L"Camera 2",
    L"Look back",
    L"Look back 2",
    L"Pause",
    L"Press key...",
    L"Press key / Del",
    L"Hold Shift while driving for half-lock steering and smooth pedal feathering.",
    L"Buttons & triggers",
    L"Tuning",
    L"Stick deadzone",
    L"Stick sensitivity",
    L"Controller vibration",
    L"Vibrate on curbs, crashes, and off-track driving",
    L"Vibration strength",
    L"A / Cross",
    L"B / Circle",
    L"X / Square",
    L"Y / Triangle",
    L"Menu / Options",
    L"View / Share",
    L"Mouse",
    L"Scroll wheel",
    L"Scroll menus and the garage (Shift for sideways)",
    L"Mouse steering",
    L"Press M or middle-click in a race (Esc unlocks)",
    L"Mouse sensitivity",
    L"Steering wheel & pedals",
    L"Wheel support",
    L"Steer",
    L"Gas",
    L"Brake",
    L"Combined",
    L"Axis %d",
    L"Invert pedals",
    L"Combined pedals",
    L"Wheel deadzone",
    L"Steering linearity",
    L"Press any key",
    L"Press any key (Del to clear)",
    L"%s secondary cleared",
    L"Keys reset",
    L"Gamepad reset",
    L"Mouse & wheel reset",

    // Files & saves + popups
    L"Drop an APK, data folder, or save file here. Each version stays in its own versions/ folder.",
    L"Version",
    L"New",
    L"Open",
    L"Delete",
    L"Android APK",
    L"Browse",
    L"Extract",
    L"Data folder",
    L"Save data",
    L" file",
    L" files",
    L"Import .dat or .zip. Auto-backups run on launch.",
    L"Restore...",
    L"Import save",
    L"Export save",
    L"Save folder",
    L"Screenshots",
    L"Updates",
    L"Auto-update",
    L"Checking...",
    L"Update",
    L"Check now",
    L"Switched to %s",
    L"Created %s",
    L"Click Extract to unpack APK",
    L"Pick an APK file first",
    L"Unpacking APK...",
    L"Ready: %s",
    L"APK unpacked",
    L"Couldn't unpack APK",
    L"Drop an APK, save file, or data folder",
    L"Data folder set",
    L"No .depot folder found",
    L"Version deleted",
    L"Delete failed",
    L"Save imported",
    L"Import failed",
    L"Import complete",
    L"Save exported",
    L"Export failed",
    L"Export complete",
    L"No backups yet",
    L"Save restored",
    L"Restore failed",
    L"Restore complete",
    L"Auto-update on",
    L"Auto-update off",
    L"Checking for updates...",
    L"Update v%s available",
    L"You're up to date (v%s)",
    L"Skipped v%s",
    L"Set up your Android game files first",
    L"Checking...",
    L"Offline",
    L"v%s available",
    L"Up to date",
    L"Pick a Real Racing 3 APK",
    L"Pick your com.ea.games.r3_row folder",
    L"Import save file",
    L"Export save file",
    L"Delete version",
    L"Delete \"%s\"?\n\nThis removes:\n%s\n\nYour other versions won't be touched. Export your save first if you want to keep it.",
    L"Restore save backup",
    L"Restore save backup?\n\n%s\n\nYour current save will be backed up first.",
    L"New version",
    L"Makes a folder in versions/ so this build keeps its own saves and game files.",
    L"e.g. Project Resurrection, RR3 7.6.0, My Mod",
    L"Folder: versions/%s",
    L"Type a name using letters or numbers.",
    L"versions/%s already exists.",
    L"Update available",
    L"Real Racing 3 PC Update",
    L"A new update is ready to install.\nYour saves, settings, and Android files won't be touched.",
    L"Open release on GitHub",
    L"Skip version",
    L"Later",
    L"Update now",
    L"Retry",
    L"Connecting to GitHub...",
    L"Downloading ",
    L"Unpacking update...",
    L"Restarting to install update...",
    L"Installing update...",
    L"Cancelling...",
    L"Update cancelled.",
    L"Update failed.",

    // Theme tab
    L"Dark",
    L"Light",
    L"Teto",
    L"Winter",
    L"This theme will be removed soon",
    L"Dark theme",
    L"Light theme",
    L"Teto theme",
    L"Winter theme",
    L"Language",
    L"Language: %s",

    // About tab
    L"By paithon_xd · Unofficial Windows port of Real Racing 3",
    L"View on GitHub",
    L"Buy Me a Coffee",
    L"Open-source credits",
    L"ARM64 CPU recompiler",
    L"Runs OpenGL ES on Direct3D 11",
    L"Window, audio, keyboard, and controller",
    L"Decompresses APKs, saves, and assets",
    L"C++ utilities used by Dynarmic",
    L"ETC1 texture and PNG decoding",
    L"Real Racing 3 is a trademark of Electronic Arts Inc. No EA game files are included.",

    // Startup loading screen
    L"Preparing game files",
    L"Scanning assets",
    L"Initializing graphics",
    L"Loading libraries",
    L"Initializing engine",
    L"Starting game",
    L"Loading shaders and assets",
};
static_assert(std::size(kStringsEn) == kStrCount, "kStringsEn size mismatch");

struct RegisteredTable {
    UiLang lang;
    const wchar_t* const* strings;
};

constexpr RegisteredTable kTables[] = {
    {UiLang::En, kStringsEn},
};

std::atomic<uint8_t> g_active_lang{static_cast<uint8_t>(UiLang::En)};

const wchar_t* const* FindTable(UiLang lang) {
    for (const auto& t : kTables) {
        if (t.lang == lang) return t.strings;
    }
    return nullptr;
}

std::string LowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

UiLang ParseUiLang(const std::string& code, UiLang fallback) {
    const std::string low = LowerAscii(code);
    if (low.empty()) return fallback;
    for (const auto& info : kLangInfos) {
        if (low == LowerAscii(info.code) && FindTable(info.lang) != nullptr) {
            return info.lang;
        }
    }
    if (low == "zh_cn" || low == "zh-cn") {
        return FindTable(UiLang::ZhHans) ? UiLang::ZhHans : fallback;
    }
    if (low == "zh_tw" || low == "zh-tw" || low == "zh_hk" || low == "zh-hk") {
        return FindTable(UiLang::ZhHant) ? UiLang::ZhHant : fallback;
    }
    return fallback;
}

const char* UiLangToCode(UiLang lang) {
    return GetLangInfo(lang).code;
}

const LangInfo& GetLangInfo(UiLang lang) {
    const size_t idx = static_cast<size_t>(lang);
    if (idx < kLangInfos.size()) return kLangInfos[idx];
    return kLangInfos[0];
}

const std::vector<UiLang>& AvailableLanguages() {
    static const std::vector<UiLang> kAvail = []() {
        std::vector<UiLang> out;
        out.reserve(std::size(kTables));
        for (const auto& t : kTables) out.push_back(t.lang);
        return out;
    }();
    return kAvail;
}

void SetActiveUiLang(UiLang lang) {
    if (!FindTable(lang)) lang = UiLang::En;
    g_active_lang.store(static_cast<uint8_t>(lang), std::memory_order_release);
}

UiLang GetActiveUiLang() {
    const auto idx = g_active_lang.load(std::memory_order_acquire);
    if (idx >= static_cast<uint8_t>(UiLang::Count)) return UiLang::En;
    return static_cast<UiLang>(idx);
}

const wchar_t* Tr(StrId id) {
    const size_t idx = static_cast<size_t>(id);
    if (idx >= kStrCount) return L"";
    const wchar_t* const* tbl = FindTable(GetActiveUiLang());
    if (tbl && tbl[idx] && tbl[idx][0] != L'\0') return tbl[idx];
    return kStringsEn[idx];
}

std::string TrUtf8(StrId id) {
    const wchar_t* w = Tr(id);
    if (!w || !*w) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring TrFmt(StrId id, const wchar_t* arg1, const wchar_t* arg2) {
    const wchar_t* fmt = Tr(id);
    std::wstring out;
    bool used1 = false;
    for (const wchar_t* p = fmt; *p; ++p) {
        if (p[0] == L'%' && p[1] == L's') {
            const wchar_t* rep = !used1 ? arg1 : arg2;
            used1 = true;
            if (rep) out += rep;
            ++p;
        } else {
            out.push_back(*p);
        }
    }
    return out;
}
