// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * useDvrListView — shared script-setup glue for the DVR
 * entry-list views (Finished / Failed / Removed; Upcoming uses
 * the same shape but its create-aware editor lives outside this
 * composable).
 *
 * Each consumer view differs only in column set + action handles
 * + endpoint + editList. The setup work everyone shares — kodi
 * text formatter wired to the access flag, editor-drawer state
 * via useEditorMode, the recording details drawer state via
 * useDvrDetails — collapses to one call.
 *
 * Returns the editor state spread directly so consumers reach
 * `editingUuid`, `openEditor`, etc. without an extra `.editor`
 * level. `kodiFmt` is the per-cell formatter the column array
 * passes to text columns. The view declares its own access store
 * binding (separate `useAccessStore()` call) — needed for the
 * admin-aware editList computed AND avoids a destructure-order
 * trap, since the editList factory often closes over `access`
 * and that closure runs synchronously inside this composable.
 */
import type { ComputedRef, Ref } from 'vue'
import { useAccessStore } from '@/stores/access'
import { useDvrDetails } from './useDvrDetails'
import { useEditorMode } from './useEditorMode'
import { makeKodiPlainFmt } from '@/views/epg/kodiText'

export function useDvrListView(opts: {
  editList: Ref<string> | ComputedRef<string>
  urlSync?: boolean
}) {
  const access = useAccessStore()
  const kodiFmt = makeKodiPlainFmt(() => !!access.data?.label_formatting)
  const editor = useEditorMode({
    editList: opts.editList,
    urlSync: opts.urlSync ?? false,
  })
  const details = useDvrDetails(
    () => editor.gridRef.value,
    () => editor.editingUuid.value !== null || editor.editingUuids.value !== null,
  )
  /* Edit from the details drawer. Closing the details first puts the
   * focus back on their opener, which the editor then returns to. */
  function editFromDetails(uuid: string) {
    details.closeDetails()
    editor.openEditor([{ uuid }])
  }
  return {
    kodiFmt,
    ...editor,
    ...details,
    editFromDetails,
  }
}
