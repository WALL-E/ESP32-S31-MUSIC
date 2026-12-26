/*
 * Ethernet (YT8531 RGMII PHY on ESP32-S31 EMAC) + static IP + HTTP portal & REST API.
 *
 * The board is connected directly to a PC through the RJ45 port, so the
 * interface uses a fixed address (192.168.4.1/24) instead of DHCP.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/param.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "app_state.h"
#include "bt_a2dp.h"
#include "mp3_player.h"
#include "wifi_portal.h"
#include "eth_portal.h"
#include "spk_out.h"

#define TAG "PORTAL"

/* Static IPv4 configuration for the PC <-> board Ethernet link */
#define ETH_LOCAL_IP_0   192
#define ETH_LOCAL_IP_1   168
#define ETH_LOCAL_IP_2   4
#define ETH_LOCAL_IP_3   1
#define ETH_LOCAL_IP_STR "192.168.4.1"

/* ESP32-S31 Functional-Core Board: YT8531 PHY on RGMII, PHY reset on GPIO7.
   All RGMII/MDIO pins come from ETH_ESP32_EMAC_DEFAULT_CONFIG(). */
#define ETH_PHY_RST_GPIO 7

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

/* ---------- Ethernet driver ---------- */
static esp_err_t eth_phy_yt8531_specific_init(esp_eth_handle_t eth_handle)
{
    /* YT8531 disables auto-negotiation after a hardware reset. */
    bool auto_nego_en = true;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_S_AUTONEGO, &auto_nego_en),
                        TAG, "set auto negotiation failed");

    /* RGMII needs ~2 ns clock delays on both Tx and Rx paths. */
    esp_eth_phy_reg_rw_data_t phy_reg = { .reg_value_p = NULL };
    uint32_t reg_val;
    phy_reg.reg_value_p = &reg_val;

    /* EXT_CHIP_CONFIG (0xA001), bit[8]: rxc_dly_en */
    reg_val = 0xA001;
    phy_reg.reg_addr = 0x1E;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg),
                        TAG, "write EXT addr reg failed");
    phy_reg.reg_addr = 0x1F;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &phy_reg),
                        TAG, "read Chip_Config failed");
    reg_val |= (1U << 8);
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg),
                        TAG, "write Chip_Config failed");

    /* EXT_RGMII_CONFIG1 (0xA003), bits[7:0]: Tx delay ~2 ns (13 x 150 ps) */
    reg_val = 0xA003;
    phy_reg.reg_addr = 0x1E;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg),
                        TAG, "write EXT addr reg failed");
    phy_reg.reg_addr = 0x1F;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &phy_reg),
                        TAG, "read RGMII_Config1 failed");
    reg_val = (reg_val & ~0x00FFU) | (13U << 4) | (13U << 0);
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg),
                        TAG, "write RGMII_Config1 failed");

    ESP_LOGI(TAG, "YT8531 RGMII delays configured (Rx ~2 ns, Tx ~2 ns)");
    return ESP_OK;
}

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED: {
        uint8_t mac_addr[6] = {0};
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
        esp_eth_ioctl(eth_handle, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
        const char *speed_str = (speed == ETH_SPEED_1000M) ? "1000M" :
                                (speed == ETH_SPEED_100M) ? "100M" : "10M";
        ESP_LOGI(TAG, "Ethernet link up: %s %s-duplex, MAC %02x:%02x:%02x:%02x:%02x:%02x",
                 speed_str, duplex == ETH_DUPLEX_FULL ? "full" : "half",
                 mac_addr[0], mac_addr[1], mac_addr[2],
                 mac_addr[3], mac_addr[4], mac_addr[5]);
        app_state_lock();
        g_app_state.eth_link_up = true;
        app_state_unlock();
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet link down");
        app_state_lock();
        g_app_state.eth_link_up = false;
        app_state_unlock();
        break;
    case ETHERNET_EVENT_STOP:
        ESP_LOGI(TAG, "Ethernet stopped");
        break;
    default:
        break;
    }
}

