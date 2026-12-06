#include "dist_tools.h"

#include <windows.h>
#include <bcrypt.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>
#include <vector>

namespace {

uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string MakeTimestampSuffix() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
    localtime_s(&tm_val, &tt);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
    return buf;
}

bool InflateRaw(const uint8_t* comp, size_t comp_size, std::vector<uint8_t>& out, size_t expected_size) {
    out.assign(expected_size, 0);
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return false;
    }
    uint8_t dummy_in = 0;
    uint8_t dummy_out = 0;
    zs.next_in = comp_size ? const_cast<Bytef*>(reinterpret_cast<const Bytef*>(comp)) : &dummy_in;
    zs.avail_in = static_cast<uInt>(comp_size);
    zs.next_out = out.empty() ? &dummy_out : reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());

    int rc = inflate(&zs, Z_FINISH);
    size_t produced = zs.total_out;
    inflateEnd(&zs);

    if (rc != Z_STREAM_END) {
        return false;
    }
    out.resize(produced);
    return true;
}

bool CountFilesInDir(const std::filesystem::path& dir, size_t& out_count, uintmax_t& out_bytes) {
    out_count = 0;
    out_bytes = 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
            ++out_count;
            out_bytes += entry.file_size(ec);
        }
    }
    return true;
}

size_t CountRegularFilesCapped(const std::filesystem::path& dir, size_t cap) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return 0;
    size_t n = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) { ec.clear(); continue; }
        if (entry.is_regular_file(ec)) {
            ++n;
            if (n >= cap) break;
        }
    }
    return n;
}

bool EndsWithLower(const std::string& lower_s, const char* suffix) {
    size_t slen = std::strlen(suffix);
    return lower_s.size() >= slen && lower_s.compare(lower_s.size() - slen, slen, suffix) == 0;
}

bool FindZipEocd(const uint8_t* data, size_t len, int64_t& out_eocd) {
    out_eocd = -1;
    if (len < 22) return false;
    for (int64_t i = static_cast<int64_t>(len) - 22; i >= 0; --i) {
        if (ReadLe32(data + i) == 0x06054b50u) {
            uint16_t comment_len = ReadLe16(data + i + 20);
            if (i + 22 + comment_len == static_cast<int64_t>(len)) {
                out_eocd = i;
                return true;
            }
        }
    }
    return false;
}

bool ExtractZipBufferToDir(const uint8_t* zip_data,
                           size_t zip_size,
                           const std::filesystem::path& dest_root,
                           size_t& out_extracted,
                           std::string& out_err) {
    out_extracted = 0;
    const size_t tail_len = std::min<size_t>(zip_size, 65557);
    const size_t tail_off = zip_size - tail_len;
    int64_t rel_eocd = -1;
    if (!FindZipEocd(zip_data + tail_off, tail_len, rel_eocd)) {
        out_err = "Inner resource ZIP missing End of Central Directory.";
        return false;
    }
    const size_t eocd = tail_off + static_cast<size_t>(rel_eocd);
    const uint16_t total_entries = ReadLe16(zip_data + eocd + 10);
    const uint32_t cd_size = ReadLe32(zip_data + eocd + 12);
    const uint32_t cd_offset = ReadLe32(zip_data + eocd + 16);
    if (static_cast<uint64_t>(cd_offset) + cd_size > zip_size) {
        out_err = "Inner resource ZIP Central Directory out of bounds.";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(dest_root, ec);
    const auto canon_root = std::filesystem::weakly_canonical(dest_root, ec);
    const uint8_t* cd = zip_data + cd_offset;
    size_t pos = 0;

    for (uint16_t idx = 0; idx < total_entries && pos + 46 <= cd_size; ++idx) {
        if (ReadLe32(cd + pos) != 0x02014b50u) break;
        const uint16_t method = ReadLe16(cd + pos + 10);
        const uint32_t comp_sz = ReadLe32(cd + pos + 20);
        const uint32_t uncomp_sz = ReadLe32(cd + pos + 24);
        const uint16_t name_len = ReadLe16(cd + pos + 28);
        const uint16_t extra_len = ReadLe16(cd + pos + 30);
        const uint16_t comment_len = ReadLe16(cd + pos + 32);
        const uint32_t lfh_off = ReadLe32(cd + pos + 42);
        if (pos + 46 + name_len > cd_size) break;

        std::string name(reinterpret_cast<const char*>(cd + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (name.empty() || name.back() == '/') continue;
        while (!name.empty() && name.front() == '/') name.erase(name.begin());
        if (name.empty() || name.find("..") != std::string::npos || name.find(':') != std::string::npos) {
            continue;
        }
        if (name.rfind("res/", 0) != 0) {
            name = "res/" + name;
        }

        if (static_cast<uint64_t>(lfh_off) + 30 > zip_size) continue;
        const uint8_t* lfh = zip_data + lfh_off;
        if (ReadLe32(lfh) != 0x04034b50u) continue;
        const uint64_t data_off = static_cast<uint64_t>(lfh_off) + 30 + ReadLe16(lfh + 26) + ReadLe16(lfh + 28);
        if (data_off + comp_sz > zip_size) continue;

        const uint8_t* comp_ptr = zip_data + data_off;
        std::vector<uint8_t> decoded;
        const uint8_t* wptr = nullptr;
        size_t wlen = 0;
        if (method == 0) {
            wptr = comp_ptr;
            wlen = comp_sz;
        } else if (method == 8) {
            if (!InflateRaw(comp_ptr, comp_sz, decoded, uncomp_sz)) continue;
            wptr = decoded.data();
            wlen = decoded.size();
        } else {
            continue;
        }

        const auto dst = (dest_root / Utf8ToPath(name)).lexically_normal();
        const auto canon_dst = std::filesystem::weakly_canonical(dst, ec);
        const std::wstring root_w = canon_root.wstring();
        const std::wstring dst_w = canon_dst.wstring();
        if (root_w.empty() || dst_w.size() <= root_w.size() ||
            dst_w.rfind(root_w, 0) != 0 ||
            (root_w.back() != L'\\' && dst_w[root_w.size()] != L'\\')) {
            continue;
        }

        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) continue;
        out.write(reinterpret_cast<const char*>(wptr), static_cast<std::streamsize>(wlen));
        if (out.good()) ++out_extracted;
    }

    if (out_extracted == 0) {
        out_err = "Inner resource ZIP contained no extractable files.";
        return false;
    }
    return true;
}

} // namespace

const char* DepotGpuFormatToString(DepotGpuFormat fmt) {
    switch (fmt) {
        case DepotGpuFormat::Atc:   return "Adreno (ATC)";
        case DepotGpuFormat::Etc:   return "Mali (ETC1)";
        case DepotGpuFormat::Dxt:   return "Xclipse/Tegra (DXT)";
        case DepotGpuFormat::Pvrtc: return "PowerVR (PVRTC)";
    }
    return "Adreno (ATC)";
}

const char* DepotGpuDefaultRenderer(DepotGpuFormat fmt) {
    switch (fmt) {
        case DepotGpuFormat::Atc:   return "Adreno (TM) 740";
        case DepotGpuFormat::Etc:   return "Mali-G715";
        case DepotGpuFormat::Dxt:   return "Samsung Xclipse 940";
        case DepotGpuFormat::Pvrtc: return "PowerVR Rogue GE8320";
    }
    return "Adreno (TM) 740";
}

const char* DepotGuiTierToDirName(DepotGuiTier tier) {
    switch (tier) {
        case DepotGuiTier::Res480x320:   return "480x320";
        case DepotGuiTier::Res960x640:   return "960x640";
        case DepotGuiTier::Res2048x1536: return "2048x1536";
        case DepotGuiTier::Auto:         return "auto";
    }
    return "auto";
}

std::string ReadDepotCacheBuildId(const std::filesystem::path& root) {
    if (root.empty()) return {};
    std::error_code ec;
    const auto cache_file = root / ".depot" / "asset_list_base.txtCache.txt";
    if (!std::filesystem::is_regular_file(cache_file, ec)) return {};
    std::ifstream cf(cache_file, std::ios::binary);
    uint8_t hdr[64]{};
    cf.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    std::streamsize got = cf.gcount();
    if (got >= 10 && ReadLe32(hdr) == 0xa4f6f39du) {
        std::string bid;
        for (std::streamsize i = 8; i < got; ++i) {
            char ch = static_cast<char>(hdr[i]);
            if (ch == '\r' || ch == '\n') break;
            if (ch >= 32 && ch < 127) bid.push_back(ch);
        }
        return bid;
    }
    return {};
}

DepotProfile DetectDepotProfile(const std::filesystem::path& readonly_files_dir,
                                const std::filesystem::path& userdata_dir) {
    DepotProfile p;
    std::error_code ec;
    const auto ro_depot = readonly_files_dir.empty() ? std::filesystem::path() : (readonly_files_dir / ".depot");
    const auto ud_depot = userdata_dir.empty() ? std::filesystem::path() : (userdata_dir / ".depot");
    const bool has_ro_depot = !ro_depot.empty() && std::filesystem::is_directory(ro_depot, ec);
    const bool has_ud_depot = !ud_depot.empty() && std::filesystem::is_directory(ud_depot, ec);
    const auto depot = has_ro_depot ? ro_depot : ud_depot;

    p.has_apk_res =
        (!readonly_files_dir.empty() &&
         std::filesystem::is_regular_file(readonly_files_dir / "apk" / "res" / "asset_list_base.txt", ec)) ||
        (!userdata_dir.empty() &&
         std::filesystem::is_regular_file(userdata_dir / "apk" / "res" / "asset_list_base.txt", ec));

    // Read build number from asset_list_base.txtCache.txt (8-byte header 0xa4f6f39d + version, then ASCII build line)
    for (const auto& root : {userdata_dir, readonly_files_dir}) {
        std::string bid = ReadDepotCacheBuildId(root);
        if (!bid.empty()) {
            p.cache_build_id = std::move(bid);
            break;
        }
    }

    if (!has_ro_depot && !has_ud_depot) {
        return p;
    }

    // 1. Detect installed GUI resolution tier (gui_assets/<tier> on newer builds, assets_<tier> on older builds).
    auto add_tier_counts = [&](const std::filesystem::path& root_depot) {
        const auto gui_root = root_depot / "gui_assets";
        auto add_capped = [](size_t& dst, const std::filesystem::path& dir) {
            if (dst >= 500) return;
            dst = std::min<size_t>(500, dst + CountRegularFilesCapped(dir, 500 - dst));
        };
        add_capped(p.gui_2048_count, gui_root / "2048x1536");
        add_capped(p.gui_960_count,  gui_root / "960x640");
        add_capped(p.gui_480_count,  gui_root / "480x320");
        add_capped(p.gui_2048_count, root_depot / "assets_2048x1536");
        add_capped(p.gui_960_count,  root_depot / "assets_960x640");
        add_capped(p.gui_480_count,  root_depot / "assets_480x320");
    };
    if (has_ro_depot) add_tier_counts(ro_depot);
    if (has_ud_depot) add_tier_counts(ud_depot);

    size_t best_gui = std::max({p.gui_2048_count, p.gui_960_count, p.gui_480_count});
    if (best_gui > 0) {
        if (p.gui_2048_count >= p.gui_960_count && p.gui_2048_count >= p.gui_480_count) {
            p.gui_tier = DepotGuiTier::Res2048x1536;
        } else if (p.gui_960_count >= p.gui_480_count) {
            p.gui_tier = DepotGuiTier::Res960x640;
        } else {
            p.gui_tier = DepotGuiTier::Res480x320;
        }
    }

    // 2. Bounded scan for GPU-compressed texture extensions across high-signal folders
    size_t matched = 0;
    size_t visited = 0;
    auto scan_dir = [&](const std::filesystem::path& dir) {
        if (matched >= 300 || visited >= 4000) return;
        std::error_code lec;
        if (!std::filesystem::is_directory(dir, lec)) return;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, lec)) {
            if (lec) { lec.clear(); continue; }
            if (!entry.is_regular_file(lec)) continue;
            ++visited;
            std::string name = entry.path().filename().string();
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (EndsWithLower(name, ".atc.dds.z") || EndsWithLower(name, ".atc.dds")) {
                ++p.atc_count; ++matched;
            } else if (EndsWithLower(name, ".etc.dds.z") || EndsWithLower(name, ".etc.dds")) {
                ++p.etc_count; ++matched;
            } else if (EndsWithLower(name, ".dxt.dds.z") || EndsWithLower(name, ".dxt.dds")) {
                ++p.dxt_count; ++matched;
            } else if (EndsWithLower(name, ".ptc.pvr.z") || EndsWithLower(name, ".ptc.pvr")) {
                ++p.pvrtc_count; ++matched;
            }
            if (matched >= 300 || visited >= 4000) break;
        }
    };

    scan_dir(depot / "gui_assets");
    scan_dir(depot / "vehicles");
    scan_dir(depot / "Tracks");
    scan_dir(depot / "ui");
    if (matched == 0) {
        scan_dir(depot);
    }

    size_t best_gpu = std::max({p.atc_count, p.etc_count, p.dxt_count, p.pvrtc_count});
    if (best_gpu > 0) {
        if (p.atc_count == best_gpu)        p.gpu_format = DepotGpuFormat::Atc;
        else if (p.etc_count == best_gpu)   p.gpu_format = DepotGpuFormat::Etc;
        else if (p.dxt_count == best_gpu)   p.gpu_format = DepotGpuFormat::Dxt;
        else                                p.gpu_format = DepotGpuFormat::Pvrtc;
    }
    return p;
}

bool IsDepotGuiTierInstalled(const DepotProfile& profile, DepotGuiTier tier) {
    const size_t best = std::max({profile.gui_2048_count, profile.gui_960_count, profile.gui_480_count});
    if (best == 0) return false;
    size_t count = 0;
    switch (tier) {
        case DepotGuiTier::Res2048x1536: count = profile.gui_2048_count; break;
        case DepotGuiTier::Res960x640:   count = profile.gui_960_count;  break;
        case DepotGuiTier::Res480x320:   count = profile.gui_480_count;  break;
        case DepotGuiTier::Auto:         return false;
    }
    return count > 0 && count * 2 >= best;
}

