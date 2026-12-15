// Per-game Cheat Engine & Online Catalog Downloader for nullDC4WiiU.
// Files live at sd:/wiiu/nulldc/cheats/<game_name>.cht.
// Safety: strictly restricted to Dreamcast main RAM (0x8C008000 - 0x8CFFFFFF), surgical JIT range
// invalidation only when RAM changes, original-byte restore on OFF, and downloaded files forced OFF.
#include "cheats_wiiu.h"
#include "version_wiiu.h"
#include "picker/picker_core.h"
#include "types.h"
#include "dc/mem/_vmem.h"
#include "dc/sh4/rec_v2/blockmanager.h"
#include <coreinit/mutex.h>
#include <curl/curl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef NULLDC_CHEATS_WORKER_URL
#define NULLDC_CHEATS_WORKER_URL "https://nulldc-wiiu-reports.claudiopervilla.workers.dev"
#endif

std::string wiiu_game_name(const char *disc);   // picker_wiiu.cpp
extern u32 wiiu_vblanks;                        // render_gx2.cpp

namespace
{
constexpr const char *CHEATS_DIR = "fs:/vol/external01/wiiu/nulldc/cheats";
constexpr u32 RAM_MIN_SAFE = 0x8C008000u;       // skip BIOS syscall vectors (8C000000-8C007FFF)
constexpr u32 RAM_END      = 0x8D000000u;

struct CheatOp
{
    u32 code = 0;
    u32 val = 0;
    bool has_orig = false;
    u32 orig_val = 0;
};

struct CheatEntry
{
    std::string desc;
    std::string raw_code;
    std::string preview;
    std::vector<CheatOp> ops;
    bool enabled = false;
    bool needs_restore = false;
    bool logged_apply = false;
};

OSMutex s_lock;
bool s_lock_ready = false;
std::vector<CheatEntry> s_cheats;
std::string s_game_path;
std::string s_game_title;
std::string s_cht_path;
std::string s_source_file;
volatile bool s_active_work = false;

void ensure_lock()
{
    if (!s_lock_ready)
    {
        OSInitMutex(&s_lock);
        s_lock_ready = true;
    }
}

void update_active_flag()
{
    bool work = false;
    for (const auto &c : s_cheats)
    {
        if (c.enabled || c.needs_restore)
        {
            work = true;
            break;
        }
    }
    s_active_work = work;
}

std::string trim(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string to_lower_ascii(std::string s)
{
    for (char &ch : s)
        ch = (char)tolower((unsigned char)ch);
    return s;
}

std::string strip_quotes(std::string s)
{
    s = trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        return s.substr(1, s.size() - 2);
    return s;
}

bool parse_hex_u32(const std::string &tok, u32 *out)
{
    if (tok.empty() || tok.size() > 8)
        return false;
    u32 v = 0;
    for (char ch : tok)
    {
        int d = -1;
        if (ch >= '0' && ch <= '9') d = ch - '0';
        else if (ch >= 'a' && ch <= 'f') d = 10 + (ch - 'a');
        else if (ch >= 'A' && ch <= 'F') d = 10 + (ch - 'A');
        else return false;
        v = (v << 4) | (u32)d;
    }
    *out = v;
    return true;
}

std::vector<CheatOp> parse_ops(const std::string &raw)
{
    std::vector<u32> words;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty()) return;
        if (cur.size() == 16)
        {
            u32 w1 = 0, w2 = 0;
            if (parse_hex_u32(cur.substr(0, 8), &w1) && parse_hex_u32(cur.substr(8, 8), &w2))
            {
                words.push_back(w1);
                words.push_back(w2);
            }
        }
        else
        {
            u32 w = 0;
            if (parse_hex_u32(cur, &w))
                words.push_back(w);
        }
        cur.clear();
    };
    for (char ch : raw)
    {
        if (isxdigit((unsigned char)ch))
            cur.push_back(ch);
        else
            flush();
    }
    flush();

    std::vector<CheatOp> ops;
    for (size_t i = 0; i + 1 < words.size(); i += 2)
    {
        CheatOp op;
        op.code = words[i];
        op.val = words[i + 1];
        ops.push_back(op);
    }
    return ops;
}

std::string make_preview(const std::vector<CheatOp> &ops)
{
    if (ops.empty())
        return "(no valid codes)";
    char buf[48];
    snprintf(buf, sizeof(buf), "%08X %08X%s",
             (unsigned)ops[0].code, (unsigned)ops[0].val,
             ops.size() > 1 ? " (+more)" : "");
    return buf;
}

bool valid_ram(u32 addr, u32 size)
{
    return addr >= RAM_MIN_SAFE && addr <= (RAM_END - size);
}

