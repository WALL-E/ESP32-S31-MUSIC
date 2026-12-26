/*
 * Classic Bluetooth A2DP Source + AVRCP Controller for ESP32-S31.
 * All stack operations are serialized on a dedicated BT application task.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"

#include "app_state.h"
#include "mp3_player.h"
#include "bt_a2dp.h"

#define TAG         "BT_A2DP"
#define TAG_RC      "AVRCP_CT"
#define LOCAL_NAME  "ESP32-S31-HARMAN"

#define TL_GET_CAPS    0
#define TL_SET_VOLUME  1
#define TL_RN_VOLUME   2

/* ---------- Work queue (serializes all BT operations) ---------- */
typedef void (*bt_work_cb_t)(uint16_t event, void *param);

typedef struct {
    bt_work_cb_t cb;
    uint16_t event;
    void *param;
    size_t param_len;
} bt_work_msg_t;

static QueueHandle_t s_work_queue;
static void wifi_yield_suspend(uint16_t event, void *param);
static void wifi_yield_tick(void);

static bool bt_work_dispatch(bt_work_cb_t cb, uint16_t event, void *param, size_t param_len)
{
    /* BT stack not brought up yet (s_work_queue is created late in bt_a2dp_init):
       playback may already start on the onboard speaker before BT is ready. */
    if (!s_work_queue) {
        return false;
    }
    bt_work_msg_t msg = {
        .cb = cb,
        .event = event,
        .param = NULL,
        .param_len = param_len,
    };
    if (param && param_len > 0) {
        msg.param = malloc(param_len);
        if (!msg.param) {
            return false;
        }
        memcpy(msg.param, param, param_len);
    }
    if (xQueueSend(s_work_queue, &msg, pdMS_TO_TICKS(50)) != pdTRUE) {
        free(msg.param);
        return false;
    }
    return true;
}

