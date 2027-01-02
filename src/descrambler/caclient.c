/*
 *  Tvheadend - conditional access key client superclass
 *  Copyright (C) 2014 Jaroslav Kysela <perex@perex.cz>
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
#include "access.h"
#include "settings.h"
#include "caclient.h"
#include "dvbcam.h"
#include "descrambler.h"
#include "input.h"

const idclass_t *caclient_classes[] = {
#if ENABLE_LINUXDVB_CA
  &caclient_dvbcam_class,
#endif
#if ENABLE_CWC
  &caclient_cwc_class,
#endif
#if ENABLE_CCCAM
  &caclient_cccam_class,
#endif
#if ENABLE_CAPMT
  &caclient_capmt_class,
#endif
#if ENABLE_CONSTCW
  &caclient_ccw_csa_cbc_class,
  &caclient_ccw_des_ncb_class,
  &caclient_ccw_aes_ecb_class,
  &caclient_ccw_aes128_ecb_class,
#endif
  NULL
};

struct caclient_entry_queue caclients;
static tvh_mutex_t caclients_mutex;
static tvh_mutex_t caclients_td_mutex;

static const idclass_t *
caclient_class_find(const char *name)
{
  const idclass_t **r;
  for (r = caclient_classes; *r; r++) {
    if (strcmp((*r)->ic_class, name) == 0)
      return *r;
  }
  return NULL;
}

static void
caclient_reindex(void)
{
  caclient_t *cac;
  int i = 1;

  TAILQ_FOREACH(cac, &caclients, cac_link)
    cac->cac_save = 0;
  TAILQ_FOREACH(cac, &caclients, cac_link) {
    if (cac->cac_index != i) {
      cac->cac_index = i;
      cac->cac_save = 1;
    }
    i++;
  }
  TAILQ_FOREACH(cac, &caclients, cac_link)
    if (cac->cac_save) {
      cac->cac_save = 0;
      idnode_changed((idnode_t *)cac);
    }
}

static int
cac_cmp(caclient_t *a, caclient_t *b)
{
  return a->cac_index - b->cac_index;
}

caclient_t *
caclient_create
  (const char *uuid, htsmsg_t *conf, int save)
{
  caclient_t *cac = NULL;
  const idclass_t *c = NULL;
  const char *s;

  lock_assert(&global_lock);

  if ((s = htsmsg_get_str(conf, "class")) != NULL)
    c = caclient_class_find(s);
  if (c == NULL) {
    tvherror(LS_CACLIENT, "unknown class %s!", s);
    return NULL;
  }
#if ENABLE_LINUXDVB_CA
  if (c == &caclient_dvbcam_class)
    cac = dvbcam_create();
#endif
#if ENABLE_CWC
  if (c == &caclient_cwc_class)
    cac = cwc_create();
#endif
#if ENABLE_CCCAM
  if (c == &caclient_cccam_class)
    cac = cccam_create();
#endif
#if ENABLE_CAPMT
  if (c == &caclient_capmt_class)
    cac = capmt_create();
#endif
#if ENABLE_CONSTCW
  if (c == &caclient_ccw_csa_cbc_class ||
      c == &caclient_ccw_des_ncb_class ||
      c == &caclient_ccw_aes_ecb_class ||
      c == &caclient_ccw_aes128_ecb_class)
    cac = constcw_create();
#endif
  if (cac == NULL) {
    tvherror(LS_CACLIENT, "CA Client class %s is not available!", s);
    return NULL;
  }
  if (idnode_insert(&cac->cac_id, uuid, c, 0)) {
    if (uuid)
      tvherror(LS_CACLIENT, "invalid uuid '%s'", uuid);
    free(cac);
    return NULL;
  }
  if (conf)
    idnode_load(&cac->cac_id, conf);
  tvh_mutex_lock(&caclients_mutex);
  if (cac->cac_index) {
    TAILQ_INSERT_SORTED(&caclients, cac, cac_link, cac_cmp);
  } else {
    TAILQ_INSERT_TAIL(&caclients, cac, cac_link);
    caclient_reindex();
  }
  tvh_mutex_unlock(&caclients_mutex);
  if (save)
    idnode_changed((idnode_t *)cac);
  cac->cac_conf_changed(cac);
  return cac;
}

/*
 * Parallel services limit
 *
 * The descramblers created by a client in its cac_start() callback are
 * tracked in cac_descramblers, so the number of services a client is
 * descrambling can be compared with the configured limit.
 */
