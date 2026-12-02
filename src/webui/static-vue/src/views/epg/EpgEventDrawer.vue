<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * EpgEventDrawer — read-only detail drawer for an EPG event.
 *
 * Visual idiom mirrors IdnodeEditor's drawer (used by every other
 * editor across the app — DVR, Configuration, TV Adapters, etc.):
 *
 *   - PrimeVue <Drawer> with the same width (480 px desktop /
 *     full-screen phone), header carries the event title.
 *   - Body uses collapsible <details>/<summary> "group" cards with
 *     the same border, radius, summary chrome.
 *   - Inside each group, fields render as `.ifld` rows with a
 *     label-left / value-right grid (180 px label, 1fr value).
 *
 * Difference from IdnodeEditor: read-only, so no save/cancel
 * footer — just the X close. EPG events aren't idnodes, so no
 * idnode wiring (no per-prop renderer dispatch, no class metadata).
 *
 * Channel identity sits in a small header strip ABOVE the first
 * group rather than as a `.ifld` row, because the channel logo
 * (40 px) wouldn't align cleanly with the 1-line text rows in the
 * grid.
 *
 * Shared by both EPG views:
 *   - TimelineView's <EpgTimeline>: opens on event-block click.
 *   - TableView: opens on row click.
 *
 * Action surface (`<ActionMenu>`, top of body), in this order: Play,
 * the DVR state action (Record / Stop recording / Delete recording,
 * swapped on the event's `dvrState`), Autorec or Record series, View
 * DVR entry, then Other showings. Order matters because ActionMenu
 * overflows from the end of the array, so the first entries are the
 * ones that stay visible in a narrow drawer. It follows the legacy
 * ExtJS dialog at `static/app/epg.js:362-447` and DVR Upcoming's
 * toolbar at `UpcomingView.vue:505-518`, both of which put the
 * related / alternative showings after the recording actions.
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { useDvrEditor } from '@/composables/useDvrEditor'
import Drawer from 'primevue/drawer'
import ActionMenu from '@/components/ActionMenu.vue'
import ChannelLogo from '@/components/ChannelLogo.vue'
import KodiText from '@/components/KodiText.vue'
import PlayProfileDialog from '@/components/PlayProfileDialog.vue'
import EpgRelatedDialog from '@/components/EpgRelatedDialog.vue'
import { recordAiring, switchToAiring } from '@/views/dvr/dvrAiringActions'
import type { EpgRelatedMode } from '@/composables/useEpgRelatedFetch'
import { apiCall } from '@/api/client'
import { ApiError } from '@/api/errors'
import { openPlay } from '@/utils/playUrl'
import { useVideoPlayer } from '@/composables/useVideoPlayer'
import { useStreamProfilesStore } from '@/stores/streamProfiles'
import { useAccessStore } from '@/stores/access'
import { useDvrConfigStore } from '@/stores/dvrConfig'
import { useEpgContentTypeStore } from '@/stores/epgContentTypes'
import { useEpgRawFetch } from '@/composables/useEpgRawFetch'
import { useI18n } from '@/composables/useI18n'
import { useResizableDrawerWidth } from '@/composables/useResizableDrawerWidth'

const { t } = useI18n()

/* Resize the drawer width via a drag handle on the inside-left
 * edge. Persistent across sessions per the composable shape;
 * double-click resets to 480 px. Shared composable, also used
 * by ChannelManageDrawer. Bounds tuned for an EPG detail view:
 * narrower min than the channel reorganiser (the read-only
 * vertical content remains readable at ~320 px), modest max
 * because there's nothing inside that benefits from being
 * wider than ~900 px (one column of stacked labelled rows). */
const drawerWidth = useResizableDrawerWidth({
  storageKey: 'epg-event-drawer:width',
  defaultPx: 480,
  minPx: 320,
  maxPx: 900,
})

const resizeHandleEl = ref<HTMLElement | null>(null)
let detachResizeHandle: (() => void) | null = null

watch(resizeHandleEl, (el) => {
  if (detachResizeHandle) {
    detachResizeHandle()
    detachResizeHandle = null
  }
  if (el) detachResizeHandle = drawerWidth.attachHandle(el)
})

function onResizeHandleDblclick(): void {
  drawerWidth.reset()
}

import { iconUrl } from './epgGridShared'
import { fmtDate, fmtDateOnly } from '@/utils/formatTime'
import { classifyRating, type RatingDisplay } from './epgClassification'
import { categoriseCredits, type CreditsDisplay } from './epgCredits'
import { useConfirmDialog } from '@/composables/useConfirmDialog'
import { useToastNotify } from '@/composables/useToastNotify'
import type { ActionDef } from '@/types/action'

export interface EpgEventDetail {
  eventId: number
  title?: string
  /* Three supplementary-text fields: subtitle, summary, description.
   * EPG sources populate them inconsistently (XMLTV / EIT / OTA
   * grabbers all differ). Drawer displays each in its own labelled
   * row when set — no fallback collapsing here so the labels stay
   * truthful. The timeline + table use `extraText()` for a single
   * line; see ADR 0012. */
  subtitle?: string
  summary?: string
  description?: string
  channelName?: string
  channelNumber?: number
  channelUuid?: string
  channelIcon?: string
  start?: number
  stop?: number
  /* Server-formatted episode string (e.g. `S14E01`, or a localised
   * "Episode 5 / Season 2"). Built in `src/api/api_epg.c:178/181`
   * from `epg_episode_number_format()` — already a display-ready
   * string, so callers render it as-is without further formatting. */
  episodeOnscreen?: string
  genre?: number[]
  hd?: boolean
  widescreen?: boolean
  audiodesc?: boolean
  /*
   * DVR-entry pairing fields, emitted by `api/epg/events/grid` only
   * for users with `ACCESS_RECORDER` AND when a DVR entry exists for
   * this broadcast (`api/api_epg.c:230-243`). Drives the Record /
   * Stop / Delete action buttons:
   *   - `dvrState` starts with `'recording'` ⇒ event is currently
   *     being recorded ⇒ render Stop button.
   *   - `dvrState` starts with `'scheduled'` ⇒ event is scheduled
   *     to record ⇒ render Delete button.
   *   - `dvrState` starts with `'completed'` ⇒ the entry has
   *     finished ⇒ render Record button, to record it again. For
   *     plain `'completed'` it asks first (see recordEvent).
   *   - Neither field present ⇒ no DVR entry ⇒ render Record button.
   * Full taxonomy in `dvr_db.c:704-737` (`scheduled`, `recording`,
   * `recordingError`, `completed`, `completedError`,
   * `completedRerecord`, `completedWarning`).
   */
  dvrState?: string
  dvrUuid?: string
  /*
   * Classification metadata — all server-emitted by `api_epg_entry`
   * (`src/api/api_epg.c:79-250`). Fields are independent and
   * sparsely populated depending on the event source (EIT only,
   * XMLTV only, both). The drawer's Classification group hides any
   * row whose value is missing / empty.
   *
   *   - `category` / `keyword`     : XMLTV string lists.
   *   - `starRating`               : 0–10 numeric, XMLTV / OTA.
   *   - `ageRating`                : EIT parental age 0x00–0xFF.
   *                                  0x01–0x0F = (value + 3) years
   *                                  per ETSI EN 300 468; broadcaster
   *                                  -defined above 0x0F.
   *   - `ratingLabel`              : localised display label
   *                                  (e.g. "PG-13"); only sent when
   *                                  `epggrab_conf.epgdb_processparentallabels`
   *                                  is true server-side.
   *   - `ratingLabelIcon`          : image-cache path for a small
   *                                  rating glyph (PNG, ~24 px).
   *   - `copyright_year`           : 4-digit year (uint16).
   *   - `first_aired`              : epoch seconds; 0 means unknown.
   */
  category?: string[]
  keyword?: string[]
  starRating?: number
  ageRating?: number
  ratingLabel?: string
  ratingLabelIcon?: string
  copyright_year?: number
  first_aired?: number
  /* XMLTV programme image — server emits a usable URL after
   * `imagecache_get_propstr()` (`api/api_epg.c:184-189`); typical
   * shapes are `imagecache/<id>` for cached entries or an
   * absolute http(s) URL passed through. Empty / missing for
   * events without an image. Rendered as a poster at the bottom
   * of the drawer when present. */
  image?: string
  /* XMLTV credits map — `name → role-type`. Role-type values
   * are lowercase strings from the XMLTV grabber:
   * `actor` / `guest` / `presenter` / `director` / `writer`,
   * plus broadcaster-specific extras like `host` / `producer` /
   * `composer`. The drawer's Credits group categorises into
   * Starring / Director / Writer / Crew via `epgCredits.ts`,
   * matching the legacy ExtJS layout
   * (`tvheadend.js:339-377` `getDisplayCredits`). */
  credits?: Record<string, string>
  /* Series-link URI (CRID-equivalent identifier emitted when the
   * broadcaster tags this episode as part of a series). Drives
   * the "Record series" vs "Autorec" label flip on the per-event
   * autorec button — when present, the button creates an AutoRec
   * keyed on the serieslink, capturing all episodes; when absent,
   * the server-side `create_by_series` endpoint falls back to a
   * title-based AutoRec. Server emits via `api_epg.c:110`. */
  serieslinkUri?: string
  /* Episode-link URI (per-episode counterpart of `serieslinkUri`,
   * used by DVR duplicate detection). The grid payload and
   * `epg/events/raw` both suppress internal `tvh://` URIs
   * (`api_epg.c:108`); the raw section reads the raw endpoint's
   * copy so it renders from a single payload. */
  episodeUri?: string
  /* Season number (`epnum.s_num`), emitted only when nonzero
   * (`api_epg.c:163`) — key absence is the matcher's
   * season-leaf-passes state. */
  seasonNumber?: number
  /* New/repeat broadcast flags (`is_new` / `is_repeat`), each
   * emitted only when set (`api_epg.c:140-142`) — both keys absent
   * is the state the `new_or_unknown` broadcast_type matches. */
  new?: number
  repeat?: number
}

interface Props {
  event: EpgEventDetail | null
}

const props = defineProps<Props>()

const emit = defineEmits<{
  close: []
}>()

const access = useAccessStore()
const dvrConfig = useDvrConfigStore()
const contentTypes = useEpgContentTypeStore()
const dvrEditor = useDvrEditor()

/* Profile selection for the Record button. Empty string means
 * "use the server's default DVR config" — the server resolves
 * that in `dvr_config_find_by_list` (`src/dvr/dvr_config.c:103-132`).
 * Reset to '' on every event change so the dropdown doesn't carry
 * a previous selection across drawer opens (matches the legacy
 * ExtJS popup, which builds a fresh combo per dialog). */
const selectedConfigUuid = ref<string>('')

/* Keep the selection on a listed profile: the first entry (the
 * auto-created default config, title "(Default profile)", sorts first
 * via the leading paren) unless the user picked another that is still
 * listed. With no entries (fetch failed or returned nothing) it stays
 * '', which the server still resolves to its default. Runs when the
 * list arrives and whenever it changes, so a picker hidden with one
 * profile never keeps a profile that is gone. */
function syncSelectedConfig(): void {
  const keys = dvrConfig.entries.map((cfg) => cfg.key)
  if (!keys.includes(selectedConfigUuid.value)) selectedConfigUuid.value = keys[0] ?? ''
}
watch(() => dvrConfig.entries, syncSelectedConfig, { deep: true })

/* Related / alternative showings dialog state. Opens the same
 * EpgRelatedDialog browser DVR Upcoming uses, scoped to this event.
 * `relatedMode` retains the last-picked mode so the dialog always
 * has a valid `mode` prop, even while closed. */
const relatedVisible = ref(false)
const relatedMode = ref<EpgRelatedMode>('related')

/* Epoch of the broadcast this event's DVR entry is a rerun of, when
 * the dedup logic will skip it — null otherwise. The grid row's
 * `dvrState` cannot carry this (a skipped rerun is still plain
 * "scheduled", `dvr_db.c:704`), so it's read from the DVR entry's
 * read-only `duplicate` property ("Rerun of", `dvr_db.c`) via a
 * targeted `idnode/load` when the drawer opens on a scheduled entry.
 * Drives the "Will be skipped" note — the Vue counterpart of the
 * classic DVR details dialog's red rerun warning (`dvr.js:71`). */
const duplicateOf = ref<number | null>(null)

async function loadDuplicateOf(dvrUuid: string): Promise<void> {
  try {
    /* idnode/load nests property values in `params: [{id, value}]`. */
    const resp = await apiCall<{
      entries?: { params?: { id: string; value?: unknown }[] }[]
    }>('idnode/load', { uuid: dvrUuid })
    /* Ignore a stale response if the drawer moved on meanwhile. */
    if (props.event?.dvrUuid !== dvrUuid) return
    const v = resp.entries?.[0]?.params?.find((p) => p.id === 'duplicate')?.value
    duplicateOf.value = typeof v === 'number' && v > 0 ? v : null
  } catch {
    /* Non-fatal — the note just doesn't render. */
  }
}

watch(
  () => props.event,
  (ev) => {
    selectedConfigUuid.value = ''
    /* A re-targeted drawer closes any open showings dialog. */
    relatedVisible.value = false
    duplicateOf.value = null
    if (!ev) return
    /* Genre code → localised label resolution; idempotent fetch. */
    contentTypes.ensure()
    if (!access.data?.dvr) return
    /* Skipped-rerun check — only meaningful while merely scheduled
     * (a recording/completed entry evidently wasn't skipped). */
    if (ev.dvrUuid && ev.dvrState?.startsWith('scheduled')) {
      void loadDuplicateOf(ev.dvrUuid)
    }
    dvrConfig.ensure().then(syncSelectedConfig)
  },
  { immediate: true }
)

const visible = computed<boolean>({
  get: () => props.event !== null,
  set: (v) => {
    if (!v) emit('close')
  },
})

/* Esc-to-close — wired manually since `:dismissable="false"` on the
 * Drawer disables PrimeVue's built-in Esc handling (along with the
 * outside-click handling we explicitly want gone). Listener attaches
 * at the document level so it works regardless of focus location. */
function onKeyDown(ev: KeyboardEvent) {
  if (ev.key === 'Escape' && visible.value) emit('close')
}
onMounted(() => document.addEventListener('keydown', onKeyDown))
onBeforeUnmount(() => {
  document.removeEventListener('keydown', onKeyDown)
  /* Defensive: drop the drag-handle listeners if the drawer
   * tears down mid-drag so document-level mousemove/touchmove
   * listeners can't leak past the component's lifetime. */
  if (detachResizeHandle) {
    detachResizeHandle()
    detachResizeHandle = null
  }
})

/* Stream profiles for the Play actions. `ensure()` is a cached
 * single fetch; calling it on mount means the profile list is
 * settled by the time the user opens the Play dropdown. */
const streamProfiles = useStreamProfilesStore()
onMounted(async () => {
  await streamProfiles.ensure()
})

/* Channel queued for the "play with profile" dialog — non-null
 * while PlayProfileDialog is open; cleared on close. */
const playProfileChannel = ref<string | null>(null)

/* ---- Record / Stop / Delete actions ----
 *
 * Mirrors ExtJS' EPG detail dialog at `static/app/epg.js:327-435`.
 * One of three buttons is rendered depending on `event.dvrState`:
 *
 *   - Record         ← no DVR entry, or a finished one. POST
 *                      `dvr/entry/create_by_event`. Confirms
 *                      first for a `completed` entry.
 *   - Stop recording ← dvrState starts with 'recording'. POST
 *                      `dvr/entry/stop`. Confirms before firing.
 *   - Delete recording ← dvrState starts with 'scheduled'. POST
 *                      `idnode/delete`. Confirms before firing.
 *
 * Stop / Delete confirmation strings copied verbatim from the legacy
 * UI for translation reuse when vue-i18n lands. Confirmations use the
 * themed PrimeVue `<ConfirmDialog>` (`useConfirmDialog`); errors
 * surface via PrimeVue Toast (`useToastNotify`).
 *
 * After every action the drawer closes — matches ExtJS exactly. The
 * server's `idnode_notify_changed` for `dvrentry` fires; TimelineView
 * subscribes to that class and refetches events, so the underlying
 * grid reflects the new state on the next render.
 *
 * The Record and Autorec calls pass `config_uuid: selectedConfigUuid`,
 * the first DVR profile (the default) unless the user picks another
 * in the picker next to Record, shown with two or more profiles.
 */
const inflight = ref(false)
const confirmDialog = useConfirmDialog()
const toast = useToastNotify()

async function runAction(
  endpoint: string,
  params: Record<string, unknown>,
  confirmText: string | null,
  failPrefix: string
): Promise<void> {
  if (confirmText) {
    /* Stop / Delete are destructive — render the accept button red.
     * Record (the only non-destructive action) passes confirmText=null
     * so this branch is skipped. It asks on its own where needed, see
     * recordEvent. */
    const ok = await confirmDialog.ask(confirmText, { severity: 'danger' })
    if (!ok) return
  }
  inflight.value = true
  try {
    await apiCall(endpoint, params)
  } catch (e) {
    const msg = e instanceof ApiError || e instanceof Error ? e.message : String(e)
    inflight.value = false
    toast.error(`${failPrefix}: ${msg}`)
    return
  }
  inflight.value = false
  emit('close')
}

async function recordEvent(): Promise<void> {
  const ev = props.event
  if (!ev) return
  /* Empty `config_uuid` means "use the default DVR config" server-
   * side — see `api_dvr.c:207` `api_dvr_entry_create_by_event`. */
  const params = { event_id: ev.eventId, config_uuid: selectedConfigUuid.value }
  /* Exact match: `completed` is what the server reports for a
   * recording it finished, including one stopped early, marked as
   * previously recorded, or over the data error threshold (DVR
   * lists that one under Failed, but the EPG row cannot tell).
   * Record still makes sense there, for the rest of a programme
   * after Stop recording or for one marked as previously recorded,
   * so ask first. completedError, completedWarning and
   * completedRerecord failed or were missed and record at once. */
  if (ev.dvrState === 'completed') {
    /* i18n: new string */
    const ok = await confirmDialog.ask(
      t('This programme has already been recorded. Record it again?')
    )
    if (!ok) return
  }
  await runAction('dvr/entry/create_by_event', params, null, t('Failed to schedule recording'))
}

function stopRecording() {
  if (!props.event?.dvrUuid) return
  /* `uuid` must be a JSON-encoded array (`'["..."]'`); the server's
   * idnode-handler routes parse it that way. Bare-string form returns
   * 404. Same convention as `useBulkAction.ts:85`. */
  runAction(
    'dvr/entry/stop',
    { uuid: JSON.stringify([props.event.dvrUuid]) },
    t('Do you really want to gracefully stop/unschedule this recording?'),
    t('Failed to stop recording'),
  )
}

function deleteRecording() {
  if (!props.event?.dvrUuid) return
  runAction(
    'idnode/delete',
    { uuid: JSON.stringify([props.event.dvrUuid]) },
    t('Do you really want to remove this recording?'),
    t('Failed to delete recording'),
  )
}

/* Per-event AutoRec creation. Mirrors Classic's `recordSeries`
 * in `static/app/epg.js:546-548` — single handler regardless of
 * the button's "Record series" / "Autorec" label, POSTs to
 * `api/dvr/autorec/create_by_series` with the event id +
 * selected DVR profile. Server-side the rule is keyed on the
 * event's serieslink when available, falls back to title. The
 * drawer closes on success; toast confirms (departure from
 * Classic which is silent — matches our app's existing
 * Record / Stop / Delete feedback convention). */
async function recordSeries() {
  if (!props.event) return
  inflight.value = true
  try {
    await apiCall('dvr/autorec/create_by_series', {
      event_id: props.event.eventId,
      config_uuid: selectedConfigUuid.value,
    })
  } catch (e) {
    const msg = e instanceof ApiError || e instanceof Error ? e.message : String(e)
    inflight.value = false
    toast.error(`${t('Failed to create AutoRec rule')}: ${msg}`)
    return
  }
  inflight.value = false
  toast.success(t('AutoRec rule created'))
  emit('close')
}

/* "View DVR entry" action — opens the entry's edit drawer in
 * place over the EPG view (no route change). The EPG event drawer
 * closes itself first since the DVR editor's modal backdrop would
 * obscure it. The singleton editor handles all DVR states (upcoming,
 * recording, finished, failed) — server flags non-applicable fields
 * read-only per the loaded entry's class. */
function viewDvrEntry() {
  if (!props.event?.dvrUuid) return
  emit('close')
  dvrEditor.open(props.event.dvrUuid)
}

/* ---- Related / alternative showings ----
 *
 * Opens EpgRelatedDialog — the same broadcast browser DVR Upcoming
 * uses — for the current event. Per-row Record schedules the picked
 * airing; per-row Switch additionally cancels this event's own
 * scheduled recording, and is offered only when the event has a DVR
 * entry (the dialog's `show-switch` gate). The browse endpoints are
 * anonymous-access, so the menu entry itself needs no recorder gate.
 */
function openRelated(mode: EpgRelatedMode): void {
  relatedMode.value = mode
  relatedVisible.value = true
}

async function onRelatedRecord(airing: EpgEventDetail): Promise<void> {
  try {
    await recordAiring(airing.eventId)
    toast.success(t('Recording scheduled'))
  } catch (e) {
    const msg = e instanceof ApiError || e instanceof Error ? e.message : String(e)
    toast.error(`${t('Failed to schedule recording')}: ${msg}`)
  }
}

async function onRelatedSwitch(airing: EpgEventDetail): Promise<void> {
  const original = props.event?.dvrUuid
  if (!original) return
  const ok = await confirmDialog.ask(
    t('Replace this recording with the selected airing?'),
    { severity: 'danger' },
  )
  if (!ok) return
  try {
    const outcome = await switchToAiring(airing.eventId, original)
    if (outcome === 'cancel-failed') {
      toast.error(
        t('Recorded the new airing, but could not cancel the original — both are now scheduled.'),
      )
      return
    }
    toast.success(t('Switched to the selected airing'))
    relatedVisible.value = false
    emit('close')
  } catch (e) {
    const msg = e instanceof ApiError || e instanceof Error ? e.message : String(e)
    toast.error(`${t('Failed to schedule recording')}: ${msg}`)
  }
}

/* Tooltip for the "Play in browser" item. The item is disabled only
 * in the degenerate case of a server offering no stream profile at
 * all; otherwise the player attempts playback and reports its own
 * error if the chosen profile cannot be decoded. */
function browserPlayTooltip(): string {
  if (streamProfiles.canPlayInBrowser) {
    return t('Watch the live channel here in the browser')
  }
  return t('No stream profiles are available.')
}

/* Play action factory — leads when applicable.
 *
 * Live event: a Play dropdown with three choices —
 *   - "Play in browser": opens the in-browser modal player
 *     (`useVideoPlayer`). Offers every stream profile; the player
 *     itself reports a clear error if the chosen profile cannot be
 *     decoded in this browser.
 *   - "Play in external player": the `/play/ticket/...` route
 *     returns an m3u so the OS hands off to the user's external
 *     media player (server-default stream profile).
 *   - "Play in external player with profile…": opens
 *     PlayProfileDialog to pick an explicit stream profile, then
 *     hands off to the external player as above.
 *
 * Completed recording: a single "Play" action via the external
 * player. In-browser playback isn't offered for recordings —
 * `/dvrfile/<uuid>` serves the file raw with no transcode-on-
 * playback, so a recording only plays in a browser if its on-
 * disk format already happens to be browser-native.
 *
 * Future / past-without-recording: no Play (nothing to stream).
 *
 * The server enforces ACCESS_STREAMING on the underlying
 * /stream/ + /dvrfile/ routes — no client-side access check
 * needed. Extracted from the actions computed so the surrounding
 * function stays below the cognitive-complexity cap. */
function buildPlayAction(ev: EpgEventDetail): ActionDef | null {
  const now = Math.floor(Date.now() / 1000)
  const isLive =
    typeof ev.start === 'number' &&
    typeof ev.stop === 'number' &&
    ev.start <= now &&
    ev.stop > now
  if (isLive && typeof ev.channelUuid === 'string') {
    const channelUuid = ev.channelUuid
    const title = ev.title || ev.channelName || ''
    return {
      id: 'play',
      label: t('Play'),
      tooltip: t('Play the live channel'),
      children: [
        {
          id: 'play-browser',
          label: t('Play in browser'),
          tooltip: browserPlayTooltip(),
          disabled: !streamProfiles.canPlayInBrowser,
          onClick: () => {
            useVideoPlayer().open({ channelUuid, title })
          },
        },
        {
          id: 'play-external',
          label: t('Play in external player'),
          tooltip: t('Open the live channel in your external media player'),
          onClick: () => {
            openPlay(`stream/channel/${channelUuid}`)
          },
        },
        {
          id: 'play-external-profile',
          label: t('Play in external player with profile…'),
          tooltip: t('Choose a stream profile, then open in your external media player'),
          disabled: streamProfiles.profileNames.length === 0,
          onClick: () => {
            playProfileChannel.value = channelUuid
          },
        },
      ],
    }
  }
  if (ev.dvrUuid && ev.dvrState?.startsWith('completed')) {
    const dvrUuid = ev.dvrUuid
    return {
      id: 'play',
      label: t('Play'),
      tooltip: t('Open the recording in your external media player'),
      onClick: () => {
        openPlay(`dvrfile/${dvrUuid}`)
      },
    }
  }
  return null
}

/* Other showings — related broadcasts and alternative showings,
 * browse-only (anonymous-access endpoints), so offered to every user
 * regardless of DVR access. It trails the DVR actions on purpose, so
 * a browse-only dropdown never pushes Record into the `…` overflow. */
function buildShowingsAction(): ActionDef {
  return {
    id: 'showings',
    label: t('Other showings'),
    tooltip: t('Find related broadcasts and alternative showings of this programme'),
    children: [
      {
        id: 'epg-related',
        label: t('Related broadcasts'),
        tooltip: t('Show EPG events related to this programme'),
        onClick: () => openRelated('related'),
      },
      {
        id: 'epg-alternatives',
        label: t('Alternative showings'),
        tooltip: t('Show alternative airings of this programme'),
        onClick: () => openRelated('alternative'),
      },
    ],
  }
}

/* DVR actions (recorder access only), in overflow-priority order:
 * the state action (Stop / Delete / Record), Autorec or Record
 * series, then View DVR entry. Extracted from the actions computed
 * for the same cognitive-complexity reason as buildPlayAction. */
function buildDvrActions(ev: EpgEventDetail): ActionDef[] {
  const out: ActionDef[] = []
  const recording = ev.dvrState?.startsWith('recording') ?? false
  const scheduled = ev.dvrState?.startsWith('scheduled') ?? false
  if (recording) {
    out.push({
      id: 'stop',
      label: inflight.value ? t('Stopping…') : t('Stop recording'),
      tooltip: t('Stop recording of this program'),
      disabled: inflight.value,
      onClick: stopRecording,
    })
  } else if (scheduled) {
    out.push({
      id: 'delete',
      label: inflight.value ? t('Deleting…') : t('Delete recording'),
      tooltip: t('Delete scheduled recording of this program'),
      disabled: inflight.value,
      onClick: deleteRecording,
    })
  } else {
    /* Record carries the DVR-profile picker as a leading control so
     * the configure-then-act pairing stays visually unambiguous —
     * matches the legacy ExtJS popup's profile-then-button layout.
     * The picker rides on the action itself so ActionMenu's
     * width-aware overflow keeps the picker glued to the button:
     * if Record overflows into the `…` menu, the picker goes with
     * it. Picker is skipped on the Stop / Delete branches above
     * (recording or scheduled entries), where it would have no
     * effect. */
    const profileOptions = dvrConfig.entries.map((cfg) => ({
      value: String(cfg.key),
      label: cfg.val,
    }))
    out.push({
      id: 'record',
      label: inflight.value ? t('Scheduling…') : t('Record'),
      tooltip: t('Record this program now'),
      disabled: inflight.value,
      onClick: recordEvent,
      /* Only offer the picker when there is a choice: with a single
       * profile it would take action-row width for nothing. The
       * request still carries that profile (`selectedConfigUuid`). */
      leadingControl:
        profileOptions.length > 1
          ? {
              type: 'select',
              value: selectedConfigUuid.value,
              options: profileOptions,
              ariaLabel: t('DVR profile'),
              onChange: (v: string) => {
                selectedConfigUuid.value = v
              },
            }
          : undefined,
    })
  }
  /* AutoRec creation — always available (one of the two
   * labels). When the event has a serieslink (CRID-equivalent),
   * the button says "Record series" and the rule captures all
   * episodes server-side via the serieslink. Without it, label
   * says "Autorec" and the server falls back to a title-based
   * rule. Same handler / same endpoint either way; the label
   * flip is purely user-facing semantics. Mirrors Classic at
   * `static/app/epg.js:430-435`. */
  out.push({
    id: 'autorec',
    label: ev.serieslinkUri ? t('Record series') : t('Autorec'),
    tooltip: t(
      'Create an automatic recording rule to record all future programs that match the current query.',
    ),
    disabled: inflight.value,
    onClick: recordSeries,
  })
  /* "View DVR entry" — non-destructive. Follows the state action
   * and Autorec so that on a phone its long label never pushes
   * Stop or Delete into the `…` overflow. Whenever the event has
   * an associated DVR entry, offer a path to inspect/edit it
   * without manually navigating to DVR Upcoming/Finished/Failed. */
  if (ev.dvrUuid) {
    out.push({
      id: 'view',
      label: t('View DVR entry'),
      tooltip: t("Open this event's DVR entry"),
      onClick: viewDvrEntry,
    })
  }
  return out
}

const actions = computed<ActionDef[]>(() => {
  const ev = props.event
  if (!ev) return []
  const out: ActionDef[] = []
  const play = buildPlayAction(ev)
  if (play) out.push(play)
  if (access.data?.dvr) out.push(...buildDvrActions(ev))
  out.push(buildShowingsAction())
  return out
})

/* ---- Classification metadata ----
 *
 * Per-event classification block — genre / category / keyword /
 * parental rating / star rating / first-aired / copyright year. All
 * fields are optional and the group as a whole is hidden when none
 * are populated, so events with no metadata don't grow the drawer. */

const genreLabels = computed<string[]>(() => {
  const codes = props.event?.genre ?? []
  return codes.map((c) => contentTypes.labels.get(c) ?? `0x${c.toString(16)}`)
})

const firstAiredLabel = computed<string | null>(() => {
  const ts = props.event?.first_aired
  if (typeof ts !== 'number' || ts <= 0) return null
  return fmtDateOnly(ts)
})

const hasClassification = computed<boolean>(() => {
  const ev = props.event
  if (!ev) return false
  return Boolean(
    ev.ratingLabel ||
    ev.ratingLabelIcon ||
    ev.ageRating ||
    ev.starRating ||
    (ev.genre && ev.genre.length > 0) ||
    (ev.category && ev.category.length > 0) ||
    (ev.keyword && ev.keyword.length > 0) ||
    (typeof ev.first_aired === 'number' && ev.first_aired > 0) ||
    ev.copyright_year
  )
})

/* The server stores `ageRating` as the already-decoded minimum
 * recommended age in years (0–21 range, sanitised at the EIT
 * decoder in `src/epggrab/module/eit.c:480` which applies the
 * EIT `value + 3` transform server-side, and at the XMLTV
 * lookup in `src/epggrab/module/xmltv.c:541`). The client
 * renders verbatim — applying the +3 again would double-count.
 */
function formatAgeRating(code: number): string {
  return `${code} years`
}

/* Smart deduplication of the parental-rating fields (icon /
 * text label / numeric age) — see ./epgClassification.ts for
 * the full truth table and per-rule reasoning. */
const classification = computed<RatingDisplay>(() => {
  const ev = props.event
  if (!ev) return { showIcon: false, showLabel: false, showAge: false }
  return classifyRating(ev)
})

/* Cast / crew categorised into Starring / Director / Writer /
 * Crew per the legacy ExtJS layout. Null when no credits — the
 * Credits drawer group hides entirely in that case. */
const credits = computed<CreditsDisplay | null>(() =>
  categoriseCredits(props.event?.credits)
)
const hasCredits = computed<boolean>(() => credits.value !== null)

/* Programme image load-error gate. The XMLTV / EIT supplied URL
 * may 404, hot-link-block, or otherwise fail; rendering the
 * Image section anyway leaves a broken-icon + alt-text in place
 * which reads worse than no section at all. Reset on every event
 * change so a fresh URL gets a fresh load attempt. */
const imageFailed = ref(false)
watch(
  () => props.event?.eventId,
  () => {
    imageFailed.value = false
  }
)

/* ---- Raw data (expert view level) ----
 *
 * The event's fields as the autorec matcher consumes them. The
 * normal drawer groups display-process the data — one resolved
 * language per text field, localised genre labels, `extraText()`
 * collapsing subtitle/summary/description elsewhere in the EPG —
 * so a rule author cannot tell which field actually holds the
 * text to match, or that an event carries no DVB genre at all
 * (source-dependent: e.g. XMLTV events have none, so content-type
 * filters silently fail there). Switching a channel's EPG source
 * can therefore silently break an existing rule; this section
 * makes that visible.
 *
 * Data comes from two places:
 *   - `api/epg/events/raw` (useEpgRawFetch, one-shot): the delta
 *     the grid payload cannot provide — originating grabber module,
 *     all-language variants of the text fields, plus the
 *     episode-link URI, filtered like the grid's (internal `tvh://`
 *     URIs suppressed) so the section renders from one payload.
 *     Fetched only when the section is first expanded for an event:
 *     the payload
 *     repeats every text field in every language, and the section
 *     is a niche surface even at expert level.
 *   - The event object the drawer already holds: raw genre codes,
 *     episode string, serieslink URI, channel UUID.
 *
 * Layout is field-major (all language variants of one field
 * together — a regex fires if ANY variant matches, so they belong
 * in one glance). Rows render only when populated; every unset
 * field, fixed-row or not, is named on the single compact "Not
 * present" line (`rawAbsentFields`). Seeing which fields are
 * UNPOPULATED is the point, but per-field `{not set}` markers
 * proved noisy next to the collected line, and the distinction
 * they implied is untestable at the matcher anyway.
 *
 * Values render verbatim (no KodiText) — this is the matcher's
 * view, not the display view.
 *
 * The catch-all at the end surfaces event-object keys this file
 * does not know (`KNOWN_EVENT_KEYS`), so a future server-side
 * field appears here with zero client edits. Same idea on the
 * text fields: `rawTextBlocks` unions the known four with
 * whatever field names the raw endpoint returns (its serializer
 * is table-driven server-side).
 */
const rawFetch = useEpgRawFetch()
const rawOpen = ref(false)

/* Collapse + forget on re-target: the section is a per-event
 * snapshot, and an open section auto-fetching for every event the
 * user clicks through would defeat the fetch-on-demand design. */
watch(
  () => props.event?.eventId,
  () => {
    rawOpen.value = false
    rawFetch.reset()
  }
)

function onRawToggle(e: Event): void {
  const open = (e.currentTarget as HTMLDetailsElement).open
  rawOpen.value = open
  if (!open || !props.event || rawFetch.loading.value) return
  /* Reuse a held payload only when it belongs to the displayed
   * event; anything else (null, error retry, other event) fetches.
   * The composable already discards stale completions — this keyed
   * reuse just makes the gate correct on its own terms. */
  if (rawFetch.raw.value?.eventId === props.event.eventId) return
  void rawFetch.fetch(props.event.eventId)
}

/* The four lang_str-backed text fields the matcher iterates, in
 * the server's serializer order. Unioned with any additional
 * field names the endpoint returns; empty ones are listed on the
 * "Not present" line instead of rendering a row. */
const RAW_TEXT_FIELDS = ['title', 'subtitle', 'summary', 'description']

interface RawTextBlock {
  name: string
  variants: { lang: string; text: string }[]
}

const rawTextBlocks = computed<RawTextBlock[]>(() => {
  const texts = rawFetch.raw.value?.texts ?? {}
  const names = [...RAW_TEXT_FIELDS]
  for (const k of Object.keys(texts)) {
    if (!names.includes(k)) names.push(k)
  }
  return names
    .map((name) => ({
      name,
      variants: Object.entries(texts[name] ?? {}).map(([lang, text]) => ({ lang, text })),
    }))
    .filter((block) => block.variants.length > 0)
})

/* Row labels are the technical field names — matcher leaf names
 * where the field is matchable (dvr_autorec_expr.c vocabulary),
 * payload keys otherwise — untranslated: they are the identifiers
 * a rule author types, not captions. Text rows therefore render
 * `block.name` directly (payload key == matcher leaf name for all
 * four, and a server-added field shows its payload name anyway). */

const rawGrabberLine = computed<{ id: string; name?: string } | null>(() => {
  const r = rawFetch.raw.value
  if (!r || (!r.grabberId && !r.grabberName)) return null
  return {
    id: r.grabberId ?? r.grabberName ?? '',
    name: r.grabberName !== r.grabberId ? r.grabberName : undefined,
  }
})

/* DVB content-type codes as the matcher compares them (the
 * Classification group shows only the localised labels). The label
 * rides along muted for orientation. */
const rawGenreCodes = computed<{ code: string; label?: string }[]>(() =>
  (props.event?.genre ?? []).map((c) => ({
    code: `0x${c.toString(16).padStart(2, '0')}`,
    label: contentTypes.labels.get(c),
  }))
)

/* Compact absence line: every matcher-visible field unset on this
 * event, named in row order. One row instead of a wall of
 * per-field `{not set}` markers — on sparse sources (EIT) the
 * markers would drown the populated fields, and mixing marker
 * rows with a collected line read as two kinds of absence when
 * there is only one: set-but-empty and key-absent are
 * indistinguishable to the matcher (the API emits keys only when
 * populated), so one line covers all of it.
 *
 * Absence tests mirror the matcher's own evaluation
 * (`dvr_autorec_expr.c`): `present(year|season|star_rating)` test
 * `!= 0` and the API emits those keys only when nonzero;
 * `broadcast_type` reads is_new/is_repeat, emitted as `new` /
 * `repeat` only when set — both keys absent is the
 * "new_or_unknown"-matches state this row makes visible.
 *
 * Names are the matcher's `present` vocabulary (payload keys for
 * the non-matchable episodeOnscreen/episodeUri). Hence `genre`
 * here while the populated row is labelled `content_type`: each
 * is the exact token a rule uses in that situation — codes match
 * via the `content_type` leaf, absence tests via
 * `present: "genre"`. */
const rawAbsentFields = computed<string[]>(() => {
  const ev = props.event
  const raw = rawFetch.raw.value
  if (!ev || !raw) return []
  const texts = raw.texts ?? {}
  const out: string[] = []
  if (!Object.keys(texts.title ?? {}).length) out.push('title')
  if (!Object.keys(texts.subtitle ?? {}).length) out.push('subtitle')
  if (!Object.keys(texts.summary ?? {}).length) out.push('summary')
  if (!Object.keys(texts.description ?? {}).length) out.push('description')
  if (!ev.genre?.length) out.push('genre')
  if (!ev.episodeOnscreen) out.push('episodeOnscreen')
  if (!ev.serieslinkUri) out.push('serieslink')
  if (!raw.episodeUri) out.push('episodeUri')
  if (!ev.copyright_year) out.push('year')
  if (ev.seasonNumber === undefined) out.push('season')
  if (!ev.starRating) out.push('star_rating')
  if (ev.new === undefined && ev.repeat === undefined) out.push('broadcast_type')
  /* Rowless fields last: when populated these live in the pretty
   * groups (credits, keyword and category are lists shown mostly
   * verbatim there), so the raw section only tracks their absence. */
  if (!ev.credits || Object.keys(ev.credits).length === 0) out.push('credits')
  if (!ev.keyword?.length) out.push('keyword')
  if (!ev.category?.length) out.push('category')
  return out
})

/* broadcast_type leaf vocabulary from the new/repeat payload
 * flags; null (no row) when neither flag is present — that state
 * is named on the absence line instead. */
const rawBroadcastType = computed<string | null>(() => {
  const ev = props.event
  if (!ev) return null
  const parts: string[] = []
  if (ev.new !== undefined) parts.push('new')
  if (ev.repeat !== undefined) parts.push('repeat')
  return parts.length ? parts.join(', ') : null
})

/* Every key of EpgEventDetail this drawer version knows about —
 * the catch-all below renders anything else the server put in the
 * event object. Extend together with the interface. */
const KNOWN_EVENT_KEYS = new Set([
  'eventId',
  'title',
  'subtitle',
  'summary',
  'description',
  'channelName',
  'channelNumber',
  'channelUuid',
  'channelIcon',
  'start',
  'stop',
  'episodeOnscreen',
  'genre',
  'hd',
  'widescreen',
  'audiodesc',
  'dvrState',
  'dvrUuid',
  'category',
  'keyword',
  'starRating',
  'ageRating',
  'ratingLabel',
  'ratingLabelIcon',
  'copyright_year',
  'first_aired',
  'image',
  'credits',
  'serieslinkUri',
  'episodeUri',
  'seasonNumber',
  'new',
  'repeat',
])

function formatRawValue(v: unknown): string {
  if (typeof v === 'string') return v
  if (typeof v === 'number' || typeof v === 'boolean') return String(v)
  if (Array.isArray(v) && v.every((x) => typeof x === 'string' || typeof x === 'number'))
    return v.join(', ')
  return JSON.stringify(v)
}

const rawExtraEntries = computed<{ key: string; value: string }[]>(() => {
  const ev = props.event
  if (!ev) return []
  return Object.entries(ev as unknown as Record<string, unknown>)
    .filter(([k, v]) => !KNOWN_EVENT_KEYS.has(k) && v !== undefined && v !== null)
    .map(([k, v]) => ({ key: k, value: formatRawValue(v) }))
})

function fmtDuration(start: number | undefined, stop: number | undefined): string {
  if (typeof start !== 'number' || typeof stop !== 'number') return ''
  const seconds = stop - start
  if (seconds <= 0) return ''
  const h = Math.floor(seconds / 3600)
  const m = Math.floor((seconds % 3600) / 60)
  if (h === 0) return `${m} min`
  if (m === 0) return `${h} h`
  return `${h} h ${m} min`
}

const channelLine = computed(() => {
  const e = props.event
  if (!e) return ''
  if (!e.channelName) return ''
  return typeof e.channelNumber === 'number'
    ? `${e.channelName} · ${e.channelNumber}`
    : e.channelName
})

const flags = computed(() => {
  const e = props.event
  if (!e) return [] as string[]
  const out: string[] = []
  if (e.hd) out.push(t('HD'))
  if (e.widescreen) out.push(t('16:9'))
  if (e.audiodesc) out.push(t('Audio described'))
  return out
})
</script>

<template>
  <!--
    Non-modal side drawer. The modal prop is off so clicks on the
    underlying grid (a table row, an event block on Timeline or
    Magazine) reach their own handlers and re-target the selected
    event for a clean content swap. Without this, PrimeVue's
    default backdrop mask would intercept the click and close the
    drawer instead of letting the new event load.

    The dismissable prop is also off so PrimeVue's document-level
    outside-click handler doesn't race the row-click and close the
    drawer mid-update. Close paths kept: the header's built-in
    close X (which still emits the visibility-update event
    naturally), Esc (wired explicitly below since dismissable also
    governed Esc), and the action buttons close on success.

    Trade-off: no click-outside-to-close. Acceptable on a side
    drawer where the X is always visible. IdnodeEditor (the DVR
    and Configuration editor drawer) keeps its modal default —
    that use case wants focused edit-one-record-at-a-time.
  -->
  <Drawer
    v-model:visible="visible"
    position="right"
    :modal="false"
    :dismissable="false"
    class="epg-event-drawer"
    :style="drawerWidth.widthStyle.value"
    :pt="{ root: { class: 'epg-event-drawer__root' } }"
  >
    <!--
      Resize handle on the inside-left edge of the drawer.
      Mouse drag and touch drag both supported via the shared
      composable; double-click resets the width to the default
      480 px. Tooltip on hover explains both gestures because
      the EPG drawer is read-only — no View options popover to
      surface a discoverable Reset action elsewhere.
    -->
    <div
      ref="resizeHandleEl"
      class="epg-event-drawer__resize-handle"
      role="separator"
      aria-orientation="vertical"
      :title="t('Drag to resize · double-click to reset')"
      @dblclick="onResizeHandleDblclick"
    />
    <!--
      Custom header — title on the main line, subtitle (when set)
      stacks directly below in smaller muted text. Most EPG sources
      treat subtitle as an episode-name-style secondary line, so
      rendering it adjacent to the title (rather than as a labelled
      body row) reads as the canonical event identity. Single-line
      clamp with ellipsis so a long subtitle doesn't push the close
      X off-screen; the event-block tooltip (gated by `ui_quicktips`)
      and the body Description still surface the full text.
    -->
    <template #header>
      <div class="epg-event-drawer__header">
        <span class="epg-event-drawer__title">
          <KodiText
            :text="event?.title ?? t('Event')"
            :enabled="!!access.data?.label_formatting"
          />
        </span>
        <span v-if="event?.subtitle" class="epg-event-drawer__subtitle">
          <KodiText :text="event.subtitle" :enabled="!!access.data?.label_formatting" />
        </span>
      </div>
    </template>
    <div v-if="event" class="epg-event-drawer__body">
      <!--
        Single ActionMenu hosts every drawer action — the same
        component DVR/Status toolbars use. The order of `actions` is
        the overflow priority: the first entries stay inline, the
        rest go into `…`. The Record action carries the DVR-profile
        picker as a `leadingControl`, so the picker + Record pair is
        measured as one logical entry and overflows as one unit.
      -->
      <ActionMenu
        v-if="actions.length > 0"
        :actions="actions"
        class="epg-event-drawer__actions"
      />
      <!--
        Dedup-skip warning — this entry is scheduled but the
        duplicate-detection will skip it as a rerun. Mirrors the
        classic details dialog's red note; msgids reused from it so
        existing translations apply.
      -->
      <p v-if="duplicateOf !== null" class="epg-event-drawer__skip-note">
        {{ t('Will be skipped') }}
        {{ t('because it is a rerun of:') }}
        {{ fmtDate(duplicateOf) }}
      </p>
      <!--
        Channel identity strip — sits above the field groups,
        outside the .ifld grid because the 40 px logo wouldn't align
        cleanly with the 1-line text rows.
      -->
      <div class="epg-event-drawer__channel">
        <ChannelLogo
          :src="iconUrl(event.channelIcon)"
          :name="event.channelName ?? ''"
          class="epg-event-drawer__channel-icon"
        />
        <div class="epg-event-drawer__channel-name">
          {{ channelLine }}
        </div>
      </div>

      <!--
        Event details group — collapsible <details>/<summary>
        matching the IdnodeEditor pattern. Open by default.
      -->
      <details class="epg-event-drawer__group" open>
        <summary class="epg-event-drawer__group-title">{{ t('Event') }}</summary>
        <div class="epg-event-drawer__group-body">
          <!--
            Subtitle is rendered above in the drawer header (next to
            the title in smaller text). Don't repeat it here.
          -->
          <div v-if="event.summary" class="ifld">
            <span class="ifld__label">{{ t('Summary') }}</span>
            <span class="ifld__value">
              <KodiText :text="event.summary" :enabled="!!access.data?.label_formatting" />
            </span>
          </div>
          <div class="ifld">
            <span class="ifld__label">{{ t('Start Time') }}</span>
            <span class="ifld__value">{{ fmtDate(event.start) }}</span>
          </div>
          <div class="ifld">
            <span class="ifld__label">{{ t('End Time') }}</span>
            <span class="ifld__value">{{ fmtDate(event.stop) }}</span>
          </div>
          <div class="ifld">
            <span class="ifld__label">{{ t('Duration') }}</span>
            <span class="ifld__value">{{ fmtDuration(event.start, event.stop) }}</span>
          </div>
          <div v-if="flags.length > 0" class="ifld">
            <span class="ifld__label">{{ t('Flags') }}</span>
            <span class="ifld__value">
              <span v-for="f in flags" :key="f" class="epg-event-drawer__badge">{{ f }}</span>
            </span>
          </div>
        </div>
      </details>

      <!--
        Description group — separate <details> so the user can
        collapse a long synopsis if they want. Free-form text
        rather than .ifld grid because descriptions are often
        multi-line and don't fit a 1-line label-value layout.
      -->
      <details
        v-if="event.description"
        class="epg-event-drawer__group epg-event-drawer__group--readonly"
        open
      >
        <summary class="epg-event-drawer__group-title">{{ t('Description') }}</summary>
        <div class="epg-event-drawer__group-body">
          <p class="epg-event-drawer__description">
            <KodiText :text="event.description" :enabled="!!access.data?.label_formatting" />
          </p>
        </div>
      </details>

      <!--
        Classification — parental rating, genre, categories, keywords,
        star rating, first aired, copyright year. Hidden in its
        entirety when no field is populated so events with no
        metadata don't grow the drawer.
      -->
      <details v-if="hasClassification" class="epg-event-drawer__group" open>
        <summary class="epg-event-drawer__group-title">{{ t('Classification') }}</summary>
        <div class="epg-event-drawer__group-body">
          <!-- Parental rating row(s) — see the `classification`
               computed in script-setup for the smart-dedup
               truth table that drives which of these render. -->
          <div v-if="classification.showIcon" class="ifld">
            <span class="ifld__label">{{ t('Parental rating') }}</span>
            <span class="ifld__value">
              <img
                :src="iconUrl(event.ratingLabelIcon) ?? event.ratingLabelIcon"
                :alt="event.ratingLabel ?? ''"
                class="epg-event-drawer__rating-icon"
              />
            </span>
          </div>
          <div v-if="classification.showLabel" class="ifld">
            <span class="ifld__label">{{ t('Parental rating') }}</span>
            <span class="ifld__value">{{ event.ratingLabel }}</span>
          </div>
          <div v-if="classification.showAge" class="ifld">
            <span class="ifld__label">{{ t('Age rating') }}</span>
            <span class="ifld__value">{{ formatAgeRating(event.ageRating!) }}</span>
          </div>
          <div v-if="event.starRating" class="ifld">
            <span class="ifld__label">{{ t('Star rating') }}</span>
            <span class="ifld__value">{{ event.starRating }} / 10 ★</span>
          </div>
          <div v-if="genreLabels.length" class="ifld">
            <span class="ifld__label">{{ t('Content type') }}</span>
            <span class="ifld__value">
              <span v-for="g in genreLabels" :key="g" class="epg-event-drawer__badge">
                {{ g }}
              </span>
            </span>
          </div>
          <div v-if="event.category?.length" class="ifld">
            <span class="ifld__label">{{ t('Categories') }}</span>
            <span class="ifld__value">
              <span v-for="c in event.category" :key="c" class="epg-event-drawer__badge">
                {{ c }}
              </span>
            </span>
          </div>
          <div v-if="event.keyword?.length" class="ifld">
            <span class="ifld__label">{{ t('Keywords') }}</span>
            <span class="ifld__value">
              <span v-for="k in event.keyword" :key="k" class="epg-event-drawer__badge">
                {{ k }}
              </span>
            </span>
          </div>
          <div v-if="firstAiredLabel" class="ifld">
            <span class="ifld__label">{{ t('First Aired') }}</span>
            <span class="ifld__value">{{ firstAiredLabel }}</span>
          </div>
          <div v-if="event.copyright_year" class="ifld">
            <span class="ifld__label">{{ t('Copyright') }}</span>
            <span class="ifld__value">{{ event.copyright_year }}</span>
          </div>
        </div>
      </details>

      <!--
        Credits — XMLTV cast / crew. Categorised into Starring /
        Director / Writer / Crew via `epgCredits.ts`, matching
        the legacy ExtJS layout (`tvheadend.js:339-377`). The
        whole group hides when there are no credits or every
        category is empty.
      -->
      <details v-if="hasCredits && credits" class="epg-event-drawer__group" open>
        <summary class="epg-event-drawer__group-title">{{ t('Credits') }}</summary>
        <div class="epg-event-drawer__group-body">
          <div v-if="credits.starring.length > 0" class="ifld">
            <span class="ifld__label">{{ t('Starring') }}</span>
            <span class="ifld__value">{{ credits.starring.join(', ') }}</span>
          </div>
          <div v-if="credits.director.length > 0" class="ifld">
            <span class="ifld__label">{{ t('Director') }}</span>
            <span class="ifld__value">{{ credits.director.join(', ') }}</span>
          </div>
          <div v-if="credits.writer.length > 0" class="ifld">
            <span class="ifld__label">{{ t('Writer') }}</span>
            <span class="ifld__value">{{ credits.writer.join(', ') }}</span>
          </div>
          <div v-if="credits.crew.length > 0" class="ifld">
            <span class="ifld__label">{{ t('Crew') }}</span>
            <span class="ifld__value">{{ credits.crew.join(', ') }}</span>
          </div>
        </div>
      </details>

      <!--
        Programme image — XMLTV-supplied poster / still. Pinned
        at the bottom of the drawer below the textual sections.
        Lazy-loaded so opening the drawer doesn't block on the
        imagecache fetch; max-height keeps the drawer scrollable
        when the source image is tall.
      -->
      <details
        v-if="event.image && !imageFailed"
        class="epg-event-drawer__group epg-event-drawer__group--readonly"
        open
      >
        <summary class="epg-event-drawer__group-title">{{ t('Image') }}</summary>
        <div class="epg-event-drawer__group-body">
          <img
            :src="iconUrl(event.image) ?? event.image"
            :alt="event.title ?? t('Programme poster')"
            class="epg-event-drawer__poster"
            loading="lazy"
            @error="imageFailed = true"
          />
        </div>
      </details>

      <!--
        Raw data — expert view level only, collapsed by default;
        expanding fetches the raw endpoint once per event. Shows the
        event as the autorec matcher consumes it (see the script-setup
        block comment for the full rationale). Values are verbatim —
        no KodiText, no fallback collapsing, explicit markers for
        unpopulated fields. Row labels are technical field names
        (matcher leaves / payload keys), deliberately untranslated.
      -->
      <details
        v-if="access.uilevel === 'expert'"
        class="epg-event-drawer__group epg-event-drawer__group--readonly"
        :open="rawOpen"
        @toggle="onRawToggle"
      >
        <summary class="epg-event-drawer__group-title">{{ t('Raw data') }}</summary>
        <div class="epg-event-drawer__group-body">
          <p v-if="rawFetch.loading.value" class="epg-event-drawer__raw-note">
            {{ t('Loading…') }}
          </p>
          <p v-else-if="rawFetch.error.value" class="epg-event-drawer__raw-note">
            {{ t('Failed to load raw event data') }}: {{ rawFetch.error.value.message }}
          </p>
          <template v-else-if="rawFetch.raw.value">
            <!-- Field-major text blocks: every language variant of a
                 field together. Empty fields have no row; they are
                 named on the "Not present" line below. -->
            <div
              v-for="block in rawTextBlocks"
              :key="block.name"
              class="ifld epg-event-drawer__raw-row"
            >
              <span class="ifld__label">{{ block.name }}</span>
              <span class="ifld__value">
                <span class="epg-event-drawer__raw-variants">
                  <span
                    v-for="v in block.variants"
                    :key="v.lang"
                    class="epg-event-drawer__raw-variant"
                  >
                    <span class="epg-event-drawer__raw-lang">{{ v.lang }}</span>
                    <span class="epg-event-drawer__raw-text">{{ v.text }}</span>
                  </span>
                </span>
              </span>
            </div>
            <div v-if="rawGenreCodes.length" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">content_type</span>
              <span class="ifld__value">
                <span
                  v-for="g in rawGenreCodes"
                  :key="g.code"
                  class="epg-event-drawer__raw-variant"
                >
                  <span class="epg-event-drawer__raw-mono">{{ g.code }}</span>
                  <span v-if="g.label" class="epg-event-drawer__raw-empty">{{ g.label }}</span>
                </span>
              </span>
            </div>
            <div v-if="event.episodeOnscreen" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">episodeOnscreen</span>
              <span class="ifld__value">{{ event.episodeOnscreen }}</span>
            </div>
            <div v-if="event.serieslinkUri" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">serieslink</span>
              <span class="ifld__value epg-event-drawer__raw-mono">{{ event.serieslinkUri }}</span>
            </div>
            <div v-if="rawFetch.raw.value.episodeUri" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">episodeUri</span>
              <span class="ifld__value epg-event-drawer__raw-mono">
                {{ rawFetch.raw.value.episodeUri }}
              </span>
            </div>
            <!-- Numeric/flag matcher leaves. Other drawer groups
                 show these formatted (star rating as N / 10 ★);
                 here they are the verbatim leaf values, labelled
                 with the leaf tokens. broadcast_type renders the
                 leaf vocabulary derived from the new/repeat flags.
                 Guards mirror the absence checks below exactly. -->
            <div v-if="event.copyright_year" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">year</span>
              <span class="ifld__value">{{ event.copyright_year }}</span>
            </div>
            <div v-if="event.seasonNumber !== undefined" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">season</span>
              <span class="ifld__value">{{ event.seasonNumber }}</span>
            </div>
            <div v-if="event.starRating" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">star_rating</span>
              <span class="ifld__value">{{ event.starRating }}</span>
            </div>
            <div v-if="rawBroadcastType" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">broadcast_type</span>
              <span class="ifld__value">{{ rawBroadcastType }}</span>
            </div>
            <div v-if="event.channelUuid" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">channel</span>
              <span class="ifld__value epg-event-drawer__raw-mono">{{ event.channelUuid }}</span>
            </div>
            <!-- Grabber module id is the technical value; the human
                 name rides along muted, same idiom as the
                 content_type codes above. -->
            <div v-if="rawGrabberLine" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">grabber</span>
              <span class="ifld__value">
                <span class="epg-event-drawer__raw-variant">
                  <span class="epg-event-drawer__raw-mono">{{ rawGrabberLine.id }}</span>
                  <span v-if="rawGrabberLine.name" class="epg-event-drawer__raw-empty">
                    {{ rawGrabberLine.name }}
                  </span>
                </span>
              </span>
            </div>
            <!-- Catch-all: event-object keys this drawer version does
                 not know. A field added server-side appears here with
                 zero client edits. -->
            <div
              v-for="entry in rawExtraEntries"
              :key="entry.key"
              class="ifld epg-event-drawer__raw-row"
            >
              <span class="ifld__label">{{ entry.key }}</span>
              <span class="ifld__value epg-event-drawer__raw-text">{{ entry.value }}</span>
            </div>
            <!-- Last row by design: absence is the footnote to the
                 data above, not a data row itself. -->
            <div v-if="rawAbsentFields.length" class="ifld epg-event-drawer__raw-row">
              <span class="ifld__label">{{ t('Not present') }}</span>
              <span class="ifld__value epg-event-drawer__raw-empty">
                {{ rawAbsentFields.join(', ') }}
              </span>
            </div>
          </template>
        </div>
      </details>
    </div>
    <PlayProfileDialog :channel-uuid="playProfileChannel" @close="playProfileChannel = null" />
    <!--
      Related / alternative showings browser. `event-selected` (dialog
      row double-click) is intentionally not bound — the user is
      already in this event's drawer, and the related endpoints return
      a thinner event shape than the drawer renders. Record / Switch
      are the actionable affordances here.
    -->
    <EpgRelatedDialog
      v-if="event"
      v-model:visible="relatedVisible"
      :event-id="event.eventId"
      :mode="relatedMode"
      :show-switch="!!event.dvrUuid"
      @record="onRelatedRecord"
      @switch="onRelatedSwitch"
    />
  </Drawer>
</template>

<style scoped>
/*
 * Body / group / .ifld styling mirrors IdnodeEditor (see
 * src/components/IdnodeEditor.vue). Class names live in this
 * file's scope so we don't reach into IdnodeEditor's internal
 * conventions, but the values track the same tokens for visual
 * parity. If a third drawer-like surface lands, lift these into
 * a shared `drawer.css` partial.
 */

/*
 * Body wrapper. Padding + flex layout + overflow scroll all mirror
 * IdnodeEditor's `.idnode-editor__body` so both drawers behave the
 * same: header stays pinned at the top, body content scrolls
 * independently when it exceeds the viewport, padding is the same
 * 8 px on all four sides.
 *
 * Body padding 8 px (`--tvh-space-2`). The inner cards
 * (`.epg-event-drawer__group`) carry their own 12 px padding, so
 * total inset from drawer edge to field text is ~21 px — comfortable
 * without wasting horizontal space.
 *
 * `flex: 1 1 auto` + `min-height: 0` are the standard "let me grow,
 * let me shrink, let me have a min-height of 0 so flex-overflow works"
 * triple needed for `overflow-y: auto` to actually scroll inside a
 * flex-column parent — without min-height: 0 the body would expand
 * to fit content, no scroll trigger ever.
 *
 * Gap is 12 px (`--tvh-space-3`) rather than 16 px (`--tvh-space-4`)
 * because the EPG drawer's 4-5 sections (action menu / channel strip
 * / event group / description group) read tighter than the editor's
 * variable-length field stack; 12 px keeps them visually grouped
 * without excessive whitespace.
 */
.epg-event-drawer__body {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2);
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
}