void write8_checked(u32 addr, u8 val, CheatOp *op, CheatEntry *log_entry = nullptr)
{
    if (!valid_ram(addr, 1)) return;
    const u8 cur = _vmem_ReadMem8(addr);
    if (op && !op->has_orig) { op->orig_val = cur; op->has_orig = true; }
    if (cur != val)
    {
        _vmem_WriteMem8(addr, val);
        bm_InvalidateRange(addr & ~3u, (addr & ~3u) + 4u);
    }
    if (log_entry && !log_entry->logged_apply)
    {
        const u8 rb = _vmem_ReadMem8(addr);
        printf("[cheats] APPLY '%s' @%08X (8b): %02X -> wrote %02X (readback %02X)\n",
               log_entry->desc.c_str(), (unsigned)addr, (unsigned)cur, (unsigned)val, (unsigned)rb);
        log_entry->logged_apply = true;
    }
}

void write16_checked(u32 addr, u16 val, CheatOp *op, CheatEntry *log_entry = nullptr)
{
    addr &= ~1u;
    if (!valid_ram(addr, 2)) return;
    const u16 cur = _vmem_ReadMem16(addr);
    if (op && !op->has_orig) { op->orig_val = cur; op->has_orig = true; }
    if (cur != val)
    {
        _vmem_WriteMem16(addr, val);
        bm_InvalidateRange(addr & ~3u, (addr & ~3u) + 4u);
    }
    if (log_entry && !log_entry->logged_apply)
    {
        const u16 rb = _vmem_ReadMem16(addr);
        printf("[cheats] APPLY '%s' @%08X (16b): %04X -> wrote %04X (readback %04X)\n",
               log_entry->desc.c_str(), (unsigned)addr, (unsigned)cur, (unsigned)val, (unsigned)rb);
        log_entry->logged_apply = true;
    }
}

void write32_checked(u32 addr, u32 val, CheatOp *op, CheatEntry *log_entry = nullptr)
{
    addr &= ~3u;
    if (!valid_ram(addr, 4)) return;
    const u32 cur = _vmem_ReadMem32(addr);
    if (op && !op->has_orig) { op->orig_val = cur; op->has_orig = true; }
    if (cur != val)
    {
        _vmem_WriteMem32(addr, val);
        bm_InvalidateRange(addr, addr + 4u);
    }
    if (log_entry && !log_entry->logged_apply)
    {
        const u32 rb = _vmem_ReadMem32(addr);
        printf("[cheats] APPLY '%s' @%08X (32b): %08X -> wrote %08X (readback %08X)\n",
               log_entry->desc.c_str(), (unsigned)addr, (unsigned)cur, (unsigned)val, (unsigned)rb);
        log_entry->logged_apply = true;
    }
}

void apply_cheat(CheatEntry &c)
{
    for (size_t i = 0; i < c.ops.size(); i++)
    {
        CheatOp &op = c.ops[i];
        const u32 type = (op.code >> 24) & 0xFFu;
        const u32 addr = 0x8C000000u | (op.code & 0x00FFFFFFu);
        CheatEntry *le = c.logged_apply ? nullptr : &c;

        switch (type)
        {
        case 0x00u:
            write8_checked(addr, (u8)(op.val & 0xFFu), &op, le);
            break;
        case 0x01u:
            write16_checked(addr, (u16)(op.val & 0xFFFFu), &op, le);
            break;
        case 0x02u:
            write32_checked(addr, op.val, &op, le);
            break;
        case 0x8Cu:
            write32_checked(op.code, op.val, &op, le);
            break;
        case 0x04u:
            if (i + 1 < c.ops.size())
            {
                const CheatOp &next = c.ops[++i];
                u32 count = (op.val >> 16) & 0xFFFFu;
                const u32 stride = (op.val & 0xFFFFu) * 4u;
                if (count > 1024u) count = 1024u;
                u32 a = addr & ~3u;
                u32 v = next.code;
                for (u32 k = 0; k < count; k++)
                {
                    write32_checked(a, v, nullptr, k == 0 ? le : nullptr);
                    a += stride;
                    v += next.val;
                }
            }
            break;
        case 0x0Du:
        case 0xD0u:
            if (!valid_ram(addr & ~1u, 2) || _vmem_ReadMem16(addr & ~1u) != (u16)(op.val & 0xFFFFu))
                i++;
            break;
        case 0xD1u:
            if (!valid_ram(addr & ~1u, 2) || _vmem_ReadMem16(addr & ~1u) == (u16)(op.val & 0xFFFFu))
                i++;
            break;
        case 0x0Bu:
        case 0x0Cu:
        default:
            break;
        }
    }
}

