#include "carousel_wiiu.h"
#include "cover_wiiu.h"
#include "dc_spine_data.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

void wiiu_gx2_show_ui(const uint32_t *px, uint32_t w, uint32_t h);
void wiiu_gx2_frame();
bool wiiu_app_running();
void wiiu_ui_text_px(uint32_t *px, uint32_t x, uint32_t y, uint32_t max_x, const char *s, uint32_t col);
uint32_t wiiu_ui_text_width(const char *s);

namespace
{
// 960x540 (exact 16:9): matches picker font stride (960) directly and cuts CPU + GX2 upload work by 44%
constexpr int FW = 960;
constexpr int FH = 540;
constexpr int CASE_TEX = 220;
constexpr float PI_F = 3.14159265f;

// Dreamcast Midnight palette (RGBA8888)
constexpr uint32_t COL_BG         = 0x0B1324FF;
constexpr uint32_t COL_BAR        = 0x070D19FF;
constexpr uint32_t COL_CARD       = 0x13203BFF;
constexpr uint32_t COL_BORDER     = 0x243A66FF;
constexpr uint32_t COL_ORANGE     = 0xFF6B2BFF;
constexpr uint32_t COL_ORANGE_DK  = 0xC44914FF;
constexpr uint32_t COL_SWIRL      = 0xD83814FF;   // iconic bold red-orange Dreamcast swirl
constexpr uint32_t COL_CYAN       = 0x4EC3FFFF;
constexpr uint32_t COL_GREEN      = 0x35C97AFF;
constexpr uint32_t COL_RED        = 0xE84B59FF;
constexpr uint32_t COL_FG         = 0xE6EDF7FF;
constexpr uint32_t COL_DIM        = 0x8FA3C4FF;
constexpr uint32_t COL_HILITE     = 0xFFFFFFFF;

struct Sprite {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   // RGBA8888
};

// Transposed (column-major) 220x220 pre-composited case cache for L1-friendly vertical strips
struct CaseCacheEntry {
    uint64_t key = 0;
    uint32_t age = 0;
    float aspect = 1.0f;
    std::vector<uint32_t> cols;   // cols[x * CASE_TEX + y]
};

static std::vector<uint32_t> s_fb;
static std::vector<uint32_t> s_bg_cache;
static Sprite s_spine;
static Sprite s_dc_body;
static Sprite s_dc_lid;
static Sprite s_tray;
static Sprite s_fallback_game;
static Sprite s_fallback_bios;
static CaseCacheEntry s_case_cache[12];
static uint32_t s_cache_tick = 1;
static bool s_assets_ready = false;

static float s_anim_pos = 0.0f;
static bool s_anim_init = false;
static int s_last_sel = -1;

inline uint32_t make_rgba(int r, int g, int b, int a = 255)
{
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    a = a < 0 ? 0 : (a > 255 ? 255 : a);
    return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
}

inline uint32_t blend_pixel(uint32_t dst, uint32_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src | 0xFFu;
    const int inv = 255 - alpha;
    const int r = (((src >> 24) & 0xFF) * alpha + ((dst >> 24) & 0xFF) * inv) >> 8;
    const int g = (((src >> 16) & 0xFF) * alpha + ((dst >> 16) & 0xFF) * inv) >> 8;
    const int b = (((src >>  8) & 0xFF) * alpha + ((dst >>  8) & 0xFF) * inv) >> 8;
    return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | 0xFFu;
}

inline uint32_t shade_fast(uint32_t c, uint32_t m255)
{
    const uint32_t rb = (((c & 0xFF00FF00u) >> 8) * m255) & 0xFF00FF00u;
    const uint32_t g  = (((c & 0x00FF0000u) >> 8) * m255) & 0x00FF0000u;
    return rb | g | 0xFFu;
}

inline float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
inline float ease_io(float x) { x = clamp01(x); return x * x * (3.0f - 2.0f * x); }

static void sp_blend(Sprite &sp, int x, int y, uint32_t col, int a)
{
    if (x < 0 || y < 0 || x >= sp.w || y >= sp.h || a <= 0) return;
    uint32_t &dst = sp.px[(size_t)y * sp.w + x];
    const int da = (int)(dst & 0xFF);
    if (da == 0)
    {
        dst = (col & 0xFFFFFF00u) | (uint32_t)std::min(255, a);
        return;
    }
    const int out_a = std::min(255, a + ((da * (255 - a)) >> 8));
    dst = (blend_pixel(dst, col, a) & 0xFFFFFF00u) | (uint32_t)out_a;
}

static void sp_circle(Sprite &sp, float cx, float cy, float r, uint32_t col, int alpha = 255)
{
    const int x0 = std::max(0, (int)std::floor(cx - r - 1.2f));
    const int x1 = std::min(sp.w - 1, (int)std::ceil(cx + r + 1.2f));
    const int y0 = std::max(0, (int)std::floor(cy - r - 1.2f));
    const int y1 = std::min(sp.h - 1, (int)std::ceil(cy + r + 1.2f));
    for (int y = y0; y <= y1; y++)
    {
        const float dy = (y + 0.5f) - cy;
        for (int x = x0; x <= x1; x++)
        {
            const float dx = (x + 0.5f) - cx;
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d <= r + 0.85f)
            {
                const int a = (int)(alpha * clamp01(r + 0.85f - d));
                if (a > 0) sp_blend(sp, x, y, col, a);
            }
        }
    }
}

static void sp_rect(Sprite &sp, int x, int y, int w, int h, uint32_t col, int alpha = 255)
{
    const int x0 = std::max(0, x), y0 = std::max(0, y);
    const int x1 = std::min(sp.w, x + w), y1 = std::min(sp.h, y + h);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++)
            sp_blend(sp, xx, yy, col, alpha);
}

// Draws the iconic bold red-orange Dreamcast spiral (clockwise outward, tail ending at ~3 o'clock)
static void sp_swirl(Sprite &sp, float cx, float cy, float max_r, float thick, uint32_t col, int alpha = 255)
{
    constexpr float TURNS = 2.38f;
    const float t0 = 0.60f;
    const float t1 = t0 + TURNS * 2.0f * PI_F;
    const int steps = 260;
    for (int i = 0; i <= steps; i++)
    {
        const float u = (float)i / (float)steps;
        const float t = t0 + (t1 - t0) * u;
        const float r = max_r * (0.08f + 0.92f * u);
        // Slight organic horizontal stretch matching the classic Dreamcast swirl
        const float px = cx + r * 1.04f * std::cos(t);
        const float py = cy + r * 0.96f * std::sin(t);
        const float rad = thick * (0.78f + 0.28f * std::sin(u * PI_F));
        sp_circle(sp, px, py, rad, col, alpha);
    }
}

