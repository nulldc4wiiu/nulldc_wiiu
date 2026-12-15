// Native Wii U entry point, replacing wii/main.cpp (the libogc menu and boot flow).
//
// Files live in sd:/wiiu/nulldc/: data/dc_boot.bin and data/dc_flash.bin (required by the core), nullDC.cfg,
// config.txt (the picker's options) and wiiu.cfg (optional), read once at start:
//   file=<path>       disc image or .elf to boot instead of showing the game picker (relative to sd:/wiiu/nulldc/)
//   picker=0          boot the BIOS (the Dreamcast menu) when no file= is given, instead of showing the game picker
//   fastmem=0|1       fast memory access, overriding the options page
//   rt_width=<n>      the 3D render target's width, 4:3 (default 960; 640 is the Dreamcast's own)
//   disc_files=<n>    GDI track files open at once (default 8; 0: every track kept open, as before)
//   audio_buffer=<ms> the sound queue's target, overriding the options page
//   exp_*             the speed switches the options page sets: exp_gx2_core and exp_aica_thread take a core
//                     (0: the emulator's own, 1: core 0, 2: core 2), the others 0|1 (see README-WiiU.md)
//   g_<name>=<int>    override any int preset from wii/main.cpp, e.g. g_dynarec_preset=0 for the interpreter
//   sdlog=1           write the log to sd:/wiiu/nulldc/log.txt as well (once a second, at most 500 lines a second)
//   sdlog_max_mb=<n>  where log.txt stops (default 16)
//   crash_guard=0     don't stop a crashed game with the "The game crashed" page (see crash_guard_tick)
// Output (stdout/stderr) goes to OSReport; the SD card gets one summary line per run in last_run.txt.
// The emulator runs on the codegen core, where the SH4 JIT's code has to execute.
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include <coreinit/debug.h>
#include <coreinit/event.h>
#include <coreinit/exception.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <proc_ui/procui.h>
#include <whb/gfx.h>
#include <whb/proc.h>
#include <sysapp/launch.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <string>
#include "types.h"
#include "dc/dc.h"
#include "dc/mem/_vmem.h"
#include "dc/mem/sh4_mem.h"
#include "plugins/plugin_manager.h"
#include "dc/sh4/sh4_registers.h"
#include "dc/sh4/rec_v2/ngen.h"
#include "wiiu_codegen.h"
#include "report_wiiu.h"
#include "cheats_wiiu.h"

#define NULLDC_HOME "fs:/vol/external01/wiiu/nulldc/"
static const char home[] = NULLDC_HOME;   // the BIOS files (data/) and relative file= paths

extern void SetApplicationPath(const char *path);
extern int EmuMain(int argc, char *argv[]);
extern u32 wiiu_vblanks, wiiu_renders, wiiu_ta_lists;
bool wiiu_gx2_init();
void wiiu_gx2_frame();
void wiiu_gx2_hide_ui();
void wiiu_gx2_shutdown();
void wiiu_audio_init();
bool wiiu_pick_game(const char *home, char *path, size_t size);
void wiiu_picker_speed_options(const char *home, bool *gfx_core, bool *sound_core, bool *jit_fast, bool *smooth,
                               bool *code_check, int *sound_buffer_ms, int *disc_kbps);
void wiiu_picker_options(const char *home, bool *fastmem, bool *lightgun, int *render_width, bool *keep_pitch);
void wiiu_picker_extra_options(const char *home, int *ratio, int *cable, int *frameskip, int *render_delay);
int wiiu_picker_vmu_mode(const char *home);
void wiiu_gx2_set_render_width(int width);   // present_gx2.cpp
void wiiu_gx2_set_vmu_mode(int mode);        // present_gx2.cpp
extern float wiiu_audio_min_speed;          // audio_wiiu.cpp
extern bool wiiu_audio_fps_limit;           // audio_wiiu.cpp
extern "C" unsigned wiiu_bios_crc32();      // picker_wiiu.cpp
static bool rt_width_set;                    // wiiu.cfg set rt_width: it wins over the picker's option
void wiiu_kpad_init();
extern volatile const char *wiiu_gx2_stage;
extern volatile u32 wiiu_gx2_frames_done;
extern "C" u32 wiiu_audio_queued();

// straight to OSReport, not through stdio, whose lock a crashed or stuck thread may hold
#define WLOG(fmt, ...) OSReport("[nulldc] " fmt "\n", ##__VA_ARGS__)

// ---- crash report ------------------------------------------------------------------------------------
// A fault in a CafeOS app normally stops the whole console on a black screen. These handlers note where it
// happened and park the faulting thread instead, so the watchdog (another core) can report it.
static struct
{
    volatile u32 type;   // 0 none, else OS_EXCEPTION_TYPE_*
    u32 srr0, srr1, dar, dsisr, lr, ctr, cr, core, gpr[32];
    char thread[32];
} crash;

static void park_thread()
{
    for (;;)
        OSSleepTicks(OSSecondsToTicks(60));
}

static BOOL record_crash(OSContext *c, u32 type)
{
    if (!crash.type)
    {
        crash.srr0 = c->srr0;
        crash.srr1 = c->srr1;
        crash.dar = c->dar;
        crash.dsisr = c->dsisr;
        crash.lr = c->lr;
        crash.ctr = c->ctr;
        crash.cr = c->cr;
        crash.core = c->upir;
        for (int i = 0; i < 32; i++)
            crash.gpr[i] = c->gpr[i];
        const char *name = OSGetThreadName(OSGetCurrentThread());
        snprintf(crash.thread, sizeof(crash.thread), "%s", name ? name : "?");
        crash.type = type;
    }
    c->srr0 = (u32)(uintptr_t)park_thread;   // resume the thread in a sleep loop, with the system still alive
    return TRUE;
}
bool wiiu_fastmem_dsi(OSContext *c);   // fastmem_wiiu.cpp: a fastmem access, now patched; retry it
const char *wiiu_fastmem_status();     // fastmem_wiiu.cpp: " fastmem patched N" for the status line, or ""
extern "C" void wiiu_fastmem_failure(u32 *reason, u32 *pc, u32 *insn, u32 *dar);   // wii_driver.cpp
static BOOL on_dsi(OSContext *c) { return wiiu_fastmem_dsi(c) ? TRUE : record_crash(c, OS_EXCEPTION_TYPE_DSI); }
static BOOL on_isi(OSContext *c) { return record_crash(c, OS_EXCEPTION_TYPE_ISI); }
static BOOL on_program(OSContext *c) { return record_crash(c, OS_EXCEPTION_TYPE_PROGRAM); }

static void print_crash()
{
    static const char *names[] = { "", "", "DSI (data access)", "ISI (instruction fetch)", "", "", "PROGRAM (illegal instruction)" };
    void *cg = nullptr;
    uint32_t cg_size = 0;
    OSGetCodegenVirtAddrRange(&cg, &cg_size);
    const u32 cg0 = (u32)(uintptr_t)cg;
    auto where = [&](u32 a) { return a >= cg0 && a < cg0 + cg_size ? "JIT code" : a >= 0x02000000 && a < 0x10000000 ? "app code" : "?"; };
    WLOG("[crash] %s in thread '%s' on core %u", crash.type < 7 ? names[crash.type] : "?", crash.thread, crash.core);
    WLOG("[crash] srr0 %08x (%s)  lr %08x (%s)  ctr %08x  dar %08x  dsisr %08x  srr1 %08x  cr %08x", crash.srr0,
           where(crash.srr0), crash.lr, where(crash.lr), crash.ctr, crash.dar, crash.dsisr, crash.srr1, crash.cr);
    for (int i = 0; i < 32; i += 8)
        WLOG("[crash] r%-2d %08x %08x %08x %08x %08x %08x %08x %08x", i, crash.gpr[i], crash.gpr[i + 1], crash.gpr[i + 2],
               crash.gpr[i + 3], crash.gpr[i + 4], crash.gpr[i + 5], crash.gpr[i + 6], crash.gpr[i + 7]);
    if (crash.srr0 >= cg0 && crash.srr0 < cg0 + cg_size)
    {
        const u32 *p = (const u32 *)(uintptr_t)(crash.srr0 & ~3u);
        WLOG("[crash] code at srr0: %08x %08x [%08x] %08x %08x", p[-2], p[-1], p[0], p[1], p[2]);
    }
    WLOG("[crash] SH4 pc %08x", (u32)next_pc);
    u32 fm_reason, fm_pc, fm_insn, fm_dar;
    wiiu_fastmem_failure(&fm_reason, &fm_pc, &fm_insn, &fm_dar);
    if (fm_reason)   // 1 pc outside the code cache, 2 pool full, 3 shape not recognised, 4 branch out of range
        WLOG("[crash] fastmem refused a patch: reason %u at %08x insn %08x dar %08x", fm_reason, fm_pc, fm_insn, fm_dar);
}

