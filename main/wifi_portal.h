#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Always-on open Wi-Fi SoftAP with a captive portal.
 *
 * Clients associating with the open AP get a 192.168.5.x/24 DHCP lease and
 * every DNS query is answered with 192.168.5.1. HTTP requests to unknown
 * hosts/paths are redirected by the portal's wildcard handler to
 * http://192.168.5.1/ so phones/laptops pop up the control page automatically.
 *
 * The AP is independent from Bluetooth state: BT connect/disconnect never
 * starts, stops or reconfigures Wi-Fi.
 */
void wifi_portal_init(void);

/* True when an IPv4 address (host byte order) belongs to the SoftAP subnet
   192.168.5.0/24. Used e.g. to apply gentler upload throttling over Wi-Fi. */
bool wifi_portal_is_client_ip(uint32_t ip_host_order);

/* True when the peer of socket `fd` belongs to the SoftAP subnet
   192.168.5.0/24. Handles both AF_INET and the dual-stack IPv4-mapped
   AF_INET6 addresses seen on esp_http_server sockets (PF_INET6). */
bool wifi_portal_fd_is_client(int fd);
