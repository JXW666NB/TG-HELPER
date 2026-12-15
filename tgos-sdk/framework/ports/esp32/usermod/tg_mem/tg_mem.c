/* Memory policy for TGOS.
 *
 * Who gets memory, and how much, is the system's decision - not whichever task happens to run first. On this
 * board the scarce resource is internal DMA memory: the display's SPI, the I2S audio path and the SD interface
 * all draw from it, while the wake engine's model and the assistant's buffers can take everything else. The
 * measured failure was exactly that: internal memory at 139 KB when the panel came up and 23 bytes a second
 * later, when the wake engine had loaded its model.
 *
 * So:
 *   - a floor is reserved for the DMA paths that must never fail (the display, above all);
 *   - allocations go through one place, are tagged, and are refused when they would break the floor;
 *   - what is held, by whom, and the peak, is readable at /ctl diag.mem.
 *
 * Refusing an allocation is reported to the caller as NULL with a log line naming the tag: a subsystem that
 * cannot get memory finds out immediately instead of failing a thousand times a second deeper down.
 */

#include <string.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_heap_caps.h"

#include "tg_mem.h"

static const char *TAG = "tg_mem";

#define TG_MEM_TAGS 12

typedef struct {
    const char *tag;
    size_t bytes;          /* currently held */
    size_t peak;           /* high-water mark */
    size_t count;
} entry_t;

static entry_t s_tags[TG_MEM_TAGS];
static size_t s_floor;             /* internal bytes that allocations must leave alone */
static size_t s_refused;
static size_t s_refused_bytes;

static void lock_once(void);

void tg_mem_set_floor(size_t bytes)
{
    s_floor = bytes;
    ESP_LOGW(TAG, "internal memory floor reserved: %u bytes", (unsigned)bytes);
}

size_t tg_mem_floor(void)
{
    return s_floor;
}

static entry_t *slot_for(const char *tag)
{
    for (int i = 0; i < TG_MEM_TAGS; i++) {
        if (s_tags[i].tag == tag || (s_tags[i].tag != NULL && tag != NULL && strcmp(s_tags[i].tag, tag) == 0)) {
            return &s_tags[i];
        }
    }
    for (int i = 0; i < TG_MEM_TAGS; i++) {
        if (s_tags[i].tag == NULL) {
            s_tags[i].tag = tag;
            return &s_tags[i];
        }
    }
    return NULL;
}

void *tg_mem_alloc(const char *tag, size_t bytes, uint32_t caps)
{
    /* Does this request touch internal memory, and would it break the floor? */
    const bool internal = (caps & MALLOC_CAP_INTERNAL) || (caps & MALLOC_CAP_DMA) || caps == 0;
    if (internal) {
        const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (free_now < bytes + s_floor) {
            s_refused++;
            s_refused_bytes += bytes;
            ESP_LOGW(TAG, "refused %u bytes for '%s': internal %u free, floor %u",
                     (unsigned)bytes, tag ? tag : "?", (unsigned)free_now, (unsigned)s_floor);
            return NULL;
        }
    }
    void *p = heap_caps_malloc(bytes, caps);
    if (p == NULL) {
        s_refused++;
        ESP_LOGW(TAG, "allocation failed: %u bytes for '%s'", (unsigned)bytes, tag ? tag : "?");
        return NULL;
    }
    entry_t *e = slot_for(tag);
    if (e != NULL) {
        e->bytes += bytes;
        if (e->bytes > e->peak) {
            e->peak = e->bytes;
        }
        e->count++;
    }
    return p;
}

void *tg_mem_calloc(const char *tag, size_t bytes, uint32_t caps)
{
    void *p = tg_mem_alloc(tag, bytes, caps);
    if (p != NULL) {
        memset(p, 0, bytes);
    }
    return p;
}

void tg_mem_free(const char *tag, void *p, size_t bytes)
{
    if (p == NULL) {
        return;
    }
    heap_caps_free(p);
    entry_t *e = slot_for(tag);
    if (e != NULL) {
        e->bytes = (e->bytes >= bytes) ? (e->bytes - bytes) : 0;
        if (e->count > 0) {
            e->count--;
        }
    }
}

/* ------------------------------------------------------------ reserved blocks */

typedef struct {
    const char *tag;
    void *ptr;
    size_t bytes;
} reserve_t;

static reserve_t s_reserve[TG_MEM_TAGS];

static reserve_t *reserve_slot(const char *tag, bool create)
{
    for (int i = 0; i < TG_MEM_TAGS; i++) {
        if (s_reserve[i].tag == tag ||
            (s_reserve[i].tag != NULL && tag != NULL && strcmp(s_reserve[i].tag, tag) == 0)) {
            return &s_reserve[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (int i = 0; i < TG_MEM_TAGS; i++) {
        if (s_reserve[i].tag == NULL) {
            s_reserve[i].tag = tag;
            return &s_reserve[i];
        }
    }
    return NULL;
}

bool tg_mem_reserve_block(const char *tag, size_t bytes)
{
    reserve_t *r = reserve_slot(tag, true);
    if (r == NULL) {
        return false;
    }
    if (r->ptr != NULL) {
        return true;
    }
    r->ptr = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (r->ptr == NULL) {
        ESP_LOGW(TAG, "cannot reserve %u bytes for '%s'", (unsigned)bytes, tag ? tag : "?");
        return false;
    }
    r->bytes = bytes;
    ESP_LOGI(TAG, "reserved %u bytes of internal RAM for '%s'", (unsigned)bytes, tag ? tag : "?");
    return true;
}

void *tg_mem_take_block(const char *tag, size_t *bytes)
{
    reserve_t *r = reserve_slot(tag, false);
    if (r == NULL || r->ptr == NULL) {
        return NULL;
    }
    void *p = r->ptr;
    if (bytes) {
        *bytes = r->bytes;
    }
    r->ptr = NULL;                 /* the caller now owns it */
    r->bytes = 0;
    return p;
}

bool tg_mem_put_block(const char *tag)
{
    return tg_mem_reserve_block(tag, 40 * 1024);
}

bool tg_mem_can_spare(size_t bytes)
{
    const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_now < bytes + s_floor) {
        ESP_LOGW(TAG, "cannot spare %u bytes: internal %u free, floor %u",
                 (unsigned)bytes, (unsigned)free_now, (unsigned)s_floor);
        return false;
    }
    return true;
}

void tg_mem_mark(const char *stage)
{
    ESP_LOGW(TAG, "mark %-22s internal %6u free, largest %6u, dma %6u, psram %u",
             stage ? stage : "?",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void tg_mem_report(char *out, int cap)
{
    int o = snprintf(out, cap, "{\"floor\":%u,\"refused\":%u,\"refused_bytes\":%u,"
                     "\"int_free\":%u,\"dma_free\":%u,\"tags\":[",
                     (unsigned)s_floor, (unsigned)s_refused, (unsigned)s_refused_bytes,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    for (int i = 0; i < TG_MEM_TAGS && o < cap - 48; i++) {
        if (s_tags[i].tag == NULL) {
            continue;
        }
        o += snprintf(out + o, (size_t)(cap - o), "%s{\"t\":\"%s\",\"b\":%u,\"p\":%u,\"n\":%u}",
                      (o > 0 && out[o - 1] == '[') ? "" : ",",
                      s_tags[i].tag, (unsigned)s_tags[i].bytes, (unsigned)s_tags[i].peak,
                      (unsigned)s_tags[i].count);
    }
    snprintf(out + o, (size_t)(cap - o), "]}");
}
