#pragma once

#include "config.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct VfsStatResult {
    std::filesystem::path host_path;
    bool exists = false;
    bool is_dir = false;
    int64_t size = 0;
    int64_t atime_sec = 0;
    int64_t mtime_sec = 0;
    int64_t ctime_sec = 0;
};

class LayeredVfs {
public:
    static constexpr const char* kAndroidFilesRoot = "/storage/rr3";
    static constexpr const char* kAndroidCacheRoot = "/storage/rr3_cache";

    void Initialize(const std::filesystem::path& readonly_files_dir,
                    const std::filesystem::path& userdata_dir,
                    bool is_arm32 = false);

    // Maps an Android/POSIX path to a host path for reading (checks userdata overlay first,
    // then readonly_files_dir). Non-virtual paths (e.g. /proc/cpuinfo) return synthetic paths.
    std::filesystem::path ResolveRead(std::string_view android_path) const;

    // Resolves an Android/POSIX path and returns host path plus file metadata in one lookup.
    // Caches hits and misses for read-only asset trees (.depot/ and apk/).
    VfsStatResult StatRead(std::string_view android_path) const;

    // Invalidates cached read metadata after mutations in userdata_dir.
    void InvalidatePath(std::string_view android_path) const;
    void InvalidateAll() const;

    // Returns all existing host directories corresponding to an Android/POSIX directory path
    // (userdata overlay first, then readonly_files_dir) without creating any directories.
    std::vector<std::filesystem::path> ResolveReadDirs(std::string_view android_path) const;

    // Maps an Android/POSIX path strictly into userdata_dir (never returns readonly_files_dir).
    // Returns empty path if path is outside writable roots.
    std::filesystem::path ResolveWrite(std::string_view android_path) const;

    void SetQualityPreset(QualityPreset preset) { quality_preset_ = preset; }
    QualityPreset GetQualityPreset() const { return quality_preset_; }
    void SetHighQualityPreset(bool enabled) {
        quality_preset_ = enabled ? QualityPreset::Ultra : QualityPreset::High;
    }
    void SetApkPath(const std::filesystem::path& apk_path) {
        apk_path_ = apk_path;
        InvalidateOverlay();
    }
    void SetPreferredGuiTier(const std::string& tier_dir) {
        preferred_gui_tier_ = tier_dir;
        InvalidateOverlay();
    }
    const std::string& PreferredGuiTier() const { return preferred_gui_tier_; }
    bool IsVirtualPath(std::string_view android_path) const;
    const std::filesystem::path& ReadonlyFilesDir() const { return readonly_files_dir_; }
    const std::filesystem::path& UserdataDir() const { return userdata_dir_; }

    // Last track folder and scene kind ("menu", "garage", "race") seen under .depot/tracks/.
    std::string LastRaceTrackSlug() const;
    std::string LastTrackScene() const;

private:
    bool StripToRelative(std::string_view android_path, std::string& out_rel) const;
    void ObserveTrackPath(std::string_view rel) const;
    void InvalidateOverlay() const;
    bool LookupCacheablePath(std::string_view rel, std::string_view rel_low, VfsStatResult& out) const;
    void EnsureOverlayDepotIndexedLocked() const;

    std::filesystem::path readonly_files_dir_;
    std::filesystem::path userdata_dir_;
    std::filesystem::path proc_dir_;
    std::filesystem::path apk_path_;
    std::wstring readonly_wprefix_;
    std::wstring userdata_wprefix_;
    std::string preferred_gui_tier_;
    QualityPreset quality_preset_ = QualityPreset::Ultra;
    mutable std::atomic<bool> overlay_apk_populated_{true};
    mutable std::shared_mutex cache_mtx_;
    mutable std::unordered_map<std::string, VfsStatResult> read_cache_;
    mutable bool overlay_depot_dirty_ = true;
    mutable bool overlay_depot_indexed_full_ = false;
    mutable std::unordered_map<std::string, VfsStatResult> overlay_depot_entries_;
    mutable std::unordered_set<std::string> ro_indexed_dirs_;
    mutable std::unordered_map<std::string, VfsStatResult> ro_entries_;
    mutable std::mutex scene_mtx_;
    mutable std::string last_race_track_;
    mutable std::string last_track_scene_;
};
