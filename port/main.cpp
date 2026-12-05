/* Derived from ps3recomp templates/project (MIT, see LICENSE.ps3recomp). */
/*
 * ps3recomp game project -- entry point template.
 *
 * This is the runner. It boots a lifted title through the toolkit's PPU
 * scaffold: allocate the flat guest VM, load the PPU ELF named on the command
 * line, register the lifted function table and the HLE NID handlers, start a
 * frame clock, and dispatch the entry OPD.
 *
 * The scaffold does the work; nothing below reimplements it. ppu_load_elf,
 * ppu_recomp_register, ppu_hle_init, ppu_sysprx_register, ppu_fs_register,
 * lv2_init_syscalls and ppu_run all come from the toolkit, compiled into this
 * project from PS3RECOMP_DIR (see CMakeLists.txt). What is left here is the
 * part a port owns: which backend to present through, how the frame clock is
 * paced, and whatever diagnostics the title turns out to need.
 *
 * runtime/ppu/tests/boot_main.cpp in the toolkit is the same boot in its
 * fully-instrumented form -- crash filter, hang watchdog, guest-PC sampling
 * profiler. Read it when a boot goes wrong; copy from it what the title
 * needs. It is deliberately not what a fresh project starts with.
 *
 * The one part that IS duplicated from it is the frame clock below, because a
 * port is expected to change its pacing and a shared one would be the wrong
 * shape for that. It was copied faithfully, comments and all. If a pacing bug
 * is fixed in one of the two, look at the other.
 *
 * This builds on Windows, macOS and Linux. CI builds and runs it against the
 * boot smoke title on the last two, and compile-checks it against clang-cl on
 * the first (tools/check_ppu_scaffold.py).
 */

/* The lifter's generated header, which declares ppu_context and the function
 * table. It comes first: everything below is written against that struct. */
#include "diag/diag.h"
#include <ctime>   /* the start-up watch's report name */
#include "diag/game_log.h"
#include "ps3emu/guest_pause.h"
#include "ps3emu/osd.h"   /* M10.4: the save-data screen ends the logos' speed-up */   /* M10.1: the host frame limiter */   /* M9: the log's levels, session record, tagged events, size cap */
#include "ps3emu/census.h"   /* M6: the SPU machinery's use, reported at exit */
extern "C" void spu_coh_forbid(const char* why);   /* spu_coherency.c: M6, the release without the store test */
#include "native/bullet_cd_task.h"
#include "native/water_task.h"
extern "C" void dev_waver_init(void);   /* phys_hooks.cpp */
#include "native/waver_game.h"
extern "C" void dotheroes_ui_assets_init(void); /* ui_assets.cpp */
namespace prompts { void start(const char* elf); void set_choice(const char* v); }   /* prompts.cpp (M11.2g) */
extern "C" void dotheroes_audio_hooks_init(void); /* audio_hooks.cpp */
extern "C" void dotheroes_paircache_init(void);   /* pair_cache.cpp: DOTHEROES_NATIVE_PAIRCACHE */
extern "C" void dotheroes_sweep_init(void);       /* axis_sweep.cpp: DOTHEROES_NATIVE_SWEEP */
extern "C" void dotheroes_interp_init(void);      /* debris_interp.cpp: DOTHEROES_DEBRIS_INTERP */
#include "native/memtest.h"
#include "ps3emu/ps3_strict.h"
#include "ps3emu/ps3_ftrace.h"
#include "ppu_recomp.h"

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <string>
#include <mutex>
#include <thread>

#ifndef _WIN32
#include <sys/mman.h>   /* mmap: the guest arena, see alloc_guest_vm */
#include <signal.h>
#include <unistd.h>
#endif
#ifdef __linux__   /* the write watch (linux_write_watch_init) */
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>   /* the main thread's run loop, see run_guest */
#include <pthread.h>
#endif

#ifdef _WIN32
/* timeBeginPeriod: <windows.h> arrives with WIN32_LEAN_AND_MEAN set, which
 * excludes the multimedia timer API, so it is asked for by name -- and after
 * windows.h, since timeapi.h uses UINT. No shim exists off Windows because
 * there is nothing to shim: the 15.6 ms default timer granularity this works
 * around is a Windows problem. */
#include <timeapi.h>
/* DOTHEROES_FPS=display: the display's exact refresh period, from the desktop
 * compositor (dwmapi, loaded when asked for: see display_frame_ms). */
#include <dwmapi.h>
#endif

/* ---------------------------------------------------------------------------
 * What the scaffold gives this file
 * -----------------------------------------------------------------------*/
extern "C" {
uint32_t ppu_load_elf(const char* path);      /* ELF -> guest RAM, returns entry OPD */
void     ppu_recomp_register(void);           /* generated: lifted table -> address map */
void     ppu_hle_init(void);                  /* firmware import NID -> HLE handler */
void     ppu_sysprx_register(void);           /* boot-critical CRT (sys_initialize_tls, ...) */
void     ppu_fs_register(void);               /* cellFs over the real game directory */
void     lv2_init_syscalls(void);             /* the lv2 syscall table */
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);

/* This project's own: load whatever real system PRX modules the title needs
 * into guest RAM and register their exports. stubs.cpp has the empty version
 * a game with no lifted PRX wants. */
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;              /* host dir the PS3 mount points map into */
void     ps3_host_quit(const char* why);      /* cellSysutil.c: REQUEST_EXITGAME, then exit 0 */
void     cellGame_init_from_paramsfo(const char* sfo_path);   /* cellGame.c: title id, category, version */

/* sys_ppu_thread.c: the main thread's stack, as sys_ppu_thread_get_stack_information
 * reports it. Left at 0 it names VM_STACK_BASE, the first created thread's stack. */
extern uint32_t g_ppu_main_stack_addr;
extern uint32_t g_ppu_main_stack_size;

/* The status the guest handed to sys_process_exit. A title that exits that way
 * never returns through ppu_run, so this is only read on the path where the
 * entry function unwound instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;
extern void  (*g_ps3_exit_hook)(int code);   /* sysPrxForUser.c: the runtime's ends call it, then exit() */
void           ps3_exit(int code);

/* runtime/spu: the SPU interpreter's entry, or in a build without it
 * (PS3RECOMP_SPU_INTERPRETER=0) its stand-in that stops the program. */
extern "C" uint32_t spu_interp_run(void* ctx, uint32_t start_lsa);

/* Host-provided symbols the runtime and the HLE libraries link against. */
uint8_t* vm_base = nullptr;
int vm_write_watch = 0;                       /* the guest space has the OS's write watch (R5) */
extern uint32_t ppu_vm_size;                  /* ppu_loader.cpp: the OOB guard */

/* Guest-callback dispatch. g_ps3_guest_caller is the hook the HLE runtime
 * calls back into recompiled code through -- cellSysutil events and the GCM
 * vblank/flip handlers. ppu_guest_call does the OPD -> dispatch. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

/* The GCM half of the frame clock. */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
unsigned cellGcm_flip_request_count(void);
void     cellGcm_set_flip_immediate(int on);   /* benchmarks: a flip completes once executed */
}

/* ---------------------------------------------------------------------------
 * RSX present backend
 * -----------------------------------------------------------------------*/
/* Vulkan when the runtime is built with it (PS3RECOMP_RSX_VULKAN), else D3D12
 * on Windows, Metal on Apple, and the null backend's headless software path
 * anywhere else -- the same selection runtime/host/host_posix.c and the
 * toolkit's boot harness make. All three expose the same three entry points,
 * so the frame clock below is backend-agnostic. */
#if defined(PS3RECOMP_RSX_VULKAN)
/* Vulkan, the renderer this port ships on Windows and Linux. Offscreen with a
 * readback per present; PS3RECOMP_VK_WINDOW=1 shows it in a window,
 * PS3RECOMP_VK_DUMP=<file> writes each presented frame (rsx_vulkan_backend.h). */
extern "C" int  rsx_vulkan_backend_init(uint32_t w, uint32_t h, const char* title);
/* beta.7 HDR (H1): the window's output (rsx_vulkan_backend.h); weak: a runtime without it stays SDR */
extern "C" void rsx_vulkan_backend_request_hdr(int mode, float paper_nits, float peak_nits, float min_nits)
    __attribute__((weak));
/* beta.7: automatic Windows HDR's watchdog (ps3recomp 0189, rsx_hdr_switch_win.c); weak: a runtime without it */
extern "C" int rsx_vulkan_backend_hdr_watch(int argc, char** argv) __attribute__((weak));
extern "C" void rsx_vulkan_backend_present(void);
extern "C" void rsx_vulkan_backend_present_begin(void);
extern "C" void rsx_vulkan_backend_present_finish(void);
extern "C" int  rsx_vulkan_backend_pump_messages(void);
extern "C" int  rsx_vulkan_backend_window_rect(int out[5]);   /* M10.1: the window's place, kept for next time */
extern "C" const char* rsx_vk_init_stage(void);   /* M11.4 (W-2): where the backend's start is, for the start-up watch */
#  define rsx_backend_init    rsx_vulkan_backend_init
#  define rsx_backend_present rsx_vulkan_backend_present
#  define rsx_backend_pump    rsx_vulkan_backend_pump_messages
#  define RSX_BACKEND_NAME    "Vulkan"
#elif defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define RSX_BACKEND_NAME    "D3D12"
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define RSX_BACKEND_NAME    "Metal"
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define RSX_BACKEND_NAME    "null (headless software)"
#endif

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
/* The flat VM must span every region the PS3 memory map uses, not just the
 * game image: sys_ppu_thread_create puts thread stacks at 0xD0000000, so a
 * smaller arena makes every spawned thread's stack access out of bounds. */
#define VM_SIZE       0x100010000ull   /* the full 32-bit guest space + a 64K guard */
#define STACK_TOP     0x0FF00000u      /* main-thread stack, below the 0x10000000 segment */
#define STACK_SIZE    0x00100000u      /* what the main thread is told it has */
#define WINDOW_WIDTH  1280
#define WINDOW_HEIGHT 720

/* ---------------------------------------------------------------------------
 * Frame clock
 * -----------------------------------------------------------------------*/
/* On real hardware the RSX raises a vblank interrupt about 60 times a second
 * and that is what drives the game's frame loop. With no RSX it is synthesized
 * here: a host thread calls cellGcmTickVBlank/TickFlip, which invoke the
 * handlers the guest registered, and drains the GCM FIFO. Without this the
 * title initialises, registers its handlers and then waits forever.
 *
 * The ticks are driven off real elapsed time rather than off how long present()
 * took. A hidden or occluded window makes present block hard, and pacing the
 * ticks behind it paces the whole game behind it. */
static volatile LONG g_frames_presented = 0;

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished. The presents made before the guest's first flip, so
 * a fresh window is not left blank through a long boot, carry no guest frame
 * and are deliberately not counted. */
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

#if defined(PS3RECOMP_RSX_VULKAN)
/* A guest frame's present in two halves (rsx_vulkan_backend.h): this thread,
 * the FIFO walker, only records and submits the copy out of the flipped
 * surface; waiting for it, the readback, the frame dump and the window go to
 * present_finisher, so the walker drains the next frame meanwhile. Waiting
 * here put the whole frame's GPU time on the walker, the critical path
 * between the guest's flip and its next one (DIAG_PROF: 42% of the walker's
 * time). The backend's present mutex keeps one present in flight: the next
 * _present_begin completes a previous one the finisher has not reached. */
