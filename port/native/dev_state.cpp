// Development aids for testing the game (docs/HANDOFF.md, "Debugging tools").
// All off by default; a test's run.json lists the ones it ran with.
//
// DOTHEROES_DEV_KEYS=1: hotkeys while the game's window has the focus --
//   F8, or L3+R3 on an XInput controller: a hitch mark. It goes into the
//     frame trace (PS3_FT_MARK, with PS3_FTRACE), the log ("[mark] <n> at <s>
//     s", on the trace's clock) and on screen for a moment ("MARK <n>"), so a
//     hitch felt while playing can be found in the trace (tests/slow_frames.py
//     --marks).
//   F7: the frame-rate readout off / text / text and graph (PS3_OSD_FPS sets
//     it at start; include/ps3emu/osd.h).
//   A drive script can mark too: `touch mark.trigger` in the run directory
//     (a segment's start or end, say); `touch trace.trigger` marks and starts
//     the RSX frame trace at the next flip (RSX_FRAME_TRACE=arm:<frames>:<path>).
//   A drive script can set the hero's life: life.trigger holding a number of
//     half apples (empty: 1), so the next hit ends the game -- the way to the
//     game-over screen and its save (tests/scripts/save_game.drive). Needs the
//     player found (DOTHEROES_DEV_STATE=1 or another switch that looks).
//   And place the hero: pos.trigger holding "x z" (the area's coordinates)
//     written to the player's position (+0x428, +0x430) -- a scene matched to
//     another capture's camera exactly (the RPCS3 comparison), where walking
//     stalls short. Same need of the player found.
//
// DOTHEROES_DEV_MEMSNAP=1: a thread watches the game's working directory (a
// test run's directory) for memsnap.trigger; when a drive script touches it,
// guest memory is written to memsnap_<n>.bin (cellSpurs's snapshot format:
// game memory, keep it local) and the trigger removed. The game keeps running
// while memory is copied (a few tens of ms; the log gives the copy's start and
// end on the trace's clock), so a value changing then may be torn. Used to
// find where the game keeps state a test checks (tests/native/find_state.cpp)
// and how the game's clocks run at different frame rates (tests/fps_check.py).
//
// DOTHEROES_DEV_PLAYER_LOG=1: the player's object every 4 ms, into player.bin
// (player_log_loop below; tests/fps_check.py).
//
// DOTHEROES_DEV_WATCH=<hex offset>: the guest functions storing to the player's
// object from <offset>, once a drive script touches watch.trigger (watch_loop).
//
// DOTHEROES_DEV_ACTOR_LOG=1: the positions of the characters near the hero
// every 4 ms, into actors.bin (actor_log_loop below; tests/actor_steps.py).
//
// DOTHEROES_DEV_STATE=1: ten times a second, the game's state a test checks --
// the hero's life (half apples), the camera target's x and z (it follows the
// hero in the area's own coordinates, clamped at its edges), physics collision
// tasks so far (a step has one per 64 pairs; dotheroes_phys_steps), can't-die
// top-ups so far, the field area's number -- into state.txt in
// the working directory ("t_s life x z steps topups area", replaced whole each
// time; tests/drive.py's `state` waits on it) and, with PS3_FTRACE, the frame
// trace (PS3_FT_GAME_STATE).
//
// DOTHEROES_DEV_CANT_DIE=1: keeps the hero alive by topping life up below
// full. Every 2 ms, a life of 8 half apples or less (4 apples) is raised to 9
// (4.5 of the save's 5) -- the player's own life and the HUD's copies: hits
// still land and knock back, enemies are untouched, and life is never full --
// a full life keeps the sword beam, which would change the fight. This heals:
// it does not only stop the lethal hit (that would need the game's damage
// path), so the hero spends a fight near 4-4.5 apples. Each top-up is logged
// and counted. Safe while no hit takes 9 half apples or more, or two land
// within 2 ms: the river's enemies hit for 2 to 7. =<floor>,<refill> sets
// other values. Every arm of a comparison uses the same setting; a test
// reports runs with it apart and checks the result again with normal damage.
// DOTHEROES_DEV_LIFE_LOG=1 logs every change of the life values.
//
// Where the game keeps them (BLUS-30490): the player's life at +0x5B8 of its
// object (class vtable 0x00FE3D20, in the heap, found by scanning); the HUD's
// copies at 0x02B38E0C and +4, rewritten from it every few frames
// (func_005C6280, found with the runtime's PPU_WWATCH); the camera target's x
// and z at 0x029B0E18, 0x029B0E20; the field area at 0x029A6488 (17 -> 18
// crossing from the castle's area to the river's). Found with
// tests/native/find_state.cpp on snapshots; u32 and float, big-endian.
#include "dev_state.h"

#ifdef DOTHEROES_BULLET_CD
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <xinput.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <algorithm>
#include <string>
#else
#include <algorithm>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "ps3emu/osd.h"
#include "ps3emu/ps3_ftrace.h"
#include "ps3emu/guest_pause.h"   /* M10.2: the game held by its host */
#include "../program_addrs.h"   /* PA_RT(): v1.00's addresses of the game, for the program this build is of */
extern "C" void rsx_vulkan_cache_save(void);   // libs/video/rsx_vulkan_backend.h
// beta.7: automatic Windows HDR put back (ps3recomp 0189); weak: a runtime without it
extern "C" void rsx_vulkan_backend_hdr_release(const char* because) __attribute__((weak));

extern "C" void spurs_snap_write_file(const char* path);
extern "C" void rsx_frame_trace_arm(void);   // cellGcmSys.c (ps3recomp 0110): RSX_FRAME_TRACE=arm:..
extern "C" uint8_t* vm_base;
// Work a development tool needs done before a test's stop ends the process
// (no exit handlers run then): the native PPFX recorder's last report, after
// its renderer has finished what it was given (ppfx_recorder.cpp).
extern "C" { void (*g_dotheroes_stop_hook)(void) = nullptr; }
// DOTHEROES_PHYS_LOG's writer (bullet_solver_task.cpp), set when the log is on: written at a test's stop too
extern "C" { void (*g_dotheroes_phys_log_write)(void) = nullptr; }
// DOTHEROES_NATIVE_PAIRCACHE's counts (port/pair_cache.cpp), set when it is on: written at a test's stop too
extern "C" { void (*g_dotheroes_paircache_report)(void) = nullptr; }
// DOTHEROES_NATIVE_SWEEP's counts (port/axis_sweep.cpp), set when it is on: written at a test's stop too
extern "C" { void (*g_dotheroes_sweep_report)(void) = nullptr; }
// DOTHEROES_DEBRIS_INTERP_LOG's writer (port/debris_interp.cpp), set when it is on: written at a test's stop too
extern "C" { void (*g_dotheroes_interp_write)(void) = nullptr; }
extern "C" void phys_direct_report(void);
extern "C" void inflate_direct_report(void);
extern "C" void water_task_report(void);
extern "C" void ppu_promo_report(void);
extern "C" void dev_waver_report(void);
extern "C" void waver_game_report(void);
extern "C" void cellPad_dev_rumble_pulse(unsigned ms);   // ps3recomp cellPad.c: a tester's rumble pulse
// F6: the credits on demand (port/movie_hooks.cpp sets it when DOTHEROES_DEV_CREDITS arms its hook; else null)
extern "C" void (*g_dev_credits_request)(void);
void (*g_dev_credits_request)(void) = nullptr;
// port/devtools/devtools.cpp (M11.1): 0 in an installed game with developer mode off -- life.trigger, pos.trigger and
// the can't-die switch, which change the game, are then left alone
extern "C" int g_dev_changes_ok;
extern "C" void cellGcm_flip_wake_report(void);     // ps3recomp cellGcmSys.c (the flip wait's wake-up)
extern "C" void sys_timer_flip_wait_report(void);   // ps3recomp sys_timer.c (Windows: how flip waits slept)