/*
 * Header slot — title on top, subtitle (when set) directly beneath in
 * smaller muted text. Stacked vertically with a tight 2 px gap so the
 * pair reads as a single unit. `flex: 1` claims the space PrimeVue's
 * `.p-drawer-header` flex row gives us before its built-in close-X
 * button. `min-width: 0` is the standard shrink-allowing trick for
 * grid/flex children whose ellipsis-clamped descendants would
 * otherwise demand their natural width.
 */
.epg-event-drawer__header {
  display: flex;
  flex-direction: column;
  gap: 2px;
  flex: 1;
  min-width: 0;
}

.epg-event-drawer__title {
  font-size: var(--tvh-text-2xl);
  font-weight: 600;
  color: var(--tvh-text);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.epg-event-drawer__subtitle {
  font-size: var(--tvh-text-md);
  font-weight: 400;
  color: var(--tvh-text-muted);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/*
 * `<ActionMenu>` carries `flex: 1 1 auto` on its own root (so it
 * fills horizontal space in a toolbar — its primary use). Inside
 * this drawer the parent is a flex *column*, so the same rule made
 * the action row balloon vertically until it consumed all unused
 * height — buttons stayed 32 px tall but the bar around them grew.
 * Constrain to content height in this context. The `!important` is
 * the explicit signal that we're intentionally overriding the
 * component's default; without it specificity ties between the two
 * scoped rules and source order decides the winner.
 */
.epg-event-drawer__actions {
  flex: 0 0 auto !important;
}

/* Dedup-skip warning — scheduled entry the duplicate detection will
 * skip. Warning tint (not error red): nothing failed, the entry just
 * won't fire. */
.epg-event-drawer__skip-note {
  flex: 0 0 auto;
  margin: 0;
  padding: var(--tvh-space-2) var(--tvh-space-3);
  border: 1px solid var(--tvh-warning);
  border-radius: var(--tvh-radius-sm);
  background: color-mix(in srgb, var(--tvh-warning) 12%, transparent);
  color: var(--tvh-text);
  font-size: var(--tvh-text-md);
}

/* Channel identity strip. */
.epg-event-drawer__channel {
  display: flex;
  align-items: center;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2) var(--tvh-space-3);
  background: color-mix(in srgb, var(--tvh-primary) 6%, transparent);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-md);
}

