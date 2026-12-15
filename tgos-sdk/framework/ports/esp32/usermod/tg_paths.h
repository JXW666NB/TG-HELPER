/*
 * tg_paths - where things live on the card.
 *
 * One card, one layout, laid out the way a phone does it, so the wearer never sees a directory full
 * of whatever the firmware happened to write last:
 *
 *   /sd/Apps/<id>/            an installed application: app.json, app.py, res/
 *   /sd/AppData/<id>/         that application's own files; an upgrade never touches it
 *   /sd/System/               configuration, credentials, logs, firmware images
 *   /sd/Media/                media the wearer put there
 *   /sd/Media/Photos/         pictures taken with the camera
 *   /sd/Media/Recordings/     clips recorded with the recorder
 *   /sd/Incoming/             .tgp packages waiting to be installed
 *
 * Nothing is written to the card root. A file at the root is someone else's or a leftover, and
 * tg_storage_migrate_layout() moves it into /sd/System/_junk rather than deleting it.
 */
#pragma once

#define TG_DIR_APPS        "/sd/Apps"
#define TG_DIR_APPDATA     "/sd/AppData"
#define TG_DIR_SYSTEM      "/sd/System"
#define TG_DIR_MEDIA       "/sd/Media"
#define TG_DIR_PHOTOS      "/sd/Media/Photos"
#define TG_DIR_RECORDINGS  "/sd/Media/Recordings"
#define TG_DIR_INCOMING    "/sd/Incoming"
#define TG_DIR_JUNK        "/sd/System/_junk"

#define TG_FILE_CONFIG     TG_DIR_SYSTEM "/config.json"
#define TG_FILE_AI_CTX     TG_DIR_SYSTEM "/ai_ctx.json"
#define TG_FILE_WIFI       TG_DIR_SYSTEM "/wifi.json"
#define TG_FILE_LOG        TG_DIR_SYSTEM "/system.log"
