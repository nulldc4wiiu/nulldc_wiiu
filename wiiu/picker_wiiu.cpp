// Game picker, shown before the emulator starts when wiiu.cfg names no file. The logic (config.txt, the scan of
// the home folder two levels deep, the menu, the help text) is picker/picker_core.c, structured like FBNeo's
// player/picker but kept separately; this file is only the UI for it: Roboto drawn into a 960x720 image shown
// through GX2 like the emulator's framebuffer, and the
// GamePad, Wii Remote, Classic and Pro Controller read through VPAD and KPAD.
// Up/down to choose, A to start, Y (or 1) for help, hold + and - (or HOME) to quit.
#include <coreinit/time.h>
#include <vpad/input.h>
#include <whb/proc.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>
#include "usb_wiiu.h"
#include "cover_wiiu.h"
#include "carousel_wiiu.h"
#include "types.h"
#include <sys/stat.h>   // mkdir (gamecfg/); after types.h, whose config.h redefines the endian macros
#include "kpad_wiiu.h"
#include "font_roboto.h"
#include "picker/picker_core.h"

#include "version_wiiu.h"
#include "updater_wiiu.h"
#include "cheats_wiiu.h"
#include "updates_ui_wiiu.h"

void wiiu_gx2_show_ui(const u32 *px, u32 w, u32 h);
void wiiu_gx2_hide_ui();
void wiiu_gx2_frame();
bool wiiu_app_running();   // main_wiiu.cpp
extern "C" int wiiu_pad_shift;   // ogc_compat.cpp

static bool s_bios_ok = false;
static std::string s_bios_badge = "BIOS: Missing!";
static std::string s_bios_err;
static u32 s_bios_crc = 0;
extern bool wiiu_audio_fps_limit;   // audio_wiiu.cpp

extern "C" unsigned wiiu_bios_crc32() { return (unsigned)s_bios_crc; }

static void validate_bios(const std::string &data_dir)
{
    s_bios_ok = false;
    s_bios_crc = 0;
    s_bios_badge = "BIOS: Missing!";
    s_bios_err.clear();

    const std::string boot_path = data_dir + "/data/dc_boot.bin";
    FILE *f = fopen(boot_path.c_str(), "rb");
    if (!f)
    {
        s_bios_err = "BIOS NOT FOUND: place dc_boot.bin (2 MB) and dc_flash.bin (128 KB) in data/";
        printf("[bios] missing: %s\n", boot_path.c_str());
        return;
    }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != 2097152L)
    {
        fclose(f);
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "INVALID BIOS: dc_boot.bin must be 2,097,152 bytes (2 MB), got " + std::to_string(sz) + " bytes.";
        printf("[bios] %s\n", s_bios_err.c_str());
        return;
    }

    std::vector<unsigned char> buf(16384);
    u32 crc = 0xFFFFFFFFu;
    u32 win = 0;
    bool has_sega = false, has_esag = false;
    bool first_chunk = true, uniform_head = true;
    unsigned char head4[4] = { 0, 0, 0, 0 };
    size_t total = 0;

    while (total < 2097152u)
    {
        const size_t n = fread(buf.data(), 1, buf.size(), f);
        if (n == 0)
            break;
        if (first_chunk)
        {
            first_chunk = false;
            for (int k = 0; k < 4 && (size_t)k < n; k++)
                head4[k] = buf[k];
            const size_t chk = n < 1024 ? n : 1024;
            for (size_t i = 1; i < chk; i++)
                if (buf[i] != buf[0]) { uniform_head = false; break; }
        }
        for (size_t i = 0; i < n; i++)
        {
            const unsigned char b = buf[i];
            win = (win << 8) | b;
            if (win == 0x53454741u) has_sega = true;      // "SEGA"
            else if (win == 0x45534147u) has_esag = true; // byte-swapped "ESAG"
            crc ^= b;
            for (int bit = 0; bit < 8; bit++)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        total += n;
    }
    fclose(f);
    s_bios_crc = ~crc;

    const bool is_archive =
        (head4[0] == 'P' && head4[1] == 'K' && head4[2] == 3 && head4[3] == 4) ||
        (head4[0] == '7' && head4[1] == 'z' && head4[2] == 0xBC && head4[3] == 0xAF) ||
        (head4[0] == 'R' && head4[1] == 'a' && head4[2] == 'r' && head4[3] == '!') ||
        (head4[0] == 0x1F && head4[1] == 0x8B);
    const u32 first_op = (u32)head4[0] | ((u32)head4[1] << 8);

    if (total != 2097152u)
    {
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "CORRUPT BIOS: failed reading dc_boot.bin from SD card.";
    }
    else if (is_archive)
    {
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "INVALID BIOS: dc_boot.bin is a compressed archive (ZIP/7z/RAR). Extract it first.";
    }
    else if (uniform_head || first_op == 0x0000u || first_op == 0xFFFFu)
    {
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "CORRUPT BIOS: dc_boot.bin is blank or damaged (0x00/0xFF). Replace it with a valid Dreamcast BIOS.";
    }
    else if (!has_sega && has_esag)
    {
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "INVALID BIOS: dc_boot.bin is byte-swapped. Use a standard little-endian Dreamcast BIOS.";
    }
    else if (!has_sega)
    {
        s_bios_badge = "BIOS: Invalid!";
        s_bios_err = "INVALID BIOS: dc_boot.bin does not look like a Dreamcast BIOS. Verify your file in data/.";
    }
    else
    {
        const std::string flash_path = data_dir + "/data/dc_flash.bin";
        FILE *ff = fopen(flash_path.c_str(), "rb");
        if (!ff)
        {
            s_bios_badge = "BIOS: Incomplete";
            s_bios_err = "BIOS INCOMPLETE: dc_flash.bin (128 KB) is missing from data/.";
        }
        else
        {
            fseek(ff, 0, SEEK_END);
            const long fsz = ftell(ff);
            fclose(ff);
            if (fsz != 131072L)
            {
                s_bios_badge = "BIOS: Invalid!";
                s_bios_err = "INVALID FLASH: dc_flash.bin must be 131,072 bytes (128 KB), got " + std::to_string(fsz) + " bytes.";
            }
            else
            {
                s_bios_ok = true;
                s_bios_badge = "BIOS: Ready";
                printf("[bios] valid dc_boot.bin crc=%08x + dc_flash.bin (128 KB)\n", (unsigned)s_bios_crc);
                return;
            }
        }
    }
    printf("[bios] invalid (crc=%08x): %s\n", (unsigned)s_bios_crc, s_bios_err.c_str());
}
static std::string settings_home;
std::string wiiu_game_settings_path(const char *game_path);
static bool inspect_gdi_header(const char *gdi_path, bool *out_wince, bool *out_vga,
                               char *out_region, size_t rsz, char *out_prod = nullptr, size_t psz = 0);
static int auto_compat_option(const char *path, int opt_id, const char **out_reason = nullptr);

