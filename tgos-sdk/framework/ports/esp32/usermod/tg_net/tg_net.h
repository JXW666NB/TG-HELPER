#ifndef TG_NET_H
#define TG_NET_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    char pass[65];
} tg_net_cred_t;

bool tg_net_connect(void);
bool tg_net_connect_ssid(const char *ssid, const char *pass);
int tg_net_status(void);

/* Whether any network is stored (NVS or the card). No credentials means the unit is not set up yet. */
bool tg_net_have_credentials(void);            /* 0 idle/failed, 1 joined, 2 has an IP */
int tg_net_channel(void);
int tg_net_ap_up(void);

/* Networks stored on the card, in priority order. Returns the count (0 when there is no list). */
int tg_net_card_list(tg_net_cred_t *out, int max);
/* Remember a working pair, so the card is a bootstrap rather than a dependency. */
void tg_net_store(const char *ssid, const char *pass);
/* Start the reconnect watchdog (idempotent). */
void tg_net_keepalive_start(void);

#ifdef __cplusplus
}
#endif

#endif