static void bt_work_task(void *arg)
{
    (void)arg;
    bt_work_msg_t msg;
    for (;;) {
        if (xQueueReceive(s_work_queue, &msg, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (msg.cb) {
                msg.cb(msg.event, msg.param);
            }
            free(msg.param);
        } else {
            /* No BT work for a while: check whether a Wi-Fi portal yield can
               end and the A2DP stream should be resumed. */
            wifi_yield_tick();
        }
    }
}

/* ---------- Plain-data event payloads ---------- */
typedef struct {
    esp_bd_addr_t bda;
    uint32_t cod;
    int32_t rssi;
    bool has_name;
    char name[APP_NAME_MAX];
} disc_res_t;

typedef struct {
    esp_bt_gap_cb_event_t event;
    esp_bt_gap_cb_param_t param;
} gap_evt_t;

typedef struct {
    esp_avrc_ct_cb_event_t event;
    bool connected;
    uint16_t bits;
    uint8_t event_id;
    uint8_t volume;
} avrc_evt_t;

typedef struct {
    char addr[BT_ADDR_STR_LEN];
    char name[APP_NAME_MAX];
    bool auto_try;
} connect_req_t;

/* ---------- Runtime state ---------- */
static esp_a2d_conn_hdl_t s_conn_hdl = 0;
static esp_bd_addr_t s_peer_bda = {0};
static bool s_avrc_connected;
static esp_avrc_rn_evt_cap_mask_t s_avrc_peer_rn_cap;

/* Connect attempt bookkeeping: a request made while an inquiry is running
   is deferred until DISCOVERY_STOPPED, and every attempt is guarded by a
   timeout so bt_state can never stay stuck in CONNECTING. */
#define CONNECT_TIMEOUT_US  (25 * 1000 * 1000)
static bool s_pending_connect;
static esp_bd_addr_t s_pending_bda = {0};
static esp_timer_handle_t s_connect_timer;

static void do_connect(esp_bd_addr_t bda);
static void cmd_connect_timeout(uint16_t event, void *param);
static void connect_timer_start(void);
static void connect_timer_cancel(void);

static void connect_timer_cb(void *arg)
{
    (void)arg;
    bt_work_dispatch(cmd_connect_timeout, 0, NULL, 0);
}

static void connect_timer_start(void)
{
    if (!s_connect_timer) {
        const esp_timer_create_args_t args = {
            .callback = connect_timer_cb,
            .name = "bt_conn_to",
        };
        if (esp_timer_create(&args, &s_connect_timer) != ESP_OK) {
            s_connect_timer = NULL;
            return;
        }
    }
    esp_timer_stop(s_connect_timer);
    esp_timer_start_once(s_connect_timer, CONNECT_TIMEOUT_US);
}

static void connect_timer_cancel(void)
{
    if (s_connect_timer) {
        esp_timer_stop(s_connect_timer);
    }
}

enum {
    MEDIA_IDLE = 0,
    MEDIA_CHECKING,
    MEDIA_STARTING,
    MEDIA_STARTED,
    MEDIA_STOPPING,
};
static int s_media_state = MEDIA_IDLE;
static bool s_want_media_start;
static int s_out_rate = 44100;
static int s_out_channels = 2;

/* ---------- Wi-Fi portal coexistence yield ----------
 * A2DP streaming keeps the classic-BT baseband busy enough that, with this
 * chip's coexistence arbitration, a SoftAP on the same 2.4 GHz radio sees
 * heavy packet loss (measured 60-90% ping loss while media is streaming,
 * 0% loss when the stream is suspended). esp_coex_preference_set() is a
 * no-op stub on esp32s31 and clearing the A2DP coex status bits / tuning the
 * coex scheme did not help either. So instead: while any SoftAP client is
 * associated (plus a short grace period after it leaves), suspend A2DP media
 * with AVDTP SUSPEND and resume it automatically once the client is gone.
 * The Bluetooth ACL link, pairing and speaker stay connected the whole time;
 * only the audio stream is paused while the hotspot is in use. */
#define WIFI_PORTAL_IDLE_MS  1000
static portMUX_TYPE s_wifi_yield_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_wifi_active_ms;
static volatile bool s_wifi_yield;

/* ---------- Helpers ---------- */
static void bda_to_str(const esp_bd_addr_t bda, char *out, size_t size)
{
    snprintf(out, size, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

static bool str_to_bda(const char *str, esp_bd_addr_t bda)
{
    unsigned int v[6];
    if (!str || sscanf(str, "%02x:%02x:%02x:%02x:%02x:%02x",
                       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xff) {
            return false;
        }
        bda[i] = (uint8_t)v[i];
    }
    return true;
}

static void set_output_format(int rate, int channels)
{
    s_out_rate = rate;
    s_out_channels = channels;
    mp3_player_set_output_format(rate, channels);
}

/* ---------- Bonded (paired) device helpers ---------- */
#define BT_NAMES_NVS_NS   "bt_names"
#define BT_NAME_NVS_KEYLEN 13   /* 12 hex chars + NUL */

/* "aa:bb:cc:dd:ee:ff" -> "aabbccddeeff" (NVS keys are limited to 15 chars) */
static void addr_to_key(const char *addr, char *key, size_t key_size)
{
    size_t j = 0;
    for (size_t i = 0; addr[i] && j + 1 < key_size && j < 12; i++) {
        char c = addr[i];
        if (c == ':' || c == '-') {
            continue;
        }
        key[j++] = (char)tolower((unsigned char)c);
    }
    key[j] = '\0';
}

static void save_peer_name(const char *addr, const char *name)
{
    if (!addr || !name || name[0] == '\0') {
        return;
    }
    char key[BT_NAME_NVS_KEYLEN];
    addr_to_key(addr, key, sizeof(key));
    if (key[0] == '\0') {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(BT_NAMES_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_str(h, key, name) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

static void load_peer_name(const char *addr, char *out, size_t out_size)
{
    out[0] = '\0';
    char key[BT_NAME_NVS_KEYLEN];
    addr_to_key(addr, key, sizeof(key));
    if (key[0] == '\0') {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(BT_NAMES_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = out_size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        out[0] = '\0';
    }
    nvs_close(h);
}

/* ---------- Default speaker (auto-connect every 5 s) ---------- */
#define BT_DEFAULT_NVS_NS "bt_default"
static char s_default_addr[BT_ADDR_STR_LEN];
static char s_default_name[APP_NAME_MAX];
static bool s_auto_trying;   /* current connect attempt is the periodic auto one */

static void load_default_device(void)
{
    s_default_addr[0] = '\0';
    s_default_name[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(BT_DEFAULT_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_default_addr);
    if (nvs_get_str(h, "addr", s_default_addr, &len) != ESP_OK) {
        s_default_addr[0] = '\0';
    }
    len = sizeof(s_default_name);
    if (nvs_get_str(h, "name", s_default_name, &len) != ESP_OK) {
        s_default_name[0] = '\0';
    }
    nvs_close(h);
    if (s_default_addr[0] != '\0') {
        ESP_LOGI(TAG, "Default speaker: %s (%s)", s_default_name[0] ? s_default_name : "?", s_default_addr);
    }
}

static void save_default_device(const char *addr, const char *name)
{
    nvs_handle_t h;
    if (nvs_open(BT_DEFAULT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot open NVS to save default speaker");
        return;
    }
    esp_err_t e1 = nvs_set_str(h, "addr", addr);
    esp_err_t e2 = nvs_set_str(h, "name", name ? name : "");
    if (e1 == ESP_OK && e2 == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

static void cmd_set_default(uint16_t event, void *param)
{
    (void)event;
    connect_req_t *req = (connect_req_t *)param;
    esp_bd_addr_t bda;
    if (!str_to_bda(req->addr, bda)) {
        app_state_set_bt_error("蓝牙地址格式无效");
        return;
    }
    char name[APP_NAME_MAX];
    if (req->name[0] != '\0') {
        strncpy(name, req->name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    } else {
        load_peer_name(req->addr, name, sizeof(name));
    }

    char addr[BT_ADDR_STR_LEN];
    strncpy(addr, req->addr, sizeof(addr) - 1);
    addr[sizeof(addr) - 1] = '\0';

    app_state_lock();
    strncpy(s_default_addr, addr, sizeof(s_default_addr) - 1);
    s_default_addr[sizeof(s_default_addr) - 1] = '\0';
    strncpy(s_default_name, name, sizeof(s_default_name) - 1);
    s_default_name[sizeof(s_default_name) - 1] = '\0';
    g_app_state.bt_error[0] = '\0';
    app_state_unlock();

    save_default_device(addr, name);
    save_peer_name(addr, name);
    s_auto_trying = false;
    ESP_LOGI(TAG, "Default speaker set to %s (%s)", name[0] ? name : "?", addr);
}

int bt_a2dp_get_paired(bt_paired_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    app_state_lock();
    int st = g_app_state.bt_state;
    app_state_unlock();
    if (st <= BT_STATE_DISCOVERING) {
        return 0;   /* stack not enabled yet */
    }

    esp_bd_addr_t bdas[BT_PAIRED_MAX];
    int num = BT_PAIRED_MAX;
    if (esp_bt_gap_get_bond_device_list(&num, bdas) != ESP_OK) {
        return 0;
    }
    if (num > BT_PAIRED_MAX) {
        num = BT_PAIRED_MAX;
    }
    if (num > max) {
        num = max;
    }

    char cur_addr[BT_ADDR_STR_LEN] = {0};
    char cur_name[APP_NAME_MAX] = {0};
    app_state_lock();
    strncpy(cur_addr, g_app_state.peer_addr, sizeof(cur_addr) - 1);
    strncpy(cur_name, g_app_state.peer_name, sizeof(cur_name) - 1);
    app_state_unlock();

    int count = 0;
    for (int i = 0; i < num; i++) {
        bt_paired_t *p = &out[count];
        memset(p, 0, sizeof(*p));
        bda_to_str(bdas[i], p->addr, sizeof(p->addr));
        if (cur_name[0] != '\0' && strcasecmp(p->addr, cur_addr) == 0) {
            strncpy(p->name, cur_name, sizeof(p->name) - 1);
        } else {
            load_peer_name(p->addr, p->name, sizeof(p->name));
        }
        count++;
    }
    return count;
}

/* ---------- SBC codec preference negotiation ---------- */
static bool is_one_bit_set_u8(uint8_t v)
{
    return (v != 0) && ((v & (uint8_t)(v - 1)) == 0);
}

static bool check_pref_mcc_against_sink_caps(const esp_a2d_mcc_t *sink_caps, const esp_a2d_mcc_t *pref_mcc)
{
    if (!sink_caps || !pref_mcc || sink_caps->type != pref_mcc->type ||
        pref_mcc->type != ESP_A2D_MCT_SBC) {
        return false;
    }
    const esp_a2d_cie_sbc_t *caps = &sink_caps->cie.sbc_info;
    const esp_a2d_cie_sbc_t *cfg = &pref_mcc->cie.sbc_info;

    if (!is_one_bit_set_u8(cfg->samp_freq) || ((cfg->samp_freq & caps->samp_freq) != cfg->samp_freq)) {
        return false;
    }
    if (!is_one_bit_set_u8(cfg->ch_mode) || ((cfg->ch_mode & caps->ch_mode) != cfg->ch_mode)) {
        return false;
    }
    if (!is_one_bit_set_u8(cfg->block_len) || ((cfg->block_len & caps->block_len) != cfg->block_len)) {
        return false;
    }
    if (!is_one_bit_set_u8(cfg->num_subbands) || ((cfg->num_subbands & caps->num_subbands) != cfg->num_subbands)) {
        return false;
    }
    if (!is_one_bit_set_u8(cfg->alloc_mthd) || ((cfg->alloc_mthd & caps->alloc_mthd) != cfg->alloc_mthd)) {
        return false;
    }
    if (cfg->min_bitpool < caps->min_bitpool || cfg->max_bitpool > caps->max_bitpool ||
        cfg->min_bitpool > cfg->max_bitpool) {
        return false;
    }
    return true;
}

static int sbc_rate_hz(uint8_t sf)
{
    switch (sf) {
    case ESP_A2D_SBC_CIE_SF_48K: return 48000;
    case ESP_A2D_SBC_CIE_SF_44K: return 44100;
    case ESP_A2D_SBC_CIE_SF_32K: return 32000;
    case ESP_A2D_SBC_CIE_SF_16K: return 16000;
    default: return 44100;
    }
}

static int sbc_block_len_hz(uint8_t bl)
{
    switch (bl) {
    case ESP_A2D_SBC_CIE_BLOCK_LEN_16: return 16;
    case ESP_A2D_SBC_CIE_BLOCK_LEN_12: return 12;
    case ESP_A2D_SBC_CIE_BLOCK_LEN_8: return 8;
    case ESP_A2D_SBC_CIE_BLOCK_LEN_4: return 4;
    default: return 0;
    }
}

static int sbc_subbands_cnt(uint8_t sb)
{
    switch (sb) {
    case ESP_A2D_SBC_CIE_NUM_SUBBANDS_8: return 8;
    case ESP_A2D_SBC_CIE_NUM_SUBBANDS_4: return 4;
    default: return 0;
    }
}

/* Apply the SBC stream configuration that the stack actually negotiated */
static void handle_audio_cfg(const esp_a2d_mcc_t *mcc)
{
    if (!mcc || mcc->type != ESP_A2D_MCT_SBC) {
        return;
    }
    const esp_a2d_cie_sbc_t *s = &mcc->cie.sbc_info;
    int rate = sbc_rate_hz(s->samp_freq);
    int channels = (s->ch_mode == ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
    set_output_format(rate, channels);

    const char *mode = (s->ch_mode == ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) ? "JointStereo" :
                       (s->ch_mode == ESP_A2D_SBC_CIE_CH_MODE_STEREO) ? "Stereo" :
                       (s->ch_mode == ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL) ? "DualChannel" :
                       (s->ch_mode == ESP_A2D_SBC_CIE_CH_MODE_MONO) ? "Mono" : "Unknown";
    const char *alloc = (s->alloc_mthd == ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) ? "Loudness" :
                        (s->alloc_mthd == ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR) ? "SNR" : "Unknown";
    int blocks = sbc_block_len_hz(s->block_len);
    int subbands = sbc_subbands_cnt(s->num_subbands);

    app_state_lock();
    g_app_state.a2d_rate = rate;
    g_app_state.a2d_channels = channels;
    strncpy(g_app_state.sbc_mode, mode, sizeof(g_app_state.sbc_mode) - 1);
    g_app_state.sbc_mode[sizeof(g_app_state.sbc_mode) - 1] = '\0';
    g_app_state.sbc_block_len = (uint8_t)blocks;
    g_app_state.sbc_subbands = (uint8_t)subbands;
    strncpy(g_app_state.sbc_alloc, alloc, sizeof(g_app_state.sbc_alloc) - 1);
    g_app_state.sbc_alloc[sizeof(g_app_state.sbc_alloc) - 1] = '\0';
    g_app_state.sbc_bitpool_min = s->min_bitpool;
    g_app_state.sbc_bitpool_max = s->max_bitpool;
    app_state_unlock();

    ESP_LOGI(TAG, "Negotiated SBC: %d Hz, %s (%d ch), %d blocks, %d subbands, bitpool %u..%u, %s alloc",
             rate, mode, channels, blocks, subbands, s->min_bitpool, s->max_bitpool, alloc);
}

static void negotiate_codec(esp_a2d_conn_hdl_t conn_hdl, const esp_a2d_mcc_t *sink_caps)
{
    if (!sink_caps || sink_caps->type != ESP_A2D_MCT_SBC) {
        return;
    }
    const esp_a2d_cie_sbc_t *sink = &sink_caps->cie.sbc_info;

    /* Candidates in descending quality order: 44.1 kHz first (matches the MP3
       source, so no resampling is needed), then 48/32/16 kHz; joint stereo
       before stereo/dual/mono; 16 blocks, 8 subbands, loudness allocation. */
    static const uint8_t rates[] = {
        ESP_A2D_SBC_CIE_SF_44K, ESP_A2D_SBC_CIE_SF_48K,
        ESP_A2D_SBC_CIE_SF_32K, ESP_A2D_SBC_CIE_SF_16K,
    };
    static const uint8_t modes[] = {
        ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO,
        ESP_A2D_SBC_CIE_CH_MODE_STEREO,
        ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL,
        ESP_A2D_SBC_CIE_CH_MODE_MONO,
    };
    static const uint8_t blocks[] = {
        ESP_A2D_SBC_CIE_BLOCK_LEN_16, ESP_A2D_SBC_CIE_BLOCK_LEN_12,
        ESP_A2D_SBC_CIE_BLOCK_LEN_8, ESP_A2D_SBC_CIE_BLOCK_LEN_4,
    };
    static const uint8_t subbands[] = {
        ESP_A2D_SBC_CIE_NUM_SUBBANDS_8, ESP_A2D_SBC_CIE_NUM_SUBBANDS_4,
    };
    static const uint8_t allocs[] = {
        ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS, ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR,
    };

    for (size_t r = 0; r < sizeof(rates); r++) {
        for (size_t m = 0; m < sizeof(modes); m++) {
            for (size_t b = 0; b < sizeof(blocks); b++) {
                for (size_t sb = 0; sb < sizeof(subbands); sb++) {
                    for (size_t a = 0; a < sizeof(allocs); a++) {
                        /* Use the speaker's own bitpool range (capped at the
                           A2DP maximum of 53 for 44.1/48 kHz stereo, 35 mono)
                           so high bitpool is always accepted when supported */
                        uint8_t cap = (modes[m] == ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 35 : 53;
                        uint8_t bp_max = sink->max_bitpool < cap ? sink->max_bitpool : cap;
                        uint8_t bp_min = sink->min_bitpool < 2 ? 2 : sink->min_bitpool;
                        if (bp_max < bp_min) {
                            continue;
                        }
                        esp_a2d_mcc_t pref;
                        memset(&pref, 0, sizeof(pref));
                        pref.type = ESP_A2D_MCT_SBC;
                        pref.cie.sbc_info.samp_freq = rates[r];
                        pref.cie.sbc_info.ch_mode = modes[m];
                        pref.cie.sbc_info.block_len = blocks[b];
                        pref.cie.sbc_info.num_subbands = subbands[sb];
                        pref.cie.sbc_info.alloc_mthd = allocs[a];
                        pref.cie.sbc_info.min_bitpool = bp_min;
                        pref.cie.sbc_info.max_bitpool = bp_max;

                        if (!check_pref_mcc_against_sink_caps(sink_caps, &pref)) {
                            continue;
                        }
                        esp_err_t ret = esp_a2d_source_set_pref_mcc(conn_hdl, &pref);
                        ESP_LOGI(TAG, "Set SBC pref: rate 0x%02x, mode 0x%02x, blocks 0x%02x, subbands 0x%02x, alloc 0x%02x, bitpool %u..%u -> %s",
                                 rates[r], modes[m], blocks[b], subbands[sb], allocs[a],
                                 bp_min, bp_max, esp_err_to_name(ret));
                        if (ret == ESP_OK) {
                            set_output_format(sbc_rate_hz(rates[r]),
                                              (modes[m] == ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2);
                            return;
                        }
                    }
                }
            }
        }
    }
    ESP_LOGW(TAG, "No preferred SBC config matched sink caps (rate 0x%02x mode 0x%02x bitpool %u..%u); trying stack default",
             sink->samp_freq, sink->ch_mode, sink->min_bitpool, sink->max_bitpool);
    set_output_format(44100, 2);
}

/* ---------- Media control ---------- */
static void start_media_internal(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    app_state_lock();
    bool connected = g_app_state.bt_connected;
    app_state_unlock();
    if (!connected) {
        return;
    }
    portENTER_CRITICAL(&s_wifi_yield_mux);
    bool wifi_busy = s_wifi_yield;
    portEXIT_CRITICAL(&s_wifi_yield_mux);
    if (wifi_busy) {
        /* A portal client is using the radio; wifi_yield_tick() will start
           the stream once the portal goes idle. */
        return;
    }
    s_want_media_start = true;
    if (s_media_state == MEDIA_IDLE) {
        esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        ESP_LOGD(TAG, "CHECK_SRC_RDY -> %s", esp_err_to_name(ret));
        if (ret == ESP_OK) {
            s_media_state = MEDIA_CHECKING;
        }
    }
}

static void suspend_media_internal(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    s_want_media_start = false;
    if (s_media_state == MEDIA_STARTED) {
        esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        ESP_LOGD(TAG, "SUSPEND -> %s", esp_err_to_name(ret));
        if (ret == ESP_OK) {
            s_media_state = MEDIA_STOPPING;
        }
    }
}

static void a2d_media_ctrl_ack_handler(uint16_t event, void *param)
{
    (void)event;
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;
    esp_a2d_media_ctrl_t cmd = a2d->media_ctrl_stat.cmd;
    bool ok = (a2d->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS);
    ESP_LOGD(TAG, "media ctrl ack: cmd=%d status=%d", cmd, a2d->media_ctrl_stat.status);

    if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY && ok && s_media_state == MEDIA_CHECKING) {
        if (s_want_media_start) {
            esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
            ESP_LOGD(TAG, "START -> %s", esp_err_to_name(ret));
            s_media_state = (ret == ESP_OK) ? MEDIA_STARTING : MEDIA_IDLE;
        } else {
            s_media_state = MEDIA_IDLE;
        }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
        if (ok) {
            s_media_state = MEDIA_STARTED;
            app_state_lock();
            g_app_state.media_started = true;
            app_state_unlock();
            ESP_LOGI(TAG, "A2DP stream started");
            portENTER_CRITICAL(&s_wifi_yield_mux);
            bool wifi_busy = s_wifi_yield;
            portEXIT_CRITICAL(&s_wifi_yield_mux);
            if (!s_want_media_start || wifi_busy) {
                /* A Wi-Fi portal client became active while START was in
                   flight: suspend again right away. */
                s_want_media_start = false;
                esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
                ESP_LOGI(TAG, "Wi-Fi portal busy -> re-suspend A2DP (%s)", esp_err_to_name(ret));
                if (ret == ESP_OK) {
                    s_media_state = MEDIA_STOPPING;
                } else {
                    s_media_state = MEDIA_IDLE;
                    app_state_lock();
                    g_app_state.media_started = false;
                    app_state_unlock();
                }
            }
        } else {
            s_media_state = MEDIA_IDLE;
        }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND) {
        s_media_state = MEDIA_IDLE;
        app_state_lock();
        g_app_state.media_started = false;
        app_state_unlock();
        if (s_want_media_start) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
            s_media_state = MEDIA_CHECKING;
        }
    }
}

/* ---------- Wi-Fi portal coexistence yield (runs on bt_work_task) ---------- */
static void wifi_yield_suspend(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    portENTER_CRITICAL(&s_wifi_yield_mux);
    bool yielded = s_wifi_yield;
    portEXIT_CRITICAL(&s_wifi_yield_mux);
    if (!yielded) {
        return;
    }
    s_want_media_start = false;
    if (s_media_state == MEDIA_STARTED) {
        esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        ESP_LOGI(TAG, "Wi-Fi portal busy -> suspend A2DP (%s)", esp_err_to_name(ret));
        if (ret == ESP_OK) {
            s_media_state = MEDIA_STOPPING;
        }
    }
    /* MEDIA_CHECKING / MEDIA_STARTING / MEDIA_STOPPING: clearing
       s_want_media_start makes the ack handlers stop or re-suspend. */
}

static void wifi_yield_tick(void)
{
    portENTER_CRITICAL(&s_wifi_yield_mux);
    bool yielded = s_wifi_yield;
    portEXIT_CRITICAL(&s_wifi_yield_mux);
    app_state_lock();
    bool connected = g_app_state.bt_connected;
    bool playing = (g_app_state.player_state == PLAYER_PLAYING);
    int clients = g_app_state.wifi_clients;
    app_state_unlock();

    if (clients > 0) {
        /* Keep the radio with Wi-Fi for as long as a SoftAP client is
           associated (phones/PCs keep probing the captive portal). The
           fallback also catches a client that joined before the BT task was
           up and whose activity callback could not be queued. */
        if (!yielded && connected) {
            portENTER_CRITICAL(&s_wifi_yield_mux);
            s_wifi_yield = true;
            s_wifi_active_ms = (uint32_t)(esp_timer_get_time() / 1000);
            portEXIT_CRITICAL(&s_wifi_yield_mux);
            wifi_yield_suspend(0, NULL);
        }
        return;
    }
    if (!yielded) {
        return;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_wifi_yield_mux);
    bool idle = ((uint32_t)(now - s_wifi_active_ms) >= WIFI_PORTAL_IDLE_MS);
    if (idle) {
        s_wifi_yield = false;
    }
    portEXIT_CRITICAL(&s_wifi_yield_mux);
    if (!idle) {
        return;
    }
    if (connected && playing) {
        ESP_LOGI(TAG, "Wi-Fi portal idle -> resume A2DP");
        start_media_internal(0, NULL);
    }
}

/* ---------- Discovery result ---------- */
static void add_discovered_device(const disc_res_t *res)
{
    char addr[BT_ADDR_STR_LEN];
    bda_to_str(res->bda, addr, sizeof(addr));

    bool audio = false;
    if (esp_bt_gap_is_valid_cod(res->cod)) {
        uint32_t srvc = esp_bt_gap_get_cod_srvc(res->cod);
        uint32_t major = esp_bt_gap_get_cod_major_dev(res->cod);
        audio = (srvc & ESP_BT_COD_SRVC_RENDERING) || (major == ESP_BT_COD_MAJOR_DEV_AV);
    }

    const char *name = res->has_name ? res->name : "";
    ESP_LOGI(TAG, "Discovered %s (%s) RSSI %" PRId32 " COD 0x%" PRIx32 " audio=%d",
             addr, name, res->rssi, res->cod, audio);

    /* Keep every device that responds to inquiry, even without a name or
       a non-standard COD, so the portal can show what the radio actually saw. */

    app_state_lock();
    for (int i = 0; i < g_app_state.device_count; i++) {
        if (strcmp(g_app_state.devices[i].addr, addr) == 0) {
            if (res->has_name && g_app_state.devices[i].name[0] == '\0') {
                strncpy(g_app_state.devices[i].name, name, sizeof(g_app_state.devices[i].name) - 1);
            }
            if (audio) {
                g_app_state.devices[i].audio_device = true;
            }
            g_app_state.devices[i].rssi = res->rssi;
            app_state_unlock();
            return;
        }
    }
    if (g_app_state.device_count < MAX_BT_DEVICES) {
        bt_device_t *d = &g_app_state.devices[g_app_state.device_count++];
        memset(d, 0, sizeof(*d));
        strcpy(d->addr, addr);
        strncpy(d->name, name, sizeof(d->name) - 1);
        d->rssi = res->rssi;
        d->cod = res->cod;
        d->audio_device = audio;
    }
    app_state_unlock();
}

static void hdl_gap_disc_res(uint16_t event, void *param)
{
    (void)event;
    const disc_res_t *res = (const disc_res_t *)param;
    add_discovered_device(res);
}

static void register_avrc_notification(void)
{
    if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &s_avrc_peer_rn_cap,
                                           ESP_AVRC_RN_VOLUME_CHANGE)) {
        esp_avrc_ct_send_register_notification_cmd(TL_RN_VOLUME, ESP_AVRC_RN_VOLUME_CHANGE, 0);
    }
}

static void hdl_avrc_evt(uint16_t event, void *param)
{
    (void)event;
    avrc_evt_t *e = (avrc_evt_t *)param;
    switch (e->event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        s_avrc_connected = e->connected;
        ESP_LOGI(TAG_RC, "AVRCP CT %s", e->connected ? "connected" : "disconnected");
        if (e->connected) {
            esp_avrc_ct_send_get_rn_capabilities_cmd(TL_GET_CAPS);
        } else {
            s_avrc_peer_rn_cap.bits = 0;
        }
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        s_avrc_peer_rn_cap.bits = (uint16_t)e->bits;
        ESP_LOGI(TAG_RC, "peer RN capabilities: 0x%x", s_avrc_peer_rn_cap.bits);
        register_avrc_notification();
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (e->event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            app_state_lock();
            g_app_state.volume = e->volume;
            app_state_unlock();
            ESP_LOGI(TAG_RC, "speaker volume changed: %u", e->volume);
        }
        register_avrc_notification();
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        ESP_LOGD(TAG_RC, "set absolute volume ack: %u", e->volume);
        break;
    default:
        break;
    }
}

static void hdl_gap_evt(uint16_t event, void *param)
{
    (void)event;
    gap_evt_t *ge = (gap_evt_t *)param;
    esp_bt_gap_cb_event_t ev = ge->event;
    esp_bt_gap_cb_param_t *p = &ge->param;

    switch (ev) {
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            bool was_discovering;
            int found;
            app_state_lock();
            was_discovering = (g_app_state.bt_state == BT_STATE_DISCOVERING);
            if (was_discovering) {
                g_app_state.bt_state = g_app_state.bt_connected ? BT_STATE_CONNECTED : BT_STATE_READY;
            }
            found = g_app_state.device_count;
            app_state_unlock();
            if (was_discovering) {
                ESP_LOGI(TAG, "Discovery done, %d device(s) found", found);
            }
            /* A connect requested while inquiry was running is deferred
               until the inquiry has fully stopped (as the official example does). */
            if (s_pending_connect) {
                s_pending_connect = false;
                ESP_LOGI(TAG, "Inquiry stopped, starting deferred A2DP connect");
                do_connect(s_pending_bda);
            }
        } else if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED) {
            ESP_LOGI(TAG, "Discovery started");
        }
        break;

    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGI(TAG, "BT mode changed: %d", p->mode_chg.mode);
        break;

    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Pairing success: %s", p->auth_cmpl.device_name);
            app_state_lock();
            g_app_state.ssp_code_valid = false;
            app_state_unlock();
        } else {
            ESP_LOGE(TAG, "Pairing failed, status %d", p->auth_cmpl.stat);
            app_state_set_bt_error("配对失败 (status %d)，请重试或先删除旧配对记录", p->auth_cmpl.stat);
            connect_timer_cancel();
            s_pending_connect = false;
            app_state_lock();
            if (g_app_state.bt_state == BT_STATE_CONNECTING) {
                g_app_state.bt_state = BT_STATE_READY;
            }
            app_state_unlock();
        }
        break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        ESP_LOGI(TAG, "Legacy PIN request, replying 0000");
        esp_bt_gap_pin_reply(p->pin_req.bda, true, 4, pin);
        break;
    }

    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP numeric comparison: %06" PRIu32, p->cfm_req.num_val);
        app_state_lock();
        g_app_state.ssp_code = p->cfm_req.num_val;
        g_app_state.ssp_code_valid = true;
        app_state_unlock();
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
        break;

    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP passkey: %06" PRIu32, p->key_notif.passkey);
        app_state_lock();
        g_app_state.ssp_code = p->key_notif.passkey;
        g_app_state.ssp_code_valid = true;
        app_state_unlock();
        break;

    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGW(TAG, "SSP passkey entry requested, replying 000000");
        esp_bt_gap_ssp_passkey_reply(p->key_req.bda, true, 0);
        break;

    default:
        break;
    }
}

static void hdl_a2d_evt(uint16_t event, void *param)
{
    (void)event;
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;
    char addr[BT_ADDR_STR_LEN];

    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        bda_to_str(a2d->conn_stat.remote_bda, addr, sizeof(addr));
        switch (a2d->conn_stat.state) {
        case ESP_A2D_CONNECTION_STATE_CONNECTED:
            connect_timer_cancel();
            s_pending_connect = false;
            s_auto_trying = false;
            s_conn_hdl = a2d->conn_stat.conn_hdl;
            memcpy(s_peer_bda, a2d->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
            ESP_LOGI(TAG, "A2DP connected to %s (hdl %d, mtu %u)",
                     addr, s_conn_hdl, a2d->conn_stat.audio_mtu);
            app_state_lock();
            g_app_state.bt_state = BT_STATE_CONNECTED;
            g_app_state.bt_connected = true;
            strcpy(g_app_state.peer_addr, addr);
            g_app_state.bt_error[0] = '\0';
            g_app_state.ssp_code_valid = false;
            app_state_unlock();
            set_output_format(44100, 2);
            mp3_player_on_bt_connected();
            break;
        case ESP_A2D_CONNECTION_STATE_DISCONNECTED: {
            ESP_LOGI(TAG, "A2DP disconnected from %s (reason %d)", addr, a2d->conn_stat.disc_rsn);
            connect_timer_cancel();
            s_pending_connect = false;
            s_media_state = MEDIA_IDLE;
            s_want_media_start = false;
            portENTER_CRITICAL(&s_wifi_yield_mux);
            s_wifi_yield = false;
            portEXIT_CRITICAL(&s_wifi_yield_mux);
            s_avrc_connected = false;
            bool failed_attempt;
            app_state_lock();
            failed_attempt = (g_app_state.bt_state == BT_STATE_CONNECTING ||
                              g_app_state.bt_state == BT_STATE_DISCONNECTING);
            g_app_state.bt_state = BT_STATE_READY;
            g_app_state.bt_connected = false;
            g_app_state.media_started = false;
            g_app_state.a2d_rate = 0;
            g_app_state.a2d_channels = 0;
            g_app_state.sbc_mode[0] = '\0';
            g_app_state.sbc_block_len = 0;
            g_app_state.sbc_subbands = 0;
            g_app_state.sbc_alloc[0] = '\0';
            g_app_state.sbc_bitpool_min = 0;
            g_app_state.sbc_bitpool_max = 0;
            app_state_unlock();
            if (failed_attempt) {
                if (s_auto_trying) {
                    app_state_set_bt_error("默认设备连接失败 (reason %d)，稍后自动重试", a2d->conn_stat.disc_rsn);
                } else {
                    app_state_set_bt_error("连接失败 (reason %d)，请重试", a2d->conn_stat.disc_rsn);
                }
            }
            s_auto_trying = false;
            mp3_player_on_bt_disconnected();
            break;
        }
        case ESP_A2D_CONNECTION_STATE_CONNECTING:
            ESP_LOGI(TAG, "A2DP connecting to %s ...", addr);
            app_state_lock();
            if (!g_app_state.bt_connected) {
                g_app_state.bt_state = BT_STATE_CONNECTING;
            }
            app_state_unlock();
            break;
        default:
            break;
        }
        break;

    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT:
        negotiate_codec(a2d->a2d_report_snk_codec_caps_stat.conn_hdl,
                        &a2d->a2d_report_snk_codec_caps_stat.mcc);
        break;

    case ESP_A2D_AUDIO_CFG_EVT:
        handle_audio_cfg(&a2d->audio_cfg.mcc);
        break;

    case ESP_A2D_SRC_SET_PREF_MCC_EVT:
        ESP_LOGI(TAG, "set pref mcc status: %d", a2d->a2d_set_pref_mcc_stat.set_status);
        break;

    case ESP_A2D_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "A2DP audio state: %d", a2d->audio_stat.state);
        break;

    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        a2d_media_ctrl_ack_handler(event, param);
        break;

    default:
        break;
    }
}

/* ---------- Commands from HTTP portal ---------- */
static void cmd_start_discovery(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    int st;
    app_state_lock();
    st = g_app_state.bt_state;
    app_state_unlock();
    if (st == BT_STATE_CONNECTING || st == BT_STATE_DISCONNECTING) {
        app_state_set_bt_error("正在连接中，请等待完成或先断开");
        return;
    }
    s_pending_connect = false;
    s_auto_trying = false;
    app_state_lock();
    g_app_state.device_count = 0;
    g_app_state.bt_state = BT_STATE_DISCOVERING;
    app_state_unlock();
    /* 10 x 1.28s ~= 12.8s: shorter inquiry keeps the unavoidable Wi-Fi stall
       (BT inquiry occupies the shared 2.4G radio) as short as possible. */
    esp_err_t ret = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
    ESP_LOGI(TAG, "Start discovery -> %s", esp_err_to_name(ret));
    if (ret != ESP_OK) {
        app_state_set_bt_error("启动扫描失败");
        app_state_lock();
        g_app_state.bt_state = BT_STATE_READY;
        app_state_unlock();
    }
}

static void do_connect(esp_bd_addr_t bda)
{
    app_state_lock();
    bool was_connected = g_app_state.bt_connected;
    app_state_unlock();
    if (was_connected) {
        /* Drop the previous link before opening a new one. */
        s_want_media_start = false;
        esp_a2d_source_disconnect(s_peer_bda);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    memcpy(s_peer_bda, bda, ESP_BD_ADDR_LEN);
    s_media_state = MEDIA_IDLE;
    s_want_media_start = false;
    app_state_lock();
    g_app_state.bt_state = BT_STATE_CONNECTING;
    app_state_unlock();

    esp_err_t ret = esp_a2d_source_connect(bda);
    char addr[BT_ADDR_STR_LEN];
    bda_to_str(bda, addr, sizeof(addr));
    ESP_LOGI(TAG, "A2DP connect to %s -> %s", addr, esp_err_to_name(ret));
    if (ret != ESP_OK) {
        app_state_set_bt_error("连接请求失败 (%s)", esp_err_to_name(ret));
        app_state_lock();
        g_app_state.bt_state = BT_STATE_READY;
        app_state_unlock();
        return;
    }
    connect_timer_start();
}

static void cmd_connect(uint16_t event, void *param)
{
    (void)event;
    connect_req_t *req = (connect_req_t *)param;
    esp_bd_addr_t bda;
    if (!str_to_bda(req->addr, bda)) {
        app_state_set_bt_error("蓝牙地址格式无效");
        return;
    }

    int st;
    bool same_peer;
    s_auto_trying = req->auto_try;
    app_state_lock();
    st = g_app_state.bt_state;
    same_peer = (strcasecmp(g_app_state.peer_addr, req->addr) == 0);
    if (st == BT_STATE_CONNECTING && same_peer) {
        /* Repeated tap on the same speaker while a connect is in flight */
        app_state_unlock();
        return;
    }
    strncpy(g_app_state.peer_addr, req->addr, sizeof(g_app_state.peer_addr) - 1);
    g_app_state.peer_addr[sizeof(g_app_state.peer_addr) - 1] = '\0';
    strncpy(g_app_state.peer_name, req->name, sizeof(g_app_state.peer_name) - 1);
    g_app_state.peer_name[sizeof(g_app_state.peer_name) - 1] = '\0';
    g_app_state.bt_error[0] = '\0';
    g_app_state.ssp_code_valid = false;
    app_state_unlock();
    /* Remember the friendly name so the paired list can show it after reboot */
    save_peer_name(req->addr, req->name);

    if (st == BT_STATE_DISCOVERING) {
        /* Inquiry occupies the radio; cancel it first and let
           DISCOVERY_STOPPED trigger do_connect (same order as the official
           a2dp_source example). */
        memcpy(s_pending_bda, bda, ESP_BD_ADDR_LEN);
        s_pending_connect = true;
        esp_err_t ret = esp_bt_gap_cancel_discovery();
        ESP_LOGI(TAG, "Connect requested during inquiry, cancel discovery -> %s", esp_err_to_name(ret));
        if (ret == ESP_OK) {
            connect_timer_start();
        } else {
            s_pending_connect = false;
            do_connect(bda);
        }
        return;
    }
    s_pending_connect = false;
    do_connect(bda);
}

static void cmd_connect_timeout(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    app_state_lock();
    bool connecting = (g_app_state.bt_state == BT_STATE_CONNECTING);
    app_state_unlock();
    if (!connecting) {
        return;
    }
    ESP_LOGW(TAG, "Connect attempt timed out");
    if (s_pending_connect) {
        s_pending_connect = false;
        esp_bt_gap_cancel_discovery();
    }
    esp_a2d_source_disconnect(s_peer_bda);
    app_state_lock();
    g_app_state.bt_state = BT_STATE_READY;
    app_state_unlock();
    if (s_auto_trying) {
        app_state_set_bt_error("默认设备未响应，稍后自动重试");
    } else {
        app_state_set_bt_error("连接超时，请检查音响是否进入配对模式");
    }
    s_auto_trying = false;
}

static void cmd_disconnect(uint16_t event, void *param)
{
    (void)event;
    (void)param;
    s_auto_trying = false;
    app_state_lock();
    bool connected = g_app_state.bt_connected;
    int st = g_app_state.bt_state;
    app_state_unlock();
    if (connected) {
        s_want_media_start = false;
        esp_a2d_source_disconnect(s_peer_bda);
        app_state_lock();
        g_app_state.bt_state = BT_STATE_DISCONNECTING;
        app_state_unlock();
    } else if (st == BT_STATE_CONNECTING) {
        ESP_LOGI(TAG, "Cancel pending connect");
        connect_timer_cancel();
        if (s_pending_connect) {
            s_pending_connect = false;
            esp_bt_gap_cancel_discovery();
        }
        esp_a2d_source_disconnect(s_peer_bda);
        app_state_lock();
        g_app_state.bt_state = BT_STATE_READY;
        app_state_unlock();
    }
}

static void cmd_set_volume(uint16_t event, void *param)
{
    (void)event;
    uint8_t *vol = (uint8_t *)param;
    uint8_t v = *vol > 127 ? 127 : *vol;
    app_state_lock();
    g_app_state.volume = v;
    bool connected = s_avrc_connected;
    app_state_unlock();
    if (connected) {
        esp_avrc_ct_send_set_absolute_volume_cmd(TL_SET_VOLUME, v);
    }
}

/* ---------- Stack callbacks ---------- */
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    if (event == ESP_BT_GAP_DISC_RES_EVT) {
        disc_res_t res;
        memset(&res, 0, sizeof(res));
        memcpy(res.bda, param->disc_res.bda, ESP_BD_ADDR_LEN);
        res.rssi = -129;
        uint8_t *eir = NULL;
        uint8_t eir_name_len = 0;
        uint8_t *eir_name = NULL;

        for (int i = 0; i < param->disc_res.num_prop; i++) {
            esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            if (p->type == ESP_BT_GAP_DEV_PROP_COD && p->val) {
                memcpy(&res.cod, p->val, sizeof(uint32_t));
            } else if (p->type == ESP_BT_GAP_DEV_PROP_RSSI && p->val) {
                memcpy(&res.rssi, p->val, sizeof(int8_t));
            } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && p->val) {
                eir = (uint8_t *)p->val;
            } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && p->val) {
                int len = p->len;
                if (len <= 0) {
                    len = (int)strnlen((const char *)p->val, sizeof(res.name) - 1);
                }
                if (len > (int)sizeof(res.name) - 1) {
                    len = (int)sizeof(res.name) - 1;
                }
                memcpy(res.name, p->val, len);
                res.name[len] = '\0';
                res.has_name = true;
            }
        }
        if (eir) {
            eir_name = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &eir_name_len);
            if (!eir_name) {
                eir_name = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &eir_name_len);
            }
            if (eir_name && eir_name_len > 0) {
                if (eir_name_len > sizeof(res.name) - 1) {
                    eir_name_len = sizeof(res.name) - 1;
                }
                memcpy(res.name, eir_name, eir_name_len);
                res.name[eir_name_len] = '\0';
                res.has_name = true;
            }
        }
        bt_work_dispatch(hdl_gap_disc_res, event, &res, sizeof(res));
        return;
    }

    gap_evt_t ge = { .event = event };
    memcpy(&ge.param, param, sizeof(ge.param));
    bt_work_dispatch(hdl_gap_evt, event, &ge, sizeof(ge));
}

static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    /* Only dispatch events whose payloads are plain data (no pointers) */
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
    case ESP_A2D_AUDIO_STATE_EVT:
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT:
    case ESP_A2D_AUDIO_CFG_EVT:
    case ESP_A2D_SRC_SET_PREF_MCC_EVT:
        bt_work_dispatch(hdl_a2d_evt, event, param, sizeof(esp_a2d_cb_param_t));
        break;
    default:
        break;
    }
}

