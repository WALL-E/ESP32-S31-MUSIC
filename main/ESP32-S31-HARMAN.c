#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"

#include "app_state.h"
#include "mp3_player.h"
#include "bt_a2dp.h"
#include "eth_portal.h"
#include "wifi_portal.h"
#include "usb_drive.h"
#include "upload_server.h"
#include "spk_out.h"

static const char *TAG = "APP_MAIN";

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    app_state_init();

    /* MP3 decoder + PCM ring buffer (songs are loaded from a USB drive) */
    mp3_player_init();

    /* Onboard speaker fallback (ES8311 + NS4150B), used while no Bluetooth
       speaker is connected */
    spk_out_init();

    /* USB host: mounts an inserted flash drive at /usb and scans MP3 files */
    usb_drive_init();

    /* Ethernet (YT8531 RGMII) + static IP + HTTP portal / REST API */
    eth_portal_init();

    /* Second HTTP server (port 8081) dedicated to music uploads */
    upload_server_init();

    /* Always-on open Wi-Fi SoftAP (192.168.5.1/24) + DNS hijack for the captive portal.
       Independent from BT: BT events never start/stop/reconfigure Wi-Fi. */
    wifi_portal_init();

    /* Classic Bluetooth A2DP Source + AVRCP Controller */
    bt_a2dp_init();

    ESP_LOGI(TAG, "Ready! Connect PC Ethernet to the board and open http://192.168.4.1");
}