static std::mutex              s_pf_mu;
static std::condition_variable s_pf_cv;
static unsigned                s_pf_begun;
static std::once_flag          s_pf_started;   /* one present thread, whoever begins first */

static void present_finisher(void)
{
    SetThreadDescription(GetCurrentThread(), L"present");
    unsigned done = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(s_pf_mu);
            s_pf_cv.wait(lk, [&] { return s_pf_begun != done; });
            done = s_pf_begun;
        }
        rsx_vulkan_backend_present_finish();
    }
}

static void present_frame(void)
{
    /* PS3RECOMP_VK_SYNC_PRESENT=1: the whole present on this thread, as
     * before (A/B comparisons). */
    static const bool sync = [] { const char* e = getenv("PS3RECOMP_VK_SYNC_PRESENT"); return e && *e == '1'; }();
    if (sync) { rsx_backend_present(); return; }
    std::call_once(s_pf_started, [] { std::thread(present_finisher).detach(); });
    rsx_vulkan_backend_present_begin();
    { std::lock_guard<std::mutex> lk(s_pf_mu); s_pf_begun++; }
    s_pf_cv.notify_one();
}
#else
static void present_frame(void) { rsx_backend_present(); }
#endif

/* R6's native present (port/native/render, DOTHEROES_R6_PRESENT=1): the
 * native renderer presents the frames from the flip the recorder took them
 * over at; the walker's present of those does not run. */
extern "C" { int g_dotheroes_native_present = 0; }
#if defined(PS3RECOMP_RSX_VULKAN)
extern "C" void rsx_vk_bridge_flush(void);
#endif

#if defined(PS3RECOMP_RSX_VULKAN)
/* The native renderer's present begun (rsx_vk_bridge_present_submit): its
 * window present on the present thread, as the walker's are. */
extern "C" void dotheroes_present_finish_async(void)
{
    std::call_once(s_pf_started, [] { std::thread(present_finisher).detach(); });
    { std::lock_guard<std::mutex> lk(s_pf_mu); s_pf_begun++; }
    s_pf_cv.notify_one();
}
#endif

#ifndef DOTHEROES_NATIVE_RELEASE
static void present_guest_frame(void)
{
    if (!g_dotheroes_native_present) present_frame();
#if defined(PS3RECOMP_RSX_VULKAN)
    /* The engine's own present submitted whatever the engine had recorded
     * each frame, and the signals the native side waits on with it; with the
     * native present that is the flip's job (R6). */
    else rsx_vk_bridge_flush();
#endif
    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
}
#endif

/* The 60 Hz vblank, on a clock of its own. The game paces every frame by the
 * vblank count (func_00029BD8 waits for it to move), so it has to move evenly.
 * Ticked from the walker's loop it did not: GetTickCount64 advances in ~16 ms
 * steps on Windows, and a drain or a present that ran long held the tick back
 * until it fired twice to catch up, so frames came out ~33 ms and ~0 ms in
 * turn (about 7% of them in gameplay). A monotonic clock, a sleep to within a
 * millisecond of each deadline and a yield for the rest keep every tick
 * within a fraction of a millisecond of its slot, whatever the walker does.
 * DIAG_VBLANK_MS=<ms> sets another period, for frame-rate tests only (25: the
 * game's own two-vblank wait gives 20 fps; tests/scripts/speed.drive). It takes
 * fractions (6.944: 144 Hz). The frame rate follows it even with
 * DOTHEROES_FPS=0: the game still waits for each flip, which completes on a
 * tick of this clock. DIAG_VBLANK_SCHEDULE=<ms>:<s>[,<ms>:<s>...] changes the
 * period as the game runs, each for so many seconds, round and round (frame
 * rate changes in play, for tests: 33.33:6,6.944:6 with DOTHEROES_FPS=60
 * alternates 30 and 144 fps).
 *
 * DOTHEROES_FPS=display: the clock at a whole number of the display's
 * refreshes, so every frame is shown for the same number of them. At 60 Hz
 * the game's 60 fps frames do not divide a 144 Hz display's refresh: with
 * the window presented in FIFO order each is held for 2 or 3 refreshes in
 * turn (13.9 / 20.8 ms), uneven motion whatever the frame times. Here the
 * period is the fewest refreshes that make it at most 90 fps (144 Hz: 2, 72
 * fps; 120: 2, 60; 60: 1; 165: 2, 82.5; 240: 3, 80), one fewer if that would
 * fall under 58 fps (100 Hz: 100). The game's logic steps by measured time,
 * so a rate other than 60 does not change its speed (game_patches.cpp). */
#ifndef _WIN32
/* Elsewhere than Windows (M11.4) the display's refresh comes from SDL, which owns the window: the primary display's
 * current mode (as Windows' EnumDisplaySettings(NULL) and DWM give the primary's), read once on the main thread
 * before the window opens (probe_display_refresh, from apply_pc_settings) -- SDL's video is the main thread's -- and
 * only when the game will show a window: offscreen there is no display to ask (and a test may not reach one), so
 * 60 Hz. SDL's refresh is whole hertz (59.94 reads 59 or 60), as Windows' display-mode fallback. Read only: the
 * display's mode is never changed. */
static void startup_watch_begin(void);   /* the graphics' start watched: below, with the frame clock */
static double s_display_refresh_ms = 0.0;
extern "C" int rsx_vk_display_refresh_hz(void);   /* the Vulkan backend's, which owns SDL (ps3recomp 0172) */

static void probe_display_refresh(void)
{
    const char* w = getenv("PS3RECOMP_VK_WINDOW");
    if (w && *w == '0') return;
    startup_watch_begin();   /* the window system can stall here first (SDL's video, opened on the main thread) */
    const int hz = rsx_vk_display_refresh_hz();
    if (hz > 1) s_display_refresh_ms = 1000.0 / hz;
}
#endif

static double display_frame_ms(void)
{
    double refresh_ms = 0.0;
#ifndef _WIN32
    refresh_ms = s_display_refresh_ms;
#else
    /* The compositor's refresh period in QPC ticks: exact (143.98 Hz, not the
     * display mode's whole 143 or 144, which would slip a refresh every few
     * seconds against it). */
    typedef HRESULT(WINAPI * timing_fn)(HWND, DWM_TIMING_INFO*);
    if (HMODULE dwm = LoadLibraryA("dwmapi.dll")) {
        if (timing_fn get = (timing_fn)(void*)GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) {
            DWM_TIMING_INFO ti = {};
            ti.cbSize = sizeof ti;
            LARGE_INTEGER f;
            if (get(NULL, &ti) == S_OK && ti.qpcRefreshPeriod && QueryPerformanceFrequency(&f))
                refresh_ms = (double)ti.qpcRefreshPeriod * 1000.0 / (double)f.QuadPart;
        }
    }
    if (refresh_ms <= 0.0) {   /* the display mode's whole hertz, failing that */
        DEVMODEW dm = {};
        dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
            refresh_ms = 1000.0 / (double)dm.dmDisplayFrequency;
    }
#endif
    if (refresh_ms < 2.0 || refresh_ms > 50.0) {
        fprintf(stderr, "[port] vblank: the display's refresh not known; 60 Hz\n");
        return 1000.0 / 60.0;
    }
    int k = 1;
    while (refresh_ms * k < 1000.0 / 90.0) k++;
    if (k > 1 && refresh_ms * k > 1000.0 / 58.0) k--;
    fprintf(stderr, "[port] vblank: the display at %.3f Hz, a frame every %d refresh%s: %.2f fps\n",
            1000.0 / refresh_ms, k, k == 1 ? "" : "es", 1000.0 / (refresh_ms * k));
    return refresh_ms * k;
}

/* PS3_FTRACE kind 18's a: the logical processor this thread is on | 0x100. */
static inline uint32_t ft_cpu(void)
{
#ifdef _WIN32
    return GetCurrentProcessorNumber() | 0x100;
#else
    return 0;
#endif
}

static void vblank_clock(void)
{
    SetThreadDescription(GetCurrentThread(), L"vblank");
    using clock = std::chrono::steady_clock;
    const char* e = getenv("DIAG_VBLANK_MS");
    const char* fps = getenv("DOTHEROES_FPS");
    const double ms = e ? atof(e) : fps && !strcmp(fps, "display") ? display_frame_ms() : 0.0;
    const auto period = std::chrono::duration_cast<clock::duration>(
        std::chrono::duration<double, std::milli>(ms > 0.0 ? ms : 1000.0 / 60.0));
    auto next = clock::now() + period;
    unsigned ticks = 0;
    /* DIAG_VBLANK_SCHEDULE */
    struct { double ms, secs; } sched[16];
    int nsched = 0, cur = 0;
    if (const char* s = getenv("DIAG_VBLANK_SCHEDULE")) {
        while (*s && nsched < 16) {
            char* end;
            const double a = strtod(s, &end);
            if (end == s || *end != ':') break;
            const double b = strtod(end + 1, &end);
            if (a > 0.5 && b > 0.0) sched[nsched++] = { a, b };
            s = *end == ',' ? end + 1 : end;
            if (end == s && *s) break;
        }
    }
    auto period_now = period;
    auto sched_until = clock::now();
    for (;;) {
        if (nsched && clock::now() >= sched_until) {
            period_now = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(sched[cur].ms));
            sched_until = clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(sched[cur].secs));
            fprintf(stderr, "[port] vblank schedule: %.3f ms (%.1f Hz) for %.1f s\n", sched[cur].ms, 1000.0 / sched[cur].ms, sched[cur].secs);
            cur = (cur + 1) % nsched;
        }
        for (auto now = clock::now(); now < next; now = clock::now()) {
            if (next - now > std::chrono::milliseconds(2))
                std::this_thread::sleep_for(next - now - std::chrono::milliseconds(1));
            else
                std::this_thread::yield();
        }
        cellGcmTickVBlank();
        cellGcmTickFlip();
        /* PS3_FTRACE: every 16th tick, where this thread ran (kind 18, who 4) */
        if (!(++ticks & 15) && PS3_FT_ON()) {
            const uint64_t t = ps3_ft_now();
            ps3_ft_span(PS3_FT_WALKER, 4, ft_cpu(), 0, t, t);
        }
        next += period_now;
        if (clock::now() - next > period_now * 240) next = clock::now() + period_now;   /* far behind: resync */
    }
}

/* PS3_FTRACE: the walker thread's time outside its drain passes (kind 18:
 * who 1 a guest frame's present begun, 2 the window pump, 3 the sleep; a =
 * the logical processor it ran on at the span's end | 0x100). who 4 is the
 * vblank clock's thread (vblank_clock). Where the two ran tells whether one
 * of them shares the PPU main thread's core (kind 26). */
static inline uint64_t ft_now_if_on(void) { return PS3_FT_ON() ? ps3_ft_now() : 0; }
static inline void ft_walker(uint32_t what, uint64_t t0)
{
    if (t0) ps3_ft_span(PS3_FT_WALKER, what, ft_cpu(), 0, t0, ps3_ft_now());
}

/* M11.4: the graphics' start watched. Opening the window and the Vulkan device takes a second or two; when the window
 * system or the GPU driver never answers (a stalled XWayland did: SDL waited in XIfEvent for its window's map), the
 * thread starting them can't be interrupted -- so after DOTHEROES_STARTUP_TIMEOUT_S the game says why and where in
 * its log and in logs/crash/startup-<time>.txt (a developer build also dumps every thread), and ends with status 70,
 * which CubicHeroes --play passes on and the launcher explains, instead of hanging with no window and no word.
 * Release builds too: their diag watchdog is the developer build's only.
 * The owner's decision (the Windows review's W-2): Linux 30 s; Windows 120 s -- a healthy start can be slow there (the
 * first device after a driver update, an antivirus scanning the pipeline cache, a capture tool's layers) and the
 * stalled window system the watch is for doesn't exist -- and on Windows never while a debugger is attached (a start
 * stopped in a debugger is no hang). 0 turns it off. It covers the window and the backend's start only: it stops at
 * the graphics' success, before the renderer's shader warm-up, and `--prepare` never arms it. */
