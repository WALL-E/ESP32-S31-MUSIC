#pragma once

/* HTTP upload endpoint (dedicated esp_http_server on port 8081).
   PUT/POST /upload?name=<urlencoded>&size=<bytes> with the raw file as body.
   Files are streamed to /usb/.upload.tmp and renamed into place. */
void upload_server_init(void);

/* Called by the USB drive module right after a drive is mounted / before it
   is unmounted. The second one aborts an in-flight upload and waits until the
   upload task stopped touching FatFS. */
void upload_server_mount_notify(void);
void upload_server_unmount_notify(void);