void wiiu_log_flush();   // below, with the log

// a second-by-second report from a thread on another core that waits on nothing the emulator or the GX2 thread
// use, so it still speaks when either of them hangs: what the GX2 thread is doing and since when, and whether the
// emulator moves (vblanks, renders, PC)
// ---- closing: every nullDC thread ends before main() returns ----
// A thread still alive (or finished but not joined) when main() returns hangs the console on the way to the Wii U
// Menu (seen on every exit path: the log reaches "returning from main", then the console freezes).
volatile bool wiiu_threads_quit;
// wakes t (through wake, if it waits on an event) until it ends, up to 1 s, then joins it; false: still running
bool wiiu_join_thread(OSThread *t, OSEvent *wake, const char *what)
{
    if (!t || t->tag != OS_THREAD_TAG)
        return true;   // never started
    wiiu_threads_quit = true;
    for (int i = 0; i < 1000 && !OSIsThreadTerminated(t); i++)
    {
        if (wake)
            OSSignalEvent(wake);
        OSSleepTicks(OSMillisecondsToTicks(1));
    }
    if (!OSIsThreadTerminated(t))
    {
        printf("[wiiu] exit: the %s thread didn't stop\n", what);
        return false;
    }
    OSJoinThread(t, nullptr);
    return true;
}
static OSThread watch_thread;
void wiiu_gx2_threads_stop();   // present_gx2.cpp
void wiiu_disc_reader_stop();   // disc_cache_wiiu.cpp
void aica_thread_stop();        // plugs/nullAICA/aica.cpp
static void stop_threads()
{
    wiiu_threads_quit = true;
    wiiu_gx2_threads_stop();
    wiiu_disc_reader_stop();
    aica_thread_stop();
    wiiu_join_thread(&watch_thread, nullptr, "watchdog");
    printf("[wiiu] exit: helper threads stopped\n");
}

static int watchdog(int, const char **)
{
    const char *last_stage = nullptr;
    u32 last_frames = ~0u, last_vblanks = ~0u, same = 0;
    bool crash_printed = false;
    for (int t = 0; ; t++)
    {
        for (int i = 0; i < 10 && !wiiu_threads_quit; i++)
            OSSleepTicks(OSMillisecondsToTicks(100));
        if (wiiu_threads_quit)
            break;
        if (crash.type && !crash_printed)
        {
            print_crash();
            crash_printed = true;
        }
        wiiu_log_flush();   // once a second, and right after a crash report
        const char *stage = (const char *)wiiu_gx2_stage;
        const u32 frames = wiiu_gx2_frames_done, vb = wiiu_vblanks;
        same = (frames == last_frames && stage == last_stage) ? same + 1 : 0;
        // every second for the first 30 s, then every 10 s unless something stopped
        if (t < 30 || t % 10 == 0 || same > 0 || vb == last_vblanks)
            WLOG("[watch] t=%d gx2: %s, %u frames%s | emu: vblanks %u renders %u pc %08x | audio queued %u", t, stage, frames,
                   same ? " (stuck)" : "", vb, wiiu_renders, (u32)next_pc, wiiu_audio_queued());
        last_stage = stage;
        last_frames = frames;
        last_vblanks = vb;
    }
    return 0;
}
void wiiu_audio_shutdown();
extern "C" int g_fastmem_preset, g_dynarec_preset, g_idle_shinobi_preset, g_controller_type;
extern "C" int g_bcache_preset, g_jit_align_preset, g_jit_sbp_preset;
extern "C" int g_gdrom_delay;   // presets_generated.cpp: GD-DMA pacing in KB/s (dc/gdrom/gdromv3.cpp), the options page's Disc speed
extern "C" int g_ratio_preset, g_cable_preset, g_frameskip_preset, g_render_delay_preset;
extern u32 wiiu_ta_sq_blocks, wiiu_ta_dma_blocks;   // render_gx2.cpp: how the game feeds the TA
extern int g_exp_sq_fast, g_exp_aica_thread;
extern int wiiu_mv_bbox, wiiu_mv_bbox_check;   // present_gx2.cpp
extern int wiiu_exp_tr_depth;   // present_gx2.cpp: auto-sorted translucent polygons with depth >= (2: own depth writes)
extern int wiiu_exp_split_convert, wiiu_exp_gx2_core, wiiu_exp_frame_queue;
extern "C" int g_exp_ps_ftrv, g_exp_fm_x, g_exp_jit_tlive, g_exp_jit_fconst, g_exp_fipr_split;   // wii_driver.cpp
extern "C" int g_exp_sq_inline;   // render_gx2.cpp (the JIT's inline TA store-queue write)

struct wiiu_preset { const char *name; int *value; };
extern const wiiu_preset wiiu_presets[];

char selectedFilePath[512] = "";