#define DOTHEROES_EXIT_STARTUP 70
#ifdef _WIN32
#  define DOTHEROES_STARTUP_DEFAULT_S 120
#else
#  define DOTHEROES_STARTUP_DEFAULT_S 30
#endif
static std::atomic<int> s_graphics_started{ 0 };
static std::atomic<const char*> s_startup_stage{ "the window system (SDL's video, opened on the main thread)" };
static std::chrono::steady_clock::time_point s_startup_t0;
static void startup_watch(void);
/* the watch starts once, before the first thing that asks the window system (the display's refresh, on the main
 * thread; else the backend's own start) */
static void startup_watch_begin(void)
{
    static std::once_flag once;
    std::call_once(once, [] {
        s_startup_t0 = std::chrono::steady_clock::now();
        std::thread(startup_watch).detach();
    });
}

static int startup_timeout_s(void)
{
    const char* e = getenv("DOTHEROES_STARTUP_TIMEOUT_S");
    return e && *e ? atoi(e) : DOTHEROES_STARTUP_DEFAULT_S;
}

/* where the start is: the host's own step, or inside the backend's start its own stage (rsx_vk_init_stage) */
static void startup_stage(char* out, size_t n)
{
    const char* host = s_startup_stage.load();
#if defined(PS3RECOMP_RSX_VULKAN)
    if (!strcmp(host, "the graphics backend")) {
        snprintf(out, n, "the graphics backend: %s", rsx_vk_init_stage());
        return;
    }
#endif
    snprintf(out, n, "%s", host);
}

static void startup_watch(void)
{
    const int secs = startup_timeout_s();
    if (secs <= 0) {
        dh_log(DH_LOG_INFO, "startup", "the start-up watch is off (DOTHEROES_STARTUP_TIMEOUT_S=0)");
        return;
    }
#ifdef _WIN32
    bool told = false;
#endif
    for (;;) {
        if (s_graphics_started.load()) return;
        const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_startup_t0).count();
        if (el >= secs) {
#ifdef _WIN32
            if (IsDebuggerPresent()) {   /* stopped in a debugger: wait for as long as the start takes */
                if (!told) {
                    char stage[200];
                    startup_stage(stage, sizeof stage);
                    dh_log(DH_LOG_INFO, "startup", "a debugger is attached: the graphics' start (at %s) is not ended "
                           "after %d s", stage, secs);
                    told = true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
#endif
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (s_graphics_started.load()) return;
    const char* drv = getenv("SDL_VIDEODRIVER");
    char stage[200];
    startup_stage(stage, sizeof stage);
    char why[600];
    snprintf(why, sizeof why, "the graphics did not finish starting in %d s, stalled at %s: the window system or the "
             "GPU driver did not answer (SDL video driver: %s). Ending with status %d instead of waiting with no window.",
             secs, stage, drv && *drv ? drv : "SDL's choice", DOTHEROES_EXIT_STARTUP);
    dh_log(DH_LOG_ERROR, "startup", "%s", why);
    diag_dump_all_threads("startup: the graphics' start did not finish");   /* a developer build's report */
    if (const char* dir = getenv("DIAG_CRASH_DIR"); dir && *dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/startup-%lld.txt", dir, (long long)time(nullptr));
        if (FILE* f = fopen(path, "w")) {
            fprintf(f, "Cubic.Heroes: %s\n", why);
            fclose(f);
        }
    }
    fflush(stdout);
    fflush(stderr);
    _exit(DOTHEROES_EXIT_STARTUP);   /* the stuck thread can't be joined: nothing else can be waited for either */
}

static DWORD WINAPI frame_clock(LPVOID)
{
    /* The RSX side: the FIFO walker and the present. The vblank ticks on its
     * own thread (vblank_clock). */
    SetThreadDescription(GetCurrentThread(), L"rsx frame clock");
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "ps3recomp";

    startup_watch_begin();
    /* DOTHEROES_STARTUP_TEST_STALL_S: a test's stall inside the watched start (tests/startup_watch_check.py) */
    if (const char* st = getenv("DOTHEROES_STARTUP_TEST_STALL_S"); st && atoi(st) > 0) {
        s_startup_stage.store("a test's stall (DOTHEROES_STARTUP_TEST_STALL_S)");
        std::this_thread::sleep_for(std::chrono::seconds(atoi(st)));
    }
    s_startup_stage.store("the graphics backend");
    int rsx_ok = (rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, title) == 0);
    s_graphics_started.store(1);
    s_startup_stage.store("started");
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME,
            rsx_ok ? "OK -- window open" : "FAILED");
    dh_log(DH_LOG_INFO, "startup", "the graphics started in %.2f s (the start-up watch: %d s)",
           std::chrono::duration<double>(std::chrono::steady_clock::now() - s_startup_t0).count(), startup_timeout_s());
    std::thread(vblank_clock).detach();

    unsigned  last_flip = 0;

    /* R7 (docs/NATIVE_R7.md, DOTHEROES_R7=1): no FIFO walker. Every
     * command-writing call is the native renderer's at its entry, the ring
     * stays empty, and the native renderer presents and completes the flips
     * (cellGcm_native_flip_executed). This thread only keeps the window: its
     * message pump (the pads' SDL keyboard state comes from it), and a blank
     * present until the first flip. */
    {
#ifdef DOTHEROES_NATIVE_RELEASE
        const bool r7_on = true;   /* the release has no walker to run */
#else
        const char* r7 = getenv("DOTHEROES_R7");
        const bool r7_on = r7 && *r7 == '1';
#endif
        if (r7_on) {
            fprintf(stderr, "[rsx] R7: no FIFO walker; this thread pumps the window\n");
            for (;;) {
                Sleep(1);
                if (!rsx_ok) continue;
                if (rsx_backend_pump() != 0) { rsx_ok = 0; ps3_host_quit("window closed"); continue; }
                if (cellGcm_flip_request_count() == 0) rsx_backend_present();
            }
        }
    }

#ifndef DOTHEROES_NATIVE_RELEASE
    for (;;) {
        /* 1 ms: the guest's FIFO writes are not signalled, so this poll is
         * how soon the walker sees them. At 4 ms the waits added up over a
         * frame's command waves (~1 fps in gameplay). */
        uint64_t ft = ft_now_if_on();
        Sleep(1);
        ft_walker(3, ft);

        /* Drain every pass: titles fence every render pass on a label the
         * drain writes, and the real RSX writes them in microseconds. A
         * pending flip is presented BEFORE draining any further: the flip
         * fires at a get==put frame boundary, so the batch held right now is
         * exactly the completed frame; presenting after the drain races the
         * guest's next-frame writes and shows a mixed one. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                ft = ft_now_if_on();
                present_guest_frame();
                ft_walker(1, ft);
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();

            ft = ft_now_if_on();
            const int pumped = rsx_backend_pump();
            ft_walker(2, ft);
            if (pumped != 0) {
                rsx_ok = 0;              /* window closed */
                /* ...so quit, as the console's Quit Game does, instead of
                 * leaving the game running with no window. */
                ps3_host_quit("window closed");
                continue;
            }
            /* Present on a guest flip. A present on a fixed clock can catch the
             * drain mid-frame and flash a partial one. Before the first flip
             * present freely, so the window is not blank during boot. */
            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                /* DOTHEROES_PRESENT_ONCE=1 (experimental, for A/B): a flip
                 * the drain stopped at sets both the flip count and the
                 * pending flag, so it was presented here and again at the
                 * top of the next pass -- the same surface twice. The second
                 * waited on the backend's present lock while the first's GPU
                 * fence and window present finished (3.8 ms a frame in
                 * fights), and the ring filled meanwhile. Taking the flag here
                 * presents each flip once. */
                static const bool once = [] { const char* e = getenv("DOTHEROES_PRESENT_ONCE"); return e && *e == '1'; }();
                if (once) cellGcm_take_flip_pending();
                ft = ft_now_if_on();
                present_guest_frame();
                ft_walker(1, ft);
                last_flip = fc;
            } else if (fc == 0) {
                rsx_backend_present();
            }
        }
    }
#endif
    return 0;
}

/* ---------------------------------------------------------------------------
 * VFS root
 * -----------------------------------------------------------------------*/
/* Derive the directory holding PS3_GAME from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];

static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }

    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip EBOOT.elf, USRDIR and PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* ---------------------------------------------------------------------------
 * Guest VM
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* Demand-paging for the flat VM: reserve the whole 4 GB guest space, which
 * costs no commit, and commit each 64 KB page on first access. Every 32-bit
 * guest offset is then valid, so a garbage guest pointer reads zero instead of
 * killing the process. Faults outside the arena fall through untouched. */
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

#ifdef __linux__
/* The write watch on Linux (M11.4): Windows' MEM_WRITE_WATCH + GetWriteWatch(WRITE_WATCH_FLAG_RESET), as Wine does
 * it -- the guest space registered with userfaultfd for write protection in its asynchronous mode (a write to a
 * protected page is resolved in the kernel, which only notes it: no signal, no handler, a kernel write through a
 * system call included), and PAGEMAP_SCAN reporting a range's written pages and protecting them again in one call.
 * Linux 6.7 or later; UFFD_USER_MODE_ONLY needs no system setting (vm.unprivileged_userfaultfd). Unavailable: the
 * pages are hashed, as before. A page never protected reads as written, so nothing is ever missed. */
static int s_ww_uffd = -1, s_ww_pagemap = -1;

static int linux_write_watch_init(uint8_t* base, uint64_t size)
{
    const int uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (uffd < 0) {
        fprintf(stderr, "[write-watch] off: userfaultfd unavailable (%s); pages are hashed\n", strerror(errno));
        return 0;
    }
    struct uffdio_api api = {};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
    struct uffdio_register reg = {};
    reg.range.start = (uint64_t)(uintptr_t)base;
    reg.range.len = size;
    reg.mode = UFFDIO_REGISTER_MODE_WP;
    const int pm = ioctl(uffd, UFFDIO_API, &api) == 0 && ioctl(uffd, UFFDIO_REGISTER, &reg) == 0
                       ? open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC) : -1;
    if (pm < 0) {
        fprintf(stderr, "[write-watch] off: asynchronous write protection unavailable (%s; Linux 6.7 or later); "
                        "pages are hashed\n", strerror(errno));
        close(uffd);
        return 0;
    }
    s_ww_uffd = uffd;   /* kept open: closing it would end the registration */
    s_ww_pagemap = pm;
    return 1;
}

/* the written pages among guest pages [first, end), each run of them given to on_written(first, end, u), the range
 * protected again (GetWriteWatch's RESET); the pages found, or -1 if the scan failed */
