/*
 *  tvheadend, UPnP interface
 *  Copyright (C) 2014 Jaroslav Kysela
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
#include "tvhpoll.h"
#include "upnp.h"
#include "config.h"

#include <signal.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/ioctl.h>

#if defined(PLATFORM_FREEBSD) || ENABLE_ANDROID
#include <sys/types.h>
#include <sys/socket.h>
#endif

int              upnp_running;
static pthread_t upnp_tid;
tvh_mutex_t      upnp_lock;

TAILQ_HEAD(upnp_active_services, upnp_service);

typedef struct upnp_data {
  TAILQ_ENTRY(upnp_data) data_link;
  struct sockaddr_storage storage;
  htsbuf_queue_t queue;
  int delay_ms;
  int from_multicast;
} upnp_data_t;

TAILQ_HEAD(upnp_data_queue_write, upnp_data);

static struct upnp_active_services upnp_services;
static struct upnp_data_queue_write upnp_data_write;
static struct sockaddr_storage upnp_ipv4_multicast;

/*
 * Network interfaces used for SSDP multicast (--upnp_iface).
 * When none are given, the kernel picks the interface (default route).
 */
#define UPNP_IFACE_MAX 8

typedef struct upnp_iface {
  char          *name;
  int            ifindex;
#if defined(PLATFORM_DARWIN)
  struct in_addr addr;
#endif
} upnp_iface_t;

static upnp_iface_t upnp_ifaces[UPNP_IFACE_MAX];
static int          upnp_ifaces_num;       /* protected by upnp_lock */
static char        *upnp_cli_ifaces;       /* --upnp_iface (overrides the configuration) */
static int          upnp_reconf;           /* configuration changed: reopen the multicast socket */

/*
 *
 */
static void
upnp_iface_add(const char *name)
{
  int i;

  if (name == NULL || *name == '\0')
    return;
  for (i = 0; i < upnp_ifaces_num; i++)
    if (strcmp(upnp_ifaces[i].name, name) == 0)
      return;
  if (upnp_ifaces_num >= UPNP_IFACE_MAX) {
    tvherror(LS_UPNP, "too many interfaces, ignoring '%s'", name);
    return;
  }
  upnp_ifaces[upnp_ifaces_num++].name = tvh_strdup(name);
}

/*
 * Resolve the configured interface names, drop the unknown ones.
 */
static void
upnp_ifaces_resolve(int fd)
{
  upnp_iface_t *ifc;
  int i, j;
#if defined(PLATFORM_DARWIN)
  struct ifreq ifreq;
#endif

  for (i = j = 0; i < upnp_ifaces_num; i++) {
    ifc = &upnp_ifaces[i];
    ifc->ifindex = if_nametoindex(ifc->name);
    if (ifc->ifindex <= 0) {
      tvherror(LS_UPNP, "unknown interface '%s', ignored", ifc->name);
      free(ifc->name);
      continue;
    }
#if defined(PLATFORM_DARWIN)
    memset(&ifreq, 0, sizeof(ifreq));
    strlcpy(ifreq.ifr_name, ifc->name, IFNAMSIZ);
    if (ioctl(fd, SIOCGIFADDR, &ifreq) < 0) {
      tvherror(LS_UPNP, "no IPv4 address on interface '%s', ignored", ifc->name);
      free(ifc->name);
      continue;
    }
    ifc->addr = ((struct sockaddr_in *)&ifreq.ifr_addr)->sin_addr;
#endif
    upnp_ifaces[j++] = *ifc;
  }
  upnp_ifaces_num = j;
#if !defined(PLATFORM_DARWIN)
  (void)fd;
#endif
}

/*
 * Join the SSDP group on an interface.
 */
static int
upnp_iface_join(int fd, upnp_iface_t *ifc)
{
#if !defined(PLATFORM_DARWIN)
  struct ip_mreqn m;
  memset(&m, 0, sizeof(m));
  m.imr_multiaddr = IP_AS_V4(&upnp_ipv4_multicast, addr);
  m.imr_ifindex   = ifc->ifindex;
#else
  struct ip_mreq m;
  memset(&m, 0, sizeof(m));
  m.imr_multiaddr = IP_AS_V4(&upnp_ipv4_multicast, addr);
  m.imr_interface = ifc->addr;
#endif
  return setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m));
}

/*
 * Select the outgoing interface for multicast datagrams.
 */
static int
upnp_iface_select(int fd, upnp_iface_t *ifc)
{
#if !defined(PLATFORM_DARWIN)
  struct ip_mreqn m;
  memset(&m, 0, sizeof(m));
  m.imr_ifindex = ifc->ifindex;
#else
  struct in_addr m = ifc->addr;
#endif
  return setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof(m));
}

/*
 * Back to the default route for multicast datagrams.
 */
