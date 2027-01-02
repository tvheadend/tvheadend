/*
 *  Tvheadend - HDHomeRun client
 *
 *  Copyright (C) 2014 Patric Karlström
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

#include "libhdhomerun/hdhomerun.h"

#include "tvheadend.h"
#include "access.h"
#include "input.h"
#include "htsbuf.h"
#include "settings.h"
#include "tcp.h"
#include "tvhdhomerun.h"
#include "tvhdhomerun_private.h"

#include <arpa/inet.h>
#include <openssl/sha.h>

#include "config.h"

#if defined(HDHOMERUN_TAG_DEVICE_AUTH_BIN) \
           || defined(HDHOMERUN_TAG_DEVICE_AUTH_BIN_DEPRECATED)
#define hdhomerun_discover_find_devices_custom \
           hdhomerun_discover_find_devices_custom_v2
#endif

static htsmsg_t *
tvhdhomerun_device_class_save ( idnode_t *in, char *filename, size_t fsize )
{
  tvhdhomerun_device_t *hd = (tvhdhomerun_device_t *)in;
  tvhdhomerun_frontend_t *lfe;
  htsmsg_t *m, *l;
  char ubuf[UUID_HEX_SIZE];

  m = htsmsg_create_map();
  idnode_save(&hd->th_id, m);

  if (filename) {
    l = htsmsg_create_map();
    TAILQ_FOREACH(lfe, &hd->hd_frontends, hf_link)
      tvhdhomerun_frontend_save(lfe, l);
    htsmsg_add_msg(m, "frontends", l);

    snprintf(filename, fsize, "input/tvhdhomerun/adapters/%s",
             idnode_uuid_as_str(&hd->th_id, ubuf));
  }

  htsmsg_add_str(m, "fe_override", hd->hd_override_type);
  return m;
}

static idnode_set_t *
tvhdhomerun_device_class_get_childs ( idnode_t *in )
{
  tvhdhomerun_device_t *hd = (tvhdhomerun_device_t *)in;
  idnode_set_t *is = idnode_set_create(0);
  tvhdhomerun_frontend_t *lfe;

  TAILQ_FOREACH(lfe, &hd->hd_frontends, hf_link)
    idnode_set_add(is, &lfe->ti_id, NULL, NULL);
  return is;
}

typedef struct tvhdhomerun_discovery {
  TAILQ_ENTRY(tvhdhomerun_discovery) disc_link;
} tvhdhomerun_discovery_t;

TAILQ_HEAD(tvhdhomerun_discovery_queue, tvhdhomerun_discovery);

static int tvhdhomerun_discoveries_count;
static struct tvhdhomerun_discovery_queue tvhdhomerun_discoveries;

static pthread_t tvhdhomerun_discovery_tid;
static tvh_mutex_t tvhdhomerun_discovery_lock;
static tvh_cond_t tvhdhomerun_discovery_cond;

static void
tvhdhomerun_device_class_get_title
  ( idnode_t *in, const char *lang, char *dst, size_t dstsize )
{
  tvhdhomerun_device_t *hd = (tvhdhomerun_device_t *)in;
  char ip[64];
  tcp_get_str_from_ip(&hd->hd_info.ip_address, ip, sizeof(ip));
  snprintf(dst, dstsize,
           "%s - %s", hd->hd_info.friendlyname, ip);
}

static const void *
tvhdhomerun_device_class_active_get ( void * obj )
{
  static int active;
  tvhdhomerun_device_t *hd = (tvhdhomerun_device_t *)obj;
  tvhdhomerun_frontend_t *lfe;
  active = 0;
  TAILQ_FOREACH(lfe, &hd->hd_frontends, hf_link)
    if (*(int *)mpegts_input_class_active_get(lfe)) {
      active = 1;
      break;
    }
  return &active;
}

static htsmsg_t *
tvhdhomerun_device_class_override_enum( void * p, const char *lang )
{
  htsmsg_t *m = htsmsg_create_list();
  htsmsg_add_str(m, NULL, "DVB-T");
  htsmsg_add_str(m, NULL, "DVB-C");
  htsmsg_add_str(m, NULL, "ATSC-T");
  htsmsg_add_str(m, NULL, "ATSC-C");
  htsmsg_add_str(m, NULL, "CableCARD");
  htsmsg_add_str(m, NULL, "ISDB-T");
  return m;
}

static int
tvhdhomerun_device_class_override_set( void *obj, const void * p )
{
  tvhdhomerun_device_t *hd = obj;
  const char *s = p;
  if ( s != NULL && strlen(s) > 0 ) {
    if ( hd->hd_override_type != NULL && strcmp(hd->hd_override_type,s) != 0 ) {
      free(hd->hd_override_type);
      hd->hd_override_type = tvh_strdup(p);
      tvhinfo(LS_TVHDHOMERUN, "Setting override_type : %s", hd->hd_override_type);
      return 1;
    }
  }
  return 0;
}

static void
tvhdhomerun_device_class_override_notify( void * obj, const char *lang )
{
  tvhdhomerun_device_t *hd = obj;
  tvhdhomerun_frontend_t *hfe;
  dvb_fe_type_t type = dvb_str2type(hd->hd_override_type);
  uint32_t device_id;
  unsigned int tuner;
  htsmsg_t *conf;

  conf = hts_settings_load("input/tvhdhomerun/adapters/%s", hd->hd_info.uuid);
  if (conf) {
    htsmsg_t *subconf = htsmsg_get_map(conf, "frontends");
    htsmsg_destroy(conf);
    conf = subconf;
  }

  lock_assert(&global_lock);

  while ((hfe = TAILQ_FIRST(&hd->hd_frontends)) != NULL)
  {
    if (hfe->hf_type == type)
      break;

    device_id = hdhomerun_device_get_device_id(hfe->hf_hdhomerun_tuner);
    tuner = hfe->hf_tunerNumber;

    tvhdhomerun_frontend_delete(hfe);

    tvhdhomerun_frontend_create(hd, device_id, conf, type, tuner);
  }
}

static const void *
tvhdhomerun_device_class_get_ip_address ( void *obj )
{
  tvhdhomerun_device_t *hd = obj;
  tcp_get_str_from_ip(&hd->hd_info.ip_address, prop_sbuf, PROP_SBUF_LEN);
  return &prop_sbuf_ptr;
}

const idclass_t tvhdhomerun_device_class =
{
  .ic_class      = "tvhdhomerun_client",
  .ic_perm_def   = ACCESS_ADMIN,
  .ic_caption    = N_("tvhdhomerun client"),
  .ic_save       = tvhdhomerun_device_class_save,
  .ic_get_childs = tvhdhomerun_device_class_get_childs,
  .ic_get_title  = tvhdhomerun_device_class_get_title,
  .ic_properties = (const property_t[]){
    {
      .type     = PT_BOOL,
      .id       = "active",
      .name     = N_("Active"),
      .opts     = PO_RDONLY | PO_NOSAVE | PO_NOUI,
      .get      = tvhdhomerun_device_class_active_get,
    },
    {
      .type     = PT_STR,
      .id       = "fe_override",
      .name     = N_("Network type"),
      .opts     = PO_SORTKEY,
      .set      = tvhdhomerun_device_class_override_set,
      .notify   = tvhdhomerun_device_class_override_notify,
      .list     = tvhdhomerun_device_class_override_enum,
      .off      = offsetof(tvhdhomerun_device_t, hd_type),
    },
    {
      .type     = PT_BOOL,
      .id       = "fullmux_ok",
      .name     = N_("Full mux RX mode supported"),
      .desc     = N_("Enable or disable full mux mode."),
      .opts     = PO_ADVANCED,
      .off      = offsetof(tvhdhomerun_device_t, hd_fullmux_ok),
    },
    {
      .type     = PT_INT,
      .id       = "pids_max",
      .name     = N_("Maximum PIDs"),
      .desc     = N_("Set the maximum packet identifiers your HDHomeRun "
                     "server supports."),
      .opts     = PO_ADVANCED,
      .off      = offsetof(tvhdhomerun_device_t, hd_pids_max),
    },
    {
      .type     = PT_STR,
      .id       = "networkType",
      .name     = N_("Network"),
      .opts     = PO_RDONLY | PO_NOSAVE,
      .off      = offsetof(tvhdhomerun_device_t, hd_override_type),
    },
    {
      .type     = PT_STR,
      .id       = "ip_address",
      .name     = N_("IP address"),
      .opts     = PO_RDONLY | PO_NOSAVE,
      .get      = tvhdhomerun_device_class_get_ip_address,
    },
    {
      .type     = PT_STR,
      .id       = "uuid",
      .name     = N_("UUID"),
      .opts     = PO_RDONLY,
      .off      = offsetof(tvhdhomerun_device_t, hd_info.uuid),
    },
    {
      .type     = PT_STR,
      .id       = "friendly",
      .name     = N_("Friendly name"),
      .opts     = PO_RDONLY | PO_NOSAVE,
      .off      = offsetof(tvhdhomerun_device_t, hd_info.friendlyname),
    },
    {
      .type     = PT_STR,
      .id       = "deviceModel",
      .name     = N_("Device model"),
      .opts     = PO_RDONLY | PO_NOSAVE,
      .off      = offsetof(tvhdhomerun_device_t, hd_info.deviceModel),
    },
    {}
  }
};


static void
tvhdhomerun_discovery_destroy(tvhdhomerun_discovery_t *d, int unlink)
{
  if (d == NULL)
    return;
  if (unlink) {
    tvhdhomerun_discoveries_count--;
    TAILQ_REMOVE(&tvhdhomerun_discoveries, d, disc_link);
  }
  free(d);
}

static void
tvhdhomerun_device_calc_bin_uuid( uint8_t *uuid, const uint32_t device_id )
{
  SHA_CTX sha1;

  SHA1_Init(&sha1);
  SHA1_Update(&sha1, (void*)&device_id, sizeof(device_id));
  SHA1_Final(uuid, &sha1);
}

static void
tvhdhomerun_device_calc_uuid( char *uhex, const uint32_t device_id )
{
  uint8_t uuidbin[20];

  tvhdhomerun_device_calc_bin_uuid(uuidbin, device_id);
  bin2hex(uhex, UUID_HEX_SIZE, uuidbin, sizeof(uuidbin));
}

static tvhdhomerun_device_t *
tvhdhomerun_device_find( uint32_t device_id )
{
  tvh_hardware_t *th;
  uint8_t binuuid[20];

  tvhdhomerun_device_calc_bin_uuid(binuuid, device_id);
  TVH_HARDWARE_FOREACH(th) {
    if (idnode_is_instance(&th->th_id, &tvhdhomerun_device_class) &&
        memcmp(th->th_id.in_uuid.bin, binuuid, UUID_BIN_SIZE) == 0)
      return (tvhdhomerun_device_t *)th;
  }
  return NULL;
}


static void tvhdhomerun_device_create(uint32_t device_id, int tuner_count, const struct sockaddr_storage *ip_addr) {

  tvhdhomerun_device_t *hd = tvh_calloc(1, sizeof(tvhdhomerun_device_t));
  htsmsg_t *conf = NULL, *feconf = NULL;
  char uhex[UUID_HEX_SIZE];
  int j, save = 0;
  struct hdhomerun_device_t *hdhomerun_tuner;
  dvb_fe_type_t type = DVB_TYPE_C;

  tvhdhomerun_device_calc_uuid(uhex, device_id);

  hdhomerun_tuner = hdhomerun_device_create_ex(device_id, (const struct sockaddr *)ip_addr, 0, NULL);
  {
    const char *deviceModel =  hdhomerun_device_get_model_str(hdhomerun_tuner);
    if(deviceModel != NULL) {
      hd->hd_info.deviceModel = tvh_strdup(deviceModel);
    }
    hdhomerun_device_destroy(hdhomerun_tuner);
  }

  conf = hts_settings_load("input/tvhdhomerun/adapters/%s", uhex);

  if ( conf != NULL ) {
    const char *override_type = htsmsg_get_str(conf, "fe_override");
    if ( override_type != NULL) {
      if ( !strcmp(override_type, "ATSC" ) )
        override_type = "ATSC-T";
      type = dvb_str2type(override_type);
      if ( ! ( type == DVB_TYPE_C || type == DVB_TYPE_T ||
               type == DVB_TYPE_ATSC_T || type == DVB_TYPE_ATSC_C ||
               type == DVB_TYPE_ISDB_T || type == DVB_TYPE_ISDB_C ||
               type == DVB_TYPE_CABLECARD ) ) {
        type = DVB_TYPE_C;
      }
    }
  } else {
    if (strstr(hd->hd_info.deviceModel, "_atsc"))
      type = DVB_TYPE_ATSC_T;
    if (strstr(hd->hd_info.deviceModel, "_cablecard"))
      type = DVB_TYPE_CABLECARD;
    if (strstr(hd->hd_info.deviceModel, "_dvbt"))
      type = DVB_TYPE_T;
    if (strstr(hd->hd_info.deviceModel, "_isdbt"))
      type = DVB_TYPE_ISDB_T;
  }

  hd->hd_override_type = tvh_strdup(dvb_type2str(type));
  tvhinfo(LS_TVHDHOMERUN, "Using Network type : %s", hd->hd_override_type);

  /* some sane defaults */
  hd->hd_fullmux_ok  = 1;
  hd->hd_pids_max    = 128;

  if (!tvh_hardware_create0((tvh_hardware_t*)hd, &tvhdhomerun_device_class,
                            uhex, conf))
    return;

  TAILQ_INIT(&hd->hd_frontends);

  /* we may check if uuid matches, but the SHA hash should be enough */
  if (hd->hd_info.uuid)
    free(hd->hd_info.uuid);

  char fName[128];
  snprintf(fName, 128, "HDHomeRun(%08X)",device_id);

  hd->hd_info.ip_address = *ip_addr;
  hd->hd_info.uuid = tvh_strdup(uhex);
  hd->hd_info.friendlyname = tvh_strdup(fName);

  if (conf)
    feconf = htsmsg_get_map(conf, "frontends");
  save = !conf || !feconf;

  for (j = 0; j < tuner_count; ++j) {
      if (tvhdhomerun_frontend_create(hd, device_id, feconf, type, j)) {
        tvhinfo(LS_TVHDHOMERUN, "Created frontend %08X tuner %d", device_id, j);
      } else {
        tvherror(LS_TVHDHOMERUN, "Unable to create frontend-device. ( %08x-%d )", device_id,j);
      }
  }


  if (save)
    tvhdhomerun_device_changed(hd);

  htsmsg_destroy(conf);
}

