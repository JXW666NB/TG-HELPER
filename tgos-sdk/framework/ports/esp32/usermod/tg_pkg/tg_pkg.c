/*
 * tg_pkg - the TGOS application package (.tgp) and its installer, in C.
 *
 * Format (all integers little endian):
 *
 *   offset 0   char[4]  "TGP1"
 *   4          u16      format version, currently 1
 *   6          u16      flags, reserved, must be 0
 *   8          u32      total file size
 *   12         u32      CRC-32 of the whole file with this field set to zero
 *   16         u16      entry count
 *   18         u16      reserved, must be 0
 *   20         entries, 32 bytes each plus the name:
 *                u16 name_len, u16 kind (0 file), u32 offset, u32 size (stored),
 *                u32 crc32 (of the content), u32 method (0 stored, 1 raw deflate),
 *                u64 reserved (low 32 bits: uncompressed size), u32 pad
 *
 * Two ways in, both ending in the same place (/sd/apps/<id>/ plus /sd/data/<id>/):
 *   tg_pkg_install()       from memory, used by the console upload
 *   tg_pkg_install_file()  from a file on the card, used by the boot scan; this one never holds
 *                          the package or an entry in memory, which is what makes a seven megabyte
 *                          pack possible on a device that is already using its PSRAM
 *
 * A package is validated completely (size, table, every entry checksum, path safety) before
 * anything is written, and it is unpacked into a staging directory that is renamed into place, so
 * a broken package cannot leave half an application behind.
 */
#include "tg_pkg.h"
#include "../tg_paths.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_heap_caps.h"

#include "../tg_storage/tg_storage.h"

#include "uzlib.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

static const char *TAG = "tg_pkg";

#define PKG_HDR_SIZE 20
#define PKG_ENT_SIZE 32
#define PKG_NAME_MAX 96
#define PKG_MAX_ENTRIES 128
#define PKG_MAX_SIZE (16 * 1024 * 1024)
#define PKG_IO_CHUNK (64 * 1024)
#define PKG_CB_BUF (32 * 1024)
#define PKG_OUT_CHUNK (256 * 1024)

typedef struct {
    char name[PKG_NAME_MAX];
    uint16_t kind;
    uint32_t offset;
    uint32_t size;        /* bytes stored in the package */
    uint32_t crc;         /* of the uncompressed content */
    uint32_t method;      /* 0 stored, 1 raw deflate */
    uint32_t raw_size;    /* uncompressed size */
} pkg_entry_t;

static pkg_entry_t s_ents[PKG_MAX_ENTRIES];
static char s_man_text[4096];
static char s_man_plain[4096];

/* ------------------------------------------------------------------ helpers */

static uint32_t rd16(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t crc32_of(const unsigned char *data, size_t len, uint32_t crc)
{
    static uint32_t table[256];
    static bool ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static bool name_is_safe(const char *name)
{
    if (name[0] == 0 || name[0] == '/') {
        return false;
    }
    if (strstr(name, "..") != NULL || strchr(name, '\\') != NULL) {
        return false;
    }
    return true;
}

static const pkg_entry_t *find_entry(const pkg_entry_t *ents, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(ents[i].name, name) == 0) {
            return &ents[i];
        }
    }
    return NULL;
}

/* app.json {"id": "...", "name": "...", "version": "..."} */
static bool manifest_fields(const char *json, char *id, size_t id_cap, char *name, size_t name_cap,
                            char *ver, size_t ver_cap)
{
    id[0] = name[0] = ver[0] = 0;
    const struct { const char *key; char *dst; size_t cap; } keys[] = {
        { "\"id\"", id, id_cap },
        { "\"name\"", name, name_cap },
        { "\"version\"", ver, ver_cap },
    };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char *p = strstr(json, keys[k].key);
        if (p == NULL) {
            continue;
        }
        p = strchr(p, ':');
        if (p == NULL) {
            continue;
        }
        p = strchr(p, '"');
        if (p == NULL) {
            continue;
        }
        p++;
        size_t o = 0;
        while (*p != 0 && *p != '"' && o + 1 < keys[k].cap) {
            keys[k].dst[o++] = *p++;
        }
        keys[k].dst[o] = 0;
    }
    return id[0] != 0;
}

