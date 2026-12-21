<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * DVR Failed view — read-only grid of recordings that errored out
 * (lost signal, scheduling collision, disk full, etc.).
 *
 * Mounts <IdnodeGrid> against `dvr/entry/grid_failed`. The per-tab
 * editor list is admin-aware.
 *
 * Differs from Finished in three ways worth flagging:
 *   1. Includes the `status` column — failure-reason text emitted by
 *      the recording subsystem (dvr_db.c). Sits at Basic level since
 *      it's the most useful info on a Failed entry.
 *   2. Default sort `start_real DESC` — newest failures first.
 *      Failed entries pile up over time and the
 *      most recent failure is what the user typically came to triage.
 *   3. Re-record and Move-to-finished are gated on selection count
 *      ONLY (not filesize > 0). Only Download is file-gated. See
 *      failedActions.ts.
 *
 * Toolbar order: Edit, Delete, Re-record, Move to finished,
 * Download.
 *
 * Per-row Play icon follows the state icon, same as Finished, so a partial recording can be
 * checked before it is re-recorded or deleted.
 */
import IdnodeGrid from '@/components/IdnodeGrid.vue'
import ActionMenu from '@/components/ActionMenu.vue'
import IdnodeEditor from '@/components/IdnodeEditor.vue'
import DvrEntryDrawer from './DvrEntryDrawer.vue'
import type { BaseRow } from '@/types/grid'
import { serverUrl } from '@/utils/base'
import { useAccessStore } from '@/stores/access'
import { useBulkAction } from '@/composables/useBulkAction'
import { useDvrListView } from '@/composables/useDvrListView'
import { computed } from 'vue'
import { buildFailedActions } from './failedActions'
import { dvrDetailsAction } from './dvrToolbarHelpers'
import { dvrEntryColumns } from './dvrEntryColumns'
import { DVR_GROUPABLE_FIELDS } from './dvrFieldDefs'
import { useI18n } from '@/composables/useI18n'

const { t } = useI18n()

const access = useAccessStore()

/* Edit list — admin-aware. Smaller than Finished's because most
 * fields are computed/read-only on a failed recording. */
const editList = computed(() =>
  access.data?.admin ? 'playcount,retention,removal,owner,comment' : 'retention,removal,comment',
)

const {
  kodiFmt,
  editingUuid,
  editingUuids,
  gridRef,
  editorLevel,
  openEditor,
  closeEditor,
  detailUuid,
  canPrevious,
  canNext,
  openDetails,
  closeDetails,
  previousDetails,
  nextDetails,
  editFromDetails,
} = useDvrListView({
  editList,
  urlSync: true,
})

/* Column set — adds `status` to the entry-list
 * baseline; includes the Play icon and filesize / playcount /
 * filename like Finished.
 *
 * `phoneFields: ['status']` promotes the failure-reason text to
 * the phone-card. Its phoneOrder of 99 in DVR_FIELDS parks it as
 * the trailing odd-positioned secondary, so it lands as a full-
 * width row at the bottom of the card — giving the failure
 * reason the room a 2-up cell wouldn't. */
const cols = dvrEntryColumns(kodiFmt, {
  details: openDetails,
  play: true,
  status: true,
  filesize: true,
  playcount: true,
  filename: true,
  phoneFields: ['status'],
})

/* Bulk-action handles — see useBulkAction.ts for the shared
 * apiCall + confirm + try/catch + inflight boilerplate.
 *
 * Delete carries a two-line message, longer than the standard
 * idnode delete because it explicitly notes the file will be removed
 * (`\n\n` separates the two lines).
 *
 * Re-record and Move-to-finished are non-destructive → no confirm
 * dialog. */
const remove = useBulkAction({
  endpoint: 'idnode/delete',
  confirmText: t(
    'Do you really want to delete the selected recordings?\n\nThe associated file will be removed from storage.',
  ),
  confirmSeverity: 'danger',
  failPrefix: t('Failed to delete'),
})
const rerecord = useBulkAction({
  endpoint: 'dvr/entry/rerecord/toggle',
  failPrefix: t('Failed to toggle re-record'),
})
const moveToFinished = useBulkAction({
  endpoint: 'dvr/entry/move/finished',
  failPrefix: t('Failed to move to finished'),
})

/* Download opens /dvrfile/<uuid> in a new tab; same path-construction
 * rationale as Finished (dvr_entry's `url` property is PO_NOUI per
 * dvr_db.c:4965 so absent from default idnode serialisation; we build
 * from uuid directly, matching the form dvr_db.c:4139 emits plus a
 * leading slash so the browser doesn't resolve it relative to the
 * SPA's location). */
function downloadSelection(selected: BaseRow[]) {
  if (selected.length === 0) return
  const uuid = selected[0].uuid
  if (typeof uuid !== 'string' || !uuid) return
  globalThis.open(serverUrl(`dvrfile/${uuid}`), '_blank')
}
</script>

<template>
  <IdnodeGrid
    ref="gridRef"
    endpoint="dvr/entry/grid_failed"
    help-page="class/dvrentry"
    :columns="cols"
    store-key="dvr-failed"
    :default-sort="{ key: 'start_real', dir: 'DESC' }"
    :virtual-scroller-options="{ itemSize: 36, lazy: false }"
    count-label="recordings"
    :groupable-fields="DVR_GROUPABLE_FIELDS"
    class="failed__grid"
    @row-dblclick="(row) => openEditor([row])"
  >
    <template #empty>
      <p class="failed__empty">{{ t('No failed recordings.') }}</p>
    </template>
    <template #toolbarActions="{ selection, clearSelection }">
      <ActionMenu
        :actions="
          buildFailedActions({
            selection,
            clearSelection,
            deleting: remove.inflight.value,
            rerecording: rerecord.inflight.value,
            moving: moveToFinished.inflight.value,
            onEdit: openEditor,
            onDelete: remove.run,
            onDownload: downloadSelection,
            onRerecord: rerecord.run,
            onMoveToFinished: moveToFinished.run,
          }).concat(dvrDetailsAction(selection, openDetails))
        "
      />
    </template>
  </IdnodeGrid>
  <IdnodeEditor
    :uuid="editingUuid"
    :uuids="editingUuids"
    :level="editorLevel"
    :list="editList"
    :title="t('Edit Recording')"
    @close="closeEditor"
  />
  <DvrEntryDrawer
    :uuid="detailUuid"
    :level="editorLevel"
    :can-previous="canPrevious"
    :can-next="canNext"
    @close="closeDetails"
    @edit="editFromDetails"
    @previous="previousDetails"
    @next="nextDetails"
  />
</template>

<style scoped>
.failed__grid {
  flex: 1 1 auto;
  min-height: 0;
}

.failed__empty {
  color: var(--tvh-text-muted);
}
</style>