static int
tvhdhomerun_ip( struct sockaddr_storage *ip )
{
  if (*config.hdhomerun_ip == 0) return 0;

  if (hdhomerun_sock_ip_str_to_sockaddr(config.hdhomerun_ip, ip))
    return 1;

  tvherror(LS_TVHDHOMERUN, "Could not parse IP address %s", config.hdhomerun_ip);
  return 0;
}

static void
tvhdhomerun_device_discovered( struct hdhomerun_discover2_device_t *dev )
{
  uint32_t device_id = hdhomerun_discover2_device_get_device_id(dev);
  int tuner_count = hdhomerun_discover2_device_get_tuner_count(dev);
  struct sockaddr_storage ip_addr;
  char existing_ip[64], detected_ip[64];
  tvhdhomerun_device_t *existing;

  hdhomerun_discover2_device_if_get_ip_addr(hdhomerun_discover2_iter_device_if_first(dev), &ip_addr);

  tvh_mutex_lock(&global_lock);
  existing = tvhdhomerun_device_find(device_id);
  if ( tvheadend_is_running() ) {
    if ( !existing ) {
      tvhinfo(LS_TVHDHOMERUN,"Found HDHomerun device %08x with %d tuners",
              device_id, tuner_count);
      tvhdhomerun_device_create(device_id, tuner_count, &ip_addr);
    } else {
      tcp_get_str_from_ip(&existing->hd_info.ip_address, existing_ip, sizeof(existing_ip));
      tcp_get_str_from_ip(&ip_addr, detected_ip, sizeof(detected_ip));
      if ( strcmp(existing_ip, detected_ip) ) {
        tvhinfo(LS_TVHDHOMERUN,"HDHomerun device %08x switched IPs from %s to %s, updating",
               device_id, existing_ip, detected_ip);
        tvhdhomerun_device_destroy(existing);
        tvhdhomerun_device_create(device_id, tuner_count, &ip_addr);
      }
    }
  }
  tvh_mutex_unlock(&global_lock);
}