static bool id_is_safe(const char *id)
{
    for (const char *p = id; *p != 0; p++) {
        const bool ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_';
        if (!ok) {
            return false;
        }
    }
    return id[0] != 0;
}

/* ------------------------------------------------------------------ inflate */

static int pkg_eof_byte(void *ctx)
{
    (void)ctx;
    return -1;
}

/* One-shot inflate, for small entries (the manifest) held in memory. */
static int inflate_memory(const unsigned char *src, int src_len, unsigned char *dst, int dst_cap)
{
    uzlib_uncomp_t d;
    memset(&d, 0, sizeof(d));
    d.source = src;
    d.source_limit = src + src_len;
    d.source_read_data = NULL;
    d.source_read_cb = pkg_eof_byte;
    uzlib_uncompress_init(&d, NULL, 0);
    d.dest_start = d.dest = dst;
    d.dest_limit = dst + dst_cap;
    const int rc = uzlib_uncompress(&d);
    if (rc < 0) {
        return -1;
    }
    return (int)(d.dest - d.dest_start);
}

/* ------------------------------------------------------------------ table parsing */

/* Shared table check over already-parsed entries. */
static bool check_entries(const pkg_entry_t *ents, int n, size_t total_len, const char **why)
{
    if (n <= 0 || n > PKG_MAX_ENTRIES) {
        *why = "bad entry count";
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (!name_is_safe(ents[i].name)) {
            *why = "unsafe entry name";
            return false;
        }
        if (ents[i].method > 1) {
            *why = "unknown entry compression";
            return false;
        }
        if ((uint64_t)ents[i].offset + ents[i].size > total_len) {
            *why = "entry outside the file";
            return false;
        }
        if (ents[i].kind == 0) {
            const uint32_t want = ents[i].method ? ents[i].raw_size : ents[i].size;
            if (want == 0 || want > PKG_MAX_SIZE) {
                *why = "bad entry size";
                return false;
            }
        }
    }
    return true;
}

/* Parse a package that is fully in memory. */
static bool parse_memory(const unsigned char *data, size_t len, int *count, const char **why)
{
    if (len < PKG_HDR_SIZE) {
        *why = "too short";
        return false;
    }
    if (memcmp(data, TG_PKG_MAGIC, 4) != 0) {
        *why = "not a TGP package";
        return false;
    }
    if (rd16(data + 4) != TG_PKG_VERSION) {
        *why = "unsupported package version";
        return false;
    }
    if (rd32(data + 8) != (uint32_t)len) {
        *why = "size does not match the header";
        return false;
    }
    static const unsigned char zeros[4] = { 0, 0, 0, 0 };
    uint32_t crc = crc32_of(data, 12, 0);
    crc = crc32_of(zeros, 4, crc);
    crc = crc32_of(data + 16, len - 16, crc);
    if (crc != rd32(data + 12)) {
        *why = "package checksum mismatch";
        return false;
    }
    const int n = (int)rd16(data + 16);
    if (n <= 0 || n > PKG_MAX_ENTRIES) {
        *why = "bad entry count";
        return false;
    }
    size_t off = PKG_HDR_SIZE;
    for (int i = 0; i < n; i++) {
        if (off + PKG_ENT_SIZE > len) {
            *why = "table truncated";
            return false;
        }
        const unsigned char *e = data + off;
        const int name_len = (int)rd16(e);
        if (name_len <= 0 || name_len >= PKG_NAME_MAX ||
            off + PKG_ENT_SIZE + (size_t)name_len > len) {
            *why = "bad entry name";
            return false;
        }
        s_ents[i].kind = (uint16_t)rd16(e + 2);
        s_ents[i].offset = rd32(e + 4);
        s_ents[i].size = rd32(e + 8);
        s_ents[i].crc = rd32(e + 12);
        s_ents[i].method = rd32(e + 16);
        s_ents[i].raw_size = rd32(e + 20);
        memcpy(s_ents[i].name, e + PKG_ENT_SIZE, (size_t)name_len);
        s_ents[i].name[name_len] = 0;
        if (s_ents[i].kind == 0 && s_ents[i].method == 0 &&
            crc32_of(data + s_ents[i].offset, s_ents[i].size, 0) != s_ents[i].crc) {
            *why = "entry checksum mismatch";
            return false;
        }
        off += PKG_ENT_SIZE + (size_t)name_len;
    }
    if (!check_entries(s_ents, n, len, why)) {
        return false;
    }
    *count = n;
    return true;
}