bool ComputeBootGuiView(int render_w, int render_h, const DepotProfile& profile,
                        int& out_boot_w, int& out_boot_h) {
    out_boot_w = render_w;
    out_boot_h = render_h;
    if (profile.gui_tier == DepotGuiTier::Auto) return false;

    const DepotGuiTier natural_tier =
        (render_w >= 2048 || render_h >= 1536)
            ? DepotGuiTier::Res2048x1536
            : ((render_w >= 960 || render_h >= 640) ? DepotGuiTier::Res960x640
                                                    : DepotGuiTier::Res480x320);
    if (IsDepotGuiTierInstalled(profile, natural_tier)) {
        return false;
    }

    const double aspect = static_cast<double>(std::max(1, render_w)) / std::max(1, render_h);
    if (profile.gui_tier == DepotGuiTier::Res2048x1536) {
        if (out_boot_w < 2048 && out_boot_h < 1536) {
            out_boot_w = 2048;
            out_boot_h = std::max(360, static_cast<int>(std::lround(out_boot_w / aspect)) & ~1);
            if (out_boot_w <= out_boot_h) out_boot_w = out_boot_h + 16;
            return true;
        }
    } else if (profile.gui_tier == DepotGuiTier::Res480x320) {
        if (out_boot_w >= 960 || out_boot_h >= 640) {
            const double s = std::min(958.0 / out_boot_w, 638.0 / out_boot_h);
            out_boot_w = std::max(480, static_cast<int>(out_boot_w * s + 0.5) & ~1);
            out_boot_h = std::max(320, static_cast<int>(out_boot_h * s + 0.5) & ~1);
            if (out_boot_w <= out_boot_h) out_boot_w = out_boot_h + 16;
            return true;
        }
    } else {
        if (out_boot_w > 1920 || out_boot_h > 1080) {
            const double s = std::min(1920.0 / out_boot_w, 1080.0 / out_boot_h);
            out_boot_w = std::max(640, static_cast<int>(out_boot_w * s + 0.5) & ~1);
            out_boot_h = std::max(360, static_cast<int>(out_boot_h * s + 0.5) & ~1);
            if (out_boot_w <= out_boot_h) out_boot_w = out_boot_h + 16;
            return true;
        } else if (out_boot_w < 960 && out_boot_h < 640) {
            out_boot_w = 960;
            out_boot_h = std::max(360, static_cast<int>(std::lround(out_boot_w / aspect)) & ~1);
            if (out_boot_w <= out_boot_h) out_boot_w = out_boot_h + 16;
            return true;
        }
    }
    return false;
}

bool EnsureApkResExtracted(const std::filesystem::path& apk_path,
                           const std::filesystem::path& readonly_files_dir,
                           const std::filesystem::path& userdata_dir,
                           std::string& out_status) {
    std::error_code ec;
    const bool has_apk = !apk_path.empty() && std::filesystem::is_regular_file(apk_path, ec);
    const auto apk_out = userdata_dir / "apk";
    const auto stamp_path = apk_out / ".apk_source.txt";

    // Fingerprint the APK by filename, size, and mtime so switching builds
    // refreshes userdata/apk/res/ with the current APK's resources.
    std::string apk_sig;
    if (has_apk) {
        const auto sz = std::filesystem::file_size(apk_path, ec);
        const auto mt = std::filesystem::last_write_time(apk_path, ec).time_since_epoch().count();
        apk_sig = apk_path.filename().string() + "|" + std::to_string(sz) + "|" + std::to_string(mt);
    }

    const bool has_ro_res =
        !readonly_files_dir.empty() &&
        std::filesystem::is_regular_file(readonly_files_dir / "apk" / "res" / "asset_list_base.txt", ec);
    // If readonly_files_dir already contains apk/res/ AND matches the same RR3 generation (v14.0.1
    // stock or compatible modded build), prefer it so mixing a v14.0.1/PRR APK with stock EA data
    // stays consistent with .depot (no spurious 460 MB download prompts). For different RR3 versions
    // (e.g. v7.6.0) or data packs without files/apk/res/ (e.g. Project Resurrection zips), extract
    // the APK's own inner resource ZIP into userdata/apk/res/ and refresh whenever the APK changes.
    bool same_gen_as_ro = false;
    if (has_ro_res && has_apk) {
        const auto ro_cache = readonly_files_dir / ".depot" / "asset_list_base.txtCache.txt";
        if (std::filesystem::is_regular_file(ro_cache, ec)) {
            std::string fname = apk_path.filename().string();
            std::transform(fname.begin(), fname.end(), fname.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            // Detect whether APK ships an incompatible older/custom generation (e.g. 7.6.0 vs 14.0.1)
            // by checking whether work_bins or APK name is v14.0.1/PRR. Even more reliably: check if
            // the inner ZIP is v14.0.1-style (res/xR.zip) or if the APK's arm64 libRealRacing3.so
            // isn't needed to override matching files/apk/res/.
            same_gen_as_ro = (fname.find("14.0") != std::string::npos || fname.find("b62") != std::string::npos ||
                              fname.find("prr") != std::string::npos);
        }
    }
    if (has_ro_res && (!has_apk || same_gen_as_ro)) {
        // Clear any stale unpacked userdata/apk/res/ left over from another RR3 version (e.g. v7.6.0).
        if (!userdata_dir.empty() && std::filesystem::is_directory(apk_out / "res", ec)) {
            std::filesystem::remove_all(apk_out / "res", ec);
            std::filesystem::remove(stamp_path, ec);
        }
        out_status = "APK resources found in your data folder.";
        return true;
    }
    if (!userdata_dir.empty() &&
        std::filesystem::is_regular_file(apk_out / "res" / "asset_list_base.txt", ec)) {
        if (!has_apk) {
            out_status = "APK resources are already unpacked.";
            return true;
        }
        std::ifstream sf(stamp_path);
        std::string saved_sig;
        if (sf.is_open() && std::getline(sf, saved_sig) && saved_sig == apk_sig) {
            out_status = "APK resources are up to date.";
            return true;
        }
    }
    if (!has_apk) {
        out_status = "Missing files/apk/res/ and no APK found to unpack resources from.";
        return false;
    }
    if (userdata_dir.empty()) {
        if (std::filesystem::is_regular_file(readonly_files_dir / "apk" / "res" / "asset_list_base.txt", ec)) {
            out_status = "APK resources found in your data folder.";
            return true;
        }
        out_status = "No writable userdata folder available to unpack APK resources.";
        return false;
    }

    std::ifstream in(apk_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        out_status = "Could not open APK for res/ extraction.";
        return false;
    }
    const int64_t file_size = static_cast<int64_t>(in.tellg());
    if (file_size < 22) {
        out_status = "Invalid APK size.";
        return false;
    }

    const size_t search_len = static_cast<size_t>(std::min<int64_t>(file_size, 65557));
    std::vector<uint8_t> tail(search_len);
    in.seekg(file_size - static_cast<int64_t>(search_len), std::ios::beg);
    in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(search_len));

    int64_t eocd_pos = -1;
    if (!FindZipEocd(tail.data(), tail.size(), eocd_pos)) {
        out_status = "Invalid APK: ZIP EOCD not found.";
        return false;
    }

    const uint16_t total_entries = ReadLe16(tail.data() + eocd_pos + 10);
    const uint32_t cd_size = ReadLe32(tail.data() + eocd_pos + 12);
    const uint32_t cd_offset = ReadLe32(tail.data() + eocd_pos + 16);
    if (static_cast<int64_t>(cd_offset) + static_cast<int64_t>(cd_size) > file_size) {
        out_status = "Invalid APK: Central Directory out of bounds.";
        return false;
    }

    std::vector<uint8_t> cd(cd_size);
    in.seekg(cd_offset, std::ios::beg);
    in.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_size));
    if (!in.good()) {
        out_status = "Failed reading APK Central Directory.";
        return false;
    }

    // Locate embedded inner resource zip (res/xR.zip in RR3 v14.0.1, or fallback res/*.zip >= 1 MB)
    struct InnerZipHit {
        std::string name;
        uint16_t method = 0;
        uint32_t comp_sz = 0;
        uint32_t uncomp_sz = 0;
        uint32_t lfh_off = 0;
    };
    InnerZipHit hit;
    bool found_exact = false;
    size_t pos = 0;
    for (uint16_t idx = 0; idx < total_entries && pos + 46 <= cd.size(); ++idx) {
        if (ReadLe32(cd.data() + pos) != 0x02014b50u) break;
        const uint16_t method = ReadLe16(cd.data() + pos + 10);
        const uint32_t comp_sz = ReadLe32(cd.data() + pos + 20);
        const uint32_t uncomp_sz = ReadLe32(cd.data() + pos + 24);
        const uint16_t name_len = ReadLe16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadLe16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadLe16(cd.data() + pos + 32);
        const uint32_t lfh_off = ReadLe32(cd.data() + pos + 42);
        if (pos + 46 + name_len > cd.size()) break;

        std::string entry_name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;

        if (entry_name == "res/xR.zip" || entry_name == "res/raw/res.zip") {
            hit = {entry_name, method, comp_sz, uncomp_sz, lfh_off};
            found_exact = true;
            break;
        }
        if (!found_exact && entry_name.rfind("res/", 0) == 0 &&
            entry_name.size() > 8 && entry_name.compare(entry_name.size() - 4, 4, ".zip") == 0 &&
            uncomp_sz >= 1000000u && uncomp_sz > hit.uncomp_sz) {
            hit = {entry_name, method, comp_sz, uncomp_sz, lfh_off};
        }
    }

    if (hit.name.empty()) {
        out_status = "No embedded resource zip found in APK.";
        return false;
    }

    uint8_t lfh[30]{};
    in.seekg(hit.lfh_off, std::ios::beg);
    in.read(reinterpret_cast<char*>(lfh), sizeof(lfh));
    if (!in.good() || ReadLe32(lfh) != 0x04034b50u) {
        out_status = "Corrupt ZIP header for " + hit.name;
        return false;
    }
    const int64_t data_off = static_cast<int64_t>(hit.lfh_off) + 30 + ReadLe16(lfh + 26) + ReadLe16(lfh + 28);
    if (data_off + hit.comp_sz > file_size) {
        out_status = "Corrupt ZIP bounds for " + hit.name;
        return false;
    }

    std::vector<uint8_t> raw(hit.comp_sz);
    in.seekg(data_off, std::ios::beg);
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(hit.comp_sz));
    if (!in.good()) {
        out_status = "Failed reading " + hit.name + " from APK.";
        return false;
    }

    std::vector<uint8_t> inner_zip;
    const uint8_t* zip_ptr = nullptr;
    size_t zip_len = 0;
    if (hit.method == 0) {
        zip_ptr = raw.data();
        zip_len = raw.size();
    } else if (hit.method == 8) {
        if (!InflateRaw(raw.data(), raw.size(), inner_zip, hit.uncomp_sz)) {
            out_status = "Failed inflating " + hit.name;
            return false;
        }
        zip_ptr = inner_zip.data();
        zip_len = inner_zip.size();
    } else {
        out_status = "Unsupported ZIP compression method for " + hit.name;
        return false;
    }

    size_t extracted_count = 0;
    std::string err;
    // Clear old unpacked APK res/ before extracting a new build.
    if (std::filesystem::is_directory(apk_out / "res", ec)) {
        std::filesystem::remove_all(apk_out / "res", ec);
    }
    if (!ExtractZipBufferToDir(zip_ptr, zip_len, apk_out, extracted_count, err)) {
        out_status = err;
        return false;
    }
    {
        std::ofstream sf(stamp_path, std::ios::trunc);
        if (sf.is_open()) sf << apk_sig << "\n";
    }

    out_status = "Unpacked " + std::to_string(extracted_count) + " APK resource files from " +
                 hit.name + " into userdata/apk/res.";
    return true;
}

bool EnsureDepotOverlayConsistent(const std::filesystem::path& readonly_files_dir,
                                  const std::filesystem::path& userdata_dir,
                                  std::string& out_status) {
    out_status.clear();
    if (userdata_dir.empty()) return true;
    std::error_code ec;
    const auto ud_depot = userdata_dir / ".depot";
    const bool has_ro_depot =
        !readonly_files_dir.empty() && std::filesystem::is_directory(readonly_files_dir / ".depot", ec);
    if (!has_ro_depot) {
        // Online-only mode (e.g. Project Resurrection without a separate data folder): keep userdata/.depot intact.
        std::filesystem::create_directories(ud_depot, ec);
        out_status = "Using writable userdata/.depot for online asset downloads.";
        return true;
    }

    const auto stamp_path = ud_depot / ".depot_source.txt";
    const auto canon_ro = std::filesystem::weakly_canonical(readonly_files_dir, ec);
    const std::string ro_sig = (canon_ro.empty() ? readonly_files_dir : canon_ro).string();
    const std::string ro_build = ReadDepotCacheBuildId(readonly_files_dir);
    const std::string ud_build = ReadDepotCacheBuildId(userdata_dir);

    std::string saved_sig;
    if (std::filesystem::is_regular_file(stamp_path, ec)) {
        std::ifstream sf(stamp_path);
        std::getline(sf, saved_sig);
    }

    const bool build_mismatch = !ro_build.empty() && !ud_build.empty() && (ro_build != ud_build);
    const bool source_changed = !saved_sig.empty() && (_stricmp(saved_sig.c_str(), ro_sig.c_str()) != 0);
    const bool legacy_stale_cache =
        saved_sig.empty() && !ro_build.empty() &&
        std::filesystem::is_regular_file(ud_depot / "asset_list_base.txtCache.txt", ec) &&
        (ud_build != ro_build);

    if (build_mismatch || source_changed || legacy_stale_cache) {
        std::filesystem::remove_all(ud_depot, ec);
        std::filesystem::create_directories(ud_depot, ec);
        std::ofstream sf(stamp_path, std::ios::trunc);
        if (sf.is_open()) sf << ro_sig << "\n";
        out_status = "Cleared stale userdata/.depot cache from previous RR3 data/version (saves preserved).";
        return true;
    }

    std::filesystem::create_directories(ud_depot, ec);
    if (saved_sig.empty()) {
        std::ofstream sf(stamp_path, std::ios::trunc);
        if (sf.is_open()) sf << ro_sig << "\n";
    }
    return true;
}