static esp_err_t ethernet_init(void)
{
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = ESP_ETH_PHY_ADDR_AUTO;
    phy_config.reset_gpio_num = ETH_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    ESP_RETURN_ON_FALSE(mac, ESP_FAIL, TAG, "create MAC failed");

    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    if (!phy) {
        mac->del(mac);
        ESP_LOGE(TAG, "create PHY failed");
        return ESP_FAIL;
    }

    esp_eth_handle_t eth_handle = NULL;
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_err_t ret = esp_eth_driver_install(&config, &eth_handle);
    if (ret != ESP_OK) {
        mac->del(mac);
        phy->del(phy);
        ESP_LOGE(TAG, "ethernet driver install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = eth_phy_yt8531_specific_init(eth_handle);
    if (ret != ESP_OK) {
        /* Keep going: the driver still retries auto-negotiation on link up. */
        ESP_LOGW(TAG, "YT8531 specific init failed: %s", esp_err_to_name(ret));
    }

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(eth_netif, ESP_ERR_NO_MEM, TAG, "create eth netif failed");

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handle);
    ESP_RETURN_ON_FALSE(glue, ESP_ERR_NO_MEM, TAG, "create eth netif glue failed");
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, glue));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                               eth_event_handler, NULL));

    /* Static IP for direct PC connection: 192.168.4.1/24 (no DHCP server). */
    esp_err_t stop_ret = esp_netif_dhcpc_stop(eth_netif);
    if (stop_ret != ESP_OK && stop_ret != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcpc stop: %s", esp_err_to_name(stop_ret));
    }
    esp_netif_ip_info_t ip_info = {0};
    IP4_ADDR(&ip_info.ip, ETH_LOCAL_IP_0, ETH_LOCAL_IP_1, ETH_LOCAL_IP_2, ETH_LOCAL_IP_3);
    IP4_ADDR(&ip_info.gw, ETH_LOCAL_IP_0, ETH_LOCAL_IP_1, ETH_LOCAL_IP_2, ETH_LOCAL_IP_3);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    ret = esp_netif_set_ip_info(eth_netif, &ip_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "set static IP failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_eth_start(eth_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ethernet start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    char ip_str[16];
    inet_ntoa_r(ip_info.ip.addr, ip_str, sizeof(ip_str));
    app_state_lock();
    strncpy(g_app_state.eth_ip, ip_str, sizeof(g_app_state.eth_ip) - 1);
    g_app_state.eth_ip[sizeof(g_app_state.eth_ip) - 1] = '\0';
    app_state_unlock();
    ESP_LOGI(TAG, "Ethernet ready, static IP %s/24 (PC side: 192.168.4.100/24)", ip_str);
    return ESP_OK;
}

/* ---------- JSON helpers ---------- */
static void json_escape(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    for (size_t i = 0; src[i] && j + 2 < dst_size; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = c;
        } else if ((unsigned char)c < 0x20) {
            j += (size_t)snprintf(dst + j, dst_size - j, "\\u%04x", (unsigned char)c);
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static bool json_get_string(const char *body, const char *key, char *out, size_t out_size)
{
    out[0] = '\0';
    if (!body) {
        return false;
    }
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(body, pattern);
    if (!p) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < out_size) {
        if (*p == '\\' && p[1]) {
            p++;
        }
        out[j++] = *p++;
    }
    out[j] = '\0';
    return true;
}

static bool json_get_int(const char *body, const char *key, int *out)
{
    if (!body) {
        return false;
    }
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(body, pattern);
    if (!p) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == ':' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (!isdigit((unsigned char)*p) && *p != '-') {
        return false;
    }
    *out = (int)strtol(p, NULL, 10);
    return true;
}

static esp_err_t read_post_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    size_t remaining = req->content_len;
    if (remaining >= buf_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t offset = 0;
    while (remaining > 0) {
        int ret = httpd_req_recv(req, buf + offset, remaining);
        if (ret <= 0) {
            return ESP_FAIL;
        }
        offset += (size_t)ret;
        remaining -= (size_t)ret;
    }
    buf[offset] = '\0';
    return ESP_OK;
}

static esp_err_t send_json(httpd_req_t *req, const char *json)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    return send_json(req, "{\"ok\":true}");
}

/* Requests from SoftAP clients (192.168.5.0/24) tell the Bluetooth side to
   yield the shared 2.4 GHz radio for a moment so the Wi-Fi portal stays fast;
   A2DP media resumes automatically after a few idle seconds. Ethernet
   requests (192.168.4.0/24) never trigger this. */
static void portal_note_wifi_activity(httpd_req_t *req)
{
    if (wifi_portal_fd_is_client(httpd_req_to_sockfd(req))) {
        bt_a2dp_wifi_activity();
    }
}

