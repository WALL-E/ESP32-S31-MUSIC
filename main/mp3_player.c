/*
 * Music library (USB flash drive, FatFS at /usb) + streaming MP3 / FLAC
 * decoder -> 16-bit stereo PCM ring buffer.
 * The A2DP source data callback consumes from this ring buffer in real time.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"

#include "minimp3_ex.h"
#include "dr_flac.h"
#include "app_state.h"
#include "bt_a2dp.h"
#include "mp3_player.h"
#include "spk_out.h"

#define TAG "MP3_PLAYER"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RING_FRAMES     65536                    /* 65536 stereo frames ~= 1.49 s @ 44.1 kHz */
#define RING_MASK       (RING_FRAMES - 1)
#define PREFILL_FRAMES  22050                    /* ~0.5 s pre-buffer before starting A2DP stream */
#define DECODE_CHUNK    1152                     /* max samples per MP3 frame */

/* Polyphase FIR resampler used when the MP3 rate differs from the A2DP rate */
#define RS_TAPS         16                       /* input samples per output sample */
#define RS_PHASE_BITS   9
#define RS_PHASES       (1 << RS_PHASE_BITS)     /* 512 fractional phases */

typedef enum {
    CMD_PLAY_INDEX,
    CMD_PLAY_PATH,
    CMD_PAUSE,
    CMD_RESUME,
    CMD_STOP,
    CMD_NEXT,
    CMD_PREV,
    CMD_MEDIA_REMOVED,
    CMD_SHUFFLE_ALL,
    CMD_LIBRARY_REFRESH,
} player_cmd_type_t;

typedef struct {
    player_cmd_type_t type;
    int index;
    char path[APP_PATH_MAX];
} player_cmd_t;

/* ---------- PSRAM PCM ring buffer ---------- */
static int16_t (*s_ring)[2];
static volatile uint32_t s_ring_head;   /* write index */
static volatile uint32_t s_ring_tail;   /* read index */
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_decoder_task;
static QueueHandle_t s_cmd_queue;
static SemaphoreHandle_t s_media_ack;   /* signalled once the decoder stopped touching /usb */
/* Serialises PCM ring reads / output-format changes: the A2DP data callback
   and the onboard speaker task are two possible consumers. */
static SemaphoreHandle_t s_pcm_mutex;

static bool open_song(int index);
static void shuffle_rebuild(int count, int avoid_first);

typedef enum {
    SRC_NONE = 0,
    SRC_MP3,
    SRC_FLAC,
} audio_src_type_t;

static mp3dec_ex_t s_dec;
/* minimp3 keeps the io pointer in dec->io for the lifetime of the stream, so
   the io struct must live in static storage (a stack local gets overwritten
   by later decode frames and the callback pointer turns into garbage). */
static mp3dec_io_t s_io;
static FILE *s_fp;
static bool s_dec_open;
static audio_src_type_t s_src_type = SRC_NONE;
static drflac *s_flac;
static uint64_t s_flac_frames_decoded;
static int s_current_index = -1;
static int s_src_rate = 44100;     /* sample rate of the file being decoded */
static int s_out_rate = 44100;     /* negotiated A2DP sample rate */
static int s_out_channels = 1;     /* stereo for A2DP, mono for onboard speaker */
static bool s_eof;                 /* decoder reached EOF; drain ring before next song */
static int16_t s_last_out[2];      /* last emitted frame, for underrun concealment */
static uint32_t s_last_status_tick;
static int16_t s_decode_chunk[DECODE_CHUNK][2];
static int16_t s_read_chunk[DECODE_CHUNK][2];

/* Shuffle order over all songs in the library (rebuilt for each full cycle).
   Only touched from the decoder task. */
static int s_shuffle[MAX_SONGS];
static int s_shuffle_n;
static int s_shuffle_pos = -1;

/* Resampler state: 16-tap/512-phase windowed-sinc FIR with Q14 coefficients,
   streaming window of RS_TAPS stereo frames, and a Q32 fractional position. */
static int16_t s_rs_coef[RS_PHASES + 1][RS_TAPS];
static int16_t s_rs_win[RS_TAPS][2];
static uint64_t s_rs_acc;
static int s_rs_filt_src = -1;
static int s_rs_filt_out = -1;

static void ring_reset(void)
{
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head = 0;
    s_ring_tail = 0;
    portEXIT_CRITICAL(&s_ring_mux);
}

static uint32_t ring_count(void)
{
    uint32_t n;
    portENTER_CRITICAL(&s_ring_mux);
    n = (s_ring_head - s_ring_tail) & RING_MASK;
    portEXIT_CRITICAL(&s_ring_mux);
    return n;
}

static uint32_t ring_space(void)
{
    return RING_FRAMES - 1 - ring_count();
}

static uint32_t ring_write_frames(const int16_t (*frames)[2], uint32_t n)
{
    uint32_t free_slots = ring_space();
    if (n > free_slots) {
        n = free_slots;
    }
    if (!n) {
        return 0;
    }
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t head = s_ring_head;
    for (uint32_t i = 0; i < n; i++) {
        s_ring[(head + i) & RING_MASK][0] = frames[i][0];
        s_ring[(head + i) & RING_MASK][1] = frames[i][1];
    }
    s_ring_head = (head + n) & RING_MASK;
    portEXIT_CRITICAL(&s_ring_mux);
    return n;
}

static uint32_t ring_read_frames(int16_t (*frames)[2], uint32_t n)
{
    uint32_t avail = ring_count();
    if (n > avail) {
        n = avail;
    }
    if (!n) {
        return 0;
    }
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t tail = s_ring_tail;
    if (frames) {
        for (uint32_t i = 0; i < n; i++) {
            frames[i][0] = s_ring[(tail + i) & RING_MASK][0];
            frames[i][1] = s_ring[(tail + i) & RING_MASK][1];
        }
    }
    s_ring_tail = (tail + n) & RING_MASK;
    portEXIT_CRITICAL(&s_ring_mux);
    return n;
}