.epg-event-drawer__channel-icon {
  width: 40px;
  height: 40px;
  object-fit: contain;
  border-radius: var(--tvh-radius-sm);
  background: var(--tvh-bg-page);
  flex: 0 0 auto;
}

.epg-event-drawer__channel-name {
  font-weight: 600;
  color: var(--tvh-text);
  font-size: var(--tvh-text-lg);
}

/* Group card — matches IdnodeEditor's group shape. */
.epg-event-drawer__group {
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-md);
  background: var(--tvh-bg-page);
}

.epg-event-drawer__group--readonly {
  background: color-mix(in srgb, var(--tvh-text-muted) 6%, transparent);
}

.epg-event-drawer__group-title {
  font-size: var(--tvh-text-md);
  font-weight: 600;
  color: var(--tvh-text);
  padding: var(--tvh-space-2) var(--tvh-space-3);
  cursor: pointer;
  user-select: none;
  list-style: revert; /* native disclosure triangle */
}

.epg-event-drawer__group-title:hover {
  background: color-mix(in srgb, var(--tvh-primary) var(--tvh-hover-strength), transparent);
}

.epg-event-drawer__group-title:focus-visible {
  outline: 2px solid var(--tvh-primary);
  outline-offset: -2px;
  border-radius: var(--tvh-radius-md);
}