/* ---------- HTTP handlers ---------- */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    /* Worst case size: every escaped name can be twice as long as its raw
       form, plus a fixed amount of JSON syntax per entry. The song library is
       no longer embedded here; it is fetched separately via /api/songs. */
    size_t cap = 4096 +
                 (size_t)(MAX_BT_DEVICES + BT_PAIRED_MAX) * (APP_NAME_MAX * 2 + 128);
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        buf = malloc(cap);
        if (!buf) {
            return ESP_ERR_NO_MEM;
        }
    }
    size_t pos = 0;
    int n = 0;

    /* Bonded-device list comes from the BT stack / NVS, so fetch it before
       taking the app-state lock. */
    bt_paired_t paired[BT_PAIRED_MAX];
    int paired_count = bt_a2dp_get_paired(paired, BT_PAIRED_MAX);

    /* Default speaker address/name (also from NVS, fetch before taking lock) */
    char def_addr[BT_ADDR_STR_LEN] = {0};
    char def_name[APP_NAME_MAX] = {0};
    char safe_def_name[APP_NAME_MAX * 2];
    bt_a2dp_get_default(def_addr, sizeof(def_addr), def_name, sizeof(def_name));
    json_escape(def_name, safe_def_name, sizeof(safe_def_name));

    app_state_lock();
    const char *bt_text[] = {"待初始化", "扫描中", "就绪", "连接中", "已连接", "断开中"};
    const char *player_text[] = {"空闲", "加载中", "播放中", "已暂停", "已停止", "错误"};
    int bt_idx = g_app_state.bt_state < 0 ? 0 : g_app_state.bt_state;
    int pl_idx = g_app_state.player_state < 0 ? 0 : g_app_state.player_state;
    if (bt_idx > 5) { bt_idx = 0; }
    if (pl_idx > 5) { pl_idx = 0; }

    char safe_name[APP_NAME_MAX * 2];
    char safe_err[128];
    json_escape(g_app_state.peer_name, safe_name, sizeof(safe_name));
    json_escape(g_app_state.bt_error, safe_err, sizeof(safe_err));
    char safe_cur[APP_NAME_MAX * 2];
    json_escape(g_app_state.current_song_name, safe_cur, sizeof(safe_cur));
    char safe_up[APP_NAME_MAX * 2];
    json_escape(g_app_state.upload_name, safe_up, sizeof(safe_up));

    unsigned int_free = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unsigned int_largest = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unsigned int_min = (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unsigned ps_free = (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    n += snprintf(buf + pos, cap - pos,
                  "{\"ip\":\"%s\",\"eth_link\":%s,\"usb_mounted\":%s,"
                  "\"wifi_ap_active\":%s,\"wifi_ip\":\"%s\",\"wifi_clients\":%d,"
                  "\"default_addr\":\"%s\",\"default_name\":\"%s\","
                  "\"bt_state\":%d,\"bt_state_text\":\"%s\",\"bt_connected\":%s,"
                  "\"media_started\":%s,\"peer_name\":\"%s\",\"peer_addr\":\"%s\","
                  "\"ssp_code\":%" PRIu32 ",\"ssp_code_valid\":%s,\"bt_error\":\"%s\","
                  "\"player_state\":%d,\"player_state_text\":\"%s\","
                  "\"current_song\":%d,\"current_song_name\":\"%s\","
                  "\"volume\":%u,\"elapsed_sec\":%u,\"duration_sec\":%u,\"underflows\":%u,"
                  "\"codec\":\"SBC\",\"a2d_rate\":%d,\"a2d_channels\":%d,"
                  "\"sbc_mode\":\"%s\",\"sbc_block_len\":%u,\"sbc_subbands\":%u,\"sbc_alloc\":\"%s\","
                  "\"sbc_bitpool_min\":%u,\"sbc_bitpool_max\":%u,"
                  "\"uploading\":%s,\"upload_name\":\"%s\",\"upload_total\":%u,\"upload_received\":%u,"
                  "\"spk_ready\":%s,\"spk_active\":%s,"
                  "\"usb_free_bytes\":%" PRIu64 ",\"usb_total_bytes\":%" PRIu64 ","
                  "\"song_count\":%d,\"lib_ver\":%" PRIu32 ","
                  "\"int_free\":%u,\"int_largest\":%u,\"int_min\":%u,\"psram_free\":%u,"
                  "\"devices\":[",
                  g_app_state.eth_ip, g_app_state.eth_link_up ? "true" : "false",
                  g_app_state.usb_mounted ? "true" : "false",
                  g_app_state.wifi_ap_active ? "true" : "false",
                  g_app_state.wifi_ip, g_app_state.wifi_clients,
                  def_addr, safe_def_name,
                  g_app_state.bt_state, bt_text[bt_idx],
                  g_app_state.bt_connected ? "true" : "false",
                  g_app_state.media_started ? "true" : "false",
                  safe_name, g_app_state.peer_addr,
                  g_app_state.ssp_code, g_app_state.ssp_code_valid ? "true" : "false",
                  safe_err,
                  g_app_state.player_state, player_text[pl_idx],
                  g_app_state.current_song, safe_cur,
                  g_app_state.volume, (unsigned)g_app_state.elapsed_sec,
                  (unsigned)g_app_state.duration_sec, (unsigned)g_app_state.underflows,
                  g_app_state.a2d_rate, g_app_state.a2d_channels,
                  g_app_state.sbc_mode, (unsigned)g_app_state.sbc_block_len,
                  (unsigned)g_app_state.sbc_subbands, g_app_state.sbc_alloc,
                  (unsigned)g_app_state.sbc_bitpool_min, (unsigned)g_app_state.sbc_bitpool_max,
                  g_app_state.uploading ? "true" : "false", safe_up,
                  (unsigned)g_app_state.upload_total, (unsigned)g_app_state.upload_received,
                  spk_out_is_ready() ? "true" : "false",
                  spk_out_is_active() ? "true" : "false",
                  (uint64_t)g_app_state.usb_free_bytes, (uint64_t)g_app_state.usb_total_bytes,
                  g_app_state.song_count, g_app_state.lib_ver,
                  int_free, int_largest, int_min, ps_free);
    if (n < 0 || (size_t)n >= cap - pos) {
        app_state_unlock();
        free(buf);
        return ESP_ERR_NO_MEM;
    }
    pos += (size_t)n;

    for (int i = 0; i < g_app_state.device_count; i++) {
        if (pos + APP_NAME_MAX * 2 + 128 >= cap) {
            break;
        }
        bt_device_t *d = &g_app_state.devices[i];
        char dn[APP_NAME_MAX * 2];
        json_escape(d->name, dn, sizeof(dn));
        n = snprintf(buf + pos, cap - pos,
                     "%s{\"addr\":\"%s\",\"name\":\"%s\",\"rssi\":%" PRId32 ",\"audio\":%s}",
                     i ? "," : "", d->addr, dn, d->rssi, d->audio_device ? "true" : "false");
        if (n <= 0 || (size_t)n >= cap - pos) {
            break;
        }
        pos += (size_t)n;
    }
    if (pos < cap) {
        n = snprintf(buf + pos, cap - pos, "],\"paired\":[");
        if (n > 0 && (size_t)n < cap - pos) {
            pos += (size_t)n;
        }
    }
    for (int i = 0; i < paired_count; i++) {
        if (pos + APP_NAME_MAX * 2 + 128 >= cap) {
            break;
        }
        char pn[APP_NAME_MAX * 2];
        json_escape(paired[i].name, pn, sizeof(pn));
        n = snprintf(buf + pos, cap - pos,
                     "%s{\"addr\":\"%s\",\"name\":\"%s\"}",
                     i ? "," : "", paired[i].addr, pn);
        if (n <= 0 || (size_t)n >= cap - pos) {
            break;
        }
        pos += (size_t)n;
    }
    int rate, channels;
    bt_a2dp_get_pcm_format(&rate, &channels);
    if (pos < cap) {
        snprintf(buf + pos, cap - pos, "],\"pcm_rate\":%d,\"pcm_channels\":%d}", rate, channels);
    }
    app_state_unlock();

    esp_err_t ret = send_json(req, buf);
    free(buf);
    return ret;
}

static esp_err_t scan_post_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    bt_a2dp_start_discovery();
    return send_ok(req);
}

