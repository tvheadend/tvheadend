/*
 *  tvheadend, Notification framework
 *  Copyright (C) 2008 Andreas Öman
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

#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "tvheadend.h"
#include "notify.h"
#include "webui/webui.h"

static tvh_cond_t             notify_cond;
static tvh_mutex_t        notify_mutex;
static htsmsg_t              *notify_queue;
static RB_HEAD(,notify_id)    notify_ids;
static pthread_t              notify_tid;
static void*                  notify_thread(void* p);

/*
 * What waits in the queue, to find duplicates without a walk through its
 * lists. They get long while the configuration is loaded.
 */
typedef struct notify_id {
  RB_ENTRY(notify_id) link;
  char                key[]; /* event/action/id */
} notify_id_t;

static int
notify_id_cmp(const notify_id_t *a, const notify_id_t *b)
{
  return strcmp(a->key, b->key);
}

/* Remember an entry of the queue, returns 0 if the queue has it already */
static int
notify_id_add(const char *event, const char *action, const char *id)
{
  const size_t len = strlen(event) + strlen(action) + strlen(id) + 3;
  notify_id_t *n = tvh_malloc(sizeof(*n) + len);

  snprintf(n->key, len, "%s/%s/%s", event, action, id);
  if (RB_INSERT_SORTED(&notify_ids, n, link, notify_id_cmp) == NULL)
    return 1;
  free(n);
  return 0;
}

static void
notify_id_flush(void)
{
  notify_id_t *n;

  while ((n = RB_FIRST(&notify_ids)) != NULL) {
    RB_REMOVE(&notify_ids, n, link);
    free(n);
  }
}

void
notify_by_msg(const char *class, htsmsg_t *m, int isrestricted, int rewrite)
{
  htsmsg_add_str(m, "notificationClass", class);
  comet_mailbox_add_message(m, 0, isrestricted, rewrite);
  htsmsg_destroy(m);
}


void
notify_reload(const char *class)
{
  htsmsg_t *m = htsmsg_create_map();
  htsmsg_add_u32(m, "reload", 1);
  notify_by_msg(class, m, 0, 0);
}

void
notify_delayed(const char *id, const char *event, const char *action)
{
  htsmsg_t *m = NULL, *e = NULL;

  if (!tvheadend_is_running())
    return;

  tvh_mutex_lock(&notify_mutex);
  if (!notify_id_add(event, action, id)) {
    tvh_mutex_unlock(&notify_mutex);
    return;
  }
  if (notify_queue == NULL) {
    notify_queue = htsmsg_create_map();
  } else {
    m = htsmsg_get_map(notify_queue, event);
  }
  if (m == NULL) {
    m = htsmsg_add_msg(notify_queue, event, htsmsg_create_map());
  } else {
    e = htsmsg_get_list(m, action);
  }
  if (e == NULL)
    e = htsmsg_add_msg(m, action, htsmsg_create_list());
  htsmsg_add_str(e, NULL, id);
  tvh_cond_signal(&notify_cond, 0);
  tvh_mutex_unlock(&notify_mutex);
}

void *
notify_thread ( void *p )
{
  htsmsg_t *q = NULL;
  htsmsg_field_t *f;

  tvh_mutex_lock(&notify_mutex);

  while (tvheadend_is_running()) {

    /* Get queue */
    if (!notify_queue) {
      tvh_cond_wait(&notify_cond, &notify_mutex);
      continue;
    }
    q            = notify_queue;
    notify_queue = NULL;
    notify_id_flush();
    tvh_mutex_unlock(&notify_mutex);

    /* Process */
    tvh_mutex_lock(&global_lock);

    HTSMSG_FOREACH(f, q)
      notify_by_msg(htsmsg_field_name(f), htsmsg_detach_submsg(f), 0, 0);

    /* Finished */
    tvh_mutex_unlock(&global_lock);
    htsmsg_destroy(q);

    /* Wait */
    tvh_safe_usleep(500000);
    tvh_mutex_lock(&notify_mutex);
  }
  tvh_mutex_unlock(&notify_mutex);

  return NULL;
}

/*
 *
 */

void notify_init( void )
{
  notify_queue = NULL;
  tvh_mutex_init(&notify_mutex, NULL);
  tvh_cond_init(&notify_cond, 1);
  tvh_thread_create(&notify_tid, NULL, notify_thread, NULL, "notify");
}

void notify_done( void )
{
  tvh_mutex_lock(&notify_mutex);
  tvh_cond_signal(&notify_cond, 0);
  tvh_mutex_unlock(&notify_mutex);
  pthread_join(notify_tid, NULL);
  tvh_mutex_lock(&notify_mutex);
  htsmsg_destroy(notify_queue);
  notify_queue = NULL;
  notify_id_flush();
  tvh_mutex_unlock(&notify_mutex);
}
