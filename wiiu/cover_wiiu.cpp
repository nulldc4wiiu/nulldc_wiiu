#include <coreinit/event.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <curl/curl.h>
#include <sys/stat.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_THREAD_LOCALS
#include "../third_party/stb/stb_image.h"
#include <libchdr/chd.h>
#include "cover_wiiu.h"
#include "dc_serial_db.h"

namespace
{
constexpr int BOX_W = 220;
constexpr int BOX_H = 220;
constexpr int MAX_PARALLEL = 4;
constexpr uint32_t NCOV_MAGIC_V1 = 0x4E434F56u;   // RGBA8888 legacy
constexpr uint32_t NCOV_MAGIC_V2 = 0x4E433536u;   // RGB565 compact (~94 KB)

struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
};

struct Entry {
    Image image;
    std::string text;
    std::string message;
    bool has_syn = false;
    bool done_art = false;
};

struct ReadyItem {
    std::string path;
    Image image;
    std::string synopsis;
    std::string error;
    bool has_image = false;
    bool has_syn = false;
};

struct TransferSlot {
    CURL *easy = nullptr;
    std::string path;
    std::string ncov_path;
    std::string serial;
    std::string db_box;
    std::vector<std::string> names_list;
    std::string data;
    std::string error;
    bool need_syn = false;
    int stage = 0;   // 0: dreamcast-covers JPG, 1: libretro exact/matched PNG, 2: libretro link hop
};

// Shared state between UI thread and persistent worker thread
OSMutex s_mtx;
OSEvent s_ev;
bool s_sync_inited = false;
bool s_worker_started = false;
OSThread s_thread;
alignas(16) uint8_t s_stack[256 * 1024];

std::atomic<bool> s_quit{false};
std::string s_dir;
std::string s_want;
bool s_want_need_syn = false;
std::vector<std::string> s_prefetch;
std::set<std::string> s_queued_or_active;
std::deque<std::pair<std::string, bool>> s_pending_jobs;   // (disc_path, need_syn)
std::deque<ReadyItem> s_ready_queue;

// UI-thread-only cache (pointers returned by cover_peek/cover_image stay valid between pumps)
std::map<std::string, Entry> s_cache;
bool s_fresh = false;

// Worker-thread-only caches
std::map<std::string, std::string> s_serial_cache;
std::vector<std::string> s_libretro_index;
bool s_libretro_index_tried = false;

static void ensure_sync()
{
    if (s_sync_inited) return;
    OSInitMutex(&s_mtx);
    OSInitEvent(&s_ev, FALSE, OS_EVENT_MODE_AUTO);
    s_sync_inited = true;
}

static size_t curl_append(char *p, size_t s, size_t n, void *out)
{
    auto *buf = static_cast<std::string *>(out);
    if (s_quit || buf->size() + s * n > 4 * 1024 * 1024)
        return 0;
    buf->append(p, s * n);
    return s * n;
}

static bool is_generic_disc_name(const std::string &s)
{
    std::string lo;
    for (char c : s)
        if (isalnum((unsigned char)c)) lo += (char)tolower((unsigned char)c);
    return lo == "disc" || lo == "disk" || lo == "game" || lo == "gdrom" ||
           lo == "disc1" || lo == "disc2" || lo == "disc3" || lo == "disc4" ||
           lo == "cd1" || lo == "cd2" || lo == "track01";
}

static std::vector<std::string> candidate_names(const std::string &path)
{
    std::vector<std::string> bases, out;
    const size_t slash = path.find_last_of('/');
    std::string file = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const size_t dot = file.find_last_of('.');
    std::string stem = (dot == std::string::npos) ? file : file.substr(0, dot);
    std::string folder;
    if (slash != std::string::npos && slash > 0)
    {
        const size_t pslash = path.find_last_of('/', slash - 1);
        folder = (pslash == std::string::npos) ? path.substr(0, slash) : path.substr(pslash + 1, slash - pslash - 1);
    }
    const bool generic_folder = folder.empty() || !strcasecmp(folder.c_str(), "nulldc") ||
                                !strcasecmp(folder.c_str(), "games") || !strcasecmp(folder.c_str(), "dreamcast") ||
                                !strcasecmp(folder.c_str(), "roms") || !strcasecmp(folder.c_str(), "external01");
    if (!generic_folder && is_generic_disc_name(stem))
    {
        bases.push_back(folder);
        bases.push_back(stem);
    }
    else
    {
        bases.push_back(stem);
        if (!generic_folder)
            bases.push_back(folder);
    }
    for (std::string b : bases)
    {
        for (char &ch : b)
            if (strchr("&*/:`<>?\\|\"", ch)) ch = '_';
        if (b.empty()) continue;
        out.push_back(b);
        const size_t disc = b.find(" (Disc ");
        if (disc != std::string::npos)
        {
            const size_t close = b.find(')', disc);
            if (close != std::string::npos)
            {
                b.erase(disc, close - disc + 1);
                out.push_back(b);
            }
        }
    }
    return out;
}

