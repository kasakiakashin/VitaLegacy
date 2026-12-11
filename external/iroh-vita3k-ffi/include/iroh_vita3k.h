/* iroh-vita3k-ffi: zero-config P2P transport (iroh) for the ad-hoc tunnel.
 *
 * Every function is non-blocking (ivf_stop waits at most ~1 s) and thread-safe.
 * Networking runs on a private tokio runtime inside the static library.
 *
 * Host:   ivf_host_start(relay_port, nick); poll ivf_state() until IVF_STATE_READY;
 *         ivf_ticket() gives the room ticket to share.
 * Client: ivf_join(ticket, nick); poll ivf_state(); when ready, the ad-hoc tunnel uses
 *         127.0.0.1:ivf_local_port() as its relay server.
 */
#ifndef IROH_VITA3K_H
#define IROH_VITA3K_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IVF_STATE_IDLE 0
#define IVF_STATE_STARTING 1
#define IVF_STATE_READY 2
#define IVF_STATE_ERROR 3

#define IVF_ROLE_NONE 0
#define IVF_ROLE_HOST 1
#define IVF_ROLE_CLIENT 2

#define IVF_PATH_UNKNOWN 0
#define IVF_PATH_DIRECT 1 /* UDP hole punched / LAN */
#define IVF_PATH_RELAY 2 /* through an iroh relay */

typedef struct IvfPeerInfo {
    char nickname[32];
    char id[16]; /* first characters of the iroh endpoint id */
    int32_t is_host;
    int32_t is_self;
    int32_t path; /* IVF_PATH_* (as seen by the host, or by us for the host entry) */
    int32_t rtt_ms;
} IvfPeerInfo;

int32_t ivf_host_start(uint16_t relay_port, const char *nickname);
int32_t ivf_join(const char *ticket, const char *nickname);
int32_t ivf_ticket_valid(const char *ticket);
void ivf_stop(void);

int32_t ivf_state(void);
int32_t ivf_role(void);
/* Copy into buf (NUL-terminated, truncated to len); return the full length. */
size_t ivf_ticket(char *buf, size_t len);
size_t ivf_error(char *buf, size_t len);

uint16_t ivf_local_port(void);
/* Client: path and RTT of the connection to the host. Returns 1 if connected. */
int32_t ivf_connection_info(int32_t *path, int32_t *rtt_ms);
/* Fills up to max entries (host first); returns the player count. */
size_t ivf_peers(IvfPeerInfo *out, size_t max);

#ifdef __cplusplus
}
#endif

#endif
