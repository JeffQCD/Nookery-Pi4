// Nookery-Pi4 benchmark harness (SBC build only; linked in by platforms/rpi4/rpi4.cmake).
//
// Hooks are attached with `ld --wrap`, so no upstream source is touched. Without ACNATIVE_BENCH
// every hook is a pass-through (one predictable branch).
//
// Environment:
//   ACNATIVE_BENCH=<prefix>        enable; writes <prefix>.frames.csv, <prefix>.sec.csv, <prefix>.summary.txt
//   ACNATIVE_BENCH_WARMUP=<s>      seconds after the first frame that are not measured (default 20)
//   ACNATIVE_BENCH_SECS=<s>        measured window length, then the game quits (default 45; 0 = until exit)
//   ACNATIVE_BENCH_FPS=<n>         target FPS for stutter thresholds (default 60: the game steps once per host frame)
//   ACNATIVE_BENCH_INPUT=<file>    scripted pad 0 input; lines "<from> <to> <buttons hex> <stickX> <stickY>",
//                                  counted in PADRead calls; outside ranges pad 0 is neutral (physical pad ignored)
//   ACNATIVE_BENCH_RECORD=<file>   record the physical pad 0 (buttons + main stick) in the ACNATIVE_BENCH_INPUT format,
//                                  so a scene played by hand can be replayed as a fixed benchmark scene; with
//                                  ACNATIVE_BENCH_INPUT too, the script runs first and the hand-played part follows it
//
// What is measured, per frame (host clock, CLOCK_MONOTONIC):
//   frame  = begin(n) -> begin(n+1)                          total frametime
//   acq    = ac_aurora_begin_frame (event poll + swapchain acquire wait)
//   game   = begin exit -> end entry                          game logic + GX command generation (main thread)
//   submit = aurora_end_frame (Dawn encode/submit/present)
//   limit  = rest of ac_aurora_end_frame (software frame limiter sleep)
// Per second: GPU busy (v3d gpu_stats: bin/render runtime), CPU% per thread, SoC temp, ARM clock, audio.
// Audio: SDL3 pulls the game's software mixer from its own thread; we time each callback and count
// underruns (bytes SDL asked for that the mixer did not deliver).
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

extern "C" {
bool __real_ac_aurora_begin_frame(void);
void rpi4_pacing_end_frame(void);  // rpi4_pacing.cpp: calls __real_ac_aurora_end_frame
void __real_aurora_end_frame(void);
SDL_AudioStream* __real_SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec* spec,
                                                  SDL_AudioStreamCallback callback, void* userdata);
extern int g_pc_running;

// Mirror of dolphin/pad.h PADStatus with TARGET_PC (kept local so this file needs no game headers).
struct BenchPADStatus {
    uint16_t button;
    int8_t stickX, stickY, substickX, substickY;
    uint8_t triggerLeft, triggerRight, analogA, analogB;
    int8_t err;
    uint32_t extButton;
};
static_assert(sizeof(BenchPADStatus) == 16, "PADStatus layout changed");
uint32_t __real_PADRead(BenchPADStatus* status);
}

namespace {

using u64 = uint64_t;

u64 now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

struct FrameRec {
    u64 t;      // begin entry, ns since bench start
    uint32_t frame, acq, game, submit, limit;  // ns (frame = to next begin)
};

struct InputRange {
    uint32_t from, to;
    uint16_t buttons;
    int8_t sx, sy;
};

struct Bench {
    bool on = false;
    std::string prefix;
    double warmup_s = 20, secs = 45, fps = 60;
    u64 t0 = 0;              // first frame
    u64 win_start = 0, win_end = 0;
    bool quit_sent = false, written = false;

    // frame state (main thread only)
    u64 begin_enter = 0, begin_exit = 0, end_enter = 0, submit_ns = 0, limit_ns = 0;
    std::vector<FrameRec> frames;
    std::atomic<uint32_t> frames_done{0};

    // audio (SDL audio thread)
    SDL_AudioStreamCallback audio_cb = nullptr;
    std::atomic<u64> au_calls{0}, au_underruns{0}, au_under_bytes{0}, au_mix_ns{0}, au_mix_max_ns{0};
    std::atomic<u64> au_gap_max_ns{0};
    u64 au_last = 0;