bool ClearPortRuntimeFolders(const std::filesystem::path& userdata_dir,
                             const std::filesystem::path& work_bins_dir,
                             const std::filesystem::path& readonly_files_dir,
                             std::string& out_status) {
    std::error_code ec;
    const auto ro_canon = readonly_files_dir.empty()
                              ? std::filesystem::path()
                              : std::filesystem::weakly_canonical(readonly_files_dir, ec);

    auto is_safe_target = [&](const std::filesystem::path& p) -> bool {
        if (p.empty()) return false;
        std::error_code lec;
        auto c = std::filesystem::weakly_canonical(p, lec);
        if (c.empty()) c = p.lexically_normal();
        if (c == c.root_path() || c.filename().empty()) return false;
        if (!ro_canon.empty() && _wcsicmp(c.c_str(), ro_canon.c_str()) == 0) return false;
        return true;
    };

    int removed = 0;
    std::vector<std::string> errors;
    auto remove_dir = [&](const std::filesystem::path& p, const char* label) {
        if (p.empty()) return;
        std::error_code lec;
        if (!std::filesystem::exists(p, lec)) return;
        if (!is_safe_target(p)) {
            errors.push_back(std::string("Refused unsafe ") + label + " path: " + p.string());
            return;
        }
        std::filesystem::remove_all(p, lec);
        if (lec) {
            errors.push_back(std::string("Could not remove ") + label + ": " + lec.message());
        } else {
            ++removed;
        }
    };

    // If work_bins_dir points inside work_bins/lib/arm64-v8a, remove the top-level work_bins folder.
    std::filesystem::path wb_root = work_bins_dir;
    if (!wb_root.empty()) {
        std::filesystem::path cur = wb_root.lexically_normal();
        for (int i = 0; i < 3 && cur.has_parent_path(); ++i) {
            if (_wcsicmp(cur.filename().c_str(), L"work_bins") == 0) {
                wb_root = cur;
                break;
            }
            cur = cur.parent_path();
        }
    }

    remove_dir(userdata_dir, "userdata");
    remove_dir(wb_root, "work_bins");

    if (!errors.empty()) {
        std::ostringstream oss;
        for (size_t i = 0; i < errors.size(); ++i) {
            if (i > 0) oss << "\n";
            oss << errors[i];
        }
        out_status = oss.str();
        return false;
    }
    if (removed == 0) {
        out_status = "Nothing to delete (userdata and work_bins are already gone).";
        return true;
    }
    out_status = "Deleted userdata and work_bins.";
    return true;
}

std::string ComputeFileSha256Hex(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        return {};
    }
    DWORD obj_len = 0, cb = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return {};
    }
    std::vector<uint8_t> hash_obj(obj_len);
    if (BCryptCreateHash(alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return {};
    }

    std::vector<char> buf(256 * 1024);
    while (in.good()) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize got = in.gcount();
        if (got > 0) {
            if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(got), 0) != 0) {
                BCryptDestroyHash(hash);
                BCryptCloseAlgorithmProvider(alg, 0);
                return {};
            }
        }
    }

    std::array<uint8_t, 32> digest{};
    bool ok = (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return {};

    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

bool IsCompatibleRr3_14_0_1So(const std::filesystem::path& so_path) {
    std::ifstream in(so_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const int64_t fsz = static_cast<int64_t>(in.tellg());
    if (fsz < 0x1300000) return false;

    uint8_t ehdr[64]{};
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(ehdr), sizeof(ehdr));
    if (!in.good() || ehdr[0] != 0x7F || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' || ehdr[4] != 2) {
        return false;
    }
    uint64_t e_phoff = 0;
    std::memcpy(&e_phoff, ehdr + 32, 8);
    const uint16_t e_phentsize = ReadLe16(ehdr + 54);
    const uint16_t e_phnum = ReadLe16(ehdr + 56);
    if (e_phentsize < 56 || e_phnum == 0 || e_phnum > 64) return false;

    struct LoadSeg { uint64_t vstart, vend, foff; };
    std::vector<LoadSeg> segs;
    for (uint16_t i = 0; i < e_phnum; ++i) {
        uint8_t ph[56]{};
        in.seekg(static_cast<std::streamoff>(e_phoff + static_cast<uint64_t>(i) * e_phentsize), std::ios::beg);
        in.read(reinterpret_cast<char*>(ph), sizeof(ph));
        if (!in.good()) return false;
        if (ReadLe32(ph) == 1u) { // PT_LOAD
            uint64_t p_off = 0, p_va = 0, p_fsz = 0;
            std::memcpy(&p_off, ph + 8, 8);
            std::memcpy(&p_va, ph + 16, 8);
            std::memcpy(&p_fsz, ph + 32, 8);
            segs.push_back({p_va, p_va + p_fsz, p_off});
        }
    }

    auto read_va_u32 = [&](uint64_t va, uint32_t& out) -> bool {
        for (const auto& s : segs) {
            if (va >= s.vstart && va + 4 <= s.vend) {
                uint64_t fo = s.foff + (va - s.vstart);
                if (static_cast<int64_t>(fo + 4) > fsz) return false;
                uint8_t buf[4]{};
                in.seekg(static_cast<std::streamoff>(fo), std::ios::beg);
                in.read(reinterpret_cast<char*>(buf), 4);
                if (!in.good()) return false;
                out = ReadLe32(buf);
                return true;
            }
        }
        return false;
    };

    static constexpr std::pair<uint64_t, uint32_t> kExpectedInsns[] = {
        {0x0df981cULL, 0x7100041fu}, // cmp w0, #1 (gamepad cursor)
        {0x12ae40cULL, 0xb50017a8u}, // cbnz x8, ... (live resize)
        {0x12ad664ULL, 0x2a0003e1u}, // mov w1, w0 (quality tier caller 1)
        {0x12adbd4ULL, 0x2a0003e1u}, // mov w1, w0 (quality tier caller 2)
        {0x12af0d0ULL, 0x52800a49u}, // menu usleep anchor
    };
    for (const auto& [va, expect] : kExpectedInsns) {
        uint32_t got = 0;
        if (!read_va_u32(va, got) || got != expect) return false;
    }
    return true;
}

bool IsProjectResurrectionSo(const std::filesystem::path& so_path) {
    std::ifstream in(so_path, std::ios::binary);
    if (!in.is_open()) return false;

    static constexpr const char* kMarkers[] = {
        "project resurrection",
        "project-resurrection",
        "prr website",
        "prr|offline",
        "prr|log",
    };
    constexpr size_t kChunk = 1024 * 1024;
    constexpr size_t kOverlap = 64;
    std::string buf(kOverlap + kChunk, '\0');
    size_t carry = 0;

    while (in.good()) {
        in.read(buf.data() + carry, static_cast<std::streamsize>(kChunk));
        const size_t got = static_cast<size_t>(in.gcount());
        if (got == 0) break;
        const size_t total = carry + got;
        for (size_t i = carry; i < total; ++i) {
            unsigned char c = static_cast<unsigned char>(buf[i]);
            if (c >= 'A' && c <= 'Z') buf[i] = static_cast<char>(c + ('a' - 'A'));
        }
        std::string_view view(buf.data(), total);
        for (const char* marker : kMarkers) {
            if (view.find(marker) != std::string_view::npos) {
                return true;
            }
        }
        carry = std::min(kOverlap, total);
        std::memmove(buf.data(), buf.data() + total - carry, carry);
    }
    return false;
}

namespace {

bool IsArm32ElfFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    uint8_t ehdr[20]{};
    in.read(reinterpret_cast<char*>(ehdr), sizeof(ehdr));
    if (in.gcount() < 20) return false;
    if (ehdr[0] != 0x7F || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F') return false;
    const uint16_t e_machine = ReadLe16(ehdr + 18);
    return ehdr[4] == 1 && e_machine == 40u; // ELFCLASS32 + EM_ARM
}

std::filesystem::path ResolveProfileWorkBinsDir(const std::filesystem::path& profile_root) {
    std::error_code ec;
    const auto p64 = (profile_root / "work_bins" / "lib" / "arm64-v8a").lexically_normal();
    const auto p32 = (profile_root / "work_bins" / "lib" / "armeabi-v7a").lexically_normal();
    if (std::filesystem::is_regular_file(p64 / "libRealRacing3.so", ec)) return p64;
    if (std::filesystem::is_regular_file(p32 / "libRealRacing3.so", ec)) return p32;
    return p64;
}

} // namespace

GameDataStatus CheckGameDataStatus(const PcConfig& cfg) {
    GameDataStatus st;
    std::error_code ec;

    const std::filesystem::path bins = Utf8ToPath(cfg.work_bins_dir);
    const auto p_rr3 = bins / "libRealRacing3.so";
    const auto p_cpp = bins / "libc++_shared.so";
    const auto p_fmod = bins / "libfmodex.so";
    const bool has_rr3 = std::filesystem::is_regular_file(p_rr3, ec);
    st.is_arm32 = has_rr3 && IsArm32ElfFile(p_rr3);
    if (st.is_arm32) {
        st.has_libs = has_rr3 && std::filesystem::is_regular_file(p_fmod, ec);
    } else {
        st.has_libs = has_rr3 &&
                      std::filesystem::is_regular_file(p_cpp, ec) &&
                      std::filesystem::is_regular_file(p_fmod, ec);
    }
    if (st.has_libs) {
        st.rr3_sha256 = ComputeFileSha256Hex(p_rr3);
        st.hash_matches = !st.is_arm32 && (st.rr3_sha256 == kExpectedRr3SoSha256);
        st.is_patched_14_0_1 = !st.is_arm32 && !st.hash_matches && IsCompatibleRr3_14_0_1So(p_rr3);
        st.is_project_resurrection = !st.hash_matches && IsProjectResurrectionSo(p_rr3);
    }

    const std::filesystem::path ro = Utf8ToPath(cfg.readonly_files_dir);
    const std::filesystem::path ud = Utf8ToPath(cfg.userdata_dir);
    const bool has_ro_depot = !cfg.readonly_files_dir.empty() && std::filesystem::is_directory(ro / ".depot", ec);
    const bool has_ud_depot_dir = !cfg.userdata_dir.empty() && std::filesystem::is_directory(ud / ".depot", ec);
    if (has_ro_depot || has_ud_depot_dir || st.is_project_resurrection) {
        st.depot_profile = DetectDepotProfile(ro, ud);
    }
    const bool has_ud_depot_assets =
        has_ud_depot_dir &&
        (st.depot_profile.gui_tier != DepotGuiTier::Auto ||
         st.depot_profile.atc_count > 0 || st.depot_profile.etc_count > 0 ||
         st.depot_profile.dxt_count > 0 || st.depot_profile.pvrtc_count > 0);
    st.has_depot = has_ro_depot || has_ud_depot_assets;

    const std::filesystem::path doc = std::filesystem::path(cfg.userdata_dir) / "doc";
    uintmax_t bytes = 0;
    CountFilesInDir(doc, st.save_file_count, bytes);
    st.has_save_data = (st.save_file_count > 0);

    std::ostringstream oss;
    if (st.has_libs && st.is_project_resurrection && !st.has_depot) {
        oss << "Ready to play (Project Resurrection · online assets)";
    } else if (st.has_libs && st.has_depot) {
        std::string build_tag;
        if (st.is_project_resurrection) {
            build_tag = "Project Resurrection";
        } else if (st.hash_matches) {
            build_tag = "RR3 v14.0.1";
        } else if (st.is_patched_14_0_1) {
            build_tag = "RR3 v14.0.1 modded";
        } else {
            const std::string ver = DetectInstalledGameVersion(cfg);
            build_tag = ver.empty() ? "RR3 custom" : ("RR3 v" + ver);
        }
        if (st.is_arm32) {
            build_tag += " · 32-bit";
        }
        oss << "Ready to play (" << build_tag
            << " · " << DepotGpuFormatToString(st.depot_profile.gpu_format)
            << " · UI " << DepotGuiTierToDirName(st.depot_profile.gui_tier) << ")";
    } else if (!st.has_libs && !st.has_depot) {
        oss << "Pick an RR3 APK and click Extract. Also set com.ea.games.r3_row (not needed for Project Resurrection).";
    } else if (!st.has_libs) {
        oss << "Missing game binaries. Pick an RR3 APK and click Extract.";
    } else {
        oss << "Binaries are ready, but no .depot folder was found in the data path.";
    }
    st.summary = oss.str();
    return st;
}

bool ExtractArm64LibsFromApk(const std::filesystem::path& apk_path,
                             const std::filesystem::path& out_arm64_dir,
                             std::string& out_status) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(apk_path, ec)) {
        out_status = "Couldn't find APK: " + apk_path.string();
        return false;
    }

    std::ifstream in(apk_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        out_status = "Couldn't open the APK file.";
        return false;
    }
    const int64_t file_size = static_cast<int64_t>(in.tellg());
    if (file_size < 22) {
        out_status = "This file isn't a valid APK.";
        return false;
    }

    // Locate ZIP End of Central Directory record (0x06054b50) within last 66KB
    const size_t search_len = static_cast<size_t>(std::min<int64_t>(file_size, 65557));
    std::vector<uint8_t> tail(search_len);
    in.seekg(file_size - static_cast<int64_t>(search_len), std::ios::beg);
    in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(search_len));

    int64_t eocd_pos = -1;
    for (int64_t i = static_cast<int64_t>(search_len) - 22; i >= 0; --i) {
        if (ReadLe32(tail.data() + i) == 0x06054b50u) {
            uint16_t comment_len = ReadLe16(tail.data() + i + 20);
            if (i + 22 + comment_len == static_cast<int64_t>(search_len)) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) {
        out_status = "This file doesn't look like a valid APK.";
        return false;
    }

    const uint16_t total_entries = ReadLe16(tail.data() + eocd_pos + 10);
    const uint32_t cd_size = ReadLe32(tail.data() + eocd_pos + 12);
    const uint32_t cd_offset = ReadLe32(tail.data() + eocd_pos + 16);
    if (static_cast<int64_t>(cd_offset) + static_cast<int64_t>(cd_size) > file_size) {
        out_status = "This APK looks corrupted.";
        return false;
    }

    std::vector<uint8_t> cd(cd_size);
    in.seekg(cd_offset, std::ios::beg);
    in.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_size));
    if (!in.good()) {
        out_status = "Couldn't read the APK contents.";
        return false;
    }

    struct ZipEntryRec {
        std::string name;
        uint16_t method = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_offset = 0;
    };
    std::vector<ZipEntryRec> all_entries;
    bool has_arm64_rr3 = false;
    bool has_arm32_rr3 = false;
    size_t pos = 0;
    for (uint16_t idx = 0; idx < total_entries && pos + 46 <= cd.size(); ++idx) {
        if (ReadLe32(cd.data() + pos) != 0x02014b50u) break;
        const uint16_t method = ReadLe16(cd.data() + pos + 10);
        const uint32_t comp_size = ReadLe32(cd.data() + pos + 20);
        const uint32_t uncomp_size = ReadLe32(cd.data() + pos + 24);
        const uint16_t name_len = ReadLe16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadLe16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadLe16(cd.data() + pos + 32);
        const uint32_t local_offset = ReadLe32(cd.data() + pos + 42);
        if (pos + 46 + name_len > cd.size()) break;
        std::string entry_name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;

        if (entry_name == "lib/arm64-v8a/libRealRacing3.so") has_arm64_rr3 = true;
        if (entry_name == "lib/armeabi-v7a/libRealRacing3.so") has_arm32_rr3 = true;
        if (entry_name.rfind("lib/arm64-v8a/", 0) == 0 || entry_name.rfind("lib/armeabi-v7a/", 0) == 0) {
            all_entries.push_back({std::move(entry_name), method, comp_size, uncomp_size, local_offset});
        }
    }

    if (!has_arm64_rr3 && !has_arm32_rr3) {
        out_status = "This APK doesn't include ARM libraries (arm64-v8a or armeabi-v7a).";
        return false;
    }

    const bool use_arm32 = !has_arm64_rr3;
    const std::string abi_prefix = use_arm32 ? "lib/armeabi-v7a/" : "lib/arm64-v8a/";
    const std::set<std::string> wanted = {
        abi_prefix + "libRealRacing3.so",
        abi_prefix + "libc++_shared.so",
        abi_prefix + "libfmodex.so",
        abi_prefix + "libNimble.so",
    };

    std::filesystem::create_directories(out_arm64_dir, ec);
    if (ec) {
        out_status = "Failed creating output directory: " + out_arm64_dir.string();
        return false;
    }
    // Remove stale .so files from a previous extraction into this folder.
    for (const char* leaf : {"libRealRacing3.so", "libc++_shared.so", "libfmodex.so", "libNimble.so"}) {
        std::filesystem::remove(out_arm64_dir / leaf, ec);
    }

    std::set<std::string> extracted;
    for (const auto& rec : all_entries) {
        if (!wanted.count(rec.name)) continue;

        uint8_t lfh[30]{};
        in.seekg(rec.local_offset, std::ios::beg);
        in.read(reinterpret_cast<char*>(lfh), sizeof(lfh));
        if (!in.good() || ReadLe32(lfh) != 0x04034b50u) {
            out_status = "Corrupt ZIP local file header for " + rec.name;
            return false;
        }
        const uint16_t lfh_name_len = ReadLe16(lfh + 26);
        const uint16_t lfh_extra_len = ReadLe16(lfh + 28);
        const int64_t data_offset = static_cast<int64_t>(rec.local_offset) + 30 + lfh_name_len + lfh_extra_len;
        if (data_offset + rec.comp_size > file_size) {
            out_status = "Corrupt ZIP payload bounds for " + rec.name;
            return false;
        }

        std::vector<uint8_t> raw(rec.comp_size);
        in.seekg(data_offset, std::ios::beg);
        in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(rec.comp_size));
        if (!in.good()) {
            out_status = "Failed reading compressed bytes for " + rec.name;
            return false;
        }

        std::vector<uint8_t> decoded;
        const uint8_t* write_ptr = nullptr;
        size_t write_len = 0;
        if (rec.method == 0) {
            write_ptr = raw.data();
            write_len = raw.size();
        } else if (rec.method == 8) {
            if (!InflateRaw(raw.data(), raw.size(), decoded, rec.uncomp_size)) {
                out_status = "zlib inflate failed for " + rec.name;
                return false;
            }
            write_ptr = decoded.data();
            write_len = decoded.size();
        } else {
            out_status = "Unsupported ZIP compression method (" + std::to_string(rec.method) + ") for " + rec.name;
            return false;
        }

        const auto leaf = std::filesystem::path(rec.name).filename();
        const auto dst = out_arm64_dir / leaf;
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            out_status = "Could not write " + dst.string();
            return false;
        }
        out.write(reinterpret_cast<const char*>(write_ptr), static_cast<std::streamsize>(write_len));
        if (!out.good()) {
            out_status = "Disk write error while extracting " + leaf.string();
            return false;
        }
        extracted.insert(leaf.string());
    }

    const bool required_ok = use_arm32
        ? (extracted.count("libRealRacing3.so") && extracted.count("libfmodex.so"))
        : (extracted.count("libRealRacing3.so") && extracted.count("libc++_shared.so") && extracted.count("libfmodex.so"));
    if (!required_ok) {
        out_status = use_arm32
            ? "Missing required 32-bit ARM libraries (libRealRacing3.so, libfmodex.so) in APK."
            : "Missing required 64-bit ARM libraries (libRealRacing3.so, libc++_shared.so, libfmodex.so) in APK.";
        return false;
    }

    const auto p_rr3 = out_arm64_dir / "libRealRacing3.so";
    const std::string sha = ComputeFileSha256Hex(p_rr3);
    const bool is_prr = (sha != kExpectedRr3SoSha256) && IsProjectResurrectionSo(p_rr3);
    if (use_arm32) {
        const ApkManifestInfo mi = DetectApkManifestInfo(apk_path);
        const std::string ver_lbl = mi.version_name.empty() ? "RR3 32-bit ARMv7" : ("RR3 v" + mi.version_name + ", 32-bit ARMv7");
        out_status = "Unpacked " + std::to_string(extracted.size()) + " files (" + ver_lbl + ").";
    } else if (sha == kExpectedRr3SoSha256) {
        out_status = "Unpacked " + std::to_string(extracted.size()) +
                     " files (RR3 v14.0.1).";
    } else if (is_prr) {
        out_status = "Unpacked " + std::to_string(extracted.size()) +
                     " files (Project Resurrection).\n"
                     "You don't need a separate data folder. It will download assets automatically in Online mode.";
    } else if (IsCompatibleRr3_14_0_1So(p_rr3)) {
        out_status = "Unpacked " + std::to_string(extracted.size()) +
                     " files (modded RR3 v14.0.1).";
    } else {
        out_status = "Unpacked " + std::to_string(extracted.size()) +
                     " files (other RR3 build).";
    }
    return true;
}

