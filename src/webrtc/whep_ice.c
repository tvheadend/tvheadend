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

#include "tvheadend.h"
#include "config.h"
#include "whep_ice.h"
#include <ctype.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <arpa/inet.h>

void
whep_hmac_sha1(const uint8_t *key, size_t keylen, const uint8_t *msg, size_t msglen,
               uint8_t out[20])
{
  uint8_t k[64], ipad[64], opad[64], inner[20];
  size_t i;

  memset(k, 0, sizeof(k));
  if (keylen > sizeof(k))
    sha1_calc(k, key, keylen, NULL, 0);
  else
    memcpy(k, key, keylen);
  for (i = 0; i < 64; i++) {
    ipad[i] = k[i] ^ 0x36;
    opad[i] = k[i] ^ 0x5c;
  }
  sha1_calc(inner, ipad, sizeof(ipad), msg, msglen);
  sha1_calc(out, opad, sizeof(opad), inner, sizeof(inner));
}

static int
whep_ice_is_turn(const char *url)
{
  return strncasecmp(url, "turn:", 5) == 0 || strncasecmp(url, "turns:", 6) == 0;
}

int
whep_ice_parse(const char *lines, const char *secret, unsigned ttl, const char *name, time_t now,
               whep_ice_server_t *out, int max)
{
  char *buf, *line, *save = NULL, *tok[3], *s;
  int n = 0, nt;

  if (lines == NULL || lines[0] == '\0')
    return 0;
  buf = tvh_strdup(lines);              /* the list is configuration text of any length */
  for (line = strtok_r(buf, "\r\n", &save); line && n < max; line = strtok_r(NULL, "\r\n", &save)) {
    nt = 0;
    s = line;
    while (*s == ' ' || *s == '\t')
      s++;
    if (*s == '\0' || *s == '#')
      continue;
    while (nt < 3 && *s) {
      tok[nt++] = s;
      while (*s && *s != ' ' && *s != '\t')
        s++;
      if (*s)
        *s++ = '\0';
      while (*s == ' ' || *s == '\t')
        s++;
    }
    if (strncasecmp(tok[0], "stun:", 5) && strncasecmp(tok[0], "stuns:", 6) && !whep_ice_is_turn(tok[0]))
      continue;
    memset(&out[n], 0, sizeof(out[n]));
    strlcpy(out[n].url, tok[0], sizeof(out[n].url));
    out[n].turn = whep_ice_is_turn(tok[0]);
    if (out[n].turn) {
      if (secret && secret[0]) {
        uint8_t mac[20];
        char u[160];

        snprintf(u, sizeof(u), "%lld:%s", (long long)(now + (ttl ? ttl : 3600)), name && name[0] ? name : "tvh");
        whep_hmac_sha1((const uint8_t *)secret, strlen(secret), (const uint8_t *)u, strlen(u), mac);
        strlcpy(out[n].user, u, sizeof(out[n].user));
        base64_encode(out[n].cred, sizeof(out[n].cred), mac, sizeof(mac));
      } else {
        if (nt > 1)
          strlcpy(out[n].user, tok[1], sizeof(out[n].user));
        if (nt > 2)
          strlcpy(out[n].cred, tok[2], sizeof(out[n].cred));
      }
    }
    n++;
  }
  free(buf);
  return n;
}

