/*
 *  tvheadend, TCP common functions
 *  Copyright (C) 2007 Andreas Öman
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

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <netdb.h>
#ifdef __linux__
#include <sys/sendfile.h>
#endif

#include "tvheadend.h"
#include "tcp.h"
#include "config.h"
#include "tvhpoll.h"
#include "notify.h"
#include "access.h"
#include "dvr/dvr.h"
#define COMPAT_IPTOS
#include "compat.h"

#if ENABLE_LIBSYSTEMD_DAEMON
#include <systemd/sd-daemon.h>
#endif

int tcp_preferred_address_family = AF_INET;
int tcp_server_running;
th_pipe_t tcp_server_pipe;

/* TLS sessions of accepted HTTPS connections, found by socket */
#define TCP_TLS_MAXFD 65536
static tls_conn_t *volatile tcp_tls_table[TCP_TLS_MAXFD];

tls_conn_t *
tcp_tls_conn(int fd)
{
  if (fd < 0 || fd >= TCP_TLS_MAXFD)
    return NULL;
  return __atomic_load_n(&tcp_tls_table[fd], __ATOMIC_ACQUIRE);
}

/**
 * Handshake on an accepted socket with the configured certificate.
 */
static int
tcp_tls_accept(int fd, const struct sockaddr_storage *peer)
{
  tls_conn_t *tc;
  char *cert, *key, buf[50];
  int r;

  if (fd >= TCP_TLS_MAXFD)
    return -1;

  /* the settings may change while the certificate is loaded */
  tvh_mutex_lock(&global_lock);
  cert = config.htsp_tls_cert ? tvh_strdup(config.htsp_tls_cert) : NULL;
  key  = config.htsp_tls_key ? tvh_strdup(config.htsp_tls_key) : NULL;
  tvh_mutex_unlock(&global_lock);
  r = tls_server_check(cert, key);
  free(cert);
  free(key);
  if (r)
    return -1;

  tcp_get_str_from_ip(peer, buf, sizeof(buf));
  tc = tls_server_accept_web(fd, buf);
  if (tc == NULL)
    return -1;
  __atomic_store_n(&tcp_tls_table[fd], tc, __ATOMIC_RELEASE);
  return 0;
}

/**
 *
 */
int
socket_set_dscp(int sockfd, uint32_t dscp, char *errbuf, size_t errbufsize)
{
  int r, v;

  v = dscp & IPTOS_DSCP_MASK;
  r = setsockopt(sockfd, IPPROTO_IP, IP_TOS, &v, sizeof(v));
  if (r < 0) {
    if (errbuf && errbufsize)
      snprintf(errbuf, errbufsize, "IP_TOS failed: %s", strerror(errno));
    return -1;
  }
  return 0;
}

/**
 *
 */
int
ip_check_is_local_address
  (const struct sockaddr_storage *peer, const struct sockaddr_storage *local,
   struct sockaddr_storage *used_local)
{
  struct ifaddrs *iflist, *ifdev = NULL;
  struct sockaddr_storage *ifaddr, *ifnetmask;
  int any_address, ret;

  // Note: Not all platforms have getifaddrs()
  //       See http://docs.freeswitch.org/switch__utils_8c_source.html
  if (!local || !peer)
    return 0;

  if (peer->ss_family != local->ss_family)
    return 0;

  if (getifaddrs(&iflist) < 0)
    return 0;

  any_address = ip_check_is_any(local);

  for (ifdev = iflist, ret = 0; ifdev && ret == 0; ifdev = ifdev->ifa_next) {
    ifaddr = (struct sockaddr_storage *)(ifdev->ifa_addr);
    ifnetmask = (struct sockaddr_storage *)(ifdev->ifa_netmask);
    if (!ifaddr || !ifnetmask) continue;
    if (ifaddr->ss_family != local->ss_family) continue;
    if (!any_address && !ip_check_equal(ifaddr, local)) continue;
    ret = !!ip_check_in_network(ifaddr, ifnetmask, peer);
    if (ret) {
      if (used_local)
        memcpy(used_local, ifaddr, sizeof(struct sockaddr));
      break;
    }
  }
  freeifaddrs(iflist);
  return ret;
}

/**
 *
 */
