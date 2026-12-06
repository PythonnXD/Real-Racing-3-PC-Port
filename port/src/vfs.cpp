#include "vfs.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace {
std::string NormalizeSlashes(std::string_view s) {
    std::string out(s);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.find("//") != std::string::npos) {
        out.replace(out.find("//"), 2, "/");
    }
    return out;
}

std::filesystem::path Utf8ViewToPath(std::string_view s) {
    std::u8string u8(reinterpret_cast<const char8_t*>(s.data()), s.size());
    return std::filesystem::path(u8);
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

std::filesystem::path LayeredVfs::ResolveRead(std::string_view android_path) const {
    std::string p = NormalizeSlashes(android_path);
    if (p == "/proc/cpuinfo") return proc_dir_ / "cpuinfo";
    if (p == "/proc/meminfo") return proc_dir_ / "meminfo";
    if (p == "/storage/rr3/base.apk") {
        std::error_code ec;
        if (!apk_path_.empty() && std::filesystem::exists(apk_path_, ec)) {
            return apk_path_;
        }
        if (!readonly_files_dir_.empty()) {
            std::filesystem::path apk = readonly_files_dir_.parent_path().parent_path() / "RR3 14.0.1.apk";
            if (std::filesystem::exists(apk, ec)) return apk;
        }
    }

    std::string rel;
    if (StripToRelative(p, rel)) {
        ObserveTrackPath(rel);
        std::error_code ec;
        const auto rel_p = Utf8ViewToPath(rel);
        auto overlay = userdata_dir_ / rel_p;
        if (std::filesystem::exists(overlay, ec)) {
            return overlay;
        }
        if (!readonly_files_dir_.empty()) {
            auto ro = readonly_files_dir_ / rel_p;
            if (std::filesystem::exists(ro, ec)) {
                return ro;
            }
        }
        // Cross-tier GUI asset fallback: if a user's .depot only ships one gui_assets/<W>x<H>/ pack
        // (e.g. Project Resurrection's 2048x1536 pack or a 960x640 backup), fall back to the
        // installed tier so missing textures never return NULL or stall AssetDownloadService.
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
                        const char* candidates[] = {
                            preferred_gui_tier_.empty() ? nullptr : preferred_gui_tier_.c_str(),
                            "2048x1536",
                            "960x640",
                            "480x320",
                        };
                        for (const char* cand : candidates) {
                            if (!cand || req_tier == cand) continue;
                            std::string alt_rel = std::string(gpref) + cand + "/" + rest;
                            const auto alt_p = Utf8ViewToPath(alt_rel);
                            auto alt_ov = userdata_dir_ / alt_p;
                            if (std::filesystem::exists(alt_ov, ec)) return alt_ov;
                            if (!readonly_files_dir_.empty()) {
                                auto alt_ro = readonly_files_dir_ / alt_p;
                                if (std::filesystem::exists(alt_ro, ec)) return alt_ro;
                            }
                        }
                    }
                }
                break;
            }
        }
        // Default to overlay path if neither exists yet
        return overlay;
    }
    return Utf8ViewToPath(android_path);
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
        return candidate;
    }
    // Non-virtual host path: redirect read-only inputs into userdata_dir_, block writes outside userdata_dir_!
    std::filesystem::path direct = Utf8ViewToPath(android_path);
    if (is_within(direct, userdata_dir_)) {
        if (direct.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(direct.parent_path(), ec);
        }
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
    if (low == "common") return;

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
