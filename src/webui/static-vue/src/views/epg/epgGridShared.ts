// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Shared logic between `EpgTimeline` and `EpgMagazine`.
 *
 * Magazine is the mirror-axis of Timeline (channels-across vs.
 * time-across), so the time-axis math, hour-tick generation, event
 * bucketing, channel-helper formatters, and tooltip composition are
 * identical between the two — only the per-event positioning
 * (left/width vs top/height) and the cursor offset differ.
 *
 * Pure functions only — each consumer keeps its own reactive
 * computeds and feeds inputs in. Keeps this module trivially
 * testable without `vue-test-utils` mounting.
 */

import type { TooltipMode } from './epgViewOptions'
import { formatEpisode } from './epgEpisode'
import { flattenKodiText } from './kodiText'
import { serverUrl } from '@/utils/base'
import { formatChannelNumber } from '@/utils/channelNumberSort'

const ONE_HOUR = 3600

/* "Short event" threshold for the `tooltipMode === 'short'` branch.
 * 30 minutes covers news bulletins, station IDs, weather slots — the
 * cases where the title is most likely clipped on the block surface
 * and the tooltip carries the most informational lift. Hardcoded
 * here rather than per-instance because the user's choice is
 * on/off via the radio; the threshold itself doesn't need exposure. */
const SHORT_EVENT_THRESHOLD_MIN = 30

export interface GridEvent {
  channelUuid?: string
  start?: number
  stop?: number
  title?: string
  subtitle?: string
  summary?: string
  description?: string
  episodeOnscreen?: string
  seasonNumber?: number
  seasonCount?: number
  episodeNumber?: number
  episodeCount?: number
  partNumber?: number
  partCount?: number
}

export interface GridChannel {
  uuid: string
  name?: string
  /* Integer LCN for most channels; the server sends a string for
   * ATSC fractional numbers (e.g. "10.1"), so both shapes arrive. */
  number?: number | string
}

/* Bucket events by channelUuid for O(channels) row rendering instead
 * of O(channels × events) per render. Generic over the event type
 * so consumers preserve their richer per-view event shapes. */
export function bucketEventsByChannel<T extends GridEvent>(events: readonly T[]): Map<string, T[]> {
  const map = new Map<string, T[]>()
  for (const ev of events) {
    if (!ev.channelUuid) continue
    const list = map.get(ev.channelUuid)
    if (list) list.push(ev)
    else map.set(ev.channelUuid, [ev])
  }
  return map
}

/* Compute the index window into a fixed-size item list whose
 * elements are visible inside the scroll viewport, plus an
 * overscan buffer on each side. Used by EPG Timeline (rows by
 * `rowHeight`) and Magazine (columns by `channelColumnWidth`)
 * to decide which channels to mount at any scroll position.
 * Both endpoints are clamped to `[0, totalItems]` so callers
 * can `slice(start, end)` safely. */
export function computeVisibleIndexRange(
  scrollPos: number,
  clientExtent: number,
  itemSize: number,
  totalItems: number,
  overscan: number,
): { startIdx: number; endIdx: number } {
  if (totalItems <= 0 || itemSize <= 0) return { startIdx: 0, endIdx: 0 }
  const firstVisible = Math.floor(scrollPos / itemSize)
  const lastVisible = Math.ceil((scrollPos + clientExtent) / itemSize)
  const startIdx = Math.max(0, firstVisible - overscan)
  const endIdx = Math.min(totalItems, lastVisible + overscan)
  return { startIdx, endIdx }
}

/* Predicate: does the event's [start, stop) range overlap the
 * inclusive-exclusive window [rangeStartSec, rangeEndSec)?
 * Drives per-channel event filtering in EPG Timeline / Magazine
 * virtualisation — events that started before the visible time
 * range but extend into it (long-running events) still need to
 * render, so the cheap `start < rangeEnd && stop > rangeStart`
 * check is the right shape. Events missing a numeric `start` or
 * `stop` are excluded since they can't be positioned. */
export function eventOverlapsTimeRange(
  ev: { start?: number; stop?: number },
  rangeStartSec: number,
  rangeEndSec: number,
): boolean {
  if (typeof ev.start !== 'number' || typeof ev.stop !== 'number') return false
  return ev.start < rangeEndSec && ev.stop > rangeStartSec
}