    // input script
    std::vector<InputRange> input;
    bool input_on = false;
    uint32_t input_end = 0;  // last scripted PADRead (+1); past it the pad is neutral, or physical when recording
    uint32_t pad_reads = 0;

    // input recording (ACNATIVE_BENCH_RECORD): run-length ranges of pad 0, written as each range ends
    FILE* rec = nullptr;
    uint32_t rec_from = 0;
    uint16_t rec_btn = 0;
    int8_t rec_sx = 0, rec_sy = 0;

    // frame-locked screenshots (ACNATIVE_BENCH_SHOT_FRAMES="N1 N2...", PADRead counts; with ACNATIVE_BENCH_SHOT_CMD)
    std::vector<uint32_t> shot_frames;
    size_t next_shot = 0;
    std::string shot_cmd;

    // per-second sampler
    std::thread sampler;
    std::atomic<bool> stop{false};
    FILE* sec = nullptr;
    std::mutex sum_mu;
    double gpu_render_s = 0, gpu_bin_s = 0, win_wall_s = 0;
    u64 win_jobs_render = 0, win_jobs_bin = 0, win_jobs_tfu = 0, win_jobs_clean = 0;
    double temp_max = 0, temp_start = -1, temp_end = 0;
    u64 au_win_calls = 0, au_win_under = 0, au_win_under_bytes = 0, au_win_mix_max = 0, au_win_gap_max = 0;
    struct ThreadCpu { std::string name; double sec; };
    std::vector<ThreadCpu> thread_cpu;   // CPU seconds inside the window, per thread name
} B;

double env_d(const char* k, double d) {
    const char* v = getenv(k);
    return (v && *v) ? atof(v) : d;
}

void atomic_max(std::atomic<u64>& a, u64 v) {
    u64 cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

// ---------- system readers ----------
// Job counters per v3d queue (render job ~ one tile pass of a Vulkan render pass / tile copy).
struct GpuJobs { u64 render = 0, bin = 0, tfu = 0, clean = 0; };

bool read_gpu_stats(u64* bin, u64* render, GpuJobs* jobs_out = nullptr) {
    static std::string path;
    if (path.empty()) {
        const char* cands[] = {"/sys/devices/platform/v3dbus/fec00000.v3d/gpu_stats",
                               "/sys/devices/platform/axi/1002000000.v3d/gpu_stats"};
        for (auto c : cands) if (access(c, R_OK) == 0) { path = c; break; }
        if (path.empty()) { path = "-"; }
    }
    if (path == "-") return false;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    char line[256], q[32];
    unsigned long long ts, jobs, rt;
    *bin = *render = 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%31s %llu %llu %llu", q, &ts, &jobs, &rt) == 4) {
            if (!strcmp(q, "bin")) { *bin = rt; if (jobs_out) jobs_out->bin = jobs; }
            else if (!strcmp(q, "render")) { *render = rt; if (jobs_out) jobs_out->render = jobs; }
            else if (!strcmp(q, "tfu")) { if (jobs_out) jobs_out->tfu = jobs; }
            else if (!strcmp(q, "cache_clean")) { if (jobs_out) jobs_out->clean = jobs; }
        }
    }
    fclose(f);
    return true;
}

double read_temp_c() {
    FILE* f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (!f) return 0;
    long v = 0;
    if (fscanf(f, "%ld", &v) != 1) v = 0;
    fclose(f);
    return v / 1000.0;
}

long read_arm_mhz() {
    FILE* f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "r");
    if (!f) return 0;
    long v = 0;
    if (fscanf(f, "%ld", &v) != 1) v = 0;
    fclose(f);
    return v / 1000;
}

struct TaskSample { int tid; std::string name; u64 ticks; };

