#include "vfs.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>

namespace {
std::string NormalizeSlashes(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool prev_slash = false;
    for (char c : s) {
        if (c == '\\') c = '/';
        if (c == '/') {
            if (prev_slash) continue;
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    return out;
}

std::filesystem::path Utf8ViewToPath(std::string_view s) {
    std::u8string u8(reinterpret_cast<const char8_t*>(s.data()), s.size());
    return std::filesystem::path(u8);
}

int64_t FileTimeToUnixSec(const FILETIME& ft) {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks <= kEpochDiff) return 0;
    return static_cast<int64_t>((ticks - kEpochDiff) / 10000000ULL);
}

bool QueryWin32Stat(const std::wstring& wpath, VfsStatResult& out) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    out.host_path = std::filesystem::path(wpath);
    out.exists = true;
    out.is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out.size = out.is_dir
                   ? 0
                   : static_cast<int64_t>((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
    out.atime_sec = FileTimeToUnixSec(fad.ftLastAccessTime);
    out.mtime_sec = FileTimeToUnixSec(fad.ftLastWriteTime);
    out.ctime_sec = FileTimeToUnixSec(fad.ftCreationTime);
    return true;
}

std::wstring MakeWidePrefix(const std::filesystem::path& dir) {
    if (dir.empty()) return {};
    std::wstring w = dir.wstring();
    if (!w.empty() && w.back() != L'\\' && w.back() != L'/') {
        w.push_back(L'\\');
    }
    return w;
}

std::wstring JoinWideRel(const std::wstring& prefix, std::string_view rel) {
    std::wstring out;
    bool ascii = true;
    for (unsigned char c : rel) {
        if (c >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        out.reserve(prefix.size() + rel.size());
        out.assign(prefix);
        for (char c : rel) {
            out.push_back(c == '/' ? L'\\' : static_cast<wchar_t>(static_cast<unsigned char>(c)));
        }
        return out;
    }
    out.assign(prefix);
    const int need = MultiByteToWideChar(CP_UTF8, 0, rel.data(), static_cast<int>(rel.size()), nullptr, 0);
    if (need > 0) {
        const size_t old = out.size();
        out.resize(old + static_cast<size_t>(need));
        MultiByteToWideChar(CP_UTF8, 0, rel.data(), static_cast<int>(rel.size()), out.data() + old, need);
        for (size_t i = old; i < out.size(); ++i) {
            if (out[i] == L'/') out[i] = L'\\';
        }
    }
    return out;
}

bool StartsWithCi(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != static_cast<unsigned char>(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool IsDepotRel(std::string_view rel) {
    return StartsWithCi(rel, ".depot/") || (rel.size() == 6 && StartsWithCi(rel, ".depot"));
}

bool IsCacheableRel(std::string_view rel) {
    return StartsWithCi(rel, ".depot/") || StartsWithCi(rel, "apk/");
}

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

std::string WideNameToLowerUtf8(const wchar_t* name) {
    std::string out;
    bool ascii = true;
    size_t len = 0;
    for (; name[len] != 0; ++len) {
        if (name[len] >= 0x80) ascii = false;
    }
    if (ascii) {
        out.resize(len);
        for (size_t i = 0; i < len; ++i) {
            char c = static_cast<char>(name[i]);
            out[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
        }
        return out;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (need > 0) {
        out.resize(static_cast<size_t>(need));
        WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(len), out.data(), need, nullptr, nullptr);
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return out;
}

VfsStatResult StatFromFindData(const std::wstring& full_wpath, const WIN32_FIND_DATAW& fd) {
    VfsStatResult out;
    out.host_path = std::filesystem::path(full_wpath);
    out.exists = true;
    out.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out.size = out.is_dir
                   ? 0
                   : static_cast<int64_t>((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
    out.atime_sec = FileTimeToUnixSec(fd.ftLastAccessTime);
    out.mtime_sec = FileTimeToUnixSec(fd.ftLastWriteTime);
    out.ctime_sec = FileTimeToUnixSec(fd.ftCreationTime);
    return out;
}

bool DirHasAnyEntries(const std::filesystem::path& dir) {
    std::wstring pat = MakeWidePrefix(dir);
    if (pat.empty()) return false;
    pat.push_back(L'*');
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool non_empty = false;
    do {
        if (std::wcscmp(fd.cFileName, L".") != 0 && std::wcscmp(fd.cFileName, L"..") != 0) {
            non_empty = true;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return non_empty;
}
} // namespace

void LayeredVfs::Initialize(const std::filesystem::path& readonly_files_dir,
                            const std::filesystem::path& userdata_dir,
                            bool is_arm32) {
    std::error_code ec;
    readonly_files_dir_ = readonly_files_dir.empty()
                              ? std::filesystem::path()
                              : std::filesystem::weakly_canonical(readonly_files_dir, ec);
    userdata_dir_ = std::filesystem::weakly_canonical(userdata_dir, ec);
    if (userdata_dir_.empty()) userdata_dir_ = userdata_dir;
    readonly_wprefix_ = MakeWidePrefix(readonly_files_dir_);
    userdata_wprefix_ = MakeWidePrefix(userdata_dir_);
    std::filesystem::create_directories(userdata_dir_, ec);
    std::filesystem::create_directories(userdata_dir_ / "cache", ec);
    std::filesystem::create_directories(userdata_dir_ / ".depot", ec);
    proc_dir_ = userdata_dir_ / "_proc";
    std::filesystem::create_directories(proc_dir_, ec);

    // Write synthetic /proc/cpuinfo and /proc/meminfo for engine hardware probing.
    // On 32-bit ARMv7 builds, NDK cpufeatures (used by FMODEx) parses /proc/cpuinfo
    // for "CPU architecture: 7" and "vfpv3"/"neon" before registering OpenSL ES output.
    {
        std::ofstream f(proc_dir_ / "cpuinfo", std::ios::binary);
        if (is_arm32) {
            f << "Processor\t: ARMv7 Processor rev 0 (v7l)\n"
              << "processor\t: 0\n"
              << "BogoMIPS\t: 38.40\n"
              << "Features\t: half thumb fastmult vfp edsp neon vfpv3 tls vfpv4 idiva idivt\n"
              << "CPU implementer\t: 0x41\n"
              << "CPU architecture: 7\n"
              << "CPU variant\t: 0x0\n"
              << "CPU part\t: 0xd05\n"
              << "CPU revision\t: 0\n"
              << "Hardware\t: Qualcomm Technologies, Inc SM8550\n";
        } else {
            f << "Processor\t: AArch64 Processor rev 0 (aarch64)\n"
              << "processor\t: 0\n"
              << "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
              << "Hardware\t: Qualcomm Technologies, Inc SM8550\n";
        }
    }
    {
        std::ofstream f(proc_dir_ / "meminfo", std::ios::binary);
        f << "MemTotal:        8388608 kB\n"
          << "MemFree:         6291456 kB\n"
          << "MemAvailable:    7340032 kB\n";
    }

    // One-time seed of writable doc/ saves from read-only com.ea.games.r3_row/files/doc/.
    auto dst_doc = userdata_dir_ / "doc";
    if (!readonly_files_dir_.empty()) {
        auto src_doc = readonly_files_dir_ / "doc";
        if (std::filesystem::exists(src_doc, ec) && !std::filesystem::exists(dst_doc, ec)) {
            std::filesystem::copy(src_doc, dst_doc,
                                  std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_existing,
                                  ec);
            if (ec) {
                std::fprintf(stderr, "[VFS] Warning seeding doc/: %s\n", ec.message().c_str());
            }
        }
    }
    std::filesystem::create_directories(dst_doc, ec);

    overlay_apk_populated_.store(DirHasAnyEntries(userdata_dir_ / "apk"), std::memory_order_relaxed);
    InvalidateAll();
}

void LayeredVfs::InvalidateOverlay() const {
    std::unique_lock<std::shared_mutex> lk(cache_mtx_);
    read_cache_.clear();
    overlay_depot_dirty_ = true;
}

void LayeredVfs::InvalidateAll() const {
    std::unique_lock<std::shared_mutex> lk(cache_mtx_);
    read_cache_.clear();
    overlay_depot_entries_.clear();
    overlay_depot_dirty_ = true;
    overlay_depot_indexed_full_ = false;
    ro_indexed_dirs_.clear();
    ro_entries_.clear();
}

void LayeredVfs::InvalidatePath(std::string_view android_path) const {
    std::string rel;
    if (!StripToRelative(android_path, rel)) {
        overlay_apk_populated_.store(true, std::memory_order_relaxed);
        InvalidateOverlay();
        return;
    }
    if (IsDepotRel(rel)) {
        InvalidateOverlay();
        return;
    }
    if (StartsWithCi(rel, "apk/") || (rel.size() == 3 && StartsWithCi(rel, "apk"))) {
        overlay_apk_populated_.store(true, std::memory_order_relaxed);
        InvalidateOverlay();
    }
}

void LayeredVfs::EnsureOverlayDepotIndexedLocked() const {
    if (!overlay_depot_dirty_) return;
    overlay_depot_entries_.clear();
    overlay_depot_dirty_ = false;
    overlay_depot_indexed_full_ = false;
    if (userdata_wprefix_.empty()) {
        overlay_depot_indexed_full_ = true;
        return;
    }

    constexpr size_t kMaxOverlayEntries = 512;
    std::vector<std::pair<std::string, std::wstring>> stack;
    stack.emplace_back(".depot", JoinWideRel(userdata_wprefix_, ".depot"));

    while (!stack.empty()) {
        auto [rel_dir, wdir] = std::move(stack.back());
        stack.pop_back();
        std::wstring dir_prefix = wdir;
        if (!dir_prefix.empty() && dir_prefix.back() != L'\\' && dir_prefix.back() != L'/') {
            dir_prefix.push_back(L'\\');
        }
        std::wstring pat = dir_prefix;
        pat.push_back(L'*');

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        bool overflow = false;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) {
                continue;
            }
            if (overlay_depot_entries_.size() >= kMaxOverlayEntries) {
                overflow = true;
                break;
            }
            std::string child_low = rel_dir;
            child_low.push_back('/');
            child_low += WideNameToLowerUtf8(fd.cFileName);
            std::wstring full_w = dir_prefix + fd.cFileName;
            VfsStatResult st = StatFromFindData(full_w, fd);
            const bool is_dir = st.is_dir;
            overlay_depot_entries_.emplace(child_low, std::move(st));
            if (is_dir) {
                stack.emplace_back(std::move(child_low), std::move(full_w));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);

        if (overflow) {
            overlay_depot_entries_.clear();
            overlay_depot_indexed_full_ = false;
            return;
        }
    }
    overlay_depot_indexed_full_ = true;
}

bool LayeredVfs::LookupCacheablePath(std::string_view rel, std::string_view rel_low, VfsStatResult& out) const {
    while (!rel.empty() && rel.back() == '/') rel.remove_suffix(1);
    while (!rel_low.empty() && rel_low.back() == '/') rel_low.remove_suffix(1);
    if (rel.empty()) return false;

    const std::string key_str(rel_low);
    const bool is_depot = IsDepotRel(rel_low);

    // 1. Check writable userdata overlay first (zero-syscall in-memory index for small .depot overlays).
    if (is_depot) {
        bool need_direct_overlay = false;
        bool need_index_overlay = false;
        {
            std::shared_lock<std::shared_mutex> lk(cache_mtx_);
            if (overlay_depot_dirty_) {
                need_index_overlay = true;
            } else if (overlay_depot_indexed_full_) {
                auto it = overlay_depot_entries_.find(key_str);
                if (it != overlay_depot_entries_.end()) {
                    out = it->second;
                    return true;
                }
            } else {
                need_direct_overlay = true;
            }
        }
        if (need_index_overlay) {
            std::unique_lock<std::shared_mutex> lk(cache_mtx_);
            EnsureOverlayDepotIndexedLocked();
            if (overlay_depot_indexed_full_) {
                auto it = overlay_depot_entries_.find(key_str);
                if (it != overlay_depot_entries_.end()) {
                    out = it->second;
                    return true;
                }
            } else {
                need_direct_overlay = true;
            }
        }
        if (need_direct_overlay) {
            std::wstring ov_w = JoinWideRel(userdata_wprefix_, rel);
            if (QueryWin32Stat(ov_w, out)) return true;
        }
    } else if (overlay_apk_populated_.load(std::memory_order_relaxed)) {
        std::wstring ov_w = JoinWideRel(userdata_wprefix_, rel);
        if (QueryWin32Stat(ov_w, out)) return true;
    }

    // 2. Check immutable readonly_files_dir via lazy per-directory FindFirstFileExW index.
    if (readonly_wprefix_.empty()) return false;
    const size_t slash = rel_low.rfind('/');
    if (slash == std::string_view::npos) {
        std::wstring ro_w = JoinWideRel(readonly_wprefix_, rel);
        return QueryWin32Stat(ro_w, out);
    }

    const std::string dir_low(rel_low.substr(0, slash));
    {
        std::shared_lock<std::shared_mutex> lk(cache_mtx_);
        if (ro_indexed_dirs_.find(dir_low) != ro_indexed_dirs_.end()) {
            auto it = ro_entries_.find(key_str);
            if (it != ro_entries_.end()) {
                out = it->second;
                return true;
            }
            return false;
        }
    }

    // Enumerate the parent directory once outside the lock so all sibling hits and misses are cached in RAM.
    const std::string_view dir_rel = rel.substr(0, slash);
    std::wstring dir_w = JoinWideRel(readonly_wprefix_, dir_rel);
    if (!dir_w.empty() && dir_w.back() != L'\\' && dir_w.back() != L'/') {
        dir_w.push_back(L'\\');
    }
    std::wstring pat = dir_w;
    pat.push_back(L'*');

    std::vector<std::pair<std::string, VfsStatResult>> batch;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        batch.reserve(64);
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) {
                continue;
            }
            std::string entry_key = dir_low;
            entry_key.push_back('/');
            entry_key += WideNameToLowerUtf8(fd.cFileName);
            std::wstring full_w = dir_w + fd.cFileName;
            batch.emplace_back(std::move(entry_key), StatFromFindData(full_w, fd));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    std::unique_lock<std::shared_mutex> lk(cache_mtx_);
    if (ro_indexed_dirs_.insert(dir_low).second) {
        for (auto& kv : batch) {
            ro_entries_.emplace(std::move(kv.first), std::move(kv.second));
        }
    }
    auto it = ro_entries_.find(key_str);
    if (it != ro_entries_.end()) {
        out = it->second;
        return true;
    }
    return false;
}

bool LayeredVfs::StripToRelative(std::string_view android_path, std::string& out_rel) const {
    std::string p = NormalizeSlashes(android_path);
    // Check /storage/rr3_cache BEFORE /storage/rr3 so cache paths map to userdata/cache/!
    if (p == "/storage/rr3_cache" || p.rfind("/storage/rr3_cache/", 0) == 0) {
        out_rel = "cache/" + (p.size() > 19 ? p.substr(19) : "");
        return true;
    }
    static const char* kPrefixes[] = {
        "/storage/rr3",
        "/sdcard/Android/data/com.ea.games.r3_row/files",
        "/storage/emulated/0/Android/data/com.ea.games.r3_row/files",
        "/data/data/com.ea.games.r3_row/files",
        "/data/user/0/com.ea.games.r3_row/files",
    };
    auto strip_leading_rel = [](std::string& s) {
        while (!s.empty()) {
            if (s.front() == '/') s.erase(s.begin());
            else if (s.rfind("./", 0) == 0) s.erase(0, 2);
            else break;
        }
    };
    for (const char* pref : kPrefixes) {
        size_t len = std::strlen(pref);
        if (p.rfind(pref, 0) == 0) {
            if (p.size() > len && p[len] != '/') continue;
            out_rel = p.substr(len);
            strip_leading_rel(out_rel);
            return true;
        }
    }
    if (p.rfind("/data/data/com.ea.games.r3_row/", 0) == 0) {
        out_rel = p.substr(31);
        strip_leading_rel(out_rel);
        return true;
    }
    if (p.rfind("/data/user/0/com.ea.games.r3_row/", 0) == 0) {
        out_rel = p.substr(33);
        strip_leading_rel(out_rel);
        return true;
    }
    // Relative path (e.g. ".depot/..." or "doc/...")
    if (!p.empty() && p[0] != '/' && !(p.size() >= 2 && p[1] == ':')) {
        out_rel = p;
        strip_leading_rel(out_rel);
        return true;
    }
    return false;
}

bool LayeredVfs::IsVirtualPath(std::string_view android_path) const {
    std::string rel;
    return StripToRelative(android_path, rel);
}

VfsStatResult LayeredVfs::StatRead(std::string_view android_path) const {
    VfsStatResult res;
    std::string p = NormalizeSlashes(android_path);
    if (p == "/proc/cpuinfo") {
        auto hp = proc_dir_ / "cpuinfo";
        if (!QueryWin32Stat(hp.wstring(), res)) res.host_path = std::move(hp);
        return res;
    }
    if (p == "/proc/meminfo") {
        auto hp = proc_dir_ / "meminfo";
        if (!QueryWin32Stat(hp.wstring(), res)) res.host_path = std::move(hp);
        return res;
    }
    if (p == "/storage/rr3/base.apk") {
        if (!apk_path_.empty() && QueryWin32Stat(apk_path_.wstring(), res)) {
            return res;
        }
        if (!readonly_files_dir_.empty()) {
            std::filesystem::path apk = readonly_files_dir_.parent_path().parent_path() / "RR3 14.0.1.apk";
            if (QueryWin32Stat(apk.wstring(), res)) return res;
        }
    }

    std::string rel;
    if (StripToRelative(p, rel)) {
        ObserveTrackPath(rel);

        const bool cacheable = IsCacheableRel(rel);
        std::string cache_key;
        if (cacheable) {
            cache_key = ToLowerAscii(rel);
            std::shared_lock<std::shared_mutex> lk(cache_mtx_);
            auto it = read_cache_.find(cache_key);
            if (it != read_cache_.end()) {
                return it->second;
            }
        }

        bool found = false;
        if (cacheable) {
            found = LookupCacheablePath(rel, cache_key, res);
        } else {
            std::wstring ov_w = JoinWideRel(userdata_wprefix_, rel);
            found = QueryWin32Stat(ov_w, res);
            if (!found && !readonly_wprefix_.empty()) {
                std::wstring ro_w = JoinWideRel(readonly_wprefix_, rel);
                found = QueryWin32Stat(ro_w, res);
            }
        }

        // Cross-tier GUI asset fallback: if a user's .depot only ships one gui_assets/<W>x<H>/ pack
        // (e.g. Project Resurrection's 2048x1536 pack or a 960x640 backup), fall back to the
        // installed tier so missing textures never return NULL or stall AssetDownloadService.
        if (!found) {
            static constexpr const char* kGuiPrefixes[] = {
                ".depot/gui_assets/",
                "apk/res/gui_assets/",
            };
            for (const char* gpref : kGuiPrefixes) {
                const size_t glen = std::strlen(gpref);
                if (rel.rfind(gpref, 0) == 0 && rel.size() > glen) {
                    const size_t slash = rel.find('/', glen);
                    if (slash != std::string::npos && slash + 1 < rel.size()) {
                        const std::string req_tier = rel.substr(glen, slash - glen);
                        if (req_tier == "2048x1536" || req_tier == "960x640" || req_tier == "480x320") {
                            const std::string rest = rel.substr(slash + 1);
                            const size_t last_slash = rest.rfind('/');
                            const std::string dir_sub =
                                (last_slash != std::string::npos) ? rest.substr(0, last_slash + 1) : std::string();
                            const std::string base_name =
                                (last_slash != std::string::npos) ? rest.substr(last_slash + 1) : rest;
                            const bool is_atlas_file =
                                (base_name == "sprites.android.atlas" || base_name == "sprites.ios.atlas");
                            auto tier_owns_atlas = [&](const std::string& tier) -> bool {
                                VfsStatResult tmp;
                                const std::string a1 = std::string(gpref) + tier + "/" + dir_sub + "sprites.android.atlas";
                                if (LookupCacheablePath(a1, ToLowerAscii(a1), tmp)) return true;
                                const std::string a2 = std::string(gpref) + tier + "/" + dir_sub + "sprites.ios.atlas";
                                return LookupCacheablePath(a2, ToLowerAscii(a2), tmp);
                            };
                            // Never steal a sprite sheet from another resolution tier when the requested
                            // tier already owns this atlas (e.g. 960x640 has .rgb.pvr.z while 480x320 has
                            // .atc.dds.z at half dimensions — mixing them scrambles UVs / blanks cards).
                            if (is_atlas_file || !tier_owns_atlas(req_tier)) {
                                const char* candidates[] = {
                                    preferred_gui_tier_.empty() ? nullptr : preferred_gui_tier_.c_str(),
                                    "2048x1536",
                                    "960x640",
                                    "480x320",
                                };
                                for (const char* cand : candidates) {
                                    if (!cand || req_tier == cand) continue;
                                    std::string alt_rel = std::string(gpref) + cand + "/" + rest;
                                    if (LookupCacheablePath(alt_rel, ToLowerAscii(alt_rel), res)) {
                                        found = true;
                                        break;
                                    }
                                    // If this candidate tier owns the atlas, do not fall through to a
                                    // lower tier for a different texture format probe; let RR3 try the
                                    // next format extension in this owning tier instead.
                                    if (!is_atlas_file && tier_owns_atlas(cand)) {
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }

        if (!found) {
            res.exists = false;
            res.host_path = std::filesystem::path(JoinWideRel(userdata_wprefix_, rel));
        }

        if (cacheable) {
            std::unique_lock<std::shared_mutex> lk(cache_mtx_);
            read_cache_[std::move(cache_key)] = res;
        }
        return res;
    }

    std::filesystem::path direct = Utf8ViewToPath(android_path);
    if (!QueryWin32Stat(direct.wstring(), res)) {
        res.host_path = std::move(direct);
    }
    return res;
}

std::filesystem::path LayeredVfs::ResolveRead(std::string_view android_path) const {
    return StatRead(android_path).host_path;
}

std::vector<std::filesystem::path> LayeredVfs::ResolveReadDirs(std::string_view android_path) const {
    std::vector<std::filesystem::path> dirs;
    std::string p = NormalizeSlashes(android_path);
    std::string rel;
    if (StripToRelative(p, rel)) {
        ObserveTrackPath(rel);
        const auto rel_p = Utf8ViewToPath(rel);
        auto overlay = userdata_dir_ / rel_p;
        std::error_code ec;
        if (std::filesystem::is_directory(overlay, ec)) dirs.push_back(overlay);
        if (!readonly_files_dir_.empty()) {
            auto ro = readonly_files_dir_ / rel_p;
            ec.clear();
            if (std::filesystem::is_directory(ro, ec) && ro != overlay) dirs.push_back(ro);
        }
        return dirs;
    }
    std::filesystem::path direct = Utf8ViewToPath(android_path);
    std::error_code ec;
    if (std::filesystem::is_directory(direct, ec)) dirs.push_back(direct);
    return dirs;
}

std::filesystem::path LayeredVfs::ResolveWrite(std::string_view android_path) const {
    if (android_path.empty()) return {};
    auto is_within = [](const std::filesystem::path& child, const std::filesystem::path& parent) -> bool {
        std::error_code ec;
        auto c = std::filesystem::weakly_canonical(child, ec);
        if (ec) return false;
        auto p = std::filesystem::weakly_canonical(parent, ec);
        if (ec) return false;
        auto cs = c.wstring();
        auto ps = p.wstring();
        if (cs.size() < ps.size()) return false;
        if (_wcsnicmp(cs.c_str(), ps.c_str(), ps.size()) != 0) return false;
        return cs.size() == ps.size() || cs[ps.size()] == L'\\' || cs[ps.size()] == L'/';
    };

    std::string p = NormalizeSlashes(android_path);
    std::string rel;
    if (StripToRelative(p, rel)) {
        auto candidate = (userdata_dir_ / Utf8ViewToPath(rel)).lexically_normal();
        // Reject '..' traversal escaping userdata_dir_!
        if (!is_within(candidate, userdata_dir_)) {
            return {};
        }
        if (candidate.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(candidate.parent_path(), ec);
        }
        if (IsDepotRel(rel)) {
            InvalidateOverlay();
        } else if (StartsWithCi(rel, "apk/") || (rel.size() == 3 && StartsWithCi(rel, "apk"))) {
            overlay_apk_populated_.store(true, std::memory_order_relaxed);
            InvalidateOverlay();
        }
        return candidate;
    }
    // Non-virtual host path: redirect read-only inputs into userdata_dir_, block writes outside userdata_dir_!
    std::filesystem::path direct = Utf8ViewToPath(android_path);
    if (is_within(direct, userdata_dir_)) {
        if (direct.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(direct.parent_path(), ec);
        }
        overlay_apk_populated_.store(true, std::memory_order_relaxed);
        InvalidateOverlay();
        return direct;
    }
    if (!readonly_files_dir_.empty() && is_within(direct, readonly_files_dir_)) {
        std::error_code ec;
        auto rel_from_ro = std::filesystem::relative(std::filesystem::weakly_canonical(direct, ec),
                                                     readonly_files_dir_, ec);
        if (!ec && !rel_from_ro.empty()) {
            auto redirected = (userdata_dir_ / rel_from_ro).lexically_normal();
            if (is_within(redirected, userdata_dir_)) {
                if (redirected.has_parent_path()) {
                    std::filesystem::create_directories(redirected.parent_path(), ec);
                }
                overlay_apk_populated_.store(true, std::memory_order_relaxed);
                InvalidateOverlay();
                return redirected;
            }
        }
    }
    // Strictly refuse writes anywhere outside userdata_dir_ (protects com.ea.games.r3_row and RR3 14.0.1.apk).
    return {};
}

void LayeredVfs::ObserveTrackPath(std::string_view rel) const {
    auto match_prefix_ci = [&](std::string_view prefix) -> bool {
        if (rel.size() <= prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(rel[i])) !=
                static_cast<unsigned char>(prefix[i])) {
                return false;
            }
        }
        return true;
    };

    size_t start = 0;
    if (match_prefix_ci(".depot/tracks/")) {
        start = 14;
    } else if (match_prefix_ci("apk/res/tracks/")) {
        start = 15;
    } else {
        return;
    }

    const size_t slash = rel.find('/', start);
    const std::string slug = std::string(rel.substr(start, slash == std::string_view::npos ? rel.size() - start : slash - start));
    if (slug.empty()) return;

    std::string low = slug;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low == "common" || low == "data") return;

    std::lock_guard<std::mutex> lk(scene_mtx_);
    if (low == "menu") {
        last_track_scene_ = "menu";
    } else if (low == "garage_customization") {
        last_track_scene_ = "garage";
    } else {
        last_race_track_ = slug;
        last_track_scene_ = "race";
    }
}

std::string LayeredVfs::LastRaceTrackSlug() const {
    std::lock_guard<std::mutex> lk(scene_mtx_);
    return last_race_track_;
}

std::string LayeredVfs::LastTrackScene() const {
    std::lock_guard<std::mutex> lk(scene_mtx_);
    return last_track_scene_;
}