static esp_err_t connect_post_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    char body[512];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"error\":\"请求过大\"}");
    }
    char addr[64], name[APP_NAME_MAX];
    json_get_string(body, "addr", addr, sizeof(addr));
    json_get_string(body, "name", name, sizeof(name));
    if (addr[0] == '\0') {
        return send_json(req, "{\"ok\":false,\"error\":\"缺少设备地址\"}");
    }
    bt_a2dp_connect(addr, name);
    return send_ok(req);
}

static esp_err_t disconnect_post_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    bt_a2dp_disconnect();
    return send_ok(req);
}

static esp_err_t simple_cmd_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    const char *uri = req->uri;
    if (strcmp(uri, "/api/rescan") == 0) {
        /* In-place refresh on the decoder task: keeps the current song playing */
        mp3_player_refresh_library();
    }
    return send_ok(req);
}

static esp_err_t default_device_post_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    char body[512];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"error\":\"请求过大\"}");
    }
    char addr[64], name[APP_NAME_MAX];
    json_get_string(body, "addr", addr, sizeof(addr));
    json_get_string(body, "name", name, sizeof(name));
    if (addr[0] == '\0') {
        return send_json(req, "{\"ok\":false,\"error\":\"缺少设备地址\"}");
    }
    bt_a2dp_set_default(addr, name);
    return send_ok(req);
}

