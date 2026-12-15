/* MP4 (ISO base media) demuxer — the subset a player on this panel needs.
 *
 * Only what is actually used is parsed: the movie header, one video track's sample table (so each frame's
 * offset and size are known without scanning the file), and the avcC box that carries the H.264 parameter
 * sets the hardware decoder needs. Audio tracks are recognised and reported but not decoded.
 *
 * Everything is read through the storage queue with small random reads, so nothing but the sample table
 * (a few tens of kilobytes) is ever held in RAM.
 */

#include <string.h>
#include <stdbool.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_heap_caps.h"

#include "py/runtime.h"
#include "py/obj.h"

#include "tg_mp4.h"
#include "../tg_storage/tg_storage.h"

static const char *TAG = "tg_mp4";

#define MP4_MAX_SPS 96
#define MP4_MAX_PPS 96
#define MP4_MAX_SAMPLES 20000

typedef struct {
    uint32_t type;                 /* fourcc as an integer, big-endian order */
    uint32_t size;
    uint64_t offset;               /* absolute file offset of the box header */
} box_t;

typedef struct {
    bool open;
    char path[96];
    int file_size;

    /* video track */
    int width, height;
    uint32_t timescale;            /* movie timescale from mvhd */
    int track_id;
    uint32_t media_timescale;      /* mdhd */
    uint32_t frame_count;
    int fps_num, fps_den;
    uint32_t duration_ms;

    /* H.264 configuration */
    uint8_t sps[MP4_MAX_SPS];
    int sps_len;
    uint8_t pps[MP4_MAX_PPS];
    int pps_len;
    int nal_length_size;           /* 1..4, normally 4 */

    /* sample table */
    uint32_t *sample_off;          /* absolute file offset of each sample's data */
    uint32_t *sample_size;         /* byte length of each sample */
    uint32_t *sample_dts;          /* in media timescale */
    int sample_cap;

    /* audio track (reported, not decoded) */
    int audio_track_id;
    char audio_codec[8];
} mp4_t;

static mp4_t s_m;

/* ------------------------------------------------------------------ small readers */

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd64(const uint8_t *p)
{
    return ((uint64_t)rd32(p) << 32) | rd32(p + 4);
}

/* Read `len` bytes at `off`. Returns the byte count, or -1. */
static int read_at(uint64_t off, void *buf, int len)
{
    return tg_storage_read_at(s_m.path, (char *)buf, len, (int)off, len);
}

/* Fetch one box header at `off`. Returns false when out of range. */
static bool box_at(uint64_t off, box_t *b)
{
    uint8_t hdr[16];
    if (off + 8 > (uint64_t)s_m.file_size) {
        return false;
    }
    if (read_at(off, hdr, 16) < 8) {
        return false;
    }
    uint32_t size = rd32(hdr);
    b->type = rd32(hdr + 4);
    b->offset = off;
    if (size == 1) {                       /* 64-bit size follows the type */
        b->size = (uint32_t)0;             /* handled by the caller through b->large */
        b->size = (uint32_t)rd64(hdr + 8);
        if (read_at(off, hdr, 16) < 16) {
            return false;
        }
    } else if (size == 0) {                /* extends to end of file */
        b->size = (uint32_t)((uint64_t)s_m.file_size - off);
    } else {
        b->size = size;
    }
    return b->size >= 8;
}

static uint64_t box_payload(const box_t *b)
{
    uint8_t hdr[16];
    if (read_at(b->offset, hdr, 16) < 16) {
        return b->offset + 8;
    }
    return b->offset + ((rd32(hdr) == 1) ? 16 : 8);
}

/* Iterate the children of a container box. */
typedef struct {
    uint64_t next;
    uint64_t end;
} it_t;

static void it_begin(it_t *it, const box_t *parent)
{
    it->next = box_payload(parent);
    it->end = parent->offset + parent->size;
}

static bool it_next(it_t *it, box_t *child)
{
    if (it->next + 8 > it->end) {
        return false;
    }
    if (!box_at(it->next, child)) {
        return false;
    }
    if (child->size < 8) {
        return false;
    }
    it->next = child->offset + child->size;
    return true;
}

/* Find a child box by type; returns false when absent. */
static bool find_child(const box_t *parent, uint32_t type, box_t *out)
{
    it_t it;
    box_t c;
    it_begin(&it, parent);
    while (it_next(&it, &c)) {
        if (c.type == type) {
            *out = c;
            return true;
        }
    }
    return false;
}