/* Read the frame at 'offset' from the current tail without consuming it */
static bool ring_peek_frame_at(uint32_t offset, int16_t out[2])
{
    bool ok = false;
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t count = (s_ring_head - s_ring_tail) & RING_MASK;
    if (offset < count) {
        uint32_t idx = (s_ring_tail + offset) & RING_MASK;
        out[0] = s_ring[idx][0];
        out[1] = s_ring[idx][1];
        ok = true;
    }
    portEXIT_CRITICAL(&s_ring_mux);
    return ok;
}

/* Design the polyphase low-pass kernel for src_rate -> dst_rate.
   Cutoff 0.92 * min(1, dst/src) with a Blackman window: upsampling removes
   spectral images, downsampling prevents aliasing.  Coefficients are Q14 and
   each phase is normalised so its DC gain is exactly unity. */
static void resampler_build_filter(int src_rate, int dst_rate)
{
    if (src_rate == s_rs_filt_src && dst_rate == s_rs_filt_out) {
        return;
    }
    const double half = RS_TAPS / 2.0;
    double fc = (dst_rate < src_rate) ? ((double)dst_rate / (double)src_rate) : 1.0;
    fc *= 0.92;
    for (int p = 0; p <= RS_PHASES; p++) {
        double frac = (double)p / (double)RS_PHASES;
        double h[RS_TAPS];
        double sum = 0.0;
        for (int k = 0; k < RS_TAPS; k++) {
            int j = k - (RS_TAPS / 2 - 1);      /* sample offsets -7 .. +8 */
            double x = (double)j - frac;
            double v = 0.0;
            if (fabs(x) < half) {
                double u = x / half;
                double win = 0.42 + 0.5 * cos(M_PI * u) + 0.08 * cos(2.0 * M_PI * u);
                double a = M_PI * fc * x;
                double sinc = (fabs(a) < 1e-9) ? 1.0 : sin(a) / a;
                v = fc * sinc * win;
            }
            h[k] = v;
            sum += v;
        }
        if (fabs(sum) < 1e-9) {
            sum = 1.0;
        }
        for (int k = 0; k < RS_TAPS; k++) {
            long q = lround(h[k] / sum * 16384.0);
            if (q > 32767) { q = 32767; }
            if (q < -32768) { q = -32768; }
            s_rs_coef[p][k] = (int16_t)q;
        }
    }
    s_rs_filt_src = src_rate;
    s_rs_filt_out = dst_rate;
    ESP_LOGI(TAG, "Resampler: %d Hz -> %d Hz (%d-tap/%d-phase windowed sinc)",
             src_rate, dst_rate, RS_TAPS, RS_PHASES);
}

/* Primer for both paths: reset the resampler window from the frames currently
   buffered in the ring (tail .. tail+8). */
static void resampler_reset_unlocked(void)
{
    if (s_src_rate != s_out_rate) {
        resampler_build_filter(s_src_rate, s_out_rate);
    }
    s_rs_acc = 0;
    s_last_out[0] = 0;
    s_last_out[1] = 0;
    memset(s_rs_win, 0, sizeof(s_rs_win));

    int16_t first[2];
    if (!ring_peek_frame_at(0, first)) {
        return;
    }
    /* Pad the "past" taps with the first frame to avoid a start-up step */
    for (int i = 0; i < RS_TAPS - 1; i++) {
        s_rs_win[i][0] = first[0];
        s_rs_win[i][1] = first[1];
    }
    const int center = RS_TAPS / 2 - 1;         /* window slot holding ring tail */
    for (int i = 0; i < RS_TAPS - center; i++) {
        int16_t f[2];
        if (!ring_peek_frame_at((uint32_t)i, f)) {
            break;
        }
        s_rs_win[center + i][0] = f[0];
        s_rs_win[center + i][1] = f[1];
    }
}

static void resampler_reset(void)
{
    if (s_pcm_mutex) {
        xSemaphoreTake(s_pcm_mutex, portMAX_DELAY);
    }
    resampler_reset_unlocked();
    if (s_pcm_mutex) {
        xSemaphoreGive(s_pcm_mutex);
    }
}

/* Slide the input window by one frame: consume it from the ring and append the
   next look-ahead frame. Returns false when the ring has run dry. */
static bool rs_advance_input(void)
{
    int16_t consumed[1][2];
    if (ring_read_frames(consumed, 1) == 0) {
        return false;
    }
    memmove(&s_rs_win[0][0], &s_rs_win[1][0], sizeof(int16_t) * 2 * (RS_TAPS - 1));
    int16_t nxt[2];
    if (!ring_peek_frame_at(RS_TAPS / 2, nxt)) {
        /* Hold the previous sample for the missing look-ahead */
        nxt[0] = s_rs_win[RS_TAPS - 2][0];
        nxt[1] = s_rs_win[RS_TAPS - 2][1];
    }
    s_rs_win[RS_TAPS - 1][0] = nxt[0];
    s_rs_win[RS_TAPS - 1][1] = nxt[1];
    return true;
}

static void set_player_state(app_player_state_t st)
{
    app_state_lock();
    g_app_state.player_state = st;
    app_state_unlock();
}

static void close_decoder(void)
{
    if (s_dec_open) {
        mp3dec_ex_close(&s_dec);
        s_dec_open = false;
    }
    if (s_flac) {
        drflac_close(s_flac);
        s_flac = NULL;
    }
    s_src_type = SRC_NONE;
    if (s_fp) {
        fclose(s_fp);
        s_fp = NULL;
    }
}

static bool decoder_is_open(void)
{
    return s_dec_open || (s_flac != NULL);
}

/* ---------- decoder streaming IO callbacks ---------- */
static size_t mp3_io_read(void *buf, size_t size, void *user_data)
{
    return fread(buf, 1, size, (FILE *)user_data);
}

static int mp3_io_seek(uint64_t position, void *user_data)
{
    return fseek((FILE *)user_data, (long)position, SEEK_SET);
}