static std::vector<std::string> title_words(const std::string &name)
{
    const size_t cut = std::min(name.find('('), name.find('['));
    const std::string base = (cut == std::string::npos) ? name : name.substr(0, cut);
    std::vector<std::string> words, out;
    std::string cur;
    for (char ch : base)
    {
        if (isalnum((unsigned char)ch)) cur += (char)tolower((unsigned char)ch);
        else if (!cur.empty()) { words.push_back(cur); cur.clear(); }
    }
    if (!cur.empty()) words.push_back(cur);
    for (size_t i = 0; i < words.size(); i++)
    {
        std::string w = words[i];
        if (w == "the" && (i == 0 || i + 1 == words.size())) continue;
        if (w == "disc" || w == "disk")
        {
            if (i + 1 < words.size() && words[i + 1].size() == 1 && isdigit((unsigned char)words[i + 1][0])) i++;
            continue;
        }
        if (w == "ii") w = "2";
        else if (w == "iii") w = "3";
        else if (w == "iv") w = "4";
        out.push_back(w);
    }
    return out;
}

static std::string norm_title(const std::string &name)
{
    std::string t;
    for (const std::string &w : title_words(name)) t += w;
    return t;
}

static bool read_file(const std::string &path, std::string &data)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return false; }
    fseek(f, 0, SEEK_SET);
    data.resize((size_t)sz);
    const bool ok = fread(&data[0], 1, (size_t)sz, f) == (size_t)sz;
    fclose(f);
    if (!ok) data.clear();
    return ok;
}

static bool read_ncov(const std::string &path, Image &out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint32_t hdr[3] = {};
    if (fread(hdr, 4, 3, f) != 3 || hdr[1] == 0 || hdr[1] > 512 || hdr[2] == 0 || hdr[2] > 512)
    {
        fclose(f);
        return false;
    }
    const size_t n = (size_t)hdr[1] * hdr[2];
    out.w = (int)hdr[1];
    out.h = (int)hdr[2];
    if (hdr[0] == NCOV_MAGIC_V2)
    {
        std::vector<uint16_t> raw(n);
        const bool ok = fread(raw.data(), 2, n, f) == n;
        fclose(f);
        if (!ok) { out = Image(); return false; }
        out.px.resize(n);
        for (size_t i = 0; i < n; i++)
        {
            const uint32_t c = raw[i];
            uint32_t r = (c >> 11) & 31u; r = (r << 3) | (r >> 2);
            uint32_t g = (c >>  5) & 63u; g = (g << 2) | (g >> 4);
            uint32_t b =  c        & 31u; b = (b << 3) | (b >> 2);
            out.px[i] = (r << 24) | (g << 16) | (b << 8) | 0xFFu;
        }
        return true;
    }
    if (hdr[0] == NCOV_MAGIC_V1)
    {
        out.px.resize(n);
        const bool ok = fread(out.px.data(), 4, n, f) == n;
        fclose(f);
        if (!ok) { out = Image(); return false; }
        return true;
    }
    fclose(f);
    return false;
}