// Pre-render detailed top-down Dreamcast console & lid matching classic hardware geometry
static void build_dreamcast_sprites()
{
    // 1) Console body (256x256)
    constexpr int S = 256;
    s_dc_body.w = s_dc_body.h = S;
    s_dc_body.px.assign((size_t)S * S, 0);

    const float cx = S * 0.5f, cy = S * 0.5f;
    const float bay_cy = cy - 4.0f;
    const float bay_r = 90.0f;
    const int pad = 6;
    const int bx0 = pad, by0 = pad, bx1 = S - pad, by1 = S - pad;
    const float rad_c = 14.0f;

    // Pearl-white Dreamcast chassis with subtle soft-studio shading & bevel
    for (int y = by0; y < by1; y++)
    {
        const float fy = (float)(y - by0) / (float)(by1 - by0);
        const float inset = (fy > 0.78f) ? (fy - 0.78f) * 7.0f : 0.0f;
        for (int x = bx0; x < bx1; x++)
        {
            const float lx = (float)(x - bx0) - inset;
            const float rx = (float)(bx1 - 1 - x) - inset;
            const float ty = (float)(y - by0);
            const float by = (float)(by1 - 1 - y);
            if (lx < 0 || rx < 0) continue;
            float corner = 0.0f;
            if (lx < rad_c && ty < rad_c) corner = std::hypot(rad_c - lx, rad_c - ty) - rad_c;
            else if (rx < rad_c && ty < rad_c) corner = std::hypot(rad_c - rx, rad_c - ty) - rad_c;
            else if (lx < rad_c && by < rad_c) corner = std::hypot(rad_c - lx, rad_c - by) - rad_c;
            else if (rx < rad_c && by < rad_c) corner = std::hypot(rad_c - rx, rad_c - by) - rad_c;
            if (corner > 0.85f) continue;

            const float a = clamp01(0.85f - corner);
            float shade = 240.0f - fy * 10.0f - std::fabs(((float)x - cx) / (S * 0.52f)) * 6.0f;
            if (lx < 3.0f || ty < 3.0f) shade += 7.0f;
            if (rx < 3.0f || by < 3.0f) shade -= 14.0f;
            const int v = (int)shade;
            s_dc_body.px[(size_t)y * S + x] = make_rgba(v, v + 1, v + 3, (int)(a * 255.0f));
        }
    }

    // Crisp signature top-left & top-right black diagonal V-grooves meeting the circular lid seam
    for (int i = 0; i <= 120; i++)
    {
        const float t = (float)i / 120.0f;
        const float y  = (float)(by0 + 1) + t * 62.0f;
        const float xl = (float)(bx0 + 16) + t * 34.0f;
        const float xr = (float)(bx1 - 17) - t * 34.0f;
        sp_circle(s_dc_body, xl, y, 1.55f, 0x161920FF, 255);
        sp_circle(s_dc_body, xl + 2.4f, y, 1.0f, 0xF7F9FCFF, 150);
        sp_circle(s_dc_body, xr, y, 1.55f, 0x161920FF, 255);
        sp_circle(s_dc_body, xr - 2.4f, y, 1.0f, 0xF7F9FCFF, 150);
    }

    // 4+4 curved embossed square vent/grip tick marks flanking the circular lid
    for (int side = -1; side <= 1; side += 2)
    {
        const float angs[4] = { -0.40f, -0.14f, 0.14f, 0.40f };
        for (int k = 0; k < 4; k++)
        {
            const float ang = (side < 0 ? PI_F : 0.0f) + angs[k];
            const float tx = cx + std::cos(ang) * (bay_r + 13.0f);
            const float ty = bay_cy + std::sin(ang) * (bay_r + 13.0f);
            sp_rect(s_dc_body, (int)tx - 2, (int)ty - 2, 5, 5, 0xC6CBD4FF, 235);
            sp_rect(s_dc_body, (int)tx - 1, (int)ty - 1, 3, 3, 0xD2D6DEFF, 220);
        }
    }

    // Circular GD-ROM drive bay (crisp black rim + recessed dark interior + laser sled + metallic hub)
    sp_circle(s_dc_body, cx, bay_cy, bay_r + 3.2f, 0x181C24FF, 255);
    sp_circle(s_dc_body, cx, bay_cy, bay_r, 0x222834FF, 255);
    sp_circle(s_dc_body, cx, bay_cy, bay_r * 0.91f, 0x161A23FF, 255);
    sp_rect(s_dc_body, (int)cx + 12, (int)bay_cy + 14, 13, 46, 0x343E4FFF, 255);
    sp_circle(s_dc_body, cx + 18, bay_cy + 32, 5.5f, 0x5282C8FF, 255);
    sp_circle(s_dc_body, cx, bay_cy, 20.0f, 0x454E5FFF, 255);
    sp_circle(s_dc_body, cx, bay_cy, 11.5f, 0xBDC6D6FF, 255);

    // Tilted oval embossed POWER (left) and OPEN (right) buttons with recessed curved wells
    auto draw_oval_btn = [&](float bx, float by, float tilt) {
        const float cs = std::cos(tilt), sn = std::sin(tilt);
        for (int y = std::max(by0, (int)(by - 28)); y <= std::min(by1 - 1, (int)(by + 28)); y++)
        {
            for (int x = std::max(bx0, (int)(bx - 28)); x <= std::min(bx1 - 1, (int)(bx + 28)); x++)
            {
                const float dx = (float)x - bx, dy = (float)y - by;
                const float u = dx * cs + dy * sn;
                const float v = -dx * sn + dy * cs;
                const float d_well = std::hypot(u / 16.5f, v / 22.5f);
                const float d_cap  = std::hypot((u - 1.5f) / 13.0f, (v - 2.0f) / 16.5f);
                if (d_well <= 1.04f)
                {
                    const int wa = (int)(clamp01((1.04f - d_well) * 14.0f) * 230.0f);
                    const int wv = (int)(214.0f - (v / 22.5f) * 22.0f);
                    sp_blend(s_dc_body, x, y, make_rgba(wv, wv + 1, wv + 3, 255), wa);
                }
                if (d_cap <= 1.05f)
                {
                    const int ca = (int)(clamp01((1.05f - d_cap) * 14.0f) * 255.0f);
                    uint32_t col;
                    if (d_cap > 0.90f)
                        col = 0x8F95A0FF;   // crisp button rim shadow
                    else
                    {
                        const int cv = (int)(226.0f - (v / 16.5f) * 18.0f + (u / 13.0f) * 6.0f);
                        col = make_rgba(cv, cv + 1, cv + 3, 255);
                    }
                    sp_blend(s_dc_body, x, y, col, ca);
                }
            }
        }
    };
    draw_oval_btn(34.0f, 214.0f, -0.58f);
    draw_oval_btn(222.0f, 214.0f, 0.58f);

    // Bottom center inverted triangular Power LED recess (sits directly under circular lid)
    const int led_y0 = 221;
    for (int dy = 0; dy < 19; dy++)
    {
        const int hw = (19 - dy) * 9 / 19;
        sp_rect(s_dc_body, (int)cx - hw, led_y0 + dy, hw * 2 + 1, 1, 0x52342AFF, 255);
    }

    // 2) Detailed circular Dreamcast lid (192x192) with double ring, specular sheen, prism & swirl badge
    constexpr int LS = 192;
    s_dc_lid.w = s_dc_lid.h = LS;
    s_dc_lid.px.assign((size_t)LS * LS, 0);
    const float lcx = LS * 0.5f, lcy = LS * 0.5f, lr = 93.0f, inner_r = 73.0f;

    for (int y = 0; y < LS; y++)
    {
        const float dy = (y + 0.5f) - lcy;
        for (int x = 0; x < LS; x++)
        {
            const float dx = (x + 0.5f) - lcx;
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d > lr + 0.85f) continue;

            const int a = (int)(clamp01(lr + 0.85f - d) * 255.0f);
            uint32_t c;
            if (d > lr - 2.6f)
            {
                c = 0x141820FF;   // iconic crisp black outer lid seam
            }
            else if (d > inner_r)
            {
                // Outer raised lid ring with soft specular gradient
                const float ring_t = (d - inner_r) / (lr - 2.6f - inner_r);
                float v = 237.0f - (dy / lr) * 11.0f - ring_t * 6.0f;
                // Subtle diagonal specular highlights matching real glossy shell
                const float diag = std::fabs(std::fabs(dx) - std::max(0.0f, -dy * 1.15f + 30.0f));
                if (dy < 25.0f && diag < 14.0f)
                    v += (14.0f - diag) * 0.65f;
                if (d < inner_r + 2.2f)
                    v -= 14.0f;   // subtle bevel step into inner disc
                c = make_rgba((int)v, (int)v + 1, (int)v + 3, 255);
            }
            else
            {
                // Inner recessed circular plateau
                float v = 225.0f - (dy / inner_r) * 7.0f + (1.0f - d / inner_r) * 6.0f;
                c = make_rgba((int)v, (int)v + 1, (int)v + 4, 255);
            }
            s_dc_lid.px[(size_t)y * LS + x] = (c & 0xFFFFFF00u) | (uint32_t)a;
        }
    }

    // Bottom translucent gray trapezoidal prism window on the lid
    for (int dy = 0; dy < 27; dy++)
    {
        const int hw = 19 - dy * 8 / 27;
        const int y = LS - 31 + dy;
        const int v = 192 - dy * 24 / 27;
        const uint32_t fill = (dy == 0 || dy == 26) ? 0x8D93A0FF : make_rgba(v, v + 2, v + 6, 255);
        sp_rect(s_dc_lid, (int)lcx - hw, y, hw * 2 + 1, 1, fill, 235);
        sp_blend(s_dc_lid, (int)lcx - hw, y, 0x7A808DFF, 245);
        sp_blend(s_dc_lid, (int)lcx + hw, y, 0x7A808DFF, 245);
    }

    // Center-upper molded Dreamcast emblem plate (arched swirl dome + rounded bottom label bar)
    sp_circle(s_dc_lid, lcx, lcy - 34.0f, 18.0f, 0xBCC2CEFF, 235);
    sp_circle(s_dc_lid, lcx, lcy - 34.0f, 16.2f, 0xE2E6EEFF, 245);
    sp_rect(s_dc_lid, (int)lcx - 24, (int)lcy - 22, 48, 13, 0xB8BECAFF, 240);
    sp_rect(s_dc_lid, (int)lcx - 22, (int)lcy - 20, 44, 9,  0xE2E6EEFF, 250);
    // Subtle dark micro-bar evoking "Dreamcast" lettering on the emblem
    sp_rect(s_dc_lid, (int)lcx - 16, (int)lcy - 17, 32, 3, 0x3D434FFF, 200);
    sp_swirl(s_dc_lid, lcx, lcy - 35.0f, 12.5f, 1.95f, COL_SWIRL, 255);

    // 3) Open jewel-case tray sprite (220x220)
    constexpr int TS = 220;
    s_tray.w = s_tray.h = TS;
    s_tray.px.assign((size_t)TS * TS, 0x161D2BFF);
    for (int y = 0; y < TS; y++)
        for (int x = 0; x < TS; x++)
            if (x < 3 || y < 3 || x >= TS - 3 || y >= TS - 3)
                s_tray.px[(size_t)y * TS + x] = 0x8090ACFF;
    sp_circle(s_tray, TS * 0.5f, TS * 0.5f, TS * 0.44f, 0x0B101AFF, 255);
    sp_circle(s_tray, TS * 0.5f, TS * 0.5f, TS * 0.42f, 0x1D2637FF, 255);
    sp_circle(s_tray, TS * 0.5f, TS * 0.5f, TS * 0.11f, 0x0F1522FF, 255);
    sp_circle(s_tray, TS * 0.5f, TS * 0.5f, TS * 0.075f, 0x455470FF, 255);
}