namespace
{
int s_battery = -1;   // GamePad battery level (0: charging, 1..6: level)
struct TouchTap { bool tapped; int x, y; };
TouchTap s_tap = { false, 0, 0 };
bool s_touch_was = false;
bool s_plus_alone = false, s_plus_dirty = false, s_plus_tapped = false;
bool s_minus_alone = false, s_minus_dirty = false, s_minus_tapped = false;
bool s_carousel_nav = false;
int s_stick_x_dir = 0;
std::string s_last_notice_seen;
u32 s_upd_badge_x = 0, s_upd_badge_w = 0;

// the core's buttons, as a set over all controllers
static float s_right_y;   // right stick of the GamePad or a Classic/Pro Controller: scrolls the synopsis
u32 read_buttons(bool allow_carousel = false)
{
    const bool carousel_nav = allow_carousel && s_carousel_nav;
    u32 b = 0;
    bool plus_now = false, minus_now = false;
    static VPADStatus s_vs;
    static bool s_have_vs = false;
    static int s_stick_dir = 0;   // -1 up, 0 neutral, +1 down (with hysteresis)
    VPADStatus vs;
    VPADReadError ve = VPAD_READ_UNINITIALIZED;
    if (VPADRead(VPAD_CHAN_0, &vs, 1, &ve) == 1 && ve == VPAD_READ_SUCCESS)
    {
        s_vs = vs;
        s_have_vs = true;
        s_battery = vs.battery;

        VPADTouchData tp;
        VPADGetTPCalibratedPoint(VPAD_CHAN_0, &tp, &s_vs.tpNormal);
        const bool down = (tp.touched != 0 && tp.validity == VPAD_VALID);
        if (down && !s_touch_was)
        {
            s_tap.tapped = true;
            const bool full_1280 = carousel_nav && !picker_core_view()->options && !picker_core_view()->help;
            s_tap.x = full_1280 ? (int)tp.x : ((int)tp.x - 160);
            s_tap.y = (int)tp.y;
        }
        s_touch_was = down;
    }
    else if (s_have_vs)
    {
        s_vs.trigger = 0;
    }
    const bool in_opts = picker_core_view()->options != 0;
    const bool in_help = picker_core_view()->help != 0;
    if (s_have_vs)
    {
        s_right_y = s_vs.rightStick.y;
        const float ly = s_vs.leftStick.y;
        const float lx = s_vs.leftStick.x;
        if (s_stick_dir == 0)
            s_stick_dir = (ly > 0.55f) ? -1 : (ly < -0.55f) ? 1 : 0;
        else if ((s_stick_dir == -1 && ly < 0.30f) || (s_stick_dir == 1 && ly > -0.30f))
            s_stick_dir = 0;
        if (s_stick_x_dir == 0)
            s_stick_x_dir = (lx < -0.55f) ? -1 : (lx > 0.55f) ? 1 : 0;
        else if ((s_stick_x_dir == -1 && lx > -0.30f) || (s_stick_x_dir == 1 && lx < 0.30f))
            s_stick_x_dir = 0;

        const u32 trig = s_vs.trigger;
        const u32 active = trig ? trig : s_vs.hold;

        if (active & VPAD_BUTTON_A)
            b |= PICKER_BTN_ACCEPT;
        else if (in_opts && (active & VPAD_BUTTON_RIGHT))
            b |= PICKER_BTN_ACCEPT;
        else if (in_opts && (active & VPAD_BUTTON_LEFT))
            b |= PICKER_BTN_PREV;
        else if (in_help && (active & VPAD_BUTTON_RIGHT))
            b |= PICKER_BTN_PAGE_DOWN;
        else if (in_help && (active & VPAD_BUTTON_LEFT))
            b |= PICKER_BTN_PAGE_UP;
        else if (!in_opts && !in_help && !carousel_nav && (active & VPAD_BUTTON_RIGHT))
            b |= PICKER_BTN_GAME_CFG;
        else if (!in_opts && !in_help && carousel_nav && (active & VPAD_BUTTON_UP))
            b |= PICKER_BTN_GAME_CFG;
        else if (active & VPAD_BUTTON_B)
            b |= PICKER_BTN_BACK;
        else if (active & VPAD_BUTTON_X)
            b |= PICKER_BTN_OPTIONS;
        else if (active & VPAD_BUTTON_Y)
            b |= PICKER_BTN_HELP;
        else if (active & (VPAD_BUTTON_L | VPAD_BUTTON_ZL))
            b |= PICKER_BTN_PAGE_UP;
        else if (active & (VPAD_BUTTON_R | VPAD_BUTTON_ZR))
            b |= PICKER_BTN_PAGE_DOWN;
        else if (!in_opts && !in_help && carousel_nav)
        {
            if ((active & VPAD_BUTTON_LEFT) || s_stick_x_dir == -1)
                b |= PICKER_BTN_UP;
            if ((active & VPAD_BUTTON_RIGHT) || s_stick_x_dir == 1)
                b |= PICKER_BTN_DOWN;
        }
        else
        {
            if ((active & VPAD_BUTTON_UP) || s_stick_dir == -1)
                b |= PICKER_BTN_UP;
            if ((active & VPAD_BUTTON_DOWN) || s_stick_dir == 1)
                b |= PICKER_BTN_DOWN;
        }
        if ((s_vs.hold & (VPAD_BUTTON_PLUS | VPAD_BUTTON_MINUS)) == (VPAD_BUTTON_PLUS | VPAD_BUTTON_MINUS))
            b |= PICKER_BTN_QUIT_COMBO;
        if (s_vs.hold & VPAD_BUTTON_PLUS)  plus_now = true;
        if (s_vs.hold & VPAD_BUTTON_MINUS) minus_now = true;
    }
    for (int c = 0; c < 4; c++)
    {
        static WiiuPad pad[4];
        wiiu_kpad_read(c, &pad[c]);
        const WiiuPad &p = pad[c];
        if (!p.connected)
            continue;
        // Classic/Pro: up 0x0001, left 0x0002, right 0x8000, down 0x4000, A 0x0010, Y 0x0020, X 0x0008, L 0x2000, ZL 0x0080, R 0x0200, ZR 0x0004
        const bool classic = p.ext == 2;
        if (classic && (p.ry > 0.5f || p.ry < -0.5f))
            s_right_y = p.ry;
        if (!in_opts && !in_help && carousel_nav)
        {
            if ((p.core & 0x0100) || (classic && (p.exp & 0x0002)) || p.lx < -0.6f)
                b |= PICKER_BTN_UP;
            if ((p.core & 0x0200) || (classic && (p.exp & 0x8000)) || p.lx > 0.6f)
                b |= PICKER_BTN_DOWN;
            if ((p.core & 0x0800) || (classic && (p.exp & 0x0001)))
                b |= PICKER_BTN_GAME_CFG;
        }
        else
        {
            if ((p.core & 0x0800) || (classic && (p.exp & 0x0001)) || p.ly > 0.6f)
                b |= PICKER_BTN_UP;
            if ((p.core & 0x0400) || (classic && (p.exp & 0x4000)) || p.ly < -0.6f)
                b |= PICKER_BTN_DOWN;
            if (classic && (p.exp & 0x8000))
                b |= in_opts ? PICKER_BTN_ACCEPT : (in_help ? PICKER_BTN_PAGE_DOWN : PICKER_BTN_GAME_CFG);
            if (classic && (p.exp & 0x0002))
                b |= in_opts ? PICKER_BTN_PREV : (in_help ? PICKER_BTN_PAGE_UP : 0);
        }
        if ((p.core & 0x0008) || (classic && (p.exp & 0x0010)))
            b |= PICKER_BTN_ACCEPT;
        if ((p.core & 0x0002) || (classic && (p.exp & 0x0020)))
            b |= PICKER_BTN_HELP;
        if ((p.core & 0x0001) || (classic && (p.exp & 0x0008)))
            b |= PICKER_BTN_OPTIONS;
        if ((p.core & 0x0004) || (classic && (p.exp & 0x0040)))   // B: Wii Remote 0x0004, Classic/Pro 0x0040
            b |= PICKER_BTN_BACK;
        if (classic && (p.exp & 0x2080))
            b |= PICKER_BTN_PAGE_UP;
        if (classic && (p.exp & 0x0204))
            b |= PICKER_BTN_PAGE_DOWN;
        if (((p.core & 0x1010) == 0x1010) || (classic && (p.exp & 0x1400) == 0x1400))
            b |= PICKER_BTN_QUIT_COMBO;
        if ((p.core & 0x0010) || (classic && (p.exp & 0x0400))) plus_now = true;
        if ((p.core & 0x1000) || (classic && (p.exp & 0x1000))) minus_now = true;
    }
    if (minus_now) s_plus_dirty = true;
    if (plus_now)  s_minus_dirty = true;
    if (!plus_now && s_plus_alone && !s_plus_dirty) s_plus_tapped = true;
    if (!minus_now && s_minus_alone && !s_minus_dirty) s_minus_tapped = true;
    if (!plus_now && !minus_now) { s_plus_dirty = false; s_minus_dirty = false; }
    s_plus_alone = plus_now;
    s_minus_alone = minus_now;
    return b;
}

std::string default_folder;   // the games folder when none is chosen
const u32 W = 960, H = 720, MARGIN = 24;   // shown 4:3; Roboto from font_roboto.h (make_font.py)

void show_wide(const u32 *px);   // the menu plus the cover card, below
bool s_in_picker;   // modals fill the screen like the game list; over a game they stay a dimmed box
// Dreamcast Midnight palette (RGBA8888)
const u32 BG            = 0x0B1324FF;
const u32 BG_BAR        = 0x070D19FF;
const u32 CARD_BG       = 0x13203BFF;
const u32 CARD_ALT      = 0x182849FF;
const u32 CARD_BORDER   = 0x243A66FF;
const u32 ROW_SEL       = 0x1E3768FF;
const u32 ACCENT_BLUE   = 0x2B7DE9FF;
const u32 ACCENT_ORANGE = 0xF26522FF;
const u32 FG            = 0xE6EEF8FF;
const u32 HILITE        = 0xFFFFFFFF;
const u32 DIM           = 0x8EA2C2FF;
const u32 WARN_COL      = 0xFF7043FF;
const u32 WARN_BG       = 0x3A1A1AFF;
const u32 OK_COL        = 0x4ADE80FF;
const u32 OK_BG         = 0x133326FF;
const u32 BADGE_BG      = 0x1C3058FF;

void fill_rect(u32 *px, u32 rx, u32 ry, u32 rw, u32 rh, u32 color)
{
    if (rx >= W || ry >= H)
        return;
    const u32 x1 = (rx + rw < W) ? (rx + rw) : W;
    const u32 y1 = (ry + rh < H) ? (ry + rh) : H;
    for (u32 y = ry; y < y1; y++)
        for (u32 x = rx; x < x1; x++)
            px[y * W + x] = color;
}

void draw_border(u32 *px, u32 rx, u32 ry, u32 rw, u32 rh, u32 t, u32 color)
{
    if (rw < t * 2 || rh < t * 2)
        return;
    fill_rect(px, rx, ry, rw, t, color);
    fill_rect(px, rx, ry + rh - t, rw, t, color);
    fill_rect(px, rx, ry, t, rh, color);
    fill_rect(px, rx + rw - t, ry, t, rh, color);
}

u32 text_width(const char *s)
{
    u32 w = 0;
    for (; *s; s++)
        w += *s >= 32 && *s < 127 ? font_glyphs[*s - 32].advance : 0;
    return w;
}

// draws a single line at exact pixel (x, y_px), clipping cleanly with "..." if wider than max_x
void text_px(u32 *px, u32 x, u32 y_px, u32 max_x, const char *s, u32 color)
{
    if (!s || x >= max_x)
        return;
    const u32 avail = max_x - x;
    const u32 full_w = text_width(s);
    const bool trunc = full_w > avail;
    const u32 ell_w = text_width("...");
    const u32 limit = trunc ? (max_x > ell_w ? max_x - ell_w : x) : max_x;
    const u32 cr = color >> 24, cg = (color >> 16) & 255, cb = (color >> 8) & 255;

    auto draw_str = [&](const char *str, u32 lim) {
        for (; *str; str++)
        {
            if (*str < 32 || *str >= 127)
                continue;
            const FontGlyph &g = font_glyphs[*str - 32];
            if (x + g.advance > lim)
                break;
            const unsigned char *a = &font_alpha[g.offset];
            for (int y = 0; y < g.h; y++)
                for (int i = 0; i < g.w; i++)
                {
                    const u32 c = *a++;
                    const int dx = (int)x + g.x + i, dy = (int)y_px + g.y + y;
                    if (!c || dx < 0 || dy < 0 || dx >= (int)W || dy >= (int)H)
                        continue;
                    u32 &d = px[dy * W + dx];
                    const u32 dr = d >> 24, dg = (d >> 16) & 255, db = (d >> 8) & 255;
                    d = (dr + (cr - dr) * c / 255) << 24 | (dg + (cg - dg) * c / 255) << 16 |
                        (db + (cb - db) * c / 255) << 8 | 255;
                }
            x += g.advance;
        }
    };

    draw_str(s, limit);
    if (trunc && x + ell_w <= max_x)
        draw_str("...", max_x);
}

// wraps text inside a pixel box, returning the number of lines drawn
u32 text_wrapped_box(u32 *px, u32 x, u32 y_px, u32 max_w, u32 max_lines, const char *s, u32 color, u32 line_h = FONT_LINE)
{
    if (!s || !*s || max_lines == 0)
        return 0;
    u32 rows = 0;
    std::string rest = s;
    do
    {
        size_t n = 0, space = 0;
        u32 w = 0;
        while (n < rest.size())
        {
            const u32 adv = rest[n] >= 32 && rest[n] < 127 ? font_glyphs[rest[n] - 32].advance : 0;
            if (w + adv > max_w)
                break;
            w += adv;
            if (rest[n] == ' ')
                space = n;
            n++;
        }
        if (n < rest.size() && space)
            n = space;
        if (!n)
            n = 1;
        if (rows + 1 == max_lines && n < rest.size())
        {
            text_px(px, x, y_px + rows * line_h, x + max_w, rest.c_str(), color);
            rows++;
            break;
        }
        text_px(px, x, y_px + rows * line_h, x + max_w, rest.substr(0, n).c_str(), color);
        rows++;
        rest.erase(0, n);
        while (!rest.empty() && rest[0] == ' ')
            rest.erase(0, 1);
    } while (!rest.empty() && rows < max_lines);
    return rows;
}

u32 draw_badge(u32 *px, u32 x, u32 y_px, const char *label, u32 bg_col, u32 fg_col)
{
    const u32 tw = text_width(label);
    const u32 pad_x = 10;
    const u32 bw = tw + pad_x * 2;
    const u32 bh = FONT_LINE + 2;
    fill_rect(px, x, y_px, bw, bh, bg_col);
    draw_border(px, x, y_px, bw, bh, 1, CARD_BORDER);
    text_px(px, x + pad_x, y_px + 1, x + bw - pad_x + 2, label, fg_col);
    return bw;
}

void draw_battery(u32 *px, u32 x, u32 y)
{
    if (s_battery < 0)
        return;
    const u32 bw = 34, bh = 18;
    draw_border(px, x, y, bw, bh, 2, DIM);
    fill_rect(px, x + bw, y + 5, 3, 8, DIM);
    if (s_battery == 0)
    {
        fill_rect(px, x + 4, y + 4, bw - 8, bh - 8, ACCENT_BLUE);
        return;
    }
    const int lvl = s_battery > 6 ? 6 : s_battery;
    const u32 fill_w = (u32)((bw - 8) * lvl / 6);
    const u32 col = lvl <= 2 ? WARN_COL : OK_COL;
    if (fill_w > 0)
        fill_rect(px, x + 4, y + 4, fill_w, bh - 8, col);
}

void draw_scrollbar(u32 *px, u32 x, u32 y, u32 h, int top, int vis, int total)
{
    if (total <= vis || vis <= 0)
        return;
    fill_rect(px, x, y, 5, h, BG_BAR);
    u32 th = (u32)((h * vis) / total);
    if (th < 24) th = 24;
    const u32 max_top = (u32)(total - vis);
    const u32 ty = y + (max_top ? (u32)(((h - th) * top) / max_top) : 0);
    fill_rect(px, x, ty, 5, th, ACCENT_BLUE);
}

struct GameMeta
{
    int sel;
    std::string path;
    std::string ext;
    bool is_bios;
    bool multidisc;
    bool has_cfg;
    bool has_autofix;
    bool has_ipbin;
    bool wince;
    bool vga_ok;
    bool detailed_loaded;
    char region[24];
    char prod_id[16];
};
GameMeta s_meta = { -1, "", "", false, false, false, false, false, false, true, true, "", "" };
std::vector<GameMeta> s_meta_cache;
unsigned s_meta_due_ms = 0;

// Fast, zero-SD-I/O metadata update while scrolling the game list
void refresh_meta(int sel, const picker_entry *e)
{
    if (!e)
        return;
    if (s_meta.sel == sel && s_meta.path == e->path)
        return;

    for (const auto &cached : s_meta_cache)
    {
        if (cached.path == e->path)
        {
            s_meta = cached;
            s_meta.sel = sel;
            return;
        }
    }

    s_meta.sel = sel;
    s_meta.path = e->path;
    s_meta.is_bios = (e->path[0] == 0);
    s_meta.multidisc = (!s_meta.is_bios && strstr(e->path, " (Disc ") != nullptr);
    s_meta.has_cfg = false;
    s_meta.has_autofix = false;
    s_meta.has_ipbin = false;
    s_meta.wince = false;
    s_meta.vga_ok = true;
    s_meta.region[0] = 0;
    s_meta.prod_id[0] = 0;

    if (s_meta.is_bios)
    {
        s_meta.ext = "BIOS";
        s_meta.detailed_loaded = true;
        return;
    }
    const char *dot = strrchr(e->path, '.');
    if (dot && dot[1])
    {
        s_meta.ext = dot + 1;
        for (char &c : s_meta.ext)
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    }
    else
        s_meta.ext = "DISC";

    // Defer SD reads until the cursor rests on this game for 280 ms
    s_meta.detailed_loaded = false;
    s_meta_due_ms = (unsigned)OSTicksToMilliseconds(OSGetSystemTime()) + 280;
}

// Deferred SD read (runs once per unique game after the user pauses on it)
void load_meta_details()
{
    if (s_meta.detailed_loaded || s_meta.is_bios || s_meta.path.empty())
        return;
    if (FILE *cf = fopen(wiiu_game_settings_path(s_meta.path.c_str()).c_str(), "rb"))
    {
        fclose(cf);
        s_meta.has_cfg = true;
    }
    if (s_meta.ext == "GDI")
        s_meta.has_ipbin = inspect_gdi_header(s_meta.path.c_str(), &s_meta.wince, &s_meta.vga_ok,
                                              s_meta.region, sizeof(s_meta.region),
                                              s_meta.prod_id, sizeof(s_meta.prod_id));
    s_meta.has_autofix = (auto_compat_option(s_meta.path.c_str(), 12) >= 0 ||
                          auto_compat_option(s_meta.path.c_str(), 14) >= 0);
    s_meta.detailed_loaded = true;
    s_meta_cache.push_back(s_meta);
}

int picker_list_rows()
{
    const u32 list_h = 584 - 16;
    const u32 row_h = FONT_LINE + 10;
    const int rows = (int)(list_h / row_h);
    return rows > 4 ? rows : 4;
}

int options_count();
const char *option_label(int i);
const char *option_help(int i);

const char *option_category(int i)
{
    if (i == 0 || (i >= 4 && i <= 8) || i == 13 || i == 14)
        return "PERFORMANCE";
    if (i == 2 || i == 11 || i == 12)
        return "VIDEO & DISPLAY";
    if (i == 3 || i == 9 || i == 10)
        return "AUDIO & DISC";
    return "CONTROLS & VMU";
}

void draw_action_btn(u32 *px, u32 x, u32 y, u32 w, u32 h, const char *label, bool primary)
{
    fill_rect(px, x, y, w, h, primary ? ACCENT_ORANGE : CARD_ALT);
    draw_border(px, x, y, w, h, 1, primary ? HILITE : CARD_BORDER);
    const u32 tw = text_width(label);
    const u32 tx = x + (w > tw ? (w - tw) / 2 : 6);
    const u32 ty = y + (h > FONT_LINE ? (h - FONT_LINE) / 2 : 2);
    text_px(px, tx, ty, x + w - 4, label, HILITE);
}

// pure-code Dreamcast GD-ROM emblem (no external images required)
void draw_disc_emblem(u32 *px, int cx, int cy, int r_outer, u32 ring_col, u32 inner_col)
{
    const int r2_out = r_outer * r_outer;
    const int r2_rim = (r_outer - 5) * (r_outer - 5);
    const int r2_mid_hi = 15 * 15;
    const int r2_mid_lo = 11 * 11;
    const int r2_hub = 6 * 6;
    for (int dy = -r_outer; dy <= r_outer; dy++)
    {
        const int py = cy + dy;
        if (py < 0 || py >= (int)H) continue;
        for (int dx = -r_outer; dx <= r_outer; dx++)
        {
            const int pxx = cx + dx;
            if (pxx < 0 || pxx >= (int)W) continue;
            const int d2 = dx * dx + dy * dy;
            if (d2 > r2_out) continue;
            if (d2 >= r2_rim)
                px[py * W + pxx] = ring_col;
            else if (d2 <= r2_hub)
                px[py * W + pxx] = BG_BAR;
            else if (d2 <= r2_mid_hi && d2 >= r2_mid_lo)
                px[py * W + pxx] = inner_col;
            else
                px[py * W + pxx] = CARD_BG;
        }
    }
}

void draw_header_status(u32 *px)
{
    fill_rect(px, 0, 0, W, 56, BG_BAR);
    fill_rect(px, 0, 54, W, 2, ACCENT_BLUE);
    // Dreamcast orange accent stripe on the left
    fill_rect(px, MARGIN, 14, 6, 28, ACCENT_ORANGE);
    text_px(px, MARGIN + 16, 12, 520, "nullDC for Wii U", HILITE);
    const u32 tw = text_width("nullDC for Wii U");
    const u32 vb_w = draw_badge(px, MARGIN + 26 + tw, 11, NULLDC_WIIU_VERSION, BADGE_BG, ACCENT_ORANGE);
    UpdaterInfo uinfo;
    wiiu_updater_get(&uinfo);
    const bool unread_news = uinfo.has_notice && (s_last_notice_seen != uinfo.notice_id);
    const char *ub_txt = uinfo.update_available ? "+ UPDATE!" : (unread_news ? "+ NEWS" : "+ Cheats / Updates");
    const u32 ub_bg = uinfo.update_available ? WARN_BG : (unread_news ? ROW_SEL : CARD_BG);
    const u32 ub_fg = uinfo.update_available ? ACCENT_ORANGE : (unread_news ? OK_COL : DIM);
    s_upd_badge_x = MARGIN + 26 + tw + vb_w + 10;
    s_upd_badge_w = draw_badge(px, s_upd_badge_x, 11, ub_txt, ub_bg, ub_fg);

    // Right side: clock + GamePad battery + VMU/Lightgun state
    OSCalendarTime ct;
    OSTicksToCalendarTime(OSGetTime(), &ct);
    char clk[16];
    snprintf(clk, sizeof(clk), "%02d:%02d", ct.tm_hour, ct.tm_min);
    const u32 clk_w = text_width(clk);
    u32 rx = W - MARGIN - clk_w;
    text_px(px, rx, 12, W - MARGIN, clk, HILITE);

    if (s_battery >= 0)
    {
        rx -= 50;
        draw_battery(px, rx, 19);
    }

    const bool lgun = picker_core_option(1) == 1;
    const int vmu = picker_core_option(15);
    const char *status = lgun ? "LIGHT GUN ON" :
                         (vmu == 2 ? "VMU: GamePad" :
                          vmu == 1 ? "VMU: Corner" : "VMU: Off");
    const u32 sw = text_width(status) + 20;
    if (rx > sw + 340)
        draw_badge(px, rx - sw - 14, 11, status, lgun ? WARN_BG : CARD_BG, lgun ? WARN_COL : DIM);
}

void draw_footer(u32 *px, const char *left_hint, const char *right_text)
{
    fill_rect(px, 0, H - 48, W, 48, BG_BAR);
    fill_rect(px, 0, H - 48, W, 1, CARD_BORDER);
    text_px(px, MARGIN, H - 40, W - 180, left_hint, DIM);
    if (right_text && *right_text)
    {
        const u32 rw = text_width(right_text);
        text_px(px, W - MARGIN - rw, H - 40, W - MARGIN, right_text, HILITE);
    }
}

static int s_scroll, s_scroll_max;   // the synopsis, in lines

// one line per push, repeating while the stick is held; true when the text moved
static bool scroll_synopsis()
{
    static int wait;
    const int dir = s_right_y > 0.5f ? -1 : s_right_y < -0.5f ? 1 : 0;
    if (!dir)
        wait = 0;
    else if (wait-- <= 0)
    {
        wait = 8;   // frames
        const int to = std::max(0, std::min(s_scroll + dir, s_scroll_max));
        if (to != s_scroll)
        {
            s_scroll = to;
            return true;
        }
    }
    return false;
}

// the cover card, drawn with the menu's own colours and lines; side's x 0 is screen x W - 8
static void draw_cover_card(u32 *side)
{
    fill_rect(side, 0, 0, W, H, BG);
    fill_rect(side, 0, 0, W, 56, BG_BAR);
    fill_rect(side, 0, 54, W, 2, ACCENT_BLUE);
    fill_rect(side, 0, H - 48, W, 48, BG_BAR);
    fill_rect(side, 0, H - 48, W, 1, CARD_BORDER);

    const u32 card_y = 68, card_w = COVER_PANEL_W + 8 - MARGIN, card_h = 584;
    fill_rect(side, 0, card_y, card_w, card_h, CARD_BG);
    draw_border(side, 0, card_y, card_w, card_h, 1, CARD_BORDER);
    fill_rect(side, 1, card_y + 1, card_w - 2, 38, CARD_ALT);
    fill_rect(side, 1, card_y + 39, card_w - 2, 1, CARD_BORDER);
    text_px(side, 16, card_y + 6, card_w - 8, "Cover Art", HILITE);

    const u32 *art;
    int w, h;
    u32 y = card_y + 52;
    if (cover_image(&art, &w, &h))
    {
        const u32 x0 = (card_w - w) / 2;
        for (int row = 0; row < h; row++)
            memcpy(&side[(y + row) * W + x0], &art[row * w], w * 4);
        draw_border(side, x0 - 1, y - 1, w + 2, h + 2, 1, CARD_BORDER);
        y += h + 14;
    }
    const u32 text_end = card_y + card_h - FONT_LINE - 12;
    if (*cover_message())
        y += FONT_LINE * text_wrapped_box(side, 12, y, card_w - 24, 4, cover_message(), DIM);
    static std::string last;
    const std::string text = cover_synopsis();
    if (text != last)
        last = text, s_scroll = 0;   // another game
    s_scroll_max = 0;
    if (text.empty())
        return;
    // word wrap, then show the lines from the scroll position
    std::vector<std::string> lines(1);
    for (size_t a = 0; a < text.size();)
    {
        const size_t z = std::min(text.find(' ', a), text.size());
        const std::string word = text.substr(a, z - a);
        a = z + 1;
        if (word.empty())
            continue;
        if (!lines.back().empty() && text_width((lines.back() + " " + word).c_str()) > card_w - 34)
            lines.push_back(word);
        else
            lines.back() += (lines.back().empty() ? "" : " ") + word;
    }
    const int rows = (text_end - y) / FONT_LINE, total = (int)lines.size();
    s_scroll_max = std::max(0, total - rows);
    s_scroll = std::min(s_scroll, s_scroll_max);
    for (int i = 0; i < rows && s_scroll + i < total; i++)
        text_px(side, 12, y + i * FONT_LINE, card_w - 14, lines[s_scroll + i].c_str(), FG);
    if (s_scroll_max)
        draw_scrollbar(side, card_w - 10, y, rows * FONT_LINE, s_scroll, rows, total);
    text_px(side, 12, text_end + 4, card_w - 8, "Text: Wikipedia (CC BY-SA)", DIM);
}

// the 960x720 menu as the left part of a 16:9 picture, so nothing is stretched
void show_wide(const u32 *px)
{
    (void)&draw_cover_card;
    const u32 full_w = W + COVER_PANEL_W;
    const u32 pad_l = COVER_PANEL_W / 2;
    static std::vector<u32> wide(full_w * H);
    for (u32 y = 0; y < H; y++)
    {
        u32 bg_col = BG;
        if (y < 54) bg_col = BG_BAR;
        else if (y < 56) bg_col = ACCENT_BLUE;
        else if (y == H - 48) bg_col = CARD_BORDER;
        else if (y > H - 48) bg_col = BG_BAR;

        u32 *row = &wide[y * full_w];
        for (u32 x = 0; x < pad_l; x++) row[x] = bg_col;
        memcpy(row + pad_l, &px[y * W], W * 4);
        for (u32 x = pad_l + W; x < full_w; x++) row[x] = bg_col;
    }
    wiiu_gx2_show_ui(wide.data(), full_w, H);
}

void draw(u32 *px)
{
    const picker_view &v = *picker_core_view();
    for (u32 i = 0; i < W * H; i++)
        px[i] = BG;
    draw_header_status(px);

    if (v.options)
    {
        const u32 card_x = MARGIN, card_y = 68, card_w = W - MARGIN * 2, card_h = 468;
        fill_rect(px, card_x, card_y, card_w, card_h, CARD_BG);
        draw_border(px, card_x, card_y, card_w, card_h, 1, CARD_BORDER);

        // Top category sub-bar inside options card
        fill_rect(px, card_x + 1, card_y + 1, card_w - 2, 38, CARD_ALT);
        fill_rect(px, card_x + 1, card_y + 39, card_w - 2, 1, CARD_BORDER);
        text_px(px, card_x + 16, card_y + 6, card_x + 360, "Global Options", HILITE);
        const char *cat = option_category(v.opt_sel);
        const u32 cw = text_width(cat) + 20;
        draw_badge(px, card_x + card_w - cw - 14, card_y + 5, cat, BADGE_BG, ACCENT_BLUE);

        const int n = options_count();
        const u32 list_y = card_y + 44, list_h = card_h - 52;
        const u32 row_h = FONT_LINE + 8;
        const int max_vis = (int)(list_h / row_h);
        int top = v.opt_sel - max_vis / 2;
        if (top > n - max_vis) top = n - max_vis;
        if (top < 0) top = 0;
        const int vis = (n < max_vis) ? n : max_vis;

        for (int k = 0; k < vis; k++)
        {
            const int i = top + k;
            const u32 ry = list_y + (u32)k * row_h;
            const bool is_sel = (i == v.opt_sel);
            if (is_sel)
            {
                fill_rect(px, card_x + 8, ry, card_w - 26, row_h - 2, ROW_SEL);
                fill_rect(px, card_x + 8, ry, 5, row_h - 2, ACCENT_ORANGE);
            }
            text_px(px, card_x + 24, ry + 3, card_x + card_w - 480, option_label(i), is_sel ? HILITE : FG);
            const char *val = picker_core_option_value(i);
            std::string folder;
            if (!strcmp(option_label(i), "Games folder"))
            {
                folder = picker_core_content_dir();
                if (folder == default_folder)
                    folder = "Default (SD + USB)";
                else
                    while (folder.size() > 4 && text_width(folder.c_str()) > 420)
                        folder = "..." + folder.substr(4);
                val = folder.c_str();
            }
            const u32 vw = text_width(val);
            text_px(px, card_x + card_w - 30 - vw, ry + 3, card_x + card_w - 24, val, is_sel ? ACCENT_ORANGE : DIM);
        }
        draw_scrollbar(px, card_x + card_w - 12, list_y, list_h, top, vis, n);

        // Help card below options
        const u32 hy = card_y + card_h + 12, hh = (H - 58) - hy;
        fill_rect(px, card_x, hy, card_w, hh, CARD_ALT);
        draw_border(px, card_x, hy, card_w, hh, 1, CARD_BORDER);
        if (option_help(v.opt_sel))
            text_wrapped_box(px, card_x + 16, hy + 10, card_w - 32, 3, option_help(v.opt_sel), FG);

        char cnt[24];
        snprintf(cnt, sizeof(cnt), "%d / %d", v.opt_sel + 1, n);
        draw_footer(px, "A / Left-Right: Change   Y: Profiles / Reset   B / X: Back", cnt);
    }
    else if (v.help)
    {
        const u32 card_x = MARGIN, card_y = 68, card_w = W - MARGIN * 2, card_h = H - 128;
        fill_rect(px, card_x, card_y, card_w, card_h, CARD_BG);
        draw_border(px, card_x, card_y, card_w, card_h, 1, CARD_BORDER);

        // Top tab bar for Help pages (clickable via GamePad touch)
        const int pages = picker_core_help_pages();
        static const char *const tab_names[4] = { "1. Setup", "2. Controls", "3. Fixes", "4. Tuning" };
        fill_rect(px, card_x + 1, card_y + 1, card_w - 2, 42, CARD_ALT);
        fill_rect(px, card_x + 1, card_y + 43, card_w - 2, 1, CARD_BORDER);
        const u32 tab_w = (card_w - 2) / (u32)(pages > 0 ? pages : 1);
        for (int p = 1; p <= pages && p <= 4; p++)
        {
            const u32 tx = card_x + 1 + (u32)(p - 1) * tab_w;
            const bool active = (v.help == p);
            if (active)
            {
                fill_rect(px, tx, card_y + 1, tab_w, 42, ROW_SEL);
                fill_rect(px, tx, card_y + 39, tab_w, 4, ACCENT_ORANGE);
            }
            const u32 tw = text_width(tab_names[p - 1]);
            text_px(px, tx + (tab_w > tw ? (tab_w - tw) / 2 : 8), card_y + 8, tx + tab_w - 6,
                    tab_names[p - 1], active ? HILITE : DIM);
        }

        const char *lines[16];
        const int n = picker_core_help_lines(lines, 16);
        u32 py = card_y + 56;
        for (int i = 0; i < n && py + FONT_LINE < card_y + card_h - 10; i++)
        {
            const char *s = lines[i];
            if (i == 0)
            {
                const u32 used = text_wrapped_box(px, card_x + 20, py, card_w - 40, 2, s, ACCENT_ORANGE);
                py += used * FONT_LINE + 8;
            }
            else if (s[0] == '[')
            {
                const char *close = strchr(s, ']');
                if (close && close[1] == ' ')
                {
                    std::string tag(s, (size_t)(close - s + 1));
                    const u32 tw = text_width(tag.c_str());
                    text_px(px, card_x + 20, py, card_x + 20 + tw + 4, tag.c_str(), ACCENT_BLUE);
                    const u32 used = text_wrapped_box(px, card_x + 28 + tw, py, card_w - 48 - tw, 2, close + 2, FG);
                    py += used * FONT_LINE + 4;
                    continue;
                }
                const u32 used = text_wrapped_box(px, card_x + 20, py, card_w - 40, 2, s, FG);
                py += used * FONT_LINE + 4;
            }
            else
            {
                const u32 col = strstr(s, "BIOS NOT FOUND") ? WARN_COL : FG;
                const u32 used = text_wrapped_box(px, card_x + 20, py, card_w - 40, 3, s, col);
                py += used * FONT_LINE + 4;
            }
        }
        char pg[24];
        snprintf(pg, sizeof(pg), "Page %d / %d", v.help, pages);
        draw_footer(px, "Left/Right or L/R: Switch Tab   Y: Next   B / A: Back to Games", pg);
    }
    else
    {
        // Two-column layout: Left = Game List, Right = Selected Game Info Card
        const u32 lx = MARGIN, ly = 68, lw = 556, lh = 584;
        const u32 rx = lx + lw + 16, ry = 68, rw = W - MARGIN - rx, rh = 584;

        fill_rect(px, lx, ly, lw, lh, CARD_BG);
        draw_border(px, lx, ly, lw, lh, 1, CARD_BORDER);

        const u32 row_h = FONT_LINE + 10;
        for (int i = 0; i < v.visible && v.top + i < v.count; i++)
        {
            const int idx = v.top + i;
            const picker_entry *e = picker_core_entry(idx);
            const u32 item_y = ly + 8 + (u32)i * row_h;
            const bool is_sel = (idx == v.sel);
            if (is_sel)
            {
                fill_rect(px, lx + 8, item_y, lw - 24, row_h - 3, ROW_SEL);
                fill_rect(px, lx + 8, item_y, 5, row_h - 3, ACCENT_ORANGE);
            }
            // Small format label on the right of each row
            const char *tag = (e->path[0] == 0) ? "BIOS" :
                              (strrchr(e->path, '.') ? strrchr(e->path, '.') + 1 : "");
            char up_tag[8] = "";
            for (int k = 0; k < 4 && tag[k]; k++)
                up_tag[k] = (tag[k] >= 'a' && tag[k] <= 'z') ? (char)(tag[k] - 'a' + 'A') : tag[k];
            const u32 tag_w = text_width(up_tag);
            const u32 name_max_x = lx + lw - 26 - (tag_w ? tag_w + 14 : 0);

            text_px(px, lx + 22, item_y + 4, name_max_x, e->name, is_sel ? HILITE : FG);
            if (up_tag[0])
                text_px(px, lx + lw - 24 - tag_w, item_y + 4, lx + lw - 18, up_tag, is_sel ? ACCENT_ORANGE : DIM);
        }
        draw_scrollbar(px, lx + lw - 11, ly + 8, lh - 16, v.top, v.visible, v.count);

        // Right column: Selected Game Details
        fill_rect(px, rx, ry, rw, rh, CARD_BG);
        draw_border(px, rx, ry, rw, rh, 1, CARD_BORDER);

        const picker_entry *sel_e = picker_core_entry(v.sel);
        if (sel_e)
        {
            refresh_meta(v.sel, sel_e);
            cover_request((default_folder + "/covers").c_str(), sel_e->path);

            // Top Dreamcast disc banner (pure-code emblem, no external images)
            const u32 art_x = rx + 14, art_y = ry + 14, art_w = rw - 28, art_h = 104;
            fill_rect(px, art_x, art_y, art_w, art_h, CARD_ALT);
            draw_border(px, art_x, art_y, art_w, art_h, 1, CARD_BORDER);
            fill_rect(px, art_x, art_y + art_h - 4, art_w, 4, s_meta.wince ? WARN_COL : ACCENT_ORANGE);
            const u32 emb_col = s_meta.wince ? WARN_COL : (s_meta.is_bios ? ACCENT_BLUE : ACCENT_ORANGE);
            draw_disc_emblem(px, (int)(art_x + 44), (int)(art_y + art_h / 2 - 2), 26, emb_col, ACCENT_BLUE);
            const char *hero = s_meta.is_bios ? "DREAMCAST BIOS" : s_meta.ext.c_str();
            text_px(px, art_x + 84, art_y + 22, art_x + art_w - 10, hero, HILITE);
            const char *sub_hero = s_meta.is_bios ? "VMU & System Settings" :
                                   (s_meta.multidisc ? "Multi-Disc Game" : "Dreamcast Disc");
            text_px(px, art_x + 84, art_y + 54, art_x + art_w - 10, sub_hero, DIM);

            // Full wrapped title
            u32 cy = art_y + art_h + 14;
            cy += text_wrapped_box(px, rx + 16, cy, rw - 32, 3, sel_e->name, HILITE) * FONT_LINE + 10;

            // Badges row
            u32 bx = rx + 16;
            bx += draw_badge(px, bx, cy, s_meta.ext.c_str(), BADGE_BG, HILITE) + 8;
            if (s_meta.multidisc)
                bx += draw_badge(px, bx, cy, "MULTI-DISC", BADGE_BG, ACCENT_BLUE) + 8;
            if (s_meta.has_cfg && bx + 95 < rx + rw - 12)
                draw_badge(px, bx, cy, "CUSTOM", OK_BG, OK_COL);
            else if (s_meta.has_autofix && bx + 100 < rx + rw - 12)
                draw_badge(px, bx, cy, "AUTO-FIX", OK_BG, OK_COL);
            cy += FONT_LINE + 14;

            // IP.BIN compatibility info (when available for GDI)
            if (s_meta.has_ipbin)
            {
                if (s_meta.region[0])
                {
                    char reg_line[48];
                    snprintf(reg_line, sizeof(reg_line), "Region: %s", s_meta.region);
                    text_px(px, rx + 16, cy, rx + rw - 16, reg_line, DIM);
                    cy += FONT_LINE + 2;
                }
                if (s_meta.wince)
                {
                    fill_rect(px, rx + 14, cy, rw - 28, FONT_LINE * 2 + 12, WARN_BG);
                    draw_border(px, rx + 14, cy, rw - 28, FONT_LINE * 2 + 12, 1, WARN_COL);
                    text_wrapped_box(px, rx + 22, cy + 6, rw - 44, 2, "Windows CE: Not supported yet", WARN_COL);
                    cy += FONT_LINE * 2 + 20;
                }
                else
                {
                    const char *vga_txt = s_meta.vga_ok ? "Video: VGA Supported" : "Non-VGA: Use Composite";
                    draw_badge(px, rx + 16, cy, vga_txt, s_meta.vga_ok ? OK_BG : WARN_BG,
                               s_meta.vga_ok ? OK_COL : WARN_COL);
                    cy += FONT_LINE + 14;
                }
            }

            // Contextual 1-line helper tip (shown only if there is room above the bottom summary)
            const u32 sum_y = ry + rh - 176;
            if (cy + FONT_LINE + 4 < sum_y)
            {
                const char *tip = s_meta.is_bios ? "Format or manage VMU here" :
                                  s_meta.has_cfg ? "Custom per-game config active" :
                                  s_meta.has_autofix ? "Auto-fix enabled for this game" :
                                  s_meta.multidisc ? "Swap discs in HOME menu" :
                                  "Right: Per-game settings";
                const u32 tip_col = (s_meta.has_ipbin && !s_meta.vga_ok) ? WARN_COL :
                                    s_meta.has_cfg ? OK_COL : DIM;
                text_px(px, rx + 16, cy, rx + rw - 16, tip, tip_col);
            }

            // Active quick profile summary pinned above action buttons
            fill_rect(px, rx + 14, sum_y, rw - 28, 1, CARD_BORDER);
            char cfg1[64], cfg2[64];
            snprintf(cfg1, sizeof(cfg1), "3D: %s  |  %s", picker_core_option_value(2),
                     picker_core_option(12) == 0 ? "VGA" : (picker_core_option(12) == 1 ? "Comp" : "RGB"));
            snprintf(cfg2, sizeof(cfg2), "Disc: %s  |  2P: %s",
                     picker_core_option(10) == 2 ? "Instant" : (picker_core_option(10) == 1 ? "Real" : "4x"),
                     picker_core_option(16) == 1 ? "On" : "Off");
            text_px(px, rx + 16, sum_y + 8, rx + rw - 16, cfg1, DIM);
            text_px(px, rx + 16, sum_y + 8 + FONT_LINE, rx + rw - 16, cfg2, DIM);

            // BIOS status badge
            const u32 bios_y = ry + rh - 94;
            draw_badge(px, rx + 14, bios_y, s_bios_badge.c_str(),
                       s_bios_ok ? OK_BG : WARN_BG, s_bios_ok ? OK_COL : WARN_COL);

            // Touchable action buttons at the bottom of the right card
            const u32 btn_y = ry + rh - 52, btn_h = 38;
            if (s_meta.is_bios)
                draw_action_btn(px, rx + 14, btn_y, rw - 28, btn_h, "Open BIOS (A)", true);
            else
            {
                draw_action_btn(px, rx + 14, btn_y, 134, btn_h, "Play (A)", true);
                draw_action_btn(px, rx + 156, btn_y, rw - 170, btn_h, "Per-Game (>)", false);
            }
        }

        char count[24];
        snprintf(count, sizeof(count), "%d / %d", v.sel + 1, v.count);
        draw_footer(px, "A: Play   Right: Per-Game   X: Options   Y: Help   +: Updates", count);
    }
    show_wide(px);
}

void draw_loading_popup(u32 *px)
{
    const char *msg = "Saving settings...";
    const u32 bw = 360, bh = FONT_LINE + 40;
    const u32 bx = (W - bw) / 2;
    const u32 by = (H - bh) / 2;
    fill_rect(px, bx, by, bw, bh, BG_BAR);
    draw_border(px, bx, by, bw, bh, 2, ACCENT_ORANGE);
    const u32 tx = (W - text_width(msg)) / 2;
    text_px(px, tx, by + 20, bx + bw - 12, msg, HILITE);
    show_wide(px);
}

void draw_launching_screen(u32 *px, const char *name, bool is_bios)
{
    for (u32 i = 0; i < W * H; i++)
        px[i] = BG;
    draw_header_status(px);
    const u32 bw = 640, bh = 250;
    const u32 bx = (W - bw) / 2, by = (H - bh) / 2;
    fill_rect(px, bx, by, bw, bh, CARD_BG);
    draw_border(px, bx, by, bw, bh, 2, CARD_BORDER);
    const u32 accent = is_bios ? ACCENT_BLUE : ACCENT_ORANGE;
    fill_rect(px, bx + 2, by + bh - 6, bw - 4, 4, accent);
    draw_disc_emblem(px, (int)(W / 2), (int)(by + 52), 26, accent, ACCENT_BLUE);
    const char *hdr = is_bios ? "Launching Dreamcast BIOS..." : "Loading Dreamcast Game...";
    const u32 hw = text_width(hdr);
    text_px(px, (W - hw) / 2, by + 92, bx + bw - 20, hdr, accent);
    const char *title = (name && *name) ? name : "Dreamcast";
    const u32 nw = text_width(title);
    if (nw <= bw - 48)
        text_px(px, (W - nw) / 2, by + 132, bx + bw - 24, title, HILITE);
    else
        text_wrapped_box(px, bx + 24, by + 124, bw - 48, 2, title, HILITE);
    const char *sub = is_bios ? "Initializing system BIOS, please wait..."
                              : "Mounting disc & initializing BIOS, please wait...";
    const u32 sw = text_width(sub);
    text_px(px, (W - sw) / 2, by + 198, bx + bw - 20, sub, DIM);
    draw_footer(px, "", "");
    show_wide(px);
}
// Options page (picker_core); main_wiiu.cpp reads them with wiiu_picker_options, picker shown or not
const char *const on_off[] = { "on", "off" }, *const off_on[] = { "off", "on" };
const char *const sizes[] = { "960x720", "640x480" }, *const slow_sound[] = { "slows down", "keeps pitch" };
const char *const sound_buf[] = { "100 ms", "46 ms" };
const char *const disc_speed[] = { "4x drive", "real drive", "instant" };
const char *const ratios[] = { "4:3 original", "16:9 fullscreen" };
const char *const cables[] = { "VGA (480p 60Hz)", "Composite", "RGB SCART" };
const char *const fskips[] = { "0 (off)", "1", "2", "auto", "auto max" };
const char *const rdelays[] = { "flycast (auto)", "on (hw-like)", "off (instant)" };
const char *const vmu_modes[] = { "off", "corner (bottom-left)", "gamepad dedicated" };
const char *const fps_limits[] = { "audio sync", "off (unlocked)" };
const char *const folder_values[] = { "" };
const char *const menu_views[] = { "carousel", "list" };
const picker_option options[] = {
    { "fastmem", "Fast memory",
      "Dreamcast memory mapped straight into the Wii U's: about 12% faster in 3D games. Turn it off if a game "
      "crashes.", on_off, 2, 0 },
    { "lightgun", "Force gun on",
      "Light-gun games (House of the Dead 2, ...) turn the gun on by themselves; this forces it on for one that "
      "isn't recognised. For this run only, never saved: the Wii Remote's pointer aims, B shoots, A reloads.",
      off_on, 2, 0, 1 },
    { "render", "3D resolution",
      "640x480 is the Dreamcast's own: half the GPU work, so heavy 3D games (Soulcalibur) show more frames, a "
      "little softer.", sizes, 2, 0 },
    { "slow_sound", "Sound when slow",
      "When a game runs below full speed, its sound either slows down with it (smooth, lower pitch) or keeps "
      "its pitch (short gaps).", slow_sound, 2, 1 },
    // the console-tested speed settings (main_wiiu.cpp's defaults); wiiu.cfg still overrides any of them
    { "gfx_core", "Graphics on own core",
      "Graphics on a core of its own, away from the emulated CPU: the biggest speedup (Soulcalibur fights 97% to "
      "131%). Next start.", on_off, 2, 0 },
    { "sound_core", "Sound on own core",
      "Sound mixing on a core of its own: about 12% faster. Turn it off if sounds or music go missing (the "
      "Dreamcast chime, streamed music). Next start.", on_off, 2, 0 },
    { "jit_fast", "Faster CPU code",
      "Speedups in the emulated CPU's translated code (memory addressing, vector maths, block lookup, store "
      "queue). Turn it off if a game behaves oddly. Next start.", on_off, 2, 0 },
    { "smooth", "Smooth frames",
      "Lets two finished frames wait to be shown, so fewer are dropped when frames arrive in bursts. Adds one "
      "frame of delay. Next start.", on_off, 2, 0 },
    { "code_check", "Reloaded code check",
      "Catches games that load new code over old (fixes Marvel vs. Capcom 2's crash in attract mode). Costs "
      "nothing in other games. Next start.", on_off, 2, 0 },
    { "sound_buf", "Sound buffer",
      "100 ms means fewer gaps when a game slows down; 46 ms means less delay between picture and sound. Next start.",
      sound_buf, 2, 0 },
    { "disc_speed", "Disc speed",
      "How fast the emulated disc drive reads. 4x drive: loads take a quarter of a real Dreamcast's time, without "
      "the pauses. Real drive: as on a Dreamcast. Instant: shortest loads, but the game freezes for a moment as it "
      "loads. Next start.", disc_speed, 3, 0 },
    { "ratio", "Aspect ratio",
      "4:3 original keeps the Dreamcast proportion with side bars; 16:9 stretches to fill the screen.",
      ratios, 2, 0 },
    { "cable", "Video cable",
      "VGA forces 480p 60Hz progressive (best). Switch to Composite or RGB if a non-VGA game refuses to boot.",
      cables, 3, 0 },
    { "frameskip", "Frameskip",
      "Drops renders when behind real time so game speed stays at 100%. Use auto on heavy scenes.",
      fskips, 5, 0 },
    { "render_delay", "Render IRQ timing",
      "Flycast (default) paces render-done IRQs by scene size. Use 'on' for MvC2/CvS2 if framerate drops.",
      rdelays, 3, 0 },
    { "vmu_screen", "VMU on GamePad",
      "Off: hidden. Corner: small VMU in bottom-left of GamePad. Dedicated: full VMU + FPS on GamePad while TV shows the game.",
      vmu_modes, 3, 1 },
    { "pad1_p2", "1st pad as Player 2",
      "Off: GamePad and 1st controller share Player 1. On: GamePad is Player 1 and 1st controller (Pro/Classic/Wiimote) becomes Player 2.",
      off_on, 2, 0 },
    { "fps_limit", "FPS limiter",
      "Audio sync holds real 60Hz speed (default). Off removes audio-queue waits if 2D games stutter with frameskip off.",
      fps_limits, 2, 0 },
    // not a value to cycle: A opens the folder browser (folder_browser_modal); content= holds the choice
    { "games_folder", "Games folder",
      "Press A to choose where your games are, on the SD card or USB drive. The default lists wiiu/nulldc on both.",
      folder_values, 1, 0, 1 },
    { "menu_view", "Menu view",
      "Carousel shows 3D Dreamcast cases (default); List shows the 3-column view. Press MINUS anytime to switch.",
      menu_views, 2, 0 },
    { "case_frame", "Dreamcast case frame",
      "Adds the curved Dreamcast spine and acrylic jewel-case frame over game covers in Carousel view.",
      on_off, 2, 0 },
    { "launch_anim", "Launch animation",
      "Plays the Dreamcast case-opening and disc-insertion animation before booting a game (A/B skips).",
      on_off, 2, 0 },
};
int options_count() { return (int)(sizeof(options) / sizeof(options[0])); }
const int WIIU_GAME_OPTIONS = 4;   // fastmem, lightgun, render, slow_sound: read after the game is chosen
const char *option_label(int i) { return options[i].label; }
const char *option_help(int i) { return i >= 0 && i < options_count() ? options[i].help : nullptr; }
} // namespace

