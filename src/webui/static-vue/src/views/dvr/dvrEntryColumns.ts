// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * dvrEntryColumns — column-array factory for the DVR entry-list
 * views (Finished / Failed / Removed; Upcoming has its own
 * shape with `start` / `stop` instead of `start_real` / `stop_real`,
 * and includes `enabled` + `pri`, so it doesn't share this builder).
 *
 * The three views differ only in which optional columns they
 * include:
 *
 *   Finished  → play, filesize, playcount, filename
 *   Failed    → play, filesize, playcount, filename, status
 *   Removed   → status   (no play / filesize / playcount /
 *                         filename because the file is gone)
 *
 * All three lead with the recording state icon (`sched_status`,
 * DvrStateCell) and the info icon that opens the recording details,
 * as Classic's dvrRowActions column does.
 *
 * The Basic / Advanced / Expert grouping (controlled server-side
 * via PO_ADVANCED / PO_EXPERT) and the per-field config
 * (sortable / filterType / width / minVisible / format) come
 * from the shared DVR_FIELDS map.
 */
import type { ColumnDef } from '@/types/column'
import type { BaseRow } from '@/types/grid'
import InfoCell from '@/components/InfoCell.vue'
import PlayCell from '@/components/PlayCell.vue'
import { t } from '@/composables/useI18n'
import { DVR_FIELDS } from './dvrFieldDefs'

export interface DvrEntryColumnsOpts {
  /** Opens the recording details of a row. Adds the info icon
   *  right after the state icon (Classic's "Details" column,
   *  `dvr.js` dvrRowActions). */
  details?: (row: BaseRow) => void
  /** Per-row Play icon right after the state icon (Classic's Play
   *  column on Finished and Failed, `dvr.js:812-823, 932-944`). */
  play?: boolean
  status?: boolean
  filesize?: boolean
  playcount?: boolean
  filename?: boolean
  /** Field IDs to upgrade from `minVisible: 'desktop'` to
   *  `'phone'`. Used by views that want to surface a
   *  desktop-default field on the phone-card (e.g. FinishedView
   *  pulling `filesize` and `duration` into the card so the user
   *  sees recording size at a glance, FailedView promoting
   *  `status` for the failure-reason trailer). The shared
   *  `phoneOrder` defaults in `DVR_FIELDS` already place each
   *  field correctly; this just toggles visibility. */
  phoneFields?: string[]
}

/* Per-row Play icon. Synthetic column — matches Classic's
 * Play column on DVR Finished and Failed. Disabled for
 * rows with no on-disk file (rerecord / cleanup case, or a
 * failed recording that never wrote anything). `hideHeaderLabel`
 * keeps the header icon-only while the column picker / screen
 * reader / hover tooltip see "Play". */
export function dvrPlayColumn(): ColumnDef {
  return {
    field: '_play',
    label: t('Play'),
    hideHeaderLabel: true,
    width: 40,
    sortable: false,
    cellComponent: PlayCell,
    playPath: 'dvrfile',
    playTitle: (r) => {
      const title = String(r.disp_title ?? '')
      const ep = String(r.episode_disp ?? '')
      return ep ? `${title} / ${ep}` : title
    },
    playEnabled: (r) => typeof r.filesize === 'number' && r.filesize > 0,
  }
}

/* Per-row info icon that opens the recording details drawer.
 * Synthetic column, the second half of Classic's "Details" column
 * (the first half is the state icon). Icon-only header, like Play.
 * Desktop only: a phone card is one button, and a button inside it
 * would nest two controls. Phones use the toolbar action instead
 * (`dvrDetailsAction` in dvrToolbarHelpers.ts). */
export function dvrDetailsColumn(onInfo: (row: BaseRow) => void): ColumnDef {
  return {
    field: '_details',
    label: t('Details'),
    hideHeaderLabel: true,
    width: 40,
    sortable: false,
    cellComponent: InfoCell,
    infoLabel: t('Recording details'),
    onInfo,
  }
}

export function dvrEntryColumns(
  kodiFmt: (v: unknown) => string,
  opts: DvrEntryColumnsOpts = {},
): ColumnDef[] {
  /* Single declarative spread — conditional segments expand to []
   * when their flag is off. Keeps the array build linear so the
   * Basic / Advanced / Expert grouping reads top-to-bottom. */
  const cols: ColumnDef[] = [
    /* Leading state icon — Classic's dvrRowActions column. */
    { field: 'sched_status', ...DVR_FIELDS.sched_status },
    /* The info icon belongs to the same Classic column. */
    ...(opts.details ? [dvrDetailsColumn(opts.details)] : []),
    /* Play after them, Classic's lcol order. */
    ...(opts.play ? [dvrPlayColumn()] : []),
    /* Basic */
    { field: 'disp_title', ...DVR_FIELDS.disp_title, format: kodiFmt },
    { field: 'disp_extratext', ...DVR_FIELDS.disp_extratext, format: kodiFmt },
    { field: 'episode_disp', ...DVR_FIELDS.episode_disp },
    /* Use the UUID-bearing `channel` column (not the snapshotted
     * `channelname`) so drill-down + clustering work for live
     * channels; EnumNameCell's `fallbackField: 'channelname'`
     * preserves orphan recordings' display when the source
     * channel has been deleted. */
    { field: 'channel', ...DVR_FIELDS.channel },
    { field: 'start_real', ...DVR_FIELDS.start_real },
    { field: 'stop_real', ...DVR_FIELDS.stop_real },
    { field: 'duration', ...DVR_FIELDS.duration },
    ...(opts.filesize ? [{ field: 'filesize', ...DVR_FIELDS.filesize }] : []),
    ...(opts.status ? [{ field: 'status', ...DVR_FIELDS.status }] : []),
    { field: 'comment', ...DVR_FIELDS.comment },

    /* Advanced — server-gated by PO_ADVANCED on basic users */
    ...(opts.playcount ? [{ field: 'playcount', ...DVR_FIELDS.playcount }] : []),
    { field: 'config_name', ...DVR_FIELDS.config_name },
    { field: 'copyright_year', ...DVR_FIELDS.copyright_year },

    /* Expert — server-gated by PO_EXPERT */
    { field: 'owner', ...DVR_FIELDS.owner },
    { field: 'creator', ...DVR_FIELDS.creator },
    { field: 'errors', ...DVR_FIELDS.errors },
    { field: 'data_errors', ...DVR_FIELDS.data_errors },
    ...(opts.filename ? [{ field: 'filename', ...DVR_FIELDS.filename }] : []),
  ]
  if (!opts.phoneFields?.length) return cols
  const upgradeSet = new Set(opts.phoneFields)
  return cols.map((c) =>
    upgradeSet.has(c.field) ? { ...c, minVisible: 'phone' } : c,
  )
}