int
tcp_connect(const char *hostname, int port, const char *bindaddr,
            char *errbuf, size_t errbufsize, int timeout)
{
  int fd = -1, r, res, err;
  struct addrinfo *ai, *rai = NULL, hints;
  struct sockaddr_storage bindip;
  char portstr[6];
  socklen_t errlen = sizeof(err);

  errbuf[0] = '\0';

  memset(&bindip, 0, sizeof(bindip));
  bindip.ss_family = AF_UNSPEC;
  if (bindaddr && bindaddr[0] != '\0') {
    if (tcp_get_ip_from_str(bindaddr, &bindip) == NULL) {
      snprintf(errbuf, errbufsize, "Cannot bind to addr '%s'", bindaddr);
      return -1;
    }
  }

  snprintf(portstr, 6, "%u", port);
  memset(&hints, 0, sizeof(struct addrinfo));
  hints.ai_family = AF_UNSPEC;
  res = getaddrinfo(hostname, portstr, &hints, &ai);
  if (res != 0) {
    snprintf(errbuf, errbufsize, "%s", gai_strerror(res));
    return -1;
  }

again:
  if (fd >= 0) {
    close(fd);
    fd = -1;
  }
  rai = rai == NULL ? ai : rai->ai_next;
  if (rai == NULL) {
    if (errbuf[0] == '\0')
      snprintf(errbuf, errbufsize, "Invalid or unresolved hostname '%s'", hostname);
    goto error;
  }

  if (bindip.ss_family == AF_UNSPEC) {
    if (rai->ai_family != AF_INET && rai->ai_family != AF_INET6)
      goto again;
  } else if (rai->ai_family != bindip.ss_family) {
    goto again;
  }

  fd = tvh_socket(rai->ai_family, SOCK_STREAM, 0);
  if(fd < 0) {
    snprintf(errbuf, errbufsize, "Unable to create socket: %s",
	     strerror(errno));
    goto again;
  }

  /**
   * Switch to nonblocking
   */
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

  if (bindip.ss_family != AF_UNSPEC) {
    if (bind(fd, (struct sockaddr *)&bindip, IP_IN_ADDRLEN(bindip)) < 0) {
      snprintf(errbuf, errbufsize, "Cannot bind to IPv%s addr '%s:%i': %s",
                                   bindip.ss_family == AF_INET6 ? "6" : "4",
                                   bindaddr, htons(IP_PORT(bindip)),
                                   strerror(errno));
      goto error;
    }
  }

  r = connect(fd, rai->ai_addr, rai->ai_addrlen);

  if(r < 0) {
    /* timeout < 0 - do not wait at all */
    if(errno == EINPROGRESS && timeout < 0) {
      err = 0;
    } else if(errno == EINPROGRESS) {
      tvhpoll_event_t ev;
      tvhpoll_t *efd;

      efd = tvhpoll_create(1);
      tvhpoll_add1(efd, fd, TVHPOLL_OUT, &fd);

      /* minimal timeout is one second */
      if (timeout < 1)
        timeout = 1;

      while (1) {
        if (!tvheadend_is_running()) {
          errbuf[0] = '\0';
          tvhpoll_destroy(efd);
          goto error;
        }

        r = tvhpoll_wait(efd, &ev, 1, timeout * 1000);
        if (r > 0)
          break;
        
        if (r == 0) { /* Timeout */
          snprintf(errbuf, errbufsize, "Connection attempt to '%s' timed out", hostname);
          tvhpoll_destroy(efd);
          goto again;
        }
      
        if (!ERRNO_AGAIN(errno)) {
          snprintf(errbuf, errbufsize, "poll() error: %s", strerror(errno));
          tvhpoll_destroy(efd);
          goto error;
        }
      }
      
      tvhpoll_destroy(efd);
      getsockopt(fd, SOL_SOCKET, SO_ERROR, (void *)&err, &errlen);
    } else {
      err = errno;
    }
  } else {
    err = 0;
  }

  if(err != 0) {
    snprintf(errbuf, errbufsize, "%s", strerror(err));
    goto again;
  }
  
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);

  /* Set the keep-alive active */
  err = 1;
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (void *)&err, errlen);

  freeaddrinfo(ai);
  return fd;

error:
  if (fd >= 0)
    close(fd);
  freeaddrinfo(ai);
  return -1;
}


/**
 *
 */
int
tcp_write_queue(int fd, htsbuf_queue_t *q)
{
  htsbuf_data_t *hd;
  int l, r = 0;
  void *p;

  while((hd = TAILQ_FIRST(&q->hq_q)) != NULL) {
    if (!r) {
      l = hd->hd_data_len - hd->hd_data_off;
      p = hd->hd_data + hd->hd_data_off;
      r = tvh_write(fd, p, l);
    }
    htsbuf_data_free(q, hd);
  }
  q->hq_size = 0;
  return r;
}


/**
 * One read() on a connection, TLS aware. Returns like read().
 */
static ssize_t
tcp_recv_some(int fd, void *buf, size_t len)
{
  tls_conn_t *tc = tcp_tls_conn(fd);
  ssize_t r;

  if (tc)
    return tls_conn_recv(tc, buf, len, -1);
  do {
    r = read(fd, buf, len);
  } while (r < 0 && ERRNO_AGAIN(errno));
  return r;
}

/**
 * Read exactly len bytes (like recv() with MSG_WAITALL)
 */
static ssize_t
tcp_recv_all(int fd, void *buf, size_t len)
{
  tls_conn_t *tc = tcp_tls_conn(fd);
  size_t tot = 0;
  ssize_t r;

  if (tc == NULL)
    return recv(fd, buf, len, MSG_WAITALL);
  while (tot < len) {
    r = tls_conn_recv(tc, (char *)buf + tot, len - tot, -1);
    if (r <= 0)
      return tot ? (ssize_t)tot : r;
    tot += r;
  }
  return tot;
}

/**
 *
 */
static int
tcp_fill_htsbuf_from_fd(int fd, htsbuf_queue_t *hq)
{
  htsbuf_data_t *hd = TAILQ_LAST(&hq->hq_q, htsbuf_data_queue);
  int c, r;

  if(hd != NULL) {
    /* Fill out any previous buffer */
    c = hd->hd_data_size - hd->hd_data_len;

    if(c > 0) {

      r = tcp_recv_some(fd, hd->hd_data + hd->hd_data_len, c);
      if(r < 1)
	return -1;

      hd->hd_data_len += r;
      hq->hq_size += r;
      return 0;
    }
  }
  
  hd = tvh_malloc(sizeof(htsbuf_data_t));
  
  hd->hd_data_size = 1000;
  hd->hd_data = tvh_malloc(hd->hd_data_size);

  r = tcp_recv_some(fd, hd->hd_data, hd->hd_data_size);
  if(r < 1) {
    free(hd->hd_data);
    free(hd);
    return -1;
  }
  hd->hd_data_len = r;
  hd->hd_data_off = 0;
  TAILQ_INSERT_TAIL(&hq->hq_q, hd, hd_link);
  hq->hq_size += r;
  return 0;
}