.epg-event-drawer__group[open] > .epg-event-drawer__group-title {
  border-bottom: 1px solid var(--tvh-border);
}

.epg-event-drawer__group-body {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-3);
}

/*
 * Single-line label-left / value-right `.ifld` row layout —
 * matches IdnodeEditor's drawer convention (180 px label column +
 * 1 fr value, gap = --tvh-space-3, phone fallback to stacked at
 * 767 px). Defined here as a regular selector (not :deep) because
 * the .ifld elements live in this component's scope, not nested
 * field components like in the editor.
 */
.epg-event-drawer__group-body .ifld {
  display: grid;
  grid-template-columns: 180px 1fr;
  align-items: center;
  gap: var(--tvh-space-3);
}

.epg-event-drawer__group-body .ifld__label {
  font-size: var(--tvh-text-md);
  color: var(--tvh-text-muted);
}

.epg-event-drawer__group-body .ifld__value {
  font-size: var(--tvh-text-md);
  color: var(--tvh-text);
  min-width: 0;
}

/*
 * Programme poster — sized to fit within the drawer body without
 * pushing the rest of the content off-screen. `max-height` is
 * the load-bearing constraint: tall posters (e.g. 9:16 mobile-
 * sourced art) get clamped instead of scrolling the user past
 * every other group.
 */
