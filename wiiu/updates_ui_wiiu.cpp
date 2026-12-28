#include "updates_ui_wiiu.h"
#include "updater_wiiu.h"
#include "version_wiiu.h"
#include "kpad_wiiu.h"

#include <coreinit/time.h>
#include <vpad/input.h>
#include <stdio.h>
#include <string.h>
#include <string>

void wiiu_show_wide(const void *px);   // picker_wiiu.cpp
void wiiu_gx2_frame();
bool wiiu_app_running();
std::string wiiu_config_path();
std::string wiiu_settings_get(const std::string &path, const char *key);
bool wiiu_settings_set(const std::string &path, const char *key, const char *value);

uint32_t wiiu_ui_font_line();
uint32_t wiiu_ui_text_width(const char *s);
void wiiu_ui_text_px(uint32_t *px, uint32_t x, uint32_t y, uint32_t max_x, const char *s, uint32_t col);
uint32_t wiiu_ui_text_wrapped(uint32_t *px, uint32_t x, uint32_t y, uint32_t max_w, uint32_t max_lines,
                              const char *s, uint32_t col);
uint32_t wiiu_ui_draw_badge(uint32_t *px, uint32_t x, uint32_t y, const char *label, uint32_t bg, uint32_t fg);

namespace
{
const uint32_t W = 960, H = 720, MARGIN = 24;
const uint32_t BG            = 0x0B1324FF;
const uint32_t BG_BAR        = 0x070D19FF;
const uint32_t CARD_BG       = 0x13203BFF;
const uint32_t CARD_ALT      = 0x182849FF;
const uint32_t CARD_BORDER   = 0x243A66FF;
const uint32_t ROW_SEL       = 0x1E3768FF;
const uint32_t ACCENT_BLUE   = 0x2B7DE9FF;
const uint32_t ACCENT_ORANGE = 0xF26522FF;
const uint32_t FG            = 0xE6EEF8FF;
const uint32_t HILITE        = 0xFFFFFFFF;
const uint32_t DIM           = 0x8EA2C2FF;
const uint32_t WARN_COL      = 0xFF7043FF;
const uint32_t WARN_BG       = 0x3A1A1AFF;
const uint32_t OK_COL        = 0x4ADE80FF;
const uint32_t OK_BG         = 0x133326FF;
const uint32_t BADGE_BG      = 0x1C3058FF;

enum { UB_UP = 1, UB_DOWN = 2, UB_LEFT = 4, UB_RIGHT = 8, UB_A = 16, UB_B = 32 };

struct Rect { uint32_t x, y, w, h; };
const Rect BTN_RECTS[5] = {
    { 44,  240, 260, 40 },   // 0: Install Update
    { 320, 240, 220, 40 },   // 1: Check Now
    { 44,  520, 220, 42 },   // 2: Like
    { 280, 520, 220, 42 },   // 3: Check
    { 516, 520, 400, 42 },   // 4: Auto-check on startup
};

static const char *const ICON_LIKE[12] = {
    ".....##.....",
    ".....###....",
    "....####....",
    "....###.....",
    "###.#######.",
    "###.########",
    "###.########",
    "###.#######.",
    "###.#######.",
    "###.######..",
    "###.#####...",
    "............"
};

static const char *const ICON_CHECK[12] = {
    "............",
    "..........##",
    ".........###",
    "........###.",
    ".......###..",
    ".##...###...",
    "####.###....",
    ".######.....",
    "..####......",
    "...##.......",
    "............",
    "............"
};

void fill_rect(uint32_t *px, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh, uint32_t color)
{
    if (rx >= W || ry >= H) return;
    const uint32_t x1 = (rx + rw < W) ? (rx + rw) : W;
    const uint32_t y1 = (ry + rh < H) ? (ry + rh) : H;
    for (uint32_t y = ry; y < y1; y++)
        for (uint32_t x = rx; x < x1; x++)
            px[y * W + x] = color;
}

void draw_border(uint32_t *px, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh, uint32_t t, uint32_t color)
{
    if (rw < t * 2 || rh < t * 2) return;
    fill_rect(px, rx, ry, rw, t, color);
    fill_rect(px, rx, ry + rh - t, rw, t, color);
    fill_rect(px, rx, ry, t, rh, color);
    fill_rect(px, rx + rw - t, ry, t, rh, color);
}

void draw_icon_12(uint32_t *px, uint32_t x, uint32_t y, const char *const rows[12], uint32_t col)
{
    for (uint32_t r = 0; r < 12; r++)
        for (uint32_t c = 0; c < 12; c++)
            if (rows[r][c] == '#')
                fill_rect(px, x + c * 2, y + r * 2, 2, 2, col);
}

void draw_btn(uint32_t *px, const Rect &r, const char *label, bool selected, bool active_tint,
              uint32_t tint_bg, uint32_t tint_fg, const char *const icon[12])
{
    const uint32_t bg = active_tint ? tint_bg : (selected ? ROW_SEL : CARD_ALT);
    const uint32_t brd = selected ? ACCENT_ORANGE : (active_tint ? tint_fg : CARD_BORDER);
    const uint32_t fg = active_tint ? tint_fg : (selected ? HILITE : FG);
    fill_rect(px, r.x, r.y, r.w, r.h, bg);
    draw_border(px, r.x, r.y, r.w, r.h, selected ? 2 : 1, brd);
    const uint32_t fl = wiiu_ui_font_line();
    const uint32_t tw = wiiu_ui_text_width(label);
    const uint32_t iw = icon ? 30 : 0;
    const uint32_t total_w = iw + tw;
    const uint32_t sx = r.x + (r.w > total_w ? (r.w - total_w) / 2 : 8);
    const uint32_t ty = r.y + (r.h > fl ? (r.h - fl) / 2 : 4);
    if (icon)
        draw_icon_12(px, sx, r.y + (r.h > 24 ? (r.h - 24) / 2 : 4), icon, fg);
    wiiu_ui_text_px(px, sx + iw, ty, r.x + r.w - 6, label, fg);
}

struct ModalCtx
{
    uint32_t *px;
    UpdaterInfo info;
    int sel;
    bool auto_check;
    bool liked;
    bool checked;
    bool busy;
    bool installed_ok;
    int progress;
    std::string stage;
    std::string status;
    std::string target_wuhb;
    OSTime last_draw;
};

void draw_screen(const ModalCtx &m)
{
    uint32_t *px = m.px;
    for (uint32_t i = 0; i < W * H; i++)
        px[i] = BG;

    // Header
    fill_rect(px, 0, 0, W, 56, BG_BAR);
    fill_rect(px, 0, 54, W, 2, ACCENT_BLUE);
    fill_rect(px, MARGIN, 14, 6, 28, ACCENT_ORANGE);
    wiiu_ui_text_px(px, MARGIN + 16, 12, 540, "Updates & Community News", HILITE);
    wiiu_ui_draw_badge(px, W - MARGIN - wiiu_ui_text_width(NULLDC_WIIU_VERSION) - 24, 11,
                       NULLDC_WIIU_VERSION, BADGE_BG, ACCENT_ORANGE);

    const uint32_t cx = MARGIN, cw = W - MARGIN * 2;
    const uint32_t fl = wiiu_ui_font_line();

    // ---- Top Card: System Update ----
    const uint32_t ty = 68, th = 232;
    fill_rect(px, cx, ty, cw, th, CARD_BG);
    draw_border(px, cx, ty, cw, th, 1, CARD_BORDER);
    fill_rect(px, cx + 1, ty + 1, cw - 2, 38, CARD_ALT);
    fill_rect(px, cx + 1, ty + 39, cw - 2, 1, CARD_BORDER);
    wiiu_ui_text_px(px, cx + 16, ty + 6, cx + 400, "System Update", HILITE);

    const char *st_lbl = (m.info.state == UPD_CHECKING) ? "CHECKING..." :
                         (m.info.state == UPD_OFFLINE)  ? "OFFLINE" :
                         (m.info.update_available)      ? "UPDATE AVAILABLE" : "UP TO DATE";
    const uint32_t st_bg = (m.info.state == UPD_CHECKING) ? BADGE_BG :
                           (m.info.state == UPD_OFFLINE)  ? WARN_BG :
                           (m.info.update_available)      ? WARN_BG : OK_BG;
    const uint32_t st_fg = (m.info.state == UPD_CHECKING) ? ACCENT_BLUE :
                           (m.info.state == UPD_OFFLINE)  ? WARN_COL :
                           (m.info.update_available)      ? ACCENT_ORANGE : OK_COL;
    const uint32_t sbw = wiiu_ui_text_width(st_lbl) + 20;
    wiiu_ui_draw_badge(px, cx + cw - sbw - 14, ty + 5, st_lbl, st_bg, st_fg);

    char vline[160];
    snprintf(vline, sizeof(vline), "Installed: %s    |    Latest on GitHub: %s",
             NULLDC_WIIU_VERSION, m.info.remote_version[0] ? m.info.remote_version : "...");
    wiiu_ui_text_px(px, cx + 20, ty + 50, cx + cw - 20, vline, HILITE);

    const char *notes = m.info.release_notes[0]
                            ? m.info.release_notes
                            : "Checks GitHub Releases and verifies SHA-256 before swapping nulldc.wuhb.";
    wiiu_ui_text_wrapped(px, cx + 20, ty + 80, cw - 40, 2, notes, DIM);

    if (m.busy)
    {
        // Progress bar
        const uint32_t bx = cx + 20, by = ty + 136, bw = cw - 40, bh = 22;
        fill_rect(px, bx, by, bw, bh, BG_BAR);
        draw_border(px, bx, by, bw, bh, 1, CARD_BORDER);
        const uint32_t fw = (uint32_t)((bw - 4) * (m.progress < 0 ? 0 : (m.progress > 100 ? 100 : m.progress)) / 100);
        if (fw > 0)
            fill_rect(px, bx + 2, by + 2, fw, bh - 4, ACCENT_ORANGE);
        char ptxt[96];
        snprintf(ptxt, sizeof(ptxt), "%s (%d%%)", m.stage.c_str(), m.progress);
        wiiu_ui_text_px(px, cx + 20, ty + 166, cx + cw - 20, ptxt, HILITE);
    }
    else
    {
        char tline[180];
        if (!m.target_wuhb.empty())
            snprintf(tline, sizeof(tline), "Target: %s", m.target_wuhb.c_str());
        else
            snprintf(tline, sizeof(tline), "Target: nulldc.wuhb not found in sd:/wiiu/apps/");
        wiiu_ui_text_px(px, cx + 20, ty + 138, cx + cw - 20, tline, m.target_wuhb.empty() ? WARN_COL : DIM);

        const char *inst_lbl = m.info.update_available ? "Install Update" : "Reinstall Latest";
        draw_btn(px, BTN_RECTS[0], inst_lbl, m.sel == 0, m.info.update_available,
                 ACCENT_ORANGE, HILITE, nullptr);
        draw_btn(px, BTN_RECTS[1], "Check Now", m.sel == 1, false, CARD_ALT, FG, nullptr);
    }

    // ---- Bottom Card: Community Announcements & Micro-Reactions ----
    const uint32_t ny = 312, nh = 348;
    fill_rect(px, cx, ny, cw, nh, CARD_BG);
    draw_border(px, cx, ny, cw, nh, 1, CARD_BORDER);
    fill_rect(px, cx + 1, ny + 1, cw - 2, 38, CARD_ALT);
    fill_rect(px, cx + 1, ny + 39, cw - 2, 1, CARD_BORDER);
    wiiu_ui_text_px(px, cx + 16, ny + 6, cx + 460, "Community Announcement", HILITE);
    if (m.info.notice_date[0])
    {
        const uint32_t dw = wiiu_ui_text_width(m.info.notice_date) + 20;
        wiiu_ui_draw_badge(px, cx + cw - dw - 14, ny + 5, m.info.notice_date, BADGE_BG, DIM);
    }

    if (m.info.has_notice)
    {
        wiiu_ui_text_px(px, cx + 20, ny + 50, cx + cw - 20, m.info.notice_title, ACCENT_ORANGE);
        wiiu_ui_text_wrapped(px, cx + 20, ny + 50 + fl + 6, cw - 40, 4, m.info.notice_body, FG);
    }
    else
    {
        const char *empty_msg = (m.info.state == UPD_CHECKING)
                                    ? "Loading latest announcement..."
                                    : "No community announcements posted right now.";
        wiiu_ui_text_px(px, cx + 20, ny + 68, cx + cw - 20, empty_msg, DIM);
    }

    char like_lbl[32], chk_lbl[32], auto_lbl[48];
    snprintf(like_lbl, sizeof(like_lbl), "%s (%d)", m.liked ? "Liked" : "Like", m.info.notice_likes);
    snprintf(chk_lbl, sizeof(chk_lbl), "%s (%d)", m.checked ? "Checked" : "Check", m.info.notice_checks);
    snprintf(auto_lbl, sizeof(auto_lbl), "Auto-check on startup: %s", m.auto_check ? "ON" : "OFF");

    draw_btn(px, BTN_RECTS[2], like_lbl, !m.busy && m.sel == 2, m.liked, WARN_BG, ACCENT_ORANGE, ICON_LIKE);
    draw_btn(px, BTN_RECTS[3], chk_lbl,  !m.busy && m.sel == 3, m.checked, OK_BG, OK_COL, ICON_CHECK);
    draw_btn(px, BTN_RECTS[4], auto_lbl, !m.busy && m.sel == 4, m.auto_check, BADGE_BG, ACCENT_BLUE, nullptr);

    // Status box
    const uint32_t sx = cx + 20, sy = ny + 264, sw = cw - 40, sh = 70;
    fill_rect(px, sx, sy, sw, sh, BG_BAR);
    draw_border(px, sx, sy, sw, sh, 1, m.installed_ok ? OK_COL : CARD_BORDER);
    const char *st = !m.status.empty()
                         ? m.status.c_str()
                         : "Zero telemetry: only checks GitHub Releases & news.json when enabled or requested.";
    wiiu_ui_text_wrapped(px, sx + 14, sy + 10, sw - 28, 2, st, m.installed_ok ? OK_COL : FG);

    // Footer
    fill_rect(px, 0, H - 48, W, 48, BG_BAR);
    fill_rect(px, 0, H - 48, W, 1, CARD_BORDER);
    const char *fhint = m.installed_ok
                            ? "Update ready! Press A or B to exit to Wii U Menu"
                            : "D-Pad / Touch: Navigate   A: Activate   B: Back to Games";
    wiiu_ui_text_px(px, MARGIN, H - 40, W - MARGIN, fhint, m.installed_ok ? OK_COL : DIM);

    wiiu_show_wide(px);
}

void progress_cb(const char *stage, int pct, void *user)
{
    auto *m = static_cast<ModalCtx *>(user);
    m->stage = stage ? stage : "";
    m->progress = pct;
    const OSTime now = OSGetSystemTime();
    if (pct == 0 || pct == 100 || now - m->last_draw >= OSMillisecondsToTicks(100))
    {
        m->last_draw = now;
        draw_screen(*m);
        wiiu_gx2_frame();
    }
}

uint32_t read_modal_input(bool *tapped, int *tx, int *ty)
{
    static VPADStatus s_vs;
    static bool s_have = false, s_touch_was = true;
    static int s_sx = 0, s_sy = 0;
    uint32_t b = 0;
    *tapped = false;

    VPADStatus vs;
    VPADReadError ve = VPAD_READ_UNINITIALIZED;
    if (VPADRead(VPAD_CHAN_0, &vs, 1, &ve) == 1 && ve == VPAD_READ_SUCCESS)
    {
        s_vs = vs;
        s_have = true;
        VPADTouchData tp;
        VPADGetTPCalibratedPoint(VPAD_CHAN_0, &tp, &vs.tpNormal);
        const bool down = (tp.touched != 0 && tp.validity == VPAD_VALID);
        if (down && !s_touch_was)
        {
            *tapped = true;
            *tx = (int)tp.x - 160;
            *ty = (int)tp.y;
        }
        s_touch_was = down;
    }
    else if (s_have)
    {
        s_vs.trigger = 0;
    }
    if (s_have)
    {
        const uint32_t act = s_vs.hold | s_vs.trigger;
        const float lx = s_vs.leftStick.x, ly = s_vs.leftStick.y;
        if (s_sy == 0) s_sy = (ly > 0.55f) ? -1 : (ly < -0.55f) ? 1 : 0;
        else if ((s_sy == -1 && ly < 0.30f) || (s_sy == 1 && ly > -0.30f)) s_sy = 0;
        if (s_sx == 0) s_sx = (lx < -0.55f) ? -1 : (lx > 0.55f) ? 1 : 0;
        else if ((s_sx == -1 && lx > -0.30f) || (s_sx == 1 && lx < 0.30f)) s_sx = 0;

        if ((act & VPAD_BUTTON_UP)    || s_sy == -1) b |= UB_UP;
        if ((act & VPAD_BUTTON_DOWN)  || s_sy == 1)  b |= UB_DOWN;
        if ((act & VPAD_BUTTON_LEFT)  || s_sx == -1) b |= UB_LEFT;
        if ((act & VPAD_BUTTON_RIGHT) || s_sx == 1)  b |= UB_RIGHT;
        if (act & VPAD_BUTTON_A) b |= UB_A;
        if (act & VPAD_BUTTON_B) b |= UB_B;
    }
    for (int c = 0; c < 4; c++)
    {
        static WiiuPad pad[4];
        wiiu_kpad_read(c, &pad[c]);
        const WiiuPad &p = pad[c];
        if (!p.connected) continue;
        const bool cl = p.ext == 2;
        if ((p.core & 0x0800) || (cl && (p.exp & 0x0001)) || p.ly > 0.6f)  b |= UB_UP;
        if ((p.core & 0x0400) || (cl && (p.exp & 0x4000)) || p.ly < -0.6f) b |= UB_DOWN;
        if ((p.core & 0x0100) || (cl && (p.exp & 0x0002)) || p.lx < -0.6f) b |= UB_LEFT;
        if ((p.core & 0x0200) || (cl && (p.exp & 0x8000)) || p.lx > 0.6f)  b |= UB_RIGHT;
        if ((p.core & 0x0008) || (cl && (p.exp & 0x0010))) b |= UB_A;
        if ((p.core & 0x0004) || (cl && (p.exp & 0x0040))) b |= UB_B;
    }
    return b;
}
} // namespace