/**
 * Read one line, without the line terminator.
 *
 * Returns NULL if the connection fails or if the line is longer than
 * TCP_MAX_LINE_LENGTH. The caller is expected to close the connection.
 */
char *
tcp_read_line(int fd, htsbuf_queue_t *spill)
{
  htsbuf_data_t *hd;
  size_t pending;
  int len;
  char *buf;

  do {
    len = htsbuf_find(spill, 0xa);

    if(len == -1) {
      /* hq_size is not exact after a partial read, count the bytes */
      pending = 0;
      TAILQ_FOREACH(hd, &spill->hq_q, hd_link)
        pending += hd->hd_data_len - hd->hd_data_off;
      if(pending > TCP_MAX_LINE_LENGTH)
        return NULL;
      if(tcp_fill_htsbuf_from_fd(fd, spill) < 0)
        return NULL;
    }
  } while (len == -1);

  if(len > TCP_MAX_LINE_LENGTH)
    return NULL;

  buf = tvh_malloc(len+1);
  
  htsbuf_read(spill, buf, len);
  buf[len] = 0;
  while(len > 0 && buf[len - 1] < 32)
    buf[--len] = 0;
  htsbuf_drop(spill, 1); /* Drop the \n */
  return buf;
}



/**
 *
 */
int
tcp_read_data(int fd, char *buf, const size_t bufsize, htsbuf_queue_t *spill)
{
  int x, tot = htsbuf_read(spill, buf, bufsize);

  if(tot == bufsize)
    return 0;

  x = tcp_recv_all(fd, buf + tot, bufsize - tot);
  if(x != bufsize - tot)
    return -1;

  return 0;
}

/**
 *
 */
int
tcp_read(int fd, void *buf, size_t len)
{
  int x = tcp_recv_all(fd, buf, len);

  if(x == -1)
    return errno;
  if(x != len)
    return ECONNRESET;
  return 0;

}

/**
 *
 */
int
tcp_read_timeout(int fd, void *buf, size_t len, int timeout)
{
  int x, tot = 0;
  struct pollfd fds;

  assert(timeout > 0);

  if (tcp_tls_conn(fd)) {
    while (tot != len) {
      x = tls_conn_recv(tcp_tls_conn(fd), buf + tot, len - tot, timeout);
      if (x < 0)
        return errno;
      if (x == 0)
        return ECONNRESET;
      tot += x;
    }
    return 0;
  }

  fds.fd = fd;
  fds.events = POLLIN;
  fds.revents = 0;

  while(tot != len) {

    x = poll(&fds, 1, timeout);
    if(x == 0)
      return ETIMEDOUT;
    if(x == -1) {
      if (!tvheadend_is_running())
        return ECONNRESET;
      if (ERRNO_AGAIN(errno))
        continue;
      return errno;
    }

    x = recv(fd, buf + tot, len - tot, MSG_DONTWAIT);
    if(x == -1) {
      if(ERRNO_AGAIN(errno))
        continue;
      return errno;
    }

    if(x == 0)
      return ECONNRESET;

    tot += x;
  }

  return 0;

}

/**
 * send(MSG_DONTWAIT) that also works on TLS connections
 */
ssize_t
tcp_send_nb(int fd, const void *buf, size_t len, int more)
{
  tls_conn_t *tc = tcp_tls_conn(fd);

  if (tc)
    return tls_conn_send_nb(tc, buf, len);
  return send(fd, buf, len, MSG_DONTWAIT | (more ? MSG_MORE : 0));
}

/**
 * Send up to count bytes of infd from its current position. Plain
 * sockets use sendfile(), where available; TLS connections use kernel
 * TLS when active.
 */
ssize_t
tcp_sendfile(int fd, int infd, size_t count)
{
  tls_conn_t *tc = tcp_tls_conn(fd);

  if (tc)
    return tls_conn_sendfile(tc, infd, count);
#ifdef __linux__
  return sendfile(fd, infd, NULL, count);
#else
  errno = ENOSYS;
  return -1;
#endif
}

int
tcp_is_tls(int fd)
{
  return tcp_tls_conn(fd) != NULL;
}

/**
 * Close a connection socket, ending the TLS session first if any
 */
int
tcp_close(int fd)
{
  tls_conn_t *tc = fd >= 0 && fd < TCP_TLS_MAXFD ?
    __atomic_exchange_n(&tcp_tls_table[fd], NULL, __ATOMIC_ACQ_REL) : NULL;

  if (tc) {
    tls_conn_close(tc);
    tls_conn_destroy(tc);
  }
  return close(fd);
}

/**
 *
 */
int
tcp_socket_dead(int fd)
{
  int err = 0;
  socklen_t errlen = sizeof(err);
  tls_conn_t *tc = tcp_tls_conn(fd);

  /* a TLS peer ends with an alert record: peeking cannot see the FIN */
  if (tc)
    return tls_conn_dead(tc) ? -EIO : 0;

  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen))
    return -errno;
  if (err)
    return -err;
#ifdef PLATFORM_FREEBSD
  if (recv(fd, NULL, 0, MSG_PEEK | MSG_DONTWAIT) < 0)
    return -errno;
