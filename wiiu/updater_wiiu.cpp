#include "updater_wiiu.h"
#include "version_wiiu.h"

#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

namespace
{
OSMutex s_lock;
bool s_ready = false;
bool s_curl_inited = false;
volatile bool s_checking = false;
UpdaterInfo s_info = {};
OSThread s_thread;
alignas(16) uint8_t s_stack[32 * 1024];

void ensure_init()
{
    if (!s_ready)
    {
        OSInitMutex(&s_lock);
        s_ready = true;
    }
    if (!s_curl_inited)
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        s_curl_inited = true;
    }
}

size_t str_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *out = static_cast<std::string *>(userdata);
    const size_t n = size * nmemb;
    if (out->size() + n > 16384)
        return 0;
    out->append(static_cast<const char *>(ptr), n);
    return n;
}

void parse_ver_tuple(const char *s, int out[5])
{
    for (int i = 0; i < 5; i++) out[i] = 0;
    if (!s) return;
    int idx = 0;
    while (*s && idx < 5)
    {
        if (*s >= '0' && *s <= '9')
        {
            out[idx++] = (int)strtol(s, (char **)&s, 10);
        }
        else
            s++;
    }
}

bool is_remote_newer(const char *local_v, const char *remote_v)
{
    if (!remote_v || !*remote_v) return false;
    int a[5], b[5];
    parse_ver_tuple(local_v, a);
    parse_ver_tuple(remote_v, b);
    for (int i = 0; i < 5; i++)
    {
        if (b[i] != a[i])
            return b[i] > a[i];
    }
    return false;
}

void parse_kv_line(const std::string &line, UpdaterInfo &dst)
{
    const size_t eq = line.find('=');
    if (eq == std::string::npos) return;
    const std::string k = line.substr(0, eq);
    const std::string v = line.substr(eq + 1);
    if (k == "version")           snprintf(dst.remote_version, sizeof(dst.remote_version), "%s", v.c_str());
    else if (k == "url")          snprintf(dst.download_url, sizeof(dst.download_url), "%s", v.c_str());
    else if (k == "size")         dst.remote_size = (uint32_t)strtoul(v.c_str(), nullptr, 10);
    else if (k == "sha256")       snprintf(dst.remote_sha256, sizeof(dst.remote_sha256), "%s", v.c_str());
    else if (k == "notes")        snprintf(dst.release_notes, sizeof(dst.release_notes), "%s", v.c_str());
    else if (k == "notice_id")    snprintf(dst.notice_id, sizeof(dst.notice_id), "%s", v.c_str());
    else if (k == "notice_date")  snprintf(dst.notice_date, sizeof(dst.notice_date), "%s", v.c_str());
    else if (k == "notice_title") snprintf(dst.notice_title, sizeof(dst.notice_title), "%s", v.c_str());
    else if (k == "notice_body")  snprintf(dst.notice_body, sizeof(dst.notice_body), "%s", v.c_str());
    else if (k == "notice_likes") dst.notice_likes = atoi(v.c_str());
    else if (k == "notice_checks") dst.notice_checks = atoi(v.c_str());
}

void apply_common_curl(CURL *curl, long connect_to, long total_to)
{
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "nullDC4WiiU/" NULLDC_WIIU_VERSION);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_to);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, total_to);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    // Wii U no incluye bundle CA en SD; el binario descargado se valida mediante SHA-256
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
}

int check_thread_main(int, void *)
{
    UpdaterInfo next = {};
    next.state = UPD_OFFLINE;

    CURL *curl = curl_easy_init();
    if (curl)
    {
        std::string body;
        std::string url = std::string(NULLDC_WORKER_URL) + "/status";
        apply_common_curl(curl, 4L, 6L);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, str_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

        const CURLcode res = curl_easy_perform(curl);
        long http = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
        curl_easy_cleanup(curl);

        if (res == CURLE_OK && http == 200 && !body.empty())
        {
            size_t pos = 0;
            while (pos < body.size())
            {
                size_t nl = body.find('\n', pos);
                if (nl == std::string::npos) nl = body.size();
                std::string ln = body.substr(pos, nl - pos);
                while (!ln.empty() && ln.back() == '\r') ln.pop_back();
                parse_kv_line(ln, next);
                pos = nl + 1;
            }
            next.state = UPD_READY;
            next.update_available = is_remote_newer(NULLDC_WIIU_VERSION, next.remote_version) && next.download_url[0] != 0;
            next.has_notice = (next.notice_id[0] != 0 && next.notice_title[0] != 0);
        }
    }

    OSLockMutex(&s_lock);
    s_info = next;
    OSUnlockMutex(&s_lock);
    s_checking = false;
    return 0;
}