void restore_cheat(CheatEntry &c)
{
    for (auto &op : c.ops)
    {
        if (!op.has_orig)
            continue;
        const u32 type = (op.code >> 24) & 0xFFu;
        const u32 addr = 0x8C000000u | (op.code & 0x00FFFFFFu);
        if (type == 0x00u && valid_ram(addr, 1))
        {
            _vmem_WriteMem8(addr, (u8)(op.orig_val & 0xFFu));
            bm_InvalidateRange(addr & ~3u, (addr & ~3u) + 4u);
        }
        else if (type == 0x01u && valid_ram(addr & ~1u, 2))
        {
            _vmem_WriteMem16(addr & ~1u, (u16)(op.orig_val & 0xFFFFu));
            bm_InvalidateRange(addr & ~3u, (addr & ~3u) + 4u);
        }
        else if (type == 0x02u && valid_ram(addr & ~3u, 4))
        {
            _vmem_WriteMem32(addr & ~3u, op.orig_val);
            bm_InvalidateRange(addr & ~3u, (addr & ~3u) + 4u);
        }
        else if (type == 0x8Cu && valid_ram(op.code & ~3u, 4))
        {
            _vmem_WriteMem32(op.code & ~3u, op.orig_val);
            bm_InvalidateRange(op.code & ~3u, (op.code & ~3u) + 4u);
        }
        op.has_orig = false;
    }
    c.needs_restore = false;
    c.logged_apply = false;
}

u32 parse_u32_smart(const std::string &s)
{
    std::string t = trim(s);
    if (t.empty()) return 0;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
        return (u32)strtoul(t.c_str() + 2, nullptr, 16);
    bool has_hex_letter = false;
    for (char ch : t)
        if ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))
            has_hex_letter = true;
    return (u32)strtoul(t.c_str(), nullptr, has_hex_letter ? 16 : 10);
}

bool parse_cht_text(const std::string &raw_text, std::vector<CheatEntry> &out, bool force_disable,
                    std::string *source_out = nullptr)
{
    std::string text = raw_text;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);

    struct RawRec
    {
        std::string desc, code;
        bool enable = false, seen = false;
        bool has_addr = false, has_val = false, has_mem_size = false, big_endian = false;
        u32 addr = 0, val = 0;
        int mem_size = 3;
        int cheat_type = 1;
        int repeat_count = 1;
        u32 repeat_add_addr = 0, repeat_add_val = 0;
    };
    std::map<int, RawRec> retro;
    std::vector<CheatEntry> sections;
    CheatEntry *cur_sec = nullptr;

    size_t pos = 0;
    while (pos < text.size())
    {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = trim(text.substr(pos, nl - pos));
        pos = nl + 1;

        if (line.empty())
            continue;
        if (line[0] == '#' || line[0] == ';')
        {
            if (source_out && line.rfind("# source:", 0) == 0)
                *source_out = trim(line.substr(9));
            continue;
        }

        if (line.front() == '[' && line.back() == ']' && line.size() > 2)
        {
            CheatEntry e;
            e.desc = trim(line.substr(1, line.size() - 2));
            sections.push_back(e);
            cur_sec = &sections.back();
            continue;
        }

        const size_t eq = line.find('=');
        if (eq != std::string::npos && strncmp(line.c_str(), "cheat", 5) == 0 && isdigit((unsigned char)line[5]))
        {
            const std::string key = trim(line.substr(0, eq));
            const std::string val = strip_quotes(line.substr(eq + 1));
            const size_t us = key.find('_');
            if (us != std::string::npos)
            {
                const int idx = atoi(key.c_str() + 5);
                const std::string field = key.substr(us + 1);
                RawRec &rec = retro[idx];
                rec.seen = true;
                if (field == "desc") rec.desc = val;
                else if (field == "code") rec.code = val;
                else if (field == "enable")
                {
                    const std::string low = to_lower_ascii(val);
                    rec.enable = (low == "true" || low == "1" || low == "yes" || low == "on");
                }
                else if (field == "address" && !val.empty())
                {
                    rec.addr = parse_u32_smart(val);
                    rec.has_addr = true;
                }
                else if (field == "value" && !val.empty())
                {
                    rec.val = parse_u32_smart(val);
                    rec.has_val = true;
                }
                else if (field == "memory_search_size" && !val.empty())
                {
                    rec.mem_size = atoi(val.c_str());
                    rec.has_mem_size = true;
                }
                else if (field == "cheat_type" && !val.empty())
                    rec.cheat_type = atoi(val.c_str());
                else if (field == "big_endian")
                {
                    const std::string low = to_lower_ascii(val);
                    rec.big_endian = (low == "true" || low == "1");
                }
                else if (field == "repeat_count" && !val.empty())
                    rec.repeat_count = atoi(val.c_str());
                else if (field == "repeat_add_to_address" && !val.empty())
                    rec.repeat_add_addr = parse_u32_smart(val);
                else if (field == "repeat_add_to_value" && !val.empty())
                    rec.repeat_add_val = parse_u32_smart(val);
            }
            continue;
        }

        if (cur_sec)
        {
            if (!cur_sec->raw_code.empty())
                cur_sec->raw_code += "+";
            cur_sec->raw_code += line;
        }
    }

    if (!retro.empty())
    {
        for (const auto &kv : retro)
        {
            const RawRec &r = kv.second;
            if (!r.seen) continue;
            CheatEntry e;
            e.desc = r.desc.empty() ? ("Cheat #" + std::to_string(kv.first + 1)) : r.desc;
            e.raw_code = r.code;
            e.ops = parse_ops(r.code);

            // RetroArch native memory cheat (cheatN_address / cheatN_value)
            if (e.ops.empty() && r.has_addr && r.has_val && (r.cheat_type == 0 || r.cheat_type == 1))
            {
                u32 off = 0;
                bool ok_addr = false;
                if (r.addr < 0x01000000u)
                {
                    off = r.addr;
                    ok_addr = true;
                }
                else
                {
                    const u32 hi = r.addr & 0xFF000000u;
                    if (hi == 0x8C000000u || hi == 0x0C000000u || hi == 0xAC000000u || hi == 0x2C000000u)
                    {
                        off = r.addr & 0x00FFFFFFu;
                        ok_addr = true;
                    }
                }

                u32 prefix = 0x00000000u, byte_sz = 1u;
                if (r.has_mem_size)
                {
                    if (r.mem_size <= 3)      { prefix = 0x00000000u; byte_sz = 1u; }
                    else if (r.mem_size == 4) { prefix = 0x01000000u; byte_sz = 2u; }
                    else                      { prefix = 0x02000000u; byte_sz = 4u; }
                }
                else
                {
                    if (r.val <= 0xFFu)        { prefix = 0x00000000u; byte_sz = 1u; }
                    else if (r.val <= 0xFFFFu) { prefix = 0x01000000u; byte_sz = 2u; }
                    else                       { prefix = 0x02000000u; byte_sz = 4u; }
                }

                if (ok_addr)
                {
                    int rep = r.repeat_count;
                    if (rep < 1) rep = 1;
                    if (rep > 256) rep = 256;
                    e.raw_code.clear();
                    for (int k = 0; k < rep; k++)
                    {
                        const u32 cur_off = off + (u32)k * r.repeat_add_addr * byte_sz;
                        const u32 full_addr = 0x8C000000u | (cur_off & 0x00FFFFFFu);
                        if (cur_off >= 0x01000000u || !valid_ram(full_addr, byte_sz))
                            break;
                        u32 cur_val = r.val + (u32)k * r.repeat_add_val;
                        if (r.big_endian)
                        {
                            if (byte_sz == 2u)
                                cur_val = ((cur_val & 0xFFu) << 8) | ((cur_val >> 8) & 0xFFu);
                            else if (byte_sz == 4u)
                                cur_val = ((cur_val & 0xFFu) << 24) | ((cur_val & 0xFF00u) << 8) |
                                          ((cur_val >> 8) & 0xFF00u) | ((cur_val >> 24) & 0xFFu);
                        }
                        if (byte_sz == 1u) cur_val &= 0xFFu;
                        else if (byte_sz == 2u) cur_val &= 0xFFFFu;

                        CheatOp op;
                        op.code = prefix | (cur_off & 0x00FFFFFFu);
                        op.val = cur_val;
                        e.ops.push_back(op);

                        char seg[24];
                        snprintf(seg, sizeof(seg), "%08X %08X", (unsigned)op.code, (unsigned)op.val);
                        if (!e.raw_code.empty()) e.raw_code += "+";
                        e.raw_code += seg;
                    }
                }
            }

            e.preview = make_preview(e.ops);
            e.enabled = (!force_disable) && r.enable && !e.ops.empty();
            if (!e.ops.empty())
                out.push_back(e);
        }
    }
    else
    {
        for (auto &e : sections)
        {
            e.ops = parse_ops(e.raw_code);
            e.preview = make_preview(e.ops);
            e.enabled = false;
            if (!e.ops.empty())
                out.push_back(e);
        }
    }
    return !out.empty();
}

