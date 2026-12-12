#include "report_wiiu.h"
#include "picker/picker_core.h"
#include "version_wiiu.h"
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include <string>

#define NULLDC_REPORT_PATH    "fs:/vol/external01/wiiu/nulldc/crash_report.txt"

namespace
{
constexpr int RING_LINES = 200;
constexpr int RING_LEN = 192;

OSMutex s_ring_lock;
bool s_ring_ready = false;
char s_ring[RING_LINES][RING_LEN];
int s_ring_head = 0;
int s_ring_count = 0;

std::string s_last_payload;
std::string s_last_sent_payload;
OSTime s_last_send_time = 0;
bool s_curl_inited = false;

bool starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool take_ring_lock()
{
    if (!s_ring_ready)
        return false;
    for (int i = 0; i < 100; i++)
    {
        if (OSTryLockMutex(&s_ring_lock))
            return true;
        OSSleepTicks(OSMicrosecondsToTicks(100));
    }
    return false;
}

size_t discard_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}
} // namespace

void wiiu_report_init()
{
    if (!s_ring_ready)
    {
        OSInitMutex(&s_ring_lock);
        s_ring_ready = true;
    }
}

void wiiu_report_log_push(const char *line)
{
    if (!line || !*line || !take_ring_lock())
        return;
    static uint32_t s_spam_count = 0;
    const bool is_spam = (starts_with(line, "GetMemPtr: unsupported area") ||
                          starts_with(line, "GetMemPtr: Area 0 address") ||
                          starts_with(line, "[vmem] Read") ||
                          starts_with(line, "Write to Boot ROM") ||
                          starts_with(line, "Read from unassigned area0") ||
                          starts_with(line, "Unimplemented opcode:"));
    if (is_spam)
    {
        s_spam_count++;
        // Guarda solo la 1ra, la 2da y luego un resumen cada 256 repeticiones
        if (s_spam_count > 2 && (s_spam_count & 255) != 0)
        {
            OSUnlockMutex(&s_ring_lock);
            return;
        }
    }
    else if (s_spam_count > 2)
    {
        const unsigned long long ms0 = (unsigned long long)OSTicksToMilliseconds(OSGetSystemTime());
        snprintf(s_ring[s_ring_head], RING_LEN, "%llu [report] (suppressed %u repeated bad-memory lines)",
                 ms0, (unsigned)(s_spam_count - 2));
        s_ring_head = (s_ring_head + 1) % RING_LINES;
        if (s_ring_count < RING_LINES) s_ring_count++;
        s_spam_count = 0;
    }
    const unsigned long long ms = (unsigned long long)OSTicksToMilliseconds(OSGetSystemTime());
    snprintf(s_ring[s_ring_head], RING_LEN, "%llu %.170s", ms, line);
    s_ring_head = (s_ring_head + 1) % RING_LINES;
    if (s_ring_count < RING_LINES)
        s_ring_count++;
    OSUnlockMutex(&s_ring_lock);
}

bool wiiu_report_save(const char *type, const char *reason, const char *game_name,
                      uint32_t pc, int seconds, uint32_t renders, uint32_t vblanks,
                      int rt_w, int fastmem, int disc_kbps, int cable, int fskip, int rdelay,
                      const char *disc_fmt, uint32_t bios_crc, int fps_limit)
{
    const float avg_fps = seconds > 0 ? (float)renders / (float)seconds : 0.0f;
    const float avg_vbl = seconds > 0 ? (float)vblanks / (float)seconds : 0.0f;
    const char *cable_str = (cable == 2) ? "VGA" : (cable == 0 ? "Composite" : "RGB");
    const char *disc_str = (disc_kbps == 0) ? "instant" : (disc_kbps == 1800 ? "real" : "4x");

    char hdr[1024];
    snprintf(hdr, sizeof(hdr),
             "=== nullDC4WiiU Report ===\n"
             "Type: %s\n"
             "Version: %s\n"
             "Game: %s\n"
             "Stats: time %ds | avg FPS %.1f | vblanks/s %.1f | renders %u | pc %08x\n"
             "Options: %dx%d | fastmem=%d | disc=%s | cable=%s | fskip=%d | rdelay=%d | fpslim=%d | fmt=%s | bios=%08x\n"
             "Reason: %s\n\n"
             "--- Last log lines ---\n",
             type ? type : "SESSION",
             NULLDC_WIIU_VERSION,
             (game_name && *game_name) ? game_name : "no disc",
             seconds, avg_fps, avg_vbl, renders, pc,
             rt_w, rt_w * 3 / 4, fastmem, disc_str, cable_str, fskip, rdelay,
             fps_limit ? 1 : 0, (disc_fmt && *disc_fmt) ? disc_fmt : "none", (unsigned)bios_crc,
             (reason && *reason) ? reason : "Manual user report");

    std::string out = hdr;
    if (take_ring_lock())
    {
        const int start = (s_ring_head - s_ring_count + RING_LINES) % RING_LINES;
        for (int i = 0; i < s_ring_count; i++)
        {
            const char *ln = s_ring[(start + i) % RING_LINES];
            if (out.size() + strlen(ln) + 2 >= 22000)
                break;
            out += ln;
            out += '\n';
        }
        OSUnlockMutex(&s_ring_lock);
    }

    s_last_payload = out;

    const std::string tmp = std::string(NULLDC_REPORT_PATH) + ".new";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f)
        return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size() && fflush(f) == 0;
    fclose(f);
    if (!ok)
    {
        remove(tmp.c_str());
        return false;
    }
    return safefile_commit(tmp.c_str(), NULLDC_REPORT_PATH) == 0;
}

bool wiiu_report_send(char *status_out, size_t status_sz)
{
    if (s_last_payload.empty())
    {
        snprintf(status_out, status_sz, "No report data available.");
        return false;
    }
    const OSTime now = OSGetSystemTime();
    if (s_last_send_time != 0 && s_last_payload == s_last_sent_payload &&
        OSTicksToSeconds(now - s_last_send_time) < 15)
    {
        snprintf(status_out, status_sz, "Already sent a few seconds ago (saved to crash_report.txt).");
        return true;
    }
    if (!s_curl_inited)
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        s_curl_inited = true;
    }
    CURL *curl = curl_easy_init();
    if (!curl)
    {
        snprintf(status_out, status_sz, "Network init failed (saved to crash_report.txt).");
        return false;
    }

    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: text/plain");
    headers = curl_slist_append(headers, "X-NullDC-App: nulldc4wiiu");

    curl_easy_setopt(curl, CURLOPT_URL, NULLDC_WORKER_URL);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, s_last_payload.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)s_last_payload.size());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "nullDC4WiiU/" NULLDC_WIIU_VERSION);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_write_cb);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // Wii U has no system CA bundle file on SD; payload contains only anonymous diagnostic logs
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    const CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res == CURLE_OK && http_code >= 200 && http_code < 300)
    {
        s_last_send_time = now;
        s_last_sent_payload = s_last_payload;
        snprintf(status_out, status_sz, "Report sent! Thank you. (Also saved to crash_report.txt)");
        return true;
    }
    if (res != CURLE_OK)
        snprintf(status_out, status_sz, "Offline or timeout (%s). Saved to crash_report.txt.", curl_easy_strerror(res));
    else
        snprintf(status_out, status_sz, "Server returned HTTP %ld. Saved to crash_report.txt.", http_code);
    return false;
}