#define FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* ------------------------------------------------------------------ box handlers */

static void parse_avcc(const box_t *avcc)
{
    uint8_t buf[256];
    const int n = read_at(box_payload(avcc), buf, sizeof(buf));
    if (n < 7) {
        return;
    }
    s_m.nal_length_size = (buf[4] & 3) + 1;
    int p = 5;
    const int num_sps = buf[p++] & 0x1F;
    for (int i = 0; i < num_sps && p + 2 <= n; i++) {
        const int len = (buf[p] << 8) | buf[p + 1];
        p += 2;
        if (len <= 0 || p + len > n || len > MP4_MAX_SPS) {
            break;
        }
        memcpy(s_m.sps, buf + p, len);
        s_m.sps_len = len;
        p += len;
    }
    if (p < n) {
        const int num_pps = buf[p++];
        for (int i = 0; i < num_pps && p + 2 <= n; i++) {
            const int len = (buf[p] << 8) | buf[p + 1];
            p += 2;
            if (len <= 0 || p + len > n || len > MP4_MAX_PPS) {
                break;
            }
            memcpy(s_m.pps, buf + p, len);
            s_m.pps_len = len;
            p += len;
        }
    }
    ESP_LOGI(TAG, "avcC: NAL length size %d, SPS %d B, PPS %d B",
             s_m.nal_length_size, s_m.sps_len, s_m.pps_len);
}

static void parse_stsd(const box_t *stsd)
{
    /* stsd payload layout (ISO/IEC 14496-12):
     *   0  version+flags            4  entry_count
     *   8  first entry:  size(4) type(4) reserved(6) data_ref(2)
     *  24  pre_defined(2) reserved(2) pre_defined[3](12)
     *  40  width(2) 42 height(2) ... 78 visual fields in total
     *  94  child boxes (avcC and friends)
     * The earlier version used 24/26 and 78, i.e. off by the 8-byte version+count header, which is why the
     * width, the height and the avcC box all came back as zero. */
    enum { ENTRY_CHILDREN = 94 };
    uint8_t buf[832];
    const int n = read_at(box_payload(stsd), buf, sizeof(buf));
    if (n < ENTRY_CHILDREN) {
        ESP_LOGW(TAG, "stsd too short (%d bytes)", n);
        return;
    }
    s_m.width = (buf[40] << 8) | buf[41];
    s_m.height = (buf[42] << 8) | buf[43];
    ESP_LOGI(TAG, "stsd: entry '%.4s' %dx%d", buf + 12, s_m.width, s_m.height);

    int p = ENTRY_CHILDREN;
    while (p + 8 <= n) {
        const uint32_t size = rd32(buf + p);
        const uint32_t type = rd32(buf + p + 4);
        if (size < 8 || p + (int)size > n) {
            break;
        }
        if (type == FOURCC('a', 'v', 'c', 'C')) {
            box_t avcc = { .type = type, .size = size, .offset = box_payload(stsd) + (uint64_t)p };
            parse_avcc(&avcc);
        }
        p += (int)size;
    }
}

static void parse_stts(const box_t *stts)
{
    uint8_t hdr[8];
    if (read_at(box_payload(stts), hdr, sizeof(hdr)) < 8) {
        return;
    }
    const uint32_t entries = rd32(hdr + 4);
    if (entries == 0 || entries > 100000) {
        return;
    }
    /* The whole table in one read: an entry-at-a-time loop meant one file open per entry. */
    uint8_t *tab = heap_caps_malloc(entries * 8, MALLOC_CAP_SPIRAM);
    if (tab == NULL) {
        return;
    }
    if (read_at(box_payload(stts) + 8, tab, (int)(entries * 8)) != (int)(entries * 8)) {
        heap_caps_free(tab);
        return;
    }
    const uint32_t count = rd32(tab);
    const uint32_t delta = rd32(tab + 4);
    if (delta > 0) {
        s_m.fps_num = (int)s_m.media_timescale;
        s_m.fps_den = (int)delta;
    }
    if (s_m.sample_dts != NULL && s_m.sample_cap > 0) {
        uint32_t sample = 0;
        uint32_t t = 0;
        for (uint32_t e = 0; e < entries && sample < (uint32_t)s_m.sample_cap; e++) {
            const uint32_t n = rd32(tab + e * 8);
            const uint32_t d = rd32(tab + e * 8 + 4);
            for (uint32_t i = 0; i < n && sample < (uint32_t)s_m.sample_cap; i++) {
                s_m.sample_dts[sample++] = t;
                t += d;
            }
        }
    }
    heap_caps_free(tab);
}