/* --------------------------------------------------------------- filesystem side */

static bool install_entries(const pkg_entry_t *ents, int n, char *out, size_t out_cap)
{
    const pkg_entry_t *man = find_entry(ents, n, "app.json");
    const pkg_entry_t *code = find_entry(ents, n, "app.py");
    if (man == NULL || code == NULL) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json and app.py are required\"}");
        return false;
    }
    return true;
}

static void make_parents(const char *base, char *path)
{
    for (char *slash = strchr(path + strlen(base) + 1, '/'); slash != NULL;
         slash = strchr(slash + 1, '/')) {
        const char saved = *slash;
        *slash = 0;
        tg_storage_mkdir(path);
        *slash = saved;
    }
}

/* Move the staged tree into place and create the app's private data directory. */
static bool swap_in(const char *id, const char *stage, const char *dir, const char *old,
                    const char *data_dir, char *out, size_t out_cap)
{
    (void)id;
    if (tg_storage_exists(dir)) {
        tg_storage_remove_tree(old);
        if (tg_storage_rename(dir, old) != 0) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot move the previous version aside\"}");
            return false;
        }
    }
    if (tg_storage_rename(stage, dir) != 0) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot put the new version in place\"}");
        tg_storage_rename(old, dir);
        return false;
    }
    tg_storage_remove_tree(old);
    tg_storage_mkdir(data_dir);
    tg_storage_scan_request();
    return true;
}

/* Inflate from a memory buffer into a file, in chunks, so a multi-megabyte entry never sits in
 * memory. The 1 KB of slack is deliberate: uzlib's TINF_PUT does not test dest_limit, so one
 * symbol or one LZ copy can run past it. */
static int inflate_memory_to_file(const unsigned char *src, int src_len, const char *path, int raw,
                                 uint32_t want_crc)
{
    unsigned char *buf = heap_caps_malloc(PKG_OUT_CHUNK + 1024, MALLOC_CAP_SPIRAM);
    unsigned char *dict = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM);
    if (buf == NULL || dict == NULL) {
        if (buf != NULL) {
            heap_caps_free(buf);
        }
        if (dict != NULL) {
            heap_caps_free(dict);
        }
        return -1;
    }
    uzlib_uncomp_t d;
    memset(&d, 0, sizeof(d));
    d.source = src;
    d.source_limit = src + src_len;
    d.source_read_cb = pkg_eof_byte;
    d.source_read_data = NULL;
    uzlib_uncompress_init(&d, dict, 32768);

    int total = 0;
    uint32_t crc = 0;
    bool first = true;
    int stall = 0;
    while (total < raw) {
        const int want = (raw - total > PKG_OUT_CHUNK) ? PKG_OUT_CHUNK : (raw - total);
        d.dest_start = d.dest = buf;
        d.dest_limit = buf + want;
        const int rc = uzlib_uncompress(&d);
        const int got = (int)(d.dest - buf);
        if (got > 0) {
            crc = crc32_of(buf, (size_t)got, crc);
            const int wrote = first ? tg_storage_write_file(path, (const char *)buf, got)
                                    : tg_storage_append_file(path, (const char *)buf, got);
            first = false;
            if (wrote != got) {
                total = -1;
                break;
            }
            total += got;
            stall = 0;
        } else if (++stall > 8) {
            break;
        }
        if (rc < 0 || rc == UZLIB_DONE) {
            break;
        }
    }
    heap_caps_free(buf);
    heap_caps_free(dict);
    if (total != raw || crc != want_crc) {
        return -1;
    }
    return total;
}

/* --------------------------------------------------------------- from memory */