bool NormalizeGameDataDir(const std::filesystem::path& chosen_dir,
                          std::filesystem::path& out_files_dir,
                          std::string& out_status) {
    std::error_code ec;
    if (!std::filesystem::is_directory(chosen_dir, ec)) {
        out_status = "That folder doesn't exist.";
        return false;
    }
    if (std::filesystem::is_directory(chosen_dir / ".depot", ec)) {
        out_files_dir = chosen_dir.lexically_normal();
        out_status = "Found .depot folder.";
        return true;
    }
    if (std::filesystem::is_directory(chosen_dir / "files" / ".depot", ec)) {
        out_files_dir = (chosen_dir / "files").lexically_normal();
        out_status = "Found files/.depot folder.";
        return true;
    }
    if (chosen_dir.filename() == ".depot" && chosen_dir.has_parent_path()) {
        out_files_dir = chosen_dir.parent_path().lexically_normal();
        out_status = "Found .depot folder.";
        return true;
    }
    out_status = "Couldn't find a .depot folder in there. Pick com.ea.games.r3_row or its files folder.";
    return false;
}

bool ExportUserData(const std::filesystem::path& userdata_dir,
                    const std::filesystem::path& dest_dir,
                    std::string& out_status) {
    std::error_code ec;
    const auto src_doc = userdata_dir / "doc";
    if (!std::filesystem::is_directory(src_doc, ec)) {
        out_status = "No user save data folder found at " + src_doc.string();
        return false;
    }
    size_t count = 0;
    uintmax_t bytes = 0;
    CountFilesInDir(src_doc, count, bytes);
    if (count == 0) {
        out_status = "User save data folder is empty (nothing to export yet).";
        return false;
    }

    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        out_status = "Could not create export destination: " + dest_dir.string();
        return false;
    }

    std::filesystem::copy(src_doc, dest_dir,
                          std::filesystem::copy_options::recursive |
                          std::filesystem::copy_options::overwrite_existing,
                          ec);
    if (ec) {
        out_status = "Export failed: " + ec.message();
        return false;
    }

    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "Exported %zu save %s (%.1f KB) to %s",
                  count, count == 1 ? "file" : "files",
                  static_cast<double>(bytes) / 1024.0, dest_dir.string().c_str());
    out_status = buf;
    return true;
}

bool ImportUserData(const std::filesystem::path& src_path,
                    const std::filesystem::path& userdata_dir,
                    std::string& out_status) {
    std::error_code ec;
    if (!std::filesystem::exists(src_path, ec)) {
        out_status = "Import source not found: " + src_path.string();
        return false;
    }

    const auto dst_doc = userdata_dir / "doc";
    std::filesystem::path resolved_src = src_path;
    bool single_file = std::filesystem::is_regular_file(src_path, ec);

    if (!single_file) {
        if (std::filesystem::is_directory(src_path / "files" / "doc", ec)) {
            resolved_src = src_path / "files" / "doc";
        } else if (std::filesystem::is_directory(src_path / "doc", ec)) {
            resolved_src = src_path / "doc";
        }
        size_t src_count = 0;
        uintmax_t src_bytes = 0;
        CountFilesInDir(resolved_src, src_count, src_bytes);
        if (src_count == 0) {
            out_status = "Selected folder contains no save files to import.";
            return false;
        }
        // Prevent self-copy corruption
        auto canon_src = std::filesystem::weakly_canonical(resolved_src, ec);
        auto canon_dst = std::filesystem::weakly_canonical(dst_doc, ec);
        if (canon_src == canon_dst) {
            out_status = "Source folder is already the active userdata/doc folder.";
            return false;
        }
    }

    // Auto-backup existing save data before overwriting
    std::string backup_note;
    size_t existing_count = 0;
    uintmax_t existing_bytes = 0;
    if (CountFilesInDir(dst_doc, existing_count, existing_bytes) && existing_count > 0) {
        auto backup_dir = userdata_dir / ("doc_backup_" + MakeTimestampSuffix());
        std::filesystem::create_directories(backup_dir, ec);
        std::filesystem::copy(dst_doc, backup_dir,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              ec);
        if (ec) {
            out_status = "Aborted import: failed to create safety backup (" + ec.message() + ").";
            return false;
        }
        backup_note = " Auto-backup saved to " + backup_dir.filename().string() + ".";
    }

    std::filesystem::create_directories(dst_doc, ec);
    if (ec) {
        out_status = "Failed creating userdata/doc directory: " + ec.message();
        return false;
    }

    size_t imported_files = 0;
    if (single_file) {
        const auto dst_file = dst_doc / resolved_src.filename();
        std::error_code eq_ec;
        const auto c_src = std::filesystem::weakly_canonical(resolved_src, eq_ec);
        const auto c_dst = std::filesystem::weakly_canonical(dst_file, eq_ec);
        if (c_src.empty() || c_dst.empty() || _wcsicmp(c_src.c_str(), c_dst.c_str()) != 0) {
            std::filesystem::copy_file(resolved_src, dst_file,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                out_status = "Failed importing file: " + ec.message();
                return false;
            }
        }
        imported_files = 1;
    } else {
        uintmax_t imported_bytes = 0;
        CountFilesInDir(resolved_src, imported_files, imported_bytes);
        std::filesystem::copy(resolved_src, dst_doc,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              ec);
        if (ec) {
            out_status = "Import failed: " + ec.message();
            return false;
        }
    }

    out_status = "Imported " + std::to_string(imported_files) +
                 (imported_files == 1 ? " save file into userdata/doc." : " save files into userdata/doc.") +
                 backup_note;
    return true;
}

namespace {

void WriteLe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void WriteLe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

bool DeflateRaw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    out.resize(deflateBound(&zs, static_cast<uLong>(in.size())) + 16);
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = deflate(&zs, Z_FINISH);
    size_t produced = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) return false;
    out.resize(produced);
    return true;
}

bool HasLowerExt(const std::filesystem::path& p, const char* ext) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e == ext;
}

