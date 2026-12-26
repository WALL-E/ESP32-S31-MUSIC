/*
 * Open Wi-Fi SoftAP + DNS hijack for the captive portal.
 *
 * Network plan:
 *   Ethernet : 192.168.4.1/24 (static, unchanged)
 *   SoftAP   : 192.168.5.1/24 (own subnet, so it never collides with Ethernet)
 *   DHCP pool: handed out by lwIP's built-in DHCP server (192.168.5.x)
 *
 * Captive portal flow:
 *   1. Every DNS A query on 192.168.5.1:53 is answered with 192.168.5.1
 *      (AAAA/HTTPS/etc. get an empty NOERROR reply so clients fall back fast).
 *   2. The portal HTTP server on port 80 has a wildcard GET handler that
 *      redirects unknown paths to http://192.168.5.1/ (see eth_portal.c).
 *   3. DHCP option 114 also advertises http://192.168.5.1/ to clients that
 *      support RFC 8910 captive portal identification.
 *
 * Bluetooth coexistence:
 *   - BT controller/Bluedroid stay on core 0, Wi-Fi task stays on core 1
 *     (see sdkconfig).
 *   - Fixed channel + HT20 + no station interface (no scans).
 *   - AP lifecycle is decoupled from BT events; the AP never stops on BT
 *     activity.
 *   - A2DP streaming otherwise starves the SoftAP on the shared 2.4 GHz radio
 *     (measured 60-90% packet loss). This module therefore reports Wi-Fi
 *     client activity (association, DNS queries) through
 *     bt_a2dp_wifi_activity(): A2DP media is suspended while a client is
 *     active and resumes automatically after a few idle seconds, while the
 *     Bluetooth ACL link and pairing stay connected the whole time.
 */
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "app_state.h"
#include "bt_a2dp.h"
#include "wifi_portal.h"

#define TAG "WIFI_AP"

#define WIFI_AP_SSID         "ESP32-S31-Music"
#define WIFI_AP_CHANNEL      11
#define WIFI_AP_MAX_CONN     4
#define WIFI_AP_IP_0         192
#define WIFI_AP_IP_1         168
#define WIFI_AP_IP_2         5
#define WIFI_AP_IP_3         1
#define WIFI_AP_IP_STR       "192.168.5.1"
#define WIFI_AP_CAPTIVE_URI  "http://192.168.5.1/"
#define DNS_HIJACK_PORT      53
#define DNS_TTL_SECONDS      60
#define DNS_TASK_STACK       4096
#define DNS_TASK_PRIO        2

static esp_netif_t *s_ap_netif;
static volatile bool s_dns_started;

/* ---------- DNS hijack ---------- */
typedef struct __attribute__((packed)) {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} dns_hdr_t;

/* Answer the first question with A 192.168.5.1 (or an empty NOERROR for
   non-A queries). Queries are tiny single-question stub queries; anything
   malformed is silently ignored. */
static size_t build_dns_reply(const uint8_t *rx, size_t rx_len, uint8_t *tx, size_t tx_cap)
{
    if (rx_len < sizeof(dns_hdr_t)) {
        return 0;
    }
    const dns_hdr_t *in = (const dns_hdr_t *)rx;
    if ((ntohs(in->flags) & 0x8000) != 0) {
        return 0;   /* a response, not a query */
    }
    if (ntohs(in->qdcount) == 0) {
        return 0;
    }

    /* Walk the first QNAME (uncompressed labels) to locate QTYPE/QCLASS */
    size_t off = sizeof(dns_hdr_t);
    while (off < rx_len && rx[off] != 0) {
        uint8_t lab = rx[off];
        if (lab & 0xC0) {
            return 0;   /* compressed question name: not expected in queries */
        }
        off += 1u + lab;
    }
    if (off >= rx_len || rx[off] != 0) {
        return 0;
    }
    off++;   /* terminating zero label */
    if (off + 4 > rx_len) {
        return 0;
    }
    uint16_t qtype = (uint16_t)((rx[off] << 8) | rx[off + 1]);
    uint16_t qclass = (uint16_t)((rx[off + 2] << 8) | rx[off + 3]);
    size_t qend = off + 4;
    if (qend > tx_cap) {
        return 0;
    }

    memset(tx, 0, qend);
    memcpy(tx, rx, sizeof(dns_hdr_t));
    /* QR=1, keep RD bit from query, RA=1 */
    tx[2] = (uint8_t)(0x80 | (rx[2] & 0x01));
    tx[3] = 0x80;
    tx[4] = 0x00; tx[5] = 0x01;   /* QDCOUNT = 1 */
    tx[6] = 0x00; tx[7] = 0x00;   /* ANCOUNT filled below */
    tx[8] = 0x00; tx[9] = 0x00;   /* NSCOUNT = 0 */
    tx[10] = 0x00; tx[11] = 0x00; /* ARCOUNT = 0 (drop EDNS OPT) */
    memcpy(tx + sizeof(dns_hdr_t), rx + sizeof(dns_hdr_t), qend - sizeof(dns_hdr_t));

    size_t pos = qend;
    uint16_t ancount = 0;
    if (qclass == 1 && (qtype == 1 || qtype == 255) && pos + 16 <= tx_cap) {
        /* Answer: pointer to QNAME at offset 12, TYPE A, CLASS IN, TTL, 4 bytes */
        tx[pos++] = 0xC0; tx[pos++] = 0x0C;
        tx[pos++] = 0x00; tx[pos++] = 0x01;
        tx[pos++] = 0x00; tx[pos++] = 0x01;
        tx[pos++] = (uint8_t)(DNS_TTL_SECONDS >> 24);
        tx[pos++] = (uint8_t)(DNS_TTL_SECONDS >> 16);
        tx[pos++] = (uint8_t)(DNS_TTL_SECONDS >> 8);
        tx[pos++] = (uint8_t)(DNS_TTL_SECONDS);
        tx[pos++] = 0x00; tx[pos++] = 0x04;
        tx[pos++] = WIFI_AP_IP_0;
        tx[pos++] = WIFI_AP_IP_1;
        tx[pos++] = WIFI_AP_IP_2;
        tx[pos++] = WIFI_AP_IP_3;
        ancount = 1;
    }
    tx[6] = (uint8_t)(ancount >> 8);
    tx[7] = (uint8_t)(ancount & 0xFF);
    return pos;
}