static void
upnp_iface_reset(int fd)
{
  struct in_addr a = { INADDR_ANY };
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &a, sizeof(a));
}

/*
 * Send one queued datagram. Multicast datagrams go out on every
 * configured interface; everything else is left to the routing table.
 */
static void
upnp_write(udp_connection_t *conn, upnp_data_t *data)
{
  struct sockaddr_storage *dst = &data->storage;
  size_t len;
  char *buf;
  int i;

  if (upnp_ifaces_num == 0 || dst->ss_family != AF_INET ||
      !IN_MULTICAST(ntohl(IP_AS_V4(dst, addr).s_addr))) {
    udp_write_queue(conn, &data->queue, dst);
    return;
  }

  len = data->queue.hq_size;
  buf = tvh_malloc(len + 1);
  len = htsbuf_read(&data->queue, buf, len);
  for (i = 0; i < upnp_ifaces_num; i++) {
    if (upnp_iface_select(conn->fd, &upnp_ifaces[i])) {
      tvhwarn(LS_UPNP, "%s - cannot select interface %s [%s]",
              conn->name, upnp_ifaces[i].name, strerror(errno));
      continue;
    }
    udp_write(conn, buf, len, dst);
  }
  free(buf);
}

/*
 *
 */
upnp_service_t *upnp_service_create0( upnp_service_t *us )
{
  tvh_mutex_lock(&upnp_lock);
  TAILQ_INSERT_TAIL(&upnp_services, us, us_link);
  tvh_mutex_unlock(&upnp_lock);
  return us;
}

void upnp_service_destroy( upnp_service_t *us )
{
  tvh_mutex_lock(&upnp_lock);
  TAILQ_REMOVE(&upnp_services, us, us_link);
  us->us_destroy(us);
  tvh_mutex_unlock(&upnp_lock);
  free(us);
}

/*
 *
 */
void
upnp_send( htsbuf_queue_t *q, struct sockaddr_storage *storage,
           int delay_ms, int from_multicast )
{
  upnp_data_t *data;

  if (!atomic_get(&upnp_running))
    return;
  data = tvh_calloc(1, sizeof(upnp_data_t));
  htsbuf_queue_init(&data->queue, 0);
  htsbuf_appendq(&data->queue, q);
  if (storage == NULL)
    data->storage = upnp_ipv4_multicast;
  else
    data->storage = *storage;
  data->delay_ms = delay_ms;
  data->from_multicast = from_multicast;
  tvh_mutex_lock(&upnp_lock);
  TAILQ_INSERT_TAIL(&upnp_data_write, data, data_link);
  tvh_mutex_unlock(&upnp_lock);
}

/*
 *
 */
static void
upnp_dump_data( upnp_data_t *data )
{
#if 0
  char tbuf[256];
  inet_ntop(data->storage.ss_family, IP_IN_ADDR(data->storage), tbuf, sizeof(tbuf));
  printf("upnp out to %s:%d\n", tbuf, ntohs(IP_PORT(data->storage)));
  htsbuf_hexdump(&data->queue, "upnp out");
#endif
}

/*
 * Build the interface list from src, a private copy of the
 * configuration or --upnp_iface string (upnp_lock held).
 */
static void
upnp_ifaces_load(const char *src)
{
  char *s, *tok, *saveptr;

  while (upnp_ifaces_num > 0)
    free(upnp_ifaces[--upnp_ifaces_num].name);
  if (src == NULL || *src == '\0')
    return;
  s = tvh_strdup(src);
  for (tok = strtok_r(s, ", ", &saveptr); tok; tok = strtok_r(NULL, ", ", &saveptr))
    upnp_iface_add(tok);
  free(s);
}

/*
 * (Re)open the SSDP multicast socket for the current interface list.
 * 0 = ok, -1 = failed (nothing to listen on).
 */
