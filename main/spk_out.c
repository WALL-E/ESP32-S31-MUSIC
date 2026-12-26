/*
 * Onboard speaker fallback for ESP32-S31-Function-CoreBoard-1.
 *
 * When no Bluetooth speaker is connected the music player is routed to the
 * board's ES8311 mono codec -> NS4150B class-D PA -> speaker output port.
 * A2DP has priority: while bt_connected is true the speaker task is parked,
 * the PA is shut down and the codec DAC is muted.
 *
 * Wiring (from the board schematic, V1.0):
 *   I2C:  SCL = GPIO50, SDA = GPIO51 (ES8311, address 0x18 or 0x19)
 *   I2S:  MCLK = GPIO52, BCLK = GPIO53, ASDOUT(codec->ESP) = GPIO54,
 *         LRCK/WS = GPIO55, DSDIN(ESP->codec) = GPIO56
 *   PA:   PA_CTRL = GPIO57 (active high enables NS4150B)
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_check.h"

#include "app_state.h"
#include "mp3_player.h"
#include "spk_out.h"

#define TAG "SPK_OUT"

/* Board pin map */
#define SPK_I2C_PORT       I2C_NUM_0
#define SPK_I2C_SDA_GPIO   51
#define SPK_I2C_SCL_GPIO   50
#define SPK_I2S_PORT       I2S_NUM_0
#define SPK_I2S_MCLK_GPIO  52
#define SPK_I2S_BCLK_GPIO  53
#define SPK_I2S_LRCK_GPIO  55
#define SPK_I2S_DOUT_GPIO  56
#define SPK_PA_CTRL_GPIO   57

#define SPK_SAMPLE_RATE    44100
/* ES8311 DAC volume register: 0x00 = -95.5 dB, 0xFF = +32 dB (0.5 dB/LSB).
   0xA0 = -15.5 dB, a conservative level for the 3 W NS4150B + 4 ohm speaker. */
#define SPK_DAC_VOLUME_REG 0xA0

#define SPK_CHUNK_FRAMES   512       /* ~11.6 ms of audio per I2S write */
#define SPK_TASK_STACK     4096

/* ES8311 registers (playback path only) */
#define ES8311_REG00       0x00
#define ES8311_REG01       0x01
#define ES8311_REG02       0x02
#define ES8311_REG03       0x03
#define ES8311_REG04       0x04
#define ES8311_REG05       0x05
#define ES8311_REG06       0x06
#define ES8311_REG07       0x07
#define ES8311_REG08       0x08
#define ES8311_REG09       0x09
#define ES8311_REG0A       0x0A
#define ES8311_REG0B       0x0B
#define ES8311_REG0C       0x0C
#define ES8311_REG0D       0x0D
#define ES8311_REG0E       0x0E
#define ES8311_REG10       0x10
#define ES8311_REG11       0x11
#define ES8311_REG12       0x12
#define ES8311_REG13       0x13
#define ES8311_REG14       0x14
#define ES8311_REG15       0x15
#define ES8311_REG16       0x16
#define ES8311_REG17       0x17
#define ES8311_REG1B       0x1B
#define ES8311_REG1C       0x1C
#define ES8311_REG31       0x31
#define ES8311_REG32       0x32
#define ES8311_REG37       0x37
#define ES8311_REG44       0x44
#define ES8311_REG45       0x45
#define ES8311_REG_CHID1   0xFD
#define ES8311_REG_CHID2   0xFE

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_codec;
static i2s_chan_handle_t s_i2s_tx;
static TaskHandle_t s_task;
static bool s_ready;
static volatile bool s_active;
static int16_t s_mono_buf[SPK_CHUNK_FRAMES];
static int16_t s_stereo_buf[SPK_CHUNK_FRAMES * 2];

/* ---------- ES8311 I2C helpers ---------- */
static esp_err_t es_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_codec, buf, sizeof(buf), 100);
}

static esp_err_t es_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_codec, &reg, 1, val, 1, 100);
}