/* dr_flac allocates its decoder state (tens of KB) through these callbacks;
   keep it in PSRAM so the internal RAM stays free for Wi-Fi/BT/DMA stacks. */
static void *flac_alloc_psram(size_t sz, void *user_data)
{
    (void)user_data;
    return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *flac_realloc_psram(void *p, size_t sz, void *user_data)
{
    (void)user_data;
    return heap_caps_realloc(p, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void flac_free_psram(void *p, void *user_data)
{
    (void)user_data;
    heap_caps_free(p);
}

static const drflac_allocation_callbacks s_flac_alloc = {
    .pUserData = NULL,
    .onMalloc = flac_alloc_psram,
    .onRealloc = flac_realloc_psram,
    .onFree = flac_free_psram,
};

static size_t flac_io_read(void *user_data, void *buf, size_t bytes)
{
    return fread(buf, 1, bytes, (FILE *)user_data);
}

static drflac_bool32 flac_io_seek(void *user_data, int offset, drflac_seek_origin origin)
{
    int whence = SEEK_SET;
    if (origin == DRFLAC_SEEK_CUR) {
        whence = SEEK_CUR;
    } else if (origin == DRFLAC_SEEK_END) {
        whence = SEEK_END;
    }
    return (fseek((FILE *)user_data, (long)offset, whence) == 0) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 flac_io_tell(void *user_data, drflac_int64 *cursor)
{
    long pos = ftell((FILE *)user_data);
    if (pos < 0 || !cursor) {
        return DRFLAC_FALSE;
    }
    *cursor = (drflac_int64)pos;
    return DRFLAC_TRUE;
}

/* ---------- Song library ---------- */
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

static bool has_flac_ext(const char *name)
{
    return has_ext(name, "flac");
}

static bool has_audio_ext(const char *name)
{
    return has_ext(name, "mp3") || has_ext(name, "flac");
}

static int song_cmp(const void *a, const void *b)
{
    return strcmp(((const song_t *)a)->name, ((const song_t *)b)->name);
}

static int scan_songs(song_t *list, int max)
{
    DIR *dir = opendir(MP3_MOUNT_POINT);
    if (!dir) {
        return -1;
    }
    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(dir)) != NULL && count < max) {
        if (!has_audio_ext(ent->d_name)) {
            continue;
        }
        char full[APP_PATH_MAX + 16];
        int full_len = snprintf(full, sizeof(full), "%s/%s", MP3_MOUNT_POINT, ent->d_name);
        if (full_len <= 0 || full_len >= (int)sizeof(list[count].path)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        memset(&list[count], 0, sizeof(list[count]));
        strncpy(list[count].name, ent->d_name, sizeof(list[count].name) - 1);
        strncpy(list[count].path, full, sizeof(list[count].path) - 1);
        list[count].size = (uint32_t)st.st_size;
        count++;
    }
    closedir(dir);
    qsort(list, count, sizeof(song_t), song_cmp);
    return count;
}

void mp3_player_scan(void)
{
    song_t *list = calloc(MAX_SONGS, sizeof(song_t));
    if (!list) {
        ESP_LOGE(TAG, "Out of memory while scanning the song library");
        return;
    }
    int count = scan_songs(list, MAX_SONGS);
    if (count < 0) {
        /* No USB drive mounted: keep the library empty */
        app_state_lock();
        g_app_state.song_count = 0;
        g_app_state.current_song = -1;
        g_app_state.current_song_name[0] = '\0';
        g_app_state.lib_ver++;
        app_state_unlock();
        free(list);
        s_shuffle_n = 0;
        s_shuffle_pos = -1;
        ESP_LOGI(TAG, "No music library (USB drive not mounted at %s)", MP3_MOUNT_POINT);
        return;
    }

    app_state_lock();
    memcpy(g_app_state.songs, list, (size_t)count * sizeof(song_t));
    g_app_state.song_count = count;
    g_app_state.current_song = -1;
    g_app_state.current_song_name[0] = '\0';
    g_app_state.lib_ver++;
    app_state_unlock();

    free(list);
    s_shuffle_n = 0;
    s_shuffle_pos = -1;
    ESP_LOGI(TAG, "Found %d audio song(s) (MP3/FLAC) in %s (USB root)", count, MP3_MOUNT_POINT);
}

/* Merge-style rescan run on the decoder task (triggered after an upload):
   picks up new files while keeping the current song playing and remapping
   its index/shuffle entries. */
static void library_refresh_merge(void)
{
    song_t *fresh = calloc(MAX_SONGS, sizeof(song_t));
    if (!fresh) {
        return;
    }
    int fresh_n = scan_songs(fresh, MAX_SONGS);
    if (fresh_n < 0) {
        free(fresh);
        ESP_LOGW(TAG, "Library refresh skipped (USB drive not mounted)");
        return;
    }

    bool keep = (s_current_index >= 0) && decoder_is_open();
    char cur_name[APP_NAME_MAX] = {0};
    if (keep) {
        app_state_lock();
        strncpy(cur_name, g_app_state.current_song_name, sizeof(cur_name) - 1);
        app_state_unlock();
    }

    int new_idx = -1;
    app_state_lock();
    int old_n = g_app_state.song_count;
    memcpy(g_app_state.songs, fresh, (size_t)fresh_n * sizeof(song_t));
    g_app_state.song_count = fresh_n;
    if (keep && cur_name[0]) {
        for (int i = 0; i < fresh_n; i++) {
            if (strcmp(g_app_state.songs[i].name, cur_name) == 0) {
                new_idx = i;
                break;
            }
        }
    }
    g_app_state.current_song = keep ? new_idx : -1;
    if (!keep) {
        g_app_state.current_song_name[0] = '\0';
    }
    g_app_state.lib_ver++;
    app_player_state_t st = g_app_state.player_state;
    bool bt_connected = g_app_state.bt_connected;
    app_state_unlock();
    free(fresh);

    if (keep) {
        s_current_index = new_idx;
        /* Rebuild the shuffled order over the new list; the song that is
           playing right now stays untouched, new tracks join the rotation. */
        shuffle_rebuild(fresh_n, new_idx >= 0 ? new_idx : -1);
    } else {
        s_current_index = -1;
        s_shuffle_n = 0;
        s_shuffle_pos = -1;
        if (bt_connected && fresh_n > 0 &&
            (st == PLAYER_IDLE || st == PLAYER_STOPPED || st == PLAYER_ERROR)) {
            shuffle_rebuild(fresh_n, -1);
            s_shuffle_pos = 0;
            ESP_LOGI(TAG, "Library now has %d song(s), starting random playback", fresh_n);
            open_song(s_shuffle[0]);
        }
    }
    ESP_LOGI(TAG, "Library refreshed: %d song(s) (was %d)%s", fresh_n, old_n,
             keep ? ", current song kept" : "");
}

/* ---------- Decoding ---------- */
static bool decode_one_frame(void)
{
    if (s_src_type == SRC_NONE) {
        return false;
    }
    if (s_src_type == SRC_FLAC) {
        if (!s_flac || s_flac->channels < 1 || s_flac->channels > 2) {
            return false;
        }
        /* Stereo frames land directly in [L,R] layout; mono is expanded below */
        drflac_uint64 got = drflac_read_pcm_frames_s16(
            s_flac, DECODE_CHUNK, (drflac_int16 *)s_decode_chunk);
        if (got == 0) {
            return false;
        }
        if (got > DECODE_CHUNK) {
            got = DECODE_CHUNK;
        }
        if (s_flac->channels == 1) {
            int16_t *raw = (int16_t *)s_decode_chunk;
            for (int i = (int)got - 1; i >= 0; i--) {
                int16_t m = raw[i];
                s_decode_chunk[i][0] = m;
                s_decode_chunk[i][1] = m;
            }
        }
        s_flac_frames_decoded += got;
        ring_write_frames(s_decode_chunk, (uint32_t)got);
        return true;
    }

    mp3d_sample_t *pcm = NULL;
    mp3dec_frame_info_t info;
    size_t samples = mp3dec_ex_read_frame(&s_dec, &pcm, &info, MINIMP3_MAX_SAMPLES_PER_FRAME);
    if (samples == 0 || !pcm || info.channels < 1 || info.channels > 2) {
        return false;
    }
    size_t frames = samples / info.channels;
    if (frames > DECODE_CHUNK) {
        frames = DECODE_CHUNK;
    }
    if (info.hz >= 8000 && info.hz <= 96000) {
        /* Track the actual MP3 sample rate so the resampler clock is correct */
        s_src_rate = info.hz;
    }
    if (info.channels == 2) {
        for (size_t i = 0; i < frames; i++) {
            s_decode_chunk[i][0] = pcm[i * 2];
            s_decode_chunk[i][1] = pcm[i * 2 + 1];
        }
    } else {
        for (size_t i = 0; i < frames; i++) {
            s_decode_chunk[i][0] = s_decode_chunk[i][1] = pcm[i];
        }
    }
    ring_write_frames(s_decode_chunk, (uint32_t)frames);
    return true;
}

static void prefill_ring(void)
{
    for (int guard = 0; guard < 2000 && ring_count() < PREFILL_FRAMES; guard++) {
        if (!decode_one_frame()) {
            break;
        }
    }
    resampler_reset();
}

static bool open_song_ex(int index, bool keep_stream)
{
    char path[APP_PATH_MAX];
    char name[APP_NAME_MAX];

    app_state_lock();
    if (index < 0 || index >= g_app_state.song_count) {
        app_state_unlock();
        return false;
    }
    strncpy(path, g_app_state.songs[index].path, sizeof(path) - 1);
    strncpy(name, g_app_state.songs[index].name, sizeof(name) - 1);
    path[sizeof(path) - 1] = '\0';
    name[sizeof(name) - 1] = '\0';
    g_app_state.current_song = index;
    strncpy(g_app_state.current_song_name, name, sizeof(g_app_state.current_song_name) - 1);
    g_app_state.current_song_name[sizeof(g_app_state.current_song_name) - 1] = '\0';
    g_app_state.elapsed_sec = 0;
    g_app_state.duration_sec = 0;
    g_app_state.player_state = PLAYER_LOADING;
    app_state_unlock();

    s_current_index = index;
    s_eof = false;
    s_src_rate = 44100;
    s_flac_frames_decoded = 0;
    close_decoder();
    ring_reset();
    if (!keep_stream) {
        bt_a2dp_media_suspend();
    }

    s_fp = fopen(path, "rb");
    if (!s_fp) {
        ESP_LOGE(TAG, "Cannot open %s", path);
        set_player_state(PLAYER_ERROR);
        return false;
    }

    bool is_flac = has_flac_ext(path);
    if (is_flac) {
        s_flac = drflac_open(flac_io_read, flac_io_seek, flac_io_tell, s_fp, &s_flac_alloc);
        if (!s_flac) {
            ESP_LOGE(TAG, "drflac_open failed: %s", path);
            close_decoder();
            set_player_state(PLAYER_ERROR);
            return false;
        }
        if (s_flac->channels < 1 || s_flac->channels > 2 ||
            s_flac->sampleRate < 8000 || s_flac->sampleRate > 96000) {
            ESP_LOGE(TAG, "Unsupported FLAC stream: %u ch, %u Hz", s_flac->channels, s_flac->sampleRate);
            close_decoder();
            set_player_state(PLAYER_ERROR);
            return false;
        }
        s_src_type = SRC_FLAC;
        s_src_rate = (int)s_flac->sampleRate;
    } else {
        s_io.read = mp3_io_read;
        s_io.read_data = s_fp;
        s_io.seek = mp3_io_seek;
        s_io.seek_data = s_fp;
        /* Skip the full-file VBR index scan so playback starts immediately */
        int err = mp3dec_ex_open_cb(&s_dec, &s_io, MP3D_DO_NOT_SCAN);
        if (err != 0) {
            ESP_LOGE(TAG, "mp3dec_ex_open_cb failed: %d", err);
            close_decoder();
            set_player_state(PLAYER_ERROR);
            return false;
        }
        s_dec_open = true;
        s_src_type = SRC_MP3;
    }

    ESP_LOGI(TAG, "Playing '%s' (%s)", name, is_flac ? "FLAC" : "MP3");

    prefill_ring();

    app_state_lock();
    g_app_state.player_state = PLAYER_PLAYING;
    app_state_unlock();

    /* Track duration */
    uint32_t total_sec = 0;
    if (s_src_type == SRC_FLAC) {
        if (s_flac->sampleRate > 0) {
            total_sec = (uint32_t)(s_flac->totalPCMFrameCount / s_flac->sampleRate);
        }
    } else if (s_dec.samples > 0 && s_dec.info.hz > 0 && s_dec.info.channels > 0) {
        total_sec = (uint32_t)(s_dec.samples / (s_dec.info.hz * s_dec.info.channels));
    } else if (s_dec.info.bitrate_kbps > 0) {
        app_state_lock();
        uint32_t fsize = g_app_state.songs[index].size;
        app_state_unlock();
        total_sec = (uint32_t)(((uint64_t)fsize * 8) / ((uint64_t)s_dec.info.bitrate_kbps * 1000));
    }
    app_state_lock();
    g_app_state.duration_sec = total_sec;
    app_state_unlock();
    if (s_src_type == SRC_FLAC) {
        ESP_LOGI(TAG, "Track '%s': %lu s, %d Hz, %d ch, FLAC %u-bit", name,
                 (unsigned long)total_sec, s_src_rate, (int)s_flac->channels,
                 (unsigned)s_flac->bitsPerSample);
    } else {
        ESP_LOGI(TAG, "Track '%s': %lu s, %d Hz, %d ch, MP3 %d kbps", name,
                 (unsigned long)total_sec, s_dec.info.hz, s_dec.info.channels,
                 s_dec.info.bitrate_kbps);
    }

    s_last_status_tick = xTaskGetTickCount();
    app_state_lock();
    bool bt_conn = g_app_state.bt_connected;
    app_state_unlock();
    if (bt_conn) {
        bt_a2dp_media_start();
    }
    return true;
}

static bool open_song(int index)
{
    return open_song_ex(index, false);
}

/* ---------- Shuffle playback ---------- */
static void shuffle_rebuild(int count, int avoid_first)
{
    if (count > MAX_SONGS) {
        count = MAX_SONGS;
    }
    for (int i = 0; i < count; i++) {
        s_shuffle[i] = i;
    }
    for (int i = count - 1; i > 0; i--) {
        int j = (int)(esp_random() % (uint32_t)(i + 1));
        int t = s_shuffle[i];
        s_shuffle[i] = s_shuffle[j];
        s_shuffle[j] = t;
    }
    /* Do not start a new cycle with the song that just finished */
    if (count > 1 && avoid_first >= 0 && s_shuffle[0] == avoid_first) {
        int j = 1 + (int)(esp_random() % (uint32_t)(count - 1));
        int t = s_shuffle[0];
        s_shuffle[0] = s_shuffle[j];
        s_shuffle[j] = t;
    }
    s_shuffle_n = count;
    s_shuffle_pos = -1;
}

/* Pick the next (step > 0) or previous (step < 0) song in shuffle order.
   Starts a fresh shuffled cycle when the current one is exhausted or when
   the library size changed. Caller must run on the decoder task. */
static int shuffle_step(int current, int step)
{
    app_state_lock();
    int count = g_app_state.song_count;
    app_state_unlock();
    if (count <= 0) {
        return -1;
    }
    if (count > MAX_SONGS) {
        count = MAX_SONGS;
    }
    if (s_shuffle_n != count) {
        shuffle_rebuild(count, current);
    }
    if (s_shuffle_pos < 0 || s_shuffle_pos >= count || s_shuffle[s_shuffle_pos] != current) {
        int found = -1;
        for (int i = 0; i < count; i++) {
            if (s_shuffle[i] == current) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            shuffle_rebuild(count, current);
            s_shuffle_pos = (step < 0) ? count - 1 : 0;
            return s_shuffle[s_shuffle_pos];
        }
        s_shuffle_pos = found;
    }
    int pos = s_shuffle_pos + (step >= 0 ? 1 : -1);
    if (pos >= count) {
        shuffle_rebuild(count, current);
        s_shuffle_pos = 0;
    } else if (pos < 0) {
        s_shuffle_pos = count - 1;
    } else {
        s_shuffle_pos = pos;
    }
    return s_shuffle[s_shuffle_pos];
}

static void player_task(void *arg)
{
    (void)arg;
    player_cmd_t cmd;

    for (;;) {
        if (xQueueReceive(s_cmd_queue, &cmd, 0) == pdTRUE) {
            switch (cmd.type) {
            case CMD_PLAY_INDEX:
                open_song(cmd.index);
                break;
            case CMD_PLAY_PATH: {
                int found = -1;
                app_state_lock();
                for (int i = 0; i < g_app_state.song_count; i++) {
                    if (strcmp(g_app_state.songs[i].path, cmd.path) == 0 ||
                        strcmp(g_app_state.songs[i].name, cmd.path) == 0) {
                        found = i;
                        break;
                    }
                }
                app_state_unlock();
                if (found >= 0) {
                    open_song(found);
                }
                break;
            }
            case CMD_PAUSE:
                app_state_lock();
                bool was_playing = (g_app_state.player_state == PLAYER_PLAYING);
                app_state_unlock();
                if (was_playing) {
                    set_player_state(PLAYER_PAUSED);
                    ring_reset();
                    resampler_reset();
                    bt_a2dp_media_suspend();
                }
                break;
            case CMD_RESUME:
                app_state_lock();
                bool is_paused = (g_app_state.player_state == PLAYER_PAUSED);
                bool is_stopped = (g_app_state.player_state == PLAYER_STOPPED ||
                                   g_app_state.player_state == PLAYER_IDLE ||
                                   g_app_state.player_state == PLAYER_ERROR);
                int idx = g_app_state.current_song;
                app_state_unlock();
                if (is_paused && decoder_is_open()) {
                    set_player_state(PLAYER_PLAYING);
                    prefill_ring();
                    if (g_app_state.bt_connected) {
                        bt_a2dp_media_start();
                    }
                } else if (is_stopped && idx >= 0) {
                    open_song(idx);
                }
                break;
            case CMD_STOP:
                set_player_state(PLAYER_STOPPED);
                close_decoder();
                ring_reset();
                resampler_reset();
                bt_a2dp_media_suspend();
                app_state_lock();
                g_app_state.current_song = -1;
                g_app_state.current_song_name[0] = '\0';
                g_app_state.elapsed_sec = 0;
                app_state_unlock();
                s_current_index = -1;
                s_eof = false;
                break;
            case CMD_NEXT:
            case CMD_PREV: {
                int count;
                app_state_lock();
                count = g_app_state.song_count;
                app_state_unlock();
                if (count > 0) {
                    int step = (cmd.type == CMD_NEXT) ? 1 : -1;
                    int idx = shuffle_step(s_current_index, step);
                    if (idx >= 0) {
                        open_song(idx);
                    }
                }
                break;
            }
            case CMD_SHUFFLE_ALL: {
                int count;
                app_state_lock();
                count = g_app_state.song_count;
                app_state_unlock();
                if (count > 0) {
                    if (count > MAX_SONGS) {
                        count = MAX_SONGS;
                    }
                    shuffle_rebuild(count, -1);
                    s_shuffle_pos = 0;
                    ESP_LOGI(TAG, "Random playback: starting with song %d", s_shuffle[0]);
                    open_song(s_shuffle[0]);
                }
                break;
            }
            case CMD_LIBRARY_REFRESH:
                /* New file(s) landed on the USB drive (web upload) */
                library_refresh_merge();
                break;
            case CMD_MEDIA_REMOVED:
                /* USB drive is being unplugged: release the file before unmount */
                set_player_state(PLAYER_STOPPED);
                close_decoder();
                ring_reset();
                resampler_reset();
                bt_a2dp_media_suspend();
                app_state_lock();
                g_app_state.song_count = 0;
                g_app_state.current_song = -1;
                g_app_state.current_song_name[0] = '\0';
                g_app_state.elapsed_sec = 0;
                g_app_state.duration_sec = 0;
                g_app_state.lib_ver++;
                app_state_unlock();
                s_current_index = -1;
                s_eof = false;
                s_shuffle_n = 0;
                s_shuffle_pos = -1;
                if (s_media_ack) {
                    xSemaphoreGive(s_media_ack);
                }
                break;
            default:
                break;
            }
            continue;
        }

        app_state_lock();
        app_player_state_t st = g_app_state.player_state;
        app_state_unlock();

        if (st != PLAYER_PLAYING) {
            if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                /* re-process by pushing to loop start */
                xQueueSendToFront(s_cmd_queue, &cmd, 0);
            }
            continue;
        }

        if (s_eof) {
            /* Let the ring drain completely so the song tail is not cut off */
            if (ring_count() > 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                continue;
            }
            s_eof = false;
            int count;
            app_state_lock();
            count = g_app_state.song_count;
            app_state_unlock();
            int idx = (count > 0) ? shuffle_step(s_current_index, 1) : -1;
            if (idx >= 0) {
                /* Advance with the A2DP stream left running: shorter gap between
                   tracks and no suspend/start handshake for every song */
                open_song_ex(idx, true);
            } else {
                close_decoder();
                set_player_state(PLAYER_STOPPED);
                bt_a2dp_media_suspend();
            }
            continue;
        }

        if (ring_count() >= RING_FRAMES - DECODE_CHUNK) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
            continue;
        }

        if (!decode_one_frame()) {
            s_eof = true;
            continue;
        }

        if (xTaskGetTickCount() - s_last_status_tick >= pdMS_TO_TICKS(1000)) {
            s_last_status_tick = xTaskGetTickCount();
            uint32_t elapsed = 0;
            if (s_src_type == SRC_MP3 && s_dec_open &&
                s_dec.info.hz > 0 && s_dec.info.channels > 0) {
                elapsed = (uint32_t)(s_dec.cur_sample / (s_dec.info.hz * s_dec.info.channels));
            } else if (s_src_type == SRC_FLAC && s_flac && s_src_rate > 0) {
                elapsed = (uint32_t)(s_flac_frames_decoded / (uint64_t)s_src_rate);
            }
            if (s_src_type != SRC_NONE) {
                app_state_lock();
                g_app_state.elapsed_sec = elapsed;
                g_app_state.pcm_frames_played += (uint32_t)s_out_rate;
                app_state_unlock();
            }
        }
    }
}

/* ---------- Public API ---------- */
static void enqueue_cmd(player_cmd_type_t type, int index, const char *path)
{
    if (!s_cmd_queue) {
        return;
    }
    player_cmd_t cmd = { .type = type, .index = index };
    if (path) {
        strncpy(cmd.path, path, sizeof(cmd.path) - 1);
    }
    xQueueSend(s_cmd_queue, &cmd, 0);
}

void mp3_player_init(void)
{
    s_ring = heap_caps_malloc(sizeof(int16_t[2]) * RING_FRAMES, MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        ESP_LOGE(TAG, "Failed to allocate PCM ring buffer in PSRAM");
        return;
    }
    ring_reset();

    s_pcm_mutex = xSemaphoreCreateMutex();
    s_cmd_queue = xQueueCreate(8, sizeof(player_cmd_t));
    s_media_ack = xSemaphoreCreateBinary();
    /* minimp3's mp3dec_decode_frame needs several KB of stack on top of the
       VFS/USB-MSC read chain; 8 KB overflows (HW stack guard panic), use 24 KB. */
    xTaskCreatePinnedToCore(player_task, "mp3_decoder", 24576, NULL, 5, &s_decoder_task, 0);
    ESP_LOGI(TAG, "Music player ready (MP3 + FLAC), library is read from the USB drive root (%s)", MP3_MOUNT_POINT);
}

void mp3_player_on_media_ready(void)
{
    mp3_player_scan();
    bool has_songs = false;
    bool bt_connected = false;
    app_player_state_t st = PLAYER_IDLE;
    app_state_lock();
    has_songs = (g_app_state.song_count > 0);
    bt_connected = g_app_state.bt_connected;
    st = g_app_state.player_state;
    app_state_unlock();
    if (has_songs && st != PLAYER_PLAYING) {
        ESP_LOGI(TAG, "USB library ready, starting random playback (%s)",
                 bt_connected ? "Bluetooth" : "onboard speaker");
        enqueue_cmd(CMD_SHUFFLE_ALL, -1, NULL);
    }
}

void mp3_player_on_media_removed(void)
{
    if (!s_cmd_queue) {
        return;
    }
    /* Wait until the decoder task has closed the file (max ~2 s) before the
       caller unmounts FatFS. */
    if (s_media_ack) {
        xSemaphoreTake(s_media_ack, 0);
    }
    player_cmd_t cmd = { .type = CMD_MEDIA_REMOVED };
    if (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(200)) == pdTRUE && s_media_ack) {
        if (xSemaphoreTake(s_media_ack, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGW(TAG, "Decoder did not acknowledge media removal in time");
        }
    }
}

void mp3_player_play_index(int index) { enqueue_cmd(CMD_PLAY_INDEX, index, NULL); }
void mp3_player_play_path(const char *path) { enqueue_cmd(CMD_PLAY_PATH, -1, path); }
void mp3_player_pause(void) { enqueue_cmd(CMD_PAUSE, -1, NULL); }
void mp3_player_resume(void) { enqueue_cmd(CMD_RESUME, -1, NULL); }
void mp3_player_stop(void) { enqueue_cmd(CMD_STOP, -1, NULL); }
void mp3_player_next(void) { enqueue_cmd(CMD_NEXT, -1, NULL); }
void mp3_player_prev(void) { enqueue_cmd(CMD_PREV, -1, NULL); }
void mp3_player_refresh_library(void) { enqueue_cmd(CMD_LIBRARY_REFRESH, -1, NULL); }

void mp3_player_on_bt_connected(void)
{
    int count;
    app_player_state_t st;
    app_state_lock();
    count = g_app_state.song_count;
    st = g_app_state.player_state;
    app_state_unlock();
    if (count <= 0) {
        ESP_LOGW(TAG, "BT connected but no audio songs found");
        return;
    }
    if (st == PLAYER_PLAYING) {
        /* Music is already playing through the onboard speaker: park that
           output first, then switch the same song to the A2DP stream. */
        ESP_LOGI(TAG, "BT connected while playing on onboard speaker, switching to A2DP");
        spk_out_pause();
        bt_a2dp_media_start();
        return;
    }
    /* Auto-start: shuffle the whole MP3 library and loop through it once
       A2DP is connected */
    ESP_LOGI(TAG, "BT connected, starting random playback of %d song(s)", count);
    enqueue_cmd(CMD_SHUFFLE_ALL, -1, NULL);
}

void mp3_player_on_bt_disconnected(void)
{
    app_state_lock();
    bool playing = (g_app_state.player_state == PLAYER_PLAYING);
    app_state_unlock();
    if (spk_out_is_ready()) {
        /* Always return to the mono 44.1 kHz format of the onboard speaker,
           even when paused (a later resume would otherwise keep stereo). */
        mp3_player_set_output_format(44100, 1);
        if (playing) {
            /* Keep the song going and hand audio over to the onboard speaker;
               the speaker task picks it up as soon as bt_connected is false. */
            ESP_LOGI(TAG, "BT disconnected -> falling back to onboard speaker");
        }
        return;
    }
    if (!playing) {
        return;
    }
    set_player_state(PLAYER_PAUSED);
    ring_reset();
    resampler_reset();
}

void mp3_player_set_output_format(int sample_rate, int channels)
{
    if (s_pcm_mutex) {
        xSemaphoreTake(s_pcm_mutex, portMAX_DELAY);
    }
    if (sample_rate >= 8000 && sample_rate <= 96000) {
        s_out_rate = sample_rate;
    }
    s_out_channels = (channels == 1) ? 1 : 2;
    resampler_reset_unlocked();
    if (s_pcm_mutex) {
        xSemaphoreGive(s_pcm_mutex);
    }
}

static inline int16_t clamp_s16(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int16_t)v;
}