std::vector<TaskSample> read_tasks() {
    std::vector<TaskSample> out;
    DIR* d = opendir("/proc/self/task");
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char p[96], buf[512];
        snprintf(p, sizeof p, "/proc/self/task/%s/stat", e->d_name);
        FILE* f = fopen(p, "r");
        if (!f) continue;
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        char* lp = strchr(buf, '(');
        char* rp = strrchr(buf, ')');
        if (!lp || !rp) continue;
        std::string name(lp + 1, rp);
        unsigned long long ut = 0, st = 0;
        // fields after ")": state(3) ... utime(14) stime(15)
        if (sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) continue;
        out.push_back({atoi(e->d_name), name, ut + st});
    }
    closedir(d);
    return out;
}

// ---------- output ----------
double pct(std::vector<double>& v, double p) {
    if (v.empty()) return 0;
    size_t i = (size_t)std::min<double>(v.size() - 1, p / 100.0 * (v.size() - 1) + 0.5);
    return v[i];
}

void write_results() {
    if (B.written) return;
    B.written = true;
    const uint32_t n = B.frames_done.load();
    const double ms = 1e-6;

    std::string fp = B.prefix + ".frames.csv";
    if (FILE* f = fopen(fp.c_str(), "w")) {
        fprintf(f, "frame,t_s,in_window,frame_ms,acq_ms,game_ms,submit_ms,limit_ms\n");
        for (uint32_t i = 0; i < n; ++i) {
            const FrameRec& r = B.frames[i];
            const u64 abs_t = B.t0 + r.t;
            const int inw = abs_t >= B.win_start && abs_t < B.win_end;
            fprintf(f, "%u,%.4f,%d,%.3f,%.3f,%.3f,%.3f,%.3f\n", i, r.t * 1e-9, inw, r.frame * ms, r.acq * ms,
                    r.game * ms, r.submit * ms, r.limit * ms);
        }
        fclose(f);
    }

    std::vector<double> ft, acq, game, sub, lim;
    std::vector<std::pair<double, uint32_t>> longest;
    for (uint32_t i = 0; i < n; ++i) {
        const FrameRec& r = B.frames[i];
        const u64 abs_t = B.t0 + r.t;
        if (abs_t < B.win_start || abs_t >= B.win_end || r.frame == 0) continue;
        ft.push_back(r.frame * ms);
        acq.push_back(r.acq * ms);
        game.push_back(r.game * ms);
        sub.push_back(r.submit * ms);
        lim.push_back(r.limit * ms);
        longest.push_back({r.frame * ms, i});
    }
    std::sort(longest.begin(), longest.end(), [](auto& a, auto& b) { return a.first > b.first; });
    if (longest.size() > 10) longest.resize(10);

    const double target = 1000.0 / B.fps;
    size_t stutter = 0, hitch = 0, pacing = 0;
    double sum = 0;
    for (size_t i = 0; i < ft.size(); ++i) {
        sum += ft[i];
        if (ft[i] > target * 1.5) ++stutter;
        if (ft[i] > 100.0) ++hitch;
        if (i > 0 && std::abs(ft[i] - ft[i - 1]) > target * 0.25) ++pacing;
    }
    auto avg = [](std::vector<double>& v) {
        double s = 0;
        for (double x : v) s += x;
        return v.empty() ? 0.0 : s / v.size();
    };
    const double a_ft = avg(ft), a_acq = avg(acq), a_game = avg(game), a_sub = avg(sub), a_lim = avg(lim);
    for (auto* v : {&ft, &acq, &game, &sub, &lim}) std::sort(v->begin(), v->end());
    // 1% low: average FPS of the slowest 1% of frames
    double low1 = 0;
    if (!ft.empty()) {
        size_t k = std::max<size_t>(1, ft.size() / 100);
        double s = 0;
        for (size_t i = ft.size() - k; i < ft.size(); ++i) s += ft[i];
        low1 = 1000.0 / (s / k);
    }

    std::string sp = B.prefix + ".summary.txt";
    FILE* f = fopen(sp.c_str(), "w");
    if (!f) return;
    std::lock_guard<std::mutex> lk(B.sum_mu);
    const double wall = B.win_wall_s > 0 ? B.win_wall_s : sum / 1000.0;
    fprintf(f, "# Nookery-Pi4 bench: %s\n", B.prefix.c_str());
    fprintf(f, "window_s=%.1f warmup_s=%.1f frames=%zu target_fps=%.0f\n", wall, B.warmup_s, ft.size(), B.fps);
    fprintf(f, "fps_avg=%.2f fps_1pct_low=%.2f\n", ft.empty() ? 0.0 : 1000.0 / a_ft, low1);
    fprintf(f, "%-10s %8s %8s %8s %8s %8s\n", "stage_ms", "avg", "p50", "p95", "p99", "max");
    auto row = [&](const char* nm, std::vector<double>& v, double a) {
        fprintf(f, "%-10s %8.2f %8.2f %8.2f %8.2f %8.2f\n", nm, a, pct(v, 50), pct(v, 95), pct(v, 99),
                v.empty() ? 0.0 : v.back());
    };
    row("frame", ft, a_ft);
    row("acquire", acq, a_acq);
    row("game_cpu", game, a_game);
    row("submit", sub, a_sub);
    row("limiter", lim, a_lim);
    fprintf(f, "stutter(>%.1fms)=%zu hitch(>100ms)=%zu pacing_jumps(>%.1fms)=%zu\n", target * 1.5, stutter, hitch,
            target * 0.25, pacing);
    const double nf = ft.empty() ? 1 : (double)ft.size();
    fprintf(f, "gpu: render_busy=%.1f%% bin_busy=%.1f%% render_ms_per_frame=%.2f bin_ms_per_frame=%.2f\n",
            100.0 * B.gpu_render_s / wall, 100.0 * B.gpu_bin_s / wall, 1000.0 * B.gpu_render_s / nf,
            1000.0 * B.gpu_bin_s / nf);
    fprintf(f, "gpu_jobs_per_frame: render=%.2f bin=%.2f tfu=%.2f cache_clean=%.2f\n", B.win_jobs_render / nf,
            B.win_jobs_bin / nf, B.win_jobs_tfu / nf, B.win_jobs_clean / nf);
    fprintf(f, "audio: callbacks=%" PRIu64 " underruns=%" PRIu64 " underrun_bytes=%" PRIu64
               " mix_max_ms=%.2f callback_gap_max_ms=%.2f\n",
            B.au_win_calls, B.au_win_under, B.au_win_under_bytes, B.au_win_mix_max * ms, B.au_win_gap_max * ms);
    fprintf(f, "soc_temp_c: start=%.1f end=%.1f max=%.1f\n", B.temp_start, B.temp_end, B.temp_max);
    std::vector<Bench::ThreadCpu> tc = B.thread_cpu;
    std::sort(tc.begin(), tc.end(), [](auto& a, auto& b) { return a.sec > b.sec; });
    double tot = 0;
    for (auto& t : tc) tot += t.sec;
    fprintf(f, "cpu_total=%.1f%% (of one core; 400%% = all 4)\n", 100.0 * tot / wall);
    for (size_t i = 0; i < tc.size() && i < 8; ++i)
        fprintf(f, "  thread %-16s %6.1f%%\n", tc[i].name.c_str(), 100.0 * tc[i].sec / wall);
    fprintf(f, "longest frames (ms @ t_s: acq/game/submit/limit):\n");
    for (auto& [v, i] : longest) {
        const FrameRec& r = B.frames[i];
        fprintf(f, "  %7.2f @ %8.3f: %.2f/%.2f/%.2f/%.2f\n", v, r.t * 1e-9, r.acq * ms, r.game * ms, r.submit * ms,
                r.limit * ms);
    }
    fclose(f);
}