function isShortEvent(ev: GridEvent): boolean {
  if (typeof ev.start !== 'number' || typeof ev.stop !== 'number') return false
  return (ev.stop - ev.start) / 60 < SHORT_EVENT_THRESHOLD_MIN
}

export function fmtTimeRange(start: number | undefined, stop: number | undefined): string {
  if (typeof start !== 'number' || typeof stop !== 'number') return ''
  const s = new Date(start * 1000).toLocaleTimeString(undefined, {
    hour: '2-digit',
    minute: '2-digit',
  })
  const e = new Date(stop * 1000).toLocaleTimeString(undefined, {
    hour: '2-digit',
    minute: '2-digit',
  })
  return `${s} – ${e}`
}

/* Accessible name of an event block: the title, when and on which
 * channel it airs, then the block's second line. Without it a screen
 * reader lists the same title once per broadcast, with nothing to
 * tell them apart. The second line goes last, as it can be a whole
 * description. */
export function eventAriaLabel(opts: {
  ev: GridEvent
  /* The second line of the block, when it shows one. */
  extra?: string
  channel?: string
  labelFormatting: boolean
}): string {
  const fmt = (s: string | undefined): string | undefined =>
    s && opts.labelFormatting ? flattenKodiText(s) : s
  return [
    fmt(opts.ev.title?.trim()),
    fmtTimeRange(opts.ev.start, opts.ev.stop),
    opts.channel,
    fmt(opts.extra?.trim()),
  ]
    .filter(Boolean)
    .join(', ')
}

export function iconUrl(icon: string | undefined): string | null {
  if (!icon) return null
  if (icon.startsWith('http://') || icon.startsWith('https://')) return icon
  return serverUrl(icon)
}

export function channelNumber(ch: GridChannel): string {
  /* Integer LCN, or an ATSC fractional string ("10.1"); blank for
   * unnumbered channels (missing or 0) so we never render "undefined"
   * or a literal "0". */
  return formatChannelNumber(ch.number)
}

export function channelName(ch: GridChannel): string {
  return ch.name ?? ch.uuid
}

/* Hour ticks across the trimmed range. Iterates from `start` to
 * `end - 1 hour` so the last label sits at the start of the final
 * hour rather than crowding the right/bottom edge. `offset` is along
 * whichever axis the consumer is laying out (left for Timeline, top
 * for Magazine).
 *
 * `excludeEpochs` skips ticks whose epoch is in the set. Used to
 * suppress the "00:00" tick at every midnight that already carries
 * a day label — the day label takes that slot, so a second tick
 * there would visually clash. Both EPG views compute their day-
 * boundary epoch set and pass it through. Default behaviour (no set
 * passed) is unchanged. */
export function buildHourTicks(
  start: number,
  end: number,
  pxPerMinute: number,
  excludeEpochs?: ReadonlySet<number>
): Array<{ epoch: number; offset: number; label: string }> {
  const out: Array<{ epoch: number; offset: number; label: string }> = []
  for (let t = start; t < end; t += ONE_HOUR) {
    if (excludeEpochs?.has(t)) continue
    const offsetMin = (t - start) / 60
    const h = new Date(t * 1000).getHours()
    out.push({
      epoch: t,
      offset: offsetMin * pxPerMinute,
      label: `${String(h).padStart(2, '0')}:00`,
    })
  }
  return out
}

/* Most-recent local-time midnight at or before `epochSec`. Snaps
 * a viewport's centre time to the day-bucket it belongs to (for
 * emitting a day-cursor update or computing day-aligned fetch
 * ranges). Re-exported from the shared DST-correct helper so
 * existing importers keep working. */
export { startOfLocalDayEpoch } from '@/utils/localDay'

