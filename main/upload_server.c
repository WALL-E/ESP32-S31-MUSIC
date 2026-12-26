/*
 * Music upload endpoint for the web portal.
 *
 * The portal server (port 80) serves short JSON requests from a single task,
 * so a multi-megabyte upload there would stall status polling and every other
 * API. This module runs a second esp_http_server instance on port 8081 that
 * only handles file transfers:
 *
 *   PUT|POST /upload?name=<urlencoded>&size=<bytes>
 *   Content-Length: <bytes>
 *   <raw file bytes>
 *
 * The body is streamed in 8 KB chunks into /usb/.upload.tmp, sanity-checked
 * (MP3 / FLAC header), and atomically renamed to a unique name in the U disk
 * root. While music is playing the upload is throttled so USB bus contention
 * does not starve the audio ring buffer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_vfs_fat.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "app_state.h"
#include "mp3_player.h"
#include "bt_a2dp.h"
#include "usb_drive.h"
#include "upload_server.h"
#include "wifi_portal.h"

#define TAG "UPLOAD"

#define UPLOAD_PORT             8081
#define UPLOAD_MAX_BYTES        (200U * 1024U * 1024U)
#define UPLOAD_CHUNK            8192
#define UPLOAD_TMP_PATH         "/usb/.upload.tmp"
#define UPLOAD_FREE_RESERVE     (1U * 1024U * 1024U)
#define UPLOAD_ETH_PLAY_KBPS    530     /* Ethernet, playing */
#define UPLOAD_WIFI_PLAY_KBPS   160     /* Wi-Fi, playing: very conservative */
#define UPLOAD_WIFI_IDLE_KBPS   800     /* Wi-Fi, idle, still gentle on coex */
#define UPLOAD_IDLE_TIMEOUT_MS  15000   /* abort when no byte arrives for this long */
#define UPLOAD_MAX_NAME         120     /* bytes, leaving room for " (999)" + NUL */
#define UPLOAD_NAME_MAX_TRIES   999
#define UPLOAD_PROBE_DELAY_MS   3000

static uint8_t *s_buf;
static httpd_handle_t s_server;
static volatile int s_vfs_ops;          /* active FatFS users (upload / free-space probe) */
static volatile bool s_abort;           /* set while the drive is being removed */
static volatile bool s_space_probe_running;

static inline void vfs_op_enter(void)
{
    __atomic_add_fetch(&s_vfs_ops, 1, __ATOMIC_SEQ_CST);
}

static inline void vfs_op_leave(void)
{
    __atomic_sub_fetch(&s_vfs_ops, 1, __ATOMIC_SEQ_CST);
}

/* ---------- app state helpers ---------- */
static void store_space(uint64_t total, uint64_t free_b)
{
    app_state_lock();
    g_app_state.usb_total_bytes = total;
    g_app_state.usb_free_bytes = free_b;
    app_state_unlock();
}

static void clear_upload_state(void)
{
    app_state_lock();
    g_app_state.uploading = false;
    g_app_state.upload_total = 0;
    g_app_state.upload_received = 0;
    g_app_state.upload_name[0] = '\0';
    app_state_unlock();
}