void wiiu_updates_modal(uint32_t *px, bool *quit_to_menu)
{
    if (quit_to_menu) *quit_to_menu = false;

    ModalCtx m = {};
    m.px = px;
    wiiu_updater_get(&m.info);
    if (m.info.state == UPD_IDLE)
    {
        wiiu_updater_check_async();
        wiiu_updater_get(&m.info);
    }

    char wpath[256] = "";
    if (wiiu_updater_find_wuhb(wpath, sizeof(wpath)))
        m.target_wuhb = wpath;

    const std::string cfg = wiiu_config_path();
    m.auto_check = (wiiu_settings_get(cfg, "auto_update") != "off");

    auto sync_notice_flags = [&]() {
        if (m.info.has_notice)
        {
            if (wiiu_settings_get(cfg, "last_notice_id") != m.info.notice_id)
                wiiu_settings_set(cfg, "last_notice_id", m.info.notice_id);
            m.liked   = (wiiu_settings_get(cfg, "reacted_like")  == m.info.notice_id);
            m.checked = (wiiu_settings_get(cfg, "reacted_check") == m.info.notice_id);
        }
        else
        {
            m.liked = false;
            m.checked = false;
        }
    };
    sync_notice_flags();

    UpdaterState prev_state = m.info.state;
    uint32_t held = ~0u;
    bool dirty = true;

    while (wiiu_app_running())
    {
        UpdaterInfo cur;
        wiiu_updater_get(&cur);
        if (cur.state != prev_state || cur.notice_likes != m.info.notice_likes ||
            cur.notice_checks != m.info.notice_checks)
        {
            m.info = cur;
            prev_state = cur.state;
            sync_notice_flags();
            dirty = true;
        }

        bool tapped = false;
        int tx = 0, ty = 0;
        const uint32_t b = read_modal_input(&tapped, &tx, &ty);
        const uint32_t pressed = b & ~held;
        held = b;

        if (m.installed_ok)
        {
            if ((pressed & (UB_A | UB_B)) || tapped)
            {
                if (quit_to_menu) *quit_to_menu = true;
                return;
            }
            if (dirty) { draw_screen(m); dirty = false; }
            wiiu_gx2_frame();
            continue;
        }

        bool activate = (pressed & UB_A) != 0;
        if (tapped)
        {
            for (int i = 0; i < 5; i++)
            {
                const Rect &r = BTN_RECTS[i];
                if (tx >= (int)r.x && tx < (int)(r.x + r.w) && ty >= (int)r.y && ty < (int)(r.y + r.h))
                {
                    m.sel = i;
                    activate = true;
                    dirty = true;
                    break;
                }
            }
            if (!activate && ty >= (int)(H - 48))
                return;
        }

        if (pressed & UB_B)
            return;
        if (pressed & UB_LEFT)  { m.sel = (m.sel + 4) % 5; dirty = true; }
        if (pressed & UB_RIGHT) { m.sel = (m.sel + 1) % 5; dirty = true; }
        if (pressed & UB_DOWN)  { m.sel = (m.sel < 2) ? 2 : 0; dirty = true; }
        if (pressed & UB_UP)    { m.sel = (m.sel >= 2) ? 0 : 2; dirty = true; }

        if (activate)
        {
            if (m.sel == 0)
            {
                if (!m.info.download_url[0])
                {
                    m.status = "No release file available yet. Press 'Check Now' first.";
                }
                else
                {
                    m.busy = true;
                    m.progress = 0;
                    m.stage = "Starting download...";
                    m.last_draw = 0;
                    draw_screen(m);
                    wiiu_gx2_frame();

                    char msg[192] = "";
                    const bool ok = wiiu_updater_install(progress_cb, &m, msg, sizeof(msg));
                    m.busy = false;
                    m.status = msg;
                    m.installed_ok = ok;
                    held = ~0u;
                }
            }
            else if (m.sel == 1)
            {
                m.status = "Checking GitHub Releases and community news...";
                wiiu_updater_check_async();
                wiiu_updater_get(&m.info);
                prev_state = m.info.state;
            }
            else if (m.sel == 2 || m.sel == 3)
            {
                if (!m.info.has_notice)
                    m.status = "No announcement available to react to.";
                else if (m.sel == 2 && m.liked)
                    m.status = "You already liked this announcement!";
                else if (m.sel == 3 && m.checked)
                    m.status = "You already checked this announcement!";
                else
                {
                    const char *rtype = (m.sel == 2) ? "like" : "check";
                    m.status = "Sending reaction...";
                    draw_screen(m);
                    wiiu_gx2_frame();
                    char msg[160] = "";
                    int nl = m.info.notice_likes, nc = m.info.notice_checks;
                    if (wiiu_updater_react(m.info.notice_id, rtype, &nl, &nc, msg, sizeof(msg)))
                    {
                        m.info.notice_likes = nl;
                        m.info.notice_checks = nc;
                        if (m.sel == 2)
                        {
                            m.liked = true;
                            wiiu_settings_set(cfg, "reacted_like", m.info.notice_id);
                        }
                        else
                        {
                            m.checked = true;
                            wiiu_settings_set(cfg, "reacted_check", m.info.notice_id);
                        }
                    }
                    m.status = msg;
                    held = ~0u;
                }
            }
            else if (m.sel == 4)
            {
                m.auto_check = !m.auto_check;
                wiiu_settings_set(cfg, "auto_update", m.auto_check ? "on" : "off");
                m.status = m.auto_check
                               ? "Auto-check enabled: checks GitHub & news silently on startup."
                               : "Auto-check disabled: no network calls unless you open Updates manually.";
            }
            dirty = true;
        }

        if (dirty)
        {
            draw_screen(m);
            dirty = false;
        }
        wiiu_gx2_frame();
    }
}