std::string read_cht_source_header(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return "";
    char line[256];
    std::string src;
    for (int i = 0; i < 4 && fgets(line, sizeof(line), f); i++)
    {
        std::string s = trim(line);
        if (s.rfind("# source:", 0) == 0)
        {
            src = trim(s.substr(9));
            break;
        }
    }
    fclose(f);
    return src;
}

bool parse_cht_file(const std::string &path, std::vector<CheatEntry> &out, std::string *source_out = nullptr)
{
    safefile_recover(path.c_str(), ".new");
    FILE *f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::string content;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        content.append(buf, n);
        if (content.size() > 512 * 1024)
            break;
    }
    fclose(f);
    return parse_cht_text(content, out, false, source_out);
}

std::string escape_quotes(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char ch : s)
        out.push_back(ch == '"' ? '\'' : ch);
    return out;
}

bool write_cht_entries(const std::string &dest_path, const std::vector<CheatEntry> &entries,
                       const std::string &source_name)
{
    if (dest_path.empty() || entries.empty())
        return false;
    mkdir(CHEATS_DIR, 0777);
    const std::string tmp = dest_path + ".new";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f)
        return false;
    if (!source_name.empty())
        fprintf(f, "# source: %s\n", source_name.c_str());
    fprintf(f, "cheats = %d\n\n", (int)entries.size());
    for (size_t i = 0; i < entries.size(); i++)
    {
        const CheatEntry &c = entries[i];
        fprintf(f, "cheat%u_desc = \"%s\"\n", (unsigned)i, escape_quotes(c.desc).c_str());
        fprintf(f, "cheat%u_code = \"%s\"\n", (unsigned)i, escape_quotes(c.raw_code).c_str());
        fprintf(f, "cheat%u_enable = %s\n\n", (unsigned)i, c.enabled ? "true" : "false");
    }
    if (fclose(f) != 0)
    {
        remove(tmp.c_str());
        return false;
    }
    return safefile_commit(tmp.c_str(), dest_path.c_str()) == 0;
}