.epg-event-drawer__poster {
  display: block;
  max-width: 100%;
  max-height: 280px;
  height: auto;
  margin: 0 auto;
  border-radius: var(--tvh-radius-sm);
  background: var(--tvh-bg-page);
}

/* Drag handle for resizing the drawer width. Pinned to the
 * inside-left edge via `:deep()` since the handle is rendered
 * inside PrimeVue's Drawer root (teleported to <body>). Mouse +
 * touch drag both handled by the composable. Double-click =
 * reset to default (480 px); tooltip on hover explains both
 * gestures because this drawer is read-only and has no other
 * Reset affordance to discover the reset path through. Hidden
 * on phone — the drawer fills the viewport width there, so
 * there's no resize axis to expose. */
:deep(.epg-event-drawer__root) {
  position: relative;
}

.epg-event-drawer__resize-handle {
  position: absolute;
  inset-block: 0;
  inset-inline-start: 0;
  width: 6px;
  cursor: col-resize;
  z-index: 10;
  background: transparent;
  transition: background 120ms ease;
  touch-action: none;
}

.epg-event-drawer__resize-handle:hover {
  background: color-mix(in srgb, var(--tvh-primary) 30%, transparent);
}

@media (max-width: 767px) {
  .epg-event-drawer__resize-handle {
    display: none;
  }
}