/* ---------- HTTP response helpers ---------- */
static esp_err_t send_json_status(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_err(httpd_req_t *req, const char *status, const char *msg)
{
    char buf[192];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", msg);
    return send_json_status(req, status, buf);
}

static bool upload_from_wifi(httpd_req_t *req);

static esp_err_t options_handler(httpd_req_t *req)
{
    if (upload_from_wifi(req)) {
        bt_a2dp_wifi_activity();
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "PUT, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ---------- filename handling ---------- */
static bool has_ext(const char *name, const char *ext)
{
    size_t nlen = strlen(name);
    size_t elen = strlen(ext);
    if (nlen < elen + 1) {
        return false;
    }
    const char *tail = name + nlen - elen;
    if (tail[-1] != '.') {
        return false;
    }
    for (size_t i = 0; i < elen; i++) {
        if (tolower((unsigned char)tail[i]) != (unsigned char)ext[i]) {
            return false;
        }
    }
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i]; i++) {
        char c = src[i];
        if (c == '%') {
            int hi = hex_val(src[i + 1]);
            int lo = (hi >= 0) ? hex_val(src[i + 2]) : -1;
            if (hi < 0 || lo < 0) {
                return false;
            }
            unsigned char v = (unsigned char)((hi << 4) | lo);
            if (v == 0) {
                return false;
            }
            if (j + 1 >= dst_size) {
                return false;
            }
            dst[j++] = (char)v;
            i += 2;
        } else {
            if (j + 1 >= dst_size) {
                return false;
            }
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
    return true;
}

static bool valid_upload_name(const char *name, const char **why)
{
    size_t len = strlen(name);
    if (len == 0) {
        *why = "缺少文件名";
        return false;
    }
    if (len > UPLOAD_MAX_NAME) {
        *why = "文件名过长（最多约 40 个汉字）";
        return false;
    }
    if (name[0] == '.' || name[len - 1] == ' ' || name[len - 1] == '.') {
        *why = "文件名不合法";
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7F) {
            *why = "文件名包含控制字符";
            return false;
        }
        switch (c) {
        case '/': case '\\': case ':': case '*': case '?':
        case '"': case '<': case '>': case '|':
            *why = "文件名包含非法字符";
            return false;
        default:
            break;
        }
    }
    if (!has_ext(name, "mp3") && !has_ext(name, "flac")) {
        *why = "仅支持 .mp3 / .flac 文件";
        return false;
    }
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) {
        *why = "文件名不合法";
        return false;
    }
    return true;
}

static bool path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* Pick "<name>" or "<name> (1)", "<name> (2)" ... so uploads never overwrite
   an existing file (in particular the one currently being played). */
static bool unique_dest_path(const char *name, char *out, size_t out_size)
{
    if (snprintf(out, out_size, "%s/%s", MP3_MOUNT_POINT, name) >= (int)out_size) {
        return false;
    }
    if (!path_exists(out)) {
        return true;
    }
    const char *dot = strrchr(name, '.');
    int base_len = (int)(dot - name);
    for (int n = 1; n <= UPLOAD_NAME_MAX_TRIES; n++) {
        char cand[APP_NAME_MAX];
        int len = snprintf(cand, sizeof(cand), "%.*s (%d)%s", base_len, name, n, dot);
        if (len <= 0 || len >= (int)sizeof(cand)) {
            continue;
        }
        if (snprintf(out, out_size, "%s/%s", MP3_MOUNT_POINT, cand) >= (int)out_size) {
            return false;
        }
        if (!path_exists(out)) {
            return true;
        }
    }
    return false;
}

/* ---------- content checks ---------- */
static bool verify_audio_magic(const char *path, bool flac)
{
    uint8_t hdr[16];
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }
    size_t n = fread(hdr, 1, sizeof(hdr), fp);
    fclose(fp);
    if (flac) {
        return n >= 4 && memcmp(hdr, "fLaC", 4) == 0;
    }
    if (n >= 3 && memcmp(hdr, "ID3", 3) == 0) {
        return true;
    }
    /* MPEG audio frame sync, allowing a few leading zero bytes */
    for (size_t i = 0; i + 1 < n; i++) {
        if (hdr[i] == 0xFF && (hdr[i + 1] & 0xE0) == 0xE0) {
            return true;
        }
        if (hdr[i] != 0x00) {
            break;
        }
    }
    return false;
}

static bool query_free_space(uint64_t *total, uint64_t *free_b)
{
    uint64_t t = 0, f = 0;
    if (esp_vfs_fat_info(MP3_MOUNT_POINT, &t, &f) != ESP_OK) {
        return false;
    }
    *total = t;
    *free_b = f;
    return true;
}

static bool upload_should_throttle(void)
{
    bool playing;
    app_state_lock();
    playing = g_app_state.bt_connected && (g_app_state.player_state == PLAYER_PLAYING);
    app_state_unlock();
    return playing;
}

/* True when the HTTP client is connected through the Wi-Fi SoftAP subnet
   rather than Ethernet. Wi-Fi shares the 2.4 GHz radio with classic BT, so
   uploads coming through the AP are throttled more conservatively. */
static bool upload_from_wifi(httpd_req_t *req)
{
    return wifi_portal_fd_is_client(httpd_req_to_sockfd(req));
}

/* Pacing after each received chunk, based on its actual size: httpd_req_recv()
   may return far less than 8 KB per call, so a fixed per-call delay would make
   the real rate depend on TCP segmentation. Returns milliseconds to sleep and
   carries the fractional remainder in *acc_us. */
static int upload_pace_delay_ms(bool wifi, bool playing, size_t n, uint32_t *acc_us)
{
    uint32_t kbps;
    if (wifi) {
        kbps = playing ? UPLOAD_WIFI_PLAY_KBPS : UPLOAD_WIFI_IDLE_KBPS;
    } else {
        kbps = playing ? UPLOAD_ETH_PLAY_KBPS : 0;
    }
    if (kbps == 0) {
        *acc_us = 0;
        return 0;
    }
    uint64_t need_us = (uint64_t)n * 1000000ULL / ((uint64_t)kbps * 1024ULL);
    uint64_t total = (uint64_t)*acc_us + need_us;
    int delay_ms = (int)(total / 1000ULL);
    *acc_us = (uint32_t)(total % 1000ULL);
    return delay_ms;
}

