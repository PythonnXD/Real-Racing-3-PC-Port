#pragma once

#include "config.h"

#include <filesystem>
#include <string>
#include <vector>

inline constexpr const char* kExpectedRr3SoSha256 =
    "57edb6314fb1f73916446dccf2aab2223a932ae63ccdf2149cffeddb5aa73051";

enum class DepotGpuFormat {
    Atc,    // Adreno: .atc.dds.z (GL_AMD_compressed_ATC_texture)
    Etc,    // Mali / generic: .etc.dds.z (GL_OES_compressed_ETC1_RGB8_texture only)
    Dxt,    // Xclipse / Tegra: .dxt.dds.z (GL_EXT_texture_compression_s3tc)
    Pvrtc,  // PowerVR: .ptc.pvr.z (GL_IMG_texture_compression_pvrtc)
};

enum class DepotGuiTier {
    Auto,
    Res480x320,
    Res960x640,
    Res2048x1536,
};

struct DepotProfile {
    DepotGpuFormat gpu_format = DepotGpuFormat::Atc;
    DepotGuiTier gui_tier = DepotGuiTier::Auto;
    size_t atc_count = 0;
    size_t etc_count = 0;
    size_t dxt_count = 0;
    size_t pvrtc_count = 0;
    size_t gui_480_count = 0;
    size_t gui_960_count = 0;
    size_t gui_2048_count = 0;
    bool has_apk_res = false;
    std::string cache_build_id;
};

const char* DepotGpuFormatToString(DepotGpuFormat fmt);
const char* DepotGpuDefaultRenderer(DepotGpuFormat fmt);
const char* DepotGuiTierToDirName(DepotGuiTier tier);

// Inspects .depot texture format (Adreno ATC / Mali ETC / Xclipse-Tegra DXT / PowerVR PVRTC),
// installed gui_assets resolution tier (2048x1536 / 960x640 / 480x320), apk/res presence, and cache build.
DepotProfile DetectDepotProfile(const std::filesystem::path& readonly_files_dir,
                                const std::filesystem::path& userdata_dir);

// Returns true when the given GUI resolution tier is genuinely installed (not just a few leftover files
// next to a much larger primary tier pack).
bool IsDepotGuiTierInstalled(const DepotProfile& profile, DepotGuiTier tier);

// Computes the initial onViewChangedJNI dimensions so RR3's startup asset check matches an installed
// GUI tier instead of triggering a false download when render_scale changes (e.g. 150% -> 100%).
// Returns true when post-boot promotion back to render_w x render_h is needed at frame 12.
bool ComputeBootGuiView(int render_w, int render_h, const DepotProfile& profile,
                        int& out_boot_w, int& out_boot_h);

// Ensures Android's unpacked APK resources (res/xR.zip -> apk/res/) exist in readonly_files_dir or userdata_dir.
// Never writes to readonly_files_dir; extracts to userdata_dir/apk/ if missing.
bool EnsureApkResExtracted(const std::filesystem::path& apk_path,
                           const std::filesystem::path& readonly_files_dir,
                           const std::filesystem::path& userdata_dir,
                           std::string& out_status);

// Clears stale userdata/.depot cache files when the user switches to a different readonly data folder
// or RR3 build (never touches userdata/doc saves, and preserves userdata/.depot when no readonly .depot exists).
bool EnsureDepotOverlayConsistent(const std::filesystem::path& readonly_files_dir,
                                  const std::filesystem::path& userdata_dir,
                                  std::string& out_status);

// Deletes the runtime userdata and work_bins folders safely (refuses to touch readonly_files_dir or root paths).
bool ClearPortRuntimeFolders(const std::filesystem::path& userdata_dir,
                             const std::filesystem::path& work_bins_dir,
                             const std::filesystem::path& readonly_files_dir,
                             std::string& out_status);

struct GameDataStatus {
    bool has_libs = false;
    bool is_arm32 = false;
    bool hash_matches = false;
    bool is_patched_14_0_1 = false;
    bool is_project_resurrection = false;
    bool has_depot = false;
    bool has_save_data = false;
    size_t save_file_count = 0;
    DepotProfile depot_profile{};
    std::string rr3_sha256;
    std::string summary;