static void save_ncov_v2(const std::string &dir, const std::string &path, const Image &img)
{
    if (img.w <= 0 || img.h <= 0 || img.px.size() != (size_t)img.w * img.h)
        return;
    mkdir(dir.c_str(), 0777);
    const size_t n = img.px.size();
    std::vector<uint16_t> raw(n);
    for (size_t i = 0; i < n; i++)
    {
        const uint32_t c = img.px[i];
        const uint32_t r = (c >> 24) & 0xFFu;
        const uint32_t g = (c >> 16) & 0xFFu;
        const uint32_t b = (c >>  8) & 0xFFu;
        raw[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    const uint32_t hdr[3] = { NCOV_MAGIC_V2, (uint32_t)img.w, (uint32_t)img.h };
    const bool ok = fwrite(hdr, 4, 3, f) == 3 && fwrite(raw.data(), 2, n, f) == n;
    if (fclose(f) || !ok) { remove(tmp.c_str()); return; }
    remove(path.c_str());
    rename(tmp.c_str(), path.c_str());
}

static bool decode_image(const std::string &data, Image &out)
{
    int w = 0, h = 0, n = 0;
    if (data.size() < 16 ||
        !stbi_info_from_memory((const stbi_uc *)data.data(), (int)data.size(), &w, &h, &n) ||
        w <= 0 || h <= 0 || w > 2048 || h > 2048)
        return false;
    stbi_uc *src = stbi_load_from_memory((const stbi_uc *)data.data(), (int)data.size(), &w, &h, &n, 4);
    if (!src) return false;

    out.w = BOX_W;
    out.h = h * BOX_W / w;
    if (out.h > BOX_H)
    {
        out.h = BOX_H;
        out.w = w * BOX_H / h;
    }
    if (out.w < 1) out.w = 1;
    if (out.h < 1) out.h = 1;
    out.px.resize((size_t)out.w * out.h);
    for (int y = 0; y < out.h; y++)
    {
        const int sy = y * h / out.h;
        for (int x = 0; x < out.w; x++)
        {
            const stbi_uc *p = src + ((size_t)sy * w + (size_t)(x * w / out.w)) * 4;
            out.px[(size_t)y * out.w + x] =
                ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | 0xFFu;
        }
    }
    stbi_image_free(src);
    return true;
}

// ------------------------------------------------------------------
// Fast Product ID resolution: RAM DB first -> IP.BIN (GDI/CHD/CUE/CDI) fallback
// ------------------------------------------------------------------
static std::string normalize_serial(const char *raw, size_t n)
{
    std::string out;
    out.reserve(12);
    for (size_t i = 0; i < n && raw[i]; i++)
        if (isalnum((unsigned char)raw[i])) out += (char)toupper((unsigned char)raw[i]);
    return out.size() >= 4 ? out : "";
}

static std::string scan_katana_serial(const uint8_t *buf, size_t len)
{
    static const char magic[15] = { 'S','E','G','A',' ','S','E','G','A','K','A','T','A','N','A' };
    if (!buf || len < 0x50) return "";
    for (size_t i = 0; i + 0x50 <= len; i++)
        if (buf[i] == 'S' && memcmp(buf + i, magic, 15) == 0)
            return normalize_serial((const char *)(buf + i + 0x40), 10);
    return "";
}

static std::string extract_gdi_serial(const std::string &gdi_path)
{
    FILE *g = fopen(gdi_path.c_str(), "r");
    if (!g) return "";
    std::string folder = gdi_path.substr(0, gdi_path.find_last_of('/') + 1);
    char line[600];
    std::string best_file, fallback_file;
    unsigned best_ss = 2352, fb_ss = 2352;
    long best_off = 0, fb_off = 0;
    while (fgets(line, sizeof(line), g))
    {
        unsigned track = 0, lba = 0, ctrl = 0, ss = 2352;
        int used = 0;
        if (sscanf(line, "%u %u %u %u %n", &track, &lba, &ctrl, &ss, &used) != 4) continue;
        if (lba != 45000 && track != 1) continue;
        const char *f = line + used;
        const char *end = (*f == '"') ? strchr(++f, '"') : (f + strcspn(f, " \t\r\n"));
        if (!end || end <= f) continue;
        std::string fname(f, (size_t)(end - f));
        long off = strtol(end + (*end == '"'), nullptr, 10);
        if (lba == 45000) { best_file = fname; best_ss = ss; best_off = off; break; }
        else if (fallback_file.empty()) { fallback_file = fname; fb_ss = ss; fb_off = off; }
    }
    fclose(g);
    const std::string &use_f = !best_file.empty() ? best_file : fallback_file;
    if (use_f.empty()) return "";
    const unsigned use_ss = !best_file.empty() ? best_ss : fb_ss;
    const long use_off = !best_file.empty() ? best_off : fb_off;
    FILE *t = fopen((folder + use_f).c_str(), "rb");
    if (!t) return "";
    uint8_t hdr[0x80];
    const bool ok = !fseek(t, use_off + (use_ss == 2352 ? 16 : 0), SEEK_SET) &&
                    fread(hdr, 1, sizeof(hdr), t) >= 0x50;
    fclose(t);
    return ok ? scan_katana_serial(hdr, sizeof(hdr)) : "";
}

static std::string extract_chd_serial(const std::string &chd_path)
{
    chd_file *chd = nullptr;
    if (chd_open(chd_path.c_str(), CHD_OPEN_READ, nullptr, &chd) != CHDERR_NONE || !chd)
        return "";
    const chd_header *hdr = chd_get_header(chd);
    if (!hdr || hdr->hunkbytes == 0 || hdr->unitbytes == 0 || hdr->hunkbytes > 256 * 1024)
    {
        chd_close(chd);
        return "";
    }
    std::vector<uint32_t> cand_frames;
    uint32_t cur_frame = 0;
    char meta[512];
    for (uint32_t idx = 0; idx < 99; idx++)
    {
        uint32_t rlen = 0, rtag = 0;
        uint8_t rflags = 0;
        if (chd_get_metadata(chd, 0, idx, meta, sizeof(meta) - 1, &rlen, &rtag, &rflags) != CHDERR_NONE)
            break;
        meta[std::min<uint32_t>(rlen, (uint32_t)(sizeof(meta) - 1))] = 0;
        int track = 0, frames = 0, pad = 0, pregap = 0;
        char type[32] = "", sub[32] = "";
        if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PAD:%d PREGAP:%d",
                   &track, type, sub, &frames, &pad, &pregap) >= 4)
        {
            if (strstr(type, "AUDIO") == nullptr)
            {
                if (track == 3) cand_frames.insert(cand_frames.begin(), cur_frame + (uint32_t)std::max(0, pregap));
                else cand_frames.push_back(cur_frame + (uint32_t)std::max(0, pregap));
            }
            cur_frame += ((uint32_t)std::max(0, frames) + 3u) & ~3u;
        }
    }
    if (cand_frames.empty()) cand_frames.push_back(0);
    std::vector<uint8_t> hbuf(hdr->hunkbytes);
    std::string found;
    const uint32_t units_per_hunk = std::max<uint32_t>(1, hdr->hunkbytes / hdr->unitbytes);
    for (uint32_t fr : cand_frames)
    {
        const uint32_t h0 = fr / units_per_hunk;
        for (uint32_t dh = 0; dh < 2 && (h0 + dh) < hdr->hunkcount; dh++)
        {
            if (chd_read(chd, h0 + dh, hbuf.data()) == CHDERR_NONE)
            {
                found = scan_katana_serial(hbuf.data(), hbuf.size());
                if (!found.empty()) break;
            }
        }
        if (!found.empty()) break;
    }
    chd_close(chd);
    return found;
}

