#ifndef TG_PORTAL_H
#define TG_PORTAL_H

#include <stdint.h>
#include <stdbool.h>

/* Start the console server from C (no Python). */
void tg_portal_boot(bool bring_up_ap);

/* Boot the whole system from C: display, shell, portal. */
void tgos_boot_c(void);

/* Camera forwarding to the phone.
 *
 * The camera application keeps sole ownership of the pipeline; when the phone has a viewer attached it calls
 * tg_cam_forward_frame() for every captured frame and stops drawing the preview, so the picture goes over the air
 * instead of onto the panel. Nothing is started or stopped here - that is what used to fight with the camera app. */
bool tg_cam_forward_wanted(void);
void tg_cam_forward_frame(const uint16_t *rgb565, int w, int h);

#endif

/* Remove an installed application; returns the number of entries removed or -1. */
int tg_portal_uninstall(const char *id);