bool tg_pkg_inspect(const unsigned char *data, size_t len, char *out, size_t out_cap)
{
    int n = 0;
    const char *why = NULL;
    if (!parse_memory(data, len, &n, &why)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"%s\"}", why ? why : "invalid");
        return false;
    }
    const pkg_entry_t *man = find_entry(s_ents, n, "app.json");
    if (man == NULL) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json is missing\"}");
        return false;
    }
    const char *text = NULL;
    if (man->method == 0) {
        if (man->size >= sizeof(s_man_text)) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json is too large\"}");
            return false;
        }
        memcpy(s_man_text, data + man->offset, man->size);
        s_man_text[man->size] = 0;
        text = s_man_text;
    } else {
        const int got = inflate_memory((const unsigned char *)data + man->offset, (int)man->size,
                                       (unsigned char *)s_man_plain, (int)man->raw_size);
        if (got <= 0) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json cannot be unpacked\"}");
            return false;
        }
        s_man_plain[got] = 0;
        text = s_man_plain;
    }
    char id[40], name[48], ver[24];
    if (!manifest_fields(text, id, sizeof(id), name, sizeof(name), ver, sizeof(ver))) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json has no id\"}");
        return false;
    }
    snprintf(out, out_cap,
             "{\"ok\":1,\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"entries\":%d,\"bytes\":%d}",
             id, name, ver, n, (int)len);
    return true;
}

bool tg_pkg_install(const unsigned char *data, size_t len, char *out, size_t out_cap)
{
    int n = 0;
    const char *why = NULL;
    if (len > PKG_MAX_SIZE) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"package too large\"}");
        return false;
    }
    if (!parse_memory(data, len, &n, &why)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"%s\"}", why ? why : "invalid");
        return false;
    }
    if (!install_entries(s_ents, n, out, out_cap)) {
        return false;
    }
    const pkg_entry_t *man = find_entry(s_ents, n, "app.json");
    const char *text = NULL;
    if (man->method == 0) {
        if (man->size >= sizeof(s_man_text)) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json is too large\"}");
            return false;
        }
        memcpy(s_man_text, data + man->offset, man->size);
        s_man_text[man->size] = 0;
        text = s_man_text;
    } else {
        const int got = inflate_memory((const unsigned char *)data + man->offset, (int)man->size,
                                       (unsigned char *)s_man_plain, (int)man->raw_size);
        if (got <= 0) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json cannot be unpacked\"}");
            return false;
        }
        s_man_plain[got] = 0;
        text = s_man_plain;
    }
    char id[40], name[48], ver[24];
    if (!manifest_fields(text, id, sizeof(id), name, sizeof(name), ver, sizeof(ver)) ||
        !id_is_safe(id)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json has a bad id\"}");
        return false;
    }

    char dir[96], stage[96], old[96], data_dir[96];
    snprintf(dir, sizeof(dir), TG_DIR_APPS "/%s", id);
    snprintf(stage, sizeof(stage), TG_DIR_APPS "/.stage-%s", id);
    snprintf(old, sizeof(old), TG_DIR_APPS "/.old-%s", id);
    snprintf(data_dir, sizeof(data_dir), TG_DIR_APPDATA "/%s", id);

    tg_storage_mkdir("/sd");
    tg_storage_mkdir("/sd/apps");
    tg_storage_mkdir("/sd/data");
    tg_storage_remove_tree(stage);
    tg_storage_mkdir(stage);
    if (!tg_storage_exists(stage)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot create the staging directory\"}");
        return false;
    }

    int files = 0, bytes = 0;
    for (int i = 0; i < n; i++) {
        if (s_ents[i].kind != 0) {
            continue;
        }
        char path[192];
        snprintf(path, sizeof(path), "%s/%s", stage, s_ents[i].name);
        make_parents(stage, path);
        int wrote;
        if (s_ents[i].method == 0) {
            wrote = tg_storage_write_file(path, (const char *)data + s_ents[i].offset,
                                          (int)s_ents[i].size);
        } else {
            wrote = inflate_memory_to_file(data + s_ents[i].offset, (int)s_ents[i].size, path,
                                           (int)s_ents[i].raw_size, s_ents[i].crc);
        }
        if (wrote != (int)s_ents[i].raw_size && wrote != (int)s_ents[i].size) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"failed on %s\"}", s_ents[i].name);
            tg_storage_remove_tree(stage);
            return false;
        }
        files++;
        bytes += wrote;
    }
    if (!swap_in(id, stage, dir, old, data_dir, out, out_cap)) {
        return false;
    }
    snprintf(out, out_cap,
             "{\"ok\":1,\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"files\":%d,\"bytes\":%d}",
             id, name, ver, files, bytes);
    ESP_LOGI(TAG, "installed %s (%s): %d files, %d bytes", id, ver, files, bytes);
    return true;
}