uint32_t wiiu_ui_font_line() { return FONT_LINE; }
uint32_t wiiu_ui_text_width(const char *s) { return text_width(s); }
void wiiu_ui_text_px(uint32_t *px, uint32_t x, uint32_t y, uint32_t max_x, const char *s, uint32_t col) { text_px(px, x, y, max_x, s, col); }
uint32_t wiiu_ui_text_wrapped(uint32_t *px, uint32_t x, uint32_t y, uint32_t max_w, uint32_t max_lines, const char *s, uint32_t col) { return text_wrapped_box(px, x, y, max_w, max_lines, s, col); }
uint32_t wiiu_ui_draw_badge(uint32_t *px, uint32_t x, uint32_t y, const char *label, uint32_t bg, uint32_t fg) { return draw_badge(px, x, y, label, bg, fg); }

// the HOME menu (home_menu_wiiu.cpp), drawn over the paused game as a modern floating modal card
void wiiu_menu_draw(u32 *px, const char *title, const char *const *rows, int n, int sel, const char *help)
{
    for (u32 i = 0; i < W * H; i++)
        px[i] = s_in_picker ? BG : 0x050914B4;   // over a game: a dark dimmed overlay
    if (s_in_picker)
    {
        draw_header_status(px);
        draw_footer(px, "", "");
    }

    const u32 mx = s_in_picker ? MARGIN : 96, my = s_in_picker ? 68 : 44;
    const u32 mw = W - mx * 2, mh = s_in_picker ? 584 : H - 88;
    fill_rect(px, mx, my, mw, mh, CARD_BG);
    draw_border(px, mx, my, mw, mh, 2, CARD_BORDER);

    // Modal header
    fill_rect(px, mx + 2, my + 2, mw - 4, 52, BG_BAR);
    fill_rect(px, mx + 2, my + 52, mw - 4, 2, ACCENT_BLUE);
    fill_rect(px, mx + 16, my + 14, 5, 26, ACCENT_ORANGE);
    text_px(px, mx + 30, my + 12, mx + mw - 20, title, HILITE);

    // Rows area
    const u32 list_y = my + 64;
    const u32 help_h = 112;
    const u32 list_h = mh - 64 - help_h - 12;
    const u32 row_h = FONT_LINE + 6;
    const int max_vis = (int)(list_h / row_h) > 1 ? (int)(list_h / row_h) : 1;
    int top = 0;
    if (n > max_vis)
    {
        top = sel - max_vis / 2;
        if (top > n - max_vis) top = n - max_vis;
        if (top < 0) top = 0;
    }
    const int vis = n < max_vis ? n : max_vis;
    for (int k = 0; k < vis; k++)
    {
        const int i = top + k;
        const u32 ry = list_y + (u32)k * row_h;
        const bool is_sel = (i == sel);
        if (is_sel)
        {
            fill_rect(px, mx + 14, ry, mw - 36, row_h - 2, ROW_SEL);
            fill_rect(px, mx + 14, ry, 5, row_h - 2, ACCENT_ORANGE);
        }
        text_px(px, mx + 28, ry + 3, mx + mw - 28, rows[i], is_sel ? HILITE : FG);
    }
    draw_scrollbar(px, mx + mw - 16, list_y, list_h, top, vis, n);

    // Help card + button hint at bottom of modal
    const u32 hy = my + mh - help_h - 2;
    fill_rect(px, mx + 2, hy, mw - 4, help_h, BG_BAR);
    fill_rect(px, mx + 2, hy, mw - 4, 1, CARD_BORDER);
    if (help)
        text_wrapped_box(px, mx + 18, hy + 10, mw - 36, 2, help, FG);
    text_px(px, mx + 18, hy + help_h - FONT_LINE - 4, mx + mw - 18, "A: Select   B / HOME: Back", DIM);
}