static int
caclient_service_same(service_t *a, service_t *b)
{
  mpegts_service_t *ma, *mb;

  if (a == b)
    return 1;
  if (a == NULL || b == NULL)
    return 0;
  if (!idnode_is_instance(&a->s_id, &mpegts_service_class) ||
      !idnode_is_instance(&b->s_id, &mpegts_service_class))
    return 0;
  /* the same broadcast service received through another mux / network */
  ma = (mpegts_service_t *)a;
  mb = (mpegts_service_t *)b;
  if (ma->s_dvb_mux == NULL || mb->s_dvb_mux == NULL)
    return 0;
  if (ma->s_dvb_mux->mm_onid == MPEGTS_ONID_NONE ||
      ma->s_dvb_mux->mm_tsid == MPEGTS_TSID_NONE)
    return 0;
  return ma->s_components.set_service_id == mb->s_components.set_service_id &&
         ma->s_dvb_mux->mm_onid == mb->s_dvb_mux->mm_onid &&
         ma->s_dvb_mux->mm_tsid == mb->s_dvb_mux->mm_tsid;
}

static int
caclient_same_server(caclient_t *a, caclient_t *b)
{
  const char *sa, *sb;

  if (a == b)
    return 1;
  if (a->cac_server == NULL || b->cac_server == NULL)
    return 0;
  sa = a->cac_server(a);
  sb = b->cac_server(b);
  return sa && sb && strcasecmp(sa, sb) == 0;
}

/*
 * Seconds a just started service counts against the limits before its
 * input delivers packets. Services which never get input (no lock, dead
 * transponder) stop counting after it, so they cannot block others.
 */
#define CACLIENT_START_GRACE 10

/*
 * A service counts against the limits only while its input delivers
 * packets for it, or within the grace time after its start unless its
 * input already failed (so that services starting at the same moment
 * cannot all pass the limit).
 */
static int
caclient_service_counts(service_t *t)
{
  int st = t->s_streaming_status;

  if (st & TSS_INPUT_SERVICE)
    return 1;
  if (st & TSS_ERRORS)          /* no input, timeout, tuning failed */
    return 0;
  return mclk() - t->s_start_time < sec2mono(CACLIENT_START_GRACE);
}

/*
 * An idle cclient descrambler (another one has the key) sends no more
 * requests, so it does not count against a limit. Other clients keep an
 * idle service registered at their server. td_keystate is read without
 * the service lock on purpose: the decision is advisory anyway.
 */
static int
caclient_td_counts(th_descrambler_t *td)
{
  if (td->td_keystate == DS_IDLE && td->td_ecm_idle)
    return 0;
  return caclient_service_counts(td->td_service);
}

/*
 * Number of different services descrambled by the client (server = 0) or
 * by all clients of its server (server = 1). Called with caclients_mutex
 * and caclients_td_mutex held. *found is set when t is among them.
 */
static int
caclient_services_count(caclient_t *cac, service_t *t, int server, int *found)
{
  caclient_t *c, *p;
  th_descrambler_t *td, *td2;
  int count = 0, first;

  TAILQ_FOREACH(c, &caclients, cac_link) {
    if (c != cac && !(server && caclient_same_server(cac, c)))
      continue;
    LIST_FOREACH(td, &c->cac_descramblers, td_caclient_link) {
      if (!caclient_td_counts(td)) {
        /* an idle one stands only for itself, not for t via another mux */
        if (td->td_service == t)
          *found = 1;
        continue;
      }
      if (caclient_service_same(td->td_service, t))
        *found = 1;
      /* a service counts only at its first counting descrambler */
      first = 1;
      TAILQ_FOREACH(p, &caclients, cac_link) {
        if (p != cac && !(server && caclient_same_server(cac, p)))
          continue;
        LIST_FOREACH(td2, &p->cac_descramblers, td_caclient_link) {
          if (td2 == td)
            break;
          if (caclient_service_same(td2->td_service, td->td_service) &&
              caclient_td_counts(td2)) {
            first = 0;
            break;
          }
        }
        if (td2 || !first)
          break;
      }
      count += first;
    }
  }
  return count;
}

/*
 * Return 1 when the limit is reached and t is not yet counted, so the
 * same service may always be (re)started.
 */
static int
caclient_limit_reached(caclient_t *cac, service_t *t, int server, int max)
{
  int found = 0, count;

  if (max <= 0)
    return 0;
  tvh_mutex_lock(&caclients_td_mutex);
  count = caclient_services_count(cac, t, server, &found);
  tvh_mutex_unlock(&caclients_td_mutex);
  return !found && count >= max;
}

