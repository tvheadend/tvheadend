// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * useDvrDetails — state of the recording details drawer
 * (DvrEntryDrawer) for one DVR entry grid.
 *
 * Holds the uuid of the entry on show and steps through the rows of
 * the grid in the order the grid shows them, like the previous and
 * next buttons of Classic's details window.
 *
 * `grid` is a getter, read when a step is taken. A view can so call
 * this before the composable that hands it the grid ref.
 *
 * `closeWhen` tells whether another drawer of the view is open: its
 * editor, or the EPG event drawer in Upcoming. The details close
 * when it opens, whether from the drawer's own Edit, a double click
 * on a row or the toolbar. One drawer at a time: the editor is
 * modal, so the details would sit unreachable under its mask, and
 * the EPG event drawer takes the same place on screen.
 */
import { computed, ref, watch, type ComputedRef, type Ref } from 'vue'
import type { BaseRow } from '@/types/grid'

/* What this needs of an IdnodeGrid instance: the rows in the order
 * the grid shows them. With grouping on that is by group first, so
 * a step stays within the group the user is looking at. */
interface DetailsGrid {
  displayedEntries?: BaseRow[]
  effectiveEntries?: BaseRow[]
}

export interface DvrDetailsHandle {
  /* Null while the drawer is closed. */
  detailUuid: Ref<string | null>
  canPrevious: ComputedRef<boolean>
  canNext: ComputedRef<boolean>
  openDetails: (row: BaseRow) => void
  closeDetails: () => void
  previousDetails: () => void
  nextDetails: () => void
}

export function useDvrDetails(
  grid: () => unknown,
  closeWhen?: () => boolean,
): DvrDetailsHandle {
  const detailUuid = ref<string | null>(null)

  /* The control that last opened the drawer: the info icon of a row
   * or the toolbar. Focus goes back to it on close, so a keyboard
   * user is not left at the top of the page. */
  let opener: HTMLElement | null = null

  function rows(): BaseRow[] {
    const g = grid() as DetailsGrid | null | undefined
    return g?.displayedEntries ?? g?.effectiveEntries ?? []
  }

  /* -1 when the entry is not among the rows, for example after it
   * moved from Upcoming to Finished. Both steps are then off. */
  const index = computed(() => {
    const uuid = detailUuid.value
    return uuid === null ? -1 : rows().findIndex((r) => r.uuid === uuid)
  })

  const canPrevious = computed(() => index.value > 0)
  const canNext = computed(() => index.value >= 0 && index.value < rows().length - 1)

  function openDetails(row: BaseRow): void {
    const uuid = row.uuid
    if (typeof uuid !== 'string' || !uuid) return
    const active = document.activeElement
    if (active instanceof HTMLElement && active !== document.body) {
      /* Not a control inside the drawer, which is gone on close. */
      if (!active.closest('.dvr-entry-drawer__root')) opener = active
    } else if (detailUuid.value === null) {
      opener = null
    }
    detailUuid.value = uuid
  }

  function closeDetails(): void {
    if (detailUuid.value === null) return
    detailUuid.value = null
    const el = opener
    opener = null
    /* The row may be gone, or the grid may have drawn it again. */
    if (el?.isConnected) el.focus()
  }

  if (closeWhen) {
    watch(closeWhen, (open) => {
      if (open) closeDetails()
    })
  }

  function step(delta: -1 | 1): void {
    if (index.value < 0) return
    const uuid = rows()[index.value + delta]?.uuid
    if (typeof uuid === 'string' && uuid) detailUuid.value = uuid
  }

  return {
    detailUuid,
    canPrevious,
    canNext,
    openDetails,
    closeDetails,
    previousDetails: () => step(-1),
    nextDetails: () => step(1),
  }
}