void sampler_main() {
    u64 pb = 0, pr = 0;
    GpuJobs pj;
    read_gpu_stats(&pb, &pr, &pj);
    auto ptasks = read_tasks();
    const long hz = sysconf(_SC_CLK_TCK);
    uint32_t pframes = B.frames_done.load();
    u64 pcalls = 0, punder = 0, punderb = 0;
    u64 last = now_ns();
    fprintf(B.sec, "t_s,in_window,fps,gpu_render_pct,gpu_bin_pct,gpu_render_ms_per_frame,cpu_total_pct,"
                   "main_thread_pct,top_thread,top_thread_pct,soc_temp_c,arm_mhz,audio_underruns,audio_mix_max_ms,"
                   "render_jobs,tfu_jobs\n");
    while (!B.stop.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const u64 t = now_ns();
        const double dt = (t - last) * 1e-9;
        last = t;
        u64 b = 0, r = 0;
        GpuJobs j;
        const bool gpu = read_gpu_stats(&b, &r, &j);
        const GpuJobs dj{j.render - pj.render, j.bin - pj.bin, j.tfu - pj.tfu, j.clean - pj.clean};
        pj = j;
        const double rb = gpu ? (r - pr) * 1e-9 : 0, bb = gpu ? (b - pb) * 1e-9 : 0;
        pb = b;
        pr = r;
        auto tasks = read_tasks();
        double tot = 0, main_s = 0, top_s = 0;
        std::string top;
        std::vector<std::pair<std::string, double>> deltas;
        for (auto& ts : tasks) {
            u64 prev = 0;
            for (auto& p : ptasks) if (p.tid == ts.tid) { prev = p.ticks; break; }
            const double s = (double)(ts.ticks - prev) / hz;
            tot += s;
            if (ts.tid == getpid()) main_s = s;
            if (s > top_s && ts.tid != getpid()) { top_s = s; top = ts.name; }
            deltas.push_back({ts.name, s});
        }
        ptasks = std::move(tasks);
        const uint32_t fr = B.frames_done.load();
        const double fps = (fr - pframes) / dt;
        const uint32_t dframes = fr - pframes;
        pframes = fr;
        const u64 calls = B.au_calls.load(), under = B.au_underruns.load(), underb = B.au_under_bytes.load();
        const u64 mixmax = B.au_mix_max_ns.exchange(0), gapmax = B.au_gap_max_ns.exchange(0);
        const double temp = read_temp_c();
        const bool inw = B.win_start && t > B.win_start && t <= B.win_end + 500000000ull;
        if (inw) {
            std::lock_guard<std::mutex> lk(B.sum_mu);
            B.win_wall_s += dt;
            B.gpu_render_s += rb;
            B.gpu_bin_s += bb;
            B.win_jobs_render += dj.render;
            B.win_jobs_bin += dj.bin;
            B.win_jobs_tfu += dj.tfu;
            B.win_jobs_clean += dj.clean;
            if (B.temp_start < 0) B.temp_start = temp;
            B.temp_end = temp;
            B.temp_max = std::max(B.temp_max, temp);
            B.au_win_calls += calls - pcalls;
            B.au_win_under += under - punder;
            B.au_win_under_bytes += underb - punderb;
            B.au_win_mix_max = std::max(B.au_win_mix_max, mixmax);
            B.au_win_gap_max = std::max(B.au_win_gap_max, gapmax);
            for (auto& [nm, s] : deltas) {
                bool found = false;
                for (auto& tc : B.thread_cpu) if (tc.name == nm) { tc.sec += s; found = true; break; }
                if (!found) B.thread_cpu.push_back({nm, s});
            }
        }
        fprintf(B.sec, "%.1f,%d,%.2f,%.1f,%.1f,%.2f,%.1f,%.1f,%s,%.1f,%.1f,%ld,%" PRIu64 ",%.2f,%" PRIu64 ",%" PRIu64 "\n",
                B.t0 ? (t - B.t0) * 1e-9 : 0.0, inw ? 1 : 0, fps, 100 * rb / dt, 100 * bb / dt,
                dframes ? 1000.0 * rb / dframes : 0.0, 100 * tot / dt, 100 * main_s / dt, top.c_str(),
                100 * top_s / dt, temp, read_arm_mhz(), under - punder, mixmax * 1e-6, dj.render, dj.tfu);
        fflush(B.sec);
        pcalls = calls;
        punder = under;
        punderb = underb;
    }
}