int
whep_ice_current(const char *name, whep_ice_server_t *out, int max)
{
  char *stun = NULL, *turn_server = NULL, *turn_user = NULL, *turn_pass = NULL, *secret = NULL;
  unsigned ttl;
  int n, i, j;
  char *turns, *line, *save = NULL, *u;
  whep_ice_server_t *o;

  /* the settings are replaced under global_lock */
  tvh_mutex_lock(&global_lock);
  mystrset(&stun, config.webrtc_stun_servers);
  mystrset(&turn_server, config.webrtc_turn_server);
  mystrset(&turn_user, config.webrtc_turn_user);
  mystrset(&turn_pass, config.webrtc_turn_pass);
  mystrset(&secret, config.webrtc_turn_secret);
  ttl = config.webrtc_turn_ttl;
  tvh_mutex_unlock(&global_lock);

  n = whep_ice_parse(stun, NULL, 0, name, 0, out, max);
  /* only STUN URLs of the STUN list (a TURN URL there would carry no credentials) */
  for (i = j = 0; i < n; i++)
    if (!out[i].turn) {
      if (i != j)
        out[j] = out[i];
      j++;
    }
  n = j;

  /* the TURN servers: one URL per line, all with the same credentials */
  turns = turn_server;
  for (line = turns ? strtok_r(turns, "\r\n", &save) : NULL; line && n < max;
       line = strtok_r(NULL, "\r\n", &save)) {
    while (*line == ' ' || *line == '\t')
      line++;
    for (u = line; *u && *u != ' ' && *u != '\t'; u++) ;
    *u = '\0';                         /* the URL is the first word */
    if (!whep_ice_is_turn(line))
      continue;
    o = &out[n++];
    memset(o, 0, sizeof(*o));
    o->turn = 1;
    strlcpy(o->url, line, sizeof(o->url));
    if (secret && secret[0]) {
      uint8_t mac[20];
      char us[160];

      snprintf(us, sizeof(us), "%lld:%s", (long long)(time(NULL) + (ttl ? ttl : 3600)),
               name && name[0] ? name : "tvh");
      whep_hmac_sha1((const uint8_t *)secret, strlen(secret), (const uint8_t *)us, strlen(us), mac);
      strlcpy(o->user, us, sizeof(o->user));
      base64_encode(o->cred, sizeof(o->cred), mac, sizeof(mac));
    } else {
      if (turn_user)
        strlcpy(o->user, turn_user, sizeof(o->user));
      if (turn_pass)
        strlcpy(o->cred, turn_pass, sizeof(o->cred));
    }
  }
  free(stun);
  free(turn_server);
  free(turn_user);
  free(turn_pass);
  free(secret);
  return n;
}

static void
whep_ice_quote(char *dst, size_t size, const char *s)
{
  size_t o = 0;

  for (; *s && o + 3 < size; s++) {
    if (*s == '"' || *s == '\\')
      dst[o++] = '\\';
    dst[o++] = *s;
  }
  dst[o] = '\0';
}

char *
whep_ice_link(const whep_ice_server_t *l, int n)
{
  char *out = NULL, tmp[1100], u[400], c[340];
  size_t len = 0;
  int i;

  for (i = 0; i < n; i++) {
    if (l[i].turn) {
      whep_ice_quote(u, sizeof(u), l[i].user);
      whep_ice_quote(c, sizeof(c), l[i].cred);
      snprintf(tmp, sizeof(tmp), "%s<%s>; rel=\"ice-server\"; username=\"%s\"; credential=\"%s\"; "
               "credential-type=\"password\"", i ? ", " : "", l[i].url, u, c);
    } else {
      snprintf(tmp, sizeof(tmp), "%s<%s>; rel=\"ice-server\"", i ? ", " : "", l[i].url);
    }
    out = realloc(out, len + strlen(tmp) + 1);
    memcpy(out + len, tmp, strlen(tmp) + 1);
    len += strlen(tmp);
  }
  return out;
}

static size_t
whep_ice_pct(char *dst, size_t size, const char *s)
{
  size_t o = 0;

  for (; *s && o + 4 < size; s++) {
    unsigned char ch = *s;

    if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
      dst[o++] = ch;
    else
      o += snprintf(dst + o, size - o, "%%%02X", ch);
  }
  dst[o] = '\0';
  return o;
}

void
whep_ice_rtc(const whep_ice_server_t *l, char *buf, size_t size)
{
  char u[3 * sizeof(l->user)], c[3 * sizeof(l->cred)], scheme[8];   /* each byte may become %XX */
  char host[3 * sizeof(l->url)];
  const char *colon, *rest, *e;
  size_t i, o, sl;

  /* libdatachannel accepts the scheme in lower or upper case only, not mixed */
  colon = strchr(l->url, ':');
  sl = colon ? (size_t)(colon - l->url) : 0;
  if (sl == 0 || sl >= sizeof(scheme)) {
    strlcpy(buf, l->url, size);
    return;
  }
  for (i = 0; i < sl; i++)
    scheme[i] = tolower((unsigned char)l->url[i]);
  scheme[sl] = '\0';
  /* libdatachannel splits [IPv6]:port at the first colon, but it decodes a percent-encoded host */
  rest = colon + 1;
  host[0] = '\0';
  if (rest[0] == '[' && (e = strchr(rest, ']')) != NULL) {
    for (i = 1, o = 0; rest + i < e && o + 4 < sizeof(host); i++) {
      if (rest[i] == ':') {
        memcpy(host + o, "%3A", 3);
        o += 3;
      } else {
        host[o++] = rest[i];
      }
    }
    host[o] = '\0';
    rest = e + 1;
  }
  if (!l->turn || l->user[0] == '\0') {
    snprintf(buf, size, "%s:%s%s", scheme, host, rest);
    return;
  }
  whep_ice_pct(u, sizeof(u), l->user);
  whep_ice_pct(c, sizeof(c), l->cred);
  snprintf(buf, size, "%s:%s:%s@%s%s", scheme, u, c, host, rest);
}