static uint32_t upload_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ---------- upload handler ---------- */
static esp_err_t upload_process(httpd_req_t *req)
{
    bool from_wifi = upload_from_wifi(req);
    if (from_wifi) {
        bt_a2dp_wifi_activity();
    }
    if (!usb_drive_is_mounted()) {
        return send_err(req, "503 Service Unavailable", "U 盘未挂载");
    }
    if (s_abort) {
        return send_err(req, "503 Service Unavailable", "U 盘正在移除");
    }

    /* ---- query: name & size ---- */
    char qbuf[512];
    char raw_name[512];
    raw_name[0] = '\0';
    if (httpd_req_get_url_query_len(req) == 0 ||
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) {
        return send_err(req, "400 Bad Request", "缺少文件名参数");
    }
    if (httpd_query_key_value(qbuf, "name", raw_name, sizeof(raw_name)) != ESP_OK ||
        raw_name[0] == '\0') {
        return send_err(req, "400 Bad Request", "缺少文件名参数");
    }
    char size_str[24] = {0};
    if (httpd_query_key_value(qbuf, "size", size_str, sizeof(size_str)) == ESP_OK && size_str[0]) {
        uint64_t declared = strtoull(size_str, NULL, 10);
        if (declared != (uint64_t)req->content_len) {
            return send_err(req, "400 Bad Request", "文件大小与请求不一致");
        }
    }

    if (req->content_len == 0) {
        return send_err(req, "400 Bad Request", "空文件");
    }
    if (req->content_len > UPLOAD_MAX_BYTES) {
        return send_err(req, "413 Payload Too Large", "文件超过 200 MB 上限");
    }
    if (req->content_len < 64) {
        return send_err(req, "400 Bad Request", "文件过小，不是有效的音频文件");
    }

    char name[APP_NAME_MAX];
    if (!url_decode(raw_name, name, sizeof(name))) {
        return send_err(req, "400 Bad Request", "文件名编码无效");
    }
    const char *why = NULL;
    if (!valid_upload_name(name, &why)) {
        return send_err(req, "400 Bad Request", why ? why : "文件名不合法");
    }
    bool is_flac = has_ext(name, "flac");

    /* ---- free space ---- */
    uint64_t free_bytes = 0, total_bytes = 0;
    app_state_lock();
    free_bytes = g_app_state.usb_free_bytes;
    total_bytes = g_app_state.usb_total_bytes;
    app_state_unlock();
    if (total_bytes == 0) {
        if (!query_free_space(&total_bytes, &free_bytes)) {
            return send_err(req, "500 Internal Server Error", "无法读取 U 盘空间信息");
        }
        store_space(total_bytes, free_bytes);
    }
    if (free_bytes < (uint64_t)req->content_len + UPLOAD_FREE_RESERVE) {
        return send_err(req, "507 Insufficient Storage", "U 盘剩余空间不足");
    }

    /* ---- stream body into a temp file ---- */
    FILE *fp = fopen(UPLOAD_TMP_PATH, "wb");
    if (!fp) {
        ESP_LOGE(TAG, "Cannot create %s: %s", UPLOAD_TMP_PATH, strerror(errno));
        return send_err(req, "500 Internal Server Error", "无法在 U 盘创建文件（检查写保护）");
    }

    app_state_lock();
    g_app_state.uploading = true;
    strncpy(g_app_state.upload_name, name, sizeof(g_app_state.upload_name) - 1);
    g_app_state.upload_name[sizeof(g_app_state.upload_name) - 1] = '\0';
    g_app_state.upload_total = (uint32_t)req->content_len;
    g_app_state.upload_received = 0;
    app_state_unlock();

    ESP_LOGI(TAG, "Upload start: '%s' %u bytes via %s", name,
             (unsigned)req->content_len, from_wifi ? "Wi-Fi" : "Ethernet");

    uint32_t start_ms = upload_now_ms();
    uint32_t last_rx_ms = start_ms;
    uint32_t pace_acc_us = 0;
    size_t remaining = req->content_len;
    uint32_t received = 0;
    bool aborted = false;
    bool io_err = false;
    bool net_err = false;
    bool timed_out = false;

    while (remaining > 0) {
        if (s_abort) {
            aborted = true;
            break;
        }
        size_t want = remaining < UPLOAD_CHUNK ? remaining : UPLOAD_CHUNK;
        uint32_t t0 = upload_now_ms();
        int r = httpd_req_recv(req, (char *)s_buf, want);
        uint32_t t1 = upload_now_ms();
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            /* No byte arrived within recv_wait_timeout. Keep the Wi-Fi portal
               yield alive (a pending upload counts as client activity), and give
               up if the peer has been silent for too long (half-open TCP after a
               Wi-Fi client vanished would otherwise hold this handler forever). */
            if (from_wifi) {
                bt_a2dp_wifi_activity();
            }
            if ((uint32_t)(t1 - last_rx_ms) >= UPLOAD_IDLE_TIMEOUT_MS) {
                timed_out = true;
                net_err = true;
                ESP_LOGW(TAG, "Upload stalled: %u/%u bytes, no data for %u ms",
                         (unsigned)received, (unsigned)req->content_len,
                         (unsigned)(t1 - last_rx_ms));
                break;
            }
            continue;
        }
        if (r <= 0) {
            net_err = true;
            ESP_LOGW(TAG, "Upload recv stopped at %u/%u bytes: ret=%d errno=%d",
                     (unsigned)received, (unsigned)req->content_len, r, errno);
            break;
        }
        last_rx_ms = t1;
        if ((uint32_t)(t1 - t0) >= 1000) {
            ESP_LOGW(TAG, "Upload slow chunk: %d bytes in %u ms (%u/%u)",
                     r, (unsigned)(t1 - t0), (unsigned)received, (unsigned)req->content_len);
        }
        size_t wr = fwrite(s_buf, 1, (size_t)r, fp);
        if (wr != (size_t)r) {
            io_err = true;
            ESP_LOGW(TAG, "Upload write failed at %u/%u bytes: wrote %u of %d (errno %d)",
                     (unsigned)received, (unsigned)req->content_len,
                     (unsigned)wr, r, errno);
            break;
        }
        received += (uint32_t)r;
        remaining -= (size_t)r;
        app_state_lock();
        g_app_state.upload_received = received;
        app_state_unlock();
        if (from_wifi) {
            bt_a2dp_wifi_activity();
        }
        int delay_ms = upload_pace_delay_ms(from_wifi, upload_should_throttle(),
                                            (size_t)r, &pace_acc_us);
        if (delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
        }
    }

    uint32_t elapsed_ms = upload_now_ms() - start_ms;
    uint32_t close_t0 = upload_now_ms();
    bool close_ok = (fclose(fp) == 0);
    uint32_t close_ms = upload_now_ms() - close_t0;
    if (!close_ok || close_ms >= 500) {
        ESP_LOGW(TAG, "Upload close took %u ms (ok=%d, errno=%d)",
                 (unsigned)close_ms, close_ok ? 1 : 0, errno);
    }
    fp = NULL;

    if (aborted) {
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        ESP_LOGW(TAG, "Upload aborted (drive removed) at %u/%u bytes, %u ms",
                 (unsigned)received, (unsigned)req->content_len, (unsigned)elapsed_ms);
        return send_err(req, "503 Service Unavailable", "上传被中断（U 盘已移除）");
    }
    if (io_err || !close_ok) {
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        return send_err(req, "507 Insufficient Storage", "写入 U 盘失败（空间不足或 U 盘异常）");
    }
    if (net_err) {
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        ESP_LOGW(TAG, "Upload %s at %u/%u bytes after %u ms",
                 timed_out ? "timed out" : "lost connection",
                 (unsigned)received, (unsigned)req->content_len, (unsigned)elapsed_ms);
        return send_err(req, timed_out ? "408 Request Timeout" : "400 Bad Request",
                        timed_out ? "上传超时，连接已中断" : "连接中断，文件未传完");
    }

    /* ---- validate and commit ---- */
    if (!verify_audio_magic(UPLOAD_TMP_PATH, is_flac)) {
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        return send_err(req, "400 Bad Request",
                        is_flac ? "不是有效的 FLAC 文件" : "不是有效的 MP3 文件");
    }

    char dest[APP_PATH_MAX];
    if (!unique_dest_path(name, dest, sizeof(dest))) {
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        return send_err(req, "409 Conflict", "同名文件过多，请重命名后再上传");
    }
    if (rename(UPLOAD_TMP_PATH, dest) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s failed: %s", UPLOAD_TMP_PATH, dest, strerror(errno));
        remove(UPLOAD_TMP_PATH);
        clear_upload_state();
        return send_err(req, "500 Internal Server Error", "保存文件失败");
    }

    const char *final_name = strrchr(dest, '/');
    final_name = final_name ? final_name + 1 : dest;

    /* Approximate remaining space: FAT allocation rounds up to clusters */
    uint64_t new_free = (free_bytes > (uint64_t)req->content_len)
                            ? (free_bytes - (uint64_t)req->content_len) : 0;
    store_space(total_bytes, new_free);
    clear_upload_state();
    mp3_player_refresh_library();

    ESP_LOGI(TAG, "Uploaded '%s' (%u bytes, %s, %u ms), free ~%llu MB", final_name,
             (unsigned)req->content_len, from_wifi ? "Wi-Fi" : "Ethernet",
             (unsigned)elapsed_ms,
             (unsigned long long)(new_free >> 20));

    char resp[APP_PATH_MAX + 128];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"name\":\"%s\",\"size\":%u,\"free_bytes\":%llu}",
             final_name, (unsigned)req->content_len, (unsigned long long)new_free);
    return send_json_status(req, "200 OK", resp);
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    if (req->method != HTTP_PUT && req->method != HTTP_POST) {
        return send_err(req, "405 Method Not Allowed", "不支持的请求方法");
    }
    vfs_op_enter();
    esp_err_t ret = upload_process(req);
    vfs_op_leave();
    return ret;
}