// Pre-render fallback covers using the iconic bold red-orange Dreamcast swirl
static void build_fallback_covers()
{
    auto make_fb = [](Sprite &sp, bool is_bios) {
        constexpr int S = CASE_TEX;
        sp.w = sp.h = S;
        sp.px.resize((size_t)S * S);
        for (int y = 0; y < S; y++)
        {
            const float fy = (float)y / (float)S;
            for (int x = 0; x < S; x++)
            {
                const float dx = ((float)x - S * 0.56f) / (S * 0.52f);
                const float dy = ((float)y - S * 0.46f) / (S * 0.52f);
                const float g = clamp01(1.0f - (dx * dx + dy * dy) * 0.50f);
                if (is_bios)
                {
                    int r = (int)(16 + g * 24);
                    int gr = (int)(30 + g * 44);
                    int b = (int)(62 + g * 78);
                    sp.px[(size_t)y * S + x] = make_rgba(r, gr, b, 255);
                }
                else
                {
                    // Clean classic Dreamcast pearl-white case look so the red-orange swirl pops
                    int v = (int)(226 + g * 24 - fy * 14);
                    sp.px[(size_t)y * S + x] = make_rgba(v, v + 2, v + 6, 255);
                }
            }
        }
        // Subtle accent stripe along bottom
        sp_rect(sp, 0, S - 24, S, 24, is_bios ? 0x0C1830FF : 0x17243EFF, 230);
        sp_rect(sp, 0, S - 26, S, 2, is_bios ? COL_CYAN : COL_SWIRL, 255);
        // Classic Dreamcast bold swirl
        sp_swirl(sp, S * 0.57f, S * 0.44f, S * 0.27f, 6.2f, is_bios ? COL_CYAN : COL_SWIRL, 255);
    };
    make_fb(s_fallback_game, false);
    make_fb(s_fallback_bios, true);
}