int
whep_ice_addr_onlink(const char *addr, struct ifaddrs *ifa0)
{
  struct in6_addr a6, *s6, *m6;
  struct in_addr a4;
  struct ifaddrs *ifa;
  int v6, i, ok;

  if (inet_pton(AF_INET, addr, &a4) == 1)
    v6 = 0;
  else if (inet_pton(AF_INET6, addr, &a6) == 1)
    v6 = 1;
  else
    return -1;                  /* a name (mDNS): unknown */
  if (v6 && IN6_IS_ADDR_LINKLOCAL(&a6))
    return 1;
  for (ifa = ifa0; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || !ifa->ifa_netmask || (ifa->ifa_flags & IFF_LOOPBACK) ||
        !(ifa->ifa_flags & IFF_UP))
      continue;
    if (!v6 && ifa->ifa_addr->sa_family == AF_INET) {
      uint32_t s = ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr.s_addr;
      uint32_t m = ((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr.s_addr;
      if (m && (s & m) == (a4.s_addr & m))
        return 1;
    } else if (v6 && ifa->ifa_addr->sa_family == AF_INET6) {
      s6 = &((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr;
      m6 = &((struct sockaddr_in6 *)ifa->ifa_netmask)->sin6_addr;
      if (IN6_IS_ADDR_LINKLOCAL(s6))
        continue;
      for (i = 0, ok = 1; i < 16 && ok; i++)
        ok = (s6->s6_addr[i] & m6->s6_addr[i]) == (a6.s6_addr[i] & m6->s6_addr[i]);
      if (ok)
        return 1;
    }
  }
  return 0;
}

typedef struct whep_ice_ip {
  int     af;
  uint8_t a[16];
} whep_ice_ip_t;

/* an IP literal, 0: not one */
static int
whep_ice_ip(const char *a, whep_ice_ip_t *ip)
{
  if (inet_pton(AF_INET, a, ip->a) == 1)
    ip->af = AF_INET;
  else if (inet_pton(AF_INET6, a, ip->a) == 1)
    ip->af = AF_INET6;
  else
    return 0;
  return 1;
}

typedef struct whep_ice_cand {
  whep_ice_ip_t ip;
  char          addr[64];
  char          transport[16];
  unsigned      port;
  unsigned long prio;
} whep_ice_cand_t;

/* a host candidate line with an IP literal, 0: none */
static int
whep_ice_host(const char *l, whep_ice_cand_t *c)
{
  char typ[16];

  if (strncmp(l, "a=candidate:", 12) ||
      sscanf(l, "a=candidate:%*s %*s %15s %lu %63s %u typ %15s",
             c->transport, &c->prio, c->addr, &c->port, typ) != 5 ||
      strcmp(typ, "host"))
    return 0;
  return whep_ice_ip(c->addr, &c->ip);
}

/* the address and netmask of an interface address of family af, NULL: none */
static const uint8_t *
whep_ice_ifa(struct ifaddrs *ifa, int af, const uint8_t **mask)
{
  if (!ifa->ifa_addr || !ifa->ifa_netmask || ifa->ifa_addr->sa_family != af)
    return NULL;
  if (af == AF_INET) {
    *mask = (const uint8_t *)&((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr;
    return (const uint8_t *)&((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
  }
  *mask = ((struct sockaddr_in6 *)ifa->ifa_netmask)->sin6_addr.s6_addr;
  return ((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr.s6_addr;
}

static int
whep_ice_in_subnet(const uint8_t *ia, const uint8_t *im, const whep_ice_ip_t *x)
{
  int i, n = x->af == AF_INET ? 4 : 16;

  for (i = 0; i < n; i++)
    if ((x->a[i] & im[i]) != (ia[i] & im[i]))
      return 0;
  return 1;
}

/* whether a server address shares the subnet of its interface with a client address */
static int
whep_ice_shared(const whep_ice_ip_t *s, const whep_ice_cand_t *c, int nc, struct ifaddrs *ifa0)
{
  struct ifaddrs *ifa;
  const uint8_t *ia, *im;
  int j;

  for (ifa = ifa0; ifa; ifa = ifa->ifa_next) {
    if ((ia = whep_ice_ifa(ifa, s->af, &im)) == NULL ||
        memcmp(ia, s->a, s->af == AF_INET ? 4 : 16))
      continue;
    for (j = 0; j < nc; j++)
      if (c[j].ip.af == s->af && whep_ice_in_subnet(ia, im, &c[j].ip))
        return 1;
  }
  return 0;
}

/*
 * Whether the HTTP peer (the source of the offer) is in a subnet of one of the server's
 * interfaces together with one of the client's host candidates: the client is on that LAN.
 */
static int
whep_ice_peer_local(const struct sockaddr_storage *peer, const whep_ice_cand_t *c, int nc,
                    struct ifaddrs *ifa0)
{
  struct ifaddrs *ifa;
  const uint8_t *ia, *im;
  whep_ice_ip_t p;
  int j;

  if (peer == NULL)
    return 0;
  if (peer->ss_family == AF_INET) {
    p.af = AF_INET;
    memcpy(p.a, &((const struct sockaddr_in *)peer)->sin_addr, 4);
  } else if (peer->ss_family == AF_INET6) {
    const struct in6_addr *a6 = &((const struct sockaddr_in6 *)peer)->sin6_addr;

    if (IN6_IS_ADDR_V4MAPPED(a6)) {
      p.af = AF_INET;
      memcpy(p.a, a6->s6_addr + 12, 4);
    } else {
      p.af = AF_INET6;
      memcpy(p.a, a6->s6_addr, 16);
    }
  } else
    return 0;
  for (ifa = ifa0; ifa; ifa = ifa->ifa_next) {
    if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK) ||
        (ia = whep_ice_ifa(ifa, p.af, &im)) == NULL)
      continue;
    if (p.af == AF_INET6 && IN6_IS_ADDR_LINKLOCAL((const struct in6_addr *)ia))
      continue;
    if (!whep_ice_in_subnet(ia, im, &p))
      continue;
    for (j = 0; j < nc; j++)
      if (c[j].ip.af == p.af && whep_ice_in_subnet(ia, im, &c[j].ip))
        return 1;
  }
  return 0;
}

/* the length of the line at l (with its end of line), *next: the following one */
static size_t
whep_ice_line(const char *l, const char **next)
{
  const char *e = strchr(l, '\n');

  *next = e ? e + 1 : l + strlen(l);
  return *next - l;
}

/*
 * The server answers from a wildcard socket: the kernel takes the source address of
 * the route to the client. For a client in one of the server's subnets that is the
 * server's address in that subnet, not the one the client checked (one of another
 * interface, routed), and the client drops the response. So only the host candidates
 * in the client's subnets are announced. Server reflexive and relay candidates stay.
 * A host candidate in a subnet of the server alone does not prove a client on that LAN
 * (a remote one behind NAT may use the same private prefix): the HTTP peer has to be
 * in that subnet as well. The default destination (c= and the m= port) moves to a
 * remaining host candidate when its own is removed.
 */
char *
whep_ice_answer_onlink(const char *offer, const char *answer,
                       const struct sockaddr_storage *peer, int *dropped)
{
  struct ifaddrs *ifa0 = NULL;
  whep_ice_cand_t c[16], s, def, *kept = NULL, *best = NULL;
  whep_ice_ip_t dip;
  char daddr[64] = "", buf[64];
  const char *l, *e, *t, *u;
  char *out = NULL, *o;
  unsigned dport = 0, p;
  int nc = 0, nkept = 0, nlines = 0, ddropped = 0, i, n;
  size_t len, cap;

  *dropped = 0;
  memset(&def, 0, sizeof(def));
  if (getifaddrs(&ifa0) < 0)
    return NULL;
  for (l = offer; *l && nc < (int)ARRAY_SIZE(c); l = e) {
    whep_ice_line(l, &e);
    if (whep_ice_host(l, &c[nc]) && whep_ice_addr_onlink(c[nc].addr, ifa0) == 1)
      nc++;
  }
  if (nc == 0 || !whep_ice_peer_local(peer, c, nc, ifa0))
    goto done;

  /* the host candidates to keep, the default destination */
  for (l = answer; *l; l = e) {
    whep_ice_line(l, &e);
    nlines++;
    if (!daddr[0] && !strncmp(l, "c=IN IP", 7))
      sscanf(l, "c=IN IP%*1[46] %63[0-9a-fA-F.:]", daddr);
    if (!dport && sscanf(l, "m=%*s %u", &p) == 1)
      dport = p;
    if (whep_ice_host(l, &s)) {
      if (whep_ice_shared(&s.ip, c, nc, ifa0)) {
        if ((nkept & 7) == 0) {
          whep_ice_cand_t *k = realloc(kept, (nkept + 8) * sizeof(*kept));

          if (k == NULL)
            goto done;
          kept = k;
        }
        kept[nkept++] = s;
      } else {
        (*dropped)++;
        if (!ddropped && daddr[0] && dport && s.port == dport && whep_ice_ip(daddr, &dip) &&
            dip.af == s.ip.af && !memcmp(dip.a, s.ip.a, s.ip.af == AF_INET ? 4 : 16)) {
          ddropped = 1;
          def = s;
          strlcpy(def.addr, daddr, sizeof(def.addr));     /* as written on the c= line */
        }
      }
    }
  }
  if (nkept == 0 || *dropped == 0)
    goto done;
  if (ddropped) {
    /* like libdatachannel: the host candidate of the highest priority, IPv4 first */
    for (i = 0; i < nkept; i++) {
      if (strcasecmp(kept[i].transport, def.transport))
        continue;
      if (best == NULL || (best->ip.af == AF_INET6 && kept[i].ip.af == AF_INET) ||
          (best->ip.af == kept[i].ip.af && best->prio < kept[i].prio))
        best = &kept[i];
    }
    if (best == NULL)       /* no other default: the answer as it is */
      goto done;
  }

  cap = strlen(answer) + nlines * 64 + 1;
  out = o = malloc(cap);
  if (out == NULL)
    goto done;
  for (l = answer; *l; l = e) {
    len = whep_ice_line(l, &e);
    if (whep_ice_host(l, &s) && !whep_ice_shared(&s.ip, c, nc, ifa0))
      continue;
    if (best && sscanf(l, "c=IN IP%*1[46] %63[0-9a-fA-F.:]", buf) == 1 &&
        !strcmp(buf, def.addr)) {
      n = snprintf(o, cap - (o - out), "c=IN IP%c %s%s", best->ip.af == AF_INET ? '4' : '6',
                   best->addr,
                   e > l && e[-1] == '\n' ? (e - l > 1 && e[-2] == '\r' ? "\r\n" : "\n") : "");
      if (n < 0 || (size_t)n >= cap - (o - out))
        goto overflow;
      o += n;
      continue;
    }
    if (best && sscanf(l, "m=%*s %u", &p) == 1 && p == def.port) {
      t = strchr(l + 2, ' ');                 /* "m=<media> <port> <proto> ..." */
      u = t ? strchr(t + 1, ' ') : NULL;
      if (u && u < e) {
        n = snprintf(o, cap - (o - out), "%.*s %u", (int)(t - l), l, best->port);
        if (n < 0 || (size_t)n + (e - u) >= cap - (o - out))
          goto overflow;
        o += n;
        memcpy(o, u, e - u);
        o += e - u;
        continue;
      }
    }
    if (len >= cap - (o - out))
      goto overflow;
    memcpy(o, l, len);
    o += len;
  }
  *o = '\0';
  goto done;

overflow:
  free(out);
  out = NULL;
done:
  free(kept);
  freeifaddrs(ifa0);
  if (out == NULL)
    *dropped = 0;
  return out;
}