static void *
tvhdhomerun_device_discovery_thread( void *aux )
{
  const uint32_t device_types[] = { HDHOMERUN_DEVICE_TYPE_TUNER };
  struct hdhomerun_discover_t *ds;
  struct hdhomerun_discover2_device_t *dev;
  struct sockaddr_storage ip;
  int found, brk;

  while (tvheadend_is_running()) {

    ds = hdhomerun_discover_create(NULL);
    if (ds) {
      if (tvhdhomerun_ip(&ip))
        found = hdhomerun_discover2_find_devices_targeted(ds, (struct sockaddr *)&ip, device_types, 1);
      else
        found = hdhomerun_discover2_find_devices_broadcast(ds, HDHOMERUN_DISCOVER_FLAGS_IPV4_GENERAL, device_types, 1);
      if (found > 0)
        for (dev = hdhomerun_discover2_iter_device_first(ds); dev;
             dev = hdhomerun_discover2_iter_device_next(dev))
          tvhdhomerun_device_discovered(dev);
      hdhomerun_discover_destroy(ds);
    }

    tvh_mutex_lock(&tvhdhomerun_discovery_lock);
    brk = 0;
    if (tvheadend_is_running()) {
      brk = tvh_cond_timedwait(&tvhdhomerun_discovery_cond,
                               &tvhdhomerun_discovery_lock,
                               mclk() + sec2mono(15));
      brk = !ERRNO_AGAIN(brk) && brk != ETIMEDOUT;
    }
    tvh_mutex_unlock(&tvhdhomerun_discovery_lock);
    if (brk)
      break;
  }

  return NULL;
}

