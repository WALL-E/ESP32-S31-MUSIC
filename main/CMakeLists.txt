idf_component_register(SRCS "ESP32-S31-HARMAN.c"
                            "app_state.c"
                            "mp3_player.c"
                            "bt_a2dp.c"
                            "eth_portal.c"
                            "usb_drive.c"
                            "upload_server.c"
                            "minimp3/minimp3_impl.c"
                            "dr_flac_impl.c"
                    EMBED_FILES "portal/index.html"
                    PRIV_REQUIRES bt nvs_flash esp_eth esp_netif esp_event esp_http_server esp_psram esp_timer fatfs
                    INCLUDE_DIRS "." "minimp3")