static void dns_hijack_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket() failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(DNS_HIJACK_PORT);
    bind_addr.sin_addr.s_addr = inet_addr(WIFI_AP_IP_STR);

    /* The AP netif/IP may still be coming up right after AP_START: retry bind */
    bool bound = false;
    for (int i = 0; i < 50; i++) {
        if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0) {
            bound = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!bound) {
        ESP_LOGE(TAG, "DNS bind %s:%d failed", WIFI_AP_IP_STR, DNS_HIJACK_PORT);
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "DNS hijack listening on %s:%d", WIFI_AP_IP_STR, DNS_HIJACK_PORT);

    uint8_t rx[512];
    uint8_t tx[512];
    while (1) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        /* A client is probing/resolving: give the radio to Wi-Fi for a moment */
        bt_a2dp_wifi_activity();
        size_t out_len = build_dns_reply(rx, (size_t)n, tx, sizeof(tx));
        if (out_len > 0) {
            sendto(sock, tx, out_len, 0, (struct sockaddr *)&from, from_len);
        }
    }
}

/* ---------- Wi-Fi event handling ---------- */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base != WIFI_EVENT) {
        return;
    }
    switch (id) {
    case WIFI_EVENT_AP_START: {
        /* The default AP handler runs first and brings the netif up. We had
           stopped DHCP server to change the IP, so start it explicitly here. */
        if (s_ap_netif) {
            esp_err_t err = esp_netif_dhcps_start(s_ap_netif);
            if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
                ESP_LOGW(TAG, "Failed to start DHCP server: %s", esp_err_to_name(err));
            }
        }
        app_state_lock();
        g_app_state.wifi_ap_active = true;
        g_app_state.wifi_clients = 0;
        app_state_unlock();
        ESP_LOGI(TAG, "SoftAP started: SSID \"%s\" (open, channel %d), IP %s/24",
                 WIFI_AP_SSID, WIFI_AP_CHANNEL, WIFI_AP_IP_STR);
        if (!s_dns_started) {
            s_dns_started = true;
            if (xTaskCreatePinnedToCore(dns_hijack_task, "dns_hijack", DNS_TASK_STACK,
                                        NULL, DNS_TASK_PRIO, NULL, 1) != pdPASS) {
                s_dns_started = false;
                ESP_LOGE(TAG, "Failed to create DNS hijack task");
            }
        }
        break;
    }
    case WIFI_EVENT_AP_STOP:
        app_state_lock();
        g_app_state.wifi_ap_active = false;
        g_app_state.wifi_clients = 0;
        app_state_unlock();
        ESP_LOGW(TAG, "SoftAP stopped");
        break;
    case WIFI_EVENT_AP_STACONNECTED: {
        const wifi_event_ap_staconnected_t *e = (const wifi_event_ap_staconnected_t *)data;
        app_state_lock();
        g_app_state.wifi_clients++;
        int clients = g_app_state.wifi_clients;
        app_state_unlock();
        ESP_LOGI(TAG, "Wi-Fi client " MACSTR " joined (aid=%d, clients=%d)",
                 MAC2STR(e->mac), e->aid, clients);
        /* Let association/DHCP run with the radio tuned for Wi-Fi */
        bt_a2dp_wifi_activity();
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        const wifi_event_ap_stadisconnected_t *e = (const wifi_event_ap_stadisconnected_t *)data;
        app_state_lock();
        if (g_app_state.wifi_clients > 0) {
            g_app_state.wifi_clients--;
        }
        int clients = g_app_state.wifi_clients;
        app_state_unlock();
        ESP_LOGI(TAG, "Wi-Fi client " MACSTR " left (aid=%d, reason=%d, clients=%d)",
                 MAC2STR(e->mac), e->aid, e->reason, clients);
        /* Refresh the activity timestamp so the A2DP resume keeps a short
           grace period after the last client leaves (protects against a
           client briefly dropping and re-associating). */
        bt_a2dp_wifi_activity();
        break;
    }
    default:
        break;
    }
}