static int32_t bt_app_a2d_data_cb(uint8_t *data, int32_t len)
{
    return mp3_player_read_pcm(data, len);
}

static void bt_app_rc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    avrc_evt_t e = { .event = event };
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        e.connected = param->conn_stat.connected;
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        e.bits = param->get_rn_caps_rsp.evt_set.bits;
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        e.event_id = param->change_ntf.event_id;
        e.volume = param->change_ntf.event_parameter.volume;
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        e.volume = param->set_volume_rsp.volume;
        break;
    default:
        return;
    }
    bt_work_dispatch(hdl_avrc_evt, event, &e, sizeof(e));
}

static void hdl_stack_up(uint16_t event, void *param)
{
    (void)event;
    (void)param;

    esp_err_t ret;
    esp_bt_gap_set_device_name(LOCAL_NAME);
    esp_bt_gap_register_callback(bt_app_gap_cb);

    ret = esp_avrc_ct_init();
    ESP_LOGI(TAG_RC, "AVRCP CT init: %s", esp_err_to_name(ret));
    esp_avrc_ct_register_callback(bt_app_rc_ct_cb);

    ret = esp_a2d_source_init();
    ESP_LOGI(TAG, "A2DP source init: %s", esp_err_to_name(ret));
    esp_a2d_register_callback(&bt_app_a2d_cb);
    esp_a2d_source_register_data_callback(bt_app_a2d_data_cb);

    /* Only this device initiates connections to speakers */
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    char own_addr[BT_ADDR_STR_LEN];
    bda_to_str(esp_bt_dev_get_address(), own_addr, sizeof(own_addr));
    ESP_LOGI(TAG, "Local BT address: %s, name: %s", own_addr, LOCAL_NAME);

    app_state_lock();
    g_app_state.bt_state = BT_STATE_READY;
    app_state_unlock();
}

