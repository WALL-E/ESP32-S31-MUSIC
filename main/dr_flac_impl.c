/* dr_flac single-header decoder implementation (native FLAC files only).
 * Stdio file helpers and Ogg FLAC are disabled; input is supplied through the
 * FatFS/VFS FILE* callbacks in mp3_player.c. */
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#include "dr_flac.h"