@media (max-width: 767px) {
  .epg-event-drawer__group-body .ifld {
    grid-template-columns: 1fr;
  }
}

/* Flag badge — small inline chip inside the Flags row's value cell.
 * Reused by the Classification group for genre / category / keyword
 * pills (visually identical to the existing flag chips). */
.epg-event-drawer__badge {
  display: inline-block;
  padding: 1px 6px;
  margin-right: 4px;
  background: color-mix(in srgb, var(--tvh-primary) 12%, var(--tvh-bg-surface));
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  font-size: var(--tvh-text-xs);
  color: var(--tvh-text);
}

/* Parental-rating icon — small inline glyph from the server's
 * imagecache (e.g. an MPAA / FSK / VCHIP badge), rendered before
 * the localised label. */
.epg-event-drawer__rating-icon {
  height: 24px;
  width: auto;
  vertical-align: middle;
  margin-right: var(--tvh-space-2);
}

/* ---- Raw data section ----
 *
 * Multi-line values (language variants, long URIs) need the label
 * top-aligned instead of the default center of the shared .ifld
 * row. */
.epg-event-drawer__group-body .epg-event-drawer__raw-row {
  align-items: start;
}

/* One field's language variants, stacked. */
.epg-event-drawer__raw-variants {
  display: flex;
  flex-direction: column;
  gap: 4px;
}

