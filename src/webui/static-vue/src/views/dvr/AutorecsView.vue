<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * DVR Autorecs view — auto-recording rules that match against EPG
 * broadcasts (title regex, fulltext, channel, weekdays, time window,
 * content type, season/year ranges, star rating, etc.).
 *
 * Unlike the four `dvr_entry` sub-tabs, this binds to a different
 * idnode class — `dvrautorec` (`src/dvr/dvr_autorec.c`). Endpoint is
 * `dvr/autorec/grid`; create endpoint `dvr/autorec`.
 *
 * This is the FLAT half of the split navigation: the
 * server-side grid returns only rules without an expression, and the
 * editor carries only the classic flat fields. Expression-bearing
 * rules live in the sibling SmartAutorecsView (`grid_smart`); the
 * Convert action is the one-way door between the two.
 *
 * Toolbar is the framework default — Add / Edit / Delete with no
 * custom buttons. ExtJS `dvr.js:1100-1112` doesn't define a `tbar:`
 * or `selected:` callback for autorec, so the framework's standard
 * Add (always), Edit (single-row), Delete (≥1) are the full set.
 *
 * Edit list is admin-aware and matches dvr.js:1048-1050 modulo
 * dedup: ExtJS includes `dedup` in the list as an alias for `record`
 * (a column-display key, not a real property). We use only `record`
 * since that's the actual idnode field.
 *
 * Default sort: name ASC (dvr.js:1117-1118).
 */
import { computed } from 'vue'
import IdnodeGrid from '@/components/IdnodeGrid.vue'
import { useIdnodeClassStore } from '@/stores/idnodeClass'
import ActionMenu from '@/components/ActionMenu.vue'
import IdnodeEditor from '@/components/IdnodeEditor.vue'
import StartWindowRangePicker from '@/components/idnode-fields/StartWindowRangePicker.vue'
import type { ColumnDef } from '@/types/column'
import type { BaseRow } from '@/types/grid'
import type { ActionDef } from '@/types/action'
import { apiCall } from '@/api/client'
import { apiErrorMessage } from '@/utils/apiErrorMessage'
import { useConfirmDialog } from '@/composables/useConfirmDialog'
import { useErrorDialog } from '@/composables/useErrorDialog'
import { useDvrRulesView } from '@/composables/useDvrRulesView'
import { AUTOREC_FIELDS, withServerPriEnum } from './dvrFieldDefs'
import { adminAwareEditList } from './dvrToolbarHelpers'
import { useI18n } from '@/composables/useI18n'

const { t } = useI18n()
const confirmDialog = useConfirmDialog()
const errorDialog = useErrorDialog()

/* Combined time-window picker for the (start, start_window) field
 * pair — see StartWindowRangePicker.vue. Listed once in the editor's
 * fieldGroups; IdnodeEditor renders the picker at start's section
 * position and suppresses start_window's per-field row. The grid +
 * inline-cell-edit paths continue to use the per-field IdnodeFieldEnum
 * renderer (fieldGroups is scoped to the drawer surface). */
const AUTOREC_FIELD_GROUPS = [
  {
    keys: ['start', 'start_window'] as const,
    component: StartWindowRangePicker,
  },
] as const

/* Column set from dvr.js:1113-1115. The list there mixes `record`
 * and `dedup` (display alias only) — we ship `record` once.
 *
 * Every column gets `editable: true`. IdnodeGrid's
 * `isInlineEditable` gate enforces the type-support filter
 * (drops time / multi-select / langstr / multiline / password
 * / unsupported primitives), so liberal opt-in is safe — only
 * columns whose underlying prop type the cell editors support
 * actually surface as editable. Mirrors Classic's
 * EditorGridPanel which lets every non-rdonly cell into edit
 * mode by default. */