#else
  char c;
  if (recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0)
    return -EIO;
#endif
  return 0;
}

/**
 *
 */
char *
tcp_get_str_from_ip(const struct sockaddr_storage *sa, char *dst, size_t maxlen)
{
  if (sa == NULL || dst == NULL)
    return NULL;

  switch(sa->ss_family)
  {
    case AF_INET:
      inet_ntop(AF_INET, &(((struct sockaddr_in*)sa)->sin_addr), dst, maxlen);
      break;
    case AF_INET6:
      inet_ntop(AF_INET6, &(((struct sockaddr_in6*)sa)->sin6_addr), dst, maxlen);
      break;
    default:
      strlcpy(dst, "Unknown AF", maxlen);
      return NULL;
  }

  return dst;
}

/**
 * Write the address as the host part of a URL. An IPv4-mapped IPv6
 * address, as -6 gives for IPv4 clients, is written as plain IPv4.
 * Other IPv6 addresses go in brackets. maxlen should be at least
 * INET6_ADDRSTRLEN + 2.
 */
char *
tcp_get_url_host_from_ip(const struct sockaddr_storage *sa, char *dst, size_t maxlen)
{
  const struct in6_addr *in6;
  char buf[INET6_ADDRSTRLEN];

  if (sa == NULL || dst == NULL || sa->ss_family != AF_INET6)
    return tcp_get_str_from_ip(sa, dst, maxlen);

  in6 = &((const struct sockaddr_in6 *)sa)->sin6_addr;
  if (IN6_IS_ADDR_V4MAPPED(in6)) {
    inet_ntop(AF_INET, &in6->s6_addr[12], dst, maxlen);
  } else {
    inet_ntop(AF_INET6, in6, buf, sizeof(buf));
    snprintf(dst, maxlen, "[%s]", buf);
  }
  return dst;
}

/**
 *
 */
struct sockaddr_storage *
tcp_get_ip_from_str(const char *src, struct sockaddr_storage *sa)
{
  if (sa == NULL || src == NULL)
    return NULL;

  if (strstr(src, ":")) {
    sa->ss_family = AF_INET6;
    if (inet_pton(AF_INET6, src, &(((struct sockaddr_in6*)sa)->sin6_addr)) != 1)
      return NULL;
  } else if (strstr(src, ".")) {
    sa->ss_family = AF_INET;
    if (inet_pton(AF_INET, src, &(((struct sockaddr_in*)sa)->sin_addr)) != 1)
      return NULL;
  } else {
    return NULL;
  }

  return sa;
}

/**
 *
 */
static tvhpoll_t *tcp_server_poll;
static uint32_t tcp_server_launch_id;

typedef struct tcp_server {
  int serverfd;
  struct sockaddr_storage bound;
  tcp_server_ops_t ops;
  void *opaque;
  LIST_ENTRY(tcp_server) link;
} tcp_server_t;

typedef struct tcp_server_launch {
  pthread_t tid;
  uint32_t id;
  int fd;
  int streaming;
  tcp_server_ops_t ops;
  void *opaque;
  char *representative;
  void (*status) (void *opaque, htsmsg_t *m);
  struct sockaddr_storage peer;
  struct sockaddr_storage self;
  time_t started;
  LIST_ENTRY(tcp_server_launch) link;
  LIST_ENTRY(tcp_server_launch) alink;
  LIST_ENTRY(tcp_server_launch) jlink;
} tcp_server_launch_t;

static LIST_HEAD(, tcp_server) tcp_server_delete_list = { 0 };
static LIST_HEAD(, tcp_server_launch) tcp_server_launches = { 0 };
static LIST_HEAD(, tcp_server_launch) tcp_server_active = { 0 };
static LIST_HEAD(, tcp_server_launch) tcp_server_join = { 0 };

/**
 *
 */
uint32_t
tcp_connection_count(access_t *aa)
{
  tcp_server_launch_t *tsl;
  uint32_t used = 0;

  lock_assert(&global_lock);

  if (aa == NULL)
    return 0;

  LIST_FOREACH(tsl, &tcp_server_active, alink)
    if (!strcmp(aa->aa_representative ?: "", tsl->representative ?: ""))
      used++;
  return used;
}

/**
 *
 */