static std::string extract_raw_serial(const std::string &path)
{
    std::string target = path;
    const size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && strcasecmp(path.c_str() + dot, ".cue") == 0)
    {
        FILE *cf = fopen(path.c_str(), "r");
        if (!cf) return "";
        std::string folder = path.substr(0, path.find_last_of('/') + 1);
        char line[512];
        std::vector<std::string> bins;
        while (fgets(line, sizeof(line), cf))
        {
            if (const char *p = strstr(line, "FILE"))
            {
                const char *q1 = strchr(p, '"');
                const char *q2 = q1 ? strchr(q1 + 1, '"') : nullptr;
                if (q1 && q2 && q2 > q1 + 1)
                    bins.emplace_back(folder + std::string(q1 + 1, (size_t)(q2 - q1 - 1)));
            }
        }
        fclose(cf);
        if (bins.size() >= 3) target = bins[2];
        else if (!bins.empty()) target = bins[0];
        else return "";
    }
    FILE *f = fopen(target.c_str(), "rb");
    if (!f) return "";
    std::vector<uint8_t> buf(32 * 1024);
    std::string found;
    for (int chunk = 0; chunk < 8; chunk++)
    {
        const size_t n = fread(buf.data(), 1, buf.size(), f);
        if (n < 0x50) break;
        found = scan_katana_serial(buf.data(), n);
        if (!found.empty()) break;
    }
    fclose(f);
    return found;
}

static std::string extract_disc_serial(const std::string &path)
{
    if (path.empty()) return "";
    auto it = s_serial_cache.find(path);
    if (it != s_serial_cache.end()) return it->second;
    std::string ser;
    const size_t dot = path.find_last_of('.');
    if (dot != std::string::npos)
    {
        const char *ext = path.c_str() + dot;
        if (!strcasecmp(ext, ".gdi")) ser = extract_gdi_serial(path);
        else if (!strcasecmp(ext, ".chd")) ser = extract_chd_serial(path);
        else ser = extract_raw_serial(path);
    }
    s_serial_cache[path] = ser;
    return ser;
}

static const char *lookup_serial_exact(const std::string &key)
{
    const DcSerialEntry *begin = DC_SERIAL_DB;
    const DcSerialEntry *end = DC_SERIAL_DB + DC_SERIAL_DB_COUNT;
    const DcSerialEntry *it = std::lower_bound(begin, end, key,
        [](const DcSerialEntry &e, const std::string &k) { return strcmp(e.serial, k.c_str()) < 0; });
    if (it != end && strcmp(it->serial, key.c_str()) == 0)
        return it->boxart;
    return nullptr;
}

static const char *lookup_serial_boxart(const std::string &serial)
{
    if (serial.empty()) return nullptr;
    if (const char *hit = lookup_serial_exact(serial)) return hit;
    if (serial.size() > 6)
        if (const char *hit = lookup_serial_exact(serial.substr(0, serial.size() - 2)))
            return hit;
    return nullptr;
}

static bool starts_with_safe(const std::string &big, const std::string &small)
{
    if (small.size() < 5 || big.size() <= small.size()) return false;
    if (big.compare(0, small.size(), small) != 0) return false;
    const char next = big[small.size()];
    return !(next >= '2' && next <= '9');
}