static int
upnp_open_multicast(udp_connection_t **mc)
{
  udp_connection_t *multicast;
  char *src;
  int r, i;

  /* the configuration string is replaced under global_lock */
  tvh_mutex_lock(&global_lock);
  src = upnp_cli_ifaces ? upnp_cli_ifaces : config.upnp_interfaces;
  src = src ? tvh_strdup(src) : NULL;
  tvh_mutex_unlock(&global_lock);
  tvh_mutex_lock(&upnp_lock);
  upnp_ifaces_load(src);
  free(src);
  if (upnp_ifaces_num > 0) {
    r = socket(AF_INET, SOCK_DGRAM, 0);
    upnp_ifaces_resolve(r);
    if (r >= 0)
      close(r);
    if (upnp_ifaces_num == 0)
      tvherror(LS_UPNP, "no usable interface given, using the default route");
  }
  tvh_mutex_unlock(&upnp_lock);

  /* udp_bind() joins the group on the first interface (or the default) */
  multicast = udp_bind(LS_UPNP, "upnp_thread_multicast",
                       "239.255.255.250", 1900, NULL,
                       upnp_ifaces_num > 0 ? upnp_ifaces[0].name : NULL,
                       32*1024, 32*1024, 0);
  if (multicast == NULL || multicast == UDP_FATAL_ERROR)
    return -1;
  for (i = 1; i < upnp_ifaces_num; i++)
    if (upnp_iface_join(multicast->fd, &upnp_ifaces[i]))
      tvhwarn(LS_UPNP, "%s - cannot join 239.255.255.250 on %s [%s]",
              multicast->name, upnp_ifaces[i].name, strerror(errno));
#ifdef IP_MULTICAST_ALL
  if (upnp_ifaces_num > 0) {
    /* only the groups joined on this socket, not those of other sockets */
    r = 0;
    if (setsockopt(multicast->fd, IPPROTO_IP, IP_MULTICAST_ALL, &r, sizeof(r)))
      tvhwarn(LS_UPNP, "%s - cannot clear IP_MULTICAST_ALL [%s]",
              multicast->name, strerror(errno));
  }
#endif
  for (i = 0; i < upnp_ifaces_num; i++)
    tvhinfo(LS_UPNP, "SSDP on interface %s", upnp_ifaces[i].name);
  if (upnp_ifaces_num == 0)
    tvhinfo(LS_UPNP, "SSDP on the default route interface");
  *mc = multicast;
  return 0;
}

/*
 * The interfaces in use ("eth0 (192.168.1.2), ..." or "default route"),
 * malloc'd, for the configuration page.
 */
char *
upnp_ifaces_active(void)
{
  char buf[512] = "";
  size_t o = 0;
  int i;
  struct ifaddrs *ifa = NULL, *p;

  tvh_mutex_lock(&upnp_lock);
  if (!atomic_get(&upnp_running))
    snprintf(buf, sizeof(buf), "not running");
  else if (upnp_ifaces_num == 0)
    snprintf(buf, sizeof(buf), "default route");
  else {
    getifaddrs(&ifa);
    for (i = 0; i < upnp_ifaces_num && o < sizeof(buf) - 1; i++) {
      char ip[INET_ADDRSTRLEN] = "no address";

      for (p = ifa; p; p = p->ifa_next)
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
            strcmp(p->ifa_name, upnp_ifaces[i].name) == 0) {
          inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, ip, sizeof(ip));
          break;
        }
      o += snprintf(buf + o, sizeof(buf) - o, "%s%s (%s)", i ? ", " : "",
                    upnp_ifaces[i].name, ip);
    }
    if (ifa)
      freeifaddrs(ifa);
  }
  tvh_mutex_unlock(&upnp_lock);
  return tvh_strdup(buf);
}

/* the configured interfaces changed: applied by the discovery thread within a second */
void
upnp_ifaces_changed(void)
{
  if (atomic_get(&upnp_running) && upnp_cli_ifaces == NULL)
    atomic_set(&upnp_reconf, 1);
}

/*
 *  Discovery thread
 */