static void ensure_assets()
{
    if (s_assets_ready) return;
    s_assets_ready = true;
    s_fb.resize((size_t)FW * FH);

    cover_decode_png_rgba(dc_spine_png, (int)sizeof(dc_spine_png), CASE_TEX, CASE_TEX,
                          s_spine.px, &s_spine.w, &s_spine.h);

    s_bg_cache.resize((size_t)FW * FH);
    for (int y = 0; y < FH; y++)
    {
        const float fy = (float)y / (float)FH;
        const float floor_shade = (y > 382) ? (float)(y - 382) / 158.0f : 0.0f;
        for (int x = 0; x < FW; x++)
        {
            const float dx = ((float)x - FW * 0.5f) / (FW * 0.42f);
            const float dy = ((float)y - FH * 0.43f) / (FH * 0.46f);
            const float d2 = dx * dx + dy * dy;
            float glow = d2 < 1.8f ? std::max(0.0f, 1.0f - d2 * 0.55f) : 0.0f;
            glow *= glow;
            int r = (int)(11 + glow * 18 - floor_shade * 4 + fy * 3);
            int g = (int)(19 + glow * 30 - floor_shade * 7 + fy * 4);
            int b = (int)(36 + glow * 54 - floor_shade * 12 + fy * 8);
            s_bg_cache[(size_t)y * FW + x] = make_rgba(r, g, b, 255);
        }
    }
    for (int x = 60; x < FW - 60; x++)
    {
        const float edge = 1.0f - std::fabs(((float)x - FW * 0.5f) / (FW * 0.44f));
        const int a = (int)(clamp01(edge) * 72.0f);
        s_bg_cache[(size_t)382 * FW + x] = blend_pixel(s_bg_cache[(size_t)382 * FW + x], COL_CYAN, a);
    }

    build_dreamcast_sprites();
    build_fallback_covers();
}

// Heuristic: detects covers that already have a retail Dreamcast spine bar printed on the left edge
static bool art_has_builtin_spine(const uint32_t *art, int aw, int ah)
{
    if (!art || aw < 60 || ah < 60) return false;
    const int strip_w = std::max(4, aw / 11);
    int white_cnt = 0, black_cnt = 0, blue_cnt = 0, total = 0;
    for (int y = ah / 8; y < ah * 7 / 8; y += 3)
    {
        for (int x = 2; x < strip_w; x += 2)
        {
            const uint32_t c = art[(size_t)y * aw + x];
            const int r = (c >> 24) & 0xFF, g = (c >> 16) & 0xFF, b = (c >> 8) & 0xFF;
            if (r > 210 && g > 210 && b > 210) white_cnt++;
            else if (r < 38 && g < 38 && b < 38) black_cnt++;
            else if (b > 120 && b > r + 45 && b > g + 15) blue_cnt++;
            total++;
        }
    }
    if (total <= 0) return false;
    const int dom = std::max({ white_cnt, black_cnt, blue_cnt });
    if (dom * 100 < total * 72) return false;

    // Confirm the rest of the cover isn't the exact same flat color
    int right_same = 0, right_tot = 0;
    const bool is_w = (dom == white_cnt), is_k = (dom == black_cnt);
    for (int y = ah / 5; y < ah * 4 / 5; y += 6)
    {
        for (int x = aw / 3; x < aw * 4 / 5; x += 6)
        {
            const uint32_t c = art[(size_t)y * aw + x];
            const int r = (c >> 24) & 0xFF, g = (c >> 16) & 0xFF, b = (c >> 8) & 0xFF;
            if ((is_w && r > 210 && g > 210 && b > 210) ||
                (is_k && r < 38 && g < 38 && b < 38) ||
                (!is_w && !is_k && b > 120 && b > r + 45))
                right_same++;
            right_tot++;
        }
    }
    return right_tot > 0 && (right_same * 100 < right_tot * 45);
}

static uint64_t hash_art_key(const uint32_t *art, int aw, int ah, bool want_spine)
{
    uint64_t h = (uint64_t)(uintptr_t)art ^ ((uint64_t)aw << 32) ^ ((uint64_t)ah << 16) ^ (want_spine ? 0x9E3779B97F4A7C15ULL : 0ULL);
    const int step = std::max(1, (aw * ah) / 16);
    for (int i = 0; i < aw * ah; i += step)
        h = (h * 1315423911ULL) ^ art[i];
    return h ? h : 1;
}

static const CaseCacheEntry &get_composited_case(const uint32_t *art, int aw, int ah, bool want_spine, bool is_fallback)
{
    const uint64_t key = hash_art_key(art, aw, ah, want_spine);
    int lru = 0;
    for (int i = 0; i < 12; i++)
    {
        if (s_case_cache[i].key == key)
        {
            s_case_cache[i].age = ++s_cache_tick;
            return s_case_cache[i];
        }
        if (s_case_cache[i].age < s_case_cache[lru].age)
            lru = i;
    }

    CaseCacheEntry &e = s_case_cache[lru];
    e.key = key;
    e.age = ++s_cache_tick;
    e.aspect = std::max(0.84f, std::min(1.06f, (float)aw / (float)std::max(1, ah)));
    e.cols.resize((size_t)CASE_TEX * CASE_TEX);

    const bool apply_spine = want_spine && !s_spine.px.empty() && s_spine.w == CASE_TEX;

    // Center-crop / cover-fit art into CASE_TEX x CASE_TEX and store transposed (column-major)
    for (int x = 0; x < CASE_TEX; x++)
    {
        uint32_t *col = e.cols.data() + (size_t)x * CASE_TEX;
        const int u = std::min(aw - 1, (x * aw) / CASE_TEX);
        const bool bx = (x < 2 || x >= CASE_TEX - 2);
        for (int y = 0; y < CASE_TEX; y++)
        {
            const int v = std::min(ah - 1, (y * ah) / CASE_TEX);
            uint32_t c = art[(size_t)v * aw + u] | 0xFFu;

            if (apply_spine)
            {
                const uint32_t sp = s_spine.px[(size_t)y * CASE_TEX + x];
                const int sa = (int)(sp & 0xFF);
                if (sa > 0) c = blend_pixel(c, sp, sa);
            }
            if (bx || y < 2 || y >= CASE_TEX - 2)
                c = blend_pixel(c, 0xDCE6F5FF, 128);
            else if (x + y > 36 && x + y < 60)
                c = blend_pixel(c, 0xFFFFFFFF, 18);

            col[y] = c;
        }
    }
    return e;
}