const cols: ColumnDef[] = [
  /* Basic */
  { field: 'enabled', ...AUTOREC_FIELDS.enabled, editable: true },
  { field: 'name', ...AUTOREC_FIELDS.name, editable: true },
  { field: 'title', ...AUTOREC_FIELDS.title, editable: true },
  { field: 'fulltext', ...AUTOREC_FIELDS.fulltext, editable: true },
  { field: 'mergetext', ...AUTOREC_FIELDS.mergetext, editable: true },
  { field: 'channel', ...AUTOREC_FIELDS.channel, editable: true },
  { field: 'tag', ...AUTOREC_FIELDS.tag, editable: true },
  { field: 'start', ...AUTOREC_FIELDS.start, editable: true },
  { field: 'start_window', ...AUTOREC_FIELDS.start_window, editable: true },
  { field: 'weekdays', ...AUTOREC_FIELDS.weekdays, editable: true },
  { field: 'minduration', ...AUTOREC_FIELDS.minduration, editable: true },
  { field: 'maxduration', ...AUTOREC_FIELDS.maxduration, editable: true },

  /* Advanced — server's PO_ADVANCED filter gates these on basic users */
  { field: 'record', ...AUTOREC_FIELDS.record, editable: true },
  { field: 'btype', ...AUTOREC_FIELDS.btype, editable: true },
  { field: 'content_type', ...AUTOREC_FIELDS.content_type, editable: true },
  { field: 'cat1', ...AUTOREC_FIELDS.cat1, editable: true },
  { field: 'cat2', ...AUTOREC_FIELDS.cat2, editable: true },
  { field: 'cat3', ...AUTOREC_FIELDS.cat3, editable: true },
  { field: 'star_rating', ...AUTOREC_FIELDS.star_rating, editable: true },
  { field: 'pri', ...AUTOREC_FIELDS.pri, editable: true },
  { field: 'directory', ...AUTOREC_FIELDS.directory, editable: true },
  { field: 'config_name', ...AUTOREC_FIELDS.config_name, editable: true },

  /* Expert */
  { field: 'minseason', ...AUTOREC_FIELDS.minseason, editable: true },
  { field: 'maxseason', ...AUTOREC_FIELDS.maxseason, editable: true },
  { field: 'minyear', ...AUTOREC_FIELDS.minyear, editable: true },
  { field: 'maxyear', ...AUTOREC_FIELDS.maxyear, editable: true },
  { field: 'owner', ...AUTOREC_FIELDS.owner, editable: true },
  { field: 'creator', ...AUTOREC_FIELDS.creator, editable: true },
  { field: 'comment', ...AUTOREC_FIELDS.comment, editable: true },
  { field: 'serieslink', ...AUTOREC_FIELDS.serieslink, editable: true },
]

/* Priority filter options from the class metadata, which the server
 * localizes. See withServerPriEnum in dvrFieldDefs.ts. */
const idnodeClass = useIdnodeClassStore()
const gridCols = computed(() => withServerPriEnum(cols, idnodeClass.get('dvrautorec')))

/* Edit-list segments — match dvr.js:1048-1050 (admin: enabled +
 * extras + <base> + admin extras + retention/removal/maxcount/
 * maxsched; non-admin: same minus the admin extras). `pri` appears
 * in both <base> and the trailing extras in ExtJS, but the server
 * treats duplicates as one. */
const EDITOR_LIST_BASE =
  'name,title,fulltext,mergetext,channel,start,start_window,weekdays,' +
  'record,tag,btype,content_type,cat1,cat2,cat3,minduration,maxduration,' +
  'minyear,maxyear,minseason,maxseason,star_rating,directory,config_name,' +
  'pri,serieslink,comment'

/* Edit list — admin-aware via shared helper. */
const editList = adminAwareEditList({
  head: 'enabled,start_extra,stop_extra',
  base: EDITOR_LIST_BASE,
  adminExtra: 'owner,creator',
  tail: 'retention,removal,maxcount,maxsched',
})

/* Editor + delete + Add/Edit/Delete toolbar wiring — see
 * useDvrRulesView.ts. createList is the bare base (no enabled /
 * extras / admin / retention); server fills enabled=true and
 * computes owner/creator from the request. */
const {
  editingUuid,
  editingUuids,
  creatingBase,
  gridRef,
  editorLevel,
  editorList,
  openEditor,
  closeEditor,
  flipToEdit,
  buildActions,
} = useDvrRulesView({
  createBase: 'dvr/autorec',
  editList,
  createList: EDITOR_LIST_BASE,
  confirmText: t('Do you really want to delete the selected autorec entries?'),
  addTooltip: t('Add a new autorec entry'),
})

