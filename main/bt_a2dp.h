#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_bt_defs.h"

void bt_a2dp_init(void);

/* Portal-facing commands (non-blocking) */
void bt_a2dp_start_discovery(void);
void bt_a2dp_connect(const char *addr_str, const char *name);
void bt_a2dp_disconnect(void);
void bt_a2dp_set_volume(uint8_t volume);

/* Media control called by the player */
void bt_a2dp_media_start(void);
void bt_a2dp_media_suspend(void);

/* Wi-Fi portal coexistence yield: call when a SoftAP client associates or
   exchanges traffic (DNS, HTTP, upload). While at least one SoftAP client is
   associated (plus a short grace period) the A2DP media stream is suspended
   (the ACL link stays up) so the shared 2.4 GHz radio serves Wi-Fi; playback
   resumes automatically after the last client disconnects. */
void bt_a2dp_wifi_activity(void);

#define BT_PAIRED_MAX   8

typedef struct {
    char addr[18];
    char name[64];
} bt_paired_t;

/* Returns the number of bonded (paired) devices, newest info filled in out[] */
int bt_a2dp_get_paired(bt_paired_t *out, int max);

/* Default speaker: persisted in NVS, auto-connected every 5 seconds */
void bt_a2dp_set_default(const char *addr_str, const char *name);
void bt_a2dp_get_default(char *addr, size_t addr_size, char *name, size_t name_size);

/* Returns the negotiated A2DP PCM output format */
void bt_a2dp_get_pcm_format(int *sample_rate, int *channels);