bool save_cht_file()
{
    return write_cht_entries(s_cht_path, s_cheats, s_source_file);
}

// ---- Phase 2: HTTP helpers & safe multi-revision catalog matching ----

size_t curl_str_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    const size_t bytes = size * nmemb;
    auto *out = static_cast<std::string *>(userdata);
    if (out->size() + bytes > 512 * 1024)
        return 0;
    out->append(static_cast<const char *>(ptr), bytes);
    return bytes;
}

bool http_get_text(const std::string &url, std::string &body_out, long *http_out, char *err_out, size_t err_sz)
{
    body_out.clear();
    if (http_out) *http_out = 0;
    CURL *curl = curl_easy_init();
    if (!curl)
    {
        if (err_out && err_sz) snprintf(err_out, err_sz, "curl init failed");
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "nullDC4WiiU/" NULLDC_WIIU_VERSION);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_str_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out);

    const CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    if (http_out) *http_out = code;
    if (res != CURLE_OK)
    {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Network error (%s)", curl_easy_strerror(res));
        return false;
    }
    if (code != 200)
    {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Server HTTP %ld", code);
        return false;
    }
    return true;
}

enum RegionTag { REG_UNKNOWN = 0, REG_USA, REG_EUR, REG_JPN, REG_WORLD };

RegionTag extract_region(const std::string &name)
{
    const std::string low = to_lower_ascii(name);
    if (low.find("(usa)") != std::string::npos || low.find("(u)") != std::string::npos ||
        low.find("(us)") != std::string::npos || low.find("(ntsc-u)") != std::string::npos)
        return REG_USA;
    if (low.find("(europe)") != std::string::npos || low.find("(eur)") != std::string::npos ||
        low.find("(e)") != std::string::npos || low.find("(pal)") != std::string::npos ||
        low.find("(uk)") != std::string::npos || low.find("(france)") != std::string::npos ||
        low.find("(germany)") != std::string::npos || low.find("(spain)") != std::string::npos)
        return REG_EUR;
    if (low.find("(japan)") != std::string::npos || low.find("(jpn)") != std::string::npos ||
        low.find("(jp)") != std::string::npos || low.find("(j)") != std::string::npos)
        return REG_JPN;
    if (low.find("(world)") != std::string::npos)
        return REG_WORLD;
    return REG_UNKNOWN;
}

std::string strip_extension_and_tags(std::string s)
{
    if (s.size() > 4 && to_lower_ascii(s.substr(s.size() - 4)) == ".cht")
        s.resize(s.size() - 4);
    std::string out;
    int paren = 0, brack = 0;
    for (char ch : s)
    {
        if (ch == '(') { paren++; continue; }
        if (ch == ')') { if (paren > 0) paren--; continue; }
        if (ch == '[') { brack++; continue; }
        if (ch == ']') { if (brack > 0) brack--; continue; }
        if (paren == 0 && brack == 0)
            out.push_back(ch);
    }
    return trim(out);
}

std::string normalize_words(const std::string &base)
{
    std::string out;
    bool prev_space = true;
    for (char ch : base)
    {
        if (isalnum((unsigned char)ch))
        {
            out.push_back((char)tolower((unsigned char)ch));
            prev_space = false;
        }
        else if (!prev_space)
        {
            out.push_back(' ');
            prev_space = true;
        }
    }
    return trim(out);
}

std::string normalize_compact(const std::string &norm)
{
    std::string out;
    out.reserve(norm.size());
    for (char ch : norm)
        if (isalnum((unsigned char)ch))
            out.push_back(ch);
    return out;
}

std::string sequel_signature(const std::string &norm)
{
    static const std::set<std::string> markers = {
        "ii", "iii", "iv", "v", "vi", "2nd", "3rd", "dx", "international", "complete", "plus", "turbo", "alpha", "zero"
    };
    std::string sig;
    size_t i = 0;
    while (i < norm.size())
    {
        while (i < norm.size() && norm[i] == ' ') i++;
        size_t j = i;
        while (j < norm.size() && norm[j] != ' ') j++;
        if (j > i)
        {
            const std::string tok = norm.substr(i, j - i);
            bool all_digits = true;
            for (char c : tok)
                if (!isdigit((unsigned char)c)) { all_digits = false; break; }
            if (all_digits || markers.count(tok))
            {
                if (!sig.empty()) sig.push_back('|');
                sig += tok;
            }
        }
        i = j;
    }
    return sig;
}