static void parse_stsz(const box_t *stsz)
{
    uint8_t buf[12];
    if (read_at(box_payload(stsz), buf, sizeof(buf)) < 12) {
        return;
    }
    const uint32_t uniform = rd32(buf + 4);
    const uint32_t count = rd32(buf + 8);
    if (count == 0 || count > MP4_MAX_SAMPLES) {
        ESP_LOGW(TAG, "stsz: %u samples (limit %d)", count, MP4_MAX_SAMPLES);
        return;
    }
    s_m.sample_cap = (int)count;
    s_m.sample_size = heap_caps_malloc(count * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    s_m.sample_off = heap_caps_malloc(count * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    s_m.sample_dts = heap_caps_malloc(count * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (s_m.sample_size == NULL || s_m.sample_off == NULL || s_m.sample_dts == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the sample table");
        s_m.sample_cap = 0;
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        s_m.sample_off[i] = 0;
        s_m.sample_dts[i] = 0xFFFFFFFF;
        s_m.sample_size[i] = uniform;
    }
    if (uniform == 0) {
        /* variable sizes: read them in blocks */
        const uint64_t base = box_payload(stsz) + 12;
        uint8_t blk[4 * 128];
        uint32_t got = 0;
        while (got < count) {
            uint32_t want = count - got;
            if (want > 128) {
                want = 128;
            }
            if (read_at(base + (uint64_t)got * 4, blk, (int)want * 4) != (int)want * 4) {
                break;
            }
            for (uint32_t i = 0; i < want; i++) {
                s_m.sample_size[got + i] = rd32(blk + i * 4);
            }
            got += want;
        }
    }
    s_m.frame_count = count;
    ESP_LOGI(TAG, "stsz: %u samples (%s)", count, uniform ? "fixed size" : "variable size");
}

static void parse_stsc_stco(const box_t *stsc, const box_t *stco)
{
    if (s_m.sample_cap <= 0 || stsc == NULL || stco == NULL) {
        return;
    }
    uint8_t hdr[8];
    if (read_at(box_payload(stsc), hdr, sizeof(hdr)) < 8) {
        return;
    }
    const uint32_t sc_entries = rd32(hdr + 4);
    if (read_at(box_payload(stco), hdr, sizeof(hdr)) < 8) {
        return;
    }
    const uint32_t chunk_count = rd32(hdr + 4);
    if (sc_entries == 0 || sc_entries > 10000 || chunk_count == 0 || chunk_count > 200000) {
        return;
    }
    const bool co64 = (stco->type == FOURCC('c', 'o', '6', '4'));
    const int width = co64 ? 8 : 4;

    /* Both tables in one read each, then expansion is pure memory work. */
    uint8_t *sc = heap_caps_malloc(sc_entries * 12, MALLOC_CAP_SPIRAM);
    uint32_t *chunk = heap_caps_malloc((size_t)chunk_count * 4, MALLOC_CAP_SPIRAM);
    if (sc == NULL || chunk == NULL) {
        if (sc) heap_caps_free(sc);
        if (chunk) heap_caps_free(chunk);
        return;
    }
    if (read_at(box_payload(stsc) + 8, sc, (int)(sc_entries * 12)) != (int)(sc_entries * 12)) {
        heap_caps_free(sc);
        heap_caps_free(chunk);
        return;
    }
    /* chunk offsets are read in blocks (8 bytes each for co64); 4 KB is plenty at a time */
    {
        const uint64_t base = box_payload(stco) + 8;
        uint8_t blk[4096];
        uint32_t done = 0;
        while (done < chunk_count) {
            uint32_t want = (uint32_t)(sizeof(blk) / width);
            if (want > chunk_count - done) {
                want = chunk_count - done;
            }
            const int bytes = (int)want * width;
            if (read_at(base + (uint64_t)done * width, blk, bytes) != bytes) {
                break;
            }
            for (uint32_t i = 0; i < want; i++) {
                chunk[done + i] = co64 ? (uint32_t)rd64(blk + i * 8) : rd32(blk + i * 4);
            }
            done += want;
        }
        if (done != chunk_count) {
            heap_caps_free(sc);
            heap_caps_free(chunk);
            return;
        }
    }

    uint32_t sample = 0;
    uint32_t run = 0;
    for (uint32_t ci = 0; ci < chunk_count && sample < (uint32_t)s_m.sample_cap; ci++) {
        /* advance to the run covering this chunk (1-based chunk numbers) */
        while (run + 1 < sc_entries && rd32(sc + (run + 1) * 12) <= (ci + 1)) {
            run++;
        }
        const uint32_t per = rd32(sc + run * 12 + 4);
        const uint32_t in_chunk = (per == 0) ? 1 : per;
        uint64_t pos = chunk[ci];
        for (uint32_t k = 0; k < in_chunk && sample < (uint32_t)s_m.sample_cap; k++) {
            s_m.sample_off[sample] = (uint32_t)pos;
            pos += s_m.sample_size[sample];
            sample++;
        }
    }
    heap_caps_free(sc);
    heap_caps_free(chunk);
    ESP_LOGI(TAG, "chunks: %u, samples placed: %u", chunk_count, sample);
}

/* ------------------------------------------------------------------ track walking */

static void parse_trak(const box_t *trak)
{
    box_t mdia;
    if (!find_child(trak, FOURCC('m', 'd', 'i', 'a'), &mdia)) {
        return;
    }
    box_t hdlr;
    char handler[8] = {0};
    if (find_child(&mdia, FOURCC('h', 'd', 'l', 'r'), &hdlr)) {
        uint8_t buf[16];
        if (read_at(box_payload(&hdlr) + 8, buf, 4) == 4) {
            memcpy(handler, buf, 4);
        }
    }
    const bool is_video = (memcmp(handler, "vide", 4) == 0);
    const bool is_audio = (memcmp(handler, "soun", 4) == 0);

    box_t mdhd;
    if (find_child(&mdia, FOURCC('m', 'd', 'h', 'd'), &mdhd)) {
        uint8_t buf[32];
        if (read_at(box_payload(&mdhd), buf, sizeof(buf)) >= 24) {
            const uint8_t version = buf[0];
            const uint32_t ts = (version == 1) ? (uint32_t)rd32(buf + 20) : rd32(buf + 12);
            if (is_video) {
                s_m.media_timescale = ts;
            }
        }
    }

    box_t minf, stbl;
    if (!find_child(&mdia, FOURCC('m', 'i', 'n', 'f'), &minf)) {
        return;
    }
    if (!find_child(&minf, FOURCC('s', 't', 'b', 'l'), &stbl)) {
        return;
    }
    box_t stsd, stts, stsz, stsc, stco, co64b;
    const bool has_stco = find_child(&stbl, FOURCC('s', 't', 'c', 'o'), &stco);
    const bool has_co64 = find_child(&stbl, FOURCC('c', 'o', '6', '4'), &co64b);
    if (is_video) {
        if (find_child(&stbl, FOURCC('s', 't', 's', 'd'), &stsd)) {
            parse_stsd(&stsd);
        }
        if (find_child(&stbl, FOURCC('s', 't', 's', 'z'), &stsz)) {
            parse_stsz(&stsz);
        }
        if (find_child(&stbl, FOURCC('s', 't', 't', 's'), &stts)) {
            parse_stts(&stts);
        }
        if (find_child(&stbl, FOURCC('s', 't', 's', 'c'), &stsc)) {
            parse_stsc_stco(&stsc, has_stco ? &stco : (has_co64 ? &co64b : NULL));
        }
    } else if (is_audio) {
        s_m.audio_track_id = 1;
        if (find_child(&stbl, FOURCC('s', 't', 's', 'd'), &stsd)) {
            uint8_t buf[8];
            /* entry type sits right after the 8-byte version/flags+count header of stsd */
            if (read_at(box_payload(&stsd) + 12, buf, 4) == 4) {
                memset(s_m.audio_codec, 0, sizeof(s_m.audio_codec));
                memcpy(s_m.audio_codec, buf, 4);
                ESP_LOGI(TAG, "audio sample entry '%.4s'", s_m.audio_codec);
            }
        }
    }
}

static void parse_moov(const box_t *moov)
{
    box_t mvhd;
    if (find_child(moov, FOURCC('m', 'v', 'h', 'd'), &mvhd)) {
        uint8_t buf[32];
        if (read_at(box_payload(&mvhd), buf, sizeof(buf)) >= 20) {
            const uint8_t version = buf[0];
            s_m.timescale = (version == 1) ? (uint32_t)rd32(buf + 20) : rd32(buf + 12);
            const uint32_t dur = (version == 1) ? 0 : rd32(buf + 16);
            if (s_m.timescale > 0) {
                s_m.duration_ms = (uint32_t)((uint64_t)dur * 1000 / s_m.timescale);
            }
        }
    }
    it_t it;
    box_t c;
    it_begin(&it, moov);
    while (it_next(&it, &c)) {
        if (c.type == FOURCC('t', 'r', 'a', 'k')) {
            parse_trak(&c);
        }
    }
}

/* ------------------------------------------------------------------ public API */

bool tg_mp4_open(const char *path)
{
    tg_mp4_close();
    snprintf(s_m.path, sizeof(s_m.path), "%s", path);
    s_m.file_size = tg_storage_file_size(path);
    if (s_m.file_size <= 0) {
        ESP_LOGW(TAG, "cannot stat %s", path);
        return false;
    }

    /* Walk the top level looking for moov (it may follow mdat, hence the walk rather than a guess). */
    uint64_t off = 0;
    box_t b;
    bool found = false;
    while (off + 8 <= (uint64_t)s_m.file_size) {
        if (!box_at(off, &b)) {
            break;
        }
        if (b.type == FOURCC('m', 'o', 'o', 'v')) {
            parse_moov(&b);
            found = true;
            break;
        }
        if (b.size < 8) {
            break;
        }
        off = b.offset + b.size;
    }
    if (!found) {
        ESP_LOGW(TAG, "no moov box in %s", path);
        return false;
    }
    s_m.open = true;
    if (s_m.media_timescale > 0 && s_m.fps_den > 0) {
        /* normalise the rate */
        int a = s_m.fps_num, bq = s_m.fps_den;
        while (bq) {
            const int t = a % bq;
            a = bq;
            bq = t;
        }
        if (a > 0) {
            s_m.fps_num /= a;
            s_m.fps_den /= a;
        }
    }
    ESP_LOGI(TAG, "%s: %dx%d, %u samples, %.3f fps, SPS %d, PPS %d, NAL %d",
             path, s_m.width, s_m.height, s_m.frame_count,
             s_m.fps_den ? (double)s_m.fps_num / s_m.fps_den : 0.0,
             s_m.sps_len, s_m.pps_len, s_m.nal_length_size);
    return true;
}

void tg_mp4_close(void)
{
    if (s_m.sample_off) { heap_caps_free(s_m.sample_off); s_m.sample_off = NULL; }
    if (s_m.sample_size) { heap_caps_free(s_m.sample_size); s_m.sample_size = NULL; }
    if (s_m.sample_dts) { heap_caps_free(s_m.sample_dts); s_m.sample_dts = NULL; }
    memset(&s_m, 0, sizeof(s_m));
}

bool tg_mp4_info(tg_mp4_info_t *out)
{
    if (!s_m.open || out == NULL) {
        return false;
    }
    out->width = s_m.width;
    out->height = s_m.height;
    out->frames = s_m.frame_count;
    out->fps_num = s_m.fps_num;
    out->fps_den = s_m.fps_den;
    out->duration_ms = s_m.duration_ms;
    out->sps_len = s_m.sps_len;
    out->pps_len = s_m.pps_len;
    out->nal_length_size = s_m.nal_length_size;
    out->has_audio = s_m.audio_track_id != 0;
    snprintf(out->audio_codec, sizeof(out->audio_codec), "%s", s_m.audio_codec);
    return true;
}

int tg_mp4_read_sample(uint32_t index, uint8_t *dst, int cap)
{
    if (!s_m.open || index >= (uint32_t)s_m.sample_cap || dst == NULL) {
        return -1;
    }
    const uint32_t size = s_m.sample_size[index];
    if ((int)size > cap) {
        return -1;
    }
    if (read_at(s_m.sample_off[index], dst, (int)size) != (int)size) {
        return -1;
    }
    return (int)size;
}

const uint8_t *tg_mp4_sps(int *len)
{
    if (len) *len = s_m.sps_len;
    return s_m.sps;
}

const uint8_t *tg_mp4_pps(int *len)
{
    if (len) *len = s_m.pps_len;
    return s_m.pps;
}

uint32_t tg_mp4_sample_dts(uint32_t index)
{
    if (!s_m.open || index >= (uint32_t)s_m.sample_cap) {
        return 0;
    }
    return s_m.sample_dts[index];
}