/* One language row: [lang code] verbatim text. Baseline-aligned
 * so the small code doesn't float against multi-line text. */
.epg-event-drawer__raw-variant {
  display: flex;
  align-items: baseline;
  gap: var(--tvh-space-2);
}

/* Language code as stored in the lang_str tree — plain muted
 * monospace, not the pretty badge chip: the raw section prints
 * the technical value, not a display treatment. */
.epg-event-drawer__raw-lang {
  font-family: ui-monospace, monospace;
  color: var(--tvh-text-muted);
}

/* Verbatim value text — preserve the whitespace the matcher sees. */
.epg-event-drawer__raw-text {
  white-space: pre-wrap;
  overflow-wrap: anywhere;
}

/* Identifier-shaped values (genre codes, serieslink URI, channel
 * UUID) — monospace, breakable so long URIs can't force a
 * horizontal scroll in a 320 px drawer. */
.epg-event-drawer__raw-mono {
  font-family: ui-monospace, monospace;
  overflow-wrap: anywhere;
}

/* Explicit unpopulated / secondary marker. Making empties visible
 * is the section's founding purpose — a silent gap would repeat
 * the exact problem it exists to solve. */
.epg-event-drawer__raw-empty {
  color: var(--tvh-text-muted);
  font-style: italic;
}