/* ---------- public helpers ---------- */
bool wifi_portal_is_client_ip(uint32_t ip_host_order)
{
    return (ip_host_order & 0xFFFFFF00u) ==
           (((uint32_t)WIFI_AP_IP_0 << 24) | ((uint32_t)WIFI_AP_IP_1 << 16) |
            ((uint32_t)WIFI_AP_IP_2 << 8));
}

bool wifi_portal_fd_is_client(int fd)
{
    if (fd < 0) {
        return false;
    }
    struct sockaddr_storage ss;
    socklen_t ss_len = sizeof(ss);
    memset(&ss, 0, sizeof(ss));
    if (getpeername(fd, (struct sockaddr *)&ss, &ss_len) != 0) {
        return false;
    }
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *sa4 = (const struct sockaddr_in *)&ss;
        return wifi_portal_is_client_ip(ntohl(sa4->sin_addr.s_addr));
    }
#if CONFIG_LWIP_IPV6
    if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)&ss;
        /* esp_http_server listens on PF_INET6, so IPv4 clients appear as
           IPv4-mapped addresses ::ffff:a.b.c.d */
        static const uint8_t v4mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (memcmp(sa6->sin6_addr.s6_addr, v4mapped, sizeof(v4mapped)) == 0) {
            uint32_t ip = ((uint32_t)sa6->sin6_addr.s6_addr[12] << 24) |
                          ((uint32_t)sa6->sin6_addr.s6_addr[13] << 16) |
                          ((uint32_t)sa6->sin6_addr.s6_addr[14] << 8) |
                          (uint32_t)sa6->sin6_addr.s6_addr[15];
            return wifi_portal_is_client_ip(ip);
        }
    }
#endif
    return false;
}

/* ---------- public init ---------- */
void wifi_portal_init(void)
{
    /* Note: esp_coex_preference_set() is a no-op stub on esp32s31; Wi-Fi
       priority during A2DP streaming is handled by the media yield in
       bt_a2dp.c (see coexist notes above). */
    esp_err_t err = ESP_OK;
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) {
        ESP_LOGE(TAG, "Failed to create AP netif");
        return;
    }

    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register Wi-Fi event handler: %s", esp_err_to_name(err));
        return;
    }

    /* Switch the default AP netif (192.168.4.1) to its own subnet 192.168.5.1
       so it can coexist with the Ethernet static IP 192.168.4.1. The DHCP
       server must be stopped while the IP is changed; it is started again in
       the AP_START handler. */
    err = esp_netif_dhcps_stop(s_ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcps_stop: %s", esp_err_to_name(err));
    }
    esp_netif_ip_info_t ip_info;
    memset(&ip_info, 0, sizeof(ip_info));
    IP4_ADDR(&ip_info.ip, WIFI_AP_IP_0, WIFI_AP_IP_1, WIFI_AP_IP_2, WIFI_AP_IP_3);
    IP4_ADDR(&ip_info.gw, WIFI_AP_IP_0, WIFI_AP_IP_1, WIFI_AP_IP_2, WIFI_AP_IP_3);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    err = esp_netif_set_ip_info(s_ap_netif, &ip_info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Set AP IP %s failed: %s", WIFI_AP_IP_STR, esp_err_to_name(err));
        return;
    }

    /* DHCP option 114 (captive portal URI); stored pointer must stay valid. */
    static const char captive_uri[] = WIFI_AP_CAPTIVE_URI;
    err = esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
                                 (void *)captive_uri, sizeof(captive_uri) - 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Set DHCP captive portal URI failed: %s", esp_err_to_name(err));
    }

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(err));
        return;
    }

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strncpy((char *)ap_cfg.ap.ssid, WIFI_AP_SSID, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(WIFI_AP_SSID);
    ap_cfg.ap.channel = WIFI_AP_CHANNEL;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.ssid_hidden = 0;
    ap_cfg.ap.max_connection = WIFI_AP_MAX_CONN;
    ap_cfg.ap.beacon_interval = 100;
    ap_cfg.ap.dtim_period = 1;

    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
        return;
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        return;
    }

    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps failed: %s", esp_err_to_name(err));
    }

    /* Keep the AP at 20 MHz for more airtime headroom next to BT. */
    err = esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_bandwidth failed: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Open SoftAP initialized (SSID \"%s\", IP %s, portal %s)",
             WIFI_AP_SSID, WIFI_AP_IP_STR, WIFI_AP_CAPTIVE_URI);
}