void wiiu_menu_size(u32 *w, u32 *h) { *w = W; *h = H; }

// hit-tests a GamePad touch (in 960x720 UI coords) against wiiu_menu_draw's rows; -1 if none
int wiiu_menu_hit_row(int ui_x, int ui_y, int n, int sel)
{
    if (n <= 0)
        return -1;
    const int mx = s_in_picker ? (int)MARGIN : 96, my = s_in_picker ? 68 : 44;
    const int mw = (int)W - mx * 2, mh = s_in_picker ? 584 : (int)H - 88;
    const int list_y = my + 64;
    const int help_h = 112;
    const int list_h = mh - 64 - help_h - 12;
    const int row_h = (int)FONT_LINE + 6;
    if (ui_x < mx + 10 || ui_x > mx + mw - 18 || ui_y < list_y || ui_y >= list_y + list_h)
        return -1;
    const int max_vis = (list_h / row_h) > 1 ? (list_h / row_h) : 1;
    int top = 0;
    if (n > max_vis)
    {
        top = sel - max_vis / 2;
        if (top > n - max_vis) top = n - max_vis;
        if (top < 0) top = 0;
    }
    const int vis = n < max_vis ? n : max_vis;
    const int k = (ui_y - list_y) / row_h;
    return (k >= 0 && k < vis) ? (top + k) : -1;
}