void *
tcp_connection_launch
  (int fd, int streaming, void (*status) (void *opaque, htsmsg_t *m), access_t *aa)
{
  tcp_server_launch_t *tsl, *res;
  uint32_t sused, used2;
  int64_t started = mclk();
  int c1, c2;

  lock_assert(&global_lock);

  assert(status);

  if (aa == NULL)
    return NULL;

try_again:
  res = NULL;
  sused = 0;
  LIST_FOREACH(tsl, &tcp_server_active, alink) {
    if (tsl->fd == fd) {
      /*
       * tcp_server_active is newest first, and the kernel reuses a
       * descriptor number only after its previous owner closed it.
       * The first entry with this fd is therefore the caller's own
       * connection. An older entry with the same fd belongs to a
       * connection that already closed its socket and is about to be
       * freed by tcp_server_loop(); it must not be returned.
       */
      if (res == NULL)
        res = tsl;
      else
        tvhwarn(LS_TCP, "ignoring stale connection entry for fd %d", fd);
      if (!aa->aa_conn_limit && !aa->aa_conn_limit_streaming)
        break;
      continue;
    }
    if (!strcmp(aa->aa_representative ?: "", tsl->representative ?: ""))
      if (tsl->streaming)
        sused++;
  }
  if (res == NULL)
    return NULL;

  /*
   * The limits count streaming connections (plus DVR), so only a launch
   * that is going to stream is checked. A non-streaming connection (e.g. an
   * HTSP control connection fetching EPG or metadata) is not refused; it
   * is checked again when it subscribes (htsp_read_loop relaunches with
   * streaming = 1).
   */
  if (streaming && (aa->aa_conn_limit || aa->aa_conn_limit_streaming)) {
    used2 = aa->aa_conn_limit ? dvr_usage_count(aa) : 0;
    /* the rule is: allow if one condition is OK */
    c1 = aa->aa_conn_limit ? sused + used2 >= aa->aa_conn_limit : -1;
    c2 = aa->aa_conn_limit_streaming ? sused >= aa->aa_conn_limit_streaming : -1;

    if (c1 && c2) {
      if (started + sec2mono(5) < mclk()) {
        tvherror(LS_TCP, "multiple connections are not allowed for user '%s' from '%s' "
                        "(limit %u, streaming limit %u, active streaming %u, DVR %u)",
                 aa->aa_username ?: "", aa->aa_representative ?: "",
                 aa->aa_conn_limit, aa->aa_conn_limit_streaming,
                 sused, used2);
        return NULL;
      }
      tvh_mutex_unlock(&global_lock);
      tvh_safe_usleep(250000);
      tvh_mutex_lock(&global_lock);
      if (!tcp_socket_dead(fd) && tvheadend_is_running())
        goto try_again;
      return NULL;
    }
  }

  res->representative = aa->aa_representative ? tvh_strdup(aa->aa_representative) : NULL;
  res->status = status;
  res->streaming = streaming;
  LIST_INSERT_HEAD(&tcp_server_launches, res, link);
  notify_reload("connections");
  return res;
}

/**
 *
 */
void
tcp_connection_land(void *tcp_id)
{
  tcp_server_launch_t *tsl = tcp_id;

  lock_assert(&global_lock);

  if (tsl == NULL)
    return;

  LIST_REMOVE(tsl, link);
  notify_reload("connections");

  free(tsl->representative);
  tsl->representative = NULL;
}

/**
 *
 */
void
tcp_connection_cancel(uint32_t id)
{
  tcp_server_launch_t *tsl;

  lock_assert(&global_lock);

  LIST_FOREACH(tsl, &tcp_server_active, alink)
    if (tsl->id == id) {
      if (tsl->ops.cancel)
        tsl->ops.cancel(tsl->opaque);
      break;
    }
}

/**
 *
 */
void
tcp_connection_cancel_all(void)
{
  tcp_server_launch_t *tsl;

  lock_assert(&global_lock);

  LIST_FOREACH(tsl, &tcp_server_active, alink)
    if (tsl->ops.cancel)
      tsl->ops.cancel(tsl->opaque);
}

/*
 *
 */
static void *
tcp_server_start(void *aux)
{
  tcp_server_launch_t *tsl = aux;
  struct timeval to;
  int val, ok;
  char c = 'J';

  val = 1;
  setsockopt(tsl->fd, SOL_SOCKET, SO_KEEPALIVE, &val, sizeof(val));
  
#ifdef TCP_KEEPIDLE
  val = 30;
  setsockopt(tsl->fd, IPPROTO_TCP, TCP_KEEPIDLE, &val, sizeof(val));
#endif

#ifdef TCP_KEEPINVL
  val = 15;
  setsockopt(tsl->fd, IPPROTO_TCP, TCP_KEEPINTVL, &val, sizeof(val));
#endif

#ifdef TCP_KEEPCNT
  val = 5;
  setsockopt(tsl->fd, IPPROTO_TCP, TCP_KEEPCNT, &val, sizeof(val));
#endif

  val = 1;
  setsockopt(tsl->fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val));

  to.tv_sec  = 30;
  to.tv_usec =  0;
  setsockopt(tsl->fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));

  /* The handshake runs before the global lock is taken */
  ok = !tsl->ops.tls || !tcp_tls_accept(tsl->fd, &tsl->peer);

  /* Start */
  time(&tsl->started);
  tvh_mutex_lock(&global_lock);
  tsl->id = ++tcp_server_launch_id;
  if (!tsl->id) tsl->id = ++tcp_server_launch_id;
  if (ok) {
    tsl->ops.start(tsl->fd, &tsl->opaque, &tsl->peer, &tsl->self);

    /* Stop */
    if (tsl->ops.stop) tsl->ops.stop(tsl->opaque);
  } else {
    close(tsl->fd);
    tsl->fd = -1;
  }
  LIST_REMOVE(tsl, alink);
  LIST_INSERT_HEAD(&tcp_server_join, tsl, jlink);
  tvh_mutex_unlock(&global_lock);
  if (atomic_get(&tcp_server_running))
    tvh_write(tcp_server_pipe.wr, &c, 1);
  return NULL;
}


/**
 *
 */
