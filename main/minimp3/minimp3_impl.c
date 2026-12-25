/*
 * Single compilation unit for the public-domain minimp3 decoder.
 * All decoder working buffers are allocated from PSRAM.
 */
#include "esp_heap_caps.h"

#define MINIMP3_MALLOC(sz)       heap_caps_malloc((sz), MALLOC_CAP_SPIRAM)
#define MINIMP3_FREE(p)          heap_caps_free(p)
#define MINIMP3_REALLOC(p, sz)   heap_caps_realloc((p), (sz), MALLOC_CAP_SPIRAM)
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_EX_IMPLEMENTATION
#include "minimp3_ex.h"