static void fill_rect(uint32_t *fb, int x, int y, int w, int h, uint32_t col, int alpha = 255)
{
    const int x0 = std::max(0, x), y0 = std::max(0, y);
    const int x1 = std::min(FW, x + w), y1 = std::min(FH, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    if (alpha >= 255)
    {
        for (int yy = y0; yy < y1; yy++)
        {
            uint32_t *row = fb + (size_t)yy * FW;
            for (int xx = x0; xx < x1; xx++) row[xx] = col;
        }
    }
    else
    {
        for (int yy = y0; yy < y1; yy++)
        {
            uint32_t *row = fb + (size_t)yy * FW;
            for (int xx = x0; xx < x1; xx++) row[xx] = blend_pixel(row[xx], col, alpha);
        }
    }
}

static void draw_border(uint32_t *fb, int x, int y, int w, int h, int t, uint32_t col)
{
    fill_rect(fb, x, y, w, t, col);
    fill_rect(fb, x, y + h - t, w, t, col);
    fill_rect(fb, x, y, t, h, col);
    fill_rect(fb, x + w - t, y, t, h, col);
}

// Zero-overhead direct text draw on the 960x540 framebuffer
static void draw_text(uint32_t *fb, int x, int y, int max_w, const char *s, uint32_t col, bool center = false)
{
    if (!s || !*s || max_w <= 4 || y < 0 || y > FH - 28) return;
    int dx = x;
    if (center)
    {
        const int tw = (int)wiiu_ui_text_width(s);
        if (tw < max_w) dx = x + (max_w - tw) / 2;
    }
    const int lim = std::min(FW - 4, x + max_w);
    if (dx < lim)
        wiiu_ui_text_px(fb, (uint32_t)dx, (uint32_t)y, (uint32_t)lim, s, col);
}

static void draw_battery(uint32_t *fb, int x, int y, int level)
{
    if (level < 0) return;
    draw_border(fb, x, y + 3, 28, 15, 2, COL_FG);
    fill_rect(fb, x + 28, y + 7, 3, 7, COL_FG);
    if (level == 0)
    {
        fill_rect(fb, x + 4, y + 7, 20, 7, COL_CYAN);
        return;
    }
    const int bars = std::min(6, std::max(1, level));
    const int fw = (20 * bars) / 6;
    const uint32_t bc = bars <= 1 ? COL_RED : (bars <= 2 ? COL_ORANGE : COL_GREEN);
    fill_rect(fb, x + 4, y + 7, fw, 7, bc);
}

static void draw_top_and_bottom_bars(uint32_t *fb, const CarouselState *st, const char *footer_left, const char *footer_right)
{
    // Top bar (44px)
    fill_rect(fb, 0, 0, FW, 44, COL_BAR);
    fill_rect(fb, 0, 43, FW, 2, COL_BORDER);
    fill_rect(fb, 14, 9, 4, 26, COL_ORANGE);
    draw_text(fb, 26, 9, 170, "nullDC for Wii U", COL_HILITE);

    if (st->version_str && *st->version_str)
    {
        fill_rect(fb, 202, 9, 128, 26, COL_CARD);
        draw_border(fb, 202, 9, 128, 26, 1, COL_BORDER);
        draw_text(fb, 204, 10, 124, st->version_str, COL_ORANGE, true);
    }

    const uint32_t upd_bg = st->has_update_badge ? COL_ORANGE_DK : COL_CARD;
    const uint32_t upd_bd = st->has_update_badge ? COL_ORANGE : COL_BORDER;
    fill_rect(fb, 340, 9, 196, 26, upd_bg);
    draw_border(fb, 340, 9, 196, 26, 1, upd_bd);
    draw_text(fb, 344, 10, 188, st->has_update_badge ? "+ Update / News!" : "+ Cheats / Updates",
              st->has_update_badge ? COL_HILITE : COL_FG, true);

    fill_rect(fb, 546, 9, 98, 26, COL_CARD);
    draw_border(fb, 546, 9, 98, 26, 1, COL_CYAN);
    draw_text(fb, 548, 10, 94, "Carousel", COL_CYAN, true);

    const uint32_t bios_col = st->bios_ok ? COL_GREEN : COL_RED;
    fill_rect(fb, 676, 9, 126, 26, COL_CARD);
    draw_border(fb, 676, 9, 126, 26, 1, bios_col);
    draw_text(fb, 678, 10, 122, st->bios_ok ? "BIOS: Ready" : "BIOS: Missing", bios_col, true);

    draw_battery(fb, 814, 11, st->battery);
    if (st->clock_str && *st->clock_str)
        draw_text(fb, 858, 9, 92, st->clock_str, COL_FG);

    // Footer bar (38px)
    fill_rect(fb, 0, FH - 38, FW, 38, COL_BAR);
    fill_rect(fb, 0, FH - 38, FW, 2, COL_BORDER);
    if (footer_left && *footer_left)
        draw_text(fb, 16, FH - 31, FW - 130, footer_left, COL_DIM);
    if (footer_right && *footer_right)
        draw_text(fb, FW - 110, FH - 31, 96, footer_right, COL_FG, true);
}

// Fast alpha-blended sprite blit (supports scaling for lid closing)
static void blit_sprite(uint32_t *fb, const Sprite &sp, int dx, int dy, int dw, int dh, int alpha = 255)
{
    if (sp.px.empty() || dw <= 0 || dh <= 0 || alpha <= 2) return;
    const int x0 = std::max(0, dx), y0 = std::max(0, dy);
    const int x1 = std::min(FW, dx + dw), y1 = std::min(FH, dy + dh);
    if (x0 >= x1 || y0 >= y1) return;

    const int32_t du = (sp.w << 16) / dw;
    const int32_t dv = (sp.h << 16) / dh;
    int32_t v_fp = (y0 - dy) * dv;
    for (int y = y0; y < y1; y++, v_fp += dv)
    {
        const uint32_t *srow = sp.px.data() + (size_t)(v_fp >> 16) * sp.w;
        uint32_t *drow = fb + (size_t)y * FW;
        int32_t u_fp = (x0 - dx) * du;
        for (int x = x0; x < x1; x++, u_fp += du)
        {
            const uint32_t c = srow[u_fp >> 16];
            const int sa = (int)(c & 0xFF);
            if (sa == 0) continue;
            const int fa = (alpha >= 255) ? sa : ((sa * alpha) >> 8);
            if (fa >= 252) drow[x] = c | 0xFFu;
            else if (fa > 2) drow[x] = blend_pixel(drow[x], c, fa);
        }
    }
}

// Ultra-fast perspective Y-rotated quad using column-major cached case texture
static void draw_case_3d(uint32_t *fb,
                         const CaseCacheEntry &tile,
                         float cx3d, float cy3d, float cz3d,
                         float half_w, float half_h, float yaw,
                         int shade255, int alpha, bool draw_reflection)
{
    if (alpha <= 2) return;
    constexpr float FOCAL = 700.0f;
    const float cy = std::cos(yaw), sy = std::sin(yaw);

    const float lx = -half_w * cy + cx3d;
    const float lz =  half_w * sy + cz3d;
    const float rx =  half_w * cy + cx3d;
    const float rz = -half_w * sy + cz3d;
    if (lz < 0.25f || rz < 0.25f) return;

    float sx0 = FW * 0.5f + FOCAL * lx / lz;
    float sx1 = FW * 0.5f + FOCAL * rx / rz;
    float inv_z0 = 1.0f / lz, inv_z1 = 1.0f / rz;
    float u0_z = 0.0f, u1_z = inv_z1;
    bool flipped = false;
    if (sx1 < sx0)
    {
        std::swap(sx0, sx1);
        std::swap(inv_z0, inv_z1);
        std::swap(u0_z, u1_z);
        flipped = true;
    }
    const float span_x = sx1 - sx0;
    if (span_x < 2.0f) return;

    // 3D jewel-case thickness edge
    if (!flipped && std::fabs(yaw) > 0.08f)
    {
        const int thick = (int)std::max(2.0f, std::fabs(sy) * 11.0f * inv_z0 * 2.0f);
        const float edge_x = (yaw > 0.0f) ? sx0 - thick : sx1;
        const float edge_iz = (yaw > 0.0f) ? inv_z0 : inv_z1;
        const int etop = (int)(FH * 0.435f - FOCAL * (cy3d + half_h) * edge_iz);
        const int ebot = (int)(FH * 0.435f - FOCAL * (cy3d - half_h) * edge_iz);
        fill_rect(fb, (int)edge_x, etop, thick, ebot - etop, shade_fast(0x2A3850FF, (uint32_t)shade255), alpha);
    }

    const int ix0 = std::max(0, (int)std::floor(sx0));
    const int ix1 = std::min(FW - 1, (int)std::ceil(sx1));
    const float inv_span = 1.0f / span_x;
    const bool opaque = (alpha >= 252);
    const bool unshaded = (shade255 >= 252);
    const uint32_t m255 = (uint32_t)std::max(0, std::min(255, shade255));

    for (int sx = ix0; sx <= ix1; sx++)
    {
        const float t = clamp01(((float)sx - sx0) * inv_span);
        const float inv_z = inv_z0 + (inv_z1 - inv_z0) * t;
        const float u_f = clamp01((u0_z + (u1_z - u0_z) * t) / inv_z);

        const float yf_top = FH * 0.435f - FOCAL * (cy3d + half_h) * inv_z;
        const float yf_bot = FH * 0.435f - FOCAL * (cy3d - half_h) * inv_z;
        const float col_h = yf_bot - yf_top;
        if (col_h < 2.0f) continue;

        const int iy0 = std::max(44, (int)std::floor(yf_top));
        const int iy1 = std::min(FH - 39, (int)std::ceil(yf_bot));
        if (iy0 > iy1) continue;

        const int u_px = std::min(CASE_TEX - 1, (int)(u_f * CASE_TEX));
        const uint32_t *col = tile.cols.data() + (size_t)u_px * CASE_TEX;

        const int32_t dv_fp = (int32_t)(((float)CASE_TEX / col_h) * 65536.0f);
        int32_t v_fp = (int32_t)(((float)(iy0 - yf_top) / col_h) * (float)CASE_TEX * 65536.0f);
        uint32_t *dst = fb + (size_t)iy0 * FW + sx;

        if (opaque && unshaded)
        {
            for (int sy = iy0; sy <= iy1; sy++)
            {
                const int idx = v_fp >> 16;
                *dst = col[idx < 0 ? 0 : (idx >= CASE_TEX ? CASE_TEX - 1 : idx)];
                dst += FW;
                v_fp += dv_fp;
            }
        }
        else if (opaque)
        {
            for (int sy = iy0; sy <= iy1; sy++)
            {
                const int idx = v_fp >> 16;
                *dst = shade_fast(col[idx < 0 ? 0 : (idx >= CASE_TEX ? CASE_TEX - 1 : idx)], m255);
                dst += FW;
                v_fp += dv_fp;
            }
        }
        else
        {
            for (int sy = iy0; sy <= iy1; sy++)
            {
                const int idx = v_fp >> 16;
                uint32_t c = col[idx < 0 ? 0 : (idx >= CASE_TEX ? CASE_TEX - 1 : idx)];
                if (!unshaded) c = shade_fast(c, m255);
                *dst = blend_pixel(*dst, c, alpha);
                dst += FW;
                v_fp += dv_fp;
            }
        }

        if (draw_reflection)
        {
            const int refl_h = std::min(38, (int)(col_h * 0.20f));
            const int r_start = (int)std::ceil(yf_bot) + 2;
            const int r_end = std::min(FH - 40, r_start + refl_h);
            int32_t rv_fp = (CASE_TEX - 1) << 16;
            uint32_t *rdst = fb + (size_t)r_start * FW + sx;
            for (int sy = r_start; sy < r_end; sy++)
            {
                const int ra = ((r_end - sy) * 64 / std::max(1, refl_h)) * alpha >> 8;
                const int idx = rv_fp >> 16;
                if (ra > 2 && idx >= 0 && idx < CASE_TEX)
                {
                    uint32_t c = unshaded ? col[idx] : shade_fast(col[idx], m255);
                    *rdst = blend_pixel(*rdst, c, ra);
                }
                rdst += FW;
                rv_fp -= dv_fp;
            }
        }
    }
}

// Pre-builds the current game's GD-ROM disc sprite once before the launch animation
static void build_disc_sprite(Sprite &sp, const uint32_t *art, int aw, int ah)
{
    constexpr int DS = 192;
    sp.w = sp.h = DS;
    sp.px.assign((size_t)DS * DS, 0);
    const float half = DS * 0.5f;
    const float inv_r = 1.0f / (half - 2.0f);

    for (int y = 0; y < DS; y++)
    {
        const float dy = (y + 0.5f) - half;
        for (int x = 0; x < DS; x++)
        {
            const float dx = (x + 0.5f) - half;
            const float rn = std::sqrt(dx * dx + dy * dy) * inv_r;
            if (rn > 1.01f || rn < 0.145f) continue;

            const float edge = clamp01((1.01f - rn) * half) * clamp01((rn - 0.145f) * half);
            uint32_t c = 0xECEFF4FF;
            int a = 255;
            if (rn < 0.28f)
            {
                c = (rn > 0.255f) ? 0x9AA8BEFF : 0xD2DCEA88;
                a = (rn > 0.255f) ? 255 : 135;
            }
            else if (rn > 0.955f)
            {
                c = 0xC4CEDDFF;
            }
            else if (art && aw > 0 && ah > 0)
            {
                const int u = std::min(aw - 1, std::max(0, (int)((dx * inv_r * 0.5f + 0.5f) * aw)));
                const int v = std::min(ah - 1, std::max(0, (int)((dy * inv_r * 0.5f + 0.5f) * ah)));
                c = art[(size_t)v * aw + u];
                const float sheen = std::fabs(dx * 0.6f + dy * 0.8f) * inv_r;
                if (sheen < 0.16f)
                    c = blend_pixel(c, 0xFFFFFFFF, (int)((0.16f - sheen) * 240.0f));
            }
            const int fa = (int)(a * edge);
            if (fa > 0) sp.px[(size_t)y * DS + x] = (c & 0xFFFFFF00u) | (uint32_t)fa;
        }
    }
}

// Fast fixed-point rotated blit for the pre-built GD-ROM disc (zero sqrt/sin per pixel)
static void blit_disc_rotated(uint32_t *fb, const Sprite &disc, float cx, float cy, float rad, float spin_rad)
{
    if (disc.px.empty() || rad < 4.0f) return;
    const int x0 = std::max(0, (int)std::floor(cx - rad));
    const int x1 = std::min(FW - 1, (int)std::ceil(cx + rad));
    const int y0 = std::max(0, (int)std::floor(cy - rad));
    const int y1 = std::min(FH - 1, (int)std::ceil(cy + rad));

    const float scale = (float)(disc.w * 0.5f) / rad;
    const float cs = std::cos(spin_rad) * scale;
    const float sn = std::sin(spin_rad) * scale;
    const int32_t dux = (int32_t)(cs * 65536.0f);
    const int32_t dvx = (int32_t)(sn * 65536.0f);
    const float half = disc.w * 0.5f;

    for (int y = y0; y <= y1; y++)
    {
        const float dy = (float)y - cy;
        const float dx0 = (float)x0 - cx;
        int32_t u_fp = (int32_t)((half + dx0 * cs - dy * sn) * 65536.0f);
        int32_t v_fp = (int32_t)((half + dx0 * sn + dy * cs) * 65536.0f);
        uint32_t *row = fb + (size_t)y * FW;

        for (int x = x0; x <= x1; x++)
        {
            const int u = u_fp >> 16;
            const int v = v_fp >> 16;
            if ((unsigned)u < (unsigned)disc.w && (unsigned)v < (unsigned)disc.h)
            {
                const uint32_t c = disc.px[(size_t)v * disc.w + u];
                const int a = (int)(c & 0xFF);
                if (a >= 250) row[x] = c | 0xFFu;
                else if (a > 2) row[x] = blend_pixel(row[x], c, a);
            }
            u_fp += dux;
            v_fp += dvx;
        }
    }
}
} // namespace