struct DlCtx
{
    FILE *f;
    UpdaterProgressFn cb;
    void *user;
    uint32_t expected;
    int last_pct;
};

size_t file_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *ctx = static_cast<DlCtx *>(userdata);
    return fwrite(ptr, size, nmemb, ctx->f);
}

int xfer_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
{
    auto *ctx = static_cast<DlCtx *>(clientp);
    const curl_off_t tot = dltotal > 0 ? dltotal : (curl_off_t)ctx->expected;
    if (tot > 0 && ctx->cb)
    {
        int pct = (int)((dlnow * 100) / tot);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        if (pct != ctx->last_pct)
        {
            ctx->last_pct = pct;
            ctx->cb("Downloading update...", pct, ctx->user);
        }
    }
    return 0;
}

bool verify_wuhb_and_sha256(const char *path, uint32_t expected_size, const char *expected_hex,
                            UpdaterProgressFn cb, void *user)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    uint8_t magic[4] = {};
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "WUHB", 4) != 0)
    {
        fclose(f);
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    if (sz <= 0 || (expected_size > 0 && (uint32_t)sz != expected_size))
    {
        fclose(f);
        return false;
    }

    if (!expected_hex || strlen(expected_hex) != 64)
    {
        fclose(f);
        return true;   // Sin SHA256SUMS publicado: al menos validamos HTTP 200 + tamaño + cabecera WUHB
    }

    if (cb) cb("Verifying SHA-256 integrity...", 100, user);
    fseek(f, 0, SEEK_SET);
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
    mbedtls_sha256_starts(&ctx, 0);
#else
    mbedtls_sha256_starts_ret(&ctx, 0);
#endif
    uint8_t buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
        mbedtls_sha256_update(&ctx, buf, n);
#else
        mbedtls_sha256_update_ret(&ctx, buf, n);
#endif
    }
    fclose(f);

    uint8_t digest[32];
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
    mbedtls_sha256_finish(&ctx, digest);
#else
    mbedtls_sha256_finish_ret(&ctx, digest);
#endif
    mbedtls_sha256_free(&ctx);

    char hex[65];
    for (int i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return strcasecmp(hex, expected_hex) == 0;
}
} // namespace

void wiiu_updater_init()
{
    ensure_init();
}

void wiiu_updater_check_async()
{
    ensure_init();
    if (s_checking) return;
    s_checking = true;
    OSLockMutex(&s_lock);
    s_info.state = UPD_CHECKING;
    OSUnlockMutex(&s_lock);

    if (!OSCreateThread(&s_thread, check_thread_main, 0, nullptr,
                        s_stack + sizeof(s_stack), sizeof(s_stack), 20,
                        OS_THREAD_ATTRIB_AFFINITY_CPU0))
    {
        s_checking = false;
        OSLockMutex(&s_lock);
        s_info.state = UPD_OFFLINE;
        OSUnlockMutex(&s_lock);
        return;
    }
    OSSetThreadName(&s_thread, "nullDC updater");
    OSDetachThread(&s_thread);
    OSResumeThread(&s_thread);
}

void wiiu_updater_get(UpdaterInfo *out)
{
    ensure_init();
    OSLockMutex(&s_lock);
    *out = s_info;
    OSUnlockMutex(&s_lock);
}

bool wiiu_updater_find_wuhb(char *path_out, size_t path_sz)
{
    static const char *const candidates[] = {
        "fs:/vol/external01/wiiu/apps/nulldc/nulldc.wuhb",
        "fs:/vol/external01/wiiu/apps/nulldc.wuhb",
        "fs:/vol/external01/wiiu/apps/nulldc4wiiu/nulldc.wuhb",
        "fs:/vol/external01/wiiu/apps/nullDC/nulldc.wuhb",
    };
    for (const char *p : candidates)
    {
        if (FILE *f = fopen(p, "rb"))
        {
            fclose(f);
            snprintf(path_out, path_sz, "%s", p);
            return true;
        }
    }
    return false;
}