void tvhdhomerun_init ( void )
{
  hdhomerun_debug_obj = hdhomerun_debug_create();
  const char *s = getenv("TVHEADEND_HDHOMERUN_DEBUG");

  if (s != NULL && *s) {
    hdhomerun_debug_set_filename(hdhomerun_debug_obj, s);
    hdhomerun_debug_enable(hdhomerun_debug_obj);
  }
  idclass_register(&tvhdhomerun_device_class);
  idclass_register(&tvhdhomerun_frontend_dvbt_class);
  idclass_register(&tvhdhomerun_frontend_dvbc_class);
  idclass_register(&tvhdhomerun_frontend_atsc_t_class);
  idclass_register(&tvhdhomerun_frontend_atsc_c_class);
  idclass_register(&tvhdhomerun_frontend_cablecard_class);
  idclass_register(&tvhdhomerun_frontend_isdbt_class);
  TAILQ_INIT(&tvhdhomerun_discoveries);
  tvh_mutex_init(&tvhdhomerun_discovery_lock, NULL);
  tvh_cond_init(&tvhdhomerun_discovery_cond, 1);
  tvh_thread_create(&tvhdhomerun_discovery_tid, NULL,
                    tvhdhomerun_device_discovery_thread,
                    NULL, "hdhm-disc");
}