// a small label in the top left over the running game (fast-forward): dark toast with orange accent
void wiiu_label_draw(u32 *px, const char *s)
{
    for (u32 i = 0; i < W * H; i++)
        px[i] = 0;
    const u32 width = text_width(s);
    const u32 bx = MARGIN - 8, by = 18;
    const u32 bw = (width + 28 < W - bx) ? (width + 28) : (W - bx);
    const u32 bh = FONT_LINE + 10;
    fill_rect(px, bx, by, bw, bh, 0x0B1324DC);
    fill_rect(px, bx, by, 4, bh, ACCENT_ORANGE);
    text_px(px, bx + 12, by + 5, bx + bw - 8, s, HILITE);
}


static void setup(const char *home)
{
    static std::string data_dir;
    settings_home = home;
    if (!settings_home.empty() && settings_home.back() != '/')
        settings_home.push_back('/');
    data_dir = home;
    while (data_dir.size() > 1 && data_dir.back() == '/')
        data_dir.pop_back();
    static const char *const exts[] = { "gdi", "cue", "chd", "cdi", "mds", "elf", nullptr };
    static const char *const skip[] = { "data", nullptr };
    static const picker_entry extras[] = { { "Dreamcast menu (no disc): memory cards, settings", "" } };
    static picker_cfg cfg;
    cfg.app_name = "nullDC";
    cfg.content_noun = "disc";
    cfg.data_dir = data_dir.c_str();
    default_folder = data_dir;
    cfg.content_default = data_dir.c_str();   // discs sit in folders of their own under the data folder
    cfg.content_extra = wiiu_usb_mount() ? NULLDC_USB_HOME : nullptr;
    cfg.exts = exts;
    cfg.scan_depth = 2;
    cfg.skip_dirs = skip;
    cfg.extras = extras;
    cfg.n_extras = 1;
    // the Dreamcast BIOS is what other emulators call the core's system files: without it nothing boots
    static std::string bios_help, warning;
    bios_help = "Dreamcast BIOS: dc_boot.bin and dc_flash.bin in " + data_dir + "/data/. Memory cards A1-D2 are "
                "vmu_save_*.bin there too; the Dreamcast menu's File screen copies and deletes saves.";
    cfg.help_extra = bios_help.c_str();
    validate_bios(data_dir);
    warning = s_bios_err;
    cfg.warning = warning.empty() ? nullptr : warning.c_str();
    // the core's mapping (plugs/drkMapleDevices): by position, the bottom button is the Dreamcast's A
    static const char *const controls[] = {
        "Controls",
        "GamePad, Pro Controller, Classic:",
        "  B A Y X = Dreamcast A B X Y",
        "  + = Start   L/ZL R/ZR = triggers",
        "  D-pad, left stick = D-pad, stick",
        "Wii Remote alone:",
        "  A B 2 1 = A B X Y   - + = triggers",
        "  HOME = Start (and nullDC's menu)",
        "In a game:",
        "  HOME = nullDC's menu, held = Wii U HOME Menu",
        "  - held = fast-forward (if switched on)",
        "  GamePad top right corner tap = nullDC's menu",
        "Quit: hold + and - for a second,",
        "  or HOME, then Quit to the Wii U Menu",
        "Player 1: GamePad or 1st controller,",
        "  players 2-4: controllers 2-4",
        nullptr,
    };
    static const char *const troubleshoot[] = {
        "Common Game Fixes & FAQ",
        "[AV Cable Error] JoJo's/KOF99: Right -> Video cable: Composite/RGB",
        "[Slow Loads] Atomiswave/Crazy Taxi: Options -> Disc speed: instant",
        "[Freezes/Blue Screen] Try Fast memory: off & Faster CPU code: off",
        "[Windows CE] Sega Rally 2 / RE2 are unsupported and freeze Wii U",
        "[2 Players] Enable '1st pad as Player 2' in Options or Quick menu",
        "[Multi-Disc] Name files '(Disc 1)/(Disc 2)' in 1 folder; swap in HOME",
        "[VMU Full / Save] Open 'Dreamcast menu (no disc)' -> File -> VMU",
        "[No BIOS/Games] BIOS in sd:/wiiu/nulldc/data/ (all lowercase)",
        "[Formats] .gdi, .cue/.bin, .chd, .cdi, .mds, .elf (extract .zip/.7z)",
        nullptr,
    };
    static const char *const optimize[] = {
        "Performance, Optimization & Tips",
        "[Heavy 3D FPS] DOA2/Soulcalibur: set 3D resolution -> 640x480",
        "[Steady Speed] Enable Frameskip -> auto on demanding arenas",
        "[Capcom 2D] MvC2/CvS2 drops: Render IRQ timing -> on (hw-like)",
        "[Audio Gaps] Sound buffer -> 100 ms; Slow sound -> keeps pitch",
        "[Per-Game Config] Press Right on any game to tune only that title",
        "[Factory Reset] Press Y inside Options to restore defaults safely",
        "[Fast-Forward] Hold '-' in-game, or latch in HOME -> Quick menu",
        "[Save States] 4 slots + Undo in HOME menu (power-cut safe)",
        "[Bug Reports] Save Slot 1 at bug + Quit cleanly for benchmarks.txt",
        nullptr,
    };
    cfg.controls = controls;
    cfg.troubleshoot = troubleshoot;
    cfg.optimize = optimize;
    cfg.options = options;
    cfg.n_options = options_count();
    picker_core_init(&cfg);
}

// the options' values from config.txt (written by the picker's options page), whether the picker runs or not
// ---- settings for the HOME menu (home_menu_wiiu.cpp) -------------------------------------------------------
// Layers, later wins: the defaults, config.txt (all games), gamecfg/<game>.txt (one game). A game's name is its disc
// file's, without the folder, the extension and a " (Disc N)" part, so a disc set shares one file. Only the options
// read after the game is chosen (the first WIIU_GAME_OPTIONS: fast memory, light gun, 3D resolution, sound when slow)
// can be set per game: the speed options are read before the picker runs.
extern char selectedFilePath[512];   // main_wiiu.cpp
std::string wiiu_game_name(const char *path)
{
    std::string n = path;
    const size_t slash = n.find_last_of("/:");
    if (slash != std::string::npos)
        n = n.substr(slash + 1);
    const size_t dot = n.find_last_of('.');
    if (dot != std::string::npos)
        n = n.substr(0, dot);
    const size_t disc = n.find(" (Disc ");
    if (disc != std::string::npos)
    {
        const size_t close = n.find(')', disc);
        n.erase(disc, close == std::string::npos ? std::string::npos : close + 1 - disc);
    }
    return n.empty() ? "no disc" : n;
}
std::string wiiu_game_settings_path(const char *game_path)
{
    return settings_home + "gamecfg/" + wiiu_game_name(game_path) + ".txt";
}
int wiiu_option_count() { return options_count(); }
const char *wiiu_option_key(int i) { return options[i].key; }
const char *wiiu_option_label(int i) { return options[i].label; }
const char *wiiu_option_help(int i) { return options[i].help; }
int wiiu_option_values(int i) { return options[i].n_values; }
const char *wiiu_option_value_name(int i, int v) { return options[i].values[v]; }
int wiiu_option_value(int i) { return picker_core_option(i); }
bool wiiu_option_transient(int i) { return options[i].transient != 0; }
bool wiiu_option_per_game(int i)
{
    return i == 0 || i == 2 || i == 3 || (i >= 11 && i <= 14) || i == 16 || i == 17;
}
// the value index of `value` for option i, -1 if it isn't one of its values
static int option_index(int i, const char *value)
{
    for (int v = 0; v < options[i].n_values; v++)
        if (!strcmp(options[i].values[v], value))
            return v;
    return -1;
}
// a key=value file's value for key, or "" (gamecfg files; config.txt goes through picker_core)
std::string wiiu_settings_get(const std::string &path, const char *key)
{
    safefile_recover(path.c_str(), ".new");
    FILE *f = fopen(path.c_str(), "r");
    if (!f)
        return "";
    char line[256];
    std::string found;
    const size_t kl = strlen(key);
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, key, kl) && line[kl] == '=')
        {
            found = line + kl + 1;
            while (!found.empty() && (found.back() == '\n' || found.back() == '\r'))
                found.pop_back();
        }
    fclose(f);
    return found;
}
// key=value set in a settings file (value "": removed), written whole to <path>.new and renamed over it, so a cut
// power leaves the old file or the new one, never half of one
bool wiiu_settings_set(const std::string &path, const char *key, const char *value)
{
    std::vector<std::string> lines;
    safefile_recover(path.c_str(), ".new");
    if (FILE *f = fopen(path.c_str(), "r"))
    {
        char line[256];
        while (fgets(line, sizeof(line), f))
            lines.push_back(line);
        fclose(f);
    }
    const size_t kl = strlen(key);
    bool done = false;
    for (auto it = lines.begin(); it != lines.end();)
        if (!strncmp(it->c_str(), key, kl) && (*it)[kl] == '=')
        {
            if (!done && *value)
            {
                *it = std::string(key) + "=" + value + "\n";
                done = true;
                ++it;
            }
            else
                it = lines.erase(it);
        }
        else
            ++it;
    if (!done && *value)
        lines.push_back(std::string(key) + "=" + value + "\n");
    const size_t slash = path.find_last_of('/');
    if (slash != std::string::npos)
        mkdir(path.substr(0, slash).c_str(), 0777);
    const std::string tmp = path + ".new";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f)
        return false;
    for (const auto &l : lines)
        fputs(l.c_str(), f);
    const bool ok = fflush(f) == 0;
    fclose(f);
    if (!ok)
        return false;
    return safefile_commit(tmp.c_str(), path.c_str()) == 0;
}
// config.txt (all games): through picker_core's own file, so the picker shows the same values
std::string wiiu_config_path() { return settings_home + "config.txt"; }

static int auto_compat_option(const char *path, int opt_id, const char **out_reason)
{
    if (!path || !*path || (opt_id != 12 && opt_id != 14))
        return -1;
    bool wince = false, vga_ok = true;
    char prod[16] = "";
    const bool has_ip = inspect_gdi_header(path, &wince, &vga_ok, nullptr, 0, prod, sizeof(prod));

    // Auto-Composite for Non-VGA games (IP.BIN bit 4 == 0, plus CDI filename fallback)
    if (opt_id == 12)
    {
        if (has_ip && !vga_ok)
        {
            if (out_reason) *out_reason = "IP.BIN Non-VGA";
            return 1;   // Composite
        }
        if (strcasestr(path, "JoJo") || strcasestr(path, "KOF 99") || strcasestr(path, "Fighters 99") ||
            strcasestr(path, "Fighters '99") || !strncmp(prod, "T1209", 5) || !strncmp(prod, "T1203", 5) ||
            !strncmp(prod, "T3101", 5) || !strncmp(prod, "T3104", 5))
        {
            if (out_reason) *out_reason = "Non-VGA title";
            return 1;   // Composite
        }
    }
    // Auto Render IRQ timing for Capcom 2D fighters
    if (opt_id == 14)
    {
        if (strcasestr(path, "Marvel vs") || strcasestr(path, "MvC2") ||
            strcasestr(path, "Capcom vs. SNK 2") || strcasestr(path, "Capcom vs SNK 2") || strcasestr(path, "CvS2") ||
            !strncmp(prod, "T1215", 5) || !strncmp(prod, "T1249", 5))
        {
            if (out_reason) *out_reason = "Capcom 2D timing";
            return 1;   // on (hw-like)
        }
    }
    return -1;
}

static void apply_game_overrides(bool log)
{
    if (!selectedFilePath[0])
        return;
    const std::string gpath = wiiu_game_settings_path(selectedFilePath);
    safefile_recover(gpath.c_str(), ".new");
    bool has_file = false;
    if (FILE *f = fopen(gpath.c_str(), "r"))
    {
        fclose(f);
        has_file = true;
    }
    for (int i = 0; i < options_count(); i++)
    {
        if (!wiiu_option_per_game(i) || options[i].transient)
            continue;
        // 1) Automatic compatibility rule (only when user hasn't set a manual override)
        const std::string v = has_file ? wiiu_settings_get(gpath, options[i].key) : "";
        if (v.empty())
        {
            const char *why = nullptr;
            const int auto_idx = auto_compat_option(selectedFilePath, i, &why);
            if (auto_idx >= 0)
            {
                picker_core_set_option(i, auto_idx);
                if (log)
                    printf("[auto-cfg] %s: %s=%s (%s)\n", wiiu_game_name(selectedFilePath).c_str(),
                           options[i].key, options[i].values[auto_idx], why ? why : "auto");
            }
            continue;
        }
        // 2) User's explicit per-game override always wins
        const int idx = option_index(i, v.c_str());
        if (idx >= 0)
        {
            picker_core_set_option(i, idx);
            if (log)
                printf("[settings] %s: %s=%s\n", wiiu_game_name(selectedFilePath).c_str(), options[i].key, v.c_str());
        }
    }
}

void wiiu_picker_options(const char *home, bool *fastmem, bool *lightgun, int *render_width, bool *keep_pitch)
{
    setup(home);
    apply_game_overrides(true);
    *fastmem = picker_core_option(0) == 0;    // on_off: index 0 is "on"
    *lightgun = picker_core_option(1) == 1;   // off_on: index 1 is "on"
    *render_width = picker_core_option(2) == 1 ? 640 : 960;
    *keep_pitch = picker_core_option(3) == 1;
    auto opt_by_key = [](const char *key, int def_val) {
        for (int i = 0; i < options_count(); i++)
            if (strcmp(options[i].key, key) == 0)
                return picker_core_option(i);
        return def_val;
    };
    wiiu_pad_shift = opt_by_key("pad1_p2", 0) == 1;       // off_on: index 1 is "on"
    wiiu_audio_fps_limit = opt_by_key("fps_limit", 0) == 0; // 0: audio sync (default), 1: off (unlocked)
}

void wiiu_picker_extra_options(const char *home, int *ratio, int *cable, int *frameskip, int *render_delay)
{
    setup(home);
    apply_game_overrides(false);
    *ratio = picker_core_option(11);          // 0: 4:3, 1: 16:9
    const int c = picker_core_option(12);     // 0: VGA(2), 1: Composite(0), 2: RGB(1)
    *cable = (c == 0) ? 2 : (c == 1) ? 0 : 1;
    *frameskip = picker_core_option(13);      // 0..4
    const int rd = picker_core_option(14);    // 0: flycast(2), 1: on(1), 2: off(0)
    *render_delay = (rd == 0) ? 2 : (rd == 1) ? 1 : 0;
}

int wiiu_picker_vmu_mode(const char *home)
{
    setup(home);
    return picker_core_option(15);   // 0: off, 1: corner (bottom-left), 2: gamepad dedicated
}

// the speed settings, read at startup (before the threads exist), from the same config.txt
void wiiu_picker_speed_options(const char *home, bool *gfx_core, bool *sound_core, bool *jit_fast, bool *smooth,
                               bool *code_check, int *sound_buffer_ms, int *disc_kbps)
{
    setup(home);
    settings_home = home;
    *gfx_core = picker_core_option(4) == 0;
    *sound_core = picker_core_option(5) == 0;
    *jit_fast = picker_core_option(6) == 0;
    *smooth = picker_core_option(7) == 0;
    *code_check = picker_core_option(8) == 0;
    *sound_buffer_ms = picker_core_option(9) == 0 ? 100 : 0;
    static const int kbps[] = { 7200, 1800, 0 };   // gdrom_delay, KB/s: 1800 is a real drive, 0 the old instant reads
    const int d = picker_core_option(10);
    *disc_kbps = kbps[d >= 0 && d < 3 ? d : 0];
}