static FILE *log_file;
static int fastmem = -1;   // wiiu.cfg fastmem=: 0 off, 1 on; -1: the picker's option decides
static bool controller_type_set;   // wiiu.cfg set g_controller_type: it wins over the picker's light gun option
static bool split_set;             // wiiu.cfg set g_split_screen_preset: it wins over the per-game list
extern "C" int g_split_screen_preset;   // presets_generated.cpp: 2 = multipass (render_gx2.cpp)
static bool idle_x3_set;           // wiiu.cfg set g_idle_x3_preset: it wins over the per-game list
extern "C" int g_idle_x3_preset;   // presets_generated.cpp: the JIT's idle-loop rule, x3 instead of x30
extern int wiiu_rt_width;   // present_gx2.cpp
extern int wiiu_gpu_convert;   // present_gx2.cpp
void wiiu_disc_stats();     // disc_cache_wiiu.cpp
// exp_gx2_core: the emulator parks here, between frames, before the foreground is released, so GX2 can shut down
// cleanly (with the emulator running flat out, HOME could hang otherwise)
static volatile bool emu_pause_req, emu_paused;
void wiiu_state_service();   // state_wiiu.cpp
bool wiiu_state_op_pending();
static volatile bool state_stop;   // the CPU stopped for a save or load (wiiu_emu_after_run)
extern volatile bool sh4_int_bCpuRun;   // dc/sh4/sh4_interpreter.cpp
// a disc swap from the HOME menu (home_menu_wiiu.cpp), done here on the emulator thread between frames: the lid opens
// at once, and 1.5 s later the new disc goes in and the lid closes (the game sees Open, then Busy, then the disc)
extern "C" void wiiu_disc_lid_open();                    // plugs/ImgReader/common.cpp
extern "C" bool wiiu_disc_lid_close(const char *path);
extern char selectedFilePath[512];
static volatile int disc_swap;   // 0 none, 1 asked for, 2 the lid is open
static char disc_swap_path[512];
static OSTime disc_swap_at;
void wiiu_disc_swap_request(const char *path)
{
    snprintf(disc_swap_path, sizeof(disc_swap_path), "%s", path);
    __sync_synchronize();
    disc_swap = 1;
}
static void disc_swap_step()
{
    if (disc_swap == 1)
    {
        wiiu_disc_lid_open();
        disc_swap_at = OSGetSystemTime();
        disc_swap = 2;
    }
    else if (disc_swap == 2 && OSGetSystemTime() - disc_swap_at > OSMillisecondsToTicks(1500))
    {
        if (wiiu_disc_lid_close(disc_swap_path))
            snprintf(selectedFilePath, sizeof(selectedFilePath), "%s", disc_swap_path);   // the disc in the drive now
        disc_swap = 0;
    }
}
void wiiu_emu_safe_point()
{
    if (disc_swap)
        disc_swap_step();
    if (emu_pause_req)
    {
        emu_paused = true;
        while (emu_pause_req)
        {
            if (wiiu_state_op_pending())
            {
                // a save or load (state_wiiu.cpp): here the JIT still holds the SH-4 registers in host registers, so
                // stop the CPU; the mainloop flushes them at the end of this timeslice and returns, and dc.cpp calls
                // wiiu_emu_after_run, which does it and runs the CPU again. Stays "paused" meanwhile
                state_stop = true;
                sh4_int_bCpuRun = false;
                break;
            }
            OSSleepTicks(OSMillisecondsToTicks(2));
        }
        if (!state_stop)
            emu_paused = false;
    }
}
static int audio_buffer_ms;
void wiiu_audio_tune(int buffer_ms);
static bool picker = true;   // wiiu.cfg picker=0: no game picker even without file= (boots the BIOS)
static volatile bool emu_running, exit_requested, exit_requested_by_core;
// dc/dc.cpp, when sh4_cpu.Run() returns: true to run again (the CPU was stopped for a save or load, now done)
bool wiiu_emu_after_run()
{
    if (!state_stop)
        return false;
    state_stop = false;
    emu_paused = true;
    do
    {
        wiiu_state_service();   // Sh4cntx is exact here: the registers were flushed
        OSSleepTicks(OSMillisecondsToTicks(2));
    } while (emu_pause_req && emu_running && !exit_requested);
    emu_paused = false;
    return emu_running;
}
static int home_relaunch;   // the HOME menu: 1 "Quit to the game list" (the app starts again, at the picker), 3 "Restart the game"

// back to the Wii U Menu; ProcUI then reports the exit to the main loop
static void request_exit()
{
    if (exit_requested)
        return;
    exit_requested = true;
    if (home_relaunch)
    {
        printf(home_relaunch == 3 ? "[home] restarting the game\n" : "[home] back to the game list\n");
        SYSRelaunchTitle(0, nullptr);
        return;
    }
    SYSLaunchMenu();
}

extern "C" void dc_flash_save_at_exit(void);   // dc/dc.cpp

// stop the SH4 (its run loop checks the flag), then give the emulator thread time to unwind through EmuMain
static void stop_emulator(OSThread *thread)
{
    if (!emu_running)
        return;
    printf("[wiiu] stopping the emulator\n");
    emu_pause_req = false;   // despierta al emulador si estaba pausado por el menú HOME
    void wiiu_disc_quiesce();
    wiiu_disc_quiesce();
    void wiiu_rumble_stop();
    wiiu_rumble_stop();   // no motor left running past the game
    if (sh4_cpu.Stop)
        sh4_cpu.Stop();
    for (int i = 0; i < 30 && emu_running; i++)
        OSSleepTicks(OSMillisecondsToTicks(100));
    if (emu_running)
        printf("[wiiu] emulator thread still running after 3 s, leaving anyway\n");
    else
    {
        OSJoinThread(thread, nullptr);
        void wiiu_disc_close_files();   // plugs/ImgReader/iso9660.cpp
        wiiu_disc_close_files();        // first: the saves below need files of their own
        // keep BIOS settings (date, language, sound) and game flash data for the next run
        dc_flash_save_at_exit();
    }
}

// ---- logging -----------------------------------------------------------------------------------------

// startup progress straight to OSReport, usable before stdout is redirected
static void marker(const char *where)
{
    OSReport("[nulldc] reached %s\n", where);
}

// log.txt (sdlog=1) is kept gentle on the SD card, because a frozen console gets switched off mid-write and every
// write in flight then can cost the card lost clusters:
// - written out once a second (the watchdog flushes too, so a freeze loses at most the last second), not per line
// - at most LOG_LINES_PER_S lines a second: a crashed game logs thousands (bad opcodes, unmapped reads), which are
//   left out with a count instead
// - it stops at sdlog_max_mb (default 16)
// The lock keeps lines whole when several threads print at once (it gives up after 20 ms rather than wait on a
// thread that stopped holding it).
static OSMutex log_lock;
static bool log_lock_ready;
static u32 log_bytes, log_max_bytes = 16u << 20;
static bool log_full;
static OSTime log_flushed, log_second;
static u32 log_lines_this_second, log_left_out;
static const u32 LOG_LINES_PER_S = 500;
static volatile bool log_each_line;   // quitting: every line goes to the card at once (the last ones tell why a quit hangs)
static bool log_lock_take()
{
    if (!log_lock_ready)
        return false;
    for (int i = 0; i < 200; i++)
    {
        if (OSTryLockMutex(&log_lock))
            return true;
        OSSleepTicks(OSMicrosecondsToTicks(100));
    }
    return false;
}
static void log_put(const char *text)
{
    const int n = fprintf(log_file, "%llu %s\n", (unsigned long long)OSTicksToMilliseconds(OSGetSystemTime()), text);
    if (n > 0)
        log_bytes += (u32)n;
}
static bool log_own_line(const std::string &line)
{
    static const char *const tags[] = { "[wiiu]", "[home]", "[guard]", "[save]", "[picker]", "[state]", "[FLASH]",
                                        "[disc]", "[watch]", "[settings]", "[aica]", "[audio]", "[gx2]" };
    for (const char *t : tags)
        if (!line.compare(0, strlen(t), t))
            return true;
    return false;
}
static void log_line(const std::string &line)
{
    OSReport("%s\n", line.c_str());
    wiiu_report_log_push(line.c_str());
    if (!log_file || log_full)
        return;
    const OSTime now = OSGetSystemTime();
    if (now - log_second >= (OSTime)OSSecondsToTicks(1))
    {
        log_second = now;
        log_lines_this_second = 0;
        if (log_left_out)
        {
            char note[96];
            snprintf(note, sizeof(note), "[log] %u lines left out (more than %u a second)", log_left_out,
                     LOG_LINES_PER_S);
            log_put(note);
            log_left_out = 0;
        }
    }
    // nullDC's own lines ("[wiiu]", "[home]", "[guard]", ...) always go in: the cap is for the emulated game's
    // noise, and in a crash those lines tell what happened (a crash page's line was once left out)
    if (++log_lines_this_second > LOG_LINES_PER_S && !log_own_line(line))
    {
        log_left_out++;
        return;
    }
    log_put(line.c_str());
    if (log_bytes >= log_max_bytes)
    {
        log_put("[log] log.txt is full (sdlog_max_mb); nothing more is written this run");
        fflush(log_file);
        log_full = true;
        return;
    }
    if (log_each_line || now - log_flushed >= (OSTime)OSSecondsToTicks(1))
    {
        log_flushed = now;
        fflush(log_file);
    }
}
// at exit: no thread writes to the file once it is closed
static void log_close()
{
    const bool locked = log_lock_take();
    if (log_file)
    {
        if (log_left_out)
            fprintf(log_file, "[log] %u lines left out (more than %u a second)\n", log_left_out, LOG_LINES_PER_S);
        fclose(log_file);
    }
    log_file = nullptr;
    if (locked)
        OSUnlockMutex(&log_lock);
}
// the watchdog, once a second, and the exit
void wiiu_log_flush()
{
    if (!log_lock_take())
        return;   // busy: the writer flushes once a second anyway
    if (log_file)   // checked under the lock: the exit may have just closed it
    {
        fflush(log_file);
        log_flushed = OSGetSystemTime();
    }
    OSUnlockMutex(&log_lock);
}
static ssize_t log_write(struct _reent *reent, void *fd, const char *ptr, size_t len)
{
    static std::string line;
    const bool locked = log_lock_take();
    for (size_t i = 0; i < len; i++)
    {
        if (ptr[i] != '\n')
        {
            line += ptr[i];
            continue;
        }
        log_line(line);
        line.clear();
    }
    if (locked)
        OSUnlockMutex(&log_lock);
    return len;
}