bool ExtractSaveZipToDoc(const std::filesystem::path& zip_path,
                         const std::filesystem::path& dst_doc,
                         size_t& out_extracted,
                         std::string& out_err) {
    std::ifstream in(zip_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) { out_err = "Could not open backup zip."; return false; }
    const int64_t fsz = static_cast<int64_t>(in.tellg());
    if (fsz < 22) { out_err = "Invalid zip file."; return false; }

    const size_t search_len = static_cast<size_t>(std::min<int64_t>(fsz, 65557));
    std::vector<uint8_t> tail(search_len);
    in.seekg(fsz - static_cast<int64_t>(search_len), std::ios::beg);
    in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(search_len));

    int64_t eocd = -1;
    for (int64_t i = static_cast<int64_t>(search_len) - 22; i >= 0; --i) {
        if (ReadLe32(tail.data() + i) == 0x06054b50u &&
            i + 22 + ReadLe16(tail.data() + i + 20) == static_cast<int64_t>(search_len)) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) { out_err = "Invalid zip archive (missing EOCD)."; return false; }

    const uint16_t count = ReadLe16(tail.data() + eocd + 10);
    const uint32_t cd_sz = ReadLe32(tail.data() + eocd + 12);
    const uint32_t cd_off = ReadLe32(tail.data() + eocd + 16);
    if (static_cast<int64_t>(cd_off) + cd_sz > fsz) { out_err = "Corrupt zip directory."; return false; }

    std::vector<uint8_t> cd(cd_sz);
    in.seekg(cd_off, std::ios::beg);
    in.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_sz));

    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(dst_doc, ec);
    size_t pos = 0;
    for (uint16_t idx = 0; idx < count && pos + 46 <= cd.size(); ++idx) {
        if (ReadLe32(cd.data() + pos) != 0x02014b50u) break;
        const uint16_t method = ReadLe16(cd.data() + pos + 10);
        const uint32_t comp_sz = ReadLe32(cd.data() + pos + 20);
        const uint32_t uncomp_sz = ReadLe32(cd.data() + pos + 24);
        const uint16_t name_len = ReadLe16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadLe16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadLe16(cd.data() + pos + 32);
        const uint32_t lfh_off = ReadLe32(cd.data() + pos + 42);
        if (pos + 46 + name_len > cd.size()) break;

        std::string name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (name.empty() || name.back() == '/') continue;

        // Strip common archive prefixes like files/doc/ or doc/
        if (name.rfind("files/doc/", 0) == 0) name = name.substr(10);
        else if (name.rfind("doc/", 0) == 0) name = name.substr(4);
        while (!name.empty() && name.front() == '/') name.erase(name.begin());
        if (name.empty() || name.find("..") != std::string::npos || name.find(':') != std::string::npos) {
            continue; // Reject unsafe traversal paths
        }

        uint8_t lfh[30]{};
        in.seekg(lfh_off, std::ios::beg);
        in.read(reinterpret_cast<char*>(lfh), sizeof(lfh));
        if (!in.good() || ReadLe32(lfh) != 0x04034b50u) {
            in.clear();
            continue;
        }
        const int64_t data_off = static_cast<int64_t>(lfh_off) + 30 + ReadLe16(lfh + 26) + ReadLe16(lfh + 28);
        if (data_off + comp_sz > fsz) continue;

        std::vector<uint8_t> raw(comp_sz);
        in.seekg(data_off, std::ios::beg);
        in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(comp_sz));
        if (!in.good()) {
            in.clear();
            continue;
        }

        std::vector<uint8_t> decoded;
        const uint8_t* wptr = nullptr;
        size_t wlen = 0;
        if (method == 0) {
            wptr = raw.data();
            wlen = raw.size();
        } else if (method == 8) {
            if (!InflateRaw(raw.data(), raw.size(), decoded, uncomp_sz)) continue;
            wptr = decoded.data();
            wlen = decoded.size();
        } else {
            continue;
        }

        const auto dst = (dst_doc / Utf8ToPath(name)).lexically_normal();
        const auto canon_dst = std::filesystem::weakly_canonical(dst, ec);
        const std::wstring root_w = canon_root.wstring();
        const std::wstring dst_w = canon_dst.wstring();
        if (root_w.empty() || dst_w.size() <= root_w.size() ||
            dst_w.rfind(root_w, 0) != 0 ||
            (root_w.back() != L'\\' && dst_w[root_w.size()] != L'\\')) {
            continue;
        }

        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) continue;
        out.write(reinterpret_cast<const char*>(wptr), static_cast<std::streamsize>(wlen));
        if (out.good()) ++out_extracted;
    }
    if (out_extracted == 0) {
        out_err = "Zip archive contained no valid save files.";
        return false;
    }
    return true;
}

} // namespace

bool ExportSaveFile(const std::filesystem::path& userdata_dir,
                    const std::filesystem::path& dest_file,
                    std::string& out_status) {
    std::error_code ec;
    const auto src_doc = userdata_dir / "doc";
    if (!std::filesystem::is_directory(src_doc, ec)) {
        out_status = "Couldn't find a save folder at " + PathToUtf8(src_doc);
        return false;
    }
    if (dest_file.has_parent_path()) {
        std::filesystem::create_directories(dest_file.parent_path(), ec);
    }

    if (!HasLowerExt(dest_file, ".zip")) {
        auto primary_save = src_doc / "character.2.dat";
        if (!std::filesystem::is_regular_file(primary_save, ec)) {
            primary_save = src_doc / "character.dat";
        }
        if (!std::filesystem::is_regular_file(primary_save, ec)) {
            out_status = "No save file found yet (character.2.dat or character.dat). Launch the game once first.";
            return false;
        }
        std::filesystem::copy_file(primary_save, dest_file,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            out_status = "Couldn't export save: " + ec.message();
            return false;
        }
        auto sz = std::filesystem::file_size(dest_file, ec);
        char buf[512]{};
        std::snprintf(buf, sizeof(buf), "Exported %s (%.1f KB) to %s",
                      PathToUtf8(primary_save.filename()).c_str(),
                      static_cast<double>(sz) / 1024.0, PathToUtf8(dest_file).c_str());
        out_status = buf;
        return true;
    }

    // Export full userdata/doc/ as a standard portable .zip archive
    struct CdEntry {
        std::string name;
        uint32_t crc;
        uint32_t comp_sz;
        uint32_t uncomp_sz;
        uint16_t method;
        uint32_t lfh_off;
    };
    std::vector<uint8_t> zip;
    std::vector<CdEntry> entries;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(src_doc, ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (!entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        std::string rel = PathToUtf8(std::filesystem::relative(entry.path(), src_doc, ec));
        if (ec || rel.empty()) {
            ec.clear();
            continue;
        }
        std::replace(rel.begin(), rel.end(), '\\', '/');

        std::ifstream f(entry.path(), std::ios::binary);
        if (!f.is_open()) continue;
        std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), {});
        uint32_t crc = static_cast<uint32_t>(crc32(0L, raw.data(), static_cast<uInt>(raw.size())));

        std::vector<uint8_t> comp;
        uint16_t method = 8;
        const std::vector<uint8_t>* payload = &comp;
        if (!DeflateRaw(raw, comp) || comp.size() >= raw.size()) {
            method = 0;
            payload = &raw;
        }

        const uint32_t lfh_off = static_cast<uint32_t>(zip.size());
        WriteLe32(zip, 0x04034b50u);
        WriteLe16(zip, 20);
        WriteLe16(zip, 0);
        WriteLe16(zip, method);
        WriteLe16(zip, 0);
        WriteLe16(zip, 0);
        WriteLe32(zip, crc);
        WriteLe32(zip, static_cast<uint32_t>(payload->size()));
        WriteLe32(zip, static_cast<uint32_t>(raw.size()));
        WriteLe16(zip, static_cast<uint16_t>(rel.size()));
        WriteLe16(zip, 0);
        zip.insert(zip.end(), rel.begin(), rel.end());
        zip.insert(zip.end(), payload->begin(), payload->end());

        entries.push_back({rel, crc, static_cast<uint32_t>(payload->size()),
                           static_cast<uint32_t>(raw.size()), method, lfh_off});
    }

    if (entries.empty()) {
        out_status = "There aren't any save files to export yet.";
        return false;
    }

    const uint32_t cd_off = static_cast<uint32_t>(zip.size());
    for (const auto& e : entries) {
        WriteLe32(zip, 0x02014b50u);
        WriteLe16(zip, 20);
        WriteLe16(zip, 20);
        WriteLe16(zip, 0);
        WriteLe16(zip, e.method);
        WriteLe16(zip, 0);
        WriteLe16(zip, 0);
        WriteLe32(zip, e.crc);
        WriteLe32(zip, e.comp_sz);
        WriteLe32(zip, e.uncomp_sz);
        WriteLe16(zip, static_cast<uint16_t>(e.name.size()));
        WriteLe16(zip, 0);
        WriteLe16(zip, 0);
        WriteLe16(zip, 0);
        WriteLe16(zip, 0);
        WriteLe32(zip, 0);
        WriteLe32(zip, e.lfh_off);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_sz = static_cast<uint32_t>(zip.size()) - cd_off;

    WriteLe32(zip, 0x06054b50u);
    WriteLe16(zip, 0);
    WriteLe16(zip, 0);
    WriteLe16(zip, static_cast<uint16_t>(entries.size()));
    WriteLe16(zip, static_cast<uint16_t>(entries.size()));
    WriteLe32(zip, cd_sz);
    WriteLe32(zip, cd_off);
    WriteLe16(zip, 0);

    std::ofstream out(dest_file, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        out_status = "Could not write " + dest_file.string();
        return false;
    }
    out.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
    if (!out.good()) {
        out_status = "Disk error writing backup zip.";
        return false;
    }

    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "Exported %zu save %s (%.1f KB) to %s",
                  entries.size(), entries.size() == 1 ? "file" : "files",
                  static_cast<double>(zip.size()) / 1024.0, dest_file.string().c_str());
    out_status = buf;
    return true;
}

bool ImportSaveFiles(const std::vector<std::filesystem::path>& src_files,
                     const std::filesystem::path& userdata_dir,
                     std::string& out_status) {
    if (src_files.empty()) {
        out_status = "Pick at least one save file.";
        return false;
    }
    std::error_code ec;
    const auto dst_doc = userdata_dir / "doc";

    // Auto-backup existing save folder first
    std::string backup_note;
    size_t existing_count = 0;
    uintmax_t existing_bytes = 0;
    if (CountFilesInDir(dst_doc, existing_count, existing_bytes) && existing_count > 0) {
        auto backup_dir = userdata_dir / ("doc_backup_" + MakeTimestampSuffix());
        std::filesystem::create_directories(backup_dir, ec);
        std::filesystem::copy(dst_doc, backup_dir,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            out_status = "Stopped import because the backup failed (" + ec.message() + ").";
            return false;
        }
        backup_note = " Backup saved to " + backup_dir.filename().string() + ".";
    }

    std::filesystem::create_directories(dst_doc, ec);
    size_t imported = 0;
    for (const auto& src : src_files) {
        if (!std::filesystem::is_regular_file(src, ec)) continue;
        if (HasLowerExt(src, ".zip")) {
            size_t n = 0;
            std::string err;
            if (!ExtractSaveZipToDoc(src, dst_doc, n, err)) {
                out_status = err;
                return false;
            }
            imported += n;
        } else {
            auto dst = dst_doc / src.filename();
            auto c_src = std::filesystem::weakly_canonical(src, ec);
            auto c_dst = std::filesystem::weakly_canonical(dst, ec);
            if (c_src != c_dst) {
                std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) {
                    out_status = "Couldn't copy " + src.filename().string() + ": " + ec.message();
                    return false;
                }
            }
            ++imported;
        }
    }
    if (imported == 0) {
        out_status = "Didn't find any valid save files to import.";
        return false;
    }
    out_status = "Imported " + std::to_string(imported) +
                 (imported == 1 ? " save file." : " save files.") + backup_note;
    return true;
}

namespace {

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string TrimAscii(std::string s) {
    auto not_sp = [](unsigned char c) { return c > ' '; };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_sp));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_sp).base(), s.end());
    return s;
}

bool ExtractZipSingleFile(const std::filesystem::path& zip_path,
                          const std::string& target_entry,
                          std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    std::ifstream in(zip_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const int64_t fsz = static_cast<int64_t>(in.tellg());
    if (fsz < 22) return false;

    const size_t search_len = static_cast<size_t>(std::min<int64_t>(fsz, 65557));
    std::vector<uint8_t> tail(search_len);
    in.seekg(fsz - static_cast<int64_t>(search_len), std::ios::beg);
    in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(search_len));

    int64_t eocd = -1;
    if (!FindZipEocd(tail.data(), tail.size(), eocd)) return false;

    const uint16_t count = ReadLe16(tail.data() + eocd + 10);
    const uint32_t cd_sz = ReadLe32(tail.data() + eocd + 12);
    const uint32_t cd_off = ReadLe32(tail.data() + eocd + 16);
    if (static_cast<int64_t>(cd_off) + cd_sz > fsz) return false;

    std::vector<uint8_t> cd(cd_sz);
    in.seekg(cd_off, std::ios::beg);
    in.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_sz));
    if (!in.good()) return false;

    size_t pos = 0;
    for (uint16_t idx = 0; idx < count && pos + 46 <= cd.size(); ++idx) {
        if (ReadLe32(cd.data() + pos) != 0x02014b50u) break;
        const uint16_t method = ReadLe16(cd.data() + pos + 10);
        const uint32_t comp_sz = ReadLe32(cd.data() + pos + 20);
        const uint32_t uncomp_sz = ReadLe32(cd.data() + pos + 24);
        const uint16_t name_len = ReadLe16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadLe16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadLe16(cd.data() + pos + 32);
        const uint32_t lfh_off = ReadLe32(cd.data() + pos + 42);
        if (pos + 46 + name_len > cd.size()) break;

        std::string name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;
        if (name != target_entry) continue;

        uint8_t lfh[30]{};
        in.seekg(lfh_off, std::ios::beg);
        in.read(reinterpret_cast<char*>(lfh), sizeof(lfh));
        if (!in.good() || ReadLe32(lfh) != 0x04034b50u) return false;
        const int64_t data_off = static_cast<int64_t>(lfh_off) + 30 + ReadLe16(lfh + 26) + ReadLe16(lfh + 28);
        if (data_off + comp_sz > fsz) return false;

        std::vector<uint8_t> raw(comp_sz);
        in.seekg(data_off, std::ios::beg);
        in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(comp_sz));
        if (!in.good()) return false;
        if (method == 0) {
            out_bytes = std::move(raw);
            return true;
        }
        if (method == 8) {
            return InflateRaw(raw.data(), raw.size(), out_bytes, uncomp_sz);
        }
        return false;
    }
    return false;
}

std::string Utf16LeToAscii(const uint8_t* p, size_t u16_len) {
    std::string out;
    out.reserve(u16_len);
    for (size_t i = 0; i < u16_len; ++i) {
        uint16_t ch = ReadLe16(p + i * 2);
        out.push_back((ch >= 32 && ch < 127) ? static_cast<char>(ch) : '?');
    }
    return out;
}

void ReadProfileIniFile(const std::filesystem::path& ini_path,
                        std::string& apk_path,
                        std::string& readonly_files_dir,
                        bool& online_mode,
                        bool& has_online) {
    has_online = false;
    std::ifstream in(ini_path);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        line = TrimAscii(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = TrimAscii(line.substr(0, eq));
        std::string val = TrimAscii(line.substr(eq + 1));
        if (key == "apk_path") apk_path = val;
        else if (key == "readonly_files_dir") readonly_files_dir = val;
        else if (key == "online_mode") {
            std::string low = ToLowerAscii(val);
            online_mode = (low == "1" || low == "true" || low == "yes" || low == "on");
            has_online = true;
        }
    }
}

} // namespace