/*
 * Flat-to-smart conversion. The converter lives in
 * the server (`dvr/autorec/convert`): dry-run first for the warnings,
 * confirm — the dialog names the backup copy and the revert path —
 * then apply and refetch. The apply is atomic server-side and leaves
 * a disabled backup copy of the rule in this grid; converting is a
 * complete action, not the first half of an edit, so no editor opens
 * and no view switch happens. The converted rule leaves this grid
 * for the Smart autorecs view, where the ordinary Edit action awaits.
 *
 * The refetch is explicit because the Comet change notification only
 * patches loaded rows in place — it can neither remove a row whose
 * grid membership changed (this endpoint filters smart entries out)
 * nor add the backup row.
 */
async function convertToSmart(row: BaseRow, clearSelection: () => void) {
  /* i18n: new strings throughout the convert flow */
  try {
    const dry = await apiCall<{ expression?: string; error?: string; warnings?: string[] }>(
      'dvr/autorec/convert', { uuid: row.uuid, dry_run: 1 })
    if (dry.error) {
      void errorDialog.show({ title: t('Convert failed'), message: dry.error })
      return
    }
    /* the dialog shows what the rule becomes before anything is
     * written: the generated expression, then the dry-run warnings */
    const ok = await confirmDialog.askWithDetail(
      t('Replace the matching fields of this rule with an equivalent smart expression? ' +
        'The rule moves to the Smart autorecs view. A disabled backup copy of the ' +
        'original rule stays behind in this view; to revert later, delete the smart ' +
        'rule and re-enable the backup.'),
      {
        detail: dry.expression,
        items: dry.warnings ?? [],
        header: t('Convert to smart autorec'),
        acceptLabel: t('Convert'),
        rejectLabel: t('Cancel'),
      })
    if (!ok) return
    /* the apply reports a refusal the same way the dry run does, and
     * the rule may have changed between the two calls */
    const res = await apiCall<{ error?: string }>('dvr/autorec/convert', { uuid: row.uuid })
    if (res.error) {
      void errorDialog.show({ title: t('Convert failed'), message: res.error })
      return
    }
    clearSelection()
    await gridRef.value?.store?.fetch()
  } catch (e) {
    void errorDialog.show({ title: t('Convert failed'), message: apiErrorMessage(e) })
  }
}

/* Toolbar = the framework Add/Edit/Delete plus Convert, enabled on a
 * single selected rule. Every rule here is flat (the grid endpoint
 * filters smart entries out, so the old per-row expression check is
 * structural now), and single-selection is the whole gate. */
function autorecActions(selection: BaseRow[], clearSelection: () => void): ActionDef[] {
  const row = selection.length === 1 ? selection[0] : null
  const convert: ActionDef = {
    id: 'convert',
    label: t('Convert to smart'),
    tooltip: t('Replace the matching fields with an equivalent smart expression; a disabled backup copy stays behind'),
    disabled: row == null,
    onClick: () => {
      if (row) void convertToSmart(row, clearSelection)
    },
  }
  return [...buildActions(selection, clearSelection), convert]
}
</script>

<template>
  <IdnodeGrid
    ref="gridRef"
    endpoint="dvr/autorec/grid"
    help-page="class/dvrautorec"
    :columns="gridCols"
    store-key="dvr-autorec"
    :default-sort="{ key: 'name', dir: 'ASC' }"
    :virtual-scroller-options="{ itemSize: 36, lazy: false }"
    :count-label="t('Autorecs')"
    edit-mode="cell"
    class="autorec__grid"
    @row-dblclick="(row) => openEditor([row])"
  >
    <template #empty>
      <p class="autorec__empty">
        {{ t('No autorec entries. Click Add to schedule recordings against EPG broadcasts.') }}
      </p>
    </template>
    <template #toolbarActions="{ selection, clearSelection }">
      <ActionMenu :actions="autorecActions(selection, clearSelection)" />
    </template>
  </IdnodeGrid>
  <IdnodeEditor
    :uuid="editingUuid"
    :uuids="editingUuids"
    :create-base="creatingBase"
    :level="editorLevel"
    :list="editorList"
    :title="creatingBase ? t('Add Autorec') : t('Edit Autorec')"
    :inline-enum-multi-fields="['weekdays']"
    :field-groups="AUTOREC_FIELD_GROUPS"
    @close="closeEditor"
    @created="flipToEdit"
  />
</template>

<style scoped>
.autorec__grid {
  flex: 1 1 auto;
  min-height: 0;
}

.autorec__empty {
  color: var(--tvh-text-muted);
}
</style>