/* Every 5 seconds: if a default speaker is configured and we are not
   connected to it, launch a connect attempt (never while scanning or while
   another connect/disconnect is already in flight). */
static void bt_auto_connect_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        char addr[BT_ADDR_STR_LEN];
        char name[APP_NAME_MAX];
        bt_a2dp_get_default(addr, sizeof(addr), name, sizeof(name));
        if (addr[0] == '\0') {
            continue;
        }

        int st;
        bool connected;
        char peer[BT_ADDR_STR_LEN];
        app_state_lock();
        st = g_app_state.bt_state;
        connected = g_app_state.bt_connected;
        strncpy(peer, g_app_state.peer_addr, sizeof(peer) - 1);
        peer[sizeof(peer) - 1] = '\0';
        app_state_unlock();

        if (connected && strcasecmp(peer, addr) == 0) {
            s_auto_trying = false;
            continue;
        }
        if (st != BT_STATE_READY && st != BT_STATE_CONNECTED) {
            continue;
        }

        ESP_LOGI(TAG, "Auto-connect default speaker %s (%s)", addr, name[0] ? name : "?");
        connect_req_t req;
        memset(&req, 0, sizeof(req));
        strncpy(req.addr, addr, sizeof(req.addr) - 1);
        strncpy(req.name, name, sizeof(req.name) - 1);
        req.auto_try = true;
        if (!bt_work_dispatch(cmd_connect, 0, &req, sizeof(req))) {
            s_auto_trying = false;
        }
    }
}