extern "C" long dotheroes_ww_scan(uint32_t first, uint32_t end, void (*on_written)(uint32_t, uint32_t, void*), void* u)
{
    static thread_local struct page_region regs[512];
    const uint64_t base = (uint64_t)(uintptr_t)vm_base;
    uint64_t at = base + ((uint64_t)first << 12);
    const uint64_t stop = base + ((uint64_t)end << 12);
    long pages = 0;
    while (at < stop) {
        struct pm_scan_arg a = {};
        a.size = sizeof a;
        a.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
        a.start = at;
        a.end = stop;
        a.vec = (uint64_t)(uintptr_t)regs;
        a.vec_len = sizeof regs / sizeof regs[0];
        a.category_mask = PAGE_IS_WRITTEN;
        a.return_mask = PAGE_IS_WRITTEN;
        const long n = ioctl(s_ww_pagemap, PAGEMAP_SCAN, &a);
        if (n < 0) return -1;
        for (long i = 0; i < n; i++) {
            const uint32_t p0 = (uint32_t)((regs[i].start - base) >> 12), p1 = (uint32_t)((regs[i].end - base) >> 12);
            on_written(p0, p1, u);
            pages += p1 - p0;
        }
        if (a.walk_end <= at || a.walk_end >= stop) break;
        at = a.walk_end;
    }
    return pages;
}
#endif

static bool alloc_guest_vm(void)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, vm_commit_veh);
    /* R5 (docs/NATIVE_R5.md): with asp drawn natively (DOTHEROES_ASP_NATIVE=1)
     * the guest space is reserved with the OS's write watch, which tells the
     * native renderer which guest pages were written since it last looked, so
     * vertices and textures nobody wrote are not hashed again each frame.
     * DOTHEROES_ASP_WWATCH=0 turns it off. */
    {
        const char* an = getenv("DOTHEROES_ASP_NATIVE");
        const char* ww = getenv("DOTHEROES_ASP_WWATCH");
        if (an && *an == '1' && !(ww && *ww == '0')) {
            vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
            vm_write_watch = vm_base != nullptr;
        }
    }
    if (!vm_base) vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#else
    /* No vectored exception handlers off Windows, so the arena is mapped up
     * front and lazily backed by the OS: only pages the title touches cost
     * anything. It spans the whole 32-bit space plus the guard, as on Windows.
     * It used to stop below 0xE0000000, but the raw SPU windows (local store
     * and problem-state registers, runtime/spu/spu_raw.c) live from there up.
     * Every load and store a title made into one was reported as an
     * out-of-bounds access and dropped, so a raw SPU was never loaded or
     * started, and sys_raw_spu_create, which clears the registers through
     * vm_base directly, wrote past the end of the mapping. With the whole
     * space backed, ppu_vm_size 0 also gives the loader's bounds check the
     * one-compare fast path Windows already has.
     *
     * mmap, not calloc: vm_commit() hands vm_base + addr to mprotect, which
     * takes page-aligned addresses only. glibc serves an allocation this big
     * from its own mmap chunk and returns a pointer 16 bytes past the page
     * start, so every commit failed with EINVAL and sys_memory_allocate
     * answered ENOMEM to every call. mmap's base is page-aligned and zeroed. */
    void* p = mmap(NULL, VM_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    vm_base = (p == MAP_FAILED) ? nullptr : (uint8_t*)p;
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#  ifdef __linux__
    /* R5's write watch on Linux (M11.4), as MEM_WRITE_WATCH above: with asp drawn natively the native renderer
     * learns which guest pages were written since it last looked. DOTHEROES_ASP_WWATCH=0 turns it off. */
    {
        const char* an = getenv("DOTHEROES_ASP_NATIVE");
        const char* ww = getenv("DOTHEROES_ASP_WWATCH");
        if (vm_base && an && *an == '1' && !(ww && *ww == '0'))
            vm_write_watch = linux_write_watch_init(vm_base, VM_SIZE);
    }
#  endif
#endif
    return vm_base != nullptr;
}

/* R8 (docs/NATIVE_R8.md section 5.3): what a build with bare guest loads
 * (PPU_BARE_LOADS) needs from this platform, checked at every start. A lifted
 * load then reads vm_base + its 32-bit address, up to 7 bytes past it: that
 * must be inside one reservation whose untouched pages read zero (the commit
 * handler above), the guard past 4 GB included. The runtime checks its own
 * side when the guest starts (ppu_loader.cpp, ppu_mm_publish); `dotheroes
 * --memtest` tests the whole of it. */
#ifndef _WIN32
/* Linux (M11.4): the guest space as one mmap, read-write, untouched pages backed by the kernel's zero page on first
 * read -- no commit handler. What the bare loads need of it: [base, base+size) covered without a gap by anonymous
 * read-write mappings (vm_commit's mprotect may split the mapping into several; nothing else may sit inside).
 * nullptr when it holds, else why not. */
extern "C" const char* dotheroes_guest_space_check(const uint8_t* base, uint64_t size)
{
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return "/proc/self/maps could not be read";
    const uintptr_t want = (uintptr_t)base + size;
    uintptr_t covered = (uintptr_t)base;
    const char* why = "the guest space is not mapped";
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0, off = 0, ino = 0;
        char perms[8] = "", dev[16] = "";
        if (sscanf(line, "%llx-%llx %7s %llx %15s %llu", &lo, &hi, perms, &off, dev, &ino) != 6) continue;
        if (hi <= covered || covered >= want) continue;
        if (lo > covered) { why = "a gap in the guest space"; break; }
        if (perms[0] != 'r' || perms[1] != 'w') { why = "a part of the guest space is not read-write"; break; }
        if (ino != 0) { why = "a file is mapped inside the guest space"; break; }
        covered = (uintptr_t)hi;
    }
    fclose(f);
    return covered >= want ? nullptr : why;
}
#endif

static void bare_loads_gate(void)
{
#ifdef PPU_BARE_LOADS
#  ifndef _WIN32
    if (const char* why = dotheroes_guest_space_check(vm_base, VM_SIZE))
        ps3_fatal("bare-loads", "the guest space and its guard are not one read-write mapping: %s", why);
    if (*(volatile const uint64_t*)(vm_base + VM_SIZE - 8) != 0)
        ps3_fatal("bare-loads", "the guard past 4 GB does not read as zero");
#  else
    MEMORY_BASIC_INFORMATION a{}, b{};
    if (!VirtualQuery(vm_base, &a, sizeof a) || !VirtualQuery(vm_base + VM_SIZE - 1, &b, sizeof b) ||
        a.AllocationBase != vm_base || b.AllocationBase != vm_base)
        ps3_fatal("bare-loads", "the guest space and its guard are not one reservation");
    if (*(volatile const uint64_t*)(vm_base + VM_SIZE - 8) != 0)
        ps3_fatal("bare-loads", "the guard past 4 GB does not read as zero");
#  endif
#endif
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

/* ---------------------------------------------------------------------------
 * Running the guest
 * -----------------------------------------------------------------------*/
#if defined(__APPLE__)
/* AppKit only runs on the process's main thread. The Metal backend creates
 * its window and pumps its events with dispatch_sync onto the main queue
 * when it is called from any other thread, as it is from the frame clock.
 * With the guest on the main thread nothing ever serviced that queue: the
 * frame clock blocked in its first rsx_backend_init, no vblank or flip was
 * ever delivered and the FIFO never drained. A title that waits for a flip
 * hangs there. So the guest runs on a thread of its own, with the same
 * 256 MB host stack every guest thread gets (sys_ppu_thread.c), and the
 * main thread turns the run loop until ppu_run returns. Headless runs never
 * touch the main queue, which is why CI does not see the difference. */
struct guest_run { uint32_t entry, stack_top; int rc; volatile int done; };

static void* guest_thread(void* arg)
{
    guest_run* g = (guest_run*)arg;
    g->rc = ppu_run(g->entry, g->stack_top);
    __atomic_store_n(&g->done, 1, __ATOMIC_RELEASE);
    CFRunLoopStop(CFRunLoopGetMain());
    return nullptr;
}

static int run_guest(uint32_t entry, uint32_t stack_top)
{
    static guest_run g;
    g.entry = entry; g.stack_top = stack_top; g.rc = 0; g.done = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u * 1024u);
    pthread_t th;
    int err = pthread_create(&th, &attr, guest_thread, &g);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        fprintf(stderr, "[boot] could not start the guest thread (%d)\n", err);
        return -1;
    }
    /* Short slices: CFRunLoopStop only ends a run that is already going. */
    while (!__atomic_load_n(&g.done, __ATOMIC_ACQUIRE))
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    pthread_join(th, nullptr);
    return g.rc;
}
#else
static int run_guest(uint32_t entry, uint32_t stack_top) { return ppu_run(entry, stack_top); }
#endif

extern "C" void dotheroes_configure_patches(void);
extern "C" void dotheroes_cpu_place(void);   /* cpu_place.cpp: DOTHEROES_CPU_PLACE */

/* ---------------------------------------------------------------------------
 * Installed layout
 * -----------------------------------------------------------------------*/
/* The setup app installs the game as
 *     <install>/dotheroes[.exe]
 *     <install>/data/disc/PS3_GAME/...    the player's disc, EBOOT.elf decrypted
 *     <install>/data/gamedata/            saves (dev_hdd0, dev_hdd1)
 * and its shortcuts start it with no arguments. Then the ELF and every root
 * default to that layout, wherever the shortcut's working directory is, and
 * it opens a window. Run with an ELF argument (developers, tests) nothing is
 * assumed: the environment and the working directory decide, as before. */
static std::string exe_dir(void)
{
    char buf[4096];
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, buf, sizeof buf);
    if (!n || n >= sizeof buf) return ".";
#else
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
#endif
    buf[n] = 0;
    std::string p(buf);
    const size_t cut = p.find_last_of("/\\");
    return cut == std::string::npos ? std::string(".") : p.substr(0, cut);
}

static void set_default_env(const char* name, const std::string& value)
{
    if (getenv(name)) return;
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 0);
#endif
}

static std::string s_installed_elf;
/* the program a build was lifted from (config/programs/<region>-<version>/, its program.json; the pipeline defines it for another program) */
#ifndef DOTHEROES_PROGRAM_ID
#define DOTHEROES_PROGRAM_ID "BLUS30490-01.00"
#endif
static std::string s_program_mismatch;   /* the build.cfg's DOTHEROES_PROGRAM, when it is not this build's */

/* port/program_addrs.h's PA_RT: v1.00's address of the game -> the program this build is of, for port/'s prebuilt
 * library (its table is this file's, compiled with the program's config/programs/<program>/port_addrs.inc) */
#include "program_addrs.h"
extern "C" uint32_t dotheroes_program_addr(uint32_t v100)
{
#ifdef DOTHEROES_PROGRAM_ADDRS
    for (const program_addrs::Pair& p : program_addrs::kTable)
        if (p.v100 == v100 && v100) return p.here;
    fprintf(stderr, "ERROR: the game's address 0x%08X (v1.00) has no counterpart in the program %s: this build's "
            "native library and its program table do not belong together. Repair the game in the launcher (Install / Manage).\n",
            v100, DOTHEROES_PROGRAM_ID);
    fflush(stderr);
    _Exit(3);
#else
    return v100;
#endif
}

/* <install>/dotheroes.cfg: the player's settings, written by the setup app, as
 * NAME=value lines (# comments). They are environment defaults: a variable
 * already set wins (DOTHEROES_FPS=30, PS3RECOMP_VK_FULLSCREEN=1, ...). */
static void read_settings(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || !*s) continue;
        char* eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char* v = eq + 1;
        v[strcspn(v, "\r\n")] = 0;
        char* k_end = eq;
        while (k_end > s && (k_end[-1] == ' ' || k_end[-1] == '\t')) *--k_end = 0;
        if (*s) { set_default_env(s, v); dh_log_note_setting(s, v); }
    }
    fclose(f);
}