/*
 * The smallest non-zero server limit of the clients of the same server.
 */
static int
caclient_server_limit(caclient_t *cac)
{
  caclient_t *c;
  int max = 0;

  TAILQ_FOREACH(c, &caclients, cac_link)
    if (caclient_same_server(cac, c) && c->cac_server_max_services > 0 &&
        (max == 0 || c->cac_server_max_services < max))
      max = c->cac_server_max_services;
  return max;
}

/*
 * Take over the descramblers which the client added to the service
 * in front of the previous list head.
 */
static void
caclient_descramblers_claim(caclient_t *cac, service_t *t, th_descrambler_t *head)
{
  th_descrambler_t *td;

  tvh_mutex_lock(&caclients_td_mutex);
  LIST_FOREACH(td, &t->s_descramblers, td_service_link) {
    if (td == head)
      break;
    if (td->td_caclient)
      continue;
    td->td_caclient = cac;
    LIST_INSERT_HEAD(&cac->cac_descramblers, td, td_caclient_link);
  }
  tvh_mutex_unlock(&caclients_td_mutex);
}

static void
caclient_descramblers_release(caclient_t *cac)
{
  th_descrambler_t *td;

  tvh_mutex_lock(&caclients_td_mutex);
  while ((td = LIST_FIRST(&cac->cac_descramblers)) != NULL) {
    LIST_REMOVE(td, td_caclient_link);
    td->td_caclient = NULL;
  }
  tvh_mutex_unlock(&caclients_td_mutex);
}

/*
 * Called by the clients before a descrambler is removed from the service.
 */
void
caclient_descrambler_unlink(th_descrambler_t *td)
{
  tvh_mutex_lock(&caclients_td_mutex);
  if (td->td_caclient) {
    LIST_REMOVE(td, td_caclient_link);
    td->td_caclient = NULL;
  }
  tvh_mutex_unlock(&caclients_td_mutex);
}

static void
caclient_delete(caclient_t *cac, int delconf)
{
  char ubuf[UUID_HEX_SIZE];

  idnode_save_check(&cac->cac_id, delconf);
  cac->cac_enabled = 0;
  cac->cac_conf_changed(cac);
  if (delconf)
    hts_settings_remove("caclient/%s", idnode_uuid_as_str(&cac->cac_id, ubuf));
  tvh_mutex_lock(&caclients_mutex);
  TAILQ_REMOVE(&caclients, cac, cac_link);
  tvh_mutex_unlock(&caclients_mutex);
  idnode_unlink(&cac->cac_id);
  if (cac->cac_free)
    cac->cac_free(cac);
  caclient_descramblers_release(cac);
  free(cac->cac_name);
  free(cac->cac_comment);
  free(cac);
}

static void
caclient_class_changed ( idnode_t *in )
{
  caclient_t *cac = (caclient_t *)in;
  cac->cac_conf_changed(cac);
}

static htsmsg_t *
caclient_class_save ( idnode_t *in, char *filename, size_t fsize )
{
  char ubuf[UUID_HEX_SIZE];
  htsmsg_t *c = htsmsg_create_map();
  idnode_save(in, c);
  if (filename)
    snprintf(filename, fsize, "caclient/%s", idnode_uuid_as_str(in, ubuf));
  return c;
}

static void
caclient_class_get_title
  ( idnode_t *in, const char *lang, char *dst, size_t dstsize )
{
  caclient_t *cac = (caclient_t *)in;
  if (cac->cac_name && cac->cac_name[0]) {
    snprintf(dst, dstsize, "%s", cac->cac_name);
  } else {
    snprintf(dst, dstsize,
             tvh_gettext_lang(lang, N_("CA client %i")), cac->cac_index);
  }
}

static void
caclient_class_delete(idnode_t *self)
{
  caclient_t *cac = (caclient_t *)self;
  caclient_delete(cac, 1);
}

static void
caclient_class_moveup(idnode_t *self)
{
  caclient_t *cac = (caclient_t *)self;
  caclient_t *prev = TAILQ_PREV(cac, caclient_entry_queue, cac_link);
  if (prev) {
    TAILQ_REMOVE(&caclients, cac, cac_link);
    TAILQ_INSERT_BEFORE(prev, cac, cac_link);
    caclient_reindex();
  }
}