/* ---------- Public API ---------- */
void bt_a2dp_init(void)
{
    /* NVS is initialized in app_main before Wi-Fi and BT */
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    load_default_device();

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bluedroid_cfg.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO; /* DisplayYesNo for SSP numeric comparison */
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));

    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code;
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    s_work_queue = xQueueCreate(16, sizeof(bt_work_msg_t));
    xTaskCreate(bt_work_task, "bt_app", 4096, NULL, 10, NULL);
    bt_work_dispatch(hdl_stack_up, 0, NULL, 0);
    xTaskCreate(bt_auto_connect_task, "bt_auto_conn", 3072, NULL, 4, NULL);
}

void bt_a2dp_set_default(const char *addr_str, const char *name)
{
    connect_req_t req;
    memset(&req, 0, sizeof(req));
    strncpy(req.addr, addr_str ? addr_str : "", sizeof(req.addr) - 1);
    if (name) {
        strncpy(req.name, name, sizeof(req.name) - 1);
    }
    bt_work_dispatch(cmd_set_default, 0, &req, sizeof(req));
}

void bt_a2dp_get_default(char *addr, size_t addr_size, char *name, size_t name_size)
{
    app_state_lock();
    if (addr && addr_size > 0) {
        strncpy(addr, s_default_addr, addr_size - 1);
        addr[addr_size - 1] = '\0';
    }
    if (name && name_size > 0) {
        strncpy(name, s_default_name, name_size - 1);
        name[name_size - 1] = '\0';
    }
    app_state_unlock();
}