/* ---------- USB free-space probe ---------- */
static void space_probe_task(void *arg)
{
    (void)arg;
    /* Give the player time to prefill before touching the USB bus */
    vTaskDelay(pdMS_TO_TICKS(UPLOAD_PROBE_DELAY_MS));
    vfs_op_enter();
    if (!s_abort && usb_drive_is_mounted()) {
        uint64_t t = 0, f = 0;
        if (query_free_space(&t, &f)) {
            store_space(t, f);
            ESP_LOGI(TAG, "USB drive space: %llu MB free of %llu MB",
                     (unsigned long long)(f >> 20), (unsigned long long)(t >> 20));
        } else {
            ESP_LOGW(TAG, "Could not read USB drive free space");
        }
    }
    vfs_op_leave();
    s_space_probe_running = false;
    vTaskDelete(NULL);
}

/* ---------- public API ---------- */
void upload_server_init(void)
{
    s_buf = heap_caps_malloc(UPLOAD_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        s_buf = malloc(UPLOAD_CHUNK);
    }
    if (!s_buf) {
        ESP_LOGE(TAG, "No memory for upload buffer");
        return;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = UPLOAD_PORT;
    cfg.ctrl_port = 32769;          /* the portal instance already owns 32768 */
    cfg.max_uri_handlers = 4;
    cfg.max_open_sockets = 2;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    cfg.task_priority = 9;
    cfg.core_id = 1;
    cfg.recv_wait_timeout = 4;
    cfg.send_wait_timeout = 5;

    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start upload server on port %d", UPLOAD_PORT);
        s_server = NULL;
        return;
    }

    httpd_uri_t u_put = { .uri = "/upload", .method = HTTP_PUT, .handler = upload_handler };
    httpd_uri_t u_post = { .uri = "/upload", .method = HTTP_POST, .handler = upload_handler };
    httpd_uri_t u_opt = { .uri = "/upload", .method = HTTP_OPTIONS, .handler = options_handler };
    httpd_register_uri_handler(s_server, &u_put);
    httpd_register_uri_handler(s_server, &u_post);
    httpd_register_uri_handler(s_server, &u_opt);
    ESP_LOGI(TAG, "Upload server started on port %d (max %u MB per file)",
             UPLOAD_PORT, (unsigned)(UPLOAD_MAX_BYTES >> 20));
}

void upload_server_mount_notify(void)
{
    s_abort = false;
    store_space(0, 0);
    if (!s_space_probe_running) {
        s_space_probe_running = true;
        if (xTaskCreate(space_probe_task, "upl_space", 3072, NULL, 2, NULL) != pdPASS) {
            s_space_probe_running = false;
            ESP_LOGW(TAG, "Failed to create space probe task");
        }
    }
}

void upload_server_unmount_notify(void)
{
    s_abort = true;
    for (int i = 0; i < 600 && __atomic_load_n(&s_vfs_ops, __ATOMIC_SEQ_CST) > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (__atomic_load_n(&s_vfs_ops, __ATOMIC_SEQ_CST) > 0) {
        ESP_LOGW(TAG, "Upload still active while unmounting the USB drive");
    }
    clear_upload_state();
    store_space(0, 0);
}