int score_title_match(const std::string &local_raw, const std::string &remote_file)
{
    const RegionTag lreg = extract_region(local_raw);
    const RegionTag rreg = extract_region(remote_file);

    if (lreg != REG_UNKNOWN && rreg != REG_UNKNOWN && lreg != REG_WORLD && rreg != REG_WORLD && lreg != rreg)
        return 0;

    const std::string lnorm = normalize_words(strip_extension_and_tags(local_raw));
    const std::string rnorm = normalize_words(strip_extension_and_tags(remote_file));
    if (lnorm.size() < 3 || rnorm.size() < 3)
        return 0;

    const std::string lcomp = normalize_compact(lnorm);
    const std::string rcomp = normalize_compact(rnorm);

    int base_score = 0;
    if (lnorm == rnorm)
        base_score = 100;
    else if (lcomp == rcomp)
        base_score = 95;
    else
    {
        const std::string lsig = sequel_signature(lnorm);
        const std::string rsig = sequel_signature(rnorm);
        if (lsig == rsig)
        {
            const std::string &shorter = (lnorm.size() <= rnorm.size()) ? lnorm : rnorm;
            const std::string &longer  = (lnorm.size() <= rnorm.size()) ? rnorm : lnorm;
            if (shorter.size() >= 7 &&
                longer.compare(0, shorter.size(), shorter) == 0 &&
                (longer.size() == shorter.size() || longer[shorter.size()] == ' '))
            {
                base_score = 84;
            }
        }
    }

    if (base_score == 0)
        return 0;

    int bonus = 0;
    if (lreg != REG_UNKNOWN && lreg == rreg)
        bonus = 5;
    else if (rreg == REG_USA)
        bonus = 4;
    else if (rreg == REG_WORLD)
        bonus = 3;
    else if (rreg == REG_UNKNOWN)
        bonus = 2;
    else if (rreg == REG_EUR)
        bonus = 1;

    auto is_variant = [](const std::string &s) {
        const std::string l = to_lower_ascii(s);
        return l.find("(rev") != std::string::npos || l.find("(alt") != std::string::npos ||
               l.find("(beta") != std::string::npos || l.find("(proto") != std::string::npos ||
               l.find("(trial") != std::string::npos || l.find("(demo") != std::string::npos;
    };
    if (!is_variant(local_raw) && is_variant(remote_file))
        bonus -= 2;

    return base_score + bonus;
}

bool file_exists(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0 && st.st_size > 0;
}

std::string cheats_path_for_title(const std::string &title)
{
    return std::string(CHEATS_DIR) + "/" + title + ".cht";
}

bool ci_less(const std::string &a, const std::string &b)
{
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++)
    {
        const int ca = tolower((unsigned char)a[i]);
        const int cb = tolower((unsigned char)b[i]);
        if (ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}
} // namespace

void wiiu_cheats_load(const char *game_path)
{
    ensure_lock();
    mkdir(CHEATS_DIR, 0777);
    OSLockMutex(&s_lock);
    s_cheats.clear();
    s_source_file.clear();
    s_game_path = (game_path && *game_path) ? game_path : "";
    s_game_title = wiiu_game_name(s_game_path.c_str());
    s_cht_path.clear();
    if (!s_game_path.empty() && s_game_title != "no disc")
    {
        s_cht_path = cheats_path_for_title(s_game_title);
        if (parse_cht_file(s_cht_path, s_cheats, &s_source_file))
        {
            int active = 0;
            for (const auto &c : s_cheats)
                if (c.enabled) active++;
            printf("[cheats] loaded %d cheats (%d active) from %s%s%s\n",
                   (int)s_cheats.size(), active, s_cht_path.c_str(),
                   s_source_file.empty() ? "" : " [src: ",
                   s_source_file.empty() ? "" : (s_source_file + "]").c_str());
        }
        else
        {
            printf("[cheats] no cheat file at %s\n", s_cht_path.c_str());
        }
    }
    update_active_flag();
    OSUnlockMutex(&s_lock);
}

void wiiu_cheats_reload()
{
    if (!s_game_path.empty())
        wiiu_cheats_load(s_game_path.c_str());
}

void wiiu_cheats_unload()
{
    if (!s_lock_ready)
        return;
    OSLockMutex(&s_lock);
    s_cheats.clear();
    s_source_file.clear();
    s_active_work = false;
    OSUnlockMutex(&s_lock);
}

void wiiu_cheats_vblank()
{
    if (!s_active_work || wiiu_vblanks < 120u || !s_lock_ready)
        return;
    if (!OSTryLockMutex(&s_lock))
        return;
    for (auto &c : s_cheats)
    {
        if (c.enabled)
            apply_cheat(c);
        else if (c.needs_restore)
            restore_cheat(c);
    }
    update_active_flag();
    OSUnlockMutex(&s_lock);
}

int wiiu_cheats_count()
{
    if (!s_lock_ready) return 0;
    OSLockMutex(&s_lock);
    const int n = (int)s_cheats.size();
    OSUnlockMutex(&s_lock);
    return n;
}