static void *
upnp_thread( void *aux )
{
  char *bindaddr = aux;
  tvhpoll_t *poll = tvhpoll_create(2);
  tvhpoll_event_t ev[2];
  upnp_data_t *data;
  udp_connection_t *multicast = NULL, *unicast = NULL;
  udp_connection_t *conn;
  unsigned char buf[16384];
  upnp_service_t *us;
  struct sockaddr_storage ip;
  socklen_t iplen;
  size_t size;
  int r, delay_ms;

  if (upnp_open_multicast(&multicast))
    goto error;
  unicast = udp_bind(LS_UPNP, "upnp_thread_unicast", bindaddr, 0, NULL,
                     NULL, 32*1024, 32*1024, 0);
  if (unicast == NULL || unicast == UDP_FATAL_ERROR)
    goto error;

  tvhpoll_event(ev+0, multicast->fd, TVHPOLL_IN, multicast);
  tvhpoll_event(ev+1, unicast->fd, TVHPOLL_IN, unicast);
  tvhpoll_add(poll, ev, 2);

  delay_ms = 0;

  while (atomic_get(&upnp_running) && multicast->fd >= 0) {
    r = tvhpoll_wait(poll, ev, 2, delay_ms ?: 1000);
    if (atomic_exchange(&upnp_reconf, 0)) {
      /* the interface list changed: join the group on the new interfaces */
      tvhpoll_rem1(poll, multicast->fd);
      udp_close(multicast);
      multicast = NULL;
      if (upnp_open_multicast(&multicast))
        goto error;
      if (upnp_ifaces_num == 0)
        upnp_iface_reset(unicast->fd);
      tvhpoll_event(ev+0, multicast->fd, TVHPOLL_IN, multicast);
      tvhpoll_add(poll, ev, 1);
      continue;
    }
    if (r == 0) /* timeout */
      delay_ms = 0;

    while (r-- > 0) {
      if ((ev[r].events & TVHPOLL_IN) != 0) {
        conn = ev[r].ptr;
        iplen = sizeof(ip);
        size = recvfrom(conn->fd, buf, sizeof(buf), 0,
                                           (struct sockaddr *)&ip, &iplen);
        if (size > 0 && tvhtrace_enabled()) {
          char tbuf[256];
          inet_ntop(ip.ss_family, IP_IN_ADDR(ip), tbuf, sizeof(tbuf));
          tvhtrace(LS_UPNP, "%s - received data from %s:%hu [size=%zi]",
                   conn == multicast ? "multicast" : "unicast",
                   tbuf, (unsigned short) ntohs(IP_PORT(ip)), size);
          tvhlog_hexdump(LS_UPNP, buf, size);
        }
        /* TODO: a filter */
        TAILQ_FOREACH(us, &upnp_services, us_link)
          us->us_received(buf, size, conn, &ip);
      }
    }

    while (delay_ms == 0) {
      tvh_mutex_lock(&upnp_lock);
      data = TAILQ_FIRST(&upnp_data_write);
      if (data) {
        delay_ms = data->delay_ms;
        data->delay_ms = 0;
        if (!delay_ms) {
          TAILQ_REMOVE(&upnp_data_write, data, data_link);
        } else {
          data = NULL;
        }
      }
      tvh_mutex_unlock(&upnp_lock);
      if (data == NULL)
        break;
      upnp_dump_data(data);
      upnp_write(data->from_multicast ? multicast : unicast, data);
      htsbuf_queue_flush(&data->queue);
      free(data);
      delay_ms = 0;
    }
  }

  /* flush the write queue (byebye messages) */
  while (1) {
    tvh_mutex_lock(&upnp_lock);
    data = TAILQ_FIRST(&upnp_data_write);
    if (data)
      TAILQ_REMOVE(&upnp_data_write, data, data_link);
    tvh_mutex_unlock(&upnp_lock);
    if (data == NULL)
      break;
    tvh_safe_usleep((long)data->delay_ms * 1000);
    upnp_dump_data(data);
    upnp_write(unicast, data);
    htsbuf_queue_flush(&data->queue);
    free(data);
  }

error:
  atomic_set(&upnp_running, 0);
  tvhpoll_destroy(poll);
  udp_close(unicast);
  udp_close(multicast);
  return NULL;
}

/*
 *  Fire up UPnP server
 */
void
upnp_server_init(const char *bindaddr, str_list_t *ifaces)
{
  int r, i;

  upnp_ifaces_num = 0;
  free(upnp_cli_ifaces);
  upnp_cli_ifaces = NULL;
  for (i = 0; ifaces && i < ifaces->num; i++) {
    size_t l = (upnp_cli_ifaces ? strlen(upnp_cli_ifaces) : 0) + strlen(ifaces->str[i]) + 2;

    upnp_cli_ifaces = tvh_realloc(upnp_cli_ifaces, l);
    if (i == 0)
      upnp_cli_ifaces[0] = '\0';
    else
      strlcat(upnp_cli_ifaces, ",", l);
    strlcat(upnp_cli_ifaces, ifaces->str[i], l);
  }

  memset(&upnp_ipv4_multicast, 0, sizeof(upnp_ipv4_multicast));
  upnp_ipv4_multicast.ss_family       = AF_INET;
  IP_AS_V4(&upnp_ipv4_multicast, port) = htons(1900);
  r = inet_pton(AF_INET, "239.255.255.250", &IP_AS_V4(&upnp_ipv4_multicast, addr));
  assert(r);

  tvh_mutex_init(&upnp_lock, NULL);
  TAILQ_INIT(&upnp_data_write);
  TAILQ_INIT(&upnp_services);
  atomic_set(&upnp_running, 1);
  tvh_thread_create(&upnp_tid, NULL, upnp_thread, (char *)bindaddr, "upnp");
}

void
upnp_server_done(void)
{
  upnp_data_t *data;
  upnp_service_t *us;

  atomic_set(&upnp_running, 0);
  tvh_thread_kill(upnp_tid, SIGTERM);
  pthread_join(upnp_tid, NULL);
  while ((us = TAILQ_FIRST(&upnp_services)) != NULL)
    upnp_service_destroy(us);
  while ((data = TAILQ_FIRST(&upnp_data_write)) != NULL) {
    TAILQ_REMOVE(&upnp_data_write, data, data_link);
    htsbuf_queue_flush(&data->queue);
    free(data);
  }
  while (upnp_ifaces_num > 0)
    free(upnp_ifaces[--upnp_ifaces_num].name);
  free(upnp_cli_ifaces);
  upnp_cli_ifaces = NULL;
}
