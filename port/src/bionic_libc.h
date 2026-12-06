#pragma once

#include "cpu_dynarmic.h"
#include "elf_loader.h"
#include "vfs.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

// Exact AArch64 Linux/Bionic struct stat (128 bytes).
struct BionicStat64 {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};
static_assert(sizeof(BionicStat64) == 128, "AArch64 struct stat must be 128 bytes");

// Exact ARMv7 (armeabi-v7a) Android Bionic struct stat (104 bytes).
struct BionicStat32 {
    uint64_t st_dev;
    uint32_t __pad0;
    uint32_t __st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint32_t __pad3;
    uint32_t __pad3b;
    int64_t  st_size;
    uint32_t st_blksize;
    uint32_t __pad4;
    uint64_t st_blocks;
    uint32_t st_atime_sec;
    uint32_t st_atime_nsec;
    uint32_t st_mtime_sec;
    uint32_t st_mtime_nsec;
    uint32_t st_ctime_sec;
    uint32_t st_ctime_nsec;
    uint64_t st_ino;
};
static_assert(sizeof(BionicStat32) == 104, "ARM32 Bionic struct stat must be 104 bytes");
static_assert(offsetof(BionicStat32, st_mode) == 16, "ARM32 st_mode offset mismatch");
static_assert(offsetof(BionicStat32, st_size) == 48, "ARM32 st_size offset mismatch");
static_assert(offsetof(BionicStat32, st_ino) == 96, "ARM32 st_ino offset mismatch");

// Exact AArch64 Linux/Bionic struct dirent.
struct BionicDirent {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
};

// Optional hook for dlopen("libOpenSLES.so") etc.
using CustomDlResolverFn = std::function<uint64_t(const std::string& lib_name, const std::string& sym_name)>;

class BionicRuntime {
public:
    BionicRuntime(CpuRuntime& cpu, ElfLoader& loader, LayeredVfs& vfs);
    ~BionicRuntime();

    // Registers all Bionic libc, libm, pthread, sem, dlfcn, android_log, and offline socket symbols.
    void RegisterAll();

    // Registers optional no-op/stub symbols for non-core SDKs (ArCore, Anzu, Echo).
    void RegisterSdkStubs();

    // Hook for dlopen/dlsym resolution of virtual HLE libraries (e.g. libOpenSLES.so).
    void SetCustomDlResolver(CustomDlResolverFn resolver) { custom_dl_ = std::move(resolver); }

    // Option to skip menu-battery usleep calls (e.g. 41ms sleep from onViewRenderJNI).
    void SetSkipMenuUsleep(bool skip) { skip_menu_usleep_ = skip; }

    // Set optional range [lo, hi) of libRealRacing3.so where menu usleep lives.
    void SetMenuUsleepRange(uint64_t lo, uint64_t hi) { menu_usleep_lo_ = lo; menu_usleep_hi_ = hi; }

    // Scales tanf() inside RaceCamera::CreateProjection and Render3d::GetProjection
    // using FPS-style FOV (70..150, 90 = stock). Render3d scaling is gated by RaceFovActive.
    void SetRaceFovTanfRange(uint64_t lo, uint64_t hi) { race_fov_tanf_lo_ = lo; race_fov_tanf_hi_ = hi; }
    void SetRenderFovTanfRange(uint64_t lo, uint64_t hi) { render_fov_tanf_lo_ = lo; render_fov_tanf_hi_ = hi; }
    void SetRaceFovActive(bool active) { race_fov_active_.store(active, std::memory_order_relaxed); }
    void SetRaceFovDegrees(int fov_deg) { race_fov_deg_.store(fov_deg, std::memory_order_relaxed); }
    int RaceFovDegrees() const { return race_fov_deg_.load(std::memory_order_relaxed); }

    // Monotonic call counters used to detect live Menus vs Racing state across all RR3 versions.
    uint64_t RaceCamHitCount() const { return race_cam_hits_.load(std::memory_order_relaxed); }
    uint64_t MenuUsleepHitCount() const { return menu_usleep_hits_.load(std::memory_order_relaxed); }

    // Enables or disables real Winsock2 POSIX socket bridging (false = strict offline mode).
    void SetOnlineMode(bool enabled);
    bool IsOnlineMode() const { return online_mode_; }

    // Access thread-local Bionic errno slot.
    static int* ThreadErrnoPtr();

    // Most recent audio asset path opened on the current guest thread (for FMOD OPENMEMORY tracking).
    static std::string LastOpenedAudioPath();

private:
    CpuRuntime& cpu_;
    ElfLoader& loader_;
    LayeredVfs& vfs_;
    CustomDlResolverFn custom_dl_;
    bool skip_menu_usleep_ = false;
    bool online_mode_ = false;
    uint64_t menu_usleep_lo_ = 0;
    uint64_t menu_usleep_hi_ = 0;
    uint64_t race_fov_tanf_lo_ = 0;
    uint64_t race_fov_tanf_hi_ = 0;
    uint64_t render_fov_tanf_lo_ = 0;
    uint64_t render_fov_tanf_hi_ = 0;
    std::atomic<bool> race_fov_active_{false};
    std::atomic<int> race_fov_deg_{90};
    std::atomic<uint64_t> race_cam_hits_{0};
    std::atomic<uint64_t> menu_usleep_hits_{0};
    uint8_t* data_page_ = nullptr;
};
