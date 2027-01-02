/*
 *  Unit tests for DVR shifted-event re-linking:
 *    - preserving de_dvb_eid when a DVR_SCHEDULED entry is unassigned
 *    - enforcing time_window before matching by dvb_eid
 *    - ignoring unlinked entries in dvr_event_running() and clearing stale
 *      de_dvb_eid when recording starts without a linked broadcast
 *    - preserving epnum.text when creating a DVR entry from a broadcast
 *
 *  Compile and run against an existing build.linux/ tree:
 *
 *    objcopy --redefine-sym main=tvh_main build.linux/src/main.o /tmp/tvh_main.o
 *    OBJS=$(find build.linux/src -name '*.o' \
 *             ! -path 'build.linux/src/main.o' \
 *             ! -path 'build.linux/src/dvr/dvr_db.o')
 *    gcc -O2 -g -fms-extensions -funsigned-char -fno-strict-aliasing \
 *        -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -D_GNU_LIBICONV \
 *        -Ibuild.linux -Isrc -I. \
 *        support/dvr_relink_unit_test.c /tmp/tvh_main.o $OBJS \
 *        build.linux/build.o build.linux/timestamp.o \
 *        -ldvbcsa -lssl -lcrypto -lz -lpcre2-8 -luriparser -lxml2 \
 *        -lavahi-common -lavahi-client -ldbus-1 -ldl -lpthread -lm -lrt -l:libiconv.so \
 *        -o /tmp/dvr_relink_unit_test
 *    /tmp/dvr_relink_unit_test
 *    rm -f /tmp/tvh_main.o /tmp/dvr_relink_unit_test
 *
 *  (Adjust optional libraries to match your .config.mk.)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Include dvr_db.c directly to call static dvr_entry_start_recording(). */
#include "dvr/dvr_db.c"

extern tvh_mutex_t mtimer_lock;
extern tvh_mutex_t gtimer_lock;

static int test_failures = 0;

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    test_failures++; \
    return; \
  } \
} while (0)

static channel_t *
make_test_channel ( const char *name )
{
  channel_t *ch = tvh_calloc(1, sizeof(*ch));
  int r;

  r = idnode_insert(&ch->ch_id, NULL, &channel_class, 0);
  if (r) {
    fprintf(stderr, "FAIL: idnode_insert(channel) returned %d\n", r);
    exit(1);
  }
  ch->ch_enabled = 1;
  ch->ch_name = tvh_strdup(name);
  ch->ch_epg_running = -1;
  RB_INIT(&ch->ch_epg_schedule);
  LIST_INIT(&ch->ch_dvrs);
  return ch;
}

static void
destroy_test_channel ( channel_t *ch )
{
  epg_channel_unlink(ch);
  epg_updated();
  idnode_unlink(&ch->ch_id);
  free(ch->ch_name);
  free(ch);
}

static void
set_broadcast_meta ( epg_broadcast_t *ebc, uint16_t eid, const char *title,
                     uint16_t e_num, const char *ep_text )
{
  int dummy = 0;
  epg_changes_t changes = 0;

  if (eid)
    dummy |= epg_broadcast_set_dvb_eid(ebc, eid, &changes);
  if (title) {
    lang_str_t *lt = lang_str_create2(title, "ger");
    dummy |= epg_broadcast_set_title(ebc, lt, &changes);
    lang_str_destroy(lt);
  }
  if (e_num || ep_text) {
    epg_episode_num_t num;
    memset(&num, 0, sizeof(num));
    num.e_num = e_num;
    num.text = (char *)ep_text;
    dummy |= epg_broadcast_set_epnum(ebc, &num, &changes);
  }
  (void)dummy;
}