void carousel_reset_anim(int sel)
{
    s_anim_pos = (float)sel;
    s_last_sel = sel;
    s_anim_init = true;
}

bool carousel_animating()
{
    return s_anim_init && std::fabs(s_anim_pos - (float)s_last_sel) > 0.008f;
}

void carousel_draw(const CarouselState *st)
{
    ensure_assets();
    uint32_t *fb = s_fb.data();
    std::memcpy(fb, s_bg_cache.data(), (size_t)FW * FH * 4);

    if (!st || st->count <= 0)
    {
        draw_top_and_bottom_bars(fb, st, "X: Options   Y: Help   +: Updates", "0 / 0");
        draw_text(fb, 80, 240, FW - 160, "No Dreamcast games found. Press X -> Games folder.", COL_FG, true);
        wiiu_gx2_show_ui(fb, FW, FH);
        return;
    }

    if (!s_anim_init || std::fabs((float)st->sel - s_anim_pos) > 6.5f)
        s_anim_pos = (float)st->sel;
    else
        s_anim_pos += ((float)st->sel - s_anim_pos) * 0.30f;

    if (std::fabs((float)st->sel - s_anim_pos) < 0.008f)
        s_anim_pos = (float)st->sel;
    s_last_sel = st->sel;

    const int center_idx = (int)std::round(s_anim_pos);
    const int order[7] = { -3, 3, -2, 2, -1, 1, 0 };

    for (int k = 0; k < 7; k++)
    {
        const int idx = center_idx + order[k];
        if (idx < 0 || idx >= st->count) continue;
        const float rel = (float)idx - s_anim_pos;
        const float arel = std::fabs(rel);
        if (arel > 3.55f) continue;

        const CarouselGame &g = st->games[idx];
        const bool is_bios = (!g.path || !g.path[0]);

        const uint32_t *art = nullptr;
        int aw = 0, ah = 0;
        bool is_fb = false;
        if (!is_bios && cover_peek(g.path, &art, &aw, &ah))
        {
            is_fb = false;
        }
        else
        {
            const Sprite &fb_sp = is_bios ? s_fallback_bios : s_fallback_game;
            art = fb_sp.px.data();
            aw = fb_sp.w;
            ah = fb_sp.h;
            is_fb = true;
        }

        const CaseCacheEntry &tile = get_composited_case(art, aw, ah, st->case_frame && !is_bios, is_fb);

        const float sign = (rel < 0.0f) ? -1.0f : 1.0f;
        const float t_side = clamp01(arel);
        const float cx3d = (arel < 1.0f)
            ? rel * 0.72f
            : sign * (0.72f + (arel - 1.0f) * 0.42f);
        const float cz3d = 1.88f + t_side * 0.46f + std::max(0.0f, arel - 1.0f) * 0.24f;
        const float yaw  = -sign * (t_side * 0.70f + std::max(0.0f, arel - 1.0f) * 0.06f);

        const int shade = (int)(255.0f - std::min(148.0f, arel * 52.0f));
        const int alpha = (arel < 2.55f) ? 255 : (int)(255.0f * clamp01(1.0f - (arel - 2.55f)));

        const float half_h = 0.305f;
        const float half_w = half_h * (is_fb ? 1.0f : tile.aspect);
        draw_case_3d(fb, tile, cx3d, 0.04f, cz3d,
                     half_w, half_h, yaw,
                     shade, alpha, arel < 1.55f);
    }

    // Info plate below the hero case
    const CarouselGame &cur = st->games[st->sel];
    const bool is_bios = (!cur.path || !cur.path[0]);
    const int plate_w = 720, plate_h = 84;
    const int plate_x = (FW - plate_w) / 2, plate_y = 410;
    fill_rect(fb, plate_x, plate_y, plate_w, plate_h, COL_CARD, 232);
    draw_border(fb, plate_x, plate_y, plate_w, plate_h, 2, COL_BORDER);
    fill_rect(fb, plate_x, plate_y, 5, plate_h, COL_ORANGE);

    draw_text(fb, plate_x + 18, plate_y + 9, plate_w - 36,
              cur.name ? cur.name : "", COL_HILITE, true);

    int px = plate_x + 20;
    const int py = plate_y + 46;
    if (cur.ext && *cur.ext)
    {
        fill_rect(fb, px, py, 66, 26, COL_BAR);
        draw_border(fb, px, py, 66, 26, 1, COL_ORANGE);
        draw_text(fb, px + 2, py + 1, 62, cur.ext, COL_ORANGE, true);
        px += 76;
    }
    if (!is_bios && st->region_str && *st->region_str)
    {
        fill_rect(fb, px, py, 126, 26, COL_BAR);
        draw_border(fb, px, py, 126, 26, 1, COL_BORDER);
        draw_text(fb, px + 4, py + 1, 118, st->region_str, COL_FG, true);
        px += 136;
    }
    if (!is_bios && st->vga_str && *st->vga_str)
    {
        fill_rect(fb, px, py, 196, 26, COL_BAR);
        draw_border(fb, px, py, 196, 26, 1, COL_GREEN);
        draw_text(fb, px + 4, py + 1, 188, st->vga_str, COL_GREEN, true);
    }

    fill_rect(fb, plate_x + plate_w - 134, py - 2, 116, 30, COL_ORANGE);
    draw_text(fb, plate_x + plate_w - 132, py, 112, "Play (A)", COL_HILITE, true);

    char count_buf[24];
    std::snprintf(count_buf, sizeof(count_buf), "%d / %d", st->sel + 1, st->count);
    draw_top_and_bottom_bars(
        fb, st,
        "Left/Right: Browse   A: Play   Up: Per-Game   -: List   X: Options   Y: Help   +: Updates",
        count_buf);

    wiiu_gx2_show_ui(fb, FW, FH);
}