int wiiu_cheats_active_count()
{
    if (!s_lock_ready) return 0;
    OSLockMutex(&s_lock);
    int a = 0;
    for (const auto &c : s_cheats)
        if (c.enabled) a++;
    OSUnlockMutex(&s_lock);
    return a;
}

const char *wiiu_cheats_desc(int idx)
{
    if (idx < 0 || idx >= (int)s_cheats.size()) return "";
    return s_cheats[idx].desc.c_str();
}

const char *wiiu_cheats_code_preview(int idx)
{
    if (idx < 0 || idx >= (int)s_cheats.size()) return "";
    return s_cheats[idx].preview.c_str();
}

bool wiiu_cheats_enabled(int idx)
{
    if (idx < 0 || idx >= (int)s_cheats.size()) return false;
    return s_cheats[idx].enabled;
}

bool wiiu_cheats_toggle(int idx)
{
    ensure_lock();
    OSLockMutex(&s_lock);
    bool now = false;
    if (idx >= 0 && idx < (int)s_cheats.size() && !s_cheats[idx].ops.empty())
    {
        CheatEntry &c = s_cheats[idx];
        c.enabled = !c.enabled;
        c.logged_apply = false;
        if (!c.enabled)
            c.needs_restore = true;
        now = c.enabled;
        update_active_flag();
        save_cht_file();
        printf("[cheats] '%s' -> %s\n", c.desc.c_str(), now ? "ON" : "OFF");
    }
    OSUnlockMutex(&s_lock);
    return now;
}

void wiiu_cheats_disable_all()
{
    ensure_lock();
    OSLockMutex(&s_lock);
    bool changed = false;
    for (auto &c : s_cheats)
    {
        if (c.enabled)
        {
            c.enabled = false;
            c.needs_restore = true;
            c.logged_apply = false;
            changed = true;
        }
    }
    if (changed)
    {
        update_active_flag();
        save_cht_file();
        printf("[cheats] all cheats disabled\n");
    }
    OSUnlockMutex(&s_lock);
}

const char *wiiu_cheats_file_path() { return s_cht_path.c_str(); }
const char *wiiu_cheats_game_title() { return s_game_title.c_str(); }
const char *wiiu_cheats_source_name() { return s_source_file.c_str(); }

bool wiiu_cheats_fetch_index(std::vector<std::string> &out_files, char *err_out, size_t err_sz)
{
    out_files.clear();
    std::string body;
    long http = 0;
    const std::string url = std::string(NULLDC_CHEATS_WORKER_URL) + "/cheats/index";
    if (!http_get_text(url, body, &http, err_out, err_sz))
        return false;

    size_t pos = 0;
    while (pos < body.size())
    {
        size_t nl = body.find('\n', pos);
        if (nl == std::string::npos) nl = body.size();
        const std::string line = trim(body.substr(pos, nl - pos));
        pos = nl + 1;
        if (line.size() > 4 && to_lower_ascii(line.substr(line.size() - 4)) == ".cht")
            out_files.push_back(line);
    }
    std::sort(out_files.begin(), out_files.end(), ci_less);
    if (out_files.empty())
    {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Remote cheats index was empty");
        return false;
    }
    return true;
}

std::vector<CheatCatalogMatch> wiiu_cheats_match_catalog(
    const std::vector<std::pair<std::string, std::string>> &local_games,
    const std::vector<std::string> &remote_index)
{
    std::vector<CheatCatalogMatch> results;
    std::set<std::string> seen;

    for (const auto &g : local_games)
    {
        if (g.second.empty())
            continue;
        const std::string title = wiiu_game_name(g.second.c_str());
        if (title.empty() || title == "no disc")
            continue;
        const std::string key = to_lower_ascii(title);
        if (!seen.insert(key).second)
            continue;

        CheatCatalogMatch m;
        m.local_name = title;
        m.local_path = g.second;
        const std::string local_cht = cheats_path_for_title(title);
        m.has_local = file_exists(local_cht);

        std::vector<std::pair<int, std::string>> cands;
        for (const auto &rf : remote_index)
        {
            const int sc = score_title_match(title, rf);
            if (sc > 0)
                cands.emplace_back(sc, rf);
        }

        if (!cands.empty())
        {
            std::sort(cands.begin(), cands.end(), [](const auto &a, const auto &b) {
                if (a.first != b.first) return a.first > b.first;
                return ci_less(a.second, b.second);
            });
            const int best = cands[0].first;
            m.score = best;
            for (const auto &c : cands)
            {
                if (c.first >= best - 6)
                    m.remote_files.push_back(c.second);
            }
            m.selected_idx = 0;
            if (m.has_local)
            {
                const std::string cur_src = read_cht_source_header(local_cht);
                for (size_t i = 0; i < m.remote_files.size(); i++)
                {
                    if (m.remote_files[i] == cur_src)
                    {
                        m.selected_idx = (int)i;
                        break;
                    }
                }
            }
            m.remote_file = m.remote_files[m.selected_idx];
        }
        results.push_back(m);
    }

    std::sort(results.begin(), results.end(), [](const CheatCatalogMatch &a, const CheatCatalogMatch &b) {
        return ci_less(a.local_name, b.local_name);
    });
    return results;
}