// Fast RAM lookup from filename/folder -> (Product ID, Redump boxart) before touching CHD/GDI
static bool lookup_ram_db_by_names(const std::vector<std::string> &cands, std::string &out_serial, std::string &out_box)
{
    static std::map<std::string, std::vector<size_t>> exact_idx;
    static std::vector<std::string> norm_all;
    if (exact_idx.empty())
    {
        norm_all.resize(DC_SERIAL_DB_COUNT);
        for (size_t i = 0; i < DC_SERIAL_DB_COUNT; i++)
        {
            norm_all[i] = norm_title(DC_SERIAL_DB[i].boxart);
            exact_idx[norm_all[i]].push_back(i);
        }
    }
    for (const std::string &name : cands)
    {
        const std::string wt = norm_title(name);
        if (wt.size() < 3) continue;
        const size_t open = name.find('(');
        const size_t close = (open == std::string::npos) ? std::string::npos : name.find(')', open);
        const std::string reg = (open != std::string::npos && close != std::string::npos)
            ? name.substr(open, close - open + 1) : "";

        auto score_entry = [&](size_t idx, int base) -> int {
            const char *b = DC_SERIAL_DB[idx].boxart;
            return base + (!reg.empty() && strstr(b, reg.c_str()) ? 4000 : 0) +
                   (strstr(b, "(USA") ? 2000 : 0) + 1000 - (int)std::min<size_t>(strlen(b), 999);
        };

        auto it = exact_idx.find(wt);
        if (it != exact_idx.end())
        {
            size_t best_i = it->second[0];
            int best_sc = -1;
            for (size_t idx : it->second)
            {
                const int sc = score_entry(idx, 30000);
                if (sc > best_sc) { best_sc = sc; best_i = idx; }
            }
            out_serial = DC_SERIAL_DB[best_i].serial;
            out_box = DC_SERIAL_DB[best_i].boxart;
            return true;
        }
    }

    // Prefix fallback in RAM DB (e.g. "Sonic Adventure" vs "Sonic Adventure - Limited Edition")
    for (const std::string &name : cands)
    {
        const std::string wt = norm_title(name);
        if (wt.size() < 5) continue;
        int best_sc = -1;
        size_t best_i = 0;
        for (size_t i = 0; i < DC_SERIAL_DB_COUNT; i++)
        {
            const std::string &nt = norm_all[i];
            if (starts_with_safe(nt, wt) || starts_with_safe(wt, nt))
            {
                const int diff = std::abs((int)nt.size() - (int)wt.size());
                const char *b = DC_SERIAL_DB[i].boxart;
                const int sc = 20000 - std::min(diff * 40, 8000) +
                               (strstr(b, "(USA") ? 2000 : 0) + 1000 - (int)std::min<size_t>(strlen(b), 999);
                if (sc > best_sc) { best_sc = sc; best_i = i; }
            }
        }
        if (best_sc >= 0)
        {
            out_serial = DC_SERIAL_DB[best_i].serial;
            out_box = DC_SERIAL_DB[best_i].boxart;
            return true;
        }
    }
    return false;
}

static std::string make_libretro_url(const std::string &box_name)
{
    char *esc = curl_easy_escape(nullptr, box_name.c_str(), 0);
    std::string url = std::string("https://raw.githubusercontent.com/libretro-thumbnails/Sega_-_Dreamcast/"
                                  "master/Named_Boxarts/") + (esc ? esc : "");
    if (esc) curl_free(esc);
    return url;
}

static CURL *setup_easy(const std::string &url, std::string *out_buf)
{
    CURL *c = curl_easy_init();
    if (!c) return nullptr;
    out_buf->clear();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "nullDC4WiiU");
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_append);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out_buf);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(c, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    return c;
}

static std::string fetch_wikipedia_synopsis(const std::string &title_raw)
{
    if (s_quit || title_raw.empty()) return "";
    const size_t cut = std::min(title_raw.find('('), title_raw.find('['));
    std::string clean = (cut == std::string::npos) ? title_raw : title_raw.substr(0, cut);
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.empty()) return "";
    for (char &c : clean) if (c == ' ') c = '_';
    char *esc = curl_easy_escape(nullptr, clean.c_str(), 0);
    if (!esc) return "";
    const std::string url = std::string("https://en.wikipedia.org/api/rest_v1/page/summary/") + esc;
    curl_free(esc);
    std::string body;
    CURL *c = setup_easy(url, &body);
    if (!c) return "";
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 6L);
    const CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK || body.empty()) return "";
    const size_t k = body.find("\"extract\":\"");
    if (k == std::string::npos) return "";
    std::string out;
    for (size_t i = k + 11; i < body.size() && out.size() < 420; i++)
    {
        if (body[i] == '\\' && i + 1 < body.size())
        {
            char nx = body[++i];
            if (nx == 'n') out += ' ';
            else if (nx == '"' || nx == '\\' || nx == '/') out += nx;
            continue;
        }
        if (body[i] == '"') break;
        out += body[i];
    }
    return out;
}

static void push_ready(ReadyItem &&item)
{
    OSLockMutex(&s_mtx);
    s_queued_or_active.erase(item.path);
    s_ready_queue.push_back(std::move(item));
    OSUnlockMutex(&s_mtx);
}

static bool launch_stage(CURLM *multi, TransferSlot *slot, int stage)
{
    std::string url;
    if (stage == 0)
    {
        if (slot->serial.empty()) return false;
        url = std::string("https://raw.githubusercontent.com/nulldc4wiiu/dreamcast-covers/main/covers/") +
              slot->serial + ".jpg";
    }
    else if (stage == 1)
    {
        std::string box = slot->db_box;
        if (box.empty() && !slot->names_list.empty())
            box = slot->names_list[0];
        if (box.empty()) return false;
        url = make_libretro_url(box + ".png");
    }
    else
    {
        return false;
    }

    slot->stage = stage;
    slot->data.clear();
    slot->easy = setup_easy(url, &slot->data);
    if (!slot->easy) return false;
    curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, slot);
    if (curl_multi_add_handle(multi, slot->easy) != CURLM_OK)
    {
        curl_easy_cleanup(slot->easy);
        slot->easy = nullptr;
        return false;
    }
    return true;
}