void tvhdhomerun_done ( void )
{
  tvh_hardware_t *th, *n;
  tvhdhomerun_discovery_t *d, *nd;

  tvh_mutex_lock(&tvhdhomerun_discovery_lock);
  tvh_cond_signal(&tvhdhomerun_discovery_cond, 0);
  tvh_mutex_unlock(&tvhdhomerun_discovery_lock);
  pthread_join(tvhdhomerun_discovery_tid, NULL);

  tvh_mutex_lock(&global_lock);
  for (th = LIST_FIRST(&tvh_hardware); th != NULL; th = n) {
    n = LIST_NEXT(th, th_link);
    if (idnode_is_instance(&th->th_id, &tvhdhomerun_device_class)) {
      tvhdhomerun_device_destroy((tvhdhomerun_device_t *)th);
    }
  }
  for (d = TAILQ_FIRST(&tvhdhomerun_discoveries); d != NULL; d = nd) {
    nd = TAILQ_NEXT(d, disc_link);
    tvhdhomerun_discovery_destroy(d, 1);
  }
  tvh_mutex_unlock(&global_lock);
  hdhomerun_debug_destroy(hdhomerun_debug_obj);
}

void
tvhdhomerun_device_destroy( tvhdhomerun_device_t *hd )
{
  tvhdhomerun_frontend_t *lfe;

  lock_assert(&global_lock);

  mtimer_disarm(&hd->hd_destroy_timer);

  idnode_save_check(&hd->th_id, 0);

  tvhinfo(LS_TVHDHOMERUN, "Releasing locks for devices");
  while ((lfe = TAILQ_FIRST(&hd->hd_frontends)) != NULL) {
    tvhdhomerun_frontend_delete(lfe);
  }

#define FREEM(x) free(hd->hd_info.x)
  FREEM(friendlyname);
  FREEM(uuid);
  FREEM(deviceModel);
#undef FREEM

  tvh_hardware_delete((tvh_hardware_t*)hd);

#define FREEM(x) free(hd->x)
  FREEM(hd_override_type);
#undef FREEM

  free(hd);
}
