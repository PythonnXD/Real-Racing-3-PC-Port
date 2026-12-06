#pragma once

#include "elf_loader.h"

#include <cstdint>
#include <string>
#include <vector>

// Patch and hook addresses found in libRealRacing3.so.
// Addresses include mod.load_bias; 0 means the site was not found in this build.
struct Rr3PatchSites {
    bool is_arm32 = false;
    bool is_thumb = false;

    // Menu FPS unlock: usleep() call site inside OnViewRender.
    uint64_t menu_usleep_lo = 0;
    uint64_t menu_usleep_hi = 0;

    // Race camera FOV hooks: tanf() call sites inside RaceCamera::CreateProjection
    // (motion-blur / culling) and Render3d::GetProjection (main 3D scene projection).
    uint64_t race_fov_tanf_lo = 0;
    uint64_t race_fov_tanf_hi = 0;
    uint64_t render_fov_tanf_lo = 0;
    uint64_t render_fov_tanf_hi = 0;

    // Race HUD entry points for live F9 HUD hide toggle.
    uint64_t fn_game_draw_hud = 0;        // CGlobal::game_DrawHUD(bool)
    uint64_t fn_hud_layout_render = 0;    // HudLayout::Render(RaceCamera const&)
    uint64_t fn_hud_setup_opponents = 0;  // HudLayout::SetupOpponentRender(RaceCamera const&)
    uint64_t fn_in_game_show_ui = 0;      // InGameScreen::ShowGameUI()
    uint64_t fn_in_game_hide_ui = 0;      // InGameScreen::HideAllUI() / HideButtons()

    // Resize guard branch inside OnViewChanged
    // (ARM64: cbnz xR, ARM32: bne, Thumb-2: bne.w).
    uint64_t resize_skip_insn = 0;
    bool resize_skip_is_thumb32 = false;

    // Callers of ApplyPlatformSettings / ndActivity::loadSettings
    // (ARM64: mov w1, w0; ARM32: mov r1, r0).
    std::vector<uint64_t> quality_tier_insns;

    // GuiResourceManager::Init 2048x1536 guard branch (ARM64: b.hi).
    uint64_t skip_2048_insn = 0;

    // enable_optimized_logic byte flag (present on newer LTS builds, 0 on older ones).
    uint64_t optimized_logic_flag = 0;

    // DeviceSettings pointer chain and field offsets.
    uint64_t dev_cfg_got = 0;         // GOT slot for the global root pointer
    uint32_t dev_cfg_member_off = 0;  // 0 on v14.x (*(*got)), non-zero on v7.6 (*(*got + off))
    uint32_t dev_scene_scale_off = 0; // 3D_SCENE_SCALE float offset
    uint32_t dev_pix_thresh_off = 0;  // PIXEL_THRESHOLD_NORMAL int32 offset (+4/+8/+12 follow)
    uint32_t dev_prop_cov_off = 0;    // PROP_MIN_COVERAGE float offset
    uint32_t dev_opp_lod_off = 0;     // CAR_LOD_MAPPING_OPPONENT offset
    uint32_t dev_wheels_lod_off = 0;  // CAR_LOD_MAPPING_WHEELS offset
    uint32_t dev_driver_lod_off = 0;  // CAR_LOD_MAPPING_DRIVER offset
    uint32_t dev_mipmap_lod_off = 0;  // CAR_LOD_MAPPING_MIPMAP_OPPONENTS offset
    uint32_t dev_lemans_hack_off = 0; // LOW_MEMORY_LEMANS_HACK uint8 offset

    // Post-resize sync and GuiLayout drift guard (ARM64).
    uint64_t g_screen_got = 0;
    uint64_t g_gfx_got = 0;
    uint64_t g_gui_layout_got = 0;
    uint64_t fn_gui_set_dims = 0;
    uint64_t fn_screen_set_vp = 0;
    uint64_t fn_screen_set_clip = 0;
    uint32_t gfx_fbo_cache_off = 0;
    uint32_t gfx_set_vp_vtable_off = 0xF8;
    uint32_t scr_clear_blur_vtable_off = 0xA0;
    uint32_t scr_blur_rt_off = 0xD0;
    uint32_t scr_hdr_flag_off = 0x78;

    // Each patch helper checks the original opcode before overwriting it.
    bool ApplyResizeSkipPatch() const;
    size_t ApplyQualityTierPatch(uint32_t tier) const;
    bool ApplySkip2048Patch() const;

    // Returns the live DeviceSettings* guest address, or 0 before init.
    uint64_t ResolveDeviceSettingsPtr() const;

    // One-line summary for startup logs.
    std::string FormatSummary(uint64_t load_bias) const;
};

// Scans a loaded libRealRacing3.so (ARM64, ARMv7, or Thumb-2) using code and string patterns.
// Works before or after ElfLoader::ApplyRelocations().
Rr3PatchSites DiscoverRr3PatchSites(const LoadedModule& mod);