static devoptab_t log_devoptab = { .name = "log", .write_r = log_write };

// ---- platform hooks the core calls -------------------------------------------------------------------

int os_GetFile(char *szFileName, char *szParse, u32 flags)
{
    size_t len = strlen(selectedFilePath);
    if (len == 0 || (len > 4 && strcasecmp(selectedFilePath + len - 4, ".elf") == 0))
        return false;   // no disc, or an ELF (nullDC.cpp loads those itself)
    strcpy(szFileName, selectedFilePath);
    return true;
}

double os_GetSeconds()
{
    static OSTime t0 = 0;
    OSTime now = OSGetSystemTime();
    if (t0 == 0)
        t0 = now;
    return (double)OSTicksToMicroseconds(now - t0) / 1000000.0;
}

int os_msgbox(const wchar *text, unsigned int type)
{
    printf("OS_MSGBOX: %s\n", text);
    return 0;
}

extern "C" void wiiu_input_state(u32 *drc, u32 *wpad4);   // ogc_compat.cpp
extern "C" int wiiu_gun_v2, wiiu_gun_cross;                // drkMapleLightGun.cpp
extern "C" int wiiu_rumble;                                 // rumble_wiiu.cpp

extern "C" void WiiExitToLoader(void)
{
    // The core's exit combinations (Minus+Plus and the like) call this on every input poll while they're held.
    // A brush of two buttons quit the game on a console, so only a combination held for a second counts; HOME
    // and Close is the usual way out on a Wii U anyway. The main loop does the actual shutdown.
    static OSTime first, last;
    const OSTime now = OSGetSystemTime();
    if (!first || now - last > OSMillisecondsToTicks(200))
        first = now;   // a new press (polls come every frame or so while it's held)
    last = now;
    if (now - first < OSSecondsToTicks(1) || exit_requested_by_core)
        return;
    u32 drc, wpad[4];
    wiiu_input_state(&drc, wpad);
    printf("[wiiu] exit requested by the core (combination held 1 s): GamePad %08x, KPAD %08x %08x %08x %08x\n", drc,
           wpad[0], wpad[1], wpad[2], wpad[3]);
    exit_requested_by_core = true;
}

// ---- config ------------------------------------------------------------------------------------------

static void load_wiiu_cfg()
{
    const char *path = NULLDC_HOME "wiiu.cfg";
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    printf("[wiiu] settings from %s\n", path);
    char line[512];
    while (fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        const char *key = line, *value = eq + 1;
        if (!strcmp(key, "file"))
            snprintf(selectedFilePath, sizeof(selectedFilePath), "%s%s", value[0] == '/' || strchr(value, ':') ? "" : home, value);
        else if (!strcmp(key, "picker"))
            picker = atoi(value) != 0;
#ifdef WIIU_INSTRUMENT
        else if (!strcmp(key, "mv_bbox_check"))
            wiiu_mv_bbox_check = atoi(value);   // mv_bbox on/off compared pixel for pixel (1: 1:1, 2: render-target scale)
#endif
        else if (!strcmp(key, "mv_bbox"))
            wiiu_mv_bbox = atoi(value);   // modifier volume stencil quads bounded to each volume's box (present_gx2.cpp)
        else if (!strcmp(key, "tr_depth"))
            wiiu_exp_tr_depth = atoi(value);   // translucent depth as Flycast in auto-sort mode (DOA2 character select)
        // frame-rate work: intake on cores 2 and 0
        else if (!strcmp(key, "depth_inline"))
            { extern int wiiu_exp_depth_inline; wiiu_exp_depth_inline = atoi(value); }   // depth scale gathered per strip
        else if (!strcmp(key, "ta_dcbz"))
            { extern int wiiu_exp_ta_dcbz; wiiu_exp_ta_dcbz = atoi(value); }   // zero the decoded vertices' new cache lines
        else if (!strcmp(key, "conv_split2"))
            { extern int wiiu_exp_conv_split2; wiiu_exp_conv_split2 = atoi(value); }   // helper converts volumes too
        else if (!strcmp(key, "conv_dcbz"))
            { extern int wiiu_exp_conv_dcbz; wiiu_exp_conv_dcbz = atoi(value); }   // dcbz output vertex lines (2: indices too)
#ifdef WIIU_INSTRUMENT
        else if (!strcmp(key, "home_test"))
            { extern int wiiu_home_test; wiiu_home_test = atoi(value); }   // test: a HOME press N s in, the menu driven (home_menu_wiiu.cpp)
        else if (!strcmp(key, "home_script"))
            { extern int wiiu_home_script; wiiu_home_script = atoi(value); }   // test: which script drives the menu (1 settings, 2 restart, 3 game list)
#endif
        else if (!strcmp(key, "save_states"))
            { extern int wiiu_save_states; wiiu_save_states = atoi(value); }   // the HOME menu's save state rows (state_wiiu.cpp)
        else if (!strcmp(key, "remote_pad"))
            { extern int wiiu_remote_pad; wiiu_remote_pad = atoi(value); }   // 0: a Wii Remote is no pad (remap_wiiu.cpp)
        else if (!strcmp(key, "fast_forward"))
            { extern int wiiu_fast_forward; wiiu_fast_forward = atoi(value); }   // - held: fast-forward (home_menu_wiiu.cpp)
        else if (!strcmp(key, "ffwd"))
            { extern int wiiu_ffwd; wiiu_ffwd = atoi(value); }   // fast-forward's speed: 2, 3, 0 as fast as it goes
        else if (!strcmp(key, "rumble"))
            wiiu_rumble = atoi(value);   // a Puru Puru Pack in each controller's second slot, on the motors (rumble_wiiu.cpp)
#ifdef WIIU_INSTRUMENT
        else if (!strcmp(key, "rumble_test"))
            { extern int wiiu_rumble_test; wiiu_rumble_test = atoi(value); }   // test: player 1's pack on for 1 s at s seconds
#endif
        else if (!strcmp(key, "gun_v2"))
            wiiu_gun_v2 = atoi(value);   // touch gun, two guns, auto by game (drkMapleLightGun.cpp)
        else if (!strcmp(key, "gun_cross"))
            wiiu_gun_cross = atoi(value);   // gun_v2's crosshairs (0: none)
#ifdef WIIU_INSTRUMENT
        else if (!strcmp(key, "state_trace"))
            { extern int wiiu_state_trace; wiiu_state_trace = atoi(value); }   // test: state hashes after a save/load (state_wiiu.cpp)
        else if (!strcmp(key, "touch_test"))
            { extern int wiiu_touch_test_x, wiiu_touch_test_y, wiiu_touch_test_at;   // test: taps at x,y (GamePad pixels) every 3 s from s seconds
              sscanf(value, "%d,%d,%d", &wiiu_touch_test_x, &wiiu_touch_test_y, &wiiu_touch_test_at); }
#endif
        else if (!strcmp(key, "home_menu"))
            { extern int wiiu_home_menu; wiiu_home_menu = atoi(value); }   // HOME opens nullDC's menu (home_menu_wiiu.cpp)
        else if (!strcmp(key, "conv_prio"))
            { extern int wiiu_exp_conv_prio; wiiu_exp_conv_prio = atoi(value); }   // the convert helper's priority
        else if (!strcmp(key, "ta_keyed"))
            { extern int wiiu_exp_ta_keyed; wiiu_exp_ta_keyed = atoi(value); }   // a render draws its own buffer's list (DOA2)
        else if (!strcmp(key, "jit_tlive"))
            g_exp_jit_tlive = atoi(value);   // jit_tlive: T kept in r31 until a delay-slot branch reads it
        else if (!strcmp(key, "jit_fconst"))
            g_exp_jit_fconst = atoi(value);   // jit_fconst: float immediates from a constant pool, not stw+lfs
        else if (!strcmp(key, "fipr_split"))
            g_exp_fipr_split = atoi(value);   // fipr_split: fipr as two product chains (shorter dependency chain)
        else if (!strcmp(key, "sq_guard"))
            { extern int g_exp_sq_guard; g_exp_sq_guard = atoi(value); }   // sq_guard: compile-time store-queue test for pair-float stores (1, 2)
        else if (!strcmp(key, "sq_inline"))
            g_exp_sq_inline = atoi(value);   // sq_inline: TA store-queue blocks written by the JIT (2: vertex starts counted inline too)
        else if (!strcmp(key, "gd_async"))
            { extern int g_exp_gd_async; g_exp_gd_async = atoi(value); }   // H1 v2: paced GD-DMA waits for the SD read-ahead (with g_gdrom_delay)
        else if (!strcmp(key, "sq_ram"))
            { extern int g_exp_sq_ram; g_exp_sq_ram = atoi(value); }   // J1b: store-queue blocks to RAM copied by the JIT, no C call
        else if (!strcmp(key, "entry_cold"))
            { extern int g_exp_entry_cold; g_exp_entry_cold = atoi(value); }   // entry_cold: block entry check falls through, update path cold
        else if (!strcmp(key, "disc_files"))
            { extern int g_disc_files; g_disc_files = atoi(value); }   // GDI track files open at once (iso9660.cpp); 0: all
        else if (!strcmp(key, "fastmem"))
            fastmem = atoi(value) != 0;
        else if (!strcmp(key, "rt_width"))
        {
            wiiu_rt_width = atoi(value);   // the 3D render target's width (4:3): 960 by default, 640 native
            rt_width_set = true;
        }
        else if (!strcmp(key, "audio_buffer"))
            audio_buffer_ms = atoi(value);
        else if (!strcmp(key, "exp_sq_fast"))
            g_exp_sq_fast = atoi(value);
        else if (!strcmp(key, "exp_aica_thread"))
            g_exp_aica_thread = atoi(value);
        else if (!strcmp(key, "exp_gx2_core"))
            wiiu_exp_gx2_core = atoi(value);
        else if (!strcmp(key, "exp_frame_queue"))
            wiiu_exp_frame_queue = atoi(value);
        else if (!strcmp(key, "exp_split_convert"))
            wiiu_exp_split_convert = atoi(value);
        else if (!strcmp(key, "exp_fm_x"))
            g_exp_fm_x = atoi(value);
        else if (!strcmp(key, "exp_ps_ftrv"))
            g_exp_ps_ftrv = atoi(value);
        else if (!strcmp(key, "gpu_convert"))
            wiiu_gpu_convert = atoi(value);
        else if (!strcmp(key, "sdlog") && atoi(value))
        {
            if (!log_lock_ready)
            {
                OSInitMutex(&log_lock);
                log_lock_ready = true;
            }
            log_file = fopen(NULLDC_HOME "log.txt", "w");   // full log on the SD card too (see log_line)
        }
        else if (!strcmp(key, "sdlog_max_mb") && atoi(value) > 0)
            log_max_bytes = (u32)atoi(value) << 20;   // where log.txt stops (default 16)
        else if (!strcmp(key, "crash_guard"))
        {
            extern int wiiu_crash_guard;
            wiiu_crash_guard = atoi(value);
        }
        else
        {
            bool found = false;
            for (const wiiu_preset *p = wiiu_presets; p->name; p++)
                if (!strcmp(p->name, key))
                {
                    *p->value = atoi(value);
                    found = true;
                }
            controller_type_set |= !strcmp(key, "g_controller_type");
            split_set |= !strcmp(key, "g_split_screen_preset");
            idle_x3_set |= !strcmp(key, "g_idle_x3_preset");
            printf("[wiiu] cfg %s=%s%s\n", key, value, found ? "" : " (unknown key, ignored)");
        }
    }
    fclose(f);
}

