// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * Comparator for tvheadend channel numbers, which the server
 * emits as a "major.minor" STRING ("1", "10", "10.1") — see
 * api_epg_add_channel in src/api/api_epg.c. Neither
 * String.localeCompare (orders "10" before "2") nor a decimal
 * parse (as decimals 10.9 > 10.10, but as channel numbers 10.9
 * precedes 10.10 — the minor is a sub-index up to
 * CHANNEL_SPLIT-1, not a fraction) sorts these correctly.
 *
 * Shared between the EPG Table's in-memory sort and DataGrid's
 * grouped within-cluster secondary sort via ColumnDef.sortComparator.
 */

/* Split "major.minor" into two integer parts. Unnumbered channels
 * (0, "0", empty, null/undefined) and non-numeric majors sink to the
 * end (Infinity): channel number 0 is tvheadend's "no number" (see
 * channel_get_number_as_str), and the server always sends it as 0
 * rather than omitting the field. A missing minor is 0 (bare "10"
 * == "10.0"). */
function channelNumberParts(v: unknown): [number, number] {
  const s = v == null ? '' : String(v)
  const dot = s.indexOf('.')
  const maj = Number(dot < 0 ? s : s.slice(0, dot))
  const rawMin = dot < 0 ? 0 : Number(s.slice(dot + 1))
  const min = Number.isFinite(rawMin) ? rawMin : 0
  if (!Number.isFinite(maj) || (maj === 0 && !min)) return [Number.POSITIVE_INFINITY, 0]
  return [maj, min]
}

/* Display form of a channel number: "" for unnumbered channels so
 * views never show a literal "0", otherwise the wire value as-is
 * ("12", "10.1"). */
export function formatChannelNumber(v: unknown): string {
  return channelNumberParts(v)[0] === Number.POSITIVE_INFINITY ? '' : String(v)
}

/* Direction-agnostic ascending comparator: negative when a sorts
 * before b. Callers apply the sort direction. Unnumbered channels
 * sort after every numbered one (so first when the caller flips
 * the direction). */
export function channelNumberCompare(a: unknown, b: unknown): number {
  const [amaj, amin] = channelNumberParts(a)
  const [bmaj, bmin] = channelNumberParts(b)
  if (amaj !== bmaj) return amaj < bmaj ? -1 : 1
  return amin - bmin
}
