// Nookery-Pi4: vblank pacing on KMS (SBC build only; linked in by platforms/rpi4/rpi4.cmake).
//
// The game steps its logic once per host frame and paces itself with a software limiter
// (apply_frame_limit in pc/src/aurora_main.cpp: accumulated 1/limit deadline + sleep). On KMS with
// vsync (FIFO) the vblank already paces every frame, so there are two clocks. After a late frame
// the limiter's deadline drifts out of phase with the vblank; when it crosses it, one frame pays
// both waits (acquire ~30 ms + sleep ~17 ms = 50 ms frame).
//
// When the present is vblank-paced and the frame limit equals the display refresh (60 FPS on a
// 60 Hz mode), the limiter is skipped for that frame: the vblank is the only clock and the game
// still steps at the same rate (it cannot run faster than the vblank with FIFO). Any other case
// (vsync off, limit != refresh, NES emulator, not on KMS) keeps the upstream limiter.
//
// Hooks are attached with `ld --wrap`; no upstream source is touched.
// Opt-out: ACNATIVE_NO_VSYNC_PACE=1
#include <SDL3/SDL.h>
#include <aurora/aurora.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
extern int g_pc_frame_limit_override;
extern int g_pc_nes_active;
AuroraInfo __real_aurora_initialize(int argc, char* argv[], const AuroraConfig* config);
void __real_aurora_enable_vsync(bool enabled);
void __real_ac_aurora_end_frame(void);
}

namespace {
bool s_kms = false;      // presenting straight to the display (SDL kmsdrm + VK_KHR_display)
bool s_vsync = true;     // what Aurora was told (config.vsync, then aurora_enable_vsync)
double s_refresh = 0.0;  // Hz of the display mode in use

bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
}

double display_refresh() {
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* mode = display != 0 ? SDL_GetCurrentDisplayMode(display) : nullptr;
    if (mode == nullptr) return 0.0;
    if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0) {
        return double(mode->refresh_rate_numerator) / double(mode->refresh_rate_denominator);
    }
    return double(mode->refresh_rate);
}
}  // namespace

extern "C" {

AuroraInfo __wrap_aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
    AuroraInfo info = __real_aurora_initialize(argc, argv, config);
    s_vsync = config == nullptr || config->vsync;
    const char* driver = SDL_GetCurrentVideoDriver();
    const bool kmsdrm = driver != nullptr && std::strcmp(driver, "kmsdrm") == 0;
    if (env_on("ACNATIVE_NO_VSYNC_PACE")) {
        std::fprintf(stderr, "[rpi4] vblank pacing: off (ACNATIVE_NO_VSYNC_PACE)\n");
    } else if (!kmsdrm) {
        std::fprintf(stderr, "[rpi4] vblank pacing: off (video driver %s, not kmsdrm)\n",
                     driver != nullptr ? driver : "none");
    } else {
        s_kms = true;
        s_refresh = display_refresh();
        std::fprintf(stderr,
                     "[rpi4] vblank pacing: on (display %.3f Hz, vsync %d; software limiter skipped "
                     "while the frame limit matches the refresh)\n",
                     s_refresh, s_vsync ? 1 : 0);
    }
    return info;
}

void __wrap_aurora_enable_vsync(bool enabled) {
    s_vsync = enabled;
    __real_aurora_enable_vsync(enabled);
}

// Called by the benchmark harness' ac_aurora_end_frame wrapper (rpi4_bench.cpp), which owns the
// --wrap of that symbol.
void rpi4_pacing_end_frame(void) {
    const int limit = g_pc_frame_limit_override;
    if (!s_kms || !s_vsync || g_pc_nes_active || limit <= 0 || std::fabs(s_refresh - limit) > 0.5) {
        __real_ac_aurora_end_frame();
        return;
    }
    // limit <= 0 makes apply_frame_limit return at once (and reset its deadline).
    g_pc_frame_limit_override = 0;
    __real_ac_aurora_end_frame();
    // Restore unless the settings UI changed it during this frame.
    if (g_pc_frame_limit_override == 0) g_pc_frame_limit_override = limit;
}

}  // extern "C"
