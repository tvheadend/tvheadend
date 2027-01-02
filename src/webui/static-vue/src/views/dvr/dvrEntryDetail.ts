// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * dvrEntryDetail — one DVR entry as the recording details drawer
 * shows it.
 *
 * The grids load a handful of columns. The description, the image,
 * the credits and the rule that created the entry are not among
 * them, so the drawer loads the entry itself with `api/idnode/load`
 * and an explicit `list`, as Classic's details window does
 * (`static/app/dvr.js`, `tvheadend.dvrDetails`). With a `list` the
 * server returns every named property, PO_NOUI and PO_HIDDEN ones
 * included, at every view level.
 *
 * Classic reads some values by their position in the reply. This
 * reads them by id, so the order of the list does not matter.
 */
import { apiCall } from '@/api/client'

/* Property ids of `dvr_entry_class` (`src/dvr/dvr_db.c`). */
export const DVR_DETAIL_FIELDS = [
  'disp_title',
  'disp_subtitle',
  'disp_summary',
  'disp_description',
  'episode_disp',
  'season_number',
  'season_count',
  'episode_number',
  'episode_count',
  'part_number',
  'part_count',
  'channelname',
  'channel_icon',
  'start_real',
  'stop_real',
  'duration',
  'sched_status',
  'status',
  'filesize',
  'filename',
  'comment',
  'autorec_caption',
  'timerec_caption',
  'duplicate',
  'image',
  'fanart_image',
  'copyright_year',
  'first_aired',
  'age_rating',
  'rating_label',
  'rating_icon',
  'genre',
  'category',
  'keyword',
  'credits',
  'broadcast',
] as const

export interface DvrEntryDetail {
  uuid: string
  title: string
  subtitle: string
  summary: string
  description: string
  episode: string
  seasonNumber: number
  seasonCount: number
  episodeNumber: number
  episodeCount: number
  partNumber: number
  partCount: number
  channelName: string
  channelIcon: string
  /* Start and stop with the padding, epoch seconds. */
  start: number
  stop: number
  /* Seconds. */
  duration: number
  /* State token ("scheduled", "recording", "completed", …). */
  schedStatus: string
  /* The server's localized status text. */
  status: string
  /* Bytes. 0 when there is no file. */
  fileSize: number
  fileName: string
  comment: string
  autorecCaption: string
  timerecCaption: string
  /* Start of the broadcast this entry is a rerun of, epoch seconds.
   * 0 when the entry is not a duplicate. */
  duplicateOf: number
  image: string
  fanartImage: string
  copyrightYear: number
  /* Epoch seconds, 0 when unknown. */
  firstAired: number
  /* Minimum recommended age in years, 0 when unknown. */
  ageRating: number
  ratingLabel: string
  ratingIcon: string
  /* ETSI content type codes. */
  genre: number[]
  category: string[]
  keyword: string[]
  /* Name to role, as the EPG event carries it. */
  credits: Record<string, string>
  /* EPG event id. 0 once the event is gone from the EPG. */
  broadcast: number
}

interface IdnodeParam {
  id: string
  value?: unknown
}

interface IdnodeLoadResponse {
  entries?: { uuid?: string; params?: IdnodeParam[] }[]
}

function str(v: unknown): string {
  return typeof v === 'string' ? v : ''
}

function num(v: unknown): number {
  return typeof v === 'number' && Number.isFinite(v) ? v : 0
}

function strList(v: unknown): string[] {
  if (!Array.isArray(v)) return []
  return v.filter((x): x is string => typeof x === 'string' && x !== '')
}

function numList(v: unknown): number[] {
  if (!Array.isArray(v)) return []
  return v.filter((x): x is number => typeof x === 'number')
}

function strMap(v: unknown): Record<string, string> {
  if (!v || typeof v !== 'object' || Array.isArray(v)) return {}
  const out: Record<string, string> = {}
  for (const [k, val] of Object.entries(v as Record<string, unknown>)) {
    if (typeof val === 'string') out[k] = val
  }
  return out
}

export function parseDvrEntryDetail(uuid: string, params: IdnodeParam[]): DvrEntryDetail {
  const byId = new Map<string, unknown>()
  for (const p of params) byId.set(p.id, p.value)
  return {
    uuid,
    title: str(byId.get('disp_title')),
    subtitle: str(byId.get('disp_subtitle')),
    summary: str(byId.get('disp_summary')),
    description: str(byId.get('disp_description')),
    episode: str(byId.get('episode_disp')),
    seasonNumber: num(byId.get('season_number')),
    seasonCount: num(byId.get('season_count')),
    episodeNumber: num(byId.get('episode_number')),
    episodeCount: num(byId.get('episode_count')),
    partNumber: num(byId.get('part_number')),
    partCount: num(byId.get('part_count')),
    channelName: str(byId.get('channelname')),
    channelIcon: str(byId.get('channel_icon')),
    start: num(byId.get('start_real')),
    stop: num(byId.get('stop_real')),
    duration: num(byId.get('duration')),
    schedStatus: str(byId.get('sched_status')),
    status: str(byId.get('status')),
    fileSize: num(byId.get('filesize')),
    fileName: str(byId.get('filename')),
    comment: str(byId.get('comment')),
    autorecCaption: str(byId.get('autorec_caption')),
    timerecCaption: str(byId.get('timerec_caption')),
    duplicateOf: num(byId.get('duplicate')),
    image: str(byId.get('image')),
    fanartImage: str(byId.get('fanart_image')),
    copyrightYear: num(byId.get('copyright_year')),
    firstAired: num(byId.get('first_aired')),
    ageRating: num(byId.get('age_rating')),
    ratingLabel: str(byId.get('rating_label')),
    ratingIcon: str(byId.get('rating_icon')),
    genre: numList(byId.get('genre')),
    category: strList(byId.get('category')),
    keyword: strList(byId.get('keyword')),
    credits: strMap(byId.get('credits')),
    broadcast: num(byId.get('broadcast')),
  }
}

/* Null when the server knows no such entry, for example one that
 * was deleted while its row was still on screen. */
export async function loadDvrEntryDetail(uuid: string): Promise<DvrEntryDetail | null> {
  const resp = await apiCall<IdnodeLoadResponse>('idnode/load', {
    uuid,
    list: DVR_DETAIL_FIELDS.join(','),
  })
  const params = resp.entries?.[0]?.params
  if (!Array.isArray(params)) return null
  return parseDvrEntryDetail(uuid, params)
}