bool wiiu_cheats_download_file(const std::string &remote_file, const std::string &local_name,
                               int *out_count, char *status_out, size_t status_sz)
{
    if (out_count) *out_count = 0;
    if (remote_file.empty() || local_name.empty())
    {
        if (status_out && status_sz) snprintf(status_out, status_sz, "Invalid cheat request");
        return false;
    }

    CURL *esc_curl = curl_easy_init();
    if (!esc_curl)
    {
        if (status_out && status_sz) snprintf(status_out, status_sz, "curl init failed");
        return false;
    }
    char *enc = curl_easy_escape(esc_curl, remote_file.c_str(), (int)remote_file.size());
    std::string url = std::string(NULLDC_CHEATS_WORKER_URL) + "/cheats/file?name=" + (enc ? enc : "");
    if (enc) curl_free(enc);
    curl_easy_cleanup(esc_curl);

    std::string body;
    long http = 0;
    if (!http_get_text(url, body, &http, status_out, status_sz))
        return false;

    std::vector<CheatEntry> parsed;
    if (!parse_cht_text(body, parsed, true))
    {
        printf("[cheats] parse 0 entries for %s (%u B): %.80s\n",
               remote_file.c_str(), (unsigned)body.size(), body.c_str());
        if (status_out && status_sz)
            snprintf(status_out, status_sz, "0 valid cheats (%u B): %s", (unsigned)body.size(), remote_file.c_str());
        return false;
    }

    const std::string dest = cheats_path_for_title(local_name);
    if (!write_cht_entries(dest, parsed, remote_file))
    {
        if (status_out && status_sz) snprintf(status_out, status_sz, "Failed to write .cht to SD card");
        return false;
    }

    if (out_count) *out_count = (int)parsed.size();
    if (status_out && status_sz)
        snprintf(status_out, status_sz, "Saved %d cheats from %s (all OFF)", (int)parsed.size(), remote_file.c_str());
    printf("[cheats] downloaded '%s' -> %s (%d cheats, all OFF)\n",
           remote_file.c_str(), dest.c_str(), (int)parsed.size());
    return true;
}

bool wiiu_cheats_download_for_current(char *status_out, size_t status_sz)
{
    if (s_game_path.empty() || s_game_title.empty() || s_game_title == "no disc")
    {
        if (status_out && status_sz) snprintf(status_out, status_sz, "No game running");
        return false;
    }
    std::vector<std::string> index;
    if (!wiiu_cheats_fetch_index(index, status_out, status_sz))
        return false;

    std::vector<std::pair<std::string, std::string>> one = { { s_game_title, s_game_path } };
    const auto matches = wiiu_cheats_match_catalog(one, index);
    if (matches.empty() || matches[0].remote_file.empty())
    {
        if (status_out && status_sz)
            snprintf(status_out, status_sz, "No region-safe cheats found in DB for '%s'", s_game_title.c_str());
        return false;
    }

    int count = 0;
    if (!wiiu_cheats_download_file(matches[0].remote_file, s_game_title, &count, status_out, status_sz))
        return false;

    wiiu_cheats_reload();
    return true;
}

bool wiiu_cheats_switch_revision_for_current(char *status_out, size_t status_sz)
{
    if (s_game_path.empty() || s_game_title.empty() || s_game_title == "no disc")
    {
        if (status_out && status_sz) snprintf(status_out, status_sz, "No game running");
        return false;
    }
    std::vector<std::string> index;
    if (!wiiu_cheats_fetch_index(index, status_out, status_sz))
        return false;

    std::vector<std::pair<std::string, std::string>> one = { { s_game_title, s_game_path } };
    const auto matches = wiiu_cheats_match_catalog(one, index);
    if (matches.empty() || matches[0].remote_files.empty())
    {
        if (status_out && status_sz)
            snprintf(status_out, status_sz, "No online revisions found for '%s'", s_game_title.c_str());
        return false;
    }

    const auto &revs = matches[0].remote_files;
    int next_idx = 0;
    if (revs.size() > 1)
    {
        int cur_idx = matches[0].selected_idx;
        if (!s_source_file.empty())
        {
            for (size_t i = 0; i < revs.size(); i++)
                if (revs[i] == s_source_file) { cur_idx = (int)i; break; }
        }
        next_idx = (cur_idx + 1) % (int)revs.size();
    }

    int count = 0;
    if (!wiiu_cheats_download_file(revs[next_idx], s_game_title, &count, status_out, status_sz))
        return false;

    wiiu_cheats_reload();
    if (status_out && status_sz)
        snprintf(status_out, status_sz, "Rev %d/%d: %s (%d cheats, all OFF)",
                 next_idx + 1, (int)revs.size(), revs[next_idx].c_str(), count);
    return true;
}