static epg_broadcast_t *
create_broadcast ( channel_t *ch, epggrab_module_t *mod,
                   time_t start, time_t stop, uint16_t eid,
                   const char *title, uint16_t e_num, const char *ep_text )
{
  int save = 0;
  epg_changes_t changes = 0;
  epg_broadcast_t *ebc;

  ebc = epg_broadcast_find_by_time(ch, mod, start, stop, 1, &save, &changes);
  if (!ebc) {
    fprintf(stderr, "FAIL: epg_broadcast_find_by_time returned NULL\n");
    exit(1);
  }
  set_broadcast_meta(ebc, eid, title, e_num, ep_text);
  return ebc;
}

static dvr_entry_t *
create_entry_from_bcast ( epg_broadcast_t *ebc, dvr_config_t *cfg )
{
  htsmsg_t *conf = htsmsg_create_map();
  char ubuf[UUID_HEX_SIZE];
  dvr_entry_t *de;

  htsmsg_add_str(conf, "config_name", idnode_uuid_as_str(&cfg->dvr_id, ubuf));
  de = dvr_entry_create_from_htsmsg(conf, ebc);
  htsmsg_destroy(conf);
  return de;
}

static void
destroy_test_entry ( dvr_entry_t *de )
{
  if (de)
    dvr_entry_destroy(de, 0);
}

/*
 * A shifted overlapping EIT event replaces the original broadcast before
 * eid/title are populated, then receives the same dvb_eid with a raw EIT
 * title (no episode number). The scheduled DVR entry must re-link by
 * dvb_eid and keep Accurate Recording enabled.
 */
static void
test_shifted_eit_relinks_by_eid ( epggrab_module_t *mod, dvr_config_t *cfg )
{
  const time_t base = gclk() + 3600;
  const time_t old_start = base;
  const time_t old_stop  = base + 5400;
  const time_t new_start = base + 600;
  const time_t new_stop  = base + 6000;
  int save = 0;
  epg_changes_t changes = 0;
  channel_t *ch = make_test_channel("ZDF HD");
  epg_broadcast_t *e_old, *e_new;
  dvr_entry_t *de;

  e_old = create_broadcast(ch, mod, old_start, old_stop, 42177,
                           "Ein starkes Team: Der König vom Prenzlauer Berg",
                           104, "Folge 104");
  de = create_entry_from_bcast(e_old, cfg);
  CHECK(de != NULL);
  CHECK(de->de_bcast == e_old);
  CHECK(de->de_dvb_eid == 42177);

  /* Insert overlapping shifted broadcast while eid=0 and title=NULL. */
  e_new = epg_broadcast_find_by_time(ch, mod, new_start, new_stop,
                                     1, &save, &changes);
  CHECK(e_new != NULL && e_new != e_old);
  CHECK(de->de_bcast == NULL);

  /* Now populate eid and raw EIT title (no episode) and notify DVR. */
  set_broadcast_meta(e_new, 42177, "Ein starkes Team", 0, NULL);
  dvr_event_updated(e_new);

  CHECK(de->de_bcast == e_new);
  CHECK(de->de_dvb_eid == 42177);
  CHECK(de->de_start == new_start);
  CHECK(de->de_stop == new_stop);
  CHECK(dvr_entry_get_epg_running(de) == 1);

  destroy_test_entry(de);
  destroy_test_channel(ch);
  printf("[PASS] test_shifted_eit_relinks_by_eid\n");
}

/*
 * A reused 16-bit dvb_eid outside epg-update-window must not re-link.
 */
static void
test_reused_eid_outside_window_ignored ( epggrab_module_t *mod, dvr_config_t *cfg )
{
  const time_t base = gclk() + 3600;
  const time_t far_start = base + cfg->dvr_update_window + 3600;
  channel_t *ch = make_test_channel("ZDF HD 2");
  epg_broadcast_t *e_old, *e_far;
  dvr_entry_t *de;

  e_old = create_broadcast(ch, mod, base, base + 5400, 42177,
                           "Original Show", 0, NULL);
  de = create_entry_from_bcast(e_old, cfg);
  CHECK(de != NULL);
  CHECK(de->de_dvb_eid == 42177);

  /* Unlink as if the original broadcast were removed. */
  dvr_event_removed(e_old);
  CHECK(de->de_bcast == NULL);

  e_far = create_broadcast(ch, mod, far_start, far_start + 5400, 42177,
                           "Unrelated Show", 0, NULL);
  dvr_event_updated(e_far);

  CHECK(de->de_bcast == NULL);
  CHECK(de->de_start == base);

  destroy_test_entry(de);
  destroy_test_channel(ch);
  printf("[PASS] test_reused_eid_outside_window_ignored\n");
}