void load_input(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "[bench] cannot open input script %s\n", path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned from, to, btn;
        int sx, sy;
        if (sscanf(line, "%u %u %x %d %d", &from, &to, &btn, &sx, &sy) == 5)
            B.input.push_back({from, to, (uint16_t)btn, (int8_t)sx, (int8_t)sy}), B.input_end = std::max(B.input_end, (uint32_t)to);
    }
    fclose(f);
    B.input_on = true;
    fprintf(stderr, "[bench] input script: %zu ranges\n", B.input.size());
}

void record_flush(uint32_t to) {
    if (B.rec_btn || B.rec_sx || B.rec_sy)
        fprintf(B.rec, "%u %u %04x %d %d\n", B.rec_from, to, B.rec_btn, B.rec_sx, B.rec_sy);
    fflush(B.rec);
}

void finish() {
    if (!B.on) return;
    if (B.rec) record_flush(B.pad_reads), fclose(B.rec), B.rec = nullptr;
    B.stop = true;
    if (B.sampler.joinable()) B.sampler.join();
    write_results();
    if (B.sec) fclose(B.sec), B.sec = nullptr;
}

struct Init {
    Init() {
        const char* p = getenv("ACNATIVE_BENCH");
        if (!p || !*p) return;
        B.on = true;
        B.prefix = p;
        B.warmup_s = env_d("ACNATIVE_BENCH_WARMUP", 20);
        B.secs = env_d("ACNATIVE_BENCH_SECS", 45);
        B.fps = env_d("ACNATIVE_BENCH_FPS", 60);
        B.frames.resize(200000);
        if (const char* in = getenv("ACNATIVE_BENCH_INPUT"); in && *in) load_input(in);
        if (const char* rf = getenv("ACNATIVE_BENCH_RECORD"); rf && *rf) {
            B.rec = fopen(rf, "w");
            if (B.rec) fprintf(B.rec, "# recorded pad 0 (PADRead counts): <from> <to> <buttons hex> <stickX> <stickY>\n");
            else fprintf(stderr, "[bench] cannot write input record %s\n", rf);
        }
        if (const char* sf = getenv("ACNATIVE_BENCH_SHOT_FRAMES"); sf && *sf) {
            for (char* e = nullptr;; sf = e) {
                const unsigned long v = strtoul(sf, &e, 10);
                if (e == sf) break;
                B.shot_frames.push_back((uint32_t)v);
            }
            std::sort(B.shot_frames.begin(), B.shot_frames.end());
            if (const char* c = getenv("ACNATIVE_BENCH_SHOT_CMD")) B.shot_cmd = c;
        }
        B.sec = fopen((B.prefix + ".sec.csv").c_str(), "w");
        if (!B.sec) {
            fprintf(stderr, "[bench] cannot write %s.sec.csv, bench disabled\n", p);
            B.on = false;
            return;
        }
        B.sampler = std::thread(sampler_main);
        atexit(finish);
        fprintf(stderr, "[bench] on: prefix=%s warmup=%.0fs window=%.0fs target=%.0ffps\n", p, B.warmup_s, B.secs,
                B.fps);
    }
} s_init;