// ---- end of run ----------------------------------------------------------------------------------------

static void write_summary(int seconds)
{
    printf("[wiiu] run ended after %d s\n", seconds);
    const float avg_fps = seconds > 0 ? (float)wiiu_renders / (float)seconds : 0.0f;
    const float avg_vbl = seconds > 0 ? (float)wiiu_vblanks / (float)seconds : 0.0f;
    const char *game = strrchr(selectedFilePath, '/');
    game = game ? game + 1 : (selectedFilePath[0] ? selectedFilePath : "BIOS (no disc)");

    if (FILE *f = fopen(NULLDC_HOME "last_run.txt", "w"))
    {
        fprintf(f, "game '%s' | time %d s | avg FPS: %.1f (vblanks/s: %.1f) | res: %dx%d | fastmem: %d | fskip: %d\n",
                game, seconds, avg_fps, avg_vbl, wiiu_rt_width, wiiu_rt_width * 3 / 4, g_fastmem_preset, g_frameskip_preset);
        fclose(f);
    }
    if (FILE *b = fopen(NULLDC_HOME "benchmarks.txt", "a"))
    {
        fprintf(b, "%-40s | %4d s | Avg FPS: %5.1f | VBl/s: %5.1f | Res: %dx%d | Fastmem: %d | FSkip: %d | RDelay: %d\n",
                game, seconds, avg_fps, avg_vbl, wiiu_rt_width, wiiu_rt_width * 3 / 4,
                g_fastmem_preset, g_frameskip_preset, g_render_delay_preset);
        fclose(b);
    }
}

// ---- emulator thread ---------------------------------------------------------------------------------

static int emu_thread(int argc, const char **argv)
{
    static char arg0[] = "nulldc";
    static char *args[] = { arg0, nullptr };
    printf("[wiiu] EmuMain on core %u\n", OSGetCoreId());
    int rv = EmuMain(1, args);
    printf("[wiiu] EmuMain returned %d\n", rv);
    emu_running = false;
    return rv;
}

// exp_gx2_core: ProcUI's foreground callbacks would run on the main thread, away from GX2, so they're dropped, and the
// GX2 thread shuts graphics down itself before the release and starts it again after
int wiiu_exp_gx2_core;
bool wiiu_gfx_down;   // shut down for the background: wiiu_gx2_shutdown leaves it
static volatile bool proc_running = true, gfx_want_pause, gfx_parked, app_done;
// the HOME menu (home_menu_wiiu.cpp): park the emulator between frames, as the foreground release does, or let it go
void wiiu_emu_pause(bool pause)
{
    emu_pause_req = pause;
    for (int i = 0; i < 500 && pause && !emu_paused && emu_running; i++)
        OSSleepTicks(OSMillisecondsToTicks(1));
}
void wiiu_home_menu_start();
void wiiu_home_menu_acquired();
int wiiu_home_menu_tick();
int wiiu_crash_menu(const char *why);   // home_menu_wiiu.cpp