static void *
tcp_server_loop(void *aux)
{
  int r;
  tvhpoll_event_t ev;
  tcp_server_t *ts;
  tcp_server_launch_t *tsl;
  socklen_t slen;
  char c;

  while(atomic_get(&tcp_server_running)) {
    r = tvhpoll_wait(tcp_server_poll, &ev, 1, -1);
    if(r < 0) {
      if (ERRNO_AGAIN(errno))
        continue;
      tvherror(LS_TCP, "tcp_server_loop: tvhpoll_wait: %s", strerror(errno));
      continue;
    }

    if (r == 0) continue;

    if (ev.ptr == &tcp_server_pipe) {
      r = read(tcp_server_pipe.rd, &c, 1);
      if (r > 0) {
next:
        tvh_mutex_lock(&global_lock);
        while ((tsl = LIST_FIRST(&tcp_server_join)) != NULL) {
          LIST_REMOVE(tsl, jlink);
          tvh_mutex_unlock(&global_lock);
          pthread_join(tsl->tid, NULL);
          free(tsl);
          goto next;
        }
        while ((ts = LIST_FIRST(&tcp_server_delete_list)) != NULL) {
          LIST_REMOVE(ts, link);
          free(ts);
        }
        tvh_mutex_unlock(&global_lock);
      }
      continue;
    }

    ts = ev.ptr;

    if(ev.events & TVHPOLL_HUP) {
      close(ts->serverfd);
      free(ts);
      continue;
    } 

    if(ev.events & TVHPOLL_IN) {
      tsl = tvh_malloc(sizeof(tcp_server_launch_t));
      tsl->ops            = ts->ops;
      tsl->opaque         = ts->opaque;
      tsl->status         = NULL;
      tsl->representative = NULL;
      slen = sizeof(struct sockaddr_storage);

      tsl->fd = accept(ts->serverfd, 
                       (struct sockaddr *)&tsl->peer, &slen);
      if(tsl->fd == -1) {
     	perror("accept");
     	free(tsl);
     	sleep(1);
     	continue;
      }

      slen = sizeof(struct sockaddr_storage);
      if(getsockname(tsl->fd, (struct sockaddr *)&tsl->self, &slen)) {
        close(tsl->fd);
        free(tsl);
        continue;
      }

      tvh_mutex_lock(&global_lock);
      LIST_INSERT_HEAD(&tcp_server_active, tsl, alink);
      tvh_mutex_unlock(&global_lock);
      tvh_thread_create(&tsl->tid, NULL, tcp_server_start, tsl, "tcp-start");
    }
  }
  tvhtrace(LS_TCP, "server thread finished");
  return NULL;
}



/**
 *
 */
static int
tcp_server_listen(const struct addrinfo *ai, const char *bindaddr, int port)
{
  const char *addr = bindaddr != NULL ? bindaddr : "*";
  int fd;
  int one = 1;
  int zero = 0;

  fd = tvh_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
  if(fd == -1) {
    tvherror(LS_TCP, "socket: %s:%i: %s", addr, port, strerror(errno));
    return -1;
  }

  if(ai->ai_family == AF_INET6)
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(int));

  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(int));

  if(bind(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
    tvherror(LS_TCP, "bind: %s:%i: %s", addr, port, strerror(errno));
    close(fd);
    return -1;
  }

  if(listen(fd, 511) != 0) {
    tvherror(LS_TCP, "listen: %s:%i: %s", addr, port, strerror(errno));
    close(fd);
    return -1;
  }

  return fd;
}

/**
 *
 */
#if ENABLE_LIBSYSTEMD_DAEMON
static void *tcp_server_create_new
#else
void *tcp_server_create
#endif
  (int subsystem, const char *name, const char *bindaddr,
   int port, tcp_server_ops_t *ops, void *opaque)
{
  int fd, x;
  tcp_server_t *ts;
  struct addrinfo hints, *res, *ressave, *use = NULL;
  struct sockaddr_storage bound;
  char port_buf[6], buf[50];

  snprintf(port_buf, 6, "%d", port);

  memset(&hints, 0, sizeof(struct addrinfo));
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  if (bindaddr != NULL)
      hints.ai_flags |= AI_NUMERICHOST;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  x = getaddrinfo(bindaddr, port_buf, &hints, &res);

  if(x != 0) {
    tvherror(LS_TCP, "getaddrinfo: %s: %s", bindaddr != NULL ? bindaddr : "*",
             x == EAI_SYSTEM ? strerror(errno) : gai_strerror(x));
    return NULL;
  }

  ressave = res;
  while(res) {
    if(res->ai_family == tcp_preferred_address_family) {
      use = res;
      break;
    } else if(use == NULL) {
      use = res;
    }
    res = res->ai_next;
  }

  if(use == NULL) {
    tvherror(LS_TCP, "getaddrinfo: %s: no address", bindaddr != NULL ? bindaddr : "*");
    freeaddrinfo(ressave);
    return NULL;
  }

  fd = tcp_server_listen(use, bindaddr, port);

  /* The dual-stack socket on [::] can fail while 0.0.0.0 is still free,
   * for example when the port is taken on IPv6 only */
  if(fd == -1 && use->ai_family == AF_INET6) {
    for(res = ressave; res != NULL; res = res->ai_next)
      if(res->ai_family == AF_INET) {
        use = res;
        fd = tcp_server_listen(use, bindaddr, port);
        break;
      }
  }

  if(fd == -1) {
    freeaddrinfo(ressave);
    return NULL;
  }

  assert(use->ai_addrlen <= sizeof(bound));
  memset(&bound, 0, sizeof(bound));
  memcpy(&bound, use->ai_addr, use->ai_addrlen);
  freeaddrinfo(ressave);

  ts = tvh_malloc(sizeof(tcp_server_t));
  ts->serverfd = fd;
  ts->bound  = bound;
  ts->ops    = *ops;
  ts->opaque = opaque;

  tcp_get_str_from_ip(&bound, buf, sizeof(buf));
  tvhinfo(subsystem, "Starting %s server %s:%d", name, buf, htons(IP_PORT(bound)));

  return ts;
}

