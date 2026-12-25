/*
 * USB Host (MSC) flash-drive support.
 *
 * The board acts as a USB host on its OTG port. When a mass-storage device
 * (USB flash drive) is attached it is mounted with FatFS at /usb and the MP3
 * library is rebuilt from the files in the drive's root directory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_err.h"
#include "usb/usb_host.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"

#include "app_state.h"
#include "mp3_player.h"
#include "upload_server.h"
#include "usb_drive.h"

#define TAG             "USB_DRIVE"
#define USB_MOUNT_POINT MP3_MOUNT_POINT

typedef struct {
    enum {
        USB_EVT_CONNECTED,
        USB_EVT_DISCONNECTED,
    } id;
    union {
        uint8_t address;
        msc_host_device_handle_t handle;
    } data;
} usb_msg_t;

static QueueHandle_t s_queue;
static msc_host_device_handle_t s_msc_dev;
static msc_host_vfs_handle_t s_vfs;
static volatile bool s_mounted;

static void usb_msc_cb(const msc_host_event_t *event, void *arg)
{
    (void)arg;
    usb_msg_t msg;
    if (event->event == MSC_DEVICE_CONNECTED) {
        msg.id = USB_EVT_CONNECTED;
        msg.data.address = event->device.address;
    } else if (event->event == MSC_DEVICE_DISCONNECTED) {
        msg.id = USB_EVT_DISCONNECTED;
        msg.data.handle = event->device.handle;
    } else {
        return;
    }
    if (s_queue) {
        xQueueSend(s_queue, &msg, 0);
    }
}

static void usb_lib_task(void *arg)
{
    (void)arg;
    const usb_host_config_t host_config = {
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_config));

    const msc_host_driver_config_t msc_config = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 1,
        .callback = usb_msc_cb,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(msc_host_install(&msc_config));

    ESP_LOGI(TAG, "USB host ready, waiting for a USB flash drive");
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

/* Diagnostic only: peek at the boot sector to tell which filesystem the drive
   uses, so a mount failure can be explained in the log. */
static void log_drive_filesystem(msc_host_device_handle_t dev)
{
    uint8_t *sec = malloc(512);
    if (!sec) {
        return;
    }
    if (msc_host_read_sector(dev, 0, sec, 512) != ESP_OK) {
        free(sec);
        return;
    }
    if (sec[510] != 0x55 || sec[511] != 0xAA) {
        ESP_LOGW(TAG, "Drive sector 0 has no MBR/VBR signature");
        free(sec);
        return;
    }
    if (memcmp(sec + 3, "EXFAT   ", 8) == 0 || memcmp(sec + 3, "NTFS    ", 8) == 0 ||
        memcmp(sec + 0x52, "FAT32   ", 8) == 0 || memcmp(sec + 0x36, "FAT16   ", 8) == 0) {
        ESP_LOGW(TAG, "Unpartitioned %s volume", (char *)sec + 3);
        free(sec);
        return;
    }
    uint32_t part_lba = (uint32_t)sec[0x1BE + 8] | ((uint32_t)sec[0x1BE + 9] << 8) |
                        ((uint32_t)sec[0x1BE + 10] << 16) | ((uint32_t)sec[0x1BE + 11] << 24);
    uint8_t ptype = sec[0x1BE + 4];
    free(sec);
    if (ptype == 0xEE) {
        ESP_LOGW(TAG, "Drive uses a GPT partition table; the board needs an MBR disk with a FAT32 partition");
        return;
    }
    ESP_LOGW(TAG, "Partition 1 type=0x%02X, start LBA=%" PRIu32, ptype, part_lba);
    sec = malloc(512);
    if (!sec) {
        return;
    }
    if (msc_host_read_sector(dev, part_lba, sec, 512) == ESP_OK) {
        char oem[12] = {0};
        memcpy(oem, sec + 3, 8);
        ESP_LOGW(TAG, "Partition 1 boot sector OEM='%s' (EXFAT/NTFS -> reformat as FAT32)", oem);
    }
    free(sec);
}

static void usb_app_task(void *arg)
{
    (void)arg;
    usb_msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (msg.id == USB_EVT_CONNECTED) {
            if (s_msc_dev) {
                ESP_LOGW(TAG, "Another USB storage device connected; only one drive is supported");
                continue;
            }
            msc_host_device_handle_t dev = NULL;
            esp_err_t err = msc_host_install_device(msg.data.address, &dev);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "msc_host_install_device failed: %s", esp_err_to_name(err));
                continue;
            }
            /* Log the USB IDs and capacity up front: helpful when the drive
               mounts fine vs. when it is not formatted as FAT */
            msc_host_device_info_t info;
            bool have_info = (msc_host_get_device_info(dev, &info) == ESP_OK);
            if (have_info) {
                uint64_t bytes = (uint64_t)info.sector_count * info.sector_size;
                ESP_LOGI(TAG, "USB storage detected: VID 0x%04X PID 0x%04X, %llu MB, %" PRIu32 " B/sector",
                         info.idVendor, info.idProduct, bytes / (1024 * 1024), info.sector_size);
            }

            const esp_vfs_fat_mount_config_t mount_cfg = {
                .format_if_mount_failed = false,
                .max_files = 8,
                .allocation_unit_size = 8192,
            };
            msc_host_vfs_handle_t vfs = NULL;
            err = msc_host_vfs_register(dev, USB_MOUNT_POINT, &mount_cfg, &vfs);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Mounting USB drive at %s failed: %s (drive must be FAT32/FAT16; exFAT/NTFS are not supported)",
                         USB_MOUNT_POINT, esp_err_to_name(err));
                log_drive_filesystem(dev);
                msc_host_uninstall_device(dev);
                continue;
            }
            s_msc_dev = dev;
            s_vfs = vfs;
            s_mounted = true;

            if (have_info) {
                uint64_t bytes = (uint64_t)info.sector_count * info.sector_size;
                ESP_LOGI(TAG, "USB drive mounted at %s: %llu MB (%" PRIu32 " B/sector)",
                         USB_MOUNT_POINT, bytes / (1024 * 1024), info.sector_size);
            } else {
                ESP_LOGI(TAG, "USB drive mounted at %s", USB_MOUNT_POINT);
            }

            app_state_lock();
            g_app_state.usb_mounted = true;
            app_state_unlock();

            mp3_player_on_media_ready();
            upload_server_mount_notify();
        } else if (msg.id == USB_EVT_DISCONNECTED) {
            if (!s_msc_dev || s_msc_dev != msg.data.handle) {
                continue;
            }
            ESP_LOGI(TAG, "USB drive removed");
            /* Abort any running upload and stop the decoder before unmounting FatFS */
            upload_server_unmount_notify();
            mp3_player_on_media_removed();
            if (s_vfs) {
                msc_host_vfs_unregister(s_vfs);
                s_vfs = NULL;
            }
            msc_host_uninstall_device(s_msc_dev);
            s_msc_dev = NULL;
            s_mounted = false;

            app_state_lock();
            g_app_state.usb_mounted = false;
            app_state_unlock();
            ESP_LOGI(TAG, "USB drive unmounted, waiting for a new drive");
        }
    }
}

void usb_drive_init(void)
{
    s_queue = xQueueCreate(8, sizeof(usb_msg_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "Failed to create USB event queue");
        return;
    }
    /* USB host library task must run on core 1 (core 0 is shared with BT) */
    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 2, NULL, 1);
    xTaskCreatePinnedToCore(usb_app_task, "usb_app", 4096, NULL, 6, NULL, 1);
}

bool usb_drive_is_mounted(void)
{
    return s_mounted;
}