static void
caclient_class_movedown(idnode_t *self)
{
  caclient_t *cac = (caclient_t *)self;
  caclient_t *next = TAILQ_NEXT(cac, cac_link);
  if (next) {
    TAILQ_REMOVE(&caclients, cac, cac_link);
    TAILQ_INSERT_AFTER(&caclients, next, cac, cac_link);
    caclient_reindex();
  }
}

static const void *
caclient_class_class_get(void *o)
{
  caclient_t *cac = o;
  static const char *ret;
  ret = cac->cac_id.in_class->ic_class;
  return &ret;
}

static int
caclient_class_class_set(void *o, const void *v)
{
  /* just ignore, create fcn does the right job */
  return 0;
}

static const void *
caclient_class_status_get(void *o)
{
  caclient_t *cac = o;
  prop_ptr = caclient_get_status(cac);
  return &prop_ptr;
}

CLASS_DOC(caclient)

const idclass_t caclient_class =
{
  .ic_class      = "caclient",
  .ic_perm_def   = ACCESS_ADMIN,
  .ic_caption    = N_("Conditional Access Client"),
  .ic_changed    = caclient_class_changed,
  .ic_save       = caclient_class_save,
  .ic_event      = "caclient",
  .ic_doc        = tvh_doc_caclient_class,
  .ic_get_title  = caclient_class_get_title,
  .ic_delete     = caclient_class_delete,
  .ic_moveup     = caclient_class_moveup,
  .ic_movedown   = caclient_class_movedown,
  .ic_groups     = (const property_group_t[]) {
    {
      .name   = N_("General Settings"),
      .number = 1,
    },
    {}
  },
  .ic_properties = (const property_t[]){
    {
      .type     = PT_STR,
      .id       = "class",
      .name     = N_("Class"),
      .opts     = PO_RDONLY | PO_HIDDEN | PO_NOUI,
      .get      = caclient_class_class_get,
      .set      = caclient_class_class_set,
      .group    = 1,
    },
    {
      .type     = PT_INT,
      .id       = "index",
      .name     = N_("Index"),
      .opts     = PO_RDONLY | PO_HIDDEN | PO_NOUI,
      .off      = offsetof(caclient_t, cac_index),
      .group    = 1,
    },
    {
      .type     = PT_BOOL,
      .id       = "enabled",
      .name     = N_("Enabled"),
      .desc     = N_("Enable/Disable CA client."),
      .off      = offsetof(caclient_t, cac_enabled),
      .group    = 1,
    },
    {
      .type     = PT_STR,
      .id       = "name",
      .name     = N_("Client name"),
      .desc     = N_("Name of the client."),
      .off      = offsetof(caclient_t, cac_name),
      .notify   = idnode_notify_title_changed_lang,
      .group    = 1,
    },
    {
      .type     = PT_INT,
      .id       = "max_services",
      .name     = N_("Parallel services limit"),
      .desc     = N_("Maximum number of different services this client "
                     "descrambles at the same time. When the limit is "
                     "reached, further services are left to the next "
                     "enabled clients in the list. The same service "
                     "counts only once. 0 = unlimited."),
      .off      = offsetof(caclient_t, cac_max_services),
      .opts     = PO_ADVANCED,
      .def.i    = 0,
      .group    = 1,
    },
    {
      .type     = PT_STR,
      .id       = "comment",
      .name     = N_("Comment"),
      .desc     = N_("Free-form text field, enter whatever you like."),
      .off      = offsetof(caclient_t, cac_comment),
      .group    = 1,
    },
    {
      .type     = PT_STR,
      .id       = "status",
      .name     = N_("Status"),
      .get      = caclient_class_status_get,
      .opts     = PO_RDONLY | PO_HIDDEN | PO_NOSAVE | PO_NOUI,
      .group    = 1,
    },
    { }
  }
};

void
caclient_start ( struct service *t )
{
  caclient_t *cac;
  th_descrambler_t *head;
  int smax;

  tvh_mutex_lock(&caclients_mutex);
  TAILQ_FOREACH(cac, &caclients, cac_link) {
    if (!cac->cac_enabled)
      continue;
    if (caclient_limit_reached(cac, t, 0, cac->cac_max_services)) {
      tvhinfo(LS_CACLIENT, "%s: parallel services limit (%d) reached, "
                           "not used for service \"%s\"",
              cac->cac_name ?: "", cac->cac_max_services, t->s_nicename);
      continue;
    }
    smax = caclient_server_limit(cac);
    if (caclient_limit_reached(cac, t, 1, smax)) {
      tvhinfo(LS_CACLIENT, "%s: server parallel services limit (%d) "
                           "reached, not used for service \"%s\"",
              cac->cac_name ?: "", smax, t->s_nicename);
      continue;
    }
    head = LIST_FIRST(&t->s_descramblers);
    cac->cac_start(cac, t);
    caclient_descramblers_claim(cac, t, head);
  }
  tvh_mutex_unlock(&caclients_mutex);
#if ENABLE_TSDEBUG
  tsdebugcw_service_start(t);
#endif
}