void SDLCALL audio_trampoline(void* userdata, SDL_AudioStream* stream, int additional, int total) {
    const u64 t0 = now_ns();
    if (B.au_last) atomic_max(B.au_gap_max_ns, t0 - B.au_last);
    B.au_last = t0;
    B.audio_cb(userdata, stream, additional, total);
    const u64 dt = now_ns() - t0;
    B.au_calls.fetch_add(1, std::memory_order_relaxed);
    B.au_mix_ns.fetch_add(dt, std::memory_order_relaxed);
    atomic_max(B.au_mix_max_ns, dt);
    const int avail = SDL_GetAudioStreamAvailable(stream);
    if (total > 0 && avail < total) {
        B.au_underruns.fetch_add(1, std::memory_order_relaxed);
        B.au_under_bytes.fetch_add((u64)(total - avail), std::memory_order_relaxed);
    }
}

}  // namespace

extern "C" {

bool __wrap_ac_aurora_begin_frame(void) {
    if (!B.on) return __real_ac_aurora_begin_frame();
    const u64 enter = now_ns();
    const bool ok = __real_ac_aurora_begin_frame();
    if (!ok) return ok;
    const u64 exit_ = now_ns();
    if (!B.t0) {
        B.t0 = enter;
        B.win_start = enter + (u64)(B.warmup_s * 1e9);
        B.win_end = B.secs > 0 ? B.win_start + (u64)(B.secs * 1e9) : ~0ull;
    }
    const uint32_t n = B.frames_done.load(std::memory_order_relaxed);
    if (B.begin_enter && n < B.frames.size()) {
        FrameRec& r = B.frames[n];
        r.t = B.begin_enter - B.t0;
        r.frame = (uint32_t)(enter - B.begin_enter);
        r.acq = (uint32_t)(B.begin_exit - B.begin_enter);
        r.game = B.end_enter > B.begin_exit ? (uint32_t)(B.end_enter - B.begin_exit) : 0;
        r.submit = (uint32_t)B.submit_ns;
        r.limit = (uint32_t)B.limit_ns;
        B.frames_done.store(n + 1, std::memory_order_release);
    }
    B.begin_enter = enter;
    B.begin_exit = exit_;
    if (!B.quit_sent && enter >= B.win_end) {
        B.quit_sent = true;
        fprintf(stderr, "[bench] window done, quitting\n");
        finish();
        g_pc_running = 0;
    }
    return ok;
}

void __wrap_aurora_end_frame(void) {
    if (!B.on) return __real_aurora_end_frame();
    const u64 t = now_ns();
    __real_aurora_end_frame();
    B.submit_ns = now_ns() - t;
}

void __wrap_ac_aurora_end_frame(void) {
    if (!B.on) return rpi4_pacing_end_frame();
    B.end_enter = now_ns();
    B.submit_ns = 0;
    rpi4_pacing_end_frame();
    // Frame-locked screenshot: the input script is per PADRead, so the same count is the same game frame in every
    // run. The game thread stops until the frame just presented is on scanout (no newer present can replace it).
    if (B.next_shot < B.shot_frames.size() && B.input_on && B.pad_reads >= B.shot_frames[B.next_shot] &&
        !B.shot_cmd.empty()) {
        const uint32_t f = B.shot_frames[B.next_shot++];
        usleep(150000);
        const std::string cmd = B.shot_cmd + " '" + B.prefix + ".f" + std::to_string(f) + ".ppm' >/dev/null 2>&1";
        if (system(cmd.c_str()) != 0) fprintf(stderr, "[bench] shot at frame %u failed\n", f);
        B.end_enter = now_ns();  // keep the pause out of this frame's limiter time
    }
    // limiter = whole end_frame minus the Dawn submit/present part (read by the next begin)
    const u64 total = now_ns() - B.end_enter;
    B.limit_ns = total > B.submit_ns ? total - B.submit_ns : 0;
}

SDL_AudioStream* __wrap_SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec* spec,
                                                  SDL_AudioStreamCallback callback, void* userdata) {
    if (!B.on || !callback) return __real_SDL_OpenAudioDeviceStream(devid, spec, callback, userdata);
    B.audio_cb = callback;
    return __real_SDL_OpenAudioDeviceStream(devid, spec, audio_trampoline, userdata);
}

