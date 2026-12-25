#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MP3_MOUNT_POINT "/usb"

void mp3_player_init(void);

/* Rescan MP3 / FLAC files in the USB drive root directory */
void mp3_player_scan(void);

/* Request an in-place library refresh (executed on the decoder task).
   Newly added files are appended without interrupting the current song. */
void mp3_player_refresh_library(void);

/* Called by the USB drive module when a U disk is mounted / removed */
void mp3_player_on_media_ready(void);
void mp3_player_on_media_removed(void);

/* Playback commands (non-blocking, executed by the decoder task) */
void mp3_player_play_index(int index);
void mp3_player_play_path(const char *path);
void mp3_player_pause(void);
void mp3_player_resume(void);
void mp3_player_stop(void);
void mp3_player_next(void);
void mp3_player_prev(void);

/* Called by the Bluetooth module */
void mp3_player_on_bt_connected(void);
void mp3_player_on_bt_disconnected(void);
void mp3_player_set_output_format(int sample_rate, int channels);

/* A2DP source PCM data callback: fill up to len bytes, return bytes produced */
int32_t mp3_player_read_pcm(uint8_t *data, int32_t len);