/* Loading / error line inside the group. */
.epg-event-drawer__raw-note {
  margin: 0;
  color: var(--tvh-text-muted);
  font-size: var(--tvh-text-md);
}

/* Description body — free-form text inside the Description group. */
.epg-event-drawer__description {
  margin: 0;
  white-space: pre-wrap;
  line-height: 1.5;
  color: var(--tvh-text);
  font-size: var(--tvh-text-md);
}
</style>

<style>
/*
 * Unscoped — same pattern as IdnodeEditor's drawer width override.
 * PrimeVue's Drawer root is teleported to <body>; scoped styles
 * don't reach it.
 */
.epg-event-drawer__root.p-drawer {
  width: 480px;
  max-width: 100%;
  /* Pin the teleported drawer surface to the exact theme tokens.
   * Aura's dark palette now activates under Access (main.ts
   * darkModeSelector), but pinning here keeps the drawer surface
   * identical to the app's --tvh-bg-surface rather than Aura's own
   * dark shade. Mirrors IdnodeEditor's `.idnode-editor__root.p-drawer`. */
  background: var(--tvh-bg-surface);
  color: var(--tvh-text);
}

/*
 * Mirror IdnodeEditor's drawer-shell setup: header sits at the top
 * with its own padding + bottom border; `.p-drawer-content` becomes
 * a flex column so the body wrapper can claim the remaining height
 * and scroll inside (see `.epg-event-drawer__body` in the scoped
 * block above for the body half of the contract).
 */
.epg-event-drawer__root .p-drawer-header {
  padding: var(--tvh-space-3) var(--tvh-space-4);
  border-bottom: 1px solid var(--tvh-border);
}

.epg-event-drawer__root .p-drawer-content {
  /*
   * `padding: 0` overrides PrimeVue Aura's default
   *   padding: 0 {overlay.modal.padding} {overlay.modal.padding} {overlay.modal.padding}
   * (`0 20px 20px 20px`). Same rationale as IdnodeEditor — that
   * 20 px PrimeVue layer otherwise masks the inner
   * `.epg-event-drawer__body` padding; zeroing it makes the body's
   * 8 px the sole drawer-edge → content inset.
   */
  padding: 0;
  display: flex;
  flex-direction: column;
  flex: 1 1 auto;
  min-height: 0;
}

@media (max-width: 767px) {
  .epg-event-drawer__root.p-drawer {
    width: 100%;
  }
}
</style>