// home: the data folder (ends in '/'), its config.txt and, by default, the content folder. path: the chosen file,
// empty for the BIOS. False when the user quit.
// Windows CE games freeze the whole console (README), past anything the crash guard can catch, so the game list
// warns before one starts. The disc's header (IP.BIN, at the start of the GDI's track at LBA 45000) says so: its
// peripherals field (7 hex digits at 0x38) has bit 0 set. Only GDIs are checked; other images start as before.
struct GdiCacheEntry
{
    std::string path;
    bool ok;
    bool wince;
    bool vga_ok;
    char region[24];
    char prod[16];
};
static std::vector<GdiCacheEntry> s_gdi_cache;

static bool inspect_gdi_header(const char *gdi_path, bool *out_wince, bool *out_vga,
                               char *out_region, size_t rsz, char *out_prod, size_t psz)
{
    const size_t len = strlen(gdi_path);
    if (len < 4 || strcasecmp(gdi_path + len - 4, ".gdi"))
        return false;

    for (const auto &c : s_gdi_cache)
    {
        if (c.path == gdi_path)
        {
            if (c.ok)
            {
                if (out_wince) *out_wince = c.wince;
                if (out_vga)   *out_vga   = c.vga_ok;
                if (out_region && rsz > 0) snprintf(out_region, rsz, "%s", c.region);
                if (out_prod && psz > 0)   snprintf(out_prod, psz, "%s", c.prod);
            }
            return c.ok;
        }
    }

    GdiCacheEntry entry = { gdi_path, false, false, true, "", "" };
    FILE *g = fopen(gdi_path, "r");
    if (!g)
    {
        s_gdi_cache.push_back(entry);
        return false;
    }
    std::string dir(gdi_path);
    dir = dir.substr(0, dir.find_last_of('/') + 1);
    char line[600], file[512] = "";
    unsigned sector_size = 2352;
    long offset = 0;
    while (fgets(line, sizeof(line), g))
    {
        unsigned track, lba, ctrl, ss;
        int used = 0;
        if (sscanf(line, "%u %u %u %u %n", &track, &lba, &ctrl, &ss, &used) != 4 || lba != 45000)
            continue;
        const char *f = line + used;
        const char *end;
        if (*f == '"')
        {
            f++;
            end = strchr(f, '"');
        }
        else
            end = f + strcspn(f, " \t\r\n");
        if (!end || end - f >= (long)sizeof(file))
            break;
        memcpy(file, f, end - f);
        file[end - f] = 0;
        offset = strtol(end + (*end == '"'), nullptr, 10);
        sector_size = ss;
        break;
    }
    fclose(g);
    if (!file[0])
    {
        s_gdi_cache.push_back(entry);
        return false;
    }
    FILE *t = fopen((dir + file).c_str(), "rb");
    if (!t)
    {
        s_gdi_cache.push_back(entry);
        return false;
    }
    char hdr[0x50];
    const bool got = !fseek(t, offset + (sector_size == 2352 ? 16 : 0), SEEK_SET) && fread(hdr, 1, sizeof(hdr), t) == sizeof(hdr);
    fclose(t);
    if (!got || memcmp(hdr, "SEGA SEGAKATANA", 15))
    {
        s_gdi_cache.push_back(entry);
        return false;
    }

    char periph[8];
    memcpy(periph, hdr + 0x38, 7);
    periph[7] = 0;
    const unsigned long pval = strtoul(periph, nullptr, 16);
    entry.ok = true;
    entry.wince = (pval & 1) != 0;
    entry.vga_ok = (pval & 0x10) != 0;

    std::string reg;
    for (int i = 0; i < 8; i++)
    {
        const char c = hdr[0x30 + i];
        if (c == 'U') reg += (reg.empty() ? "USA" : "/USA");
        else if (c == 'J') reg += (reg.empty() ? "JPN" : "/JPN");
        else if (c == 'E') reg += (reg.empty() ? "EUR" : "/EUR");
    }
    snprintf(entry.region, sizeof(entry.region), "%s", reg.empty() ? "Unknown" : reg.c_str());

    char pid[11];
    memcpy(pid, hdr + 0x40, 10);
    pid[10] = 0;
    int end = 9;
    while (end >= 0 && pid[end] == ' ')
        pid[end--] = 0;
    snprintf(entry.prod, sizeof(entry.prod), "%s", pid);

    s_gdi_cache.push_back(entry);
    if (out_wince) *out_wince = entry.wince;
    if (out_vga)   *out_vga   = entry.vga_ok;
    if (out_region && rsz > 0) snprintf(out_region, rsz, "%s", entry.region);
    if (out_prod && psz > 0)   snprintf(out_prod, psz, "%s", entry.prod);
    return true;
}

static bool disc_uses_wince(const char *gdi_path)
{
    bool wince = false;
    return inspect_gdi_header(gdi_path, &wince, nullptr, nullptr, 0) && wince;
}

// the warning: true when the player chose Start anyway (Back to the game list is selected first; B is the same)
static bool wince_warning(std::vector<u32> &px)
{
    const char *const rows[] = { "Back to the game list", "Start anyway" };
    const char *help = "nullDC can't run Windows CE games yet: this one would freeze the console until it is switched off.";
    int sel = 0, drawn = -1;
    u32 held = ~0u;   // the A that chose the game counts once released
    while (wiiu_app_running())
    {
        const u32 b = read_buttons(), pressed = b & ~held;
        held = b;
        if (pressed & (PICKER_BTN_UP | PICKER_BTN_DOWN))
            sel ^= 1;
        if (pressed & PICKER_BTN_BACK)
            return false;
        if (pressed & PICKER_BTN_ACCEPT)
            return sel == 1;
        if (sel != drawn)
        {
            wiiu_menu_draw(px.data(), "This game needs Windows CE", rows, 2, sel, help);
            for (u32 i = 0; i < W * H; i++)
                px[i] |= 0xFF;   // opaque: nothing under the game list to show through
            show_wide(px.data());
            drawn = sel;
        }
        wiiu_gx2_frame();
    }
    return false;
}

static void bios_warning(std::vector<u32> &px)
{
    const char *const rows[] = { "Back to the game list" };
    const char *help = s_bios_err.empty()
        ? "Missing or invalid Dreamcast BIOS in sd:/wiiu/nulldc/data/."
        : s_bios_err.c_str();
    int drawn = -1;
    u32 held = ~0u;
    while (wiiu_app_running())
    {
        const u32 b = read_buttons(), pressed = b & ~held;
        held = b;
        if (pressed & (PICKER_BTN_BACK | PICKER_BTN_ACCEPT))
            return;
        if (drawn < 0)
        {
            wiiu_menu_draw(px.data(), "Dreamcast BIOS Error", rows, 1, 0, help);
            for (u32 i = 0; i < W * H; i++)
                px[i] |= 0xFF;
            show_wide(px.data());
            drawn = 0;
        }
        wiiu_gx2_frame();
    }
}

static void set_global_opt(int id, int val_idx)
{
    picker_core_set_option(id, val_idx);
    wiiu_settings_set(wiiu_config_path(), options[id].key, options[id].values[val_idx]);
}

static void apply_global_preset(int preset)
{
    if (preset == 1)   // Balanced (Default)
    {
        set_global_opt(0, 0);    // fastmem: on
        set_global_opt(2, 0);    // render: 960x720
        set_global_opt(6, 0);    // jit_fast: on
        set_global_opt(10, 0);   // disc_speed: 4x drive
        set_global_opt(12, 0);   // cable: VGA
        set_global_opt(13, 0);   // frameskip: 0 (off)
        set_global_opt(14, 0);   // render_delay: flycast (auto)
    }
    else if (preset == 2)   // Max FPS (Heavy 3D)
    {
        set_global_opt(0, 0);    // fastmem: on
        set_global_opt(2, 1);    // render: 640x480
        set_global_opt(6, 0);    // jit_fast: on
        set_global_opt(10, 2);   // disc_speed: instant
        set_global_opt(13, 3);   // frameskip: auto
        set_global_opt(14, 0);   // render_delay: flycast (auto)
    }
    else if (preset == 3)   // Compatibility (Safe)
    {
        set_global_opt(0, 1);    // fastmem: off
        set_global_opt(2, 1);    // render: 640x480
        set_global_opt(6, 1);    // jit_fast: off
        set_global_opt(10, 1);   // disc_speed: real drive
        set_global_opt(13, 0);   // frameskip: 0 (off)
        set_global_opt(14, 1);   // render_delay: on (hw-like)
    }
    else if (preset == 4)
        picker_core_reset_options();
}

// returns 0 cancel, 1 Balanced, 2 Max FPS, 3 Compatibility, 4 Factory Reset
static int profiles_and_reset_modal(std::vector<u32> &px)
{
    const char *const rows[] = {
        "Preset: Balanced (Recommended)",
        "Preset: Max FPS (Heavy 3D: 640x480 + Auto FSkip)",
        "Preset: Compatibility / Safe (for crashes/homebrew)",
        "Reset all options to factory defaults",
        "Cancel"
    };
    const char *const helps[] = {
        "960x720, Fast memory on, 4x drive, Frameskip off, VGA. Best all-around balance.",
        "640x480 native resolution, Auto Frameskip, Instant disc loads. Big boost in DOA2 & Soulcalibur.",
        "Turns off Fast memory and JIT speed hacks, enables hw-like IRQ timing. Use if a game glitches.",
        "Restores every global option to factory defaults. Games, VMU saves, and Save States are untouched.",
        "Go back to Global Options without changing anything."
    };
    const int n = 5;
    int sel = 0, drawn = -1;
    u32 held = ~0u;
    s_touch_was = true;
    s_tap.tapped = false;
    while (wiiu_app_running())
    {
        const u32 b = read_buttons(), pressed = b & ~held;
        held = b;
        if (s_tap.tapped)
        {
            s_tap.tapped = false;
            const int hit = wiiu_menu_hit_row(s_tap.x, s_tap.y, n, sel);
            if (hit >= 0)
            {
                if (hit == sel) return sel == 4 ? 0 : (sel + 1);
                sel = hit;
            }
        }
        if (pressed & PICKER_BTN_UP)   sel = (sel + n - 1) % n;
        if (pressed & PICKER_BTN_DOWN) sel = (sel + 1) % n;
        if (pressed & PICKER_BTN_BACK)
            return 0;
        if (pressed & PICKER_BTN_ACCEPT)
            return sel == 4 ? 0 : (sel + 1);
        if (sel != drawn)
        {
            wiiu_menu_draw(px.data(), "Quick Profiles & Reset", rows, n, sel, helps[sel]);
            for (u32 i = 0; i < W * H; i++)
                px[i] |= 0xFF;
            show_wide(px.data());
            drawn = sel;
        }
        wiiu_gx2_frame();
    }
    return 0;
}

static void modal_present_menu(std::vector<u32> &px, const char *title,
                               const char *const *rows, int n, int sel, const char *help)
{
    wiiu_menu_draw(px.data(), title, rows, n, sel, help);
    for (u32 i = 0; i < W * H; i++)
        px[i] |= 0xFF;
    show_wide(px.data());
}

static int online_hub_choice(std::vector<u32> &px, bool prioritize_updates)
{
    const char *rows[3] = {
        prioritize_updates ? "Updates & Community News  [NEW!]" : "Updates & Community News",
        "Download Cheats for My Catalog (A-Z)",
        "Back"
    };
    const char *helps[3] = {
        "Check for new nullDC4WiiU releases, read community notices, and react.",
        "Scan your local Dreamcast games (A-Z) and download region-safe .cht cheats over Wi-Fi (all start OFF).",
        "Return to the game list."
    };
    int sel = prioritize_updates ? 0 : 1;
    int drawn = -1;
    u32 prev = ~0u;
    for (;;)
    {
        if (drawn != sel)
        {
            modal_present_menu(px, "Online: Updates & Cheats", rows, 3, sel, helps[sel]);
            drawn = sel;
        }
        wiiu_gx2_frame();
        const u32 cur = read_buttons();
        const u32 pressed = cur & ~prev;
        prev = cur;
        if (pressed & (PICKER_BTN_BACK | PICKER_BTN_QUIT_COMBO))
            return 0;
        if (pressed & PICKER_BTN_UP)
            sel = (sel + 2) % 3;
        else if (pressed & PICKER_BTN_DOWN)
            sel = (sel + 1) % 3;
        else if (pressed & PICKER_BTN_ACCEPT)
        {
            if (sel == 0) return 2;   // Updates & News
            if (sel == 1) return 1;   // Cheats Catalog
            return 0;
        }
    }
}