/* M9.1 (docs/M9_LAUNCHER_PLAN.md section 3.3): an install with build slots keeps each build in
 * <install>/builds/<id>/ and starts the active one through <install>/game (a junction, or a symlink, to it). Its
 * root is the nearer of the game's folder's parent and grandparent that holds active.json; the settings are in
 * <install>/config/dotheroes.cfg, the slot's own facts in its build.cfg (DOTHEROES_BUILD_ID,
 * DOTHEROES_SHADER_CACHE_ID), the logs in <install>/logs. Neither holds active.json: the setup app's layout, every
 * file beside the game as before. */
static bool file_exists(const std::string& p)
{
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

static std::string install_root(const std::string& dir, bool* slots)
{
    /* M11.4: the player's game AppImage runs the program from its read-only image, with nothing of the installation
     * above it: its start script names the root (tools/game_appimage.py) -- taken only when it holds an installation */
    if (const char* r = getenv("DOTHEROES_INSTALL_ROOT"); r && *r && file_exists(std::string(r) + "/active.json")) {
        *slots = true;
        return std::filesystem::path(r).lexically_normal().generic_string();
    }
    for (const char* up : { "/..", "/../.." }) {
        const std::string r = std::filesystem::path(dir + up).lexically_normal().generic_string();
        if (file_exists(r + "/active.json")) { *slots = true; return r; }
    }
    *slots = false;
    return dir;
}

/* <dir>/<stem>.log: this session's log alone (M9, docs/M9_LAUNCHER_PLAN.md section 20) -- a new session replaces
 * the last one's, which stays until then (after a crash too, for Export Logs); the numbered logs earlier versions
 * kept (<stem>.1.log ...) are removed, so no cleanup is ever needed */
static std::string session_log(const std::string& dir, const char* stem)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    for (int i = 1; i <= 9; i++)
        std::filesystem::remove(dir + "/" + stem + "." + std::to_string(i) + ".log", ec);
    return dir + "/" + stem + ".log";
}

static bool s_slots = false;
static std::string s_install_root;
static std::string s_log_path;   /* the session's log file (empty: the console) */