static esp_err_t es_mute(bool mute)
{
    uint8_t regv = 0;
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG31, &regv), TAG, "read mute reg failed");
    regv &= 0x9F;
    if (mute) {
        regv |= 0x60;
    }
    return es_write(ES8311_REG31, regv);
}

static esp_err_t es8311_init_playback(void)
{
    esp_err_t ret = ESP_OK;
    uint8_t regv = 0;

    /* Initialise the same way as Espressif's ES8311 driver, configured for
       I2S slave mode, MCLK present (256 x 44.1 kHz = 11.2896 MHz), 16-bit
       standard I2S, DAC only. */
    ret = es_read(ES8311_REG0D, &regv);
    if (ret != ESP_OK) {
        return ret;
    }
    if (regv != 0xFA) {
        ESP_RETURN_ON_ERROR(es_write(ES8311_REG0D, 0xFA), TAG, "write 0D failed");
    }
    /* I2C noise immunity (the driver writes this twice on purpose) */
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG44, 0x08), TAG, "write 44 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG44, 0x08), TAG, "write 44 failed");

    ESP_RETURN_ON_ERROR(es_write(ES8311_REG01, 0x30), TAG, "write 01 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG02, 0x00), TAG, "write 02 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG03, 0x10), TAG, "write 03 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG16, 0x24), TAG, "write 16 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG04, 0x10), TAG, "write 04 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG05, 0x00), TAG, "write 05 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0B, 0x00), TAG, "write 0B failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0C, 0x00), TAG, "write 0C failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG10, 0x1F), TAG, "write 10 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG11, 0x7F), TAG, "write 11 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG00, 0x80), TAG, "reset failed");
    vTaskDelay(pdMS_TO_TICKS(10));

    /* Slave mode: clear master bit (0x40) */
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG00, &regv), TAG, "read 00 failed");
    regv &= ~0x40;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG00, regv), TAG, "write 00 failed");

    /* External MCLK selected, not inverted */
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG01, 0x3F), TAG, "write 01 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG06, &regv), TAG, "read 06 failed");
    regv &= ~0x20;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG06, regv), TAG, "write 06 failed");

    ESP_RETURN_ON_ERROR(es_write(ES8311_REG13, 0x10), TAG, "write 13 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG1B, 0x0A), TAG, "write 1B failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG1C, 0x6A), TAG, "write 1C failed");
    /* Internal reference (ADCL + DACR) */
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG44, 0x58), TAG, "write 44 failed");

    /* Standard I2S format on both serial ports */
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG09, &regv), TAG, "read 09 failed");
    regv &= 0xFC;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG09, regv), TAG, "write 09 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG0A, &regv), TAG, "read 0A failed");
    regv &= 0xFC;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0A, regv), TAG, "write 0A failed");

    /* 16-bit samples on both ports */
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG09, &regv), TAG, "read 09 failed");
    regv |= 0x0C;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG09, regv), TAG, "write 09 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG0A, &regv), TAG, "read 0A failed");
    regv |= 0x0C;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0A, regv), TAG, "write 0A failed");

    /* Clock divider coefficients for MCLK = 11.2896 MHz, fs = 44.1 kHz:
       pre_div=1, pre_multi=x1, adc_div=1, dac_div=1, fs_mode=single,
       lrck_h=0x00, lrck_l=0xFF, bclk_div=4, osr=0x10 */
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG02, &regv), TAG, "read 02 failed");
    regv = (uint8_t)((regv & 0x07) | (0 << 5) | (0 << 3));
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG02, regv), TAG, "write 02 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG05, 0x00), TAG, "write 05 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG03, &regv), TAG, "read 03 failed");
    regv = (uint8_t)((regv & 0x80) | (0 << 6) | 0x10);
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG03, regv), TAG, "write 03 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG04, &regv), TAG, "read 04 failed");
    regv = (uint8_t)((regv & 0x80) | 0x10);
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG04, regv), TAG, "write 04 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG07, &regv), TAG, "read 07 failed");
    regv = (uint8_t)(regv & 0xC0);
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG07, regv), TAG, "write 07 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG08, 0xFF), TAG, "write 08 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG06, &regv), TAG, "read 06 failed");
    regv = (uint8_t)((regv & 0xE0) | (4 - 1));
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG06, regv), TAG, "write 06 failed");

    /* Start the DAC path (playback only) */
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG00, 0x80), TAG, "start 00 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG01, 0x3F), TAG, "start 01 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG09, &regv), TAG, "read 09 failed");
    regv &= ~0x40;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG09, regv), TAG, "write 09 failed");
    ESP_RETURN_ON_ERROR(es_read(ES8311_REG0A, &regv), TAG, "read 0A failed");
    regv &= ~0x40;
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0A, regv), TAG, "write 0A failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG17, 0xBF), TAG, "write 17 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0E, 0x02), TAG, "write 0E failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG12, 0x00), TAG, "write 12 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG14, 0x1A), TAG, "write 14 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG0D, 0x01), TAG, "write 0D failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG15, 0x40), TAG, "write 15 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG37, 0x08), TAG, "write 37 failed");
    ESP_RETURN_ON_ERROR(es_write(ES8311_REG45, 0x00), TAG, "write 45 failed");

    ESP_RETURN_ON_ERROR(es_write(ES8311_REG32, SPK_DAC_VOLUME_REG), TAG, "set volume failed");
    ESP_RETURN_ON_ERROR(es_mute(true), TAG, "mute failed");
    return ESP_OK;
}