void bt_a2dp_start_discovery(void)
{
    bt_work_dispatch(cmd_start_discovery, 0, NULL, 0);
}

void bt_a2dp_connect(const char *addr_str, const char *name)
{
    connect_req_t req;
    memset(&req, 0, sizeof(req));
    strncpy(req.addr, addr_str ? addr_str : "", sizeof(req.addr) - 1);
    if (name) {
        strncpy(req.name, name, sizeof(req.name) - 1);
    }
    bt_work_dispatch(cmd_connect, 0, &req, sizeof(req));
}

void bt_a2dp_disconnect(void)
{
    bt_work_dispatch(cmd_disconnect, 0, NULL, 0);
}

void bt_a2dp_set_volume(uint8_t volume)
{
    bt_work_dispatch(cmd_set_volume, 0, &volume, sizeof(volume));
}

void bt_a2dp_media_start(void)
{
    bt_work_dispatch(start_media_internal, 0, NULL, 0);
}

void bt_a2dp_media_suspend(void)
{
    bt_work_dispatch(suspend_media_internal, 0, NULL, 0);
}

void bt_a2dp_wifi_activity(void)
{
    if (!s_work_queue) {
        return;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool need_dispatch = false;
    portENTER_CRITICAL(&s_wifi_yield_mux);
    s_wifi_active_ms = now;
    if (!s_wifi_yield) {
        s_wifi_yield = true;
        need_dispatch = true;
    }
    portEXIT_CRITICAL(&s_wifi_yield_mux);
    if (need_dispatch) {
        bt_work_dispatch(wifi_yield_suspend, 0, NULL, 0);
    }
}

void bt_a2dp_get_pcm_format(int *sample_rate, int *channels)
{
    if (sample_rate) { *sample_rate = s_out_rate; }
    if (channels) { *channels = s_out_channels; }
}