    bool CanLaunch() const { return has_libs && (has_depot || is_project_resurrection); }
};

// Returns true if path is a stock OR binary-patched RR3 v14.0.1 libRealRacing3.so
// (matching exact v14.0.1 ELF layout and all 5 PC patch instruction signatures, e.g. Project Resurrection).
bool IsCompatibleRr3_14_0_1So(const std::filesystem::path& so_path);

// Version-independent detection of Project Resurrection builds via embedded strings in libRealRacing3.so.
bool IsProjectResurrectionSo(const std::filesystem::path& so_path);

struct ApkManifestInfo {
    std::string version_name;
    std::string package_name;
};

// Reads AndroidManifest.xml (binary AXML) inside an APK to extract android:versionName and package.
ApkManifestInfo DetectApkManifestInfo(const std::filesystem::path& apk_path);

// Detects the installed RR3 game version (e.g. "7.6.0", "14.0.1") from the APK manifest,
// active version folder name, or filename fallback.
std::string DetectInstalledGameVersion(const PcConfig& cfg);

// Sanitizes a string into a single folder name for versions/<id>/.
std::string SanitizeVersionProfileId(const std::string& raw);

// Builds a folder name from the APK and extracted binary (e.g. "Project-Resurrection", "RR3-v14.0.1", "RR3-v7.6.0").
std::string SuggestVersionProfileId(const std::filesystem::path& apk_path,
                                    const std::filesystem::path& extracted_so_path);

struct VersionProfileInfo {
    std::string id;           // Folder name under versions/, or "" for legacy root
    std::string display_name; // Dropdown label
    std::filesystem::path root_dir;
    std::filesystem::path userdata_dir;
    std::filesystem::path work_bins_dir;
    std::string apk_path;
    std::string readonly_files_dir;
    bool online_mode = false;
    bool is_legacy = false;
    bool has_libs = false;
};

// Lists version folders under <base_dir>/versions/* and the legacy root if present.
std::vector<VersionProfileInfo> ListVersionProfiles(const std::filesystem::path& base_dir);

// Writes apk_path, readonly_files_dir, and online_mode into the profile's profile.ini.
bool SaveVersionProfileMeta(const std::filesystem::path& base_dir,
                            const std::string& profile_id,
                            const PcConfig& cfg);

// Switches cfg to profile_id ("" = legacy root) and loads saved profile metadata.
bool LoadVersionProfileMeta(const std::filesystem::path& base_dir,
                            const std::string& profile_id,
                            PcConfig& cfg);

// Creates a new empty version folder under versions/<id>/ and switches cfg to it.
bool CreateVersionProfile(const std::filesystem::path& base_dir,
                          const std::string& raw_name,
                          PcConfig& cfg,
                          std::string& out_profile_id,
                          std::string& out_status);

// Deletes one version folder, or legacy userdata and work_bins when profile_id is empty.
bool DeleteVersionProfile(const std::filesystem::path& base_dir,
                          const std::string& profile_id,
                          const std::filesystem::path& readonly_files_dir,
                          std::string& out_status);

// Extracts an APK into the active empty/matching version folder (or a new auto-named folder under versions/)
// without modifying any other version's saved metadata.
bool ExtractApkToVersionProfile(const std::filesystem::path& apk_path,
                                const std::filesystem::path& base_dir,
                                PcConfig& cfg,
                                std::string& out_profile_id,
                                std::string& out_status);

// Computes lowercase hex SHA-256 of a file using Windows BCrypt. Returns empty string on error.
std::string ComputeFileSha256Hex(const std::filesystem::path& path);

// Checks whether extracted ARM64 or ARMv7 libraries and stock Android .depot assets are ready.
GameDataStatus CheckGameDataStatus(const PcConfig& cfg);

// Extracts lib/arm64-v8a/* (preferred) or lib/armeabi-v7a/* shared libraries
// from a user-provided RR3 APK into out_dir.
bool ExtractArm64LibsFromApk(const std::filesystem::path& apk_path,
                             const std::filesystem::path& out_arm64_dir,
                             std::string& out_status);