/* ---------- output path enable / disable ---------- */
static void spk_activate(void)
{
    if (!s_ready || !s_i2s_tx) {
        return;
    }
    esp_err_t ret = i2s_channel_enable(s_i2s_tx);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "I2S enable failed: %s", esp_err_to_name(ret));
        return;
    }
    ret = es_mute(false);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 unmute failed: %s", esp_err_to_name(ret));
    }
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(SPK_PA_CTRL_GPIO, 1);
    s_active = true;
    ESP_LOGI(TAG, "Onboard speaker active (44.1 kHz, mono)");
}

static void spk_deactivate(void)
{
    gpio_set_level(SPK_PA_CTRL_GPIO, 0);
    es_mute(true);
    vTaskDelay(pdMS_TO_TICKS(2));
    if (s_i2s_tx) {
        i2s_channel_disable(s_i2s_tx);
    }
    s_active = false;
    ESP_LOGI(TAG, "Onboard speaker muted / PA off");
}

static void spk_task(void *arg)
{
    (void)arg;
    bool write_err_logged = false;

    for (;;) {
        app_state_lock();
        bool bt_connected = g_app_state.bt_connected;
        bool playing = (g_app_state.player_state == PLAYER_PLAYING);
        app_state_unlock();

        bool want = s_ready && !bt_connected && playing;
        if (!want) {
            if (s_active) {
                spk_deactivate();
            }
            /* Poll: player state / BT state are updated from other tasks */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (!s_active) {
            spk_activate();
            if (!s_active) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
        }

        /* Player was switched to mono 44.1 kHz for the speaker path */
        int32_t got = mp3_player_read_pcm((uint8_t *)s_mono_buf,
                                          (int32_t)(SPK_CHUNK_FRAMES * sizeof(int16_t)));
        int frames = (got > 0) ? (int)(got / (int32_t)sizeof(int16_t)) : 0;
        if (frames > SPK_CHUNK_FRAMES) {
            frames = SPK_CHUNK_FRAMES;
        }
        for (int i = 0; i < frames; i++) {
            int16_t s = s_mono_buf[i];
            s_stereo_buf[2 * i] = s;
            s_stereo_buf[2 * i + 1] = s;
        }
        for (int i = frames; i < SPK_CHUNK_FRAMES; i++) {
            s_stereo_buf[2 * i] = 0;
            s_stereo_buf[2 * i + 1] = 0;
        }

        size_t written = 0;
        esp_err_t ret = i2s_channel_write(s_i2s_tx, s_stereo_buf,
                                          (size_t)SPK_CHUNK_FRAMES * 2 * sizeof(int16_t),
                                          &written, pdMS_TO_TICKS(200));
        if (ret != ESP_OK) {
            if (!write_err_logged) {
                ESP_LOGW(TAG, "I2S write failed: %s", esp_err_to_name(ret));
                write_err_logged = true;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            write_err_logged = false;
        }
    }
}

void spk_out_init(void)
{
    if (s_ready) {
        return;
    }

    /* PA shut down by default */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << SPK_PA_CTRL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(SPK_PA_CTRL_GPIO, 0);

    /* I2C bus to the ES8311 */
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = SPK_I2C_PORT,
        .sda_io_num = SPK_I2C_SDA_GPIO,
        .scl_io_num = SPK_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(ret));
        return;
    }

    uint8_t addr = 0;
    const uint8_t candidates[] = { 0x18, 0x19 };
    for (size_t i = 0; i < sizeof(candidates); i++) {
        if (i2c_master_probe(s_i2c_bus, candidates[i], 60) == ESP_OK) {
            addr = candidates[i];
            break;
        }
    }
    if (addr == 0) {
        ESP_LOGW(TAG, "ES8311 not found on I2C (SDA=GPIO%d, SCL=GPIO%d); "
                 "onboard speaker fallback disabled", SPK_I2C_SDA_GPIO, SPK_I2C_SCL_GPIO);
        return;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    ret = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_codec);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C add device failed: %s", esp_err_to_name(ret));
        return;
    }

    uint8_t id1 = 0, id2 = 0;
    es_read(ES8311_REG_CHID1, &id1);
    es_read(ES8311_REG_CHID2, &id2);

    /* I2S master TX: 16-bit stereo slots (mono sample duplicated L/R) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(SPK_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = 3;
    chan_cfg.dma_frame_num = 160;
    ret = i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S channel init failed: %s", esp_err_to_name(ret));
        return;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SPK_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = SPK_I2S_MCLK_GPIO,
            .bclk = SPK_I2S_BCLK_GPIO,
            .ws = SPK_I2S_LRCK_GPIO,
            .dout = SPK_I2S_DOUT_GPIO,
            .din = -1,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ret = i2s_channel_init_std_mode(s_i2s_tx, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S std init failed: %s", esp_err_to_name(ret));
        return;
    }

    ret = es8311_init_playback();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 init failed: %s", esp_err_to_name(ret));
        return;
    }
    s_ready = true;

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(spk_task, "spk_out", SPK_TASK_STACK,
                                                    NULL, 5, &s_task, 1,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "PSRAM stack task failed, retrying with internal stack");
        ok = xTaskCreatePinnedToCore(spk_task, "spk_out", SPK_TASK_STACK, NULL, 5, &s_task, 1);
    }
    ESP_LOGI(TAG, "ES8311 at 0x%02x (chip id 0x%02x%02x), onboard speaker ready "
             "(I2C SDA=%d SCL=%d, I2S MCLK=%d BCLK=%d WS=%d DOUT=%d, PA=%d)",
             addr, id1, id2, SPK_I2C_SDA_GPIO, SPK_I2C_SCL_GPIO, SPK_I2S_MCLK_GPIO,
             SPK_I2S_BCLK_GPIO, SPK_I2S_LRCK_GPIO, SPK_I2S_DOUT_GPIO, SPK_PA_CTRL_GPIO);
}

bool spk_out_is_ready(void)
{
    return s_ready;
}

bool spk_out_is_active(void)
{
    return s_active;
}

void spk_out_pause(void)
{
    if (!s_ready || !s_task) {
        return;
    }
    /* bt_connected is already true when this is called, so the speaker task
       parks itself after the current ~12 ms I2S chunk. Wait for that before
       A2DP starts pulling from the PCM ring. */
    for (int i = 0; i < 40 && s_active; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (s_active) {
        ESP_LOGW(TAG, "Onboard speaker did not park in time");
    }
}