static esp_err_t volume_post_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    char body[128];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        return send_json(req, "{\"ok\":false}");
    }
    int vol = -1;
    if (!json_get_int(body, "volume", &vol)) {
        return send_json(req, "{\"ok\":false,\"error\":\"缺少音量\"}");
    }
    if (vol < 0) { vol = 0; }
    if (vol > 127) { vol = 127; }
    bt_a2dp_set_volume((uint8_t)vol);
    return send_ok(req);
}

/* ---------- Paged / searchable song library endpoint ---------- */
#define SONGS_PAGE_DEFAULT 50
#define SONGS_PAGE_MAX     200
#define SONG_QUERY_MAX     128

/* Decode a URL-encoded query value (UTF-8 passes through byte-wise). */
static void url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_size; i++) {
        char c = src[i];
        if (c == '%' && src[i + 1] && src[i + 2] &&
            isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            dst[j++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (c == '+') {
            dst[j++] = ' ';
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

/* Case-insensitive (ASCII) substring match; UTF-8 bytes compare verbatim. */
static bool str_contains_ci(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0) {
        return true;
    }
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') {
                a = (unsigned char)(a + ('a' - 'A'));
            }
            if (b >= 'A' && b <= 'Z') {
                b = (unsigned char)(b + ('a' - 'A'));
            }
            if (a != b) {
                break;
            }
            i++;
        }
        if (i == nl) {
            return true;
        }
    }
    return false;
}

/* GET /api/songs?offset=0&limit=50&q=<urlencoded>
   Returns one page of the library plus the total number of matches. The
   library version is included so the page can detect a rescan/upload. */