/* Hover-tooltip content for an event block.
 *
 * Block surface space is tight (a 30-min programme is 120 px wide
 * at 4 px/min — ~10-15 chars of title visible; very short events
 * like 5-min news bulletins get only ~20 px and clip the title
 * almost entirely). The tooltip is the right place to show:
 *   - first line: time range AND title (with ` — ` separator) so
 *     short-event titles that don't fit on the block surface
 *     remain readable on hover.
 *   - subtitle / extra-text on its own line.
 *   - description (never on the block) below that.
 *
 * Layered gates:
 *   1. Global `quicktips` is the master kill-switch (config-level
 *      setting; consumer reads it from access store).
 *   2. Local `mode`: `off` ⇒ never; `short` ⇒ only short events
 *      whose title is likely clipped on the block; `always` ⇒
 *      original behaviour.
 *   3. Even when both gates allow it, an event with no informative
 *      content beyond its position skips the tooltip (we don't show
 *      a popover that just repeats the time range).
 *
 * Returned `class` hooks the unscoped CSS rule that bumps Aura's
 * default `max-width` from 12.5 rem to 480 px (drawer width).
 * `fitContent: false` removes PrimeVue's default `width: fit-content`
 * so multi-line descriptions wrap at the wider max-width instead of
 * sizing to the longest unbreakable line. */
/* Append the non-compact detail lines (extra, blank gap, description)
 * to `parts`. Skips description when it duplicates extra (happens when
 * an event has only `description` set — extraText falls all the way
 * through to it). Extracted from buildTooltip to keep that function's
 * cognitive complexity below the project threshold. */
function appendDetailLines(
  parts: string[],
  extra: string | undefined,
  desc: string | undefined
): void {
  if (extra) parts.push(extra)
  if (desc && desc !== extra) {
    if (parts.length > 0) parts.push('')
    parts.push(desc)
  }
}

function tooltipEpisode(ev: GridEvent, fmt: (s: string | undefined) => string | undefined): string {
  return formatEpisode({
    seasonNumber: ev.seasonNumber,
    seasonCount: ev.seasonCount,
    episodeNumber: ev.episodeNumber,
    episodeCount: ev.episodeCount,
    partNumber: ev.partNumber,
    partCount: ev.partCount,
    fallback: fmt(ev.episodeOnscreen),
  })
}

export function buildTooltip(opts: {
  ev: GridEvent
  quicktips: boolean
  mode: TooltipMode
  extraText: (ev: GridEvent) => string | undefined
  cssClass: string
  /* Phone-mode tooltip: time + title only, no extra text, no
   * description. Tooltips on phone-width viewports (which still
   * fire on hover-capable devices like a small desktop window)
   * easily exceed the available horizontal space when they carry
   * a multi-line description; the compact form keeps them small
   * enough to fit beside an event near the screen edge. The
   * description is reachable by opening the drawer. */
  compact?: boolean
  /* When true, run user-supplied text fields through the kodi
   * flattener so codes like `[B]…[/B]` / `[CR]` / `[UPPERCASE]…[/…]`
   * don't leak into the tooltip as literal markers. Mirrors the
   * drawer's `KodiText :enabled` gate so the two views stay
   * consistent: with the access flag off, tooltips show codes
   * literally just like the drawer does. */
  labelFormatting: boolean
}): { value: string; class: string; fitContent: false } | null {
  const { ev, quicktips, mode, extraText, cssClass, compact, labelFormatting } = opts
  if (!quicktips) return null
  if (mode === 'off') return null
  if (mode === 'short' && !isShortEvent(ev)) return null
  const fmt = (s: string | undefined): string | undefined =>
    s && labelFormatting ? flattenKodiText(s) : s
  const title = fmt(ev.title?.trim())
  const extra = fmt(extraText(ev))
  const desc = fmt(ev.description?.trim())
  const episode = tooltipEpisode(ev, fmt)
  if (!title && !extra && !desc && !episode) return null
  const parts: string[] = []
  const range = fmtTimeRange(ev.start, ev.stop)
  /* First line: time range + title joined by an em dash, with the
   * formatted episode appended in parentheses after a space when present. */
  const baseFirstLine = [range, title].filter(Boolean).join(' — ')
  const episodeTag = episode ? `(${episode})` : ''
  const firstLine = [baseFirstLine, episodeTag].filter(Boolean).join(' ')
  if (firstLine) parts.push(firstLine)
  if (!compact) appendDetailLines(parts, extra, desc)
  return {
    value: parts.join('\n'),
    class: cssClass,
    fitContent: false,
  }
}