static const char* installed_defaults(void)
{
    const std::string dir = exe_dir();
    const std::string root = install_root(dir, &s_slots);
    s_install_root = root;
    const std::string data = root + "/data";
    if (s_slots) {
        read_settings(dir + "/build.cfg");
        read_settings(root + "/config/dotheroes.cfg");
    } else {
        read_settings(dir + "/dotheroes.cfg");
    }
    /* No console: started from a shortcut. The log: <install>/logs/game.log, this session's (build slots), or next to
     * the data (the setup app's layout). Emptied, then both streams append -- neither writes over the other's lines;
     * each line is written out as it ends (a crash keeps everything before it); its size is capped. */
    if (!getenv("DOTHEROES_LOG_TO_CONSOLE")) {
        const std::string log = s_slots ? session_log(root + "/logs", "game") : data + "/dotheroes.log";
        if (FILE* f = fopen(log.c_str(), "w")) fclose(f);
        if (freopen(log.c_str(), "a", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
        freopen(log.c_str(), "a", stderr);
        s_log_path = log;
    }
    s_installed_elf = data + "/disc/PS3_GAME/USRDIR/EBOOT.elf";
    /* beta.6: a build of the official update's program (its build.cfg: DOTHEROES_PROGRAM, and DOTHEROES_UPDATE_DIR
     * relative to the install): the update's decrypted program -- its USRDIR/EBOOT.elf, beside the package's EBOOT.BIN
     * as the disc's is beside its own -- is the one loaded; the disc stays the game's /dev_bdvd; the update's folder is
     * its /dev_hdd0/game/<title>/ with a patch boot (ps3recomp 0177, cellGame.c). None: the disc's program, as
     * before. A build.cfg naming another program than the one this build was made from stops the start (main). */
    if (const char* want = getenv("DOTHEROES_PROGRAM"); want && *want && strcmp(want, DOTHEROES_PROGRAM_ID) != 0)
        s_program_mismatch = want;
    if (const char* u = getenv("DOTHEROES_UPDATE_DIR"); u && *u && s_program_mismatch.empty()) {
        std::filesystem::path p(u);
        if (p.is_relative()) p = std::filesystem::path(root) / p;
        const std::string upd = p.lexically_normal().generic_string();
        set_default_env("PS3_GAME_UPDATE_DIR", upd);
        set_default_env("PS3_VFS_ROOT", data + "/disc");
        s_installed_elf = upd + "/USRDIR/EBOOT.elf";
    }
    /* M11.0 (docs/M11_PLAN.md section 3.2): developer mode plays on test saves of its own -- the player's saves, system
     * data and trophies (data/gamedata) are never opened while it is on. Otherwise the roots set here are defaults
     * (a test may set its own). */
    const char* devmode = getenv("DOTHEROES_DEVELOPER_MODE");
    const std::string saves = devmode && !strcmp(devmode, "1") ? data + "/devmode/gamedata" : data + "/gamedata";
    /* M11.1: in developer mode always its own roots -- a root inherited from the environment, which could be the
     * player's, is replaced (developer mode never plays on the player's saves) */
    if (devmode && !strcmp(devmode, "1") && getenv("PS3_GAMEDATA_ROOT")) {
        fprintf(stderr, "[dev-switches] developer mode: the saves' roots are its own (%s), not the environment's\n",
                saves.c_str());
        for (const char* k : { "PS3_GAMEDATA_ROOT", "PS3_HDD0_ROOT", "PS3_HDD1_ROOT" }) {
#ifdef _WIN32
            _putenv_s(k, "");
#else
            unsetenv(k);
#endif
        }
    }
    if (devmode && !strcmp(devmode, "1") && !getenv("PS3_GAMEDATA_ROOT")) {   /* a first developer session: empty */
        std::error_code ec;
        std::filesystem::create_directories(saves + "/dev_hdd0/home/00000001/savedata", ec);
        std::filesystem::create_directories(saves + "/dev_hdd1", ec);
    }
    set_default_env("PS3_GAMEDATA_ROOT", saves);
    set_default_env("PS3_HDD0_ROOT", saves + "/dev_hdd0");
    set_default_env("PS3_HDD1_ROOT", saves + "/dev_hdd1");
    set_default_env("PS3_DEV_FLASH", data + "/dev_flash");
    set_default_env("PS3RECOMP_VK_WINDOW", "1");
    set_default_env("PS3_TITLE", "Cubic.Heroes - 3D Dot Game Heroes Recomp");
    /* M11.2b: crash and hang reports beside the logs, inside the install (port/diag: else ./diag of whatever folder
     * the game was started from) */
    if (s_slots) {
        std::error_code ec;
        std::filesystem::create_directories(root + "/logs/crash", ec);
        set_default_env("DIAG_CRASH_DIR", root + "/logs/crash");
#ifdef _WIN32
        /* beta.7: automatic Windows HDR (ps3recomp 0189) -- the record of the displays the game has switched on, which
         * its watchdog puts back after a crash, and the watchdog's log. Without the record nothing is switched. */
        set_default_env("PS3RECOMP_VK_HDR_RECORD", root + "/config/hdr-switch.txt");
        set_default_env("PS3RECOMP_VK_HDR_WATCH_LOG", root + "/logs/hdr-watch.log");
#endif
    }
    // Translated shaders and built pipelines, kept between sessions ("off": none). With build slots, a folder per
    // translator and glslang (the build's DOTHEROES_SHADER_CACHE_ID): a build never removes another's files.
    if (s_slots) {
        const char* id = getenv("DOTHEROES_SHADER_CACHE_ID");
        set_default_env("PS3RECOMP_SPIRV_CACHE", data + "/cache/shaders/" + (id && *id ? id : "default"));
        // M9.2: the pipelines' recipes, shared by every build (a build translates them itself: --prepare)
        set_default_env("DOTHEROES_RECIPES", data + "/cache/native-recipes.bin");
    } else {
        set_default_env("PS3RECOMP_SPIRV_CACHE", data + "/cache/shaders");
    }
    return s_installed_elf.c_str();
}

/* `dotheroes --info`: what this build is and whether it can run here, as one JSON object on stdout, then exit:
 * no window, no game data read. The pipeline worker checks a new build with it before making it active
 * (docs/M9_LAUNCHER_PLAN.md section 8.4); the diagnostics show it. */
extern "C" int bink_native_ffmpeg_probe(char* out, int n);   /* native/movie/bink_native.cpp */

static std::string json_str(const char* s)
{
    std::string o = "\"";
    for (; s && *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}

static int dotheroes_info(void)
{
    const std::string dir = exe_dir();
    bool slots = false;
    const std::string root = install_root(dir, &slots);
    if (slots) read_settings(dir + "/build.cfg");
    char ff[512] = { 0 };
    const int ffmpeg = bink_native_ffmpeg_probe(ff, (int)sizeof ff);
    const char* id = getenv("DOTHEROES_BUILD_ID");
    const char* cache = getenv("DOTHEROES_SHADER_CACHE_ID");
#if defined(DOTHEROES_NATIVE_RELEASE)
    const bool native = true;
#else
    const bool native = false;
#endif
    printf("{\"game\":\"dotheroes\",\"layout\":%s,\"build_id\":%s,\"shader_cache_id\":%s,\"native_release\":%s,"
           "\"disc\":%s,\"ffmpeg\":{\"ok\":%s,\"what\":%s}}\n",
           slots ? "\"slots\"" : "\"beside\"", json_str(id ? id : "").c_str(), json_str(cache ? cache : "").c_str(),
           native ? "true" : "false",
           file_exists(root + "/data/disc/PS3_GAME/USRDIR/EBOOT.elf") ? "true" : "false", ffmpeg ? "true" : "false",
           json_str(ff).c_str());
    fflush(stdout);
    return ffmpeg ? 0 : 3;
}

/* `dotheroes --prepare [--cache DIR]` (M9.2, docs/M9_LAUNCHER_PLAN.md section 11): the shaders and Vulkan pipelines
 * this install has recorded (the native renderer's recipes, in its shader folder) made again before play -- after a
 * driver, a GPU or the build changed, or a cache was lost -- through the renderer's own pipeline cache, which is
 * then saved. No window and no game: the backend's device offscreen, the native renderer set up on this thread.
 * stdout: JSON lines ({"ev":"prepare",...} as it goes, {"ev":"prepared","result":{...}} at the end) for the
 * pipeline worker. --check: only the cache's state for this GPU and driver and the recipes counted (the launcher
 * asks at every start whether a preparation is due). Exit 0: every recipe made; 1: some failed; 4: no device or
 * renderer. */
extern "C" int ppfx_native_prepare(void (*progress)(uint32_t done, uint32_t total, void* ctx), void* ctx,
                                   char* summary, int n, int check_only);
/* `dotheroes --shader-inventory [--disc USRDIR] [--recipes FILE ...]` (M9.2a, docs/M92_SHADER_PLAN.md): the shader
 * programs on the player's own disc, counted and identified as the renderer identifies them; with recipes files,
 * every recorded program looked up in it. JSON on stdout; no device, no window. */
extern "C" int dotheroes_shader_inventory(int argc, char** argv, const char* default_usrdir);

static void prepare_progress(uint32_t done, uint32_t total, void*)
{
    static const auto t0 = std::chrono::steady_clock::now();
    static double last = -1.0;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (done == total || t - last >= 0.1) {
        last = t;
        printf("{\"ev\":\"prepare\",\"done\":%u,\"total\":%u,\"elapsed\":%.2f}\n", done, total, t);
        fflush(stdout);
    }
}

static int dotheroes_prepare(int argc, char** argv)
{
    for (int i = 2; i + 1 < argc; i++)
        if (strcmp(argv[i], "--cache") == 0) {
#ifdef _WIN32
            _putenv_s("PS3RECOMP_SPIRV_CACHE", argv[i + 1]);
#else
            setenv("PS3RECOMP_SPIRV_CACHE", argv[i + 1], 1);
#endif
        }
    const std::string dir = exe_dir();
    bool slots = false;
    const std::string root = install_root(dir, &slots);
    if (slots) read_settings(dir + "/build.cfg");
    if (!getenv("PS3RECOMP_SPIRV_CACHE")) {   // the folders the game itself uses (installed_defaults)
        const char* id = getenv("DOTHEROES_SHADER_CACHE_ID");
        set_default_env("PS3RECOMP_SPIRV_CACHE", slots ? root + "/data/cache/shaders/" + (id && *id ? id : "default")
                                                       : root + "/data/cache/shaders");
    }
    if (slots) set_default_env("DOTHEROES_RECIPES", root + "/data/cache/native-recipes.bin");
    bool check = false;   // --check: the cache's state and the recipes counted, nothing made
    std::string usr = root + "/data/disc/PS3_GAME/USRDIR";
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) check = true;
        /* M9.2b/c (docs/M92_SHADER_PLAN.md): --static PROFILES -- every program on the player's disc translated and
         * a pipeline for each shader package record by its group's pass profiles; --disc USRDIR (the install's own
         * copy by default); --threads N */
        if (i + 1 < argc && strcmp(argv[i], "--disc") == 0) usr = argv[i + 1];
        if (i + 1 < argc && strcmp(argv[i], "--threads") == 0) {
#ifdef _WIN32
            _putenv_s("DOTHEROES_PREPARE_THREADS", argv[i + 1]);
#else
            setenv("DOTHEROES_PREPARE_THREADS", argv[i + 1], 1);
#endif
        }
    }
    for (int i = 2; i + 1 < argc; i++)
        if (strcmp(argv[i], "--static") == 0) {
#ifdef _WIN32
            _putenv_s("DOTHEROES_PIPELINE_PROFILES", argv[i + 1]);
            _putenv_s("DOTHEROES_PREPARE_USRDIR", usr.c_str());
#else
            setenv("DOTHEROES_PIPELINE_PROFILES", argv[i + 1], 1);
            setenv("DOTHEROES_PREPARE_USRDIR", usr.c_str(), 1);
#endif
        }
#ifdef _WIN32
    _putenv_s("PS3RECOMP_VK_WINDOW", "");   /* no window: the device renders offscreen */
#else
    unsetenv("PS3RECOMP_VK_WINDOW");
#endif
    printf("{\"ev\":\"prepare-start\",\"cache\":%s}\n", json_str(getenv("PS3RECOMP_SPIRV_CACHE")).c_str());
    fflush(stdout);
    if (rsx_vulkan_backend_init(1280, 720, "Cubic.Heroes - preparing")) {
        printf("{\"ev\":\"prepared\",\"result\":{\"error\":\"no Vulkan device\"}}\n");
        fflush(stdout);
        return 4;
    }
    static char summary[16384];   /* M9.2b: with the list of what failed */
    const int r = ppfx_native_prepare(prepare_progress, nullptr, summary, (int)sizeof summary, check);
    printf("{\"ev\":\"prepared\",\"result\":%s}\n", summary);
    fflush(stdout);
    return r < 0 ? 4 : r;
}

/* ---- M10.1 (docs/M10_PLAN.md): the player's display and frame settings, turned into the runtime's switches ----
 * DOTHEROES_FPS: 30 (the original pacing), 60, any whole number 20-1000 (75, 100, 120, 144, 165, 240 the presets;
 * "custom" takes DOTHEROES_FPS_CUSTOM), display (the display's refresh), 0 (unlimited). A number other than 30 and
 * 60 is one vblank a frame with the vblank clock at its period (DIAG_VBLANK_MS: vblank_clock above); unlimited
 * also completes each flip when it is executed, as the benchmark mode does, so no clock holds it.
 * DOTHEROES_VSYNC=0: presentation that never waits for the display (IMMEDIATE, else MAILBOX); 1 FIFO.
 * DOTHEROES_DISPLAY_MODE: windowed, borderless, exclusive (the runtime's window: never another display mode).
 * DOTHEROES_PERF_OVERLAY: off, fps, graph (PS3_OSD_FPS). Each set only where the environment has not set the
 * runtime's own switch already (tests and benchmarks keep theirs). The effective values go in the log. */
static void put_env(const char* name, const std::string& value)
{
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

static std::string window_state_path()
{
    return s_install_root.empty() ? std::string() : s_install_root + (s_slots ? "/config/window.json" : "/window.json");
}

static bool s_window_session_size = false;   /* M11.2c: DOTHEROES_WINDOW_SIZE gave this session's size: not remembered */

static void save_window_state()
{
    if (s_window_session_size) return;
    int r[5];
    const std::string path = window_state_path();
#if defined(PS3RECOMP_RSX_VULKAN)
    if (path.empty() || !rsx_vulkan_backend_window_rect(r)) return;
#else
    return;
#endif
    if (FILE* f = fopen((path + ".part").c_str(), "w")) {
        fprintf(f, "{\"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d, \"maximized\": %d}\n", r[0], r[1], r[2], r[3], r[4]);
        fclose(f);
        std::error_code ec;
        std::filesystem::rename(path + ".part", path, ec);
    }
}

/* M11.1b (B-010): the game's own end -- its sys_process_exit, the host quit's fallback, its entry returning (the
 * runtime's g_ps3_exit_hook): what exit()'s handlers write here (the window's place, the census, the game log's
 * summary), then dotheroes_end (native/dev_state.cpp): the native renderer drained and stopped, the logs and reports
 * written, the process ended with the game's status without exit()'s handlers and destructors -- which ran while the
 * renderer, the movie's decoder and the game's other threads still used what they tore down (the heap corrupted, or
 * an access violation in it, at about one such exit in five). */
extern "C" void dotheroes_end(int code);
extern "C" void dh_log_session_summary(void);
static void game_end(int code)
{
    fprintf(stderr, "[exit] the game's end (status %d): the window's place and the logs written, then the process "
            "ended\n", code);
    save_window_state();
    ps3_census_report(stderr);
    dh_log_session_summary();
    dotheroes_end(code);
}

extern "C" void dotheroes_overlay_start(const char* settings_path, const char* install_root);   /* overlay.cpp */
#include "devtools/devtools.h"   /* M11.0: the developer tools (docs/M11_PLAN.md) */

static int64_t limit_period_ns(const std::string& v);
namespace ppfx { void render_resolution(uint32_t w, uint32_t h); }   /* native/render/ppfx_native.h */

/* M11.2f: the rendering resolution (DOTHEROES_RENDER_RES): native -- the output's own size (the window's drawable, the
 * display's in fullscreen) -- a preset WxH, or custom (DOTHEROES_RENDER_RES_CUSTOM, WxH): the game's 16:9 frame drawn
 * at the largest size inside it, then scaled to the output with its aspect kept. Independent of the display mode and
 * the window's size; the display's own mode is never changed. Taken between two frames (live); the renderer keeps it
 * within the device's limits and memory. A value it cannot read: native, said in the log. 1: applied. */
extern "C" int dotheroes_set_render_resolution(const char* v, const char* custom)
{
    std::string s = v && *v ? v : "native";
    if (s == "custom") s = custom && *custom ? custom : "native";
    unsigned w = 0, h = 0;
    if (s != "native" && (sscanf(s.c_str(), "%ux%u", &w, &h) != 2 || w < 320 || h < 180 || w > 16384 || h > 16384)) {
        dh_log(DH_LOG_WARNING, "settings", "rendering resolution '%s' not understood: native", s.c_str());
        w = h = 0;
        s = "native";
    }
    ppfx::render_resolution(w, h);
    dh_log(DH_LOG_INFO, "settings", "rendering resolution %s", s.c_str());
    return 1;
}

/* M10.2: a frame limit from the in-game menu: applied at once between any two limits but the original 30 (which
 * runs the game's own pacing: changed at the next start). 1 when applied. */
extern "C" int dotheroes_set_frame_limit(const char* v)
{
    const char* cur = getenv("DOTHEROES_FPS");
    if (!v || !cur || strcmp(cur, "0")) return 0;
    const int64_t p = limit_period_ns(v);
    if (p < 0) return 0;
    ps3_frame_limit_set((uint64_t)p);
    dh_log(DH_LOG_INFO, "settings", "frame limit now %s", p ? (std::to_string(1e9 / (double)p) + " fps").c_str() : "unlimited");
    return 1;
}

/* the display's refresh period in ms (DWM's, else the display mode's); 0 when not known */
static double display_refresh_ms(void)
{
#ifdef _WIN32
    typedef HRESULT(WINAPI * timing_fn)(HWND, DWM_TIMING_INFO*);
    if (HMODULE dwm = LoadLibraryA("dwmapi.dll"))
        if (timing_fn get = (timing_fn)(void*)GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) {
            DWM_TIMING_INFO ti = {};
            ti.cbSize = sizeof ti;
            LARGE_INTEGER f;
            if (get(NULL, &ti) == S_OK && ti.qpcRefreshPeriod && QueryPerformanceFrequency(&f))
                return (double)ti.qpcRefreshPeriod * 1000.0 / (double)f.QuadPart;
        }
    DEVMODEW dm = {};
    dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) return 1000.0 / dm.dmDisplayFrequency;
#else
    if (s_display_refresh_ms > 0.0) return s_display_refresh_ms;
#endif
    return 0.0;
}

/* a frame limit's period in ns for the host limiter: 0 unlimited, -1 the original 30 (the game's own pacing) */
static int64_t limit_period_ns(const std::string& v)
{
    if (v == "30") return -1;
    if (v == "0") return 0;
    if (v == "display") {
        const double r = display_refresh_ms();
        return (int64_t)((r >= 2.0 && r <= 50.0 ? r : 1000.0 / 60.0) * 1e6);
    }
    const double n = atof(v.c_str());
    return n >= 20.0 && n <= 1000.0 ? (int64_t)(1e9 / n) : (int64_t)(1e9 / 60.0);
}

/* M10.4 (docs/M10_PLAN.md): the start-up logos skipped (DOTHEROES_SKIP_LOGOS, on by default) -- not by cutting
 * anything out: the original start-up runs whole, every initialization in it, with the game's clocks eight times
 * as fast and no frame limit (ps3emu/guest_pause.h ps3_guest_warp_set), so its developer, publisher and middleware
 * screens pass in a moment. It ends when the first movie opens (the title's background: the interactive title,
 * its music, animation and attract mode at their own pace), at a save-data screen, or after 30 s at most -- before
 * any new game, so its opening plays as it is. */
static std::atomic<int> s_logo_warp{ 0 };
static uint64_t s_logo_period = 0;

static void logos_end(const char* why)
{
    if (!s_logo_warp.exchange(0)) return;
    ps3_guest_warp_set(0, 1);
    ps3_frame_limit_set(s_logo_period);
    dh_log(DH_LOG_INFO, "startup", "the start-up's speed-up ended (%s); %.1f s of the game's time passed quickly",
           why, (double)ps3_guest_ahead_ns() / 1e9);
}

extern "C" void dotheroes_movie_opened(const char* name)
{
    logos_end(name && *name ? name : "a movie opened");
}

static void logos_begin(void)
{
    const char* e = getenv("DOTHEROES_SKIP_LOGOS");
    if (e && *e == '0') return;
    s_logo_period = g_ps3_frame_period_ns;
    s_logo_warp = 1;
    ps3_frame_limit_set(0);
    ps3_guest_warp_set(1, 8);
    dh_log(DH_LOG_INFO, "startup", "the start-up logos sped through (the original sequence, its clocks x8)");
    std::thread([] {
        for (int i = 0; i < 300 && s_logo_warp.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (__atomic_load_n(&g_ps3_osd_saves.open, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&g_ps3_osd_list.open, __ATOMIC_ACQUIRE)) { logos_end("a save-data screen"); return; }
        }
        logos_end("30 s passed");
    }).detach();
}

static void apply_pc_settings(void)
{
    /* The frame limit: 30 is the original pacing (the game's own sleep and two vblanks). Any other limit turns the
     * game's own pacing off (DOTHEROES_FPS=0, each flip completing when executed, as the benchmark mode does) and
     * holds the frames to the limit with a host limiter at the flip (ps3emu/guest_pause.h ps3_frame_limit_wait):
     * a deadline on the high-resolution clock, so the limit holds evenly at any number -- through the game's
     * vblank pacing a frame a little over one tick of the clock waited for two (144 ran at 65 in play). */
#ifndef _WIN32
    probe_display_refresh();   /* M11.4: before the limiter and the vblank clock read it */
#endif
    dotheroes_set_render_resolution(getenv("DOTHEROES_RENDER_RES"), getenv("DOTHEROES_RENDER_RES_CUSTOM"));   /* M11.2f */
    std::string fps = getenv("DOTHEROES_FPS") ? getenv("DOTHEROES_FPS") : "60";
    if (fps == "custom") fps = getenv("DOTHEROES_FPS_CUSTOM") ? getenv("DOTHEROES_FPS_CUSTOM") : "60";
    const int64_t period = getenv("DOTHEROES_BENCH") && *getenv("DOTHEROES_BENCH") == '1' ? 0 : limit_period_ns(fps);
    std::string shown;
    if (period < 0) {
        shown = "30 (the original pacing)";
    } else {
        if (!getenv("DIAG_VBLANK_MS")) {   /* a test's own vblank clock keeps the game's pacing as it asks */
            cellGcm_set_flip_immediate(1);
            fps = "0";
            ps3_frame_limit_set((uint64_t)period);
        }
        char b[64];
        snprintf(b, sizeof b, "%.2f fps", period ? 1e9 / (double)period : 0.0);
        shown = period ? b : "unlimited";
    }
    put_env("DOTHEROES_FPS", fps);
    /* No copy of every presented frame back into host memory unless a frame dump asks for it: only the test
     * tooling reads it (the centre pixel, the dump), and it held play at about 144 fps on the owner's PC (the
     * benchmark mode, R6-R8's measurements, has always run without it) */
    if (!getenv("PS3RECOMP_VK_DUMP")) set_default_env("PS3RECOMP_VK_READBACK", "0");
    const char* v = getenv("DOTHEROES_VSYNC");
    const bool vsync_off = v && *v == '0';
    if (vsync_off) set_default_env("PS3RECOMP_VK_PRESENT_MODE", "immediate");
    if (const char* d = getenv("DOTHEROES_DISPLAY_MODE")) set_default_env("PS3RECOMP_VK_DISPLAY_MODE", d);
    /* beta.7 HDR (H1): DOTHEROES_HDR=on -- HDR10 (else scRGB) output where Windows' HDR is on for the window's display,
     * SDR elsewhere and whenever it is off; DOTHEROES_HDR_BRIGHTNESS: the paper white, "auto" (Windows' SDR content
     * brightness) or nits. The runtime asks the system and follows it while the game runs (docs/BETA7_HDR.md). On
     * Windows it also switches Windows' HDR on for an HDR display whose HDR is off, and puts it back (section 4). */
    if (rsx_vulkan_backend_request_hdr) {
        const char* h = getenv("DOTHEROES_HDR");
        const char* b = getenv("DOTHEROES_HDR_BRIGHTNESS");
        rsx_vulkan_backend_request_hdr(h && !strcmp(h, "on") ? 1 : 0, b && *b && strcmp(b, "auto") ? (float)atof(b) : 0.0f,
                                       0.0f, 0.0f);
    }
    if (const char* o = getenv("DOTHEROES_PERF_OVERLAY"))
        set_default_env("PS3_OSD_FPS", !strcmp(o, "graph") ? "2" : !strcmp(o, "fps") ? "1" : "0");
    /* the prompt style the launcher and the in-game menu share (LAUNCHER_PROMPTS): the game's own prompts
     * (prompts.cpp, M11.2g) and its host screens (the save list); automatic: the device used last */
    if (const char* pr = getenv("LAUNCHER_PROMPTS")) {
        const std::string p = pr;
        const char* st = p == "xbox" ? "xbox" : p == "playstation" ? "playstation" : p == "nintendo" ? "switch"
                       : p == "steam" ? "steam" : p == "generic" ? "generic" : p == "keyboard" ? "keyboard" : nullptr;
        if (st) set_default_env("PS3_UI_PROMPTS", st);
        prompts::set_choice(pr);
    }
    /* the window's place and size from the last windowed session; M11.2c: DOTHEROES_WINDOW_SIZE=WxH (CubicHeroes
     * --width --height) is this session's size -- at the remembered place, else centred on the work area -- and
     * this session's window is not remembered */
    int sw = 0, sh = 0;
    const char* ws = getenv("DOTHEROES_WINDOW_SIZE");
    s_window_session_size = ws && sscanf(ws, "%dx%d", &sw, &sh) == 2 && sw >= 320 && sh >= 180;
    const std::string wpath = window_state_path();
    bool placed = false;
    if (!wpath.empty())
        if (FILE* f = fopen(wpath.c_str(), "r")) {
            int x, y, w, h, m = 0;
            if (fscanf(f, " { \"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d, \"maximized\": %d", &x, &y, &w, &h, &m) >= 4) {
                char r[96];
                if (s_window_session_size) snprintf(r, sizeof r, "%d,%d,%d,%d,0", x, y, sw, sh);
                else snprintf(r, sizeof r, "%d,%d,%d,%d,%d", x, y, w, h, m);
                set_default_env("PS3RECOMP_VK_WINDOW_RECT", r);
                placed = true;
            }
            fclose(f);
        }
    if (s_window_session_size && !placed) {
        int x = 64, y = 64;
#ifdef _WIN32
        RECT wa;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
            x = wa.left + ((wa.right - wa.left) - sw) / 2;
            y = wa.top + ((wa.bottom - wa.top) - sh) / 2;
            if (x < wa.left) x = wa.left;
            if (y < wa.top) y = wa.top;
        }
#endif
        char r[96];
        snprintf(r, sizeof r, "%d,%d,%d,%d,0", x, y, sw, sh);
        set_default_env("PS3RECOMP_VK_WINDOW_RECT", r);
    }
    atexit(save_window_state);
    const char* mode = getenv("PS3RECOMP_VK_DISPLAY_MODE");
    dh_log(DH_LOG_INFO, "settings", "in effect: frame limit %s%s; VSync %s; display %s; performance overlay %s",
           shown.c_str(), "", vsync_off ? "off" : "on",
           mode ? mode : (getenv("PS3RECOMP_VK_FULLSCREEN") && *getenv("PS3RECOMP_VK_FULLSCREEN") == '1' ? "borderless" : "windowed"),
           getenv("PS3_OSD_FPS") && *getenv("PS3_OSD_FPS") != '0' ? getenv("PS3_OSD_FPS") : "off");
}