// Accepts com.ea.games.r3_row, com.ea.games.r3_row/files, or .depot and normalizes to the .../files folder.
bool NormalizeGameDataDir(const std::filesystem::path& chosen_dir,
                          std::filesystem::path& out_files_dir,
                          std::string& out_status);

// Exports writable user save data (userdata/doc/*) into dest_dir.
bool ExportUserData(const std::filesystem::path& userdata_dir,
                    const std::filesystem::path& dest_dir,
                    std::string& out_status);

// Imports save data from a folder (com.ea.games.r3_row, files/, doc/, or folder of .dat files)
// or a single .dat file into userdata/doc/. Always auto-backs up existing userdata/doc first.
bool ImportUserData(const std::filesystem::path& src_path,
                    const std::filesystem::path& userdata_dir,
                    std::string& out_status);

// Exports the primary save file (character.2.dat) or a full .zip backup of userdata/doc/.
bool ExportSaveFile(const std::filesystem::path& userdata_dir,
                    const std::filesystem::path& dest_file,
                    std::string& out_status);

// Imports one or more save files (.dat/.bin/.pld) and/or .zip save backups into userdata/doc/.
// Always creates a timestamped backup of existing userdata/doc/ before overwriting.
bool ImportSaveFiles(const std::vector<std::filesystem::path>& src_files,
                     const std::filesystem::path& userdata_dir,
                     std::string& out_status);

// Writes top-down RGBA8 pixels as an opaque 24-bit PNG (drops framebuffer alpha so screenshots stay solid).
bool SaveRgbaPng(const std::filesystem::path& path, const uint8_t* rgba, int w, int h);

// Builds a unique timestamped path under <base_dir>/screenshots/RR3_YYYYMMDD_HHMMSS_mmm.png.
std::filesystem::path MakeScreenshotPath(const std::filesystem::path& base_dir);

enum class DroppedItemKind {
    None,
    Apk,
    DataFolder,
    SaveFiles,
};

struct DropClassification {
    DroppedItemKind kind = DroppedItemKind::None;
    std::filesystem::path single_path;
    std::vector<std::filesystem::path> save_files;
};

// Classifies files or folders dropped onto the launcher window (.apk, save files, or data directory).
DropClassification ClassifyDroppedPaths(const std::vector<std::filesystem::path>& paths);

struct SaveBackupInfo {
    std::string id;
    std::string display_label;
    std::filesystem::path path;
    size_t file_count = 0;
    uintmax_t total_bytes = 0;
};

// Creates a rolling auto-backup under <userdata_dir>/backups/auto_* when doc/ changed since the latest snapshot.
// Keeps at most max_keep auto_* snapshots (pruning oldest after a successful copy).
bool CreateRollingSaveBackup(const std::filesystem::path& userdata_dir,
                             size_t max_keep,
                             std::string& out_status);

// Lists save backups newest-first from <userdata_dir>/backups/ and legacy <userdata_dir>/doc_backup_*.
std::vector<SaveBackupInfo> ListSaveBackups(const std::filesystem::path& userdata_dir);

// Restores backup_dir into <userdata_dir>/doc/ (saving current doc/ to pre_restore_* first).
bool RestoreSaveBackup(const std::filesystem::path& backup_dir,
                       const std::filesystem::path& userdata_dir,
                       std::string& out_status);

struct CrashReportContext {
    std::string port_version;
    std::string guest_arch;
    std::string rr3_sha256;
    std::string gpu_renderer;
    std::string active_version;
    std::string patch_summary;
    std::string last_svc;
    uint64_t last_svc_lr = 0;
    uint64_t rr3_bias = 0;
    uint32_t fault_code = 0;
    uint64_t fault_addr = 0;
    std::string message;
    std::string minidump_name;
};

// Writes a crash summary report to <base_dir>/crashes/crash_YYYYMMDD_HHMMSS.txt.
// Returns the written file path, or an empty path on failure.
std::filesystem::path WriteCrashReportFile(const std::filesystem::path& base_dir,
                                           const CrashReportContext& ctx);

// Writes a Windows minidump via dynamically loaded dbghelp.dll (MiniDumpNormal).
// exception_pointers may be nullptr for non-SEH crashes (e.g. std::terminate).
bool WriteCrashMinidumpFile(const std::filesystem::path& dmp_path, void* exception_pointers);
