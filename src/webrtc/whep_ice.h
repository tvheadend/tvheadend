/*
 *  tvheadend, WHEP: ICE (STUN/TURN) servers of the configuration
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef WHEP_ICE_H_
#define WHEP_ICE_H_

#include <stdint.h>
#include <stddef.h>
#include <time.h>

#define WHEP_ICE_MAX 8

typedef struct whep_ice_server {
  char url[200];           /* stun:host[:port] / turn[s]:host[:port][?transport=..] (RFC 7064, 7065) */
  char user[160];          /* TURN only */
  char cred[160];
  int  turn;
} whep_ice_server_t;

/* HMAC-SHA1 (RFC 2104) */
void whep_hmac_sha1(const uint8_t *key, size_t keylen, const uint8_t *msg, size_t msglen,
                    uint8_t out[20]);

/*
 * Parses the server list (lines "url [user [credential]]", '#' comments). With a shared secret
 * TURN servers get time limited REST credentials (draft-uberti-behave-turn-rest): user name
 * "<expiry>:<name>", credential base64(HMAC-SHA1(secret, user name)).
 * Returns the number of servers.
 */
int  whep_ice_parse(const char *lines, const char *secret, unsigned ttl, const char *name, time_t now,
                    whep_ice_server_t *out, int max);

/* the servers of the configuration with fresh credentials */
int  whep_ice_current(const char *name, whep_ice_server_t *out, int max);

/* draft-ietf-wish-whep: value of the Link header (malloc'd), NULL when there is no server */
char *whep_ice_link(const whep_ice_server_t *l, int n);

/*
 * libdatachannel notation turn:user:pass@host (credentials percent-encoded) into buf, an IPv6
 * literal host percent-encoded instead of in brackets
 */
void whep_ice_rtc(const whep_ice_server_t *l, char *buf, size_t size);

struct ifaddrs;
struct sockaddr_storage;

/*
 * Whether addr (an IP literal) is on a subnet of one of the interfaces in ifa0:
 * 1 yes, 0 no, -1 not an IP literal (mDNS name).
 */
int  whep_ice_addr_onlink(const char *addr, struct ifaddrs *ifa0);

/*
 * A client in one of the server's subnets (peer: the source of the offer, which has to be
 * in the subnet of one of the client's host candidates): the answer without the server's
 * host candidates outside of the subnets of the client's host candidates (malloc'd), the
 * default destination on a remaining one; NULL to use the answer as it is.
 * *dropped: the number of candidates removed.
 */
char *whep_ice_answer_onlink(const char *offer, const char *answer,
                             const struct sockaddr_storage *peer, int *dropped);

#endif