namespace {

const uint32_t kLife = PA_RT(0x02B38E0C), kLifeShown = PA_RT(0x02B38E10), kCameraX = PA_RT(0x029B0E18), kCameraZ = PA_RT(0x029B0E20);
const uint32_t kArea = PA_RT(0x029A6488);   // the field area's number: 17 the castle's, 18 the river's east of it
uint32_t g_low_life = 8, g_top_up = 9;   // DOTHEROES_DEV_CANT_DIE=1, or =<floor>,<refill> (half apples)

uint32_t rd32(uint32_t ea)
{
    const volatile uint8_t* p = vm_base + ea;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
// A drive's trigger file (mark.trigger, pause.trigger, ...), taken once a touch: seen, removed, acted on only when it
// was not already seen. A removal that fails (another process still holding the file: the drive closing it, an
// indexer or a scanner) leaves it for the next poll, which acted on it again -- two marks 11 ms apart (2026-11-17,
// the 60 fps castle-front run: every later segment of tests/fps_check.py shifted by one); a pause toggled twice.
struct Trigger { const char* name; bool lingering; };
bool seen_trigger(Trigger& t)   // there and not yet acted on: act, then done_trigger
{
    FILE* f = fopen(t.name, "rb");
    if (!f) { t.lingering = false; return false; }
    fclose(f);
    return !t.lingering;
}
void done_trigger(Trigger& t)   // removed; still there (the removal failed): not acted on again while it lingers
{
    t.lingering = remove(t.name) != 0;
}
bool take_trigger(Trigger& t)   // seen, removed, then acted on (true once a touch)
{
    FILE* f = fopen(t.name, "rb");
    if (!f) { t.lingering = false; return false; }
    fclose(f);
    const bool fresh = !t.lingering;
    done_trigger(t);
    return fresh;
}

void wr32(uint32_t ea, uint32_t v)
{
    volatile uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
void wrf(uint32_t ea, float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    wr32(ea, u);
}
float rdf(uint32_t ea)
{
    const uint32_t u = rd32(ea);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

std::atomic<unsigned> g_topups{ 0 };
bool g_cant_die, g_life_log;   // DOTHEROES_DEV_CANT_DIE, DOTHEROES_DEV_LIFE_LOG

// The player's object: its life at +0x5B8 is the real one; the HUD's two words
// above are copies the game rewrites from it every few frames (func_005C6280,
// found with PPU_WWATCH), so a value written only there does not last. Found by
// its class (vtable 0x00FE3D20) with +0x5B8 equal to the HUD's life, in the heap
// (0x10000000-0x20000000); looked for again if it stops being of that class.
const uint32_t kPlayerVtable = PA_RT(0x00FE3D20), kPlayerLife = 0x5B8;
std::atomic<uint32_t> g_player{ 0 };

// The guest space's runs in [lo, hi) a scan can read and find something in, each as fn(ea, len) (false: stop):
// Windows' committed, accessible regions; on Linux (M11.4) the pages the game has touched -- present or swapped out,
// from /proc/self/pagemap (the reservation is readable throughout, an untouched page all zeros)
template <class Fn> void guest_runs(uint64_t lo, uint64_t hi, Fn fn)
{
#ifdef _WIN32
    for (uint64_t ea = lo; ea < hi; ) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(vm_base + ea, &mbi, sizeof mbi)) break;
        uint64_t len = (uint64_t)((uintptr_t)mbi.BaseAddress + mbi.RegionSize - (uintptr_t)(vm_base + ea));
        if (len > hi - ea) len = hi - ea;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && !fn(ea, len)) return;
        ea += len;
    }
#else
    const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    std::vector<uint64_t> e(4096);
    uint64_t run = 0, run_len = 0;
    for (uint64_t ea = lo & ~(pg - 1); ea < hi; ) {
        const uint64_t n = std::min<uint64_t>(e.size(), (hi - ea + pg - 1) / pg);
        const off_t at = (off_t)(((uintptr_t)(vm_base + ea) / pg) * 8);
        if (pread(fd, e.data(), n * 8, at) != (ssize_t)(n * 8)) break;
        for (uint64_t i = 0; i < n; i++, ea += pg) {
            if (e[i] >> 62 & 3) {   // present (63) or swapped (62)
                if (!run_len) run = ea;
                run_len += pg;
            } else if (run_len) {
                if (!fn(run, run_len)) { close(fd); return; }
                run_len = 0;
            }
        }
    }
    if (run_len) fn(run, std::min(run_len, hi - run));
    close(fd);
#endif
}

uint32_t find_player(uint32_t hud_life)
{
    const uint8_t want[4] = { 0x00, 0xFE, 0x3D, 0x20 };
    uint32_t found = 0;
    guest_runs(0x10000000u, 0x20000000u, [&](uint64_t ea, uint64_t len) {
        if (len > kPlayerLife + 4)
            for (uint64_t o = 0; o + kPlayerLife + 4 <= len; o += 4)
                if (!memcmp(vm_base + ea + o, want, 4) && rd32((uint32_t)(ea + o + kPlayerLife)) == hud_life) {
                    found = (uint32_t)(ea + o);
                    return false;
                }
        return true;
    });
    return found;
}

// The player's object for the port's other dev switches (phys_hooks.cpp's waver trigger): 0 until found.
extern "C" uint32_t dev_state_player(void)
{
    const uint32_t p = g_player.load();
    return p && rd32(p) == kPlayerVtable ? p : 0;
}

// The player's life: the real one when the player is known, else the HUD's.
uint32_t player_life()
{
    const uint32_t p = g_player.load();
    return p && rd32(p) == kPlayerVtable ? rd32(p + kPlayerLife) : rd32(kLife);
}

// Every 2 ms: keep the player found; with DOTHEROES_DEV_LIFE_LOG=1, each change
// of the real life or the HUD's copies logged ("[life] <s> <real> <hud> <hud2>");
// with can't-die, a low life topped up -- the real one and the HUD's.
void life_loop()
{
    uint32_t seen[3] = { ~0u, ~0u, ~0u };
    for (unsigned tick = 0;; tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const uint32_t hud = rd32(kLife);
        uint32_t p = g_player.load();
        if ((!p || rd32(p) != kPlayerVtable) && hud && tick % 250 == 0) {   // in play, no player known: every 0.5 s
            p = find_player(hud);
            if (p) fprintf(stderr, "[dev-state] the player's object at %08X\n", p);
            g_player = p;
        }
        const uint32_t life = player_life();
        if (g_life_log) {
            const uint32_t now[3] = { life, hud, rd32(kLifeShown) };
            if (memcmp(now, seen, sizeof now))
                fprintf(stderr, "[life] %.3f %u %u %u\n", (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9, now[0], now[1], now[2]);
            memcpy(seen, now, sizeof now);
        }
        if (!g_cant_die || !p || life == 0 || life > g_low_life) continue;   // 0: not in play (a title screen, a load)
        wr32(p + kPlayerLife, g_top_up);
        wr32(kLife, g_top_up);
        wr32(kLifeShown, g_top_up);
        const unsigned n = ++g_topups;
        fprintf(stderr, "[cant-die] life %u half apples raised to %u (%u so far) at %.3f s\n", life, g_top_up, n,
                (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
    }
}

// The characters near the hero: objects in the heap (0x10000000-0x20000000)
// with a class vtable at +0 in the game's .data (0x00F00000-0x01100000) and a
// position at +0x428/+0x42C/+0x430 within `radius` of the hero's (and 20
// units in height), up to `max`, the player's own object left out. A pass over
// the committed heap (tens of ms, on the calling thread).
struct Near { uint32_t ea, vt; float x, y, z; };

int scan_near(uint32_t p, float radius, Near* out, int max, uint32_t vt_hi = 0x01100000u)
{
    int n = 0;
    const float px = rdf(p + 0x428), py = rdf(p + 0x42C), pz = rdf(p + 0x430);
    guest_runs(0x10000000u, 0x20000000u, [&](uint64_t ea, uint64_t len) {
        if (len > 0x440)
            for (uint64_t o = 0; o + 0x440 <= len && n < max; o += 16) {
                const uint32_t a = (uint32_t)(ea + o), vt = rd32(a);
                if (vt < 0x00F00000u || vt >= vt_hi || a == p) continue;
                const float x = rdf(a + 0x428), y = rdf(a + 0x42C), z = rdf(a + 0x430);
                if (!(fabsf(x - px) < radius && fabsf(z - pz) < radius && fabsf(y - py) < 20.0f)) continue;
                if (x == 0.0f && z == 0.0f) continue;
                out[n++] = { a, vt, x, y, z };
            }
        return n < max;
    });
    return n;
}

// The game's own actors within `radius` of the hero (and 20 units in height): its actor manager's list -- every
// character, the bosses and what they throw among them, nothing else (M11.1b; the heap scan above steps 16 bytes and
// missed objects on other alignments -- the bosses among them: their fights logged nothing). gActorManager is a
// static object at 0x029B71A0 (read through Lua's actor_manager.gActorManager, its userdata's payload: build/m11's
// fps_bosses run, 2026-11-17); CActorManager holds 1024 entries of 8 bytes from its start, each an actor at +4
// (CActorManager::getActor, 0x000A2200). The player's object left out.
const uint32_t kActorManager = PA_RT(0x029B71A0u);

int list_near(uint32_t p, float radius, Near* out, int max)
{
    const uint32_t mgr = kActorManager;
    const float px = rdf(p + 0x428), py = rdf(p + 0x42C), pz = rdf(p + 0x430);
    int n = 0;
    for (uint32_t i = 0; i < 1024 && n < max; i++) {
        const uint32_t a = rd32(mgr + 8 * i + 4);
        if (a < 0x00010000u || a >= 0x30000000u || a == p) continue;
        const uint32_t vt = rd32(a);
        if (vt < 0x00F00000u || vt >= 0x01100000u) continue;
        const float x = rdf(a + 0x428), y = rdf(a + 0x42C), z = rdf(a + 0x430);
        if (!(fabsf(x - px) < radius && fabsf(z - pz) < radius && fabsf(y - py) < 20.0f)) continue;
        if (x == 0.0f && z == 0.0f) continue;
        out[n++] = { a, vt, x, y, z };
    }
    return n;
}

// actors.trigger (a drive's `actors` step): the characters within 40 units of
// the hero counted now, into actors.txt -- "n=<all> c<vtable>=<count>
// hp<vtable>=<summed +0x5B8> ...": the player's life field, which characters
// share the layout of. Read by tests/drive.py at a segment's ends, outside
// the measured frames (the scan reads the whole heap).
void actors_now(uint32_t p)
{
    static Near found[256];
    const int n = p && rd32(p) == kPlayerVtable ? scan_near(p, 40.0f, found, 256) : 0;
    struct Cls { uint32_t vt, count; uint64_t hp; };
    std::vector<Cls> cls;
    for (int i = 0; i < n; i++) {
        size_t k = 0;
        while (k < cls.size() && cls[k].vt != found[i].vt) k++;
        if (k == cls.size()) cls.push_back({ found[i].vt, 0, 0 });
        cls[k].count++;
        const uint32_t hp = rd32(found[i].ea + kPlayerLife);
        cls[k].hp += hp < 0x10000 ? hp : 0;
    }
    if (FILE* f = fopen("actors.tmp", "w")) {
        fprintf(f, "n=%d", n);
        for (const Cls& c : cls) fprintf(f, " c%X=%u hp%X=%llu", c.vt, c.count, c.vt, (unsigned long long)c.hp);
        fprintf(f, "\n");
        // Then each one with life left: "a <vtable> <x> <z> <life>" (a drive's
        // `fight` walks to the nearest of a class and swings).
        for (int i = 0; i < n; i++) {
            const uint32_t hp = rd32(found[i].ea + kPlayerLife);
            if (hp && hp < 0x10000) fprintf(f, "a %X %.2f %.2f %u\n", found[i].vt, found[i].x, found[i].z, hp);
        }
        // And every one, life or not: "o <vtable> <x> <y> <z>" (chests,
        // switches, doors: what a route has to walk up to; `actors list`).
        for (int i = 0; i < n; i++)
            fprintf(f, "o %X %.2f %.2f %.2f\n", found[i].vt, found[i].x, found[i].y, found[i].z);
        fclose(f);
        remove("actors.txt");
        rename("actors.tmp", "actors.txt");
    }
}

// The guest's frame counter (one of the words that count a frame each,
// tests/fps_check.py): how far the game itself got, whatever the host did.
const uint32_t kFrames = PA_RT(0x02CF3570);
// Two words that change when the system menu opens (find_state differ on
// tests/scripts/find_menu.drive's snapshots: the same in four snapshots in
// play, the same in two with the menu open): 3 in play, 1 in the menu; 11 in
// play, 3 in the menu. Reported raw ("menu", "scene") until the other screens'
// values are known (docs/HANDOFF.md, "Debugging tools").
const uint32_t kMenuWord = PA_RT(0x02B399C0), kSceneWord = PA_RT(0x02B399A4);

void state_loop()
{
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const uint32_t life = player_life(), topups = g_topups.load(), area = rd32(kArea);
        const float x = rdf(kCameraX), z = rdf(kCameraZ);
        const unsigned long long steps = dotheroes_phys_steps();
        const uint64_t t = ps3_ft_now();
        const uint32_t p = g_player.load();
        const bool known = p && rd32(p) == kPlayerVtable;
        const float hx = known ? rdf(p + 0x428) : 0.0f, hy = known ? rdf(p + 0x42C) : 0.0f,
                    hz = known ? rdf(p + 0x430) : 0.0f;
        if (PS3_FT_ON()) {
            uint32_t xb, zb;
            memcpy(&xb, &x, 4); memcpy(&zb, &z, 4);
            ps3_ft_span(PS3_FT_GAME_STATE, (life & 0xFF) | (area & 0xFF) << 8 | (topups < 0xFFFF ? topups : 0xFFFF) << 16,
                        xb, zb, t, t);
        }
        if (FILE* f = fopen("state.tmp", "w")) {
            fprintf(f, "%.3f %u %.2f %.2f %llu %u %u %.2f %.2f %.2f %u %u %u\n", (double)(int64_t)(t - g_ps3_ft.base) / 1e9,
                    life, x, z, steps, topups, area, hx, hy, hz, rd32(kMenuWord), rd32(kSceneWord), rd32(kFrames));
            fclose(f);
            remove("state.txt");
            rename("state.tmp", "state.txt");
        }
        static Trigger actors_trigger = { "actors.trigger", false };
        if (seen_trigger(actors_trigger)) {   // removed after actors.txt is written: the drive's sign it is complete
            actors_now(p);
            done_trigger(actors_trigger);
        } else if (actors_trigger.lingering) {
            done_trigger(actors_trigger);
        }
    }
}

// DOTHEROES_DEV_PLAYER_LOG=1 (or =<bytes>): every 4 ms while the player's object
// is known, its first 0x1000 bytes (or <bytes>) appended to player.bin -- records
// of (u64 ns on the trace's clock, u32 ea, u32 size, little-endian) then the
// object's bytes as the guest has them -- for timing what the hero does at
// different frame rates (tests/fps_check.py). About 1 MB a second; flushed
// every half second, since a test's end kills the game.
uint32_t g_player_log_bytes;

void player_log_loop()
{
    FILE* f = fopen("player.bin", "wb");
    if (!f) return;
    std::vector<uint8_t> buf(g_player_log_bytes);
    for (unsigned tick = 1;; tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        const uint32_t p = g_player.load();
        if (p && rd32(p) == kPlayerVtable) {
            const uint64_t t = ps3_ft_now() - g_ps3_ft.base;
            const uint32_t n = g_player_log_bytes;
            memcpy(buf.data(), vm_base + p, n);
            fwrite(&t, 8, 1, f); fwrite(&p, 4, 1, f); fwrite(&n, 4, 1, f); fwrite(buf.data(), 1, n, f);
        }
        if (tick % 125 == 0) fflush(f);
    }
}

// DOTHEROES_DEV_ACTOR_LOG=1: the other characters near the hero -- enemies,
// say -- for timing their movement at different frame rates
// (tests/actor_steps.py). Characters share the player's layout: a class
// vtable at +0 (the game's .data, 0x00F00000-0x01100000) and the position at
// +0x428/+0x42C/+0x430, which the movers write (func_000A7C78). About once a
// second the heap is scanned for such objects within 40 units of the hero
// (up to 64; the player's own object left out); every 4 ms each one's
// position, when it changed, is appended to actors.bin: records of (u64 ns
// on the trace's clock, u32 ea, u32 vtable, f32 x, y, z), little-endian.
// With DOTHEROES_DEV_ACTOR_BIRTHS=1 also a record (vtable | 0x80000000) when
// an object first appears in the list: creations counted (fps_boss_attacks.py).
// Flushed every half second.
constexpr int kMaxActors = 160;

void actor_log_loop()
{
    FILE* f = fopen("actors.bin", "wb");
    if (!f) return;
    static Near actors[kMaxActors];
    int n = 0;
    // =1: rescan every second; =<ms> above 1: that often. The game's own actor
    // list (list_near: the bosses too); DOTHEROES_DEV_ACTOR_SCAN=1 the earlier
    // heap scan (only the classes below 0x01000000: near the world's origin --
    // the boss's room -- the heap's other small floats passed the position
    // test and filled the list, 2026-11-09).
    const char* e = getenv("DOTHEROES_DEV_ACTOR_LOG");
    const int ms = e ? atoi(e) : 1;
    const unsigned every = ms > 1 ? (unsigned)(ms / 4 > 0 ? ms / 4 : 1) : 250u;
    const char* bs = getenv("DOTHEROES_DEV_ACTOR_BIRTHS");
    const bool births = bs && *bs == '1';
    const char* hs = getenv("DOTHEROES_DEV_ACTOR_SCAN");
    const bool heap_scan = hs && atoi(hs) == 1;
    for (unsigned tick = 0;; tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        const uint32_t p = g_player.load();
        if (!p || rd32(p) != kPlayerVtable) continue;
        if (tick % every == 0) {   // rescan
            static Near prev[kMaxActors];
            const int pn = n;
            if (births)
                for (int i = 0; i < pn; i++) prev[i] = actors[i];
            n = heap_scan ? scan_near(p, 40.0f, actors, kMaxActors, 0x01000000u) : list_near(p, 40.0f, actors, kMaxActors);
            // DOTHEROES_DEV_ACTOR_BIRTHS=1: an object not in the last list gets a record at once, its vtable's top bit
            // set -- a stationary object (a boss's attack helper at the world's origin) is otherwise never written,
            // so creations can only be counted this way (beta.7's timing audit, docs/BETA7_TIMING.md section 9)
            if (births) {
                const uint64_t t0 = ps3_ft_now() - g_ps3_ft.base;
                for (int i = 0; i < n; i++) {
                    bool seen = false;
                    for (int j = 0; j < pn && !seen; j++) seen = prev[j].ea == actors[i].ea && prev[j].vt == actors[i].vt;
                    if (seen) continue;
                    const uint32_t mark = actors[i].vt | 0x80000000u;
                    fwrite(&t0, 8, 1, f); fwrite(&actors[i].ea, 4, 1, f); fwrite(&mark, 4, 1, f);
                    fwrite(&actors[i].x, 4, 1, f); fwrite(&actors[i].y, 4, 1, f); fwrite(&actors[i].z, 4, 1, f);
                }
            }
        }
        const uint64_t t = ps3_ft_now() - g_ps3_ft.base;
        for (int i = 0; i < n; i++) {
            Near& a = actors[i];
            if (rd32(a.ea) != a.vt) continue;
            const float x = rdf(a.ea + 0x428), y = rdf(a.ea + 0x42C), z = rdf(a.ea + 0x430);
            if (x == a.x && y == a.y && z == a.z) continue;
            a.x = x; a.y = y; a.z = z;
            fwrite(&t, 8, 1, f); fwrite(&a.ea, 4, 1, f); fwrite(&a.vt, 4, 1, f);
            fwrite(&x, 4, 1, f); fwrite(&y, 4, 1, f); fwrite(&z, 4, 1, f);
        }
        if (tick % 125 == 0) fflush(f);
    }
}

// DOTHEROES_DEV_FIELD_LOG=<vtable>[,<vtable>...]:<offset>[,<offset>...] (hex):
// chosen words of every object of those classes -- a boss's state, counters and
// timers, whose layout differs from class to class -- for timing them in real
// seconds at different frame rates (2026-11-09, tests/boss_timing.py). The heap
// (0x10000000-0x20000000, 16-aligned) is scanned for the classes every 200 ms;
// every 2 ms each object's words are read and, when any changed, appended to
// fields.bin: (u64 ns on the trace's clock, u32 ea, u32 vtable, u32 words[N]),
// little-endian, the words as the guest holds them (a float's bits, unconverted).
// fields.txt gives the offsets. Flushed every half second.
constexpr int kMaxFieldObjs = 128, kMaxFields = 32;
uint32_t g_field_vt[8], g_field_off[kMaxFields];
int g_field_nvt, g_field_n;

int scan_classes(uint32_t* out, int max)
{
    int n = 0;
    guest_runs(0x10000000u, 0x20000000u, [&](uint64_t ea, uint64_t len) {
        if (len > 0x1000)
            for (uint64_t o = 0; o + 0x1000 <= len && n < max; o += 16) {
                const uint32_t a = (uint32_t)(ea + o), vt = rd32(a);
                for (int i = 0; i < g_field_nvt; i++)
                    if (vt == g_field_vt[i]) { out[n++] = a; break; }
            }
        return n < max;
    });
    return n;
}

void field_log_loop()
{
    FILE* f = fopen("fields.bin", "wb");
    if (!f) return;
    if (FILE* h = fopen("fields.txt", "w")) {
        for (int i = 0; i < g_field_n; i++) fprintf(h, "%X ", g_field_off[i]);
        fprintf(h, "\n");
        fclose(h);
    }
    static uint32_t objs[kMaxFieldObjs], last[kMaxFieldObjs][kMaxFields];
    int n = 0;
    for (unsigned tick = 0;; tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (tick % 100 == 0) {
            static uint32_t found[kMaxFieldObjs];
            const int m = scan_classes(found, kMaxFieldObjs);
            for (int i = 0; i < m; i++) {
                int k = 0;
                while (k < n && objs[k] != found[i]) k++;
                if (k == n && n < kMaxFieldObjs) { objs[n] = found[i]; memset(last[n], 0, sizeof last[n]); n++; }
            }
        }
        const uint64_t t = ps3_ft_now() - g_ps3_ft.base;
        for (int i = 0; i < n; i++) {
            const uint32_t vt = rd32(objs[i]);
            bool cls = false;
            for (int v = 0; v < g_field_nvt; v++) cls |= vt == g_field_vt[v];
            if (!cls) continue;
            uint32_t w[kMaxFields];
            for (int k = 0; k < g_field_n; k++) w[k] = rd32(objs[i] + g_field_off[k]);
            if (!memcmp(w, last[i], sizeof(uint32_t) * g_field_n)) continue;
            memcpy(last[i], w, sizeof(uint32_t) * g_field_n);
            fwrite(&t, 8, 1, f); fwrite(&objs[i], 4, 1, f); fwrite(&vt, 4, 1, f); fwrite(w, 4, g_field_n, f);
        }
        if (tick % 250 == 0) fflush(f);
    }
}

// DOTHEROES_DEV_WATCH=<hex offset>: who writes a field of the player's object.
// When a drive script touches watch.trigger (the player known), the runtime's
// second store watch -- g_barrier_sync_watch, which logs stores to its base +
// 0x40..0xC0 as "[sync-write] +<off> <- <value> (w<width>) guest-fn=<fn>", the
// first 48 -- is set to cover 0x80 bytes of the object from <offset>: the
// printed +<off> is 0x40 above <offset>'s. The lifted code's inline stores do
// not look at that watch, so with DOTHEROES_DEV_WATCH set they are turned off
// before the guest starts (vm_inline_st_ok, as the runtime's own store
// diagnostics do): every store then reaches the runtime's hooks, which read the
// watch on each one, and it can be armed from this thread at any time.
extern "C" uint32_t g_barrier_sync_watch;
extern "C" int vm_inline_st_ok;
uint32_t g_watch_offset;

void watch_loop()
{
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const uint32_t p = g_player.load();
        static Trigger watch_trigger = { "watch.trigger", false };
        if (!p || !take_trigger(watch_trigger)) continue;
        g_barrier_sync_watch = p + g_watch_offset - 0x40;
        fprintf(stderr, "[dev-state] watching stores to the player's +0x%X..+0x%X (%08X) at %.3f s\n", g_watch_offset,
                g_watch_offset + 0x80, p + g_watch_offset, (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
    }
}

#ifdef _WIN32
// The whole committed guest space (cellSpurs's writer stops at 0x20000000; the
// game also keeps state in the system VM and HLE heap areas above it), in the
// same format: records of (u32 ea, u32 size, little-endian) then the bytes.
// Copied in memory first, so the snapshot spans the copy (a few tens of ms;
// its start and end on the trace's clock in t0, t1), not the file's writing.
void memsnap_write(const char* path, uint64_t& t0, uint64_t& t1)
{
    struct Rec { uint32_t ea, len; size_t at; };
    std::vector<Rec> recs;
    std::vector<uint8_t> bytes;
    t0 = ps3_ft_now();
    for (uint64_t ea = 0x10000u; ea < 0xF0000000u; ) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(vm_base + ea, &mbi, sizeof mbi)) break;
        uint64_t len = (uint64_t)((uintptr_t)mbi.BaseAddress + mbi.RegionSize - (uintptr_t)(vm_base + ea));
        if (ea + len > 0xF0000000u) len = 0xF0000000u - ea;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && len < 0xFFFFFFFFu) {
            recs.push_back({ (uint32_t)ea, (uint32_t)len, bytes.size() });
            bytes.insert(bytes.end(), vm_base + ea, vm_base + ea + len);
        }
        ea += len;
    }
    t1 = ps3_ft_now();
    FILE* f = fopen(path, "wb");
    if (!f) return;
    for (const Rec& r : recs) {
        fwrite(&r.ea, 4, 1, f); fwrite(&r.len, 4, 1, f); fwrite(bytes.data() + r.at, 1, r.len, f);
    }
    fclose(f);
}
#endif

void memsnap_loop()
{
    for (unsigned n = 0;; ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        static Trigger snap_trigger = { "memsnap.trigger", false };
        if (!seen_trigger(snap_trigger)) {
            if (snap_trigger.lingering) done_trigger(snap_trigger);
            continue;
        }
        char path[64];
        snprintf(path, sizeof path, "memsnap_%02u.bin", n++);
        uint64_t t0 = ps3_ft_now(), t1 = t0;
#ifdef _WIN32
        memsnap_write(path, t0, t1);
#else
        spurs_snap_write_file(path);
        t1 = ps3_ft_now();
#endif
        done_trigger(snap_trigger);
        fprintf(stderr, "[memsnap] %s at %.3f-%.3f s\n", path, (double)(int64_t)(t0 - g_ps3_ft.base) / 1e9,
                (double)(int64_t)(t1 - g_ps3_ft.base) / 1e9);
    }
}

// DOTHEROES_DEV_STOP=1 (tests/boot_smoke.py sets it): stop.trigger in the
// working directory ends the game the way a test wants -- the frame log
// (DIAG_FRAMES) and the frame trace (PS3_FTRACE) written first, which a
// harness's TerminateProcess would lose (they are otherwise written at their
// set time or at exit) -- then the process ends with status 0 without running
// exit handlers (other threads are mid-frame).
// quit.trigger instead: the game asked to exit as closing the window asks it
// (ps3_host_quit: REQUEST_EXITGAME to its sysutil callbacks, a grace period)
// -- the game's own shutdown path, for the tests of what runs there (the
// water's, the waver's teardown), ending as the game's own end ends
// (dotheroes_end, below).
extern "C" void nsm_host_pause(int on);          // native/audio/sound_manager.cpp
// M10.2 (docs/M10_PLAN.md): the game held (1) or released (0) by its host -- its in-game menu: the guest's clocks
// stand still and its render thread waits at its next flip (ps3emu/guest_pause.h), and the sound output pauses
extern "C" void dotheroes_host_pause(int on)
{
    if (!!on == !!ps3_guest_paused()) return;
    // held: the game first, then its sound; released: the sound first, so the game's next frame finds it running
    if (on) ps3_guest_pause_set(1);
    nsm_host_pause(on);
    if (!on) ps3_guest_pause_set(0);
    fprintf(stderr, "[pause] the game %s (held %.3f s in all)\n", on ? "held" : "released",
            (double)ps3_guest_paused_ns() / 1e9);
}
extern "C" void ps3_host_quit(const char* why);   // cellSysutil.c

// M11.1b (B-010): the process's end, for a test's stop and for the game's own end alike (main.cpp's
// g_ps3_exit_hook: the game's sys_process_exit, the host quit's fallback): the logs the trace keeps, the shader
// cache, the native renderer's drain (its thread stopped, its batches complete) and report, each native task's
// counts, the flip's reports -- then the process ended with `code`, without exit()'s handlers and destructors: those
// ran while the renderer, the movie's decoder and the game's other threads still used what they tore down (the heap
// corrupted, or an access violation, at about one game-ended exit in five). Once: a second caller waits for the
// first to end the process.
extern "C" void dotheroes_end(int code)
{
    static std::atomic<int> once{0};
    if (once.exchange(1))
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    // beta.7: what the game switched of Windows' HDR put back first (exit()'s handlers do not run here); its
    // watchdog does it after a crash
    if (rsx_vulkan_backend_hdr_release) rsx_vulkan_backend_hdr_release("the game ended");
    if (__atomic_load_n(&g_ps3_osd_log.on, __ATOMIC_ACQUIRE) == 1) ps3_osd_log_write();
    if (__atomic_load_n(&g_ps3_ft.on, __ATOMIC_ACQUIRE) == 2) ps3_ft_dump();
    rsx_vulkan_cache_save();   // the shader cache's pipelines (a no-op without one)
    if (g_dotheroes_stop_hook) g_dotheroes_stop_hook();
    if (g_dotheroes_phys_log_write) g_dotheroes_phys_log_write();
    if (g_dotheroes_paircache_report) g_dotheroes_paircache_report();
    if (g_dotheroes_sweep_report) g_dotheroes_sweep_report();
    if (g_dotheroes_interp_write) g_dotheroes_interp_write();
    phys_direct_report();      // phys_direct.cpp: its counts (atexit does not run past TerminateProcess)
    inflate_direct_report();   // inflate_direct.cpp: the same for the map packs
    water_task_report();       // water_task.cpp: the water's steps (with DOTHEROES_NATIVE_WATER)
    ppu_promo_report();        // promo_check.cpp: a PPU_PROMO_CHECK build's count (else nothing)
    dev_waver_report();        // phys_hooks.cpp: DOTHEROES_DEV_WAVER's starts and frame times
    waver_game_report();       // waver_game.cpp: the waver's native frames or its check
    cellGcm_flip_wake_report();      // ps3recomp cellGcmSys.c: the flip's completion to the next frame
#ifdef _WIN32
    sys_timer_flip_wait_report();    // ps3recomp sys_timer.c: how the flip waits slept
#endif
    fflush(NULL);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#else
    _Exit(code);
#endif
}

void stop_loop()
{
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        // pause.trigger (tests): the game held as the in-game menu holds it, or released (dotheroes_host_pause)
        static Trigger pause_trigger = { "pause.trigger", false };
        if (take_trigger(pause_trigger)) {
            dotheroes_host_pause(!ps3_guest_paused());
            continue;
        }
        if (FILE* q = fopen("quit.trigger", "rb")) {
            fclose(q);
            remove("quit.trigger");
            fprintf(stderr, "[dev-state] quit.trigger at %.3f s: the game asked to exit, as closing the window does\n",
                    (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
            ps3_host_quit("quit.trigger");
            continue;
        }
        FILE* t = fopen("stop.trigger", "rb");
        if (!t) continue;
        fclose(t);
        remove("stop.trigger");
        fprintf(stderr, "[dev-state] stop.trigger at %.3f s: writing the logs, then exiting\n",
                (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
        dotheroes_end(0);
    }
}

// DOTHEROES_DEV_RECORD=1: a play session's record for deriving a test route,
// record.log, one event a line on the trace's clock: "<s> in <PS3 button mask>
// <stick x> <stick y>" at every change of the controller (XInput, mapped as
// cellPad maps SDL's: A CROSS, B CIRCLE, X SQUARE, Y TRIANGLE, the stick 0-255
// with 128 centred, changes under 16 ignored) or of the keyboard's game keys
// while the window has the focus; "<s> area <n> <x> <y> <z>" on entering a field
// area, "<s> life <n>" when the life changes, "<s> pos <area> <x> <y> <z>" every
// second while the hero is known (the player object's position), "<s> mark <n>"
// for each hitch mark. Replaying the inputs would not reproduce a session
// (enemies, loads and timing vary); the positions and areas are the route.
std::mutex g_record_mu;
FILE* g_record;

void record_line(const char* fmt, ...)
{
    if (!g_record) return;
    std::lock_guard<std::mutex> lock(g_record_mu);
    fprintf(g_record, "%.3f ", (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_record, fmt, ap);
    va_end(ap);
    fputc('\n', g_record);
}

#ifdef _WIN32
bool our_window_focused();

uint32_t keyboard_mask()
{
    static const struct { int vk; uint32_t btn; } map[] = {   // cellPad's keyboard map
        { VK_UP, 0x0010 }, { VK_DOWN, 0x0040 }, { VK_LEFT, 0x0080 }, { VK_RIGHT, 0x0020 }, { 'Z', 0x4000 },
        { 'X', 0x2000 }, { 'A', 0x8000 }, { 'S', 0x1000 }, { 'Q', 0x0400 }, { 'W', 0x0800 }, { '1', 0x0100 },
        { '2', 0x0200 }, { VK_RETURN, 0x0008 }, { VK_TAB, 0x0001 },
    };
    uint32_t m = 0;
    if (our_window_focused())
        for (const auto& k : map)
            if (GetAsyncKeyState(k.vk) & 0x8000) m |= k.btn;
    return m;
}
#endif

void record_loop()
{
#ifdef _WIN32
    typedef DWORD(WINAPI * GetStateFn)(DWORD, XINPUT_STATE*);
    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    if (!xi) xi = LoadLibraryA("xinput9_1_0.dll");
    const GetStateFn get_state = xi ? (GetStateFn)(void*)GetProcAddress(xi, "XInputGetState") : nullptr;
    static const struct { WORD x; uint32_t btn; } pad_map[] = {
        { XINPUT_GAMEPAD_DPAD_UP, 0x0010 }, { XINPUT_GAMEPAD_DPAD_DOWN, 0x0040 }, { XINPUT_GAMEPAD_DPAD_LEFT, 0x0080 },
        { XINPUT_GAMEPAD_DPAD_RIGHT, 0x0020 }, { XINPUT_GAMEPAD_START, 0x0008 }, { XINPUT_GAMEPAD_BACK, 0x0001 },
        { XINPUT_GAMEPAD_LEFT_THUMB, 0x0002 }, { XINPUT_GAMEPAD_RIGHT_THUMB, 0x0004 },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, 0x0400 }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, 0x0800 },
        { XINPUT_GAMEPAD_A, 0x4000 }, { XINPUT_GAMEPAD_B, 0x2000 }, { XINPUT_GAMEPAD_X, 0x8000 },
        { XINPUT_GAMEPAD_Y, 0x1000 },
    };
#endif
    uint32_t last_mask = ~0u, last_area = ~0u, last_life = ~0u;
    int last_x = -100, last_y = -100;
    for (unsigned tick = 0;; tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint32_t mask = 0;
        int x = 128, y = 128;
#ifdef _WIN32
        for (DWORD u = 0; get_state && u < 4; u++) {
            XINPUT_STATE s;
            if (get_state(u, &s) != ERROR_SUCCESS) continue;
            for (const auto& m : pad_map)
                if (s.Gamepad.wButtons & m.x) mask |= m.btn;
            if (s.Gamepad.bLeftTrigger > 23) mask |= 0x0100;
            if (s.Gamepad.bRightTrigger > 23) mask |= 0x0200;
            x = (s.Gamepad.sThumbLX + 32768) >> 8;
            y = (32767 - s.Gamepad.sThumbLY) >> 8;
            break;
        }
        mask |= keyboard_mask();
#endif
        if (mask != last_mask || abs(x - last_x) >= 16 || abs(y - last_y) >= 16) {
            record_line("in %04X %d %d", mask, x, y);
            last_mask = mask; last_x = x; last_y = y;
        }
        if (tick % 10) continue;
        const uint32_t p = g_player.load();
        const bool known = p && rd32(p) == kPlayerVtable;
        const uint32_t area = rd32(kArea), life = player_life();
        const float hx = known ? rdf(p + 0x428) : 0.0f, hy = known ? rdf(p + 0x42C) : 0.0f,
                    hz = known ? rdf(p + 0x430) : 0.0f;
        if (area != last_area) record_line("area %u %.2f %.2f %.2f", area, hx, hy, hz);
        if (life != last_life) record_line("life %u", life);
        last_area = area; last_life = life;
        if (tick % 100 == 0) {
            if (known) record_line("pos %u %.2f %.2f %.2f", area, hx, hy, hz);
            std::lock_guard<std::mutex> lock(g_record_mu);
            fflush(g_record);
        }
    }
}

// the developer keys (DOTHEROES_DEV_KEYS) on every system (M11.4: Windows only before): Windows reads them as it did
// (GetAsyncKeyState while the game's window is in front, XInput for L3+R3); elsewhere the runtime's SDL state does
// (cellPad_host_fkeys, focus-gated; cellPad_host_buttons for any controller's L3+R3)
#ifndef _WIN32
extern "C" uint32_t cellPad_host_fkeys(void);
extern "C" uint32_t cellPad_host_buttons(uint32_t* ly);
#endif

void mark(unsigned& n, uint32_t who)
{
    n++;
    const uint64_t t = ps3_ft_now();
    if (PS3_FT_ON()) ps3_ft_span(PS3_FT_MARK, who, n, 0, t, t);
    record_line("mark %u", n);
    fprintf(stderr, "[mark] %u at %.3f s (%s)\n", n, (double)(int64_t)(t - g_ps3_ft.base) / 1e9,
            who == 1 ? "F8" : who == 2 ? "L3+R3" : who == 4 ? "trace.trigger" : "mark.trigger");
    char text[16];
    snprintf(text, sizeof text, "MARK %u", n);
    ps3_osd_post(text, 1500);
}

#ifdef _WIN32
bool our_window_focused()
{
    DWORD pid = 0;
    const HWND w = GetForegroundWindow();
    return w && GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId();
}
#endif

void keys_loop()
{
#ifdef _WIN32
    typedef DWORD(WINAPI * GetStateFn)(DWORD, XINPUT_STATE*);
    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    if (!xi) xi = LoadLibraryA("xinput9_1_0.dll");
    const GetStateFn get_state = xi ? (GetStateFn)(void*)GetProcAddress(xi, "XInputGetState") : nullptr;
    const WORD sticks = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
    auto fkey = [](int f) { return (GetAsyncKeyState(VK_F1 + f - 1) & 0x8000) != 0; };
#else
    uint32_t fk = 0;
    auto fkey = [&fk](int f) { return (fk >> (f - 1) & 1u) != 0; };
#endif
    bool f8 = false, f7 = false, pad = false, f9 = false, f6 = false;
    unsigned n = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        static Trigger mark_trigger = { "mark.trigger", false }, trace_trigger = { "trace.trigger", false };
        if (take_trigger(mark_trigger)) mark(n, 3);
        // trace.trigger: the RSX frame trace starts at the next flip (with
        // RSX_FRAME_TRACE=arm:<frames>:<path>; ps3recomp 0110) -- a drive
        // script's way to trace the frames of a moment it reaches
        if (take_trigger(trace_trigger)) {
#ifndef DOTHEROES_NATIVE_RELEASE
            rsx_frame_trace_arm();   // the release has no frame trace (no walker)
#endif
            mark(n, 4);
        }
        const uint32_t p = g_player.load();
        FILE* lt = g_dev_changes_ok && p && rd32(p) == kPlayerVtable ? fopen("life.trigger", "rb") : nullptr;
        if (lt) {
            unsigned life = 0;
            if (fscanf(lt, "%u", &life) != 1 || !life) life = 1;
            fclose(lt);
            remove("life.trigger");
            wr32(p + kPlayerLife, life);
            wr32(kLife, life);
            wr32(kLifeShown, life);
            fprintf(stderr, "[dev-state] life set to %u half apples at %.3f s\n", life,
                    (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
        }
        FILE* pt = g_dev_changes_ok && p && rd32(p) == kPlayerVtable ? fopen("pos.trigger", "rb") : nullptr;
        if (pt) {
            float x = 0.0f, z = 0.0f;
            const bool ok = fscanf(pt, "%f %f", &x, &z) == 2;
            fclose(pt);
            remove("pos.trigger");
            if (ok) {
                wrf(p + 0x428, x);
                wrf(p + 0x430, z);
                fprintf(stderr, "[dev-state] hero placed at (%.3f, %.3f) at %.3f s\n", x, z,
                        (double)(int64_t)(ps3_ft_now() - g_ps3_ft.base) / 1e9);
            }
        }
#ifdef _WIN32
        if (!our_window_focused()) { f8 = f7 = pad = f9 = f6 = false; continue; }
        bool pad_now = false;
        for (DWORD u = 0; get_state && u < 4 && !pad_now; u++) {
            XINPUT_STATE s;
            pad_now = get_state(u, &s) == ERROR_SUCCESS && (s.Gamepad.wButtons & sticks) == sticks;
        }
#else
        fk = cellPad_host_fkeys();   // 0 while the game's window does not have the keyboard
        const uint32_t l3r3 = (1u << 1) | (1u << 2);   // cellPad_host_buttons' L3 and R3
        const bool pad_now = (cellPad_host_buttons(nullptr) & l3r3) == l3r3;
#endif
        const bool f8_now = fkey(8), f7_now = fkey(7);
        if (f8_now && !f8) mark(n, 1);
        if (pad_now && !pad) mark(n, 2);
        if (f7_now && !f7) ps3_osd_fps_set_mode((ps3_osd_fps_mode() + 1) % 3);
        const bool f9_now = fkey(9);
        if (f9_now && !f9) {
            // the game's vibration setting: the byte its vibrate function (func_00035228) tests, at its pad
            // manager (the word at 0x01021CE4: TOC 0x01028658 - 0x6974) + 0x458; nonzero: on
            static const uint32_t kMgrSlot = PA_RT(0x01021CE4u);   // read once (port/program_addrs.h)
            const uint32_t mgr = rd32(kMgrSlot);
            const int on = mgr ? (int)vm_base[mgr + 0x458u] : -1;
            fprintf(stderr, "[dev-keys] F9: rumble test pulse; the game's vibration setting %s (byte %d)\n",
                    on < 0 ? "not readable yet" : on ? "on" : "off", on);
            cellPad_dev_rumble_pulse(600);
        }
        const bool f6_now = fkey(6);
        if (f6_now && !f6 && g_dev_credits_request) g_dev_credits_request();
        f8 = f8_now; f7 = f7_now; pad = pad_now; f9 = f9_now; f6 = f6_now;
    }
}

#ifdef _WIN32
// DOTHEROES_DEV_HWWATCH=<ea>[:w][,<ea>[:w]...]@<start s>,<seconds> (R8): who reads and
// writes up to four guest words. The CPU's debug registers watch each word (4
// bytes, aligned; :w writes only, else reads and writes) on every thread of the
// process from <start s> after start-up for <seconds>; threads started meanwhile
// are armed within 200 ms. A watched access traps after its instruction; the
// handler counts it by that instruction and its caller (one frame unwound) and
// by whether the word's value changed since the last access seen (a write that
// changed it) or not (a read, or a write of the same value). At the end the
// watch is cleared and hwwatch.txt written, symbolized through the PDB: a lifted
// function's name, func_XXXXXXXX, is the guest function. Development only: a
// trap costs microseconds, so a word read thousands of times a frame slows the game.
namespace hww {
struct Hit { std::atomic<uint64_t> rip, caller; std::atomic<uint32_t> changed, same; };
constexpr unsigned kSlots = 2048;
Hit g_hits[4][kSlots];
uint32_t g_ea[4];
bool g_write_only[4];
unsigned g_n;
std::atomic<uint32_t> g_last[4];
std::atomic<int> g_on{ 0 };
std::atomic<uint32_t> g_full{ 0 };

void count(unsigned i, uint64_t rip, uint64_t caller, bool changed)
{
    uint64_t h = (rip ^ (caller * 0x9E3779B97F4A7C15ull)) * 0xFF51AFD7ED558CCDull;
    for (unsigned k = 0; k < kSlots; k++) {
        Hit& s = g_hits[i][(h + k) & (kSlots - 1)];
        uint64_t r = s.rip.load(std::memory_order_acquire);
        if (r == 0) {
            uint64_t z = 0;
            if (s.rip.compare_exchange_strong(z, rip)) { s.caller.store(caller, std::memory_order_release); r = rip; }
            else r = z;
        }
        if (r == rip) {
            uint64_t c;
            while ((c = s.caller.load(std::memory_order_acquire)) == 0) {}
            if (c != caller) continue;
            (changed ? s.changed : s.same).fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_full.fetch_add(1, std::memory_order_relaxed);
}

// The handler reads the watched words itself, with the thread's debug registers
// still live: that read traps again, inside the handler. The nested trap is
// dropped (and the first one counted) by this flag.
thread_local int t_in_handler;

LONG CALLBACK veh(EXCEPTION_POINTERS* x)
{
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !g_on.load(std::memory_order_relaxed))
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = x->ContextRecord;
    const DWORD64 st = c->Dr6 & 0xF;
    if (!st) return EXCEPTION_CONTINUE_SEARCH;
    if (t_in_handler) { c->Dr6 = 0; return EXCEPTION_CONTINUE_EXECUTION; }
    struct Guard { Guard() { t_in_handler = 1; } ~Guard() { t_in_handler = 0; } } guard;
    uint64_t caller = 1;   // 1: not unwound
    {
        CONTEXT u = *c;
        DWORD64 base = 0;
        if (PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(u.Rip, &base, nullptr)) {
            PVOID hd = nullptr; DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, f, &u, &hd, &est, nullptr);
            caller = u.Rip ? u.Rip : 1;
        }
    }
    for (unsigned i = 0; i < g_n; i++) {
        if (!(st & (1u << i))) continue;
        uint32_t v;
        memcpy(&v, vm_base + g_ea[i], 4);
        const bool changed = g_last[i].exchange(v, std::memory_order_relaxed) != v;
        count(i, c->Rip, caller, changed);
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Arms (dr7 != 0) or clears one thread's debug registers.
bool set_thread(DWORD tid, DWORD64 dr7)
{
    HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, tid);
    if (!h) return false;
    bool ok = false;
    if (SuspendThread(h) != (DWORD)-1) {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(h, &c)) {
            DWORD64* dr[4] = { &c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3 };
            for (unsigned i = 0; i < 4; i++) *dr[i] = dr7 && i < g_n ? (DWORD64)(uintptr_t)(vm_base + g_ea[i]) : 0;
            c.Dr6 = 0;
            c.Dr7 = dr7;
            ok = SetThreadContext(h, &c) != 0;
        }
        ResumeThread(h);
    }
    CloseHandle(h);
    return ok;
}

void loop(double start_s, double secs)
{
    std::this_thread::sleep_for(std::chrono::milliseconds((long long)(start_s * 1000)));
    DWORD64 dr7 = 0;
    for (unsigned i = 0; i < g_n; i++)
        dr7 |= (1ull << (2 * i)) | ((g_write_only[i] ? 1ull : 3ull) << (16 + 4 * i)) | (3ull << (18 + 4 * i));
    for (unsigned i = 0; i < g_n; i++) { uint32_t v; memcpy(&v, vm_base + g_ea[i], 4); g_last[i] = v; }
    AddVectoredExceptionHandler(1, veh);
    g_on = 1;
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    std::vector<DWORD> armed;
    const uint64_t t0 = ps3_ft_now(), t_end = t0 + (uint64_t)(secs * 1e9);
    fprintf(stderr, "[hwwatch] armed at %.3f s for %.0f s\n", (double)(int64_t)(t0 - g_ps3_ft.base) / 1e9, secs);
    while (ps3_ft_now() < t_end) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{ sizeof te };
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            if (std::find(armed.begin(), armed.end(), te.th32ThreadID) != armed.end()) continue;
            if (set_thread(te.th32ThreadID, dr7)) armed.push_back(te.th32ThreadID);
        }
        CloseHandle(snap);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    for (DWORD t : armed) set_thread(t, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g_on = 0;
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);
    auto name = [&](uint64_t a) {
        static char buf[sizeof(SYMBOL_INFO) + 256];
        std::string s;
        if (a <= 1) return std::string("?");
        SYMBOL_INFO* si = (SYMBOL_INFO*)buf;
        memset(buf, 0, sizeof buf);
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 d = 0;
        char out[320];
        if (SymFromAddr(proc, a, &d, si)) snprintf(out, sizeof out, "%s+0x%llX", si->Name, (unsigned long long)d);
        else snprintf(out, sizeof out, "0x%llX", (unsigned long long)a);
        return std::string(out);
    };
    FILE* f = fopen("hwwatch.txt", "w");
    for (unsigned i = 0; i < g_n && f; i++) {
        struct Row { uint32_t changed, same; uint64_t rip, caller; };
        std::vector<Row> rows;
        for (Hit& s : g_hits[i])
            if (s.rip.load()) rows.push_back({ s.changed.load(), s.same.load(), s.rip.load(), s.caller.load() });
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.changed + a.same > b.changed + b.same; });
        fprintf(f, "word %08X (%s), %.0f s from %.3f s: %zu sites\n", g_ea[i], g_write_only[i] ? "writes" : "reads and writes",
                secs, (double)(int64_t)(t0 - g_ps3_ft.base) / 1e9, rows.size());
        for (const Row& r : rows)
            fprintf(f, "  %9u changed %9u same  %s  <-  %s\n", r.changed, r.same, name(r.rip).c_str(), name(r.caller).c_str());
    }
    if (f) { fprintf(f, "table full: %u\n", g_full.load()); fclose(f); }
    fprintf(stderr, "[hwwatch] done: %zu threads armed, hwwatch.txt written\n", armed.size());
}

void start(const char* spec)
{
    const char* at = strchr(spec, '@');
    double start_s = 0, secs = 10;
    if (at) sscanf(at + 1, "%lf,%lf", &start_s, &secs);
    for (const char* p = spec; *p && *p != '@' && g_n < 4; ) {
        char* e;
        const uint32_t ea = (uint32_t)strtoul(p, &e, 16) & ~3u;
        g_write_only[g_n] = *e == ':' && (e[1] == 'w' || e[1] == 'W');
        g_ea[g_n++] = ea;
        while (*e && *e != ',' && *e != '@') e++;
        p = *e == ',' ? e + 1 : e;
    }
    if (!g_n) return;
    std::thread(loop, start_s, secs).detach();
    fprintf(stderr, "[hwwatch] %u words, from %.0f s for %.0f s, into hwwatch.txt\n", g_n, start_s, secs);
}
} // namespace hww
#endif

// A loop that reads guest memory, started once there is some: main() reserves
// it (alloc_guest_vm) after dev_state_init, and a read of vm_base + ea before
// that is a read of ea itself -- life_loop's first, 2 ms in, faulted on
// 0x02B38E0C when the reservation came later than that.
void start_reader(void (*loop)())
{
    std::thread([loop] {
        while (!__atomic_load_n(&vm_base, __ATOMIC_ACQUIRE))
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        loop();
    }).detach();
}

}  // namespace