// Persistent worker thread: instant SD hits + up to 4 parallel HTTP downloads via curl_multi
static int worker_loop(int, void *)
{
    CURLM *multi = curl_multi_init();
    if (!multi) return 0;
#ifdef CURLMOPT_MAX_HOST_CONNECTIONS
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, (long)MAX_PARALLEL);
#endif
#ifdef CURLPIPE_MULTIPLEX
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
#endif

    std::vector<TransferSlot *> active;

    while (!s_quit)
    {
        // 1) Fill up to MAX_PARALLEL active transfer slots from pending queue
        while (!s_quit && (int)active.size() < MAX_PARALLEL)
        {
            std::string job_path, local_dir;
            bool need_syn = false;
            OSLockMutex(&s_mtx);
            if (!s_pending_jobs.empty())
            {
                job_path = s_pending_jobs.front().first;
                need_syn = s_pending_jobs.front().second;
                s_pending_jobs.pop_front();
                local_dir = s_dir;
            }
            OSUnlockMutex(&s_mtx);
            if (job_path.empty()) break;

            const std::vector<std::string> list = candidate_names(job_path);
            const std::string ncov_path = !list.empty() ? (local_dir + "/" + list[0] + ".ncov") : "";

            // Fast path A: Local SD cache (.ncov or user .jpg/.png)
            Image img;
            std::string raw;
            bool local_ok = false;
            bool from_ncov = false;
            if (!ncov_path.empty() && read_ncov(ncov_path, img))
            {
                local_ok = true;
                from_ncov = true;
            }
            else
            {
                for (const std::string &n : list)
                {
                    if (read_file(local_dir + "/" + n + ".jpg", raw) ||
                        read_file(local_dir + "/" + n + ".png", raw))
                    {
                        if (decode_image(raw, img)) { local_ok = true; break; }
                    }
                }
            }

            std::string serial, db_box;
            if (!local_ok)
            {
                // Fast path B: Resolve Product ID in RAM first (zero CHD/GDI I/O)
                if (!lookup_ram_db_by_names(list, serial, db_box))
                {
                    serial = extract_disc_serial(job_path);
                    if (const char *b = lookup_serial_boxart(serial))
                        db_box = b;
                }
                if (!serial.empty())
                {
                    if (read_ncov(local_dir + "/" + serial + ".ncov", img))
                    {
                        local_ok = true;
                        from_ncov = true;
                    }
                    else if (read_file(local_dir + "/" + serial + ".jpg", raw) ||
                             read_file(local_dir + "/" + serial + ".png", raw))
                    {
                        if (decode_image(raw, img)) local_ok = true;
                    }
                }
            }

            if (local_ok)
            {
                if (!from_ncov && !ncov_path.empty())
                    save_ncov_v2(local_dir, ncov_path, img);
                ReadyItem item;
                item.path = job_path;
                item.image = std::move(img);
                item.has_image = true;
                if (need_syn)
                {
                    item.synopsis = fetch_wikipedia_synopsis(!db_box.empty() ? db_box : (list.empty() ? "" : list[0]));
                    item.has_syn = true;
                }
                push_ready(std::move(item));
                continue;
            }

            // Launch parallel network transfer (stage 0: 15 KB JPEG pack -> stage 1: libretro PNG)
            auto *slot = new TransferSlot();
            slot->path = job_path;
            slot->ncov_path = ncov_path;
            slot->serial = serial;
            slot->db_box = db_box;
            slot->names_list = list;
            slot->need_syn = need_syn;

            if (launch_stage(multi, slot, 0) || launch_stage(multi, slot, 1))
            {
                active.push_back(slot);
            }
            else
            {
                ReadyItem item;
                item.path = job_path;
                item.error = "No cover available";
                if (need_syn)
                {
                    item.synopsis = fetch_wikipedia_synopsis(!list.empty() ? list[0] : "");
                    item.has_syn = true;
                }
                push_ready(std::move(item));
                delete slot;
            }
        }

        // 2) Sleep with 0% CPU when idle
        if (active.empty())
        {
            bool empty_q = false;
            OSLockMutex(&s_mtx);
            empty_q = s_pending_jobs.empty();
            OSUnlockMutex(&s_mtx);
            if (empty_q && !s_quit)
                OSWaitEvent(&s_ev);
            continue;
        }

        // 3) Drive all parallel downloads
        int running = 0;
        curl_multi_perform(multi, &running);

        int msgs = 0;
        while (CURLMsg *m = curl_multi_info_read(multi, &msgs))
        {
            if (m->msg != CURLMSG_DONE) continue;
            CURL *e = m->easy_handle;
            TransferSlot *slot = nullptr;
            curl_easy_getinfo(e, CURLINFO_PRIVATE, &slot);
            const CURLcode rc = m->data.result;
            long http = 0;
            curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &http);
            curl_multi_remove_handle(multi, e);
            curl_easy_cleanup(e);
            if (!slot) continue;
            slot->easy = nullptr;

            Image img;
            bool ok = false;
            if (rc == CURLE_OK && !slot->data.empty())
            {
                // Follow libretro symlink text files if stage == 1
                if (slot->stage == 1 && slot->data.size() < 300 && slot->data.size() > 4 &&
                    slot->data.compare(slot->data.size() - 4, 4, ".png") == 0)
                {
                    std::string target = slot->data;
                    while (!target.empty() && (target.back() == '\n' || target.back() == '\r'))
                        target.pop_back();
                    slot->stage = 2;
                    slot->data.clear();
                    slot->easy = setup_easy(make_libretro_url(target), &slot->data);
                    if (slot->easy)
                    {
                        curl_easy_setopt(slot->easy, CURLOPT_PRIVATE, slot);
                        if (curl_multi_add_handle(multi, slot->easy) == CURLM_OK)
                            continue;
                        curl_easy_cleanup(slot->easy);
                        slot->easy = nullptr;
                    }
                }
                else
                {
                    ok = decode_image(slot->data, img);
                }
            }

            if (!ok && slot->stage == 0 && !s_quit)
            {
                // Fast CDN pack didn't have this serial -> try direct libretro fallback
                if (launch_stage(multi, slot, 1))
                    continue;
            }

            std::string local_dir;
            OSLockMutex(&s_mtx);
            local_dir = s_dir;
            OSUnlockMutex(&s_mtx);

            ReadyItem item;
            item.path = slot->path;
            if (ok)
            {
                if (!slot->ncov_path.empty())
                    save_ncov_v2(local_dir, slot->ncov_path, img);
                item.image = std::move(img);
                item.has_image = true;
            }
            else
            {
                item.error = std::string("Cover unavailable (HTTP ") + std::to_string(http) + ")";
            }
            if (slot->need_syn && !s_quit)
            {
                item.synopsis = fetch_wikipedia_synopsis(!slot->db_box.empty() ? slot->db_box :
                                                         (slot->names_list.empty() ? "" : slot->names_list[0]));
                item.has_syn = true;
            }

            active.erase(std::remove(active.begin(), active.end(), slot), active.end());
            delete slot;
            push_ready(std::move(item));
        }

        if (running > 0 && !s_quit)
        {
            int numfds = 0;
            curl_multi_wait(multi, nullptr, 0, 40, &numfds);
        }
    }

    for (TransferSlot *slot : active)
    {
        if (slot->easy)
        {
            curl_multi_remove_handle(multi, slot->easy);
            curl_easy_cleanup(slot->easy);
        }
        delete slot;
    }
    curl_multi_cleanup(multi);
    return 0;
}

