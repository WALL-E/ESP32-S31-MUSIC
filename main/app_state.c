#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "app_state.h"

app_state_t g_app_state;
SemaphoreHandle_t g_state_mutex;

void app_state_init(void)
{
    memset(&g_app_state, 0, sizeof(g_app_state));
    g_state_mutex = xSemaphoreCreateMutex();
    g_app_state.bt_state = BT_STATE_IDLE;
    g_app_state.player_state = PLAYER_IDLE;
    g_app_state.current_song = -1;
    g_app_state.volume = 100;
    strcpy(g_app_state.eth_ip, "192.168.4.1");
    g_app_state.eth_link_up = false;
    g_app_state.wifi_ap_active = false;
    strcpy(g_app_state.wifi_ip, "192.168.5.1");
    g_app_state.wifi_clients = 0;
}

void app_state_set_bt_error(const char *fmt, ...)
{
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    app_state_lock();
    strncpy(g_app_state.bt_error, buf, sizeof(g_app_state.bt_error) - 1);
    g_app_state.bt_error[sizeof(g_app_state.bt_error) - 1] = '\0';
    app_state_unlock();
}
