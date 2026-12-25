#pragma once

#include <stdbool.h>

/* Starts the USB Host + Mass-Storage driver; a plugged-in USB flash drive is
   mounted at /usb and its root directory is scanned for MP3 files. */
void usb_drive_init(void);

bool usb_drive_is_mounted(void);