static void ensure_worker()
{
    ensure_sync();
    if (s_worker_started) return;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    s_quit = false;
    if (OSCreateThread(&s_thread, worker_loop, 0, nullptr,
                       s_stack + sizeof(s_stack), sizeof(s_stack),
                       18, OS_THREAD_ATTRIB_AFFINITY_CPU0))
    {
        s_worker_started = true;
        OSResumeThread(&s_thread);
    }
}

static void load_ncov_fast(const char *covers_dir, const char *disc_path)
{
    if (!covers_dir || !*covers_dir || !disc_path || !*disc_path) return;
    const std::string key(disc_path);
    auto it = s_cache.find(key);
    if (it != s_cache.end() && it->second.done_art) return;
    const std::vector<std::string> list = candidate_names(key);
    if (list.empty()) return;
    Image img;
    if (read_ncov(std::string(covers_dir) + "/" + list[0] + ".ncov", img))
    {
        Entry &e = s_cache[key];
        e.image = std::move(img);
        e.message.clear();
        e.done_art = true;
        s_fresh = true;
    }
}

static void enqueue_job(const std::string &path, bool need_syn, bool high_priority)
{
    if (path.empty()) return;
    auto it = s_cache.find(path);
    if (it != s_cache.end() && it->second.done_art && (!need_syn || it->second.has_syn))
        return;

    OSLockMutex(&s_mtx);
    if (s_queued_or_active.count(path))
    {
        // Promote existing queued item to front if user just selected it
        if (high_priority)
        {
            for (auto qit = s_pending_jobs.begin(); qit != s_pending_jobs.end(); ++qit)
            {
                if (qit->first == path)
                {
                    bool syn = qit->second || need_syn;
                    s_pending_jobs.erase(qit);
                    s_pending_jobs.emplace_front(path, syn);
                    break;
                }
            }
        }
        OSUnlockMutex(&s_mtx);
        return;
    }
    s_queued_or_active.insert(path);
    if (high_priority) s_pending_jobs.emplace_front(path, need_syn);
    else s_pending_jobs.emplace_back(path, need_syn);
    OSUnlockMutex(&s_mtx);
    OSSignalEvent(&s_ev);
}

static void pump()
{
    if (!s_sync_inited) return;
    std::deque<ReadyItem> batch;
    OSLockMutex(&s_mtx);
    batch.swap(s_ready_queue);
    OSUnlockMutex(&s_mtx);

    if (batch.empty()) return;

    for (ReadyItem &r : batch)
    {
        Entry &e = s_cache[r.path];
        if (r.has_image && !r.image.px.empty())
        {
            e.image = std::move(r.image);
            e.message.clear();
        }
        else if (e.image.px.empty())
        {
            e.message = r.error;
        }
        e.done_art = true;
        if (r.has_syn)
        {
            e.text = std::move(r.synopsis);
            e.has_syn = true;
        }
        s_fresh = true;
    }

    // Keep RAM bounded (~48 covers max = ~9 MB)
    if (s_cache.size() >= 56)
    {
        for (auto it = s_cache.begin(); it != s_cache.end() && s_cache.size() >= 40; )
        {
            const bool keep = (it->first == s_want) ||
                (std::find(s_prefetch.begin(), s_prefetch.end(), it->first) != s_prefetch.end());
            if (!keep) it = s_cache.erase(it);
            else ++it;
        }
    }
}
} // namespace

