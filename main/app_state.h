#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MAX_BT_DEVICES  20
#define MAX_SONGS       64
#define APP_NAME_MAX    128
#define APP_PATH_MAX    256
#define BT_ADDR_STR_LEN 18

typedef enum {
    BT_STATE_IDLE = 0,
    BT_STATE_DISCOVERING,
    BT_STATE_READY,          /* stack up, no peer */
    BT_STATE_CONNECTING,
    BT_STATE_CONNECTED,
    BT_STATE_DISCONNECTING,
} app_bt_state_t;

typedef enum {
    PLAYER_IDLE = 0,
    PLAYER_LOADING,
    PLAYER_PLAYING,
    PLAYER_PAUSED,
    PLAYER_STOPPED,
    PLAYER_ERROR,
} app_player_state_t;

typedef struct {
    char addr[BT_ADDR_STR_LEN];
    char name[APP_NAME_MAX];
    int32_t rssi;
    uint32_t cod;
    bool audio_device;
} bt_device_t;

typedef struct {
    char name[APP_NAME_MAX];
    char path[APP_PATH_MAX];
    uint32_t size;
} song_t;

typedef struct {
    /* Ethernet (static IP, direct PC link) */
    char eth_ip[16];
    bool eth_link_up;

    /* Wi-Fi open SoftAP + captive portal */
    bool wifi_ap_active;
    char wifi_ip[16];
    int wifi_clients;

    /* USB flash drive (MP3 source) */
    bool usb_mounted;

    /* Bluetooth */
    app_bt_state_t bt_state;
    char peer_addr[BT_ADDR_STR_LEN];
    char peer_name[APP_NAME_MAX];
    bool bt_connected;
    bool media_started;
    bt_device_t devices[MAX_BT_DEVICES];
    int device_count;
    uint32_t ssp_code;
    bool ssp_code_valid;
    char bt_error[64];

    /* Player */
    app_player_state_t player_state;
    song_t songs[MAX_SONGS];
    int song_count;
    uint32_t lib_ver;       /* bumped whenever songs[] changes; clients refetch on change */
    int current_song;
    char current_song_name[APP_NAME_MAX];
    uint8_t volume;         /* AVRCP absolute volume 0..127 */
    uint32_t elapsed_sec;
    uint32_t duration_sec;
    uint32_t underflows;
    uint32_t pcm_frames_played;

    /* Negotiated A2DP SBC stream info (for display / diagnostics) */
    int a2d_rate;
    int a2d_channels;
    char sbc_mode[16];      /* JointStereo / Stereo / DualChannel / Mono */
    uint8_t sbc_block_len;  /* 16 / 12 / 8 / 4 */
    uint8_t sbc_subbands;   /* 8 / 4 */
    char sbc_alloc[12];     /* Loudness / SNR */
    uint8_t sbc_bitpool_min;
    uint8_t sbc_bitpool_max;

    /* HTTP upload to the USB drive (upload server on port 8081) */
    bool uploading;
    char upload_name[APP_NAME_MAX];
    uint32_t upload_total;
    uint32_t upload_received;
    uint64_t usb_free_bytes;
    uint64_t usb_total_bytes;
} app_state_t;

extern app_state_t g_app_state;
extern SemaphoreHandle_t g_state_mutex;

void app_state_init(void);
static inline void app_state_lock(void) { xSemaphoreTake(g_state_mutex, portMAX_DELAY); }
static inline void app_state_unlock(void) { xSemaphoreGive(g_state_mutex); }

/* Helpers (safe to call with or without lock held) */
void app_state_set_bt_error(const char *fmt, ...);