void carousel_play_launch_anim(const CarouselState *st, bool (*skip_pressed)())
{
    if (!st || st->count <= 0 || st->sel < 0 || st->sel >= st->count)
        return;
    ensure_assets();
    uint32_t *fb = s_fb.data();

    const CarouselGame &g = st->games[st->sel];
    const bool is_bios = (!g.path || !g.path[0]);
    const uint32_t *art = nullptr;
    int aw = 0, ah = 0;
    bool is_fb = false;
    if (!is_bios && cover_peek(g.path, &art, &aw, &ah))
    {
        is_fb = false;
    }
    else
    {
        const Sprite &fb_sp = s_fallback_game;
        art = fb_sp.px.data();
        aw = fb_sp.w;
        ah = fb_sp.h;
        is_fb = true;
    }

    const CaseCacheEntry &tile = get_composited_case(art, aw, ah, st->case_frame && !is_bios, is_fb);
    Sprite disc;
    build_disc_sprite(disc, art, aw, ah);

    constexpr int TOTAL_FRAMES = 184;  // ~3.05s at 60 FPS (+2s)
    float disc_spin = 0.0f;

    for (int f = 0; f < TOTAL_FRAMES && wiiu_app_running(); f++)
    {
        if (skip_pressed && skip_pressed())
            break;

        std::memcpy(fb, s_bg_cache.data(), (size_t)FW * FH * 4);
        const float t = (float)f / (float)TOTAL_FRAMES;

        const float p1 = ease_io(t / 0.30f);               // 0.00..0.30: case opens on hinge
        const float p2 = ease_io((t - 0.30f) / 0.28f);     // 0.30..0.58: disc leaves, Dreamcast slides in
        const float p3 = ease_io((t - 0.58f) / 0.30f);     // 0.58..0.88: disc seats, lid closes, LED lights
        const float p4 = ease_io((t - 0.88f) / 0.12f);     // 0.88..1.00: fade to boot

        const float case_shift_x = -p2 * 480.0f;
        const int case_alpha = (int)(255.0f * (1.0f - clamp01(p2 * 1.25f)));

        // 1) Open jewel case tray + swinging cover
        if (case_alpha > 4)
        {
            const int case_sz = 230;
            const int cx = (int)(FW * 0.5f + case_shift_x);
            const int cy = (int)(FH * 0.435f);
            blit_sprite(fb, s_tray, cx - case_sz / 2, cy - case_sz / 2, case_sz, case_sz, case_alpha);

            if (t < 0.30f)
                blit_disc_rotated(fb, disc, (float)cx, (float)cy, 92.0f, disc_spin);

            const float open_angle = p1 * 2.55f;
            const float hw = 0.305f;
            const float shift3d = case_shift_x / 372.0f;
            const float hinge_x = -hw + shift3d;
            const float door_cx = hinge_x + hw * std::cos(open_angle);
            const float door_cz = 1.88f - hw * std::sin(open_angle);
            draw_case_3d(fb, tile, door_cx, 0.04f, door_cz,
                         hw, 0.305f, -open_angle, 255, case_alpha, false);
        }

        // 2) Dreamcast console sliding in from the right
        if (p2 > 0.01f)
        {
            const int dc_sz = 256;
            const int dc_cx = (int)(FW * 0.5f + (1.0f - p2) * 440.0f);
            const int dc_cy = (int)(FH * 0.45f);
            const int dc_alpha = (int)(255.0f * clamp01(p2 * 1.4f));
            const float lid_closed = clamp01((p3 - 0.22f) / 0.62f);
            const float led_glow = clamp01((p3 - 0.78f) / 0.22f);

            blit_sprite(fb, s_dc_body, dc_cx - dc_sz / 2, dc_cy - dc_sz / 2, dc_sz, dc_sz, dc_alpha);

            // Disc flying into the drive bay
            if (t >= 0.30f && lid_closed < 0.94f)
            {
                const float bay_cy = (float)(dc_cy - 4);
                const float seat_t = clamp01(p2 * 0.85f + p3 * 0.65f);
                const float disc_x = FW * 0.5f + ((float)dc_cx - FW * 0.5f) * seat_t;
                const float arc_y = -std::sin(clamp01(p2) * PI_F) * 38.0f;
                const float disc_y = FH * 0.435f + (bay_cy - FH * 0.435f) * seat_t + arc_y;
                const float disc_r = 92.0f - 10.0f * seat_t;
                disc_spin += 0.20f + p3 * 0.38f;
                blit_disc_rotated(fb, disc, disc_x, disc_y, disc_r, disc_spin);
            }

            // Lid swinging shut from top hinge (192x192 centered on dc_cy - 4)
            if (lid_closed > 0.02f)
            {
                const int lw = 192;
                const int lh = std::max(4, (int)(192.0f * ease_io(lid_closed)));
                const int hinge_y = (dc_cy - 4) - 96;
                blit_sprite(fb, s_dc_lid, dc_cx - lw / 2, hinge_y, lw, lh, dc_alpha);
            }

            // Glowing orange-amber inverted triangular Power LED
            if (led_glow > 0.02f)
            {
                const int led_y = dc_cy + 93;
                fill_rect(fb, dc_cx - 15, led_y - 3, 30, 24, COL_ORANGE, (int)(led_glow * 72.0f));
                for (int dy = 0; dy < 18; dy++)
                {
                    const int hw = (18 - dy) * 8 / 18;
                    fill_rect(fb, dc_cx - hw, led_y + dy, hw * 2 + 1, 1, COL_ORANGE, (int)(led_glow * 255.0f));
                    if (dy >= 2 && dy <= 11 && hw > 2)
                        fill_rect(fb, dc_cx - (hw - 2), led_y + dy, (hw - 2) * 2 + 1, 1, 0xFFB83BFF, (int)(led_glow * 220.0f));
                }
            }
        }

        const char *phase_msg = (t < 0.32f) ? "Opening Dreamcast case..."
                              : (t < 0.66f) ? "Inserting GD-ROM disc..."
                                            : "Starting Dreamcast...";
        draw_text(fb, 80, FH - 96, FW - 160, g.name ? g.name : "", COL_HILITE, true);
        draw_text(fb, 80, FH - 66, FW - 160, phase_msg, COL_ORANGE, true);
        draw_text(fb, FW - 160, FH - 30, 146, "A / B: Skip", COL_DIM, true);

        if (p4 > 0.01f)
            fill_rect(fb, 0, 0, FW, FH, COL_BG, (int)(p4 * 235.0f));

        wiiu_gx2_show_ui(fb, FW, FH);
        wiiu_gx2_frame();
    }
}