int main(int argc, char** argv)
{
    /* beta.7: automatic Windows HDR's watchdog -- started by the game itself (`--hdr-watch-start`, which starts
     * `--hdr-watch` and ends): it waits for the game's process to end and puts back what the game switched of
     * Windows' HDR (ps3recomp 0189). Nothing of the game is loaded. */
    if (argc >= 2 && (!strcmp(argv[1], "--hdr-watch") || !strcmp(argv[1], "--hdr-watch-start")))
        return rsx_vulkan_backend_hdr_watch ? rsx_vulkan_backend_hdr_watch(argc, argv) : 2;
    /* `dotheroes --memtest`: the guest loads' assumptions, tested on a guest
     * space of its own, then exit (native/memtest.cpp). */
    if (argc >= 2 && strcmp(argv[1], "--memtest") == 0) {
        if (!alloc_guest_vm()) {
            fprintf(stderr, "ERROR: could not allocate the guest address space\n");
            return 1;
        }
        return dotheroes_memtest(VM_SIZE);
    }
    if (argc >= 2 && strcmp(argv[1], "--info") == 0) return dotheroes_info();
    if (argc >= 2 && strcmp(argv[1], "--prepare") == 0) return dotheroes_prepare(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--shader-inventory") == 0) {   /* M9.2a: the disc's shader programs */
        bool slots = false;
        const std::string usr = install_root(exe_dir(), &slots) + "/data/disc/PS3_GAME/USRDIR";
        return dotheroes_shader_inventory(argc, argv, usr.c_str());
    }
    const char* elf = argc >= 2 ? argv[1] : installed_defaults();
    devtools_gate(argc < 2);   /* M11.1: an installed game's test switches that change the game need developer mode */
    if (!s_program_mismatch.empty()) {
        fprintf(stderr, "This build is of the game's program %s, but its settings name %s.\nRepair the game in the "
                "launcher (Install / Manage).\n", DOTHEROES_PROGRAM_ID, s_program_mismatch.c_str());
        return 2;
    }
    if (argc < 2) {
        FILE* f = fopen(elf, "rb");
        if (!f) {
            fprintf(stderr, "No game data at %s.\nRun the setup app to install the game, or: %s <PPU ELF>\n",
                    elf, argv[0]);
            return 2;
        }
        fclose(f);
    }

    /* DOTHEROES_BENCH=1: the throughput benchmark (docs/NATIVE_R6.md section
     * on measurement), never a play default. No frame-rate ceiling from the
     * game or the vblank clock (DOTHEROES_FPS=0, and a flip completes as soon
     * as it has been executed instead of at the next tick, so no fast-ticking
     * clock is needed), a present mode that does not wait for the display's
     * refresh (mailbox; FIFO when the surface has none), each flip presented
     * once, and no copy of every frame back into host memory. Any of them can
     * still be set otherwise in the environment. */
    {
        const char* b = getenv("DOTHEROES_BENCH");
        if (b && *b == '1') {
            set_default_env("DOTHEROES_FPS", "0");
            set_default_env("PS3RECOMP_VK_PRESENT_MODE", "mailbox");
            set_default_env("PS3RECOMP_VK_READBACK", "0");
            set_default_env("DOTHEROES_PRESENT_ONCE", "1");
            cellGcm_set_flip_immediate(1);
            fprintf(stderr, "[port] benchmark mode: no frame cap, flips complete when executed, present mode %s\n",
                    getenv("PS3RECOMP_VK_PRESENT_MODE"));
        }
    }

    /* M6 (docs/OPENAL_MIGRATION_PLAN.md section 10.2): the native physics tasks are the code's defaults, as they
     * are the setup's (setup_app.py PERFORMANCE), so a settings file without the lines does not run the game's
     * SPU tasks. Applied after dotheroes.cfg: the environment or the player's file still picks otherwise (0 or
     * empty: the lifted SPU tasks, kept for comparison until M6 retires them). Water and waver are native by
     * default in their own init. */
    set_default_env("DOTHEROES_NATIVE_CD", "1");
    set_default_env("DOTHEROES_NATIVE_SOLVER", "1,2,4,5,6");
    /* Issue #2: Bullet's pair cache and sweep and prune natively (byte-exact with the lifted functions), as the setup's
     * settings write them; =0 in the environment or dotheroes.cfg runs either lifted, for comparison */
    set_default_env("DOTHEROES_NATIVE_PAIRCACHE", "1");
    set_default_env("DOTHEROES_NATIVE_SWEEP", "1");
#if defined(DOTHEROES_NO_LIFTED_SPU)
    /* M6 (docs/OPENAL_MIGRATION_PLAN.md section 10.6): this release links no lifted SPU program, so a switch that
     * asks for one is set back to the native path, with a line saying so (the comparison build,
     * -DDOTHEROES_PPU_STORES=mov, keeps them); and what only the lifted SPU code makes -- a SPURS task, an SPU
     * thread group, a native path handing work back -- is fatal, naming it, instead of a task no program runs. */
    {
        auto put = [](const char* name, const char* v) {
#ifdef _WIN32
            _putenv_s(name, v ? v : "");
#else
            if (v) setenv(name, v, 1); else unsetenv(name);
#endif
        };
        struct Pin { const char* name; const char* native; const char* lifted[3]; };
        static const Pin pins[] = {
            { "DOTHEROES_NATIVE_CD", "1", { "0", "2", "3" } },
            { "DOTHEROES_PHYS_DIRECT", nullptr, { "0", nullptr, nullptr } },
            { "DOTHEROES_NATIVE_WATER", nullptr, { "0", "check", nullptr } },
            { "DOTHEROES_NATIVE_WAVER", nullptr, { "0", "check", nullptr } },
        };
        for (const Pin& p : pins) {
            const char* v = getenv(p.name);
            if (!v) continue;
            for (const char* l : p.lifted)
                if (l && !strcmp(v, l)) {
                    fprintf(stderr, "[port] %s=%s asks for the lifted SPU task, which this release does not link: "
                            "%s (a comparison build, -DDOTHEROES_PPU_STORES=mov, runs it)\n", p.name, v,
                            p.native ? "native" : "native, the default");
                    put(p.name, p.native);
                    break;
                }
        }
        const char* sv = getenv("DOTHEROES_NATIVE_SOLVER");
        if (!sv || strcmp(sv, "1,2,4,5,6")) {
            fprintf(stderr, "[port] DOTHEROES_NATIVE_SOLVER=%s leaves solver commands to the lifted SPU task, which "
                    "this release does not link: 1,2,4,5,6\n", sv ? sv : "");
            put("DOTHEROES_NATIVE_SOLVER", "1,2,4,5,6");
        }
        std::string fatal = getenv("PS3_CENSUS_FATAL") ? getenv("PS3_CENSUS_FATAL") : "";
        if (fatal != "all")
            for (const char* k : { "native_decline", "spurs_task", "spu_group" })
                if (("," + fatal + ",").find(std::string(",") + k + ",") == std::string::npos)
                    fatal += (fatal.empty() ? "" : ",") + std::string(k);
        put("PS3_CENSUS_FATAL", fatal.c_str());
    }
#endif

    /* Before the runtime installs its own fault handlers, so they chain here. */
    diag_install_crash_handler();
    /* M9: the session's record and the log's watch (game_log.h); also before the runtime, whose crash flush chains
     * to the crash record. Debug and Trace add the driver's information messages. */
    if (dh_log_level() >= DH_LOG_DEBUG) set_default_env("PS3RECOMP_VK_MESSAGES", "2");
    dh_log_session_start(s_log_path.c_str());
#ifdef _WIN32
    {   /* M11.2f: per-monitor DPI aware (the game's process alone; the launcher keeps its own way): on a display scaled
         * above 100% Windows would otherwise give the window a smaller virtual screen and stretch it, so the native
         * rendering resolution would not be the display's own pixels. Before the window opens. */
        typedef BOOL(WINAPI * dpi_ctx_fn)(HANDLE);
        if (HMODULE u = GetModuleHandleW(L"user32.dll"))
            if (dpi_ctx_fn f = (dpi_ctx_fn)(void*)GetProcAddress(u, "SetProcessDpiAwarenessContext"))
                if (!f((HANDLE)(intptr_t)-4))   /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 (Windows 10 1703+) */
                    dh_log(DH_LOG_DEBUG, "display", "per-monitor DPI awareness not set (%lu)", (unsigned long)GetLastError());
    }
#endif
    apply_pc_settings();   /* M10.1: before the patches read DOTHEROES_FPS and the window opens */
    logos_begin();        /* M10.4: after the frame limit is known (it is lifted while the logos pass) */
    {   /* M10.2: the in-game settings menu (port/overlay.cpp) */
        const std::string cfg = s_install_root.empty() ? std::string()
                              : s_install_root + (s_slots ? "/config/dotheroes.cfg" : "/dotheroes.cfg");
        dotheroes_overlay_start(cfg.c_str(), s_install_root.c_str());
    }
    devtools_start(s_install_root.c_str(), elf);   /* M11.0: inert unless DOTHEROES_DEVELOPER_MODE=1 */
    prompts::start(elf);   /* M11.2g: the game's prompt textures recognised from the player's files (before any frame) */
    /* On this thread, which runs the guest's entry (the PPU main thread),
     * and before the others start, so they take the process's placement. */
    dotheroes_cpu_place();
    diag_start_watchdog();
    dotheroes_configure_patches();   /* game_patches.cpp: DOTHEROES_FPS etc. */
    /* the census at the game's own exit (a test's stop.trigger reports it itself: phys_direct_report) */
    atexit([] { ps3_census_report(stderr); });
#if defined(DOTHEROES_NO_SPU_COH)
    /* M6: this build's lifted stores leave the SPU reservation test out (DOTHEROES_PPU_STORES=mov-nospu), so no SPU
     * reservation may exist: the runtime makes one fatal, naming why. */
    spu_coh_forbid("the release's lifted stores leave the SPU reservation test out; the check modes that run lifted "
                   "SPU code need a comparison build, -DDOTHEROES_PPU_STORES=mov");
#endif
    dotheroes_native_init();         /* native/bullet_cd_task.cpp: DOTHEROES_NATIVE_CD */
    water_task_init();               /* native/water_task.cpp: DOTHEROES_NATIVE_WATER */
    dev_waver_init();                /* phys_hooks.cpp: DOTHEROES_DEV_WAVER (a test switch) */
    waver_game_init();               /* native/waver_game.cpp: DOTHEROES_NATIVE_WAVER */
    dotheroes_ui_assets_init();      /* ui_assets.cpp: the save-data screen's font and prompt images */
    dotheroes_audio_hooks_init();    /* audio_hooks.cpp: DOTHEROES_AUDIO_TRACE */
    dotheroes_paircache_init();      /* pair_cache.cpp: DOTHEROES_NATIVE_PAIRCACHE (default 1, above) */
    dotheroes_sweep_init();          /* axis_sweep.cpp: DOTHEROES_NATIVE_SWEEP (default 1, above) */
    dotheroes_interp_init();         /* debris_interp.cpp: DOTHEROES_DEBRIS_INTERP (off unless set) */
#if defined(PS3RECOMP_SPU_INTERPRETER) && !PS3RECOMP_SPU_INTERPRETER
    /* DOTHEROES_R8_INTERP_TEST=1 (R8, docs/NATIVE_R8.md): ask for the SPU
     * interpreter this build does not have, as SPU code with no lift would --
     * the stop's own test; it must stop whatever PS3_STRICT says. */
    {
        const char* t = getenv("DOTHEROES_R8_INTERP_TEST");
        if (t && *t == '1') spu_interp_run(nullptr, 0x01234);
    }
#endif
#ifndef _WIN32
    /* SIGTERM/SIGINT end the process at once. Guest threads block in host
     * waits with no shutdown path, so a graceful exit would hang; a save in
     * progress is the game's to protect, as on a console losing power. */
    { struct sigaction sa; memset(&sa, 0, sizeof sa);
      sa.sa_handler = [](int sig) { _exit(128 + sig); };
      sigaction(SIGTERM, &sa, nullptr); sigaction(SIGINT, &sa, nullptr); }
#endif

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
    /* 1 ms timer resolution. The default granularity is about 15.6 ms, which
     * inflates every shorter wait the title makes and throttles the whole
     * thing. POSIX timers are already fine-grained. */
    timeBeginPeriod(1);
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: do not lose prints on a kill */
#endif

    /* The renderer settings this port is tested and shipped with; the
     * environment overrides any of them (=0 turns one off). Guest programs:
     * the game's own shaders, translated to SPIR-V, instead of the backend's
     * generic fallback shader. Draw batching: draws recorded into one
     * submission per frame instead of a GPU round trip each. */
#if defined(PS3RECOMP_RSX_VULKAN)
    static const char* const vk_defaults[][2] = {
        { "PS3RECOMP_VK_GUEST_PROGRAMS", "1" },
        { "VK_DRAW_BATCH", "1" },
        /* FIFO subchannel 1 is libgcm's memory-to-memory object (NV0039)
         * here, not the 3D engine: PPFX's one report copy after each area
         * load (cellGcmSetTransferReportData-like, 0x006A1D1C) issues its
         * FORMAT method there, 0x0324, which the 3D engine took as the
         * colour mask -- PPFX's next 46 draws then wrote green and blue
         * only, for one frame (docs/NATIVE_R3B.md section 1). The copy
         * itself was never carried out, before or now. */
        { "GCM_SUBCH1_2D", "1" },
    };
    for (const auto& d : vk_defaults)
        if (!getenv(d[0])) {
#  ifdef _WIN32
            _putenv_s(d[0], d[1]);
#  else
            setenv(d[0], d[1], 0);
#  endif
        }
#endif

    printf("=== ps3recomp game runner ===\n");

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }
    bare_loads_gate();

    uint32_t entry = ppu_load_elf(elf);
    if (!entry) {
        fprintf(stderr, "ERROR: could not load %s\n", elf);
        return 1;
    }

    derive_vfs_root(elf);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);
    /* an installed update (PS3_GAME_UPDATE_DIR): the disc's PARAM.SFO read, so the patch boot finds its title */
    if (const char* u = getenv("PS3_GAME_UPDATE_DIR"); u && *u) {
        cellGame_init_from_paramsfo((std::string(ppu_vfs_root) + "/PS3_GAME/PARAM.SFO").c_str());
        printf("[boot] program %s with the update in %s\n", DOTHEROES_PROGRAM_ID, u);
    }

    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT */
    ppu_fs_register();       /* cellFs over the game directory */
    lv2_init_syscalls();     /* the lv2 syscall table */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
    g_ps3_exit_hook = game_end;   /* the game's own end: in order, with no destructor beside a live thread */
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL, 0, NULL);

    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n",
           entry, STACK_TOP);

    /* A title that reads its own stack bounds (to find data its parent left
     * below the top, say) gets the stack it really runs on. */
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;

    int rc = run_guest(entry, STACK_TOP);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);

    /* A title that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published
     * one. Returning a hardcoded 0 would report success for a run that never
     * got anywhere. That status ends the process as the game's own end does
     * (game_end), not through exit()'s handlers beside the threads still running. */
    const int status = g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
    ps3_exit(status);
    return status;
}