void
caclient_cat_update
  ( struct mpegts_mux *mux, const uint8_t *data, int len )
{
  caclient_t *cac;

  lock_assert(&global_lock);

  tvh_mutex_lock(&caclients_mutex);
  TAILQ_FOREACH(cac, &caclients, cac_link)
    if (cac->cac_cat_update && cac->cac_enabled)
      cac->cac_cat_update(cac, mux, data, len);
  tvh_mutex_unlock(&caclients_mutex);
}

void
caclient_caid_update
  ( struct mpegts_mux *mux, uint16_t caid, uint32_t provid, uint16_t pid, int valid )
{
  caclient_t *cac;

  lock_assert(&global_lock);

  tvh_mutex_lock(&caclients_mutex);
  TAILQ_FOREACH(cac, &caclients, cac_link)
    if (cac->cac_caid_update && cac->cac_enabled)
      cac->cac_caid_update(cac, mux, caid, provid, pid, valid);
  tvh_mutex_unlock(&caclients_mutex);
}

void
caclient_set_status(caclient_t *cac, caclient_status_t status)
{
  if (atomic_exchange(&cac->cac_status, status) != status)
    idnode_lnotify_changed(&cac->cac_id);
}

const char *
caclient_get_status(caclient_t *cac)
{
  switch (cac->cac_status) {
  case CACLIENT_STATUS_NONE:         return "caclientNone";
  case CACLIENT_STATUS_READY:        return "caclientReady";
  case CACLIENT_STATUS_CONNECTED:    return "caclientConnected";
  case CACLIENT_STATUS_DISCONNECTED: return "caclientDisconnected";
  default:                           return "caclientUnknown";
  }
}

void
caclient_foreach(void (*cb)(caclient_t *))
{
  caclient_t *cac;

  tvh_mutex_lock(&caclients_mutex);
  TAILQ_FOREACH(cac, &caclients, cac_link)
    cb(cac);
  tvh_mutex_unlock(&caclients_mutex);
}

/*
 *  Initialize
 */
void
caclient_init(void)
{
  htsmsg_t *c, *e;
  htsmsg_field_t *f;
  const idclass_t **r;

  tvh_mutex_init(&caclients_mutex, NULL);
  tvh_mutex_init(&caclients_td_mutex, NULL);
  TAILQ_INIT(&caclients);
  idclass_register(&caclient_class);
#if ENABLE_TSDEBUG
  tsdebugcw_init();
#endif

  for (r = caclient_classes; *r; r++)
    idclass_register(*r);

  if ((c = hts_settings_load("caclient"))) {
    HTSMSG_FOREACH(f, c) {
      if (!(e = htsmsg_field_get_map(f)))
        continue;
      caclient_create(htsmsg_field_name(f), e, 0);
    }
    htsmsg_destroy(c);
  }

#if ENABLE_LINUXDVB_CA
  {
    caclient_t *cac;

    dvbcam_init();
    tvh_mutex_lock(&caclients_mutex);
    TAILQ_FOREACH(cac, &caclients, cac_link)
      if (idnode_is_instance(&cac->cac_id, &caclient_dvbcam_class))
        break;
    tvh_mutex_unlock(&caclients_mutex);
    if (cac == NULL) {
      c = htsmsg_create_map();
      htsmsg_add_str(c, "class", "caclient_dvbcam");
      htsmsg_add_bool(c, "enabled", 1);
      htsmsg_add_str(c, "name", "Linux DVB CAM (CI/CI+)");
      htsmsg_add_str(c, "comment", "Hardware descrambling using Linux DVB CAM devices");
      caclient_create(NULL, c, 1);
    }
  }
#endif
}

void
caclient_done(void)
{
  caclient_t *cac;

  tvh_mutex_lock(&global_lock);
  while ((cac = TAILQ_FIRST(&caclients)) != NULL)
    caclient_delete(cac, 0);
  tvh_mutex_unlock(&global_lock);
}