#if ENABLE_LIBSYSTEMD_DAEMON
/**
 *
 */
void *
tcp_server_create
  (int subsystem, const char *name, const char *bindaddr,
   int port, tcp_server_ops_t *ops, void *opaque)
{
  int sd_fds_num, i, fd;
  struct sockaddr_storage bound;
  tcp_server_t *ts;
  struct in_addr addr4;
  struct in6_addr addr6;
  char buf[50];
  int found = 0;

  sd_fds_num = sd_listen_fds(0);
  inet_pton(AF_INET, bindaddr ?: "0.0.0.0", &addr4);
  inet_pton(AF_INET6, bindaddr ?: "::", &addr6);

  for (i = 0; i < sd_fds_num && !found; i++) {
    struct sockaddr_in *s_addr4;
    struct sockaddr_in6 *s_addr6;
    socklen_t s_len;

    /* Check which of the systemd-managed descriptors
     * corresponds to the requested server (if any) */
    fd = SD_LISTEN_FDS_START + i;
    memset(&bound, 0, sizeof(bound));
    s_len = sizeof(bound);
    if (getsockname(fd, (struct sockaddr *) &bound, &s_len) != 0) {
      tvherror(LS_TCP, "getsockname failed: %s", strerror(errno));
      continue;
    }
    switch (bound.ss_family) {
      case AF_INET:
        s_addr4 = (struct sockaddr_in *) &bound;
        if (addr4.s_addr == s_addr4->sin_addr.s_addr
            && htons(port) == s_addr4->sin_port)
          found = 1;
        break;
      case AF_INET6:
        s_addr6 = (struct sockaddr_in6 *) &bound;
        if (memcmp(addr6.s6_addr, s_addr6->sin6_addr.s6_addr, 16) == 0
            && htons(port) == s_addr6->sin6_port)
          found = 1;
        break;
      default:
        break;
    }
  }

  if (found) {
    /* use the systemd provided socket */
    ts = tvh_malloc(sizeof(tcp_server_t));
    ts->serverfd = fd;
    ts->bound  = bound;
    ts->ops    = *ops;
    ts->opaque = opaque;
    tcp_get_str_from_ip(&bound, buf, sizeof(buf));
    tvhinfo(subsystem, "Starting %s server %s:%d (systemd)", name, buf, htons(IP_PORT(bound)));
  } else {
    /* no systemd-managed socket found, create a new one */
    tvhinfo(LS_TCP, "No systemd socket: creating a new one");
    ts = tcp_server_create_new(subsystem, name, bindaddr, port, ops, opaque);
  }

  return ts;
}
#endif

/**
 *
 */
void tcp_server_register(void *server)
{
  tcp_server_t *ts = server;

  if (ts == NULL)
    return;

  tvhpoll_add1(tcp_server_poll, ts->serverfd, TVHPOLL_IN, ts);
}

/**
 *
 */
void
tcp_server_delete(void *server)
{
  tcp_server_t *ts = server;
  char c = 'D';

  if (server == NULL)
    return;

  tvhpoll_rem1(tcp_server_poll, ts->serverfd);
  close(ts->serverfd);
  ts->serverfd = -1;
  LIST_INSERT_HEAD(&tcp_server_delete_list, ts, link);
  tvh_write(tcp_server_pipe.wr, &c, 1);
}

/**
 *
 */
int
tcp_default_ip_addr ( struct sockaddr_storage *deflt, int family )
{

  struct sockaddr_storage ss;
  socklen_t ss_len;
  int sock;

  memset(&ss, 0, sizeof(ss));
  ss.ss_family = family == PF_UNSPEC ? tcp_preferred_address_family : family;
  if (inet_pton(ss.ss_family,
                ss.ss_family == AF_INET ?
                  /* Google name servers */
                  "8.8.8.8" : "2001:4860:4860::8888",
                IP_IN_ADDR(ss)) <= 0)
    return -1;

  IP_PORT_SET(ss, htons(53));

  sock = tvh_socket(ss.ss_family, SOCK_STREAM, 0);
  if (sock < 0)
    return -1;

  if (connect(sock, (struct sockaddr *)&ss, IP_IN_ADDRLEN(ss)) < 0) {
    close(sock);
    return -1;
  }

  ss_len = sizeof(ss);
  if (getsockname(sock, (struct sockaddr *)&ss, &ss_len) < 0) {
    close(sock);
    return -1;
  }

  if (ss.ss_family == AF_INET)
    IP_AS_V4(&ss, port) = 0;
  else
    IP_AS_V6(&ss, port) = 0;

  memset(deflt, 0, sizeof(*deflt));
  memcpy(deflt, &ss, ss_len);

  close(sock);
  return 0;
}

/**
 *
 */
int
tcp_server_bound ( void *server, struct sockaddr_storage *bound, int family )
{
  tcp_server_t *ts = server;
  int i, len, port;
  uint8_t *ptr;

  if (server == NULL) {
    memset(bound, 0, sizeof(*bound));
    return 0;
  }

  len = IP_IN_ADDRLEN(ts->bound);
  ptr = (uint8_t *)IP_IN_ADDR(ts->bound);
  for (i = 0; i < len; i++)
    if (ptr[0])
      break;
  if (i < len) {
    *bound = ts->bound;
    return 0;
  }
  port = IP_PORT(ts->bound);

  /* no bind address was set, try to find one */
  if (tcp_default_ip_addr(bound, family) < 0)
    return -1;
  if (bound->ss_family == AF_INET)
    IP_AS_V4(bound, port) = port;
  else
    IP_AS_V6(bound, port) = port;
  return 0;
}