/*
 * An unlinked DVR_SCHEDULED entry that keeps de_dvb_eid must ignore
 * running-state updates, and if recording starts while still unlinked,
 * de_dvb_eid must be cleared so Accurate Recording falls back to clock time.
 */
static void
test_unlinked_entry_running_safety ( epggrab_module_t *mod, dvr_config_t *cfg )
{
  const time_t base = gclk() + 3600;
  channel_t *ch = make_test_channel("ZDF HD 3");
  epg_broadcast_t *e_old, *e_other;
  dvr_entry_t *de;

  e_old = create_broadcast(ch, mod, base, base + 5400, 42177,
                           "Scheduled Show", 0, NULL);
  de = create_entry_from_bcast(e_old, cfg);
  CHECK(de != NULL);

  dvr_event_removed(e_old);
  CHECK(de->de_bcast == NULL);
  CHECK(de->de_dvb_eid == 42177);

  e_other = create_broadcast(ch, mod, base + 6000, base + 11400, 42177,
                             "Other Show", 0, NULL);
  dvr_event_running(e_other, EPG_RUNNING_NOW);
  CHECK(de->de_running_start == 0);
  CHECK(de->de_start == base);

  /* Start recording while still unlinked (clone=1 skips tuner subscription). */
  dvr_entry_start_recording(de, 1);
  CHECK(de->de_dvb_eid == 0);
  CHECK(dvr_entry_get_epg_running(de) == 0);

  destroy_test_entry(de);
  destroy_test_channel(ch);
  printf("[PASS] test_unlinked_entry_running_safety\n");
}

/*
 * epnum.text (episodeOnscreen) is preserved when creating a DVR entry
 * from a broadcast, so fuzzy re-linking without dvb_eid succeeds.
 */
static void
test_epnum_text_preserved_and_fuzzy_relinks ( epggrab_module_t *mod, dvr_config_t *cfg )
{
  const time_t base = gclk() + 3600;
  const time_t old_start = base;
  const time_t old_stop  = base + 5400;
  const time_t new_start = base + 600;
  const time_t new_stop  = base + 6000;
  int save = 0;
  epg_changes_t changes = 0;
  channel_t *ch = make_test_channel("ZDF HD 4");
  epg_broadcast_t *e_old, *e_new;
  dvr_entry_t *de;

  e_old = create_broadcast(ch, mod, old_start, old_stop, 0,
                           "Ein starkes Team: Der König vom Prenzlauer Berg",
                           104, "Folge 104");
  de = create_entry_from_bcast(e_old, cfg);
  CHECK(de != NULL);
  CHECK(de->de_epnum.e_num == 104);
  CHECK(de->de_epnum.text != NULL && strcmp(de->de_epnum.text, "Folge 104") == 0);

  e_new = epg_broadcast_find_by_time(ch, mod, new_start, new_stop,
                                     1, &save, &changes);
  CHECK(e_new != NULL && e_new != e_old);
  CHECK(de->de_bcast == NULL);

  set_broadcast_meta(e_new, 0, "Ein starkes Team: Der König vom Prenzlauer Berg",
                     104, "Folge 104");
  dvr_event_updated(e_new);

  CHECK(de->de_bcast == e_new);
  CHECK(de->de_start == new_start);
  CHECK(de->de_stop == new_stop);

  destroy_test_entry(de);
  destroy_test_channel(ch);
  printf("[PASS] test_epnum_text_preserved_and_fuzzy_relinks\n");
}

/*
 * An active recording that loses its broadcast must still mark stop when
 * another event starts running, so the stop timer does not re-arm forever.
 */