static void cheats_catalog_modal(std::vector<u32> &px)
{
    std::vector<std::pair<std::string, std::string>> local_games;
    const int n_entries = picker_core_view()->count;
    for (int i = 0; i < n_entries; i++)
    {
        const picker_entry *e = picker_core_entry(i);
        if (e && e->path && e->path[0])
            local_games.emplace_back(e->name ? e->name : "", e->path);
    }

    if (local_games.empty())
    {
        const char *rows[1] = { "Back" };
        modal_present_menu(px, "Cheats for My Catalog (A-Z)", rows, 1, 0,
                           "No Dreamcast games found on your SD card to match against the cheats database.");
        u32 prev = ~0u;
        for (;;)
        {
            wiiu_gx2_frame();
            const u32 cur = read_buttons();
            const u32 pressed = cur & ~prev;
            prev = cur;
            if (pressed & (PICKER_BTN_ACCEPT | PICKER_BTN_BACK | PICKER_BTN_QUIT_COMBO))
                return;
        }
    }

    std::vector<std::string> remote_index;
    char err[160] = "";
    for (;;)
    {
        const char *busy[1] = { "Fetching online cheats catalog..." };
        modal_present_menu(px, "Cheats for My Catalog (A-Z)", busy, 1, 0,
                           "Connecting to nullDC4WiiU cheats server over Wi-Fi (max 10 seconds)...");
        wiiu_gx2_frame();

        if (wiiu_cheats_fetch_index(remote_index, err, sizeof(err)))
            break;

        const char *err_rows[2] = { "Retry connection", "Back" };
        int esel = 0, edrawn = -1;
        u32 prev = ~0u;
        std::string ehelp = std::string("Could not load online cheats index: ") + (err[0] ? err : "Offline");
        bool retry = false;
        for (;;)
        {
            if (edrawn != esel)
            {
                modal_present_menu(px, "Cheats for My Catalog (A-Z)", err_rows, 2, esel, ehelp.c_str());
                edrawn = esel;
            }
            wiiu_gx2_frame();
            const u32 cur = read_buttons();
            const u32 pressed = cur & ~prev;
            prev = cur;
            if (pressed & (PICKER_BTN_BACK | PICKER_BTN_QUIT_COMBO))
                return;
            if (pressed & (PICKER_BTN_UP | PICKER_BTN_DOWN))
                esel ^= 1;
            else if (pressed & PICKER_BTN_ACCEPT)
            {
                if (esel == 0) { retry = true; break; }
                return;
            }
        }
        if (!retry)
            return;
    }

    std::vector<CheatCatalogMatch> matches = wiiu_cheats_match_catalog(local_games, remote_index);
    constexpr int PER_PAGE = 7;
    int page = 0, sel = 0;
    bool dirty = true;
    std::string status_banner;
    u32 prev = ~0u;

    for (;;)
    {
        int matched_total = 0, missing_total = 0;
        for (const auto &m : matches)
        {
            if (!m.remote_file.empty())
            {
                matched_total++;
                if (!m.has_local) missing_total++;
            }
        }

        const int total = (int)matches.size();
        const int pages = (total + PER_PAGE - 1) / PER_PAGE;
        if (page >= pages) page = 0;
        const int start = page * PER_PAGE;
        const int shown = (total - start > PER_PAGE) ? PER_PAGE : (total - start);

        std::vector<std::string> str_rows;
        std::vector<std::string> helps;
        int dl_all_row = -1;
        if (missing_total > 0)
        {
            dl_all_row = (int)str_rows.size();
            str_rows.push_back("Download ALL missing cheats (" + std::to_string(missing_total) + " games)");
            helps.push_back(status_banner.empty()
                ? ("Matched " + std::to_string(matched_total) + "/" + std::to_string(total) +
                   " local games against " + std::to_string(remote_index.size()) + " DB titles. All cheats start OFF.")
                : status_banner);
        }

        const int first_game_row = (int)str_rows.size();
        for (int i = 0; i < shown; i++)
        {
            const CheatCatalogMatch &m = matches[start + i];
            std::string tag = "[--]  ";
            std::string rev_badge;
            std::string rev_hint;
            if (m.remote_files.size() > 1)
            {
                rev_badge = "  [Rev " + std::to_string(m.selected_idx + 1) + "/" +
                            std::to_string(m.remote_files.size()) + "]";
                rev_hint = " | Left/Right: switch rev";
            }
            std::string help;
            if (!m.remote_file.empty() && !m.has_local)
            {
                tag = "[NEW] ";
                help = "File: " + m.remote_file + rev_hint + " | A: download (all OFF).";
            }
            else if (!m.remote_file.empty() && m.has_local)
            {
                tag = "[OK]  ";
                help = "On SD. File: " + m.remote_file + rev_hint + " | A: overwrite with selected rev (all OFF).";
            }
            else if (m.has_local)
            {
                tag = "[SD]  ";
                help = "Custom .cht already on SD. No online match for this title/region.";
            }
            else
            {
                help = "No region-safe cheat match in DB (" + std::to_string(remote_index.size()) + " titles checked).";
            }
            if (!status_banner.empty())
                help = status_banner + "  |  " + help;
            str_rows.push_back(tag + m.local_name + rev_badge);
            helps.push_back(help);
        }

        int page_row = -1;
        if (pages > 1)
        {
            page_row = (int)str_rows.size();
            str_rows.push_back("Next page (" + std::to_string(page + 1) + "/" + std::to_string(pages) + ")  [L/R]");
            helps.push_back("Browse your catalog alphabetically (A-Z). You can also use L / R.");
        }

        const int back_row = (int)str_rows.size();
        str_rows.push_back("Back");
        helps.push_back("Return to the game list. Toggle downloaded cheats in-game via HOME (or A + + + -) -> Cheats.");

        const int n_rows = (int)str_rows.size();
        if (sel >= n_rows) sel = n_rows - 1;
        if (sel < 0) sel = 0;

        if (dirty)
        {
            std::vector<const char *> ptrs;
            ptrs.reserve(n_rows);
            for (const auto &s : str_rows) ptrs.push_back(s.c_str());
            const std::string title = "Cheats Catalog A-Z (" + std::to_string(matched_total) + "/" +
                                      std::to_string(total) + " matched)";
            modal_present_menu(px, title.c_str(), ptrs.data(), n_rows, sel, helps[sel].c_str());
            dirty = false;
        }

        wiiu_gx2_frame();
        const u32 cur = read_buttons();
        const u32 pressed = cur & ~prev;
        prev = cur;

        if (pressed & (PICKER_BTN_BACK | PICKER_BTN_QUIT_COMBO))
            return;
        if (pressed & PICKER_BTN_UP)
        {
            sel = (sel + n_rows - 1) % n_rows;
            dirty = true;
        }
        else if (pressed & PICKER_BTN_DOWN)
        {
            sel = (sel + 1) % n_rows;
            dirty = true;
        }
        else if (pages > 1 && (pressed & PICKER_BTN_PAGE_DOWN))
        {
            page = (page + 1) % pages;
            sel = 0;
            dirty = true;
        }
        else if (pages > 1 && (pressed & PICKER_BTN_PAGE_UP))
        {
            page = (page + pages - 1) % pages;
            sel = 0;
            dirty = true;
        }
        else if ((pressed & (PICKER_BTN_GAME_CFG | PICKER_BTN_PREV)) &&
                 sel >= first_game_row && sel < first_game_row + shown)
        {
            CheatCatalogMatch &m = matches[start + (sel - first_game_row)];
            if (m.remote_files.size() > 1)
            {
                const int nrev = (int)m.remote_files.size();
                if (pressed & PICKER_BTN_GAME_CFG)
                    m.selected_idx = (m.selected_idx + 1) % nrev;
                else
                    m.selected_idx = (m.selected_idx + nrev - 1) % nrev;
                m.remote_file = m.remote_files[m.selected_idx];
                status_banner.clear();
                dirty = true;
            }
        }
        else if (pressed & PICKER_BTN_ACCEPT)
        {
            if (sel == back_row)
                return;
            if (sel == page_row)
            {
                page = (page + 1) % pages;
                sel = 0;
                dirty = true;
                continue;
            }
            if (sel == dl_all_row)
            {
                int ok = 0, fail = 0, step = 0;
                for (auto &m : matches)
                {
                    if (m.remote_file.empty() || m.has_local)
                        continue;
                    step++;
                    const std::string line = "Downloading " + std::to_string(step) + "/" +
                                             std::to_string(missing_total) + ": " + m.local_name;
                    const char *busy[1] = { line.c_str() };
                    modal_present_menu(px, "Downloading Cheats...", busy, 1, 0,
                                       ("File: " + m.remote_file + " (saving with all cheats OFF)").c_str());
                    wiiu_gx2_frame();

                    int cnt = 0;
                    char msg[160] = "";
                    if (wiiu_cheats_download_file(m.remote_file, m.local_name, &cnt, msg, sizeof(msg)))
                    {
                        m.has_local = true;
                        ok++;
                    }
                    else
                    {
                        fail++;
                    }
                }
                status_banner = "Downloaded " + std::to_string(ok) + " cheat file(s)" +
                                (fail > 0 ? (", " + std::to_string(fail) + " failed") : " (all cheats OFF)");
                sel = 0;
                prev = ~0u;
                dirty = true;
                continue;
            }
            if (sel >= first_game_row && sel < first_game_row + shown)
            {
                CheatCatalogMatch &m = matches[start + (sel - first_game_row)];
                if (m.remote_file.empty())
                {
                    status_banner = "No compatible online cheats for " + m.local_name;
                    dirty = true;
                    continue;
                }
                const std::string line = "Downloading: " + m.local_name;
                const char *busy[1] = { line.c_str() };
                modal_present_menu(px, "Downloading Cheats...", busy, 1, 0,
                                   ("Source: " + m.remote_file).c_str());
                wiiu_gx2_frame();

                int cnt = 0;
                char msg[160] = "";
                if (wiiu_cheats_download_file(m.remote_file, m.local_name, &cnt, msg, sizeof(msg)))
                {
                    m.has_local = true;
                    status_banner = m.local_name + ": " + msg;
                }
                else
                {
                    status_banner = m.local_name + ": " + (msg[0] ? msg : "Download failed");
                }
                prev = ~0u;
                dirty = true;
            }
        }
    }
}

static void game_settings_modal(std::vector<u32> &px, const picker_entry *e)
{
    if (!e || !e->path || !e->path[0])
        return;
    const std::string gpath = wiiu_game_settings_path(e->path);
    const std::string title = "Per-Game: " + wiiu_game_name(e->path);
    std::vector<int> ids;
    for (int i = 0; i < options_count(); i++)
        if (wiiu_option_per_game(i) && !options[i].transient)
            ids.push_back(i);
    const int n_opts = (int)ids.size();
    const int total_rows = n_opts + 1;   // last row: reset this game's overrides
    int sel = 0, drawn = -1;
    u32 held = ~0u;
    s_touch_was = true;
    s_tap.tapped = false;
    bool dirty = true;

    while (wiiu_app_running())
    {
        const u32 b = read_buttons(), pressed = b & ~held;
        held = b;
        int step = 0;
        if (s_tap.tapped)
        {
            s_tap.tapped = false;
            const int hit = wiiu_menu_hit_row(s_tap.x, s_tap.y, total_rows, sel);
            if (hit >= 0)
            {
                if (hit == sel) step = 1;
                else { sel = hit; dirty = true; }
            }
        }
        if (pressed & PICKER_BTN_UP)   { sel = (sel + total_rows - 1) % total_rows; dirty = true; }
        if (pressed & PICKER_BTN_DOWN) { sel = (sel + 1) % total_rows; dirty = true; }
        if (pressed & PICKER_BTN_BACK)
            return;
        if (pressed & (PICKER_BTN_ACCEPT | PICKER_BTN_GAME_CFG))
            step = 1;
        else if (pressed & PICKER_BTN_PREV)
            step = -1;

        if (step != 0)
        {
            if (sel == n_opts)
            {
                remove(gpath.c_str());
                dirty = true;
            }
            else
            {
                const int id = ids[sel];
                const std::string cur = wiiu_settings_get(gpath, options[id].key);
                const int nv = options[id].n_values;
                int idx = -1;
                for (int v = 0; v < nv; v++)
                    if (cur == options[id].values[v])
                        idx = v;
                // Cycle: -1 ("as all games") <-> 0 .. nv-1
                const int total_states = nv + 1;
                const int pos = (idx + 1 + step + total_states) % total_states;
                const char *next = (pos == 0) ? "" : options[id].values[pos - 1];
                wiiu_settings_set(gpath, options[id].key, next);
                dirty = true;
            }
        }

        if (dirty || sel != drawn)
        {
            std::vector<std::string> lines(total_rows);
            std::vector<const char *> rows(total_rows);
            for (int k = 0; k < n_opts; k++)
            {
                const int id = ids[k];
                const std::string v = wiiu_settings_get(gpath, options[id].key);
                lines[k] = std::string(options[id].label) + ":  " +
                           (v.empty() ? (std::string("global (") + picker_core_option_value(id) + ")") : v);
                rows[k] = lines[k].c_str();
            }
            lines[n_opts] = "Clear per-game overrides (use global settings)";
            rows[n_opts] = lines[n_opts].c_str();

            const char *help = (sel < n_opts)
                ? options[ids[sel]].help
                : "Deletes this game's custom file so it uses your Global Options again.";
            wiiu_menu_draw(px.data(), title.c_str(), rows.data(), total_rows, sel, help);
            for (u32 i = 0; i < W * H; i++)
                px[i] |= 0xFF;
            show_wide(px.data());
            drawn = sel;
            dirty = false;
        }
        wiiu_gx2_frame();
    }
}