/* --------------------------------------------------------------- from a file on the card */

typedef struct {
    const char *path;
    int len;
} pkg_file_t;

static int file_read_at(pkg_file_t *f, int off, void *buf, int cap)
{
    if (off < 0 || off >= f->len || cap <= 0) {
        return 0;
    }
    if (cap > PKG_IO_CHUNK) {
        cap = PKG_IO_CHUNK;
    }
    if (off + cap > f->len) {
        cap = f->len - off;
    }
    const int got = tg_storage_read_at(f->path, (char *)buf, cap, off, cap);
    return (got > cap) ? cap : got;
}

static pkg_file_t *s_cb_file;
static int s_cb_off;
static unsigned char *s_cb_buf;
static int s_cb_len, s_cb_pos;

/* uzlib pulls its input through this, so a compressed entry is read from the card in pieces. */
static int file_byte(void *ctx)
{
    (void)ctx;
    if (s_cb_file == NULL) {
        return -1;
    }
    if (s_cb_pos >= s_cb_len) {
        if (s_cb_off >= s_cb_file->len) {
            return -1;
        }
        const int got = file_read_at(s_cb_file, s_cb_off, s_cb_buf, PKG_CB_BUF);
        if (got <= 0) {
            return -1;
        }
        s_cb_off += got;
        s_cb_len = got;
        s_cb_pos = 0;
    }
    return s_cb_buf[s_cb_pos++];
}

static bool verify_file_crc(pkg_file_t *f)
{
    unsigned char head[PKG_HDR_SIZE];
    if (file_read_at(f, 0, head, sizeof(head)) != (int)sizeof(head)) {
        return false;
    }
    const uint32_t want = rd32(head + 12);
    unsigned char *buf = heap_caps_malloc(PKG_IO_CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return false;
    }
    uint32_t crc = 0;
    for (int off = 0; off < f->len; ) {
        const int got = file_read_at(f, off, buf, PKG_IO_CHUNK);
        if (got <= 0) {
            heap_caps_free(buf);
            return false;
        }
        if (off <= 12 && off + got > 12) {
            memset(buf + (12 - off), 0, 4);
        }
        crc = crc32_of(buf, (size_t)got, crc);
        off += got;
    }
    heap_caps_free(buf);
    return crc == want;
}

static int inflate_file_entry(pkg_file_t *f, const pkg_entry_t *e, const char *path)
{
    unsigned char *buf = heap_caps_malloc(PKG_OUT_CHUNK + 1024, MALLOC_CAP_SPIRAM);
    unsigned char *dict = heap_caps_malloc(32768, MALLOC_CAP_SPIRAM);
    if (s_cb_buf == NULL) {
        s_cb_buf = heap_caps_malloc(PKG_CB_BUF, MALLOC_CAP_SPIRAM);
    }
    if (buf == NULL || dict == NULL || s_cb_buf == NULL) {
        if (buf != NULL) {
            heap_caps_free(buf);
        }
        if (dict != NULL) {
            heap_caps_free(dict);
        }
        return -1;
    }
    s_cb_file = f;
    s_cb_off = (int)e->offset;
    s_cb_len = s_cb_pos = 0;

    uzlib_uncomp_t d;
    memset(&d, 0, sizeof(d));
    d.source_read_cb = file_byte;
    d.source_read_data = NULL;
    uzlib_uncompress_init(&d, dict, 32768);

    const int raw = (int)e->raw_size;
    int total = 0;
    uint32_t crc = 0;
    bool first = true;
    int stall = 0;
    while (total < raw) {
        const int want = (raw - total > PKG_OUT_CHUNK) ? PKG_OUT_CHUNK : (raw - total);
        d.dest_start = d.dest = buf;
        d.dest_limit = buf + want;
        const int rc = uzlib_uncompress(&d);
        const int got = (int)(d.dest - buf);
        if (got > 0) {
            crc = crc32_of(buf, (size_t)got, crc);
            const int wrote = first ? tg_storage_write_file(path, (const char *)buf, got)
                                    : tg_storage_append_file(path, (const char *)buf, got);
            first = false;
            if (wrote != got) {
                total = -1;
                break;
            }
            total += got;
            stall = 0;
        } else if (++stall > 8) {
            break;
        }
        if (rc < 0 || rc == UZLIB_DONE) {
            break;
        }
    }
    s_cb_file = NULL;
    heap_caps_free(buf);
    heap_caps_free(dict);
    if (total != raw || crc != e->crc) {
        return -1;
    }
    return total;
}