ApkManifestInfo DetectApkManifestInfo(const std::filesystem::path& apk_path) {
    ApkManifestInfo info;
    std::vector<uint8_t> buf;
    if (!ExtractZipSingleFile(apk_path, "AndroidManifest.xml", buf)) return info;
    if (buf.size() < 8 || ReadLe16(buf.data()) != 0x0003u) return info;

    std::vector<std::string> strings;
    std::vector<uint32_t> res_ids;
    size_t pos = 8;
    while (pos + 8 <= buf.size()) {
        const uint16_t ctype = ReadLe16(buf.data() + pos);
        const uint16_t hdr_sz = ReadLe16(buf.data() + pos + 2);
        const uint32_t csz = ReadLe32(buf.data() + pos + 4);
        if (csz < 8 || hdr_sz < 8 || pos + csz > buf.size()) break;

        if (ctype == 0x0001u && csz >= 28) { // RES_STRING_POOL_TYPE
            const uint32_t scount = ReadLe32(buf.data() + pos + 8);
            const uint32_t flags = ReadLe32(buf.data() + pos + 16);
            const uint32_t soff = ReadLe32(buf.data() + pos + 20);
            const bool utf8 = (flags & (1u << 8)) != 0;
            if (static_cast<uint64_t>(hdr_sz) + static_cast<uint64_t>(scount) * 4 <= csz && soff < csz) {
                strings.reserve(scount);
                const size_t base = pos + soff;
                for (uint32_t i = 0; i < scount; ++i) {
                    const uint32_t off = ReadLe32(buf.data() + pos + hdr_sz + i * 4);
                    size_t p = base + off;
                    if (p >= pos + csz) { strings.emplace_back(); continue; }
                    if (utf8) {
                        uint8_t b0 = buf[p];
                        p += (b0 & 0x80) ? 2 : 1;
                        if (p >= pos + csz) { strings.emplace_back(); continue; }
                        size_t blen = buf[p];
                        if (blen & 0x80) {
                            if (p + 1 >= pos + csz) { strings.emplace_back(); continue; }
                            blen = ((blen & 0x7Fu) << 8) | buf[p + 1];
                            p += 2;
                        } else {
                            p += 1;
                        }
                        if (p + blen <= pos + csz) {
                            strings.emplace_back(reinterpret_cast<const char*>(buf.data() + p), blen);
                        } else {
                            strings.emplace_back();
                        }
                    } else {
                        if (p + 2 > pos + csz) { strings.emplace_back(); continue; }
                        size_t u16 = ReadLe16(buf.data() + p);
                        p += 2;
                        if (u16 & 0x8000u) {
                            if (p + 2 > pos + csz) { strings.emplace_back(); continue; }
                            u16 = ((u16 & 0x7FFFu) << 16) | ReadLe16(buf.data() + p);
                            p += 2;
                        }
                        if (p + u16 * 2 <= pos + csz) {
                            strings.push_back(Utf16LeToAscii(buf.data() + p, u16));
                        } else {
                            strings.emplace_back();
                        }
                    }
                }
            }
        } else if (ctype == 0x0180u) { // RES_XML_RESOURCE_MAP_TYPE
            const size_t cnt = (csz - hdr_sz) / 4;
            res_ids.resize(cnt);
            for (size_t i = 0; i < cnt; ++i) {
                res_ids[i] = ReadLe32(buf.data() + pos + hdr_sz + i * 4);
            }
        } else if (ctype == 0x0102u && pos + hdr_sz + 20 <= pos + csz) { // RES_XML_START_ELEMENT_TYPE
            const int32_t name_idx = static_cast<int32_t>(ReadLe32(buf.data() + pos + hdr_sz + 4));
            const uint16_t attr_start = ReadLe16(buf.data() + pos + hdr_sz + 8);
            const uint16_t attr_sz = ReadLe16(buf.data() + pos + hdr_sz + 10);
            const uint16_t attr_cnt = ReadLe16(buf.data() + pos + hdr_sz + 12);
            if (name_idx >= 0 && static_cast<size_t>(name_idx) < strings.size() && strings[name_idx] == "manifest" &&
                attr_sz >= 20) {
                size_t ap = pos + hdr_sz + attr_start;
                for (uint16_t a = 0; a < attr_cnt && ap + 20 <= pos + csz; ++a, ap += attr_sz) {
                    const int32_t aname = static_cast<int32_t>(ReadLe32(buf.data() + ap + 4));
                    const int32_t araw = static_cast<int32_t>(ReadLe32(buf.data() + ap + 8));
                    const uint8_t atype = buf[ap + 15];
                    const int32_t adata = static_cast<int32_t>(ReadLe32(buf.data() + ap + 16));
                    const std::string key = (aname >= 0 && static_cast<size_t>(aname) < strings.size())
                                                ? strings[aname]
                                                : std::string();
                    const uint32_t rid = (aname >= 0 && static_cast<size_t>(aname) < res_ids.size())
                                             ? res_ids[aname]
                                             : 0u;
                    auto str_val = [&]() -> std::string {
                        if (araw >= 0 && static_cast<size_t>(araw) < strings.size()) return strings[araw];
                        if (atype == 3 && adata >= 0 && static_cast<size_t>(adata) < strings.size()) return strings[adata];
                        return {};
                    };
                    if (key == "versionName" || rid == 0x0101021cu) {
                        info.version_name = str_val();
                    } else if (key == "package") {
                        info.package_name = str_val();
                    }
                }
                break;
            }
        }
        pos += csz;
    }
    return info;
}

std::string DetectInstalledGameVersion(const PcConfig& cfg) {
    std::error_code ec;
    if (!cfg.apk_path.empty() && std::filesystem::is_regular_file(cfg.apk_path, ec)) {
        const ApkManifestInfo mi = DetectApkManifestInfo(cfg.apk_path);
        if (!mi.version_name.empty()) {
            return mi.version_name;
        }
    }

    auto extract_dotted_version = [](const std::string& text) -> std::string {
        for (size_t i = 0; i < text.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(text[i]))) continue;
            size_t j = i;
            int dots = 0;
            while (j < text.size()) {
                unsigned char ch = static_cast<unsigned char>(text[j]);
                if (std::isdigit(ch)) {
                    ++j;
                } else if (ch == '.' && j + 1 < text.size() &&
                           std::isdigit(static_cast<unsigned char>(text[j + 1]))) {
                    ++dots;
                    ++j;
                } else {
                    break;
                }
            }
            if (dots >= 2 || (dots == 1 && (i > 0 && (text[i - 1] == 'v' || text[i - 1] == 'V')))) {
                return text.substr(i, j - i);
            }
            i = j;
        }
        return {};
    };

    if (!cfg.active_version.empty()) {
        std::string v = extract_dotted_version(cfg.active_version);
        if (!v.empty()) return v;
    }
    if (!cfg.apk_path.empty()) {
        std::string v = extract_dotted_version(std::filesystem::path(cfg.apk_path).filename().string());
        if (!v.empty()) return v;
    }
    return "14.0.1";
}

std::string SanitizeVersionProfileId(const std::string& raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 48));
    bool prev_dash = false;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_') {
            out.push_back(static_cast<char>(c));
            prev_dash = false;
        } else if (c == '-' || c == ' ') {
            if (!out.empty() && !prev_dash) {
                out.push_back('-');
                prev_dash = true;
            }
        }
        if (out.size() >= 48) break;
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    while (!out.empty() && (out.front() == '-' || out.front() == '.')) out.erase(out.begin());
    if (out.empty() || out == "." || out == "..") return "RR3-Custom";
    return out;
}

std::string SuggestVersionProfileId(const std::filesystem::path& apk_path,
                                    const std::filesystem::path& extracted_so_path) {
    const std::string sha = extracted_so_path.empty() ? std::string() : ComputeFileSha256Hex(extracted_so_path);
    const bool exact_14_0_1 = (sha == kExpectedRr3SoSha256);
    if (!exact_14_0_1 && !extracted_so_path.empty() && IsProjectResurrectionSo(extracted_so_path)) {
        return "Project-Resurrection";
    }

    const ApkManifestInfo mi = DetectApkManifestInfo(apk_path);
    const std::string fname_low = ToLowerAscii(apk_path.filename().string());
    if (!mi.version_name.empty()) {
        std::string id = "RR3-v" + mi.version_name;
        if (fname_low.find("premium") != std::string::npos) {
            id += "-Premium";
        } else if (mi.package_name.size() >= 3 &&
                   mi.package_name.compare(mi.package_name.size() - 3, 3, "_na") == 0) {
            id += "-NA";
        } else if (!mi.package_name.empty() && mi.package_name != "com.ea.games.r3_row") {
            auto dot = mi.package_name.rfind('.');
            std::string tail = (dot != std::string::npos) ? mi.package_name.substr(dot + 1) : mi.package_name;
            if (!tail.empty()) id += "-" + tail;
        } else if (mi.version_name == "14.0.1" && !sha.empty() && !exact_14_0_1) {
            id += "-Mod";
        }
        return SanitizeVersionProfileId(id);
    }

    if (exact_14_0_1) return "RR3-v14.0.1";
    return SanitizeVersionProfileId(apk_path.stem().string());
}