static esp_err_t songs_get_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    int offset = 0;
    int limit = SONGS_PAGE_DEFAULT;
    char query[SONG_QUERY_MAX] = {0};

    char qry[384];
    if (httpd_req_get_url_query_str(req, qry, sizeof(qry)) == ESP_OK) {
        char val[320];
        if (httpd_query_key_value(qry, "offset", val, sizeof(val)) == ESP_OK) {
            offset = atoi(val);
        }
        if (httpd_query_key_value(qry, "limit", val, sizeof(val)) == ESP_OK) {
            limit = atoi(val);
        }
        if (httpd_query_key_value(qry, "q", val, sizeof(val)) == ESP_OK) {
            url_decode(val, query, sizeof(query));
        }
    }
    if (offset < 0) {
        offset = 0;
    }
    if (limit < 1) {
        limit = 1;
    }
    if (limit > SONGS_PAGE_MAX) {
        limit = SONGS_PAGE_MAX;
    }

    size_t cap = 512 + (size_t)limit * (APP_NAME_MAX * 2 + 64);
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        buf = malloc(cap);
        if (!buf) {
            return ESP_ERR_NO_MEM;
        }
    }

    char safe_q[SONG_QUERY_MAX * 2];
    json_escape(query, safe_q, sizeof(safe_q));

    app_state_lock();
    uint32_t ver = g_app_state.lib_ver;
    int song_count = g_app_state.song_count;
    int total = 0;
    for (int i = 0; i < song_count; i++) {
        if (query[0] == '\0' || str_contains_ci(g_app_state.songs[i].name, query)) {
            total++;
        }
    }

    int n = snprintf(buf, cap,
                     "{\"lib_ver\":%" PRIu32 ",\"song_count\":%d,\"query\":\"%s\","
                     "\"total\":%d,\"offset\":%d,\"limit\":%d,\"songs\":[",
                     ver, song_count, safe_q, total, offset, limit);
    if (n < 0 || (size_t)n >= cap) {
        app_state_unlock();
        free(buf);
        return ESP_ERR_NO_MEM;
    }
    size_t pos = (size_t)n;

    int matched = 0;
    int emitted = 0;
    for (int i = 0; i < song_count && emitted < limit; i++) {
        song_t *s = &g_app_state.songs[i];
        if (query[0] != '\0' && !str_contains_ci(s->name, query)) {
            continue;
        }
        if (matched++ < offset) {
            continue;
        }
        char sn[APP_NAME_MAX * 2];
        json_escape(s->name, sn, sizeof(sn));
        n = snprintf(buf + pos, cap - pos,
                     "%s{\"index\":%d,\"name\":\"%s\",\"size\":%u}",
                     emitted ? "," : "", i, sn, (unsigned)s->size);
        if (n <= 0 || (size_t)n >= cap - pos) {
            break;
        }
        pos += (size_t)n;
        emitted++;
    }
    app_state_unlock();

    if (pos < cap) {
        snprintf(buf + pos, cap - pos, "]}");
    }

    esp_err_t ret = send_json(req, buf);
    free(buf);
    return ret;
}

/* Captive-portal catch-all: any unknown GET (e.g. Android /generate_204,
   iOS /hotspot-detect.html, Windows /connecttest.txt or a DNS-hijacked host)
   is redirected to the portal on the local interface address. Exact routes
   registered earlier (/, /api/...) keep priority. */
static esp_err_t captive_redirect_handler(httpd_req_t *req)
{
    portal_note_wifi_activity(req);
    char local_ip[16] = "192.168.5.1";
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_in sa;
    socklen_t sa_len = sizeof(sa);
    if (fd >= 0 && getsockname(fd, (struct sockaddr *)&sa, &sa_len) == 0 &&
        sa.sin_family == AF_INET) {
        snprintf(local_ip, sizeof(local_ip), "%s", inet_ntoa(sa.sin_addr));
    }

    char loc[32];
    snprintf(loc, sizeof(loc), "http://%s/", local_ip);
    char body[256];
    snprintf(body, sizeof(body),
             "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
             "<meta http-equiv=\"refresh\" content=\"0;url=%s\"></head>"
             "<body>Redirecting to <a href=\"%s\">%s</a></body></html>",
             loc, loc, loc);

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

#define REGISTER_HANDLER(uri_str, method_val, handler_fn) do { \
    httpd_uri_t u = { .uri = (uri_str), .method = (method_val), .handler = (handler_fn) }; \
    httpd_register_uri_handler(server, &u); \
} while (0)

static void start_http_server(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;
    config.max_open_sockets = 10;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    config.task_priority = 10;
    config.core_id = 1;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 10;
    config.uri_match_fn = httpd_uri_match_wildcard;

    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);

    REGISTER_HANDLER("/", HTTP_GET, root_get_handler);
    REGISTER_HANDLER("/api/status", HTTP_GET, status_get_handler);
    REGISTER_HANDLER("/api/songs", HTTP_GET, songs_get_handler);
    REGISTER_HANDLER("/api/scan", HTTP_POST, scan_post_handler);
    REGISTER_HANDLER("/api/connect", HTTP_POST, connect_post_handler);
    REGISTER_HANDLER("/api/disconnect", HTTP_POST, disconnect_post_handler);
    REGISTER_HANDLER("/api/default_device", HTTP_POST, default_device_post_handler);
    REGISTER_HANDLER("/api/rescan", HTTP_POST, simple_cmd_handler);
    REGISTER_HANDLER("/api/volume", HTTP_POST, volume_post_handler);
    /* Catch-all must be registered last so exact handlers above win */
    REGISTER_HANDLER("/*", HTTP_GET, captive_redirect_handler);

    ESP_LOGI(TAG, "HTTP portal started on %s:80", ETH_LOCAL_IP_STR);
}

void eth_portal_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(ethernet_init());
    start_http_server();
}