// ---- the crash guard (crash_guard=0 in wiiu.cfg turns it off) ----
// A crashed game used to leave a frozen picture (or one sound looping) with nullDC still running, so it got switched
// off at the power button, mid-write for the log and the saves. Once a second this looks for the two ways a game
// has been seen to crash, and then opens a page with the ways out (main loop below):
// - the game runs through memory it never touches when it works: unknown opcodes, unmapped reads (dc/mem, dc/sh4
//   count them in g_guest_bad_access), over GUARD_BAD_PER_S a second for GUARD_SECONDS seconds in a row
// - the game asks the Dreamcast for a system reset (SB_SFRES, after an error) after it has drawn, and draws nothing
//   for GUARD_SECONDS * 2 seconds after: nullDC can't reset a running game, so its CPU only spins
// - after the game has drawn, the CPU is outside main RAM's cached window (8c000000-8cffffff, where games and the
//   BIOS's system calls run) and nothing is drawn, GUARD_STUCK_SECONDS samples in a row: Plasma Sword was found
//   spinning at 0000011c (boot ROM) and 0c000008 that way
std::string wiiu_game_name(const char *path);   // picker_wiiu.cpp
extern volatile int wiiu_disc_reader_state;     // disc_cache_wiiu.cpp: >0 while disc read is active
static OSTime s_emu_start_time = 0;

void wiiu_save_session_report(const char *type, const char *reason)
{
    const int secs = s_emu_start_time ? (int)OSTicksToSeconds(OSGetSystemTime() - s_emu_start_time) : 0;
    const std::string gname = wiiu_game_name(selectedFilePath);
    const char *ext = strrchr(selectedFilePath, '.');
    const char *fmt = (selectedFilePath[0] && ext && ext[1]) ? ext : "none";
    wiiu_report_save(type, reason, gname.c_str(), (u32)next_pc, secs, wiiu_renders, wiiu_vblanks,
                     wiiu_rt_width, g_fastmem_preset, g_gdrom_delay, g_cable_preset,
                     g_frameskip_preset, g_render_delay_preset,
                     fmt, (uint32_t)wiiu_bios_crc32(), wiiu_audio_fps_limit ? 1 : 0);
}

int wiiu_crash_guard = 1;
extern volatile unsigned g_guest_bad_access;   // dc/dc.cpp
extern volatile bool g_guest_reset_requested;
static const u32 GUARD_BAD_PER_S = 1000, GUARD_SECONDS = 3, GUARD_STUCK_SECONDS = 18;
// seconds: the run's clock. A crashed game can hold this loop up for many seconds at a time (Star Gladiator 2 spent
// 16 s in one DMA over unmapped addresses), so the rules count the seconds that passed, not the calls
static const char *crash_guard_tick(u32 renders, u32 pc, int seconds)
{
    static bool fired;
    static int last_seconds = -1;
    static u32 bad_seen, bad_secs, reset_renders, reset_secs, stuck_renders, stuck_secs;
    static bool reset_watch;
    if (!wiiu_crash_guard || fired)
        return nullptr;
    const u32 passed = last_seconds < 0 || seconds <= last_seconds ? 1 : (u32)(seconds - last_seconds);
    last_seconds = seconds;
    const u32 bad = g_guest_bad_access, new_bad = bad - bad_seen;
    bad_seen = bad;
    bad_secs = new_bad >= GUARD_BAD_PER_S * passed ? bad_secs + passed : 0;
    if (g_guest_reset_requested)
    {
        g_guest_reset_requested = false;
        reset_watch = renders > 0;   // a reset before the game drew anything is the BIOS's own (Rez)
        reset_renders = renders;
        reset_secs = 0;
    }
    if (reset_watch)
    {
        if (renders != reset_renders)
            reset_watch = false;   // drawing again: it recovered
        else
            reset_secs += passed;
    }
    // Allow P0 (0x0c), P1 (0x8c) and P2 (0xac) main RAM windows, and never count while GD-ROM is actively reading
    const u32 hi = (pc >> 24) & 0xff;
    const bool outside = hi != 0x8c && hi != 0xac && hi != 0x0c;
    if (renders > 0 && outside && wiiu_disc_reader_state == 0 && (stuck_secs == 0 || renders == stuck_renders))
    {
        if (!stuck_secs)
            stuck_renders = renders;
        stuck_secs += passed;
    }
    else
        stuck_secs = 0;
    const char *why = nullptr;
    if (stuck_secs >= GUARD_STUCK_SECONDS)
        why = "It stopped drawing and its CPU is stuck outside the game's code (an emulation bug).";
    else if (bad_secs >= GUARD_SECONDS)
        why = "It ran into memory a working game never touches (an emulation bug), so it can't go on.";
    else if (reset_watch && reset_secs >= GUARD_SECONDS * 2)
        why = "It asked the Dreamcast to restart after an error, which nullDC can't do mid-game.";
    if (why)
    {
        fired = true;
        printf("[guard] the game crashed: pc %08x, %u bad accesses in the last second, reset asked %d, stuck %u s; %s\n",
               pc, new_bad, (int)reset_watch, stuck_secs, why);
        void wiiu_log_flush();
        wiiu_log_flush();
        wiiu_save_session_report("CRASH", why);
    }
    return why;
}
void wiiu_rumble_tick(uint32_t frame);   // rumble_wiiu.cpp
void wiiu_overlay_tick();               // home_menu_wiiu.cpp: fast-forward and the labels
void wiiu_rumble_stop();
static uint32_t gfx_release(void *)
{
    wiiu_rumble_stop();
    emu_pause_req = true;
    for (int i = 0; i < 500 && !emu_paused && emu_running; i++)
        OSSleepTicks(OSMillisecondsToTicks(1));
    printf("[wiiu] foreground release: emulator %s\n", emu_paused ? "parked" : "not parked");
    gfx_want_pause = true;
    for (int i = 0; i < 2000 && !gfx_parked; i++)
        OSSleepTicks(OSMillisecondsToTicks(1));
    printf("[wiiu] foreground release: GX2 thread %s\n", gfx_parked ? "parked" : "not parked yet");
    return 0;
}
static uint32_t gfx_acquire(void *)
{
    gfx_want_pause = false;
    emu_pause_req = false;
    wiiu_home_menu_acquired();
    return 0;
}
static void gfx_callbacks()
{
    ProcUIClearCallbacks();
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, gfx_release, nullptr, 200);
    ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, gfx_acquire, nullptr, 50);
}
// instead of WHBProcIsRunning() wherever GX2 is driven
bool wiiu_app_running()
{
    if (!wiiu_exp_gx2_core)
        return WHBProcIsRunning();
    if (gfx_want_pause)
    {
        WHBGfxShutdown();
        wiiu_gfx_down = true;
        gfx_parked = true;
        printf("[wiiu] GX2 thread parked\n");
        while (gfx_want_pause && proc_running)
            OSSleepTicks(OSMillisecondsToTicks(5));
        if (!proc_running)
            emu_pause_req = false;   // closing: the emulator has to run to stop
        if (proc_running)
        {
            WHBGfxInit();
            wiiu_gfx_down = false;
            gfx_callbacks();
            printf("[wiiu] GX2 back\n");
        }
        gfx_parked = false;
    }
    return proc_running;
}
static int app_main();
static int app_thread(int, const char **) { return app_main(); }