std::vector<VersionProfileInfo> ListVersionProfiles(const std::filesystem::path& base_dir) {
    std::vector<VersionProfileInfo> list;
    std::error_code ec;

    const auto versions_root = base_dir / "versions";
    if (std::filesystem::is_directory(versions_root, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(versions_root, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            std::string id = PathToUtf8(entry.path().filename());
            if (id.empty() || id[0] == '.') continue;
            VersionProfileInfo info;
            info.id = id;
            info.display_name = id;
            info.root_dir = entry.path().lexically_normal();
            info.userdata_dir = (info.root_dir / "userdata").lexically_normal();
            info.work_bins_dir = ResolveProfileWorkBinsDir(info.root_dir);
            info.has_libs = std::filesystem::is_regular_file(info.work_bins_dir / "libRealRacing3.so", ec);
            bool has_on = false;
            ReadProfileIniFile(info.root_dir / "profile.ini",
                               info.apk_path, info.readonly_files_dir, info.online_mode, has_on);
            list.push_back(std::move(info));
        }
    }

    std::sort(list.begin(), list.end(), [](const VersionProfileInfo& a, const VersionProfileInfo& b) {
        return ToLowerAscii(a.id) < ToLowerAscii(b.id);
    });

    // Include legacy root userdata/work_bins as "Default (legacy)" if present on disk
    const auto leg_ud = (base_dir / "userdata").lexically_normal();
    const auto leg_wb = ResolveProfileWorkBinsDir(base_dir);
    if (std::filesystem::exists(leg_ud, ec) || std::filesystem::exists(base_dir / "work_bins", ec)) {
        VersionProfileInfo leg;
        leg.id = "";
        leg.display_name = "Default (legacy)";
        leg.root_dir = base_dir.lexically_normal();
        leg.userdata_dir = leg_ud;
        leg.work_bins_dir = leg_wb;
        leg.is_legacy = true;
        leg.has_libs = std::filesystem::is_regular_file(leg_wb / "libRealRacing3.so", ec);
        bool has_on = false;
        ReadProfileIniFile(leg_ud / "profile.ini",
                           leg.apk_path, leg.readonly_files_dir, leg.online_mode, has_on);
        list.push_back(std::move(leg));
    }
    return list;
}

namespace {
bool IsSafeProfileFolderName(const std::string& id) {
    if (id.empty() || id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}
} // namespace

bool SaveVersionProfileMeta(const std::filesystem::path& base_dir,
                            const std::string& profile_id,
                            const PcConfig& cfg) {
    std::error_code ec;
    std::filesystem::path meta_path;
    if (profile_id.empty()) {
        const auto ud = base_dir / "userdata";
        std::filesystem::create_directories(ud, ec);
        meta_path = ud / "profile.ini";
    } else {
        const std::string folder_id = IsSafeProfileFolderName(profile_id)
                                          ? profile_id
                                          : SanitizeVersionProfileId(profile_id);
        const auto root = base_dir / "versions" / Utf8ToPath(folder_id);
        std::filesystem::create_directories(root, ec);
        meta_path = root / "profile.ini";
    }
    std::ofstream out(meta_path, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "apk_path=" << cfg.apk_path << "\n"
        << "readonly_files_dir=" << cfg.readonly_files_dir << "\n"
        << "online_mode=" << (cfg.online_mode ? "true" : "false") << "\n";
    return out.good();
}

bool LoadVersionProfileMeta(const std::filesystem::path& base_dir,
                            const std::string& profile_id,
                            PcConfig& cfg) {
    std::error_code ec;
    std::filesystem::path meta_ini;
    if (profile_id.empty()) {
        cfg.active_version.clear();
        cfg.userdata_dir = PathToUtf8((base_dir / "userdata").lexically_normal());
        cfg.work_bins_dir = PathToUtf8(ResolveProfileWorkBinsDir(base_dir));
        meta_ini = base_dir / "userdata" / "profile.ini";
    } else {
        const std::string folder_id = IsSafeProfileFolderName(profile_id)
                                          ? profile_id
                                          : SanitizeVersionProfileId(profile_id);
        const auto root = (base_dir / "versions" / Utf8ToPath(folder_id)).lexically_normal();
        cfg.active_version = folder_id;
        cfg.userdata_dir = PathToUtf8((root / "userdata").lexically_normal());
        cfg.work_bins_dir = PathToUtf8(ResolveProfileWorkBinsDir(root));
        meta_ini = root / "profile.ini";
    }

    // Always replace path and online_mode fields from this profile so another version never leaks in.
    if (std::filesystem::is_regular_file(meta_ini, ec)) {
        std::string apk, ro;
        bool on = false;
        bool has_on = false;
        ReadProfileIniFile(meta_ini, apk, ro, on, has_on);
        cfg.apk_path = apk;
        cfg.readonly_files_dir = ro;
        cfg.online_mode = has_on ? on : false;
    } else {
        cfg.apk_path.clear();
        cfg.readonly_files_dir.clear();
        cfg.online_mode = false;
    }
    return true;
}

bool CreateVersionProfile(const std::filesystem::path& base_dir,
                          const std::string& raw_name,
                          PcConfig& cfg,
                          std::string& out_profile_id,
                          std::string& out_status) {
    out_profile_id.clear();
    const std::string trimmed = TrimAscii(raw_name);
    if (trimmed.empty()) {
        out_status = "Type a name first.";
        return false;
    }
    // Require at least one alphanumeric character in the input.
    bool has_alnum = false;
    for (unsigned char c : trimmed) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            has_alnum = true;
            break;
        }
    }
    if (!has_alnum) {
        out_status = "Use at least one letter or number.";
        return false;
    }

    const std::string safe_id = SanitizeVersionProfileId(trimmed);
    const auto ver_root = (base_dir / "versions" / safe_id).lexically_normal();
    std::error_code ec;
    if (std::filesystem::exists(ver_root, ec)) {
        out_status = "Version '" + safe_id + "' already exists.";
        return false;
    }

    const auto ud = (ver_root / "userdata").lexically_normal();
    const auto wb = (ver_root / "work_bins" / "lib" / "arm64-v8a").lexically_normal();
    std::filesystem::create_directories(ud, ec);
    if (ec) {
        out_status = "Could not create version folder: " + ec.message();
        return false;
    }
    std::filesystem::create_directories(wb, ec);
    if (ec) {
        out_status = "Could not create work_bins folder: " + ec.message();
        return false;
    }

    cfg.active_version = safe_id;
    cfg.userdata_dir = PathToUtf8(ud);
    cfg.work_bins_dir = PathToUtf8(wb);
    cfg.apk_path.clear();
    cfg.readonly_files_dir.clear();
    cfg.online_mode = false;
    SaveVersionProfileMeta(base_dir, safe_id, cfg);

    out_profile_id = safe_id;
    out_status = "Created versions/" + safe_id + "/";
    return true;
}

bool DeleteVersionProfile(const std::filesystem::path& base_dir,
                          const std::string& profile_id,
                          const std::filesystem::path& readonly_files_dir,
                          std::string& out_status) {
    if (profile_id.empty()) {
        return ClearPortRuntimeFolders(base_dir / "userdata",
                                       base_dir / "work_bins" / "lib" / "arm64-v8a",
                                       readonly_files_dir,
                                       out_status);
    }

    if (!IsSafeProfileFolderName(profile_id)) {
        out_status = "Blocked invalid folder path.";
        return false;
    }
    const auto versions_root = (base_dir / "versions").lexically_normal();
    const auto target = (versions_root / Utf8ToPath(profile_id)).lexically_normal();
    std::error_code ec;
    if (!std::filesystem::exists(target, ec)) {
        out_status = "Version folder '" + profile_id + "' is already gone.";
        return true;
    }

    const auto c_root = std::filesystem::weakly_canonical(versions_root, ec);
    const auto c_tgt = std::filesystem::weakly_canonical(target, ec);
    const std::wstring root_w = c_root.wstring();
    const std::wstring tgt_w = c_tgt.wstring();
    if (root_w.empty() || tgt_w.size() <= root_w.size() ||
        tgt_w.rfind(root_w, 0) != 0 ||
        (root_w.back() != L'\\' && tgt_w[root_w.size()] != L'\\') ||
        _wcsicmp(c_tgt.c_str(), c_root.c_str()) == 0) {
        out_status = "Blocked invalid folder path.";
        return false;
    }
    if (!readonly_files_dir.empty()) {
        const auto c_ro = std::filesystem::weakly_canonical(readonly_files_dir, ec);
        if (!c_ro.empty() && _wcsicmp(c_tgt.c_str(), c_ro.c_str()) == 0) {
            out_status = "Won't delete your read-only game data folder.";
            return false;
        }
    }

    std::filesystem::remove_all(target, ec);
    if (ec) {
        out_status = "Couldn't delete version '" + profile_id + "': " + ec.message();
        return false;
    }
    out_status = "Deleted versions/" + profile_id + ".";
    return true;
}

bool ExtractApkToVersionProfile(const std::filesystem::path& apk_path,
                                const std::filesystem::path& base_dir,
                                PcConfig& cfg,
                                std::string& out_profile_id,
                                std::string& out_status) {
    out_profile_id.clear();
    std::error_code ec;
    const auto staging_root = base_dir / "versions" / ".staging";
    const auto staging_arm64 = staging_root / "lib" / "arm64-v8a";
    std::filesystem::remove_all(staging_root, ec);

    std::string ext_status;
    if (!ExtractArm64LibsFromApk(apk_path, staging_arm64, ext_status)) {
        std::filesystem::remove_all(staging_root, ec);
        out_status = ext_status;
        return false;
    }

    const auto staged_so = staging_arm64 / "libRealRacing3.so";
    const std::string suggested_id = SuggestVersionProfileId(apk_path, staged_so);
    const bool is_prr = (ComputeFileSha256Hex(staged_so) != kExpectedRr3SoSha256) &&
                        IsProjectResurrectionSo(staged_so);

    // Choose target profile:
    // - On legacy root (active_version empty): use auto-named versions/<suggested_id>/.
    // - On an empty named profile (e.g. just created via New): extract straight into active_version.
    // - On an already populated auto-named profile when extracting a different build: switch to
    //   versions/<suggested_id>/ without touching the previous profile's profile.ini.
    // - Otherwise (custom snapshot name or updating the same version): extract into active_version.
    const std::string prev_active = cfg.active_version;
    std::string prev_saved_apk;
    std::string prev_saved_ro;
    bool prev_saved_online = false;
    bool prev_has_online = false;
    if (!prev_active.empty()) {
        ReadProfileIniFile(base_dir / "versions" / Utf8ToPath(prev_active) / "profile.ini",
                           prev_saved_apk, prev_saved_ro, prev_saved_online, prev_has_online);
    } else {
        ReadProfileIniFile(base_dir / "userdata" / "profile.ini",
                           prev_saved_apk, prev_saved_ro, prev_saved_online, prev_has_online);
    }

    std::string profile_id = suggested_id;
    if (!prev_active.empty()) {
        const auto cur_bins = ResolveProfileWorkBinsDir(base_dir / "versions" / Utf8ToPath(prev_active));
        const auto cur_so = cur_bins / "libRealRacing3.so";
        if (!std::filesystem::is_regular_file(cur_so, ec)) {
            profile_id = prev_active;
        } else {
            const std::string prev_auto = SuggestVersionProfileId(Utf8ToPath(prev_saved_apk), cur_so);
            if (prev_active == prev_auto && suggested_id != prev_auto) {
                profile_id = suggested_id;
            } else {
                profile_id = prev_active;
            }
        }
    }

    const bool staged_is_arm32 = IsArm32ElfFile(staged_so);
    const auto ver_root = (base_dir / "versions" / Utf8ToPath(profile_id)).lexically_normal();
    const auto dst_abi = (ver_root / "work_bins" / "lib" / (staged_is_arm32 ? "armeabi-v7a" : "arm64-v8a")).lexically_normal();
    const auto other_abi = (ver_root / "work_bins" / "lib" / (staged_is_arm32 ? "arm64-v8a" : "armeabi-v7a")).lexically_normal();
    const auto dst_ud = (ver_root / "userdata").lexically_normal();
    std::filesystem::remove_all(other_abi, ec);
    std::filesystem::remove_all(dst_abi, ec);
    std::filesystem::create_directories(dst_abi, ec);
    std::filesystem::create_directories(dst_ud, ec);

    for (const auto& entry : std::filesystem::directory_iterator(staging_arm64, ec)) {
        if (ec || !entry.is_regular_file(ec)) continue;
        std::filesystem::copy_file(entry.path(), dst_abi / entry.path().filename(),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            std::filesystem::remove_all(staging_root, ec);
            out_status = "Failed moving extracted library into versions/" + profile_id + ": " + ec.message();
            return false;
        }
    }
    std::filesystem::remove_all(staging_root, ec);

    // Never write back to prev_active's profile.ini here; cfg already holds the new APK path.
    const bool switching_profile = (profile_id != prev_active);
    const bool target_has_meta = std::filesystem::is_regular_file(ver_root / "profile.ini", ec);
    if (switching_profile) {
        const std::string pending_ro = cfg.readonly_files_dir;
        if (target_has_meta) {
            LoadVersionProfileMeta(base_dir, profile_id, cfg);
        } else {
            cfg.active_version = profile_id;
            cfg.userdata_dir = PathToUtf8(dst_ud);
            cfg.work_bins_dir = PathToUtf8(dst_abi);
            if (is_prr) {
                cfg.readonly_files_dir.clear();
                cfg.online_mode = true;
            } else {
                cfg.online_mode = false;
                if (!prev_saved_ro.empty() && _stricmp(pending_ro.c_str(), prev_saved_ro.c_str()) == 0) {
                    // Do not carry another version's data folder over to a brand new profile.
                    cfg.readonly_files_dir.clear();
                } else {
                    cfg.readonly_files_dir = pending_ro;
                }
            }
        }
    } else {
        const bool had_prev_apk = !cfg.apk_path.empty();
        cfg.active_version = profile_id;
        cfg.userdata_dir = PathToUtf8(dst_ud);
        cfg.work_bins_dir = PathToUtf8(dst_abi);
        if (is_prr && !had_prev_apk && cfg.readonly_files_dir.empty()) {
            const DepotProfile ud_prof = DetectDepotProfile({}, dst_ud);
            const bool has_ud_assets =
                ud_prof.gui_tier != DepotGuiTier::Auto ||
                ud_prof.atc_count > 0 || ud_prof.etc_count > 0 ||
                ud_prof.dxt_count > 0 || ud_prof.pvrtc_count > 0;
            if (!has_ud_assets) {
                cfg.online_mode = true;
            }
        }
    }

    cfg.apk_path = PathToUtf8(apk_path);

    std::string dep_st;
    EnsureDepotOverlayConsistent(Utf8ToPath(cfg.readonly_files_dir), Utf8ToPath(cfg.userdata_dir), dep_st);
    std::string res_st;
    const bool res_ok = EnsureApkResExtracted(Utf8ToPath(cfg.apk_path), Utf8ToPath(cfg.readonly_files_dir), Utf8ToPath(cfg.userdata_dir), res_st);

    SaveVersionProfileMeta(base_dir, profile_id, cfg);
    out_profile_id = profile_id;

    out_status = ext_status;
    if (res_ok && !res_st.empty()) {
        out_status += "\n" + res_st;
    }
    out_status += "\n\nSaved to versions/" + profile_id + "/.";
    out_status += "\nYou can switch between builds anytime from the Version dropdown.";
    return true;
}

namespace {

void WritePngU32BE(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void WritePngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    WritePngU32BE(out, static_cast<uint32_t>(len));
    const size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    if (data && len) out.insert(out.end(), data, data + len);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + type_pos, static_cast<uInt>(4 + len));
    WritePngU32BE(out, static_cast<uint32_t>(crc));
}

} // namespace

bool SaveRgbaPng(const std::filesystem::path& path, const uint8_t* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return false;

    // Store as 24-bit RGB so alpha written by the game's UI or bloom pass never makes PNGs translucent.
    const size_t row_bytes = static_cast<size_t>(w) * 3;
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (1 + row_bytes));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0); // filter type: None
        const uint8_t* src = rgba + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            raw.push_back(src[x * 4 + 0]);
            raw.push_back(src[x * 4 + 1]);
            raw.push_back(src[x * 4 + 2]);
        }
    }

    uLongf comp_len = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> comp(comp_len);
    if (compress2(comp.data(), &comp_len, raw.data(), static_cast<uLong>(raw.size()), Z_BEST_SPEED) != Z_OK) {
        return false;
    }
    comp.resize(comp_len);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    ihdr.reserve(13);
    WritePngU32BE(ihdr, static_cast<uint32_t>(w));
    WritePngU32BE(ihdr, static_cast<uint32_t>(h));
    ihdr.push_back(8); // bit depth
    ihdr.push_back(2); // color type: truecolor RGB
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    WritePngChunk(png, "IHDR", ihdr.data(), ihdr.size());
    WritePngChunk(png, "IDAT", comp.data(), comp.size());
    WritePngChunk(png, "IEND", nullptr, 0);

    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return out.good();
}

std::filesystem::path MakeScreenshotPath(const std::filesystem::path& base_dir) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stem[64];
    std::snprintf(stem, sizeof(stem), "RR3_%04u%02u%02u_%02u%02u%02u_%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    const std::filesystem::path dir = base_dir / "screenshots";
    std::error_code ec;
    std::filesystem::path candidate = dir / (std::string(stem) + ".png");
    for (int n = 1; std::filesystem::exists(candidate, ec) && n < 1000; ++n) {
        candidate = dir / (std::string(stem) + "_" + std::to_string(n) + ".png");
    }
    return candidate;
}

DropClassification ClassifyDroppedPaths(const std::vector<std::filesystem::path>& paths) {
    DropClassification out;
    std::filesystem::path first_dir;
    std::error_code ec;

    for (const auto& p : paths) {
        if (p.empty()) continue;
        if (std::filesystem::is_directory(p, ec)) {
            if (first_dir.empty()) first_dir = p;
            continue;
        }
        std::string ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".apk") {
            out.kind = DroppedItemKind::Apk;
            out.single_path = p;
            out.save_files.clear();
            return out;
        }
        if (ext == ".dat" || ext == ".zip" || ext == ".bin" || ext == ".pld") {
            out.save_files.push_back(p);
        }
    }

    if (!out.save_files.empty()) {
        out.kind = DroppedItemKind::SaveFiles;
        return out;
    }
    if (!first_dir.empty()) {
        out.kind = DroppedItemKind::DataFolder;
        out.single_path = first_dir;
    }
    return out;
}

namespace {

bool DirectoriesHaveIdenticalFiles(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec;
    auto collect = [&](const std::filesystem::path& root,
                       std::vector<std::pair<std::string, uintmax_t>>& out) -> bool {
        if (!std::filesystem::is_directory(root, ec)) return false;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            auto rel = std::filesystem::relative(it->path(), root, ec).generic_string();
            uintmax_t sz = it->file_size(ec);
            if (ec) return false;
            out.emplace_back(std::move(rel), sz);
        }
        std::sort(out.begin(), out.end());
        return !ec;
    };

    std::vector<std::pair<std::string, uintmax_t>> fa, fb;
    if (!collect(a, fa) || !collect(b, fb) || fa != fb) return false;

    std::vector<char> ba(65536), bb(65536);
    for (const auto& [rel, sz] : fa) {
        std::ifstream sa(a / rel, std::ios::binary);
        std::ifstream sb(b / rel, std::ios::binary);
        if (!sa.is_open() || !sb.is_open()) return false;
        uintmax_t rem = sz;
        while (rem > 0) {
            const std::streamsize chunk = static_cast<std::streamsize>(std::min<uintmax_t>(rem, ba.size()));
            sa.read(ba.data(), chunk);
            sb.read(bb.data(), chunk);
            if (sa.gcount() != chunk || sb.gcount() != chunk) return false;
            if (std::memcmp(ba.data(), bb.data(), static_cast<size_t>(chunk)) != 0) return false;
            rem -= static_cast<uintmax_t>(chunk);
        }
    }
    return true;
}