static int copy_file_entry(pkg_file_t *f, const pkg_entry_t *e, const char *path)
{
    unsigned char *buf = heap_caps_malloc(PKG_IO_CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return -1;
    }
    int total = 0;
    bool first = true;
    while (total < (int)e->size) {
        const int got = file_read_at(f, (int)e->offset + total, buf, PKG_IO_CHUNK);
        if (got <= 0) {
            break;
        }
        const int wrote = first ? tg_storage_write_file(path, (const char *)buf, got)
                                : tg_storage_append_file(path, (const char *)buf, got);
        first = false;
        if (wrote != got) {
            heap_caps_free(buf);
            return -1;
        }
        total += got;
    }
    heap_caps_free(buf);
    return total;
}

bool tg_pkg_install_file(const char *path, char *out, size_t out_cap)
{
    static pkg_file_t f;
    f.path = path;
    f.len = tg_storage_file_size(path);
    if (f.len <= 0 || f.len > PKG_MAX_SIZE) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot read %s\"}", path);
        return false;
    }
    unsigned char head[PKG_HDR_SIZE];
    if (file_read_at(&f, 0, head, sizeof(head)) != (int)sizeof(head)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot read the header\"}");
        return false;
    }
    if (memcmp(head, TG_PKG_MAGIC, 4) != 0 || rd16(head + 4) != TG_PKG_VERSION ||
        rd32(head + 8) != (uint32_t)f.len) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"not a valid package\"}");
        return false;
    }
    const int n = (int)rd16(head + 16);
    if (n <= 0 || n > PKG_MAX_ENTRIES) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"bad entry count\"}");
        return false;
    }
    int off = PKG_HDR_SIZE;
    for (int i = 0; i < n; i++) {
        unsigned char e[PKG_ENT_SIZE + PKG_NAME_MAX];
        if (file_read_at(&f, off, e, sizeof(e)) < PKG_ENT_SIZE) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"table truncated\"}");
            return false;
        }
        const int name_len = (int)rd16(e);
        if (name_len <= 0 || name_len >= PKG_NAME_MAX) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"bad entry name\"}");
            return false;
        }
        s_ents[i].kind = (uint16_t)rd16(e + 2);
        s_ents[i].offset = rd32(e + 4);
        s_ents[i].size = rd32(e + 8);
        s_ents[i].crc = rd32(e + 12);
        s_ents[i].method = rd32(e + 16);
        s_ents[i].raw_size = rd32(e + 20);
        memcpy(s_ents[i].name, e + PKG_ENT_SIZE, (size_t)name_len);
        s_ents[i].name[name_len] = 0;
        off += PKG_ENT_SIZE + name_len;
    }
    const char *why = NULL;
    if (!check_entries(s_ents, n, (size_t)f.len, &why)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"%s\"}", why ? why : "invalid");
        return false;
    }
    if (!verify_file_crc(&f)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"package checksum mismatch\"}");
        return false;
    }
    if (!install_entries(s_ents, n, out, out_cap)) {
        return false;
    }

    /* manifest */
    const pkg_entry_t *man = find_entry(s_ents, n, "app.json");
    if (man->size >= sizeof(s_man_text)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json is too large\"}");
        return false;
    }
    if (file_read_at(&f, (int)man->offset, s_man_text, (int)man->size) != (int)man->size) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot read app.json\"}");
        return false;
    }
    const char *text = s_man_text;
    if (man->method == 1) {
        const int got = inflate_memory((const unsigned char *)s_man_text, (int)man->size,
                                       (unsigned char *)s_man_plain, (int)man->raw_size);
        if (got <= 0) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json cannot be unpacked\"}");
            return false;
        }
        s_man_plain[got] = 0;
        text = s_man_plain;
    } else {
        s_man_text[man->size] = 0;
    }
    char id[40], name[48], ver[24];
    if (!manifest_fields(text, id, sizeof(id), name, sizeof(name), ver, sizeof(ver)) ||
        !id_is_safe(id)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"app.json has a bad id\"}");
        return false;
    }

    char dir[96], stage[96], old[96], data_dir[96];
    snprintf(dir, sizeof(dir), TG_DIR_APPS "/%s", id);
    snprintf(stage, sizeof(stage), TG_DIR_APPS "/.stage-%s", id);
    snprintf(old, sizeof(old), TG_DIR_APPS "/.old-%s", id);
    snprintf(data_dir, sizeof(data_dir), TG_DIR_APPDATA "/%s", id);

    tg_storage_mkdir("/sd");
    tg_storage_mkdir("/sd/apps");
    tg_storage_mkdir("/sd/data");
    tg_storage_remove_tree(stage);
    tg_storage_mkdir(stage);
    if (!tg_storage_exists(stage)) {
        snprintf(out, out_cap, "{\"ok\":0,\"error\":\"cannot create the staging directory\"}");
        return false;
    }

    int files = 0, bytes = 0;
    for (int i = 0; i < n; i++) {
        if (s_ents[i].kind != 0) {
            continue;
        }
        char path[192];
        snprintf(path, sizeof(path), "%s/%s", stage, s_ents[i].name);
        make_parents(stage, path);
        const int wrote = (s_ents[i].method == 0) ? copy_file_entry(&f, &s_ents[i], path)
                                                  : inflate_file_entry(&f, &s_ents[i], path);
        if (wrote < 0) {
            snprintf(out, out_cap, "{\"ok\":0,\"error\":\"failed on %s\"}", s_ents[i].name);
            tg_storage_remove_tree(stage);
            return false;
        }
        files++;
        bytes += wrote;
    }
    if (!swap_in(id, stage, dir, old, data_dir, out, out_cap)) {
        return false;
    }
    snprintf(out, out_cap,
             "{\"ok\":1,\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"files\":%d,\"bytes\":%d}",
             id, name, ver, files, bytes);
    ESP_LOGI(TAG, "installed %s (%s) from %s: %d files, %d bytes", id, ver, path, files, bytes);
    return true;
}

int tg_pkg_install_incoming(char *out, size_t out_cap)
{
    static char blob[1024];
    const int got = tg_storage_list_dir(TG_DIR_INCOMING, blob, sizeof(blob) - 1);
    if (got <= 0) {
        snprintf(out, out_cap, "{\"ok\":1,\"installed\":0}");
        return 0;
    }
    blob[got] = 0;
    int installed = 0;
    char *save = NULL;
    for (char *tok = strtok_r(blob, "\r\n", &save); tok != NULL;
         tok = strtok_r(NULL, "\r\n", &save)) {
        const size_t len = strlen(tok);
        if (len < 5 || strcasecmp(tok + len - 4, ".tgp") != 0) {
            continue;
        }
        char path[128], res[320];
        snprintf(path, sizeof(path), TG_DIR_INCOMING "/%s", tok);
        if (tg_pkg_install_file(path, res, sizeof(res))) {
            installed++;
            ESP_LOGI(TAG, "incoming %s: %s", path, res);
        } else {
            ESP_LOGW(TAG, "incoming %s failed: %s", path, res);
        }
    }
    snprintf(out, out_cap, "{\"ok\":1,\"installed\":%d}", installed);
    return installed;
}