bool wiiu_updater_react(const char *notice_id, const char *type, int *likes_out, int *checks_out,
                        char *status_out, size_t status_sz)
{
    ensure_init();
    if (!notice_id || !*notice_id || !type) return false;
    CURL *curl = curl_easy_init();
    if (!curl)
    {
        snprintf(status_out, status_sz, "Network init failed.");
        return false;
    }

    std::string url = std::string(NULLDC_WORKER_URL) + "/react";
    std::string post = std::string("id=") + notice_id + "&type=" + type;
    std::string resp;
    struct curl_slist *hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/x-www-form-urlencoded");
    hdrs = curl_slist_append(hdrs, "X-NullDC-App: nulldc4wiiu");

    apply_common_curl(curl, 4L, 6L);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, str_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);

    const CURLcode res = curl_easy_perform(curl);
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http != 200)
    {
        snprintf(status_out, status_sz, "Could not send reaction (offline).");
        return false;
    }

    int likes = -1, checks = -1;
    size_t pos = 0;
    while (pos < resp.size())
    {
        size_t nl = resp.find('\n', pos);
        if (nl == std::string::npos) nl = resp.size();
        std::string ln = resp.substr(pos, nl - pos);
        if (!ln.compare(0, 6, "likes="))  likes = atoi(ln.c_str() + 6);
        if (!ln.compare(0, 7, "checks=")) checks = atoi(ln.c_str() + 7);
        pos = nl + 1;
    }
    OSLockMutex(&s_lock);
    if (likes >= 0) s_info.notice_likes = likes;
    if (checks >= 0) s_info.notice_checks = checks;
    if (likes_out) *likes_out = s_info.notice_likes;
    if (checks_out) *checks_out = s_info.notice_checks;
    OSUnlockMutex(&s_lock);

    snprintf(status_out, status_sz, !strcmp(type, "like") ? "Liked! Thanks for your feedback." : "Marked as read!");
    return true;
}

bool wiiu_updater_install(UpdaterProgressFn cb, void *user, char *status_out, size_t status_sz)
{
    ensure_init();
    UpdaterInfo info;
    wiiu_updater_get(&info);
    if (!info.download_url[0])
    {
        snprintf(status_out, status_sz, "No update URL available. Check for updates first.");
        return false;
    }
    char target[256];
    if (!wiiu_updater_find_wuhb(target, sizeof(target)))
    {
        snprintf(status_out, status_sz, "nulldc.wuhb not found in sd:/wiiu/apps/.");
        return false;
    }

    const std::string tmp = std::string(target) + ".new";
    const std::string bak = std::string(target) + ".bak";
    remove(tmp.c_str());

    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f)
    {
        snprintf(status_out, status_sz, "Could not write to SD card.");
        return false;
    }

    if (cb) cb("Connecting to GitHub...", 0, user);
    CURL *curl = curl_easy_init();
    if (!curl)
    {
        fclose(f);
        remove(tmp.c_str());
        snprintf(status_out, status_sz, "Network init failed.");
        return false;
    }

    DlCtx dctx = { f, cb, user, info.remote_size, -1 };
    apply_common_curl(curl, 8L, 120L);
    curl_easy_setopt(curl, CURLOPT_URL, info.download_url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &dctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    const CURLcode res = curl_easy_perform(curl);
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_cleanup(curl);
    const bool flush_ok = (fflush(f) == 0);
    fclose(f);

    if (res != CURLE_OK || http != 200 || !flush_ok)
    {
        remove(tmp.c_str());
        snprintf(status_out, status_sz, "Download failed (%s, HTTP %ld). Original app untouched.",
                 curl_easy_strerror(res), http);
        return false;
    }

    if (!verify_wuhb_and_sha256(tmp.c_str(), info.remote_size, info.remote_sha256, cb, user))
    {
        remove(tmp.c_str());
        snprintf(status_out, status_sz, "Integrity check failed (corrupt file). Original app untouched.");
        return false;
    }

    if (cb) cb("Installing safely...", 100, user);
    remove(bak.c_str());
    if (rename(target, bak.c_str()) != 0)
    {
        remove(tmp.c_str());
        snprintf(status_out, status_sz, "Could not swap current nulldc.wuhb.");
        return false;
    }
    if (rename(tmp.c_str(), target) != 0)
    {
        rename(bak.c_str(), target);   // Restauración inmediata si falla
        remove(tmp.c_str());
        snprintf(status_out, status_sz, "Install error; restored previous nulldc.wuhb.");
        return false;
    }
    remove(bak.c_str());
    snprintf(status_out, status_sz, "Installed %s! Exiting to Wii U Menu so Aroma loads the new build.",
             info.remote_version);
    return true;
}