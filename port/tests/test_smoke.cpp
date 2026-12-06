#include "config.h"
#include "discord_rpc.h"

#include <SDL.h>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <zlib.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace {
struct SmokeEnv final : Dynarmic::A64::UserCallbacks {
    uint32_t code[4] = {
        0x8b010000u, // add x0, x0, x1
        0xd4000021u, // svc #1 (halt)
    };
    Dynarmic::A64::Jit* jit = nullptr;

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        if (vaddr >= 0x1000 && vaddr < 0x1010) {
            return code[(vaddr - 0x1000) / 4];
        }
        return std::nullopt;
    }
    uint8_t MemoryRead8(Dynarmic::A64::VAddr) override { return 0; }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr) override { return 0; }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr) override { return 0; }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr) override { return 0; }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr) override { return {0, 0}; }
    void MemoryWrite8(Dynarmic::A64::VAddr, uint8_t) override {}
    void MemoryWrite16(Dynarmic::A64::VAddr, uint16_t) override {}
    void MemoryWrite32(Dynarmic::A64::VAddr, uint32_t) override {}
    void MemoryWrite64(Dynarmic::A64::VAddr, uint64_t) override {}
    void MemoryWrite128(Dynarmic::A64::VAddr, Dynarmic::A64::Vector) override {}
    void InterpreterFallback(Dynarmic::A64::VAddr, size_t) override { std::abort(); }
    void CallSVC(uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(Dynarmic::A64::VAddr, Dynarmic::A64::Exception) override { std::abort(); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000; }
    uint64_t GetCNTPCT() override { return 0; }
};
} // namespace

int main(int, char**) {
    // 1. Config test
    auto tmp = std::filesystem::temp_directory_path() / "rr3_pc_test_cfg.ini";
    {
        std::ofstream f(tmp);
        f << "width=2560\nheight=1440\nrender_scale=1.5\nanisotropy=16\nunlock_menu_fps=true\nvsync=false\n";
    }
    PcConfig cfg = LoadConfig(tmp);
    std::filesystem::remove(tmp);
    assert(cfg.width == 2560);
    assert(cfg.height == 1440);
    assert(cfg.render_scale == 1.5f);
    assert(cfg.anisotropy == 16);
    assert(cfg.unlock_menu_fps == true);
    assert(cfg.vsync == false);

    // 2. SDL2 + zlib link check
    SDL_version ver{};
    SDL_GetVersion(&ver);
    assert(ver.major == 2);
    assert(zlibVersion() != nullptr);

    // 3. Dynarmic A64 JIT smoke test
    SmokeEnv env;
    Dynarmic::ExclusiveMonitor monitor(1);
    Dynarmic::A64::UserConfig ucfg;
    ucfg.callbacks = &env;
    ucfg.global_monitor = &monitor;
    ucfg.enable_cycle_counting = false;
    Dynarmic::A64::Jit jit(ucfg);
    env.jit = &jit;
    jit.SetPC(0x1000);
    jit.SetRegister(0, 19);
    jit.SetRegister(1, 23);
    jit.Run();
    uint64_t res = jit.GetRegister(0);
    assert(res == 42);

    // 4. Discord Rich Presence IPC packet framing & JSON escaping
    DiscordActivity dact;
    dact.details = "Real Racing 3 PC Port by paithon_xd";
    dact.state = "Racing on PC";
    dact.large_image = kDefaultDiscordIconUrl;
    dact.large_text = "Real Racing 3 PC Port by paithon_xd";
    dact.button_label = "GitHub Repo";
    dact.button_url = kGithubRepoUrl;
    std::string hs = BuildDiscordHandshakeJson("123456789012345678");
    assert(hs.find("\"v\":1") != std::string::npos);
    assert(hs.find("123456789012345678") != std::string::npos);
    std::string body = BuildDiscordSetActivityJson(4242, "n1", 1700000000, dact);
    assert(body.find("Real Racing 3 PC Port by paithon_xd") != std::string::npos);
    assert(body.find(kGithubRepoUrl) != std::string::npos);
    auto frame = EncodeDiscordIpcFrame(1, body);
    uint32_t fop = 0, flen = 0;
    std::memcpy(&fop, frame.data(), 4);
    std::memcpy(&flen, frame.data() + 4, 4);
    assert(fop == 1 && flen == body.size() && frame.size() == 8 + body.size());

    // Dynamic Discord Rich Presence track formatting & state transitions
    assert(FormatRr3TrackName("lemans") == "Le Mans");
    assert(FormatRr3TrackName("Spa") == "Spa-Francorchamps");
    assert(FormatRr3TrackName("Laguna_Seca") == "Laguna Seca");
    assert(FormatRr3TrackName("Nuerburgring") == "Nurburgring");
    assert(FormatRr3TrackName("Bathurst") == "Mount Panorama");
    assert(FormatRr3TrackName("custom_street_circuit") == "Custom Street Circuit");
    auto act_menu = BuildRr3DiscordActivity(Rr3PresenceState::Menus, "Monza");
    assert(act_menu.state == "In Menus");
    auto act_garage = BuildRr3DiscordActivity(Rr3PresenceState::Garage, "Monza");
    assert(act_garage.state == "In the Garage");
    auto act_race = BuildRr3DiscordActivity(Rr3PresenceState::Racing, "Spa");
    assert(act_race.state == "Racing at Spa-Francorchamps");
    auto act_race_generic = BuildRr3DiscordActivity(Rr3PresenceState::Racing, "");
    assert(act_race_generic.state == "In a Race");

    // Verify overlapped DiscordRpcClient Start + UpdateActivity + Shutdown returns promptly without hanging.
    {
        DiscordRpcClient rpc;
        rpc.Start("123456789012345678", act_menu);
        rpc.UpdateActivity(act_race, true);
        const auto t0 = std::chrono::steady_clock::now();
        rpc.Shutdown();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        assert(ms < 2000);
    }

    std::printf("test_smoke PASS (SDL %d.%d.%d, zlib %s, Dynarmic 19+23=%llu, Discord IPC OK)\n",
                ver.major, ver.minor, ver.patch, zlibVersion(), static_cast<unsigned long long>(res));
    return 0;
}