// Options -> Games folder: walks the SD card and the USB drive; the choice is saved as content= and rescanned
static void folder_browser_modal(std::vector<u32> &px)
{
    std::string cur;   // "" is the list of drives
    int sel = 0;
    u32 held = ~0u;
    bool reload = true;
    std::vector<std::string> names, paths;
    std::vector<const char *> rows;
    s_touch_was = true;
    s_tap.tapped = false;
    while (wiiu_app_running())
    {
        if (reload)
        {
            names.clear();
            paths.clear();
            if (cur.empty())
            {
                names = { "SD card" };
                paths = { "fs:/vol/external01/" };
                if (wiiu_usb_mount())
                {
                    names.push_back("USB drive");
                    paths.push_back("usb:/");
                }
                names.push_back("Default (wiiu/nulldc on SD and USB)");   // last: not what a quick A picks
                paths.push_back(default_folder);
            }
            else
            {
                std::vector<std::string> dirs;
                if (DIR *d = opendir(cur.c_str()))
                {
                    while (struct dirent *e = readdir(d))
                        if (e->d_type == DT_DIR && e->d_name[0] != '.')
                            dirs.push_back(e->d_name);
                    closedir(d);
                }
                std::sort(dirs.begin(), dirs.end(),
                          [](const std::string &a, const std::string &b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
                names = { "[ Use this folder ]", ".. (back)" };
                paths = { cur, "" };
                for (const std::string &n : dirs)
                {
                    names.push_back(n + "/");
                    paths.push_back(cur + (cur.back() == '/' ? "" : "/") + n);
                }
            }
            rows.clear();
            for (const std::string &n : names)
                rows.push_back(n.c_str());
            // start on the first folder, so that A again goes deeper rather than saving
            sel = (!cur.empty() && rows.size() > 2) ? 2 : 0;
            reload = false;
        }

        const int n = (int)rows.size();
        const u32 b = read_buttons(), pressed = b & ~held;
        held = b;
        bool accept = pressed & PICKER_BTN_ACCEPT;
        if (s_tap.tapped)
        {
            s_tap.tapped = false;
            const int hit = wiiu_menu_hit_row(s_tap.x, s_tap.y, n, sel);
            if (hit == sel)
                accept = true;
            else if (hit >= 0)
                sel = hit;
        }
        if (pressed & PICKER_BTN_UP)        sel = (sel + n - 1) % n;
        if (pressed & PICKER_BTN_DOWN)      sel = (sel + 1) % n;
        if (pressed & PICKER_BTN_PAGE_UP)   sel = std::max(sel - 8, 0);
        if (pressed & PICKER_BTN_PAGE_DOWN) sel = std::min(sel + 8, n - 1);
        const bool back = (pressed & PICKER_BTN_BACK) || (accept && !cur.empty() && sel == 1);
        if (back)
        {
            if (cur.empty())
                return;
            // a drive's root ("usb:/") goes back to the drives; else up one folder, keeping the root's slash
            const size_t slash = cur.find_last_of('/');
            if (cur == "usb:/" || cur == "fs:/vol/external01/")
                cur.clear();
            else
            {
                cur.erase(slash);
                if (cur == "usb:" || cur == "fs:/vol/external01")
                    cur += '/';
            }
            reload = true;
            continue;
        }
        if (accept)
        {
            if (cur.empty() ? sel == n - 1 : sel == 0)   // Default, or Use this folder
            {
                draw_loading_popup(px.data());
                wiiu_gx2_frame();
                picker_core_set_content_dir(paths[sel].c_str());
                picker_core_scan();
                picker_core_set_help(0);
                s_meta_cache.clear();
                s_meta.sel = -1;
                return;
            }
            cur = paths[sel];
            reload = true;
            continue;
        }

        wiiu_menu_draw(px.data(), cur.empty() ? "Games folder" : cur.c_str(), rows.data(), n, sel,
                       "Games can sit in this folder or up to two folders below it.");
        for (u32 i = 0; i < W * H; i++)
            px[i] |= 0xFF;
        show_wide(px.data());
        wiiu_gx2_frame();
    }
}

// the Updates screen (updates_ui_wiiu.cpp): its 960x720 picture beside the cover card
void wiiu_show_wide(const void *px)
{
    show_wide((const u32 *)px);
}

static int opt_id_by_key(const char *key)
{
    for (int i = 0; i < options_count(); i++)
        if (!strcmp(options[i].key, key))
            return i;
    return -1;
}

static int opt_val_by_key(const char *key, int def_val)
{
    const int id = opt_id_by_key(key);
    return id >= 0 ? picker_core_option(id) : def_val;
}

static const char *carousel_ext_tag(const char *p)
{
    if (!p || !*p) return "BIOS";
    const char *dot = strrchr(p, '.');
    if (!dot) return "DISC";
    if (!strcasecmp(dot, ".gdi")) return "GDI";
    if (!strcasecmp(dot, ".chd")) return "CHD";
    if (!strcasecmp(dot, ".cdi")) return "CDI";
    if (!strcasecmp(dot, ".cue")) return "CUE";
    return "DISC";
}

static void build_carousel_state(CarouselState &st, std::vector<CarouselGame> &list,
                                 char *clk_buf, size_t clk_sz, const picker_view &v)
{
    list.clear();
    list.reserve((size_t)v.count);
    for (int i = 0; i < v.count; i++)
    {
        const picker_entry *e = picker_core_entry(i);
        list.push_back(CarouselGame{
            e && e->name ? e->name : "",
            e && e->path ? e->path : "",
            carousel_ext_tag(e ? e->path : "")
        });
    }
    const picker_entry *sel_e = picker_core_selected();
    if (sel_e)
        refresh_meta(v.sel, sel_e);

    UpdaterInfo ui;
    wiiu_updater_get(&ui);
    OSCalendarTime ct;
    OSTicksToCalendarTime(OSGetTime(), &ct);
    snprintf(clk_buf, clk_sz, "%02d:%02d", ct.tm_hour, ct.tm_min);

    st.games = list.data();
    st.count = (int)list.size();
    st.sel = v.sel;
    st.case_frame = opt_val_by_key("case_frame", 0) == 0;
    st.bios_ok = s_bios_ok;
    st.has_update_badge = ui.update_available || (ui.has_notice && s_last_notice_seen != ui.notice_id);
    st.version_str = NULLDC_WIIU_VERSION;
    st.region_str = s_meta.region[0] ? s_meta.region : nullptr;
    st.vga_str = s_meta.detailed_loaded ? (s_meta.vga_ok ? "VGA Supported" : "Non-VGA (Composite)") : nullptr;
    st.clock_str = clk_buf;
    st.battery = s_battery;
}

static u32 s_anim_skip_prev = ~0u;
static bool carousel_anim_skip_check()
{
    const u32 cur = read_buttons();
    const u32 pressed = cur & ~s_anim_skip_prev;
    s_anim_skip_prev = cur;
    return (pressed & (PICKER_BTN_ACCEPT | PICKER_BTN_BACK)) != 0;
}

bool wiiu_pick_game(const char *home, char *path, size_t size)
{
    s_in_picker = true;
    struct CoverGuard { ~CoverGuard() { cover_stop(); s_in_picker = false; } } covers;   // joined before a game starts
    setup(home);

    // config.txt autoload=: straight into that file (relative to the content folder unless it's a full path)
    if (*picker_core_autoload())
    {
        const char *a = picker_core_autoload();
        if (strchr(a, ':'))
            snprintf(path, size, "%s", a);
        else
            snprintf(path, size, "%s/%s", picker_core_content_dir(), a);
        printf("[picker] autoload '%s'\n", path);
        return true;
    }

    picker_core_scan();
    picker_core_set_visible(picker_list_rows());
    s_meta.sel = -1;
    if (const char *last = picker_core_config("last_game"))
        picker_core_select_name(last);
    printf("[picker] %d choices under %s\n", picker_core_view()->count, picker_core_content_dir());

    wiiu_updater_init();
    s_last_notice_seen = wiiu_settings_get(wiiu_config_path(), "last_notice_id");
    if (wiiu_settings_get(wiiu_config_path(), "auto_update") != "off")
        wiiu_updater_check_async();
    UpdaterState last_upd_state = UPD_IDLE;
    s_plus_alone = s_plus_dirty = s_plus_tapped = false;
    s_minus_alone = s_minus_dirty = s_minus_tapped = false;
    carousel_reset_anim(picker_core_view()->sel);

    std::vector<u32> px(W * H);
    bool chosen = false;
    picker_view shown = {};
    u32 prev_btns = ~0u;
    int last_min = -1;
    bool first = true;
    s_touch_was = true;
    s_tap.tapped = false;
    while (wiiu_app_running())
    {
        s_carousel_nav = !picker_core_view()->options && !picker_core_view()->help && (opt_val_by_key("menu_view", 0) == 0);
        u32 btns = read_buttons(true);
        u32 pressed = btns & ~prev_btns;
        prev_btns = btns;

        // GamePad touch interaction
        if (s_tap.tapped)
        {
            const TouchTap tap = s_tap;
            s_tap.tapped = false;
            const picker_view &cur = *picker_core_view();
            if (cur.help)
            {
                const int pages = picker_core_help_pages();
                const int card_x = (int)MARGIN, card_w = (int)(W - MARGIN * 2);
                if (tap.y >= 68 && tap.y < 112 && tap.x >= card_x && tap.x < card_x + card_w && pages > 0)
                {
                    const int tab_w = card_w / pages;
                    const int p = (tap.x - card_x) / (tab_w > 0 ? tab_w : 1) + 1;
                    picker_core_set_help(p <= pages ? p : pages);
                }
                else if (tap.y >= (int)(H - 48))
                {
                    btns |= PICKER_BTN_BACK;
                    pressed |= PICKER_BTN_BACK;
                }
                else
                {
                    btns |= PICKER_BTN_HELP;
                    pressed |= PICKER_BTN_HELP;
                }
            }
            else if (cur.options)
            {
                const int list_y = 68 + 44, list_h = 468 - 52, row_h = (int)FONT_LINE + 8;
                const int n = options_count();
                const int max_vis = list_h / row_h;
                int top = cur.opt_sel - max_vis / 2;
                if (top > n - max_vis) top = n - max_vis;
                if (top < 0) top = 0;
                const int vis = (n < max_vis) ? n : max_vis;
                if (tap.x >= (int)MARGIN && tap.x < (int)(W - MARGIN) && tap.y >= list_y && tap.y < list_y + vis * row_h)
                {
                    const int idx = top + (tap.y - list_y) / row_h;
                    if (idx == cur.opt_sel) { btns |= PICKER_BTN_ACCEPT; pressed |= PICKER_BTN_ACCEPT; }
                    else picker_core_set_opt_sel(idx);
                }
                else if (tap.y >= (int)(H - 48))
                {
                    if (tap.x >= 260 && tap.x < 520) { btns |= PICKER_BTN_HELP; pressed |= PICKER_BTN_HELP; }
                    else if (tap.x >= 520) { btns |= PICKER_BTN_BACK; pressed |= PICKER_BTN_BACK; }
                }
            }
            else if (s_carousel_nav)
            {
                if (tap.y >= 4 && tap.y < 52 && tap.x >= 280 && tap.x < 480)
                    s_plus_tapped = true;
                else if (tap.y >= (int)(H - 48))
                {
                    if (tap.x < 280) s_minus_tapped = true;
                    else if (tap.x < 480) { btns |= PICKER_BTN_GAME_CFG; pressed |= PICKER_BTN_GAME_CFG; }
                    else if (tap.x < 640) { btns |= PICKER_BTN_OPTIONS; pressed |= PICKER_BTN_OPTIONS; }
                    else if (tap.x < 780) { btns |= PICKER_BTN_HELP; pressed |= PICKER_BTN_HELP; }
                    else s_plus_tapped = true;
                }
                else if (tap.y >= 90 && tap.y < 630)
                {
                    if (tap.x < 300) { btns |= PICKER_BTN_UP; pressed |= PICKER_BTN_UP; }
                    else if (tap.x >= 660) { btns |= PICKER_BTN_DOWN; pressed |= PICKER_BTN_DOWN; }
                    else { btns |= PICKER_BTN_ACCEPT; pressed |= PICKER_BTN_ACCEPT; }
                }
            }
            else
            {
                const int lx = (int)MARGIN, ly = 68, lw = 556, rx = lx + lw + 16, rw = (int)W - (int)MARGIN - rx;
                const int row_h = (int)FONT_LINE + 10;
                if (tap.y >= 4 && tap.y < 52 && s_upd_badge_w > 0 && tap.x >= (int)s_upd_badge_x && tap.x < (int)(s_upd_badge_x + s_upd_badge_w))
                {
                    s_plus_tapped = true;
                }
                else if (tap.x >= lx && tap.x < lx + lw && tap.y >= ly + 8 && tap.y < ly + 8 + cur.visible * row_h)
                {
                    const int idx = cur.top + (tap.y - (ly + 8)) / row_h;
                    if (idx >= 0 && idx < cur.count)
                    {
                        if (idx == cur.sel) { btns |= PICKER_BTN_ACCEPT; pressed |= PICKER_BTN_ACCEPT; }
                        else picker_core_set_sel(idx);
                    }
                }
                else if (tap.x >= rx + 14 && tap.x < rx + rw - 14 && tap.y >= ly + 584 - 52 && tap.y < ly + 584 - 14)
                {
                    const picker_entry *se = picker_core_selected();
                    if (!se || !se->path[0] || tap.x < rx + 152)
                    {
                        btns |= PICKER_BTN_ACCEPT;
                        pressed |= PICKER_BTN_ACCEPT;
                    }
                    else
                    {
                        btns |= PICKER_BTN_GAME_CFG;
                        pressed |= PICKER_BTN_GAME_CFG;
                    }
                }
                else if (tap.y >= (int)(H - 48))
                {
                    if (tap.x >= 320 && tap.x < 500) { btns |= PICKER_BTN_OPTIONS; pressed |= PICKER_BTN_OPTIONS; }
                    else if (tap.x >= 500 && tap.x < 640) { btns |= PICKER_BTN_HELP; pressed |= PICKER_BTN_HELP; }
                    else if (tap.x >= 640 && tap.x < 820) { s_plus_tapped = true; }
                }
            }
        }

        if (!picker_core_view()->options && !picker_core_view()->help && s_plus_tapped)
        {
            s_plus_tapped = false;
            bool quit_after_update = false;
            UpdaterInfo uinfo_now;
            wiiu_updater_get(&uinfo_now);
            const bool prio_upd = uinfo_now.update_available ||
                                  (uinfo_now.has_notice && s_last_notice_seen != uinfo_now.notice_id);
            const int hub_act = online_hub_choice(px, prio_upd);
            if (hub_act == 1)
                cheats_catalog_modal(px);
            else if (hub_act == 2)
            {
                wiiu_updates_modal(px.data(), &quit_after_update);
                s_last_notice_seen = wiiu_settings_get(wiiu_config_path(), "last_notice_id");
            }
            if (quit_after_update)
            {
                chosen = false;
                break;
            }
            prev_btns = ~0u;
            s_touch_was = true;
            s_tap.tapped = false;
            s_plus_alone = s_plus_dirty = false;
            first = true;
            continue;
        }
        s_plus_tapped = false;

        if (!picker_core_view()->options && !picker_core_view()->help && s_minus_tapped)
        {
            s_minus_tapped = false;
            const int mid = opt_id_by_key("menu_view");
            if (mid >= 0)
            {
                const int next_v = (picker_core_option(mid) == 0) ? 1 : 0;
                set_global_opt(mid, next_v);
                if (next_v == 0)
                    carousel_reset_anim(picker_core_view()->sel);
                first = true;
            }
        }
        s_minus_tapped = false;

        // Y inside Options -> Quick Profiles & Factory Reset
        if (picker_core_view()->options && (pressed & PICKER_BTN_HELP))
        {
            if (const int choice = profiles_and_reset_modal(px))
            {
                draw_loading_popup(px.data());
                wiiu_gx2_frame();
                apply_global_preset(choice);
            }
            prev_btns = ~0u;
            s_touch_was = true;
            s_tap.tapped = false;
            first = true;
            continue;
        }

        // Right (or Per-Game button) in Game List -> Per-Game Settings modal
        if (!picker_core_view()->options && !picker_core_view()->help && (pressed & PICKER_BTN_GAME_CFG))
        {
            const picker_entry *e = picker_core_selected();
            if (e && e->path && e->path[0])
            {
                game_settings_modal(px, e);
                s_meta_cache.clear();
                s_meta.sel = -1;   // refresh CUSTOM badge
                prev_btns = ~0u;
                s_touch_was = true;
                s_tap.tapped = false;
                first = true;
                continue;
            }
        }

        // A on the Games folder row opens the browser instead of stepping a value
        if (picker_core_view()->options && (pressed & PICKER_BTN_ACCEPT) &&
            !strcmp(options[picker_core_view()->opt_sel].key, "games_folder"))
        {
            folder_browser_modal(px);
            prev_btns = ~0u;
            s_touch_was = true;
            s_tap.tapped = false;
            first = true;
            continue;
        }

        if (picker_core_view()->options && (pressed & (PICKER_BTN_ACCEPT | PICKER_BTN_PREV)))
        {
            draw_loading_popup(px.data());
            wiiu_gx2_frame();   // presenta "Saving settings..." antes de escribir config.txt en la SD
            first = true;       // redibuja el menú actualizado apenas termina de guardar
        }
        const int ev = picker_core_input(btns, (unsigned)OSTicksToMilliseconds(OSGetSystemTime()));
        if (ev == PICKER_QUIT)
            break;
        if (ev == PICKER_CHOSE)
        {
            if (!s_bios_ok)
            {
                bios_warning(px);
                prev_btns = ~0u;
                s_touch_was = true;
                s_tap.tapped = false;
                first = true;
                continue;
            }
            const picker_entry *e = picker_core_selected();
            if (disc_uses_wince(e->path))
            {
                const bool start = wince_warning(px);
                printf("[picker] '%s' uses Windows CE: warned, %s\n", e->name, start ? "started anyway" : "back to the list");
                if (!start)
                {
                    prev_btns = ~0u;   // the A or B that left the warning counts once released
                    s_touch_was = true;
                    s_tap.tapped = false;
                    first = true;      // the list again
                    continue;
                }
            }
            chosen = true;
            break;
        }
        const unsigned now_ms = (unsigned)OSTicksToMilliseconds(OSGetSystemTime());
        if (!picker_core_view()->options && !picker_core_view()->help &&
            s_meta.sel >= 0 && !s_meta.detailed_loaded && (int)(now_ms - s_meta_due_ms) >= 0)
        {
            load_meta_details();
            first = true;
        }
        UpdaterInfo ucheck;
        wiiu_updater_get(&ucheck);
        if (ucheck.state != last_upd_state)
        {
            last_upd_state = ucheck.state;
            first = true;
        }
        OSCalendarTime ct;
        OSTicksToCalendarTime(OSGetTime(), &ct);
        const picker_view &v = *picker_core_view();
        const bool in_carousel = !v.options && !v.help && (opt_val_by_key("menu_view", 0) == 0);
        if (in_carousel)
        {
            if (first || v.sel != shown.sel)
            {
                const std::string cdir = default_folder + "/covers";
                const picker_entry *se = picker_core_selected();
                cover_request(cdir.c_str(), (se && se->path) ? se->path : "", false);
                const char *pf[12];
                int n_pf = 0;
                const int offs[12] = { 1, -1, 2, -2, 3, -3, 4, -4, 5, -5, 6, -6 };
                for (int k = 0; k < 12; k++)
                {
                    const int ni = v.sel + offs[k];
                    if (ni >= 0 && ni < v.count)
                    {
                        const picker_entry *ne = picker_core_entry(ni);
                        if (ne && ne->path && ne->path[0])
                            pf[n_pf++] = ne->path;
                    }
                }
                cover_prefetch(cdir.c_str(), pf, n_pf);
            }
            if (cover_changed() || carousel_animating() || first || ct.tm_min != last_min || memcmp(&v, &shown, sizeof(v)))
            {
                std::vector<CarouselGame> clist;
                CarouselState cst = {};
                char clk[16];
                build_carousel_state(cst, clist, clk, sizeof(clk), v);
                carousel_draw(&cst);
                shown = v;
                last_min = ct.tm_min;
                first = false;
            }
        }
        else if (scroll_synopsis() | cover_changed() || first || ct.tm_min != last_min || memcmp(&v, &shown, sizeof(v)))
        {
            draw(px.data());
            shown = v;
            last_min = ct.tm_min;
            first = false;
        }
        wiiu_gx2_frame();   // shows the image and waits for VSync
    }
    if (chosen)
    {
        const picker_entry *e = picker_core_selected();
        snprintf(path, size, "%s", e->path);
        if (e->path[0] != 0 && opt_val_by_key("launch_anim", 0) == 0)
        {
            std::vector<CarouselGame> clist;
            CarouselState cst = {};
            char clk[16];
            build_carousel_state(cst, clist, clk, sizeof(clk), *picker_core_view());
            s_anim_skip_prev = ~0u;
            carousel_play_launch_anim(&cst, carousel_anim_skip_check);
        }
        draw_launching_screen(px.data(), e->name, e->path[0] == 0);
        wiiu_gx2_frame();
        wiiu_settings_set(wiiu_config_path(), "last_game", e->name);
        printf("[picker] chose '%s'\n", e->name);
        return true;
    }
    wiiu_gx2_hide_ui();
    return false;
}