/* Underrun concealment: decay the held sample by ~1/64 per frame instead of
   cutting straight to zero, which avoids an audible click. */
static inline int16_t decay_sample(int16_t v)
{
    if (v > -64 && v < 64) {
        return 0;
    }
    return (int16_t)(v - v / 64);
}

static int32_t read_pcm_locked(uint8_t *data, int32_t len)
{
    if (!data || len <= 0) {
        return 0;
    }

    int bytes_per_frame = 2 * s_out_channels;
    int out_frames = len / bytes_per_frame;
    if (out_frames <= 0) {
        memset(data, 0, len);
        return len;
    }

    app_state_lock();
    app_player_state_t pst = g_app_state.player_state;
    app_state_unlock();

    if (pst != PLAYER_PLAYING) {
        if (pst == PLAYER_LOADING || pst == PLAYER_PAUSED) {
            /* Fade the last sample out instead of leaving an abrupt step while
               a new track is being opened/pre-buffered */
            int16_t *o = (int16_t *)data;
            for (int i = 0; i < out_frames; i++) {
                s_last_out[0] = decay_sample(s_last_out[0]);
                s_last_out[1] = decay_sample(s_last_out[1]);
                if (s_out_channels == 2) {
                    o[2 * i] = s_last_out[0];
                    o[2 * i + 1] = s_last_out[1];
                } else {
                    o[i] = (int16_t)(((int32_t)s_last_out[0] + s_last_out[1]) >> 1);
                }
            }
        } else {
            memset(data, 0, len);
        }
        return len;
    }

    uint32_t under = 0;

    if (s_src_rate == s_out_rate) {
        /* Source rate matches the A2DP rate: bit-exact pass-through (or a
           plain L/R average when the speaker negotiated mono). */
        if (s_out_channels == 2) {
            uint8_t *dst = data;
            int remaining = out_frames;
            while (remaining > 0) {
                int n = remaining < DECODE_CHUNK ? remaining : DECODE_CHUNK;
                uint32_t got = ring_read_frames(s_read_chunk, (uint32_t)n);
                if (got) {
                    memcpy(dst, s_read_chunk, got * 4);
                    s_last_out[0] = s_read_chunk[got - 1][0];
                    s_last_out[1] = s_read_chunk[got - 1][1];
                }
                if (got < (uint32_t)n) {
                    int16_t *o = (int16_t *)(dst + got * 4);
                    for (uint32_t i = got; i < (uint32_t)n; i++) {
                        s_last_out[0] = decay_sample(s_last_out[0]);
                        s_last_out[1] = decay_sample(s_last_out[1]);
                        *o++ = s_last_out[0];
                        *o++ = s_last_out[1];
                    }
                    under += (uint32_t)n - got;
                }
                dst += n * 4;
                remaining -= n;
            }
        } else {
            int16_t *out = (int16_t *)data;
            int remaining = out_frames;
            while (remaining > 0) {
                int n = remaining < DECODE_CHUNK ? remaining : DECODE_CHUNK;
                uint32_t got = ring_read_frames(s_read_chunk, (uint32_t)n);
                for (uint32_t i = 0; i < got; i++) {
                    int32_t l = s_read_chunk[i][0];
                    int32_t r = s_read_chunk[i][1];
                    s_last_out[0] = (int16_t)l;
                    s_last_out[1] = (int16_t)r;
                    *out++ = (int16_t)((l + r) >> 1);
                }
                for (uint32_t i = got; i < (uint32_t)n; i++) {
                    s_last_out[0] = decay_sample(s_last_out[0]);
                    s_last_out[1] = decay_sample(s_last_out[1]);
                    *out++ = (int16_t)(((int32_t)s_last_out[0] + s_last_out[1]) >> 1);
                }
                if (got < (uint32_t)n) {
                    under += (uint32_t)n - got;
                }
                remaining -= n;
            }
        }
        if (under) {
            app_state_lock();
            g_app_state.underflows += under;
            app_state_unlock();
        }
        if (s_decoder_task) {
            xTaskNotifyGive(s_decoder_task);
        }
        return len;
    }

    /* Sample-rate conversion with the polyphase FIR (s_src_rate -> s_out_rate) */
    const uint64_t one = (uint64_t)1 << 32;
    const uint64_t step = (((uint64_t)(uint32_t)s_src_rate) << 32) / (uint64_t)(uint32_t)s_out_rate;
    int16_t *out = (int16_t *)data;
    bool gap = false;
    for (int i = 0; i < out_frames; i++) {
        if (gap) {
            s_last_out[0] = decay_sample(s_last_out[0]);
            s_last_out[1] = decay_sample(s_last_out[1]);
            if (s_out_channels == 2) {
                out[2 * i] = s_last_out[0];
                out[2 * i + 1] = s_last_out[1];
            } else {
                out[i] = (int16_t)(((int32_t)s_last_out[0] + s_last_out[1]) >> 1);
            }
            under++;
            continue;
        }
        int phase = (int)((s_rs_acc >> (32 - RS_PHASE_BITS)) & (RS_PHASES - 1));
        int sub = (int)((s_rs_acc >> (32 - 2 * RS_PHASE_BITS)) & (RS_PHASES - 1));
        const int16_t *c0 = s_rs_coef[phase];
        const int16_t *c1 = s_rs_coef[phase + 1];
        int32_t l0 = 0, r0 = 0, l1 = 0, r1 = 0;
        for (int k = 0; k < RS_TAPS; k++) {
            l0 += (int32_t)c0[k] * s_rs_win[k][0];
            r0 += (int32_t)c0[k] * s_rs_win[k][1];
            l1 += (int32_t)c1[k] * s_rs_win[k][0];
            r1 += (int32_t)c1[k] * s_rs_win[k][1];
        }
        /* Linear interpolation between the two neighbouring phase kernels
           halves the effective phase step without growing the table */
        int32_t l = (int32_t)(((int64_t)l0 * (RS_PHASES - sub) + (int64_t)l1 * sub) >> (14 + RS_PHASE_BITS));
        int32_t r = (int32_t)(((int64_t)r0 * (RS_PHASES - sub) + (int64_t)r1 * sub) >> (14 + RS_PHASE_BITS));
        int16_t sl = clamp_s16(l);
        int16_t sr = clamp_s16(r);
        s_last_out[0] = sl;
        s_last_out[1] = sr;
        if (s_out_channels == 2) {
            out[2 * i] = sl;
            out[2 * i + 1] = sr;
        } else {
            out[i] = (int16_t)(((int32_t)sl + sr) >> 1);
        }
        s_rs_acc += step;
        while (s_rs_acc >= one) {
            s_rs_acc -= one;
            if (!rs_advance_input()) {
                gap = true;
                break;
            }
        }
    }
    if (under) {
        app_state_lock();
        g_app_state.underflows += under;
        app_state_unlock();
    }
    if (s_decoder_task) {
        xTaskNotifyGive(s_decoder_task);
    }
    return len;
}

int32_t mp3_player_read_pcm(uint8_t *data, int32_t len)
{
    if (!data || len <= 0) {
        return 0;
    }
    if (s_pcm_mutex) {
        xSemaphoreTake(s_pcm_mutex, portMAX_DELAY);
    }
    int32_t ret = read_pcm_locked(data, len);
    if (s_pcm_mutex) {
        xSemaphoreGive(s_pcm_mutex);
    }
    return ret;
}