void dev_state_init()
{
    (void)PS3_FT_ON();   // the trace's clock set before the first record (it is set lazily, at its first use)
    const char* st = getenv("DOTHEROES_DEV_STATE");
    if (st && *st == '1') {
        start_reader(state_loop);
        fprintf(stderr, "[dev-state] state.txt: t_s life x z steps topups area hx hy hz menu scene frames, every 100 ms; "
                        "actors.trigger -> actors.txt\n");
    }
    const char* cd = getenv("DOTHEROES_DEV_CANT_DIE");
    unsigned lo = 0, up = 0;
    if (cd && sscanf(cd, "%u,%u", &lo, &up) == 2 && lo > 0 && up > lo) {
        g_low_life = lo;
        g_top_up = up;
    }
    g_cant_die = g_dev_changes_ok && cd && (*cd == '1' || up > lo);
    const char* ll = getenv("DOTHEROES_DEV_LIFE_LOG");
    g_life_log = ll && *ll == '1';
    const char* pl = getenv("DOTHEROES_DEV_PLAYER_LOG");
    if (pl && *pl && *pl != '0') {
        const unsigned long n = strtoul(pl, nullptr, 0);
        g_player_log_bytes = n > 1 ? (uint32_t)(n + 3) / 4 * 4 : 0x1000;
        start_reader(player_log_loop);
        fprintf(stderr, "[dev-state] player.bin: the player's first 0x%X bytes every 4 ms\n", g_player_log_bytes);
    }
    const char* wa = getenv("DOTHEROES_DEV_WATCH");
    if (wa && *wa) {
        g_watch_offset = (uint32_t)strtoul(wa, nullptr, 16) & ~3u;
        vm_inline_st_ok = 0;   // every store out of line, where the watch is read (watch_loop)
        start_reader(watch_loop);
        fprintf(stderr, "[dev-state] watch.trigger: watch stores to the player's +0x%X..+0x%X\n", g_watch_offset,
                g_watch_offset + 0x80);
    }
    const char* al = getenv("DOTHEROES_DEV_ACTOR_LOG");
    const bool actor_log = al && atoi(al) > 0;
    if (actor_log) {
        start_reader(actor_log_loop);
        fprintf(stderr, "[dev-state] actors.bin: characters near the hero, every 4 ms\n");
    }
    if (const char* fl = getenv("DOTHEROES_DEV_FIELD_LOG")) {
        char* s = const_cast<char*>(fl);
        while (*s && g_field_nvt < 8) {
            g_field_vt[g_field_nvt++] = (uint32_t)strtoul(s, &s, 16);
            if (*s == ',') s++; else break;
        }
        if (*s == ':') s++;
        while (*s && g_field_n < kMaxFields) {
            g_field_off[g_field_n++] = (uint32_t)strtoul(s, &s, 16);
            if (*s == ',') s++; else break;
        }
        if (g_field_nvt && g_field_n) {
            start_reader(field_log_loop);
            fprintf(stderr, "[dev-state] fields.bin: %d classes, %d words each, every 2 ms\n", g_field_nvt, g_field_n);
        }
    }
    const char* rc = getenv("DOTHEROES_DEV_RECORD");
    if (rc && *rc == '1' && (g_record = fopen("record.log", "w")) != nullptr) {
        start_reader(record_loop);
        fprintf(stderr, "[dev-state] record.log: inputs, areas, life, the hero's position every second, marks\n");
    }
    const char* sp = getenv("DOTHEROES_DEV_STOP");
    if (sp && *sp == '1') std::thread(stop_loop).detach();
    if (g_cant_die || g_life_log || (st && *st == '1') || g_player_log_bytes || (wa && *wa) || actor_log || g_record)
        start_reader(life_loop);   // also finds the player, for state.txt, player.bin and the watch
    if (g_cant_die) {
        fprintf(stderr, "[cant-die] on (development only): life of %u half apples or less raised to %u\n", g_low_life, g_top_up);
    }
    const char* e = getenv("DOTHEROES_DEV_MEMSNAP");
    if (e && *e == '1') {
        start_reader(memsnap_loop);
        fprintf(stderr, "[memsnap] watching for memsnap.trigger\n");
    }
#ifdef _WIN32
    if (const char* hw = getenv("DOTHEROES_DEV_HWWATCH"); hw && *hw) hww::start(hw);
#endif
    const char* k = getenv("DOTHEROES_DEV_KEYS");
    if (k && *k == '1') {
        std::thread(keys_loop).detach();
        fprintf(stderr, "[dev-keys] F8 or L3+R3: mark a hitch; F7: frame-rate readout off / text / graph; F9: a rumble "
                "test pulse\n");
    }
}
#else
void dev_state_init() {}
extern "C" uint32_t dev_state_player(void) { return 0; }   // no player search without the dev switches' build
#endif