static void
test_active_recording_unlinked_still_marks_stop ( epggrab_module_t *mod, dvr_config_t *cfg )
{
  const time_t base = gclk() + 3600;
  channel_t *ch = make_test_channel("ZDF HD 5");
  epg_broadcast_t *e_old, *e_other;
  dvr_entry_t *de;

  e_old = create_broadcast(ch, mod, base, base + 5400, 42177,
                           "Active Show", 0, NULL);
  de = create_entry_from_bcast(e_old, cfg);
  CHECK(de != NULL);

  dvr_entry_start_recording(de, 1);
  CHECK(de->de_sched_state == DVR_RECORDING);

  dvr_event_running(e_old, EPG_RUNNING_NOW);
  CHECK(de->de_running_start > 0);
  CHECK(de->de_running_stop == 0);

  dvr_event_removed(e_old);
  CHECK(de->de_bcast == NULL);
  CHECK(de->de_dvb_eid == 0);

  /* Advance past the 5-second running-state debounce. */
  __gdispatch_clock += 10;

  e_other = create_broadcast(ch, mod, base + 6000, base + 11400, 42178,
                             "Next Show", 0, NULL);
  dvr_event_running(e_other, EPG_RUNNING_NOW);
  CHECK(de->de_running_stop >= de->de_running_start);

  destroy_test_entry(de);
  destroy_test_channel(ch);
  printf("[PASS] test_active_recording_unlinked_still_marks_stop\n");
}

int
main ( void )
{
  epggrab_module_t mod;
  dvr_config_t *cfg;

  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);

  memset(&mod, 0, sizeof(mod));
  mod.id = (char *)"eit";
  mod.priority = 1;
  mod.enabled = 1;

  tvh_mutex_init(&fork_lock, NULL);
  tvh_mutex_init(&global_lock, NULL);
  tvh_mutex_init(&mtimer_lock, NULL);
  tvh_mutex_init(&gtimer_lock, NULL);
  tvh_mutex_init(&tasklet_lock, NULL);
  tvh_mutex_init(&atomic_lock, NULL);
  __gdispatch_clock = time(NULL);
  uuid_init();
  tvh_gettext_init();
  idnode_boot();
  idclass_register(&channel_class);
  idclass_register(&dvr_config_class);
  idclass_register(&dvr_entry_class);
  tvh_mutex_lock(&global_lock);

  cfg = tvh_calloc(1, sizeof(*cfg));
  LIST_INIT(&cfg->dvr_entries);
  LIST_INIT(&cfg->dvr_autorec_entries);
  LIST_INIT(&cfg->dvr_timerec_entries);
  LIST_INIT(&cfg->dvr_accesses);
  if (idnode_insert(&cfg->dvr_id, NULL, &dvr_config_class, 0)) {
    fprintf(stderr, "FAIL: idnode_insert(dvr_config) failed\n");
    return 1;
  }
  cfg->dvr_enabled = 1;
  cfg->dvr_valid = 1;
  cfg->dvr_config_name = tvh_strdup("");
  cfg->dvr_running = 1;
  cfg->dvr_update_window = 86400;
  cfg->dvr_pathname = tvh_strdup("$t$n.$x");
  LIST_INSERT_HEAD(&dvrconfigs, cfg, config_link);

  test_shifted_eit_relinks_by_eid(&mod, cfg);
  test_reused_eid_outside_window_ignored(&mod, cfg);
  test_unlinked_entry_running_safety(&mod, cfg);
  test_epnum_text_preserved_and_fuzzy_relinks(&mod, cfg);
  test_active_recording_unlinked_still_marks_stop(&mod, cfg);

  tvh_mutex_unlock(&global_lock);
  if (test_failures) {
    fprintf(stderr, "%d dvr_relink_unit_test case(s) failed.\n", test_failures);
    return 1;
  }
  printf("All 5 dvr_relink_unit_test cases passed.\n");
  return 0;
}