uint32_t __wrap_PADRead(BenchPADStatus* status) {
    const uint32_t r = __real_PADRead(status);
    if ((!B.input_on && !B.rec) || !status) return r;
    const uint32_t f = B.pad_reads++;
    BenchPADStatus& p = status[0];
    // With both INPUT and RECORD, the script drives the pad up to its last range, then the physical pad takes over:
    // a scene played by hand then starts from the exact state a replay of the same script reaches.
    if (B.input_on && (f < B.input_end || !B.rec)) {
        p.button = 0;
        p.stickX = p.stickY = p.substickX = p.substickY = 0;
        p.triggerLeft = p.triggerRight = p.analogA = p.analogB = 0;
        p.extButton = 0;
        p.err = 0;
        for (const InputRange& in : B.input) {
            if (f >= in.from && f < in.to) {
                p.button = in.buttons;
                p.stickX = in.sx;
                p.stickY = in.sy;
                break;
            }
        }
    }
    if (B.rec && (p.button != B.rec_btn || p.stickX != B.rec_sx || p.stickY != B.rec_sy)) {
        record_flush(f);
        B.rec_from = f;
        B.rec_btn = p.button;
        B.rec_sx = p.stickX;
        B.rec_sy = p.stickY;
    }
    return r;
}

}  // extern "C"