int main(int argc, char **argv)
{
    marker("main");
    WHBProcInit();
    marker("procui");
    if (!log_lock_ready)
    {
        OSInitMutex(&log_lock);
        log_lock_ready = true;
    }
    wiiu_report_init();
    devoptab_list[STD_OUT] = &log_devoptab;
    devoptab_list[STD_ERR] = &log_devoptab;
    setvbuf(stdout, nullptr, _IONBF, 0);
    // the Shinobi idle-loop rule stalls the BIOS on its boot logo with the JIT (seen in Cemu); wiiu.cfg can
    // turn it back on with g_idle_shinobi_preset=1
    g_idle_shinobi_preset = 0;
    // Threads and cores (console; in Cemu the codegen core is 0, so cores 0 and 2 swap):
    //   core 1, the codegen core: the emulator (SH4 JIT), and the main thread, which only runs ProcUI
    //   core 0: the GX2 thread, the AICA mixer, the vertex convert helper and the disc reader
    //   core 2: TA intake (decode, convert, textures), the GX2 worker and the watchdog
    // GX2 work is kept off the JIT core because it took a large share of it. These are the speed options' defaults;
    // the options page can turn them off (config.txt, read here because the threads start before the picker runs),
    // and wiiu.cfg's exp_* keys set them one by one.
    {
        bool gfx_core = true, sound_core = true, jit_fast = true, smooth = true, code_check = true;
        int buffer = 100, disc_kbps = 7200;
        wiiu_picker_speed_options(home, &gfx_core, &sound_core, &jit_fast, &smooth, &code_check, &buffer, &disc_kbps);
        const int other = OSGetCodegenCore() == 0 ? 2 : 1;   // 1: core 0, 2: core 2
        wiiu_exp_gx2_core = gfx_core ? other : 0;
        wiiu_exp_split_convert = gfx_core;
        g_exp_aica_thread = sound_core ? other : 0;
        g_exp_fm_x = g_exp_ps_ftrv = g_exp_sq_fast = g_bcache_preset = jit_fast;
        g_jit_align_preset = jit_fast ? 0 : 1;
        wiiu_exp_frame_queue = smooth;
        g_jit_sbp_preset = code_check ? 3 : 1;   // 3: MvC2's module cache too
        audio_buffer_ms = buffer;
        g_gdrom_delay = disc_kbps;   // H1: the drive paced (dc/gdrom/gdromv3.cpp), 4x a real one by default
        printf("[wiiu] speed options: graphics core %d, sound core %d, faster code %d, smooth frames %d, code check %d, "
               "sound buffer %d, disc %d KB/s\n", gfx_core, sound_core, jit_fast, smooth, code_check, buffer ? buffer : 46,
               disc_kbps);
    }
    load_wiiu_cfg();
    if (wiiu_exp_gx2_core)
    {
        // exp_gx2_core (1: core 0, 2: core 2): GX2 lives on another thread, which does its init too, and this thread
        // only runs ProcUI. It takes the GX2 thread's share off core 1, the JIT's core
        static OSThread app;
        const u32 size = 1024 * 1024;
        u8 *stack = (u8 *)memalign(16, size);
        OSCreateThread(&app, app_thread, 0, nullptr, stack + size, size, OSGetThreadPriority(OSGetCurrentThread()),
                       wiiu_exp_gx2_core == 2 ? OS_THREAD_ATTRIB_AFFINITY_CPU2 : OS_THREAD_ATTRIB_AFFINITY_CPU0);
        OSSetThreadName(&app, "nullDC GX2");
        OSResumeThread(&app);
        while (WHBProcIsRunning())
            OSSleepTicks(OSMillisecondsToTicks(10));
        proc_running = false;
        log_each_line = true;
        printf("[wiiu] exit: ProcUI says exit\n");
        // no OSJoinThread: if the GX2 thread doesn't finish, leave after 3 s anyway rather than stay stuck on the way
        // back to the menu
        for (int i = 0; i < 3000 && !app_done; i++)
            OSSleepTicks(OSMillisecondsToTicks(1));
        printf("[wiiu] exit: GX2 thread %s\n", app_done ? "finished" : "NOT FINISHED, leaving anyway");
        if (app_done)
            wiiu_join_thread(&app, nullptr, "GX2");   // a finished thread nobody joined stays in the process too
        WHBProcShutdown();
        printf("[wiiu] exit: back to the system (%d threads left, the system's own)\n", OSCheckActiveThreads());
        return 0;
    }
    return app_main();
}

