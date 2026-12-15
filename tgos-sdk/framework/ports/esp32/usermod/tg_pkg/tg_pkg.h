/*
 * tg_pkg - the TGOS application package (.tgp) and its installer, in C.
 *
 * Format (all integers little endian):
 *
 *   offset 0   char[4]  "TGP1"
 *   4          u16      format version, currently 1
 *   6          u16      flags, reserved, must be 0
 *   8          u32      total file size, as a sanity check against truncation
 *   12         u32      CRC-32 of the whole file with this field set to zero
 *   16         u16      entry count
 *   18         u16      reserved, must be 0
 *   20         entries, each with a 32 byte header followed by the name bytes:
 *                u16 name_len, u16 kind (0 file, 1 directory), u32 offset, u32 size,
 *                u32 crc32, u32 mode (reserved), u64 reserved
 *
 * The entries' data follows the table. Installing writes every entry under
 * /sd/apps/<id>/, where <id> comes from the package's app.json, and creates
 * /sd/data/<id>/ for anything the app wants to keep. The package is validated
 * completely (size, table CRC, every entry CRC, path safety) before a single byte is
 * written, and it is unpacked into a staging directory first, so a broken package
 * cannot leave half an application behind.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define TG_PKG_MAGIC "TGP1"
#define TG_PKG_VERSION 1

/* Install a package held in memory. Writes a short JSON result into out. */
bool tg_pkg_install(const unsigned char *data, size_t len, char *out, size_t out_cap);

/* Install a package that sits on the card. Never holds the package or an entry in memory. */
bool tg_pkg_install_file(const char *path, char *out, size_t out_cap);

/* Install every .tgp in /sd/incoming. Returns how many succeeded. */
int tg_pkg_install_incoming(char *out, size_t out_cap);

/* Read the manifest of a package without installing anything. */
bool tg_pkg_inspect(const unsigned char *data, size_t len, char *out, size_t out_cap);