std::filesystem::path MakeUniqueBackupDir(const std::filesystem::path& parent, const std::string& prefix) {
    std::error_code ec;
    const std::string base = prefix + MakeTimestampSuffix();
    std::filesystem::path p = parent / base;
    for (int n = 1; std::filesystem::exists(p, ec) && n < 100; ++n) {
        char suf[8]{};
        std::snprintf(suf, sizeof(suf), "_%02d", n);
        p = parent / (base + suf);
    }
    return p;
}

std::string FormatBackupTimestamp(const std::string& stamp) {
    // Expects YYYYMMDD_HHMMSS[...]; falls back to raw string if shorter.
    if (stamp.size() >= 15 && stamp[8] == '_') {
        return stamp.substr(0, 4) + "-" + stamp.substr(4, 2) + "-" + stamp.substr(6, 2) + " " +
               stamp.substr(9, 2) + ":" + stamp.substr(11, 2) + ":" + stamp.substr(13, 2);
    }
    return stamp;
}

std::string ExtractBackupSortKey(const std::string& name) {
    if (name.rfind("auto_", 0) == 0) return name.substr(5);
    if (name.rfind("pre_restore_", 0) == 0) return name.substr(12);
    if (name.rfind("doc_backup_", 0) == 0) return name.substr(11);
    return name;
}

} // namespace

bool CreateRollingSaveBackup(const std::filesystem::path& userdata_dir,
                             size_t max_keep,
                             std::string& out_status) {
    out_status.clear();
    if (userdata_dir.empty() || max_keep == 0) return false;

    std::error_code ec;
    const auto doc_dir = userdata_dir / "doc";
    size_t file_count = 0;
    uintmax_t total_bytes = 0;
    if (!CountFilesInDir(doc_dir, file_count, total_bytes) || file_count == 0) {
        return false;
    }

    const auto backups_root = userdata_dir / "backups";
    std::vector<std::filesystem::path> existing_auto;
    if (std::filesystem::is_directory(backups_root, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(backups_root, ec)) {
            if (!entry.is_directory(ec)) continue;
            const std::string name = entry.path().filename().string();
            if (name.rfind("auto_", 0) == 0) {
                existing_auto.push_back(entry.path());
            }
        }
        std::sort(existing_auto.begin(), existing_auto.end(),
                  [](const std::filesystem::path& x, const std::filesystem::path& y) {
                      return x.filename().string() > y.filename().string();
                  });
    }

    if (!existing_auto.empty() && DirectoriesHaveIdenticalFiles(doc_dir, existing_auto.front())) {
        out_status = "Save unchanged since latest backup (" + existing_auto.front().filename().string() + ").";
        return false;
    }

    std::filesystem::create_directories(backups_root, ec);
    if (ec) {
        out_status = "Failed creating backups folder: " + ec.message();
        return false;
    }

    const auto dst_dir = MakeUniqueBackupDir(backups_root, "auto_");
    std::filesystem::create_directories(dst_dir, ec);
    if (!ec) {
        std::filesystem::copy(doc_dir, dst_dir,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              ec);
    }
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove_all(dst_dir, rm_ec);
        out_status = "Auto-backup failed: " + ec.message();
        return false;
    }

    existing_auto.insert(existing_auto.begin(), dst_dir);
    for (size_t i = max_keep; i < existing_auto.size(); ++i) {
        std::error_code rm_ec;
        std::filesystem::remove_all(existing_auto[i], rm_ec);
    }

    out_status = "Auto-backup saved to backups/" + dst_dir.filename().string() +
                 " (" + std::to_string(file_count) + (file_count == 1 ? " file)" : " files)");
    return true;
}

std::vector<SaveBackupInfo> ListSaveBackups(const std::filesystem::path& userdata_dir) {
    std::vector<SaveBackupInfo> out;
    if (userdata_dir.empty()) return out;

    std::error_code ec;
    auto scan_dir = [&](const std::filesystem::path& dir, bool legacy_only) {
        if (!std::filesystem::is_directory(dir, ec)) return;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_directory(ec)) continue;
            const std::string name = entry.path().filename().string();
            std::string tag;
            std::string stamp;
            if (!legacy_only && name.rfind("auto_", 0) == 0) {
                stamp = name.substr(5);
            } else if (!legacy_only && name.rfind("pre_restore_", 0) == 0) {
                tag = "Pre-restore ";
                stamp = name.substr(12);
            } else if (legacy_only && name.rfind("doc_backup_", 0) == 0) {
                tag = "Pre-import ";
                stamp = name.substr(11);
            } else {
                continue;
            }
            size_t count = 0;
            uintmax_t bytes = 0;
            if (!CountFilesInDir(entry.path(), count, bytes) || count == 0) continue;

            SaveBackupInfo info;
            info.id = name;
            info.path = entry.path();
            info.file_count = count;
            info.total_bytes = bytes;
            info.display_label = tag + FormatBackupTimestamp(stamp) + "  (" +
                                 std::to_string(count) + (count == 1 ? " file)" : " files)");
            out.push_back(std::move(info));
        }
    };

    scan_dir(userdata_dir / "backups", false);
    scan_dir(userdata_dir, true);

    std::sort(out.begin(), out.end(), [](const SaveBackupInfo& a, const SaveBackupInfo& b) {
        const std::string ka = ExtractBackupSortKey(a.id);
        const std::string kb = ExtractBackupSortKey(b.id);
        if (ka != kb) return ka > kb;
        return a.id > b.id;
    });
    return out;
}

bool RestoreSaveBackup(const std::filesystem::path& backup_dir,
                       const std::filesystem::path& userdata_dir,
                       std::string& out_status) {
    std::error_code ec;
    size_t src_count = 0;
    uintmax_t src_bytes = 0;
    if (!CountFilesInDir(backup_dir, src_count, src_bytes) || src_count == 0) {
        out_status = "Selected backup is empty or missing.";
        return false;
    }

    const auto dst_doc = userdata_dir / "doc";
    const auto backups_root = userdata_dir / "backups";
    std::string safety_note;
    size_t cur_count = 0;
    uintmax_t cur_bytes = 0;
    if (CountFilesInDir(dst_doc, cur_count, cur_bytes) && cur_count > 0) {
        std::filesystem::create_directories(backups_root, ec);
        const auto pre_dir = MakeUniqueBackupDir(backups_root, "pre_restore_");
        std::filesystem::create_directories(pre_dir, ec);
        if (!ec) {
            std::filesystem::copy(dst_doc, pre_dir,
                                  std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing,
                                  ec);
        }
        if (ec) {
            std::error_code rm_ec;
            std::filesystem::remove_all(pre_dir, rm_ec);
            out_status = "Stopped restore because safety backup failed (" + ec.message() + ").";
            return false;
        }
        safety_note = " Previous save backed up to backups/" + pre_dir.filename().string() + ".";
    }

    const auto stage_dir = userdata_dir / "doc_restore_tmp";
    std::filesystem::remove_all(stage_dir, ec);
    ec.clear();
    std::filesystem::create_directories(stage_dir, ec);
    if (!ec) {
        std::filesystem::copy(backup_dir, stage_dir,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              ec);
    }
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove_all(stage_dir, rm_ec);
        out_status = "Failed staging backup files (" + ec.message() + ").";
        return false;
    }

    std::filesystem::remove_all(dst_doc, ec);
    ec.clear();
    std::filesystem::rename(stage_dir, dst_doc, ec);
    if (ec) {
        // Fallback if rename across handles fails: copy into recreated doc/
        ec.clear();
        std::filesystem::create_directories(dst_doc, ec);
        std::filesystem::copy(stage_dir, dst_doc,
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                              ec);
        std::error_code rm_ec;
        std::filesystem::remove_all(stage_dir, rm_ec);
        if (ec) {
            out_status = "Restore copy failed (" + ec.message() + ")." + safety_note;
            return false;
        }
    }

    out_status = "Restored " + std::to_string(src_count) +
                 (src_count == 1 ? " save file." : " save files.") + safety_note;
    return true;
}

namespace {

const char* ExceptionCodeName(uint32_t code) {
    switch (code) {
        case 0: return "TERMINATE";
        case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
        case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
        case STATUS_STACK_BUFFER_OVERRUN: return "STACK_BUFFER_OVERRUN";
        default: return "WIN32_EXCEPTION";
    }
}

// Windows MINIDUMP_EXCEPTION_INFORMATION uses 4-byte packing on x64 (size 16, ExceptionPointers @ +4).
#pragma pack(push, 4)
struct MiniDumpExceptionInfoCompat {
    DWORD ThreadId;
    EXCEPTION_POINTERS* ExceptionPointers;
    BOOL ClientPointers;
};
#pragma pack(pop)

static_assert(sizeof(MiniDumpExceptionInfoCompat) == 16, "MINIDUMP_EXCEPTION_INFORMATION must be 16 bytes");
static_assert(offsetof(MiniDumpExceptionInfoCompat, ExceptionPointers) == 4, "ExceptionPointers must sit at +4");
static_assert(offsetof(MiniDumpExceptionInfoCompat, ClientPointers) == 12, "ClientPointers must sit at +12");

using FnMiniDumpWriteDump = BOOL(WINAPI*)(HANDLE hProcess,
                                          DWORD ProcessId,
                                          HANDLE hFile,
                                          DWORD DumpType,
                                          MiniDumpExceptionInfoCompat* ExceptionParam,
                                          void* UserStreamParam,
                                          void* CallbackParam);

} // namespace

std::filesystem::path WriteCrashReportFile(const std::filesystem::path& base_dir,
                                           const CrashReportContext& ctx) {
    std::error_code ec;
    const auto dir = base_dir / "crashes";
    std::filesystem::create_directories(dir, ec);
    const std::string stamp = MakeTimestampSuffix();
    std::filesystem::path path = dir / ("crash_" + stamp + ".txt");
    for (int n = 1; std::filesystem::exists(path, ec) && n < 100; ++n) {
        path = dir / ("crash_" + stamp + "_" + std::to_string(n) + ".txt");
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return {};

    char hex_buf[128]{};
    out << "Real Racing 3 PC Port Crash Report\n"
        << "==================================\n"
        << "Timestamp      : " << FormatBackupTimestamp(stamp) << "\n"
        << "Port Version   : " << (ctx.port_version.empty() ? "unknown" : ctx.port_version) << "\n"
        << "Profile        : " << (ctx.active_version.empty() ? "Default (legacy)" : ctx.active_version) << "\n"
        << "Guest Arch     : " << (ctx.guest_arch.empty() ? "unknown" : ctx.guest_arch) << "\n"
        << "RR3 SHA-256    : " << (ctx.rr3_sha256.empty() ? "unknown" : ctx.rr3_sha256) << "\n"
        << "GPU Renderer   : " << (ctx.gpu_renderer.empty() ? "unknown" : ctx.gpu_renderer) << "\n";
    if (!ctx.patch_summary.empty()) {
        out << "Patches        : " << ctx.patch_summary << "\n";
    }
    std::snprintf(hex_buf, sizeof(hex_buf), "0x%08X (%s)", ctx.fault_code, ExceptionCodeName(ctx.fault_code));
    out << "\nFault\n"
        << "-----\n"
        << "Exception      : " << hex_buf << "\n";
    if (ctx.fault_addr) {
        std::snprintf(hex_buf, sizeof(hex_buf), "0x%llx", static_cast<unsigned long long>(ctx.fault_addr));
        out << "Fault Address  : " << hex_buf << "\n";
    }
    if (!ctx.message.empty()) {
        out << "Details        : " << ctx.message << "\n";
    }
    out << "Last Guest SVC : " << (ctx.last_svc.empty() ? "(none)" : ctx.last_svc) << "\n";
    if (ctx.last_svc_lr) {
        if (ctx.rr3_bias && ctx.last_svc_lr >= ctx.rr3_bias) {
            std::snprintf(hex_buf, sizeof(hex_buf), "0x%llx (rr3+0x%llx)",
                          static_cast<unsigned long long>(ctx.last_svc_lr),
                          static_cast<unsigned long long>(ctx.last_svc_lr - ctx.rr3_bias));
        } else {
            std::snprintf(hex_buf, sizeof(hex_buf), "0x%llx", static_cast<unsigned long long>(ctx.last_svc_lr));
        }
        out << "Last Guest LR  : " << hex_buf << "\n";
    }
    if (!ctx.minidump_name.empty()) {
        out << "Minidump       : " << ctx.minidump_name << "\n";
    }
    out.flush();
    return out.good() ? path : std::filesystem::path();
}

bool WriteCrashMinidumpFile(const std::filesystem::path& dmp_path, void* exception_pointers) {
    if (dmp_path.empty()) return false;
    std::error_code ec;
    if (dmp_path.has_parent_path()) {
        std::filesystem::create_directories(dmp_path.parent_path(), ec);
    }

    HMODULE h_dbg = LoadLibraryW(L"dbghelp.dll");
    if (!h_dbg) return false;
    auto fn_dump = reinterpret_cast<FnMiniDumpWriteDump>(GetProcAddress(h_dbg, "MiniDumpWriteDump"));
    if (!fn_dump) {
        FreeLibrary(h_dbg);
        return false;
    }

    HANDLE h_file = CreateFileW(dmp_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_file == INVALID_HANDLE_VALUE) {
        FreeLibrary(h_dbg);
        return false;
    }

    MiniDumpExceptionInfoCompat mei{};
    MiniDumpExceptionInfoCompat* mei_ptr = nullptr;
    if (exception_pointers) {
        mei.ThreadId = GetCurrentThreadId();
        mei.ExceptionPointers = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
        mei.ClientPointers = FALSE;
        mei_ptr = &mei;
    }

    const BOOL ok = fn_dump(GetCurrentProcess(), GetCurrentProcessId(), h_file,
                            0 /* MiniDumpNormal */, mei_ptr, nullptr, nullptr);
    CloseHandle(h_file);
    FreeLibrary(h_dbg);
    if (!ok) {
        std::filesystem::remove(dmp_path, ec);
        return false;
    }
    return true;
}