void cover_request(const char *covers_dir, const char *disc_path, bool need_synopsis)
{
    ensure_worker();
    OSLockMutex(&s_mtx);
    if (covers_dir && *covers_dir) s_dir = covers_dir;
    OSUnlockMutex(&s_mtx);

    s_want = (disc_path && *disc_path) ? disc_path : "";
    s_want_need_syn = need_synopsis;
    if (!s_want.empty())
    {
        load_ncov_fast(covers_dir, disc_path);
        enqueue_job(s_want, need_synopsis, true);
    }
    pump();
}

void cover_prefetch(const char *covers_dir, const char *const *paths, int count)
{
    ensure_worker();
    OSLockMutex(&s_mtx);
    if (covers_dir && *covers_dir) s_dir = covers_dir;
    OSUnlockMutex(&s_mtx);

    s_prefetch.clear();
    if (!paths || count <= 0) return;

    // Trim stale queued low-priority jobs outside the new visible window
    std::set<std::string> keep;
    if (!s_want.empty()) keep.insert(s_want);
    for (int i = 0; i < count; i++)
        if (paths[i] && *paths[i])
        {
            s_prefetch.emplace_back(paths[i]);
            keep.insert(paths[i]);
        }

    OSLockMutex(&s_mtx);
    for (auto it = s_pending_jobs.begin(); it != s_pending_jobs.end(); )
    {
        if (!keep.count(it->first))
        {
            s_queued_or_active.erase(it->first);
            it = s_pending_jobs.erase(it);
        }
        else
        {
            ++it;
        }
    }
    OSUnlockMutex(&s_mtx);

    for (const std::string &p : s_prefetch)
    {
        load_ncov_fast(covers_dir, p.c_str());
        enqueue_job(p, false, false);
    }
    pump();
}

bool cover_image(const uint32_t **px, int *w, int *h)
{
    pump();
    auto it = s_cache.find(s_want);
    if (it == s_cache.end() || it->second.image.px.empty())
        return false;
    *px = it->second.image.px.data();
    *w = it->second.image.w;
    *h = it->second.image.h;
    return true;
}

bool cover_peek(const char *disc_path, const uint32_t **px, int *w, int *h)
{
    if (!disc_path || !*disc_path) return false;
    auto it = s_cache.find(disc_path);
    if (it == s_cache.end() || it->second.image.px.empty())
        return false;
    *px = it->second.image.px.data();
    *w = it->second.image.w;
    *h = it->second.image.h;
    return true;
}

const char *cover_message()
{
    pump();
    if (s_want.empty()) return "";
    auto it = s_cache.find(s_want);
    if (it != s_cache.end() && !it->second.message.empty())
        return it->second.message.c_str();
    return "Downloading cover...";
}

const char *cover_synopsis()
{
    pump();
    auto it = s_cache.find(s_want);
    return (it != s_cache.end()) ? it->second.text.c_str() : "";
}

bool cover_changed()
{
    pump();
    const bool r = s_fresh;
    s_fresh = false;
    return r;
}

void cover_stop()
{
    if (!s_worker_started) return;
    s_quit = true;
    OSSignalEvent(&s_ev);
    OSJoinThread(&s_thread, nullptr);
    s_worker_started = false;
    OSLockMutex(&s_mtx);
    s_pending_jobs.clear();
    s_queued_or_active.clear();
    s_ready_queue.clear();
    OSUnlockMutex(&s_mtx);
}

bool cover_decode_png_rgba(const uint8_t *data, int len, int max_w, int max_h,
                           std::vector<uint32_t> &out_px, int *out_w, int *out_h)
{
    if (!data || len <= 0 || max_w <= 0 || max_h <= 0)
        return false;
    int w = 0, h = 0, n = 0;
    stbi_uc *src = stbi_load_from_memory(data, len, &w, &h, &n, 4);
    if (!src || w <= 0 || h <= 0)
    {
        if (src) stbi_image_free(src);
        return false;
    }
    int dw = max_w;
    int dh = h * max_w / w;
    if (dh > max_h)
    {
        dh = max_h;
        dw = w * max_h / h;
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    out_px.resize((size_t)dw * dh);
    for (int y = 0; y < dh; y++)
    {
        const int sy = y * h / dh;
        for (int x = 0; x < dw; x++)
        {
            const stbi_uc *p = src + ((size_t)sy * w + (size_t)(x * w / dw)) * 4;
            out_px[(size_t)y * dw + x] =
                ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
    }
    stbi_image_free(src);
    if (out_w) *out_w = dw;
    if (out_h) *out_h = dh;
    return true;
}