/**
 *
 */
int
tcp_server_onall ( void *server )
{
  tcp_server_t *ts = server;
  int i, len;
  uint8_t *ptr;

  if (server == NULL) return 0;

  len = IP_IN_ADDRLEN(ts->bound);
  ptr = (uint8_t *)IP_IN_ADDR(ts->bound);
  for (i = 0; i < len; i++)
    if (ptr[0])
      break;
  return i >= len;
}

/*
 * Connections status
 */
htsmsg_t *
tcp_server_connections ( void )
{
  tcp_server_launch_t *tsl;
  lock_assert(&global_lock);
  htsmsg_t *l, *e, *m;
  char buf[128];
  int c = 0;
  
  /* Build list */
  l = htsmsg_create_list();
  LIST_FOREACH(tsl, &tcp_server_launches, link) {
    if (!tsl->status) continue;
    c++;
    e = htsmsg_create_map();
    htsmsg_add_u32(e, "id", tsl->id);
    tcp_get_str_from_ip(&tsl->self, buf, sizeof(buf));
    htsmsg_add_str(e, "server", buf);
    htsmsg_add_u32(e, "server_port", ntohs(IP_PORT(tsl->self)));
    tcp_get_str_from_ip(&tsl->peer, buf, sizeof(buf));
    htsmsg_add_str(e, "peer", buf);
    htsmsg_add_u32(e, "peer_port", ntohs(IP_PORT(tsl->peer)));
    htsmsg_add_s64(e, "started", tsl->started);
    htsmsg_add_u32(e, "streaming", tsl->streaming);
    tsl->status(tsl->opaque, e);
    htsmsg_add_msg(l, NULL, e);
  }

  /* Output */
  m = htsmsg_create_map();
  htsmsg_add_msg(m, "entries", l);
  htsmsg_add_u32(m, "totalCount", c);
  return m;
}

/*
 * Connections count
 */
int
tcp_server_connections_count ( void )
{
  tcp_server_launch_t *tsl;
  int c = 0;
  
  /* Count connections */
  LIST_FOREACH(tsl, &tcp_server_launches, link) {
    if (!tsl->status) continue;
    c++;
  }

  return c;
}
/**
 *
 */
pthread_t tcp_server_tid;

void
tcp_server_preinit(int opt_ipv6)
{
  int fd;

  if (!opt_ipv6)
    return;

  /* A kernel without IPv6 (ipv6.disable=1) cannot open the dual-stack
   * listening sockets, so stay on IPv4 instead of listening on nothing.
   * This only checks the socket family. Binding is left to the servers,
   * and tcp_server_create() logs any socket or bind error. */
  fd = tvh_socket(AF_INET6, SOCK_STREAM, 0);
  if (fd < 0) {
    tvhwarn(LS_TCP, "IPv6 is not available (%s), listening on IPv4 only",
            strerror(errno));
    return;
  }
  close(fd);
  tcp_preferred_address_family = AF_INET6;
}

void
tcp_server_init(void)
{
  tvh_pipe(O_NONBLOCK, &tcp_server_pipe);
  tcp_server_poll = tvhpoll_create(10);

  tvhpoll_add1(tcp_server_poll, tcp_server_pipe.rd, TVHPOLL_IN, &tcp_server_pipe);

  atomic_set(&tcp_server_running, 1);
  tvh_thread_create(&tcp_server_tid, NULL, tcp_server_loop, NULL, "tcp-loop");
}

void
tcp_server_done(void)
{
  tcp_server_t *ts;
  tcp_server_launch_t *tsl;  
  char c = 'E';
  int64_t t;

  atomic_set(&tcp_server_running, 0);
  tvh_write(tcp_server_pipe.wr, &c, 1);

  tvh_mutex_lock(&global_lock);
  LIST_FOREACH(tsl, &tcp_server_active, alink) {
    if (tsl->ops.cancel)
      tsl->ops.cancel(tsl->opaque);
    if (tsl->fd >= 0)
      shutdown(tsl->fd, SHUT_RDWR);
    tvh_thread_kill(tsl->tid, SIGTERM);
  }
  tvh_mutex_unlock(&global_lock);

  pthread_join(tcp_server_tid, NULL);
  tvh_pipe_close(&tcp_server_pipe);
  tvhpoll_destroy(tcp_server_poll);
  
  tvh_mutex_lock(&global_lock);
  t = mclk();
  while (LIST_FIRST(&tcp_server_active) != NULL) {
    if (t + sec2mono(5) < mclk())
      tvhtrace(LS_TCP, "tcp server %p active too long", LIST_FIRST(&tcp_server_active));
    tvh_mutex_unlock(&global_lock);
    tvh_safe_usleep(20000);
    tvh_mutex_lock(&global_lock);
  }
  while ((tsl = LIST_FIRST(&tcp_server_join)) != NULL) {
    LIST_REMOVE(tsl, jlink);
    tvh_mutex_unlock(&global_lock);
    pthread_join(tsl->tid, NULL);
    free(tsl);
    tvh_mutex_lock(&global_lock);
  }
  while ((ts = LIST_FIRST(&tcp_server_delete_list)) != NULL) {
    LIST_REMOVE(ts, link);
    free(ts);
  }
  tvh_mutex_unlock(&global_lock);
}