static int app_main()
{
    bool video = wiiu_gx2_init();
    if (wiiu_exp_gx2_core)
        gfx_callbacks();
    marker(video ? "gx2" : "gx2 failed");
    // the HOME menu's "Restart the game" (home_menu_wiiu.cpp): the app started again with this game, without the picker
    if (FILE *rf = fopen(NULLDC_HOME "restart.txt", "r"))
    {
        char p[512] = "";
        if (fgets(p, sizeof(p), rf))
        {
            p[strcspn(p, "\r\n")] = 0;
            snprintf(selectedFilePath, sizeof(selectedFilePath), "%s", p);
            printf("[home] restarting '%s'\n", selectedFilePath);
        }
        fclose(rf);
        remove(NULLDC_HOME "restart.txt");
    }
    // no game named: let the user choose one
    bool boot_loading_ui = false;
    if (video && !selectedFilePath[0] && picker)
    {
        wiiu_kpad_init();
        boot_loading_ui = wiiu_pick_game(home, selectedFilePath, sizeof(selectedFilePath));
        if (!boot_loading_ui)
        {
            // quit from the picker (+ and -) or HOME, Close: ask for the Wii U Menu if nobody has yet, then keep serving
            // ProcUI (the HOME and release handling need GX2 up) until it says exit. Shutting GX2 down at once, with
            // nothing asking for the menu, would leave the app frozen and HOME dead
            printf("[wiiu] exit: left the picker, asking for the Wii U Menu\n");
            if (wiiu_app_running())
                request_exit();
            while (wiiu_app_running())
                OSSleepTicks(OSMillisecondsToTicks(10));
            wiiu_gx2_shutdown();
            app_done = true;
            if (!wiiu_exp_gx2_core)
                WHBProcShutdown();
            return 0;
        }
    }
    wiiu_audio_tune(audio_buffer_ms);
    wiiu_audio_init();

    void *codegen_area = nullptr;
    uint32_t codegen_size = 0;
    OSGetCodegenVirtAddrRange(&codegen_area, &codegen_size);
    printf("[wiiu] nullDC4Wii native Wii U build; codegen %p size 0x%x core %u\n", codegen_area, codegen_size, OSGetCodegenCore());

    marker("codegen");
    extern u8 *CodeCache;
    CodeCache = (u8 *)wiiu_codegen_alloc(CODE_SIZE, "sh4 jit");
    mkdir("fs:/vol/external01/wiiu", 0777);
    mkdir(NULLDC_HOME, 0777);
    mkdir(NULLDC_HOME "data", 0777);
    SetApplicationPath(home);
    printf("[wiiu] home %s\n", home);
    {
        extern u32 GetRTC_now();
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        printf("[wiiu] clock: time %lld = %04d-%02d-%02d %02d:%02d, isdst %d, DC RTC %08x\n", (long long)now,
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_isdst, GetRTC_now());
    }
    // the picker's options (config.txt), unless wiiu.cfg sets them: fastmem (fastmem_wiiu.cpp) and the light gun
    // (drkMapleLightGun.cpp) on every port
    {
        bool opt_fastmem = true, opt_lightgun = false, opt_keep_pitch = true;
        int opt_width = 960;
        wiiu_picker_options(home, &opt_fastmem, &opt_lightgun, &opt_width, &opt_keep_pitch);
        g_fastmem_preset = fastmem >= 0 ? fastmem : opt_fastmem;
        if (!controller_type_set)
            g_controller_type = opt_lightgun ? 1 : 0;
        {
            // gun_v2: the light-gun games turn the gun on for themselves (the frontend's rule: auto by game, so the
            // option can stay off for every other game); the name is the disc file's
            static const char *const gun_games[] = { "House of the Dead 2", "Confidential Mission", "Death Crimson OX" };
            if (wiiu_gun_v2 && !controller_type_set && !g_controller_type)
                for (const char *g : gun_games)
                    if (strcasestr(selectedFilePath, g))
                    {
                        g_controller_type = 1;
                        printf("[wiiu] %s: light gun on (a gun game)\n", g);
                    }
        }
        {
            // split-screen games that render one pass per player view into the same framebuffer: each pass goes into
            // its band of the picture instead of being shown on its own (issue #4: MagForce Racing 2P-4P flickered
            // between the players' views). The name is the disc file's
            // Killer Loop: MagForce Racing's PAL name
            static const char *const multipass_games[] = { "MagForce Racing", "Killer Loop" };
            if (!split_set)
                for (const char *g : multipass_games)
                    if (strcasestr(selectedFilePath, g))
                    {
                        g_split_screen_preset = 2;
                        printf("[wiiu] %s: split screen multipass\n", g);
                        break;
                    }
            // games whose wait loops the JIT's x30 idle rule over-bills: they run out of emulated time and skip
            // frames (SF3 56 of 60, Jet Grind Radio 24 of 30); Reicast's x3 keeps them whole. Not for every
            // game: HotD2 spends ~2.7x the JIT time with x3. The name is the disc file's
            static const char *const x3_games[] = { "Street Fighter III", "Jet Grind Radio", "Jet Set Radio",
                                                    "Crazy Taxi (" };
            if (!idle_x3_set)
                for (const char *g : x3_games)
                    if (strcasestr(selectedFilePath, g))
                    {
                        g_idle_x3_preset = 1;
                        printf("[wiiu] %s: idle loops x3\n", g);
                        break;
                    }
        }
        if (!rt_width_set)
            wiiu_gx2_set_render_width(opt_width);
        wiiu_audio_min_speed = opt_keep_pitch ? 0.97f : 0.60f;
        wiiu_picker_extra_options(home, &g_ratio_preset, &g_cable_preset, &g_frameskip_preset, &g_render_delay_preset);
        const int vmu_mode = wiiu_picker_vmu_mode(home);
        wiiu_gx2_set_vmu_mode(vmu_mode);
        printf("[wiiu] options: fastmem %d%s, light gun %s%s, 3D %dx%d%s, sound when slow: %s, ratio: %d, cable: %d, fskip: %d, rdelay: %d, vmu: %d, fps_limit: %d\n",
               g_fastmem_preset, fastmem >= 0 ? " (wiiu.cfg)" : "", g_controller_type == 1 ? "on" : "off",
               controller_type_set ? " (wiiu.cfg)" : "", rt_width_set ? wiiu_rt_width : opt_width,
               (rt_width_set ? wiiu_rt_width : opt_width) * 3 / 4, rt_width_set ? " (wiiu.cfg)" : "",
               opt_keep_pitch ? "keeps pitch" : "slows down", g_ratio_preset, g_cable_preset, g_frameskip_preset,
               g_render_delay_preset, vmu_mode, wiiu_audio_fps_limit ? 1 : 0);
    }
    printf("[wiiu] file '%s'\n", selectedFilePath);

    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_DSI, on_dsi);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ISI, on_isi);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_PROGRAM, on_program);
    // the watchdog runs on a core neither the emulator nor (normally) the GX2 thread uses
    {
        OSThread &watch = watch_thread;
        const u32 wsize = 64 * 1024;
        u8 *wstack = (u8 *)memalign(16, wsize);
        const u32 other = OSGetCodegenCore() == 2 ? 0 : 2;
        if (OSCreateThread(&watch, watchdog, 0, nullptr, wstack + wsize, wsize, 10,
                           other == 0 ? OS_THREAD_ATTRIB_AFFINITY_CPU0 : OS_THREAD_ATTRIB_AFFINITY_CPU2))
        {
            OSSetThreadName(&watch, "nullDC watchdog");
            OSResumeThread(&watch);
        }
    }

    marker("emulator thread");
    // the JIT's code may only run on the codegen core, so the whole emulator runs there
    static OSThread thread;
    const u32 stack_size = 4 * 1024 * 1024;
    u8 *stack = (u8 *)memalign(16, stack_size);
    u32 core = OSGetCodegenCore();
    OSThreadAttributes affinity = core == 0 ? OS_THREAD_ATTRIB_AFFINITY_CPU0 :
                                  core == 2 ? OS_THREAD_ATTRIB_AFFINITY_CPU2 : OS_THREAD_ATTRIB_AFFINITY_CPU1;
    emu_running = true;
    // one step below the thread starting it (the GX2 thread, or with the graphics core off the main thread on the
    // codegen core): the emulator never yields, and CafeOS doesn't time-slice threads of equal priority, so at the same
    // priority a thread sharing its core would never run again. The others mostly wait, so the emulator gets the core.
    const int emu_priority = OSGetThreadPriority(OSGetCurrentThread()) + 1;
    printf("[wiiu] emulator thread priority %d (main %d)\n", emu_priority, emu_priority - 1);
    if (!OSCreateThread(&thread, emu_thread, 0, nullptr, stack + stack_size, stack_size, emu_priority, affinity))
    {
        printf("[wiiu] could not create the emulator thread\n");
        emu_running = false;
    }
    else
    {
        OSSetThreadName(&thread, "nullDC");
        OSResumeThread(&thread);
    }
    OSTime start = OSGetSystemTime();
    s_emu_start_time = start;
    int last_report = -1;
    bool done = false;
    if (video)
        wiiu_home_menu_start();
    {
        void wiiu_remap_load();   // remap_wiiu.cpp: the remapping settings, this game's over all games'
        wiiu_remap_load();
        wiiu_cheats_load(selectedFilePath);
    }
    while (wiiu_app_running())
    {
        if (video && boot_loading_ui && (done || wiiu_renders > 0 || wiiu_vblanks >= 25))
        {
            wiiu_gx2_hide_ui();
            boot_loading_ui = false;
        }
        if (video && !done)
            wiiu_gx2_frame();   // waits for VSync
        else
            OSSleepTicks(OSMillisecondsToTicks(done ? 10 : 100));
        if (emu_running && !done)
        {
            wiiu_rumble_tick(wiiu_vblanks);
            if (video && !boot_loading_ui)
                wiiu_overlay_tick();
        }
        if (video && !done && emu_running)
            if (const int a = wiiu_home_menu_tick())
            {
                home_relaunch = a == 1 || a == 3 ? a : 0;   // 1: the game list, 2: the Wii U Menu, 3: the game again (restart.txt)
                exit_requested_by_core = true;
            }
        int seconds = (int)OSTicksToSeconds(OSGetSystemTime() - start);
        if (seconds != last_report && !done)
        {
            last_report = seconds;
            printf("[wiiu] t=%d vblanks %u renders %u ta lists %u (sq %u dma %u) pc %08x%s\n", seconds, wiiu_vblanks,
                   wiiu_renders, wiiu_ta_lists, wiiu_ta_sq_blocks, wiiu_ta_dma_blocks, (u32)next_pc, wiiu_fastmem_status());
            if (const char *why = video && emu_running ? crash_guard_tick(wiiu_renders, (u32)next_pc, seconds) : nullptr)
                if (const int a = wiiu_crash_menu(why))
                {
                    home_relaunch = a == 1 || a == 3 ? a : 0;   // as the HOME menu's choices, below
                    exit_requested_by_core = true;
                }
            if (seconds % 5 == 0)
                wiiu_disc_stats();

        }
        if (!done && (!emu_running || exit_requested_by_core))
        {
            wiiu_cheats_unload();
            done = true;
            log_each_line = true;
            write_summary(seconds);
            stop_emulator(&thread);
            request_exit();
        }
    }
    // HOME -> Close (or the request above) ends up here
    if (!done)
        write_summary((int)OSTicksToSeconds(OSGetSystemTime() - start));
    stop_emulator(&thread);
    printf("[wiiu] exit: emulator stopped\n");
    wiiu_audio_shutdown();
    printf("[wiiu] exit: audio down\n");
    wiiu_gx2_shutdown();
    stop_threads();
    printf("[wiiu] exit: graphics down\n");
    log_close();
    app_done = true;
    if (!wiiu_exp_gx2_core)
        WHBProcShutdown();
    return 0;
}
