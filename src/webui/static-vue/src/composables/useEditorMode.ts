// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * useEditorMode — shared state + handlers for the Add/Edit/Delete
 * drawer pattern that DVR sub-views (and any future grid+editor
 * pair) repeat.
 *
 * Until this composable existed, every DVR sub-view that owned an
 * IdnodeEditor drawer (Upcoming, Autorecs, Timers — the ones with
 * a "create" path; plus Finished, Failed, Removed in their edit-
 * only variant) re-declared the same six pieces of state +
 * handlers:
 *
 *   - `editingUuid: Ref<string | null>`         which row is being edited
 *   - `creatingBase: Ref<string | null>`        non-null = create mode against this base
 *   - `gridRef: Ref<{ editorLevel } | null>`    template-ref into IdnodeGrid for level pull-through
 *   - `editorLevel: ComputedRef<UiLevel>`       current level (grid → editor)
 *   - `editorList: ComputedRef<string>`         active field-list (edit vs create)
 *   - `openEditor / openCreate / closeEditor`   the three state-mutators
 *
 * Extracted because the same shape was repeated across UpcomingView,
 * AutorecsView, and TimersView (the create-mode variant; the
 * edit-only variant in Finished/Failed/Removed is smaller).
 *
 * Per-view differences:
 *   - `editList`     — caller-provided reactive (usually a `computed()`
 *                       that's admin-aware; differs per class).
 *   - `createList`   — caller-provided string (the field set used in
 *                       the Add dialog; usually narrower than editList).
 *   - `createBase`   — the idnode-class base path that openCreate()
 *                       writes into `creatingBase` (e.g. `'dvr/entry'`).
 *
 * Edit-only views omit `createBase` and `createList`; openCreate()
 * becomes a no-op for them and editorList just returns editList.
 *
 * Composable returns refs+handlers. Caller destructures so template
 * refs (`<IdnodeGrid ref="gridRef" />`) and emit handlers
 * (`@close="closeEditor"`) bind via the local script-setup scope.
 */
import { computed, ref, watch, type ComputedRef, type Ref } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import type { UiLevel } from '@/types/access'
import type { BaseRow } from '@/types/grid'
import { createFocusReturn } from '@/utils/focusReturn'

/* what the editor-mode composable needs from the grid it drives */
export interface EditorGridHandle {
  editorLevel: UiLevel
  store?: { fetch: () => Promise<void> }
}

export interface EditorModeOptions {
  /**
   * Idnode-class base path. When set, `openCreate()` switches the
   * editor to create-mode against this base (e.g. `'dvr/entry'`).
   * Omit for edit-only views; `openCreate()` then no-ops.
   */
  createBase?: string
  /**
   * Reactive field-list for the Edit drawer. Typically a `computed()`
   * that's admin-aware; differs per idnode class. Required.
   */
  editList: Ref<string> | ComputedRef<string>
  /**
   * Field-list for the Create drawer. Usually narrower than editList
   * (no `enabled`, no admin-only fields, etc.). Required when
   * `createBase` is set; otherwise unused.
   */
  createList?: string
  /**
   * When true, sync the editor's open-state with an `editUuid` query
   * parameter on the current route. URL → editor: opening a route
   * with `?editUuid=<uuid>` opens the Edit drawer for that UUID
   * (used by the EPG drawer to deep-link into a DVR entry; also
   * makes editor URLs shareable / refresh-stable). Editor → URL:
   * the param is added when the drawer opens and dropped when it
   * closes, so the URL stays a faithful reflection of editor state.
   * Caller must be inside a route component (composable invokes
   * `useRoute()` / `useRouter()`).
   */
  urlSync?: boolean
}

export interface EditorModeHandle {
  /** Non-null while the Edit drawer is open in single-row mode. */
  editingUuid: Ref<string | null>
  /**
   * Non-null while the Edit drawer is open in MULTI-edit mode
   * (selection length >= 2). The IdnodeEditor renders its
   * apply-checkbox-per-field UI when this is set; only ticked
   * fields land in the save payload (the same Case-2 shape
   * `idnode/save` accepts at `src/api/api_idnode.c:408-429`).
   * Mutually exclusive with `editingUuid` — `openEditor`
   * normalises a single-row selection into `editingUuid`, never
   * `editingUuids: [single]`, so the editor's mode dispatch
   * stays unambiguous.
   */
  editingUuids: Ref<string[] | null>
  /** Non-null while the Create drawer is open. Mirrors options.createBase. */
  creatingBase: Ref<string | null>
  /**
   * Non-null while a multi-subclass create drawer is open. Drives the
   * IdnodeEditor's per-subclass `idnode/class?name=<x>` metadata fetch
   * AND the `class=<x>` body param the create POST needs for classes
   * whose create endpoint dispatches on a class string
   * (mpegts/network/create). Null for single-class create flows (DVR
   * Upcoming, Configuration → Users) and for edit-only views — both
   * paths leave it untouched.
   */
  creatingSubclass: Ref<string | null>
  /**
   * Non-null while a parent-scoped create drawer is open. Drives the
   * IdnodeEditor's `parentScoped` prop directly: the bundle carries
   * the per-flow class-fetch endpoint, create endpoint, and params
   * (typically a parent UUID). Used for create endpoints whose mux /
   * child class is implied by a parent entity rather than picked
   * directly — e.g. Mux creation: the Mux subclass is implicit in
   * the chosen Network's type, so the client sends the network UUID
   * to `mpegts/network/mux_class` + `mpegts/network/mux_create`.
   * Null for the other modes; mutually exclusive with
   * `creatingSubclass`.
   */
  creatingParentScope: Ref<{
    classEndpoint: string
    createEndpoint: string
    params: Record<string, unknown>
  } | null>
  /**
   * Template ref to bind on the IdnodeGrid: `<IdnodeGrid ref="gridRef" />`.
   * The grid's exposed `editorLevel` flows to the editor's `level`
   * prop via `editorLevel` below — single source of truth so the
   * editor renders the same view-level the grid is filtered to. At
   * phone width the grid itself shows Basic, the editor does not.
   * `store` is the grid's exposed data store, for flows that must
   * force a refetch the Comet patch path can't cover — a change that
   * moves a row OUT of a filtering endpoint (autorec convert: the
   * rule leaves `dvr/autorec/grid` for `grid_smart`, but the change
   * notification only patches loaded rows in place).
   */
  gridRef: Ref<EditorGridHandle | null>
  editorLevel: ComputedRef<UiLevel>
  /**
   * Active field-list — switches between createList (in create mode)
   * and editList (otherwise). When createList is missing, falls back
   * to editList in both modes (defensive — edit-only views never enter
   * create mode anyway).
   */
  editorList: ComputedRef<string>
  /**
   * Open the Edit drawer for the current selection. Branches on
   * cardinality:
   *   - 0 rows  → no-op.
   *   - 1 row   → sets `editingUuid` (single-edit, unchanged
   *               behaviour from before multi-edit shipped).
   *   - 2+ rows → sets `editingUuids` (multi-edit; the editor
   *               renders apply-checkboxes per field and saves
   *               via Case 2 of `idnode/save`).
   * Rows without a string `uuid` are dropped from the
   * multi-edit list; if all rows lack a uuid the call is a
   * no-op.
   */
  openEditor: (selected: BaseRow[]) => void
  /**
   * Open Create drawer. No-op when createBase wasn't provided. The
   * optional `subclass` argument is for multi-subclass create
   * endpoints (Networks) where the create POST dispatches on a
   * class string the user picked first via IdnodePickClassDialog.
   * Single-class consumers ignore the argument.
   */
  openCreate: (subclass?: string) => void
  /**
   * Open Create drawer in parent-scoped mode (Muxes: pick a network
   * → create a mux against that network). The bundle is forwarded
   * verbatim to IdnodeEditor's `parentScoped` prop, which uses the
   * `classEndpoint` for metadata fetch and the `createEndpoint` for
   * save POST, with `params` merged into both. No-op when
   * createBase wasn't provided.
   */
  openCreateForParent: (scope: {
    classEndpoint: string
    createEndpoint: string
    params: Record<string, unknown>
  }) => void
  /** Close the drawer regardless of which mode (Edit or Create) was open. */
  closeEditor: () => void
  /**
   * Flip the open drawer from create mode to edit mode against a
   * freshly-created entry's UUID. Wired to IdnodeEditor's `created`
   * emit, which fires after a successful create round-trip when the
   * Apply button is used. Edit-only views never trigger this path
   * (no `createBase` ⇒ no create round-trip ⇒ editor never emits
   * `created`); leaving the method exposed regardless keeps view
   * wiring uniform across create-capable and edit-only consumers.
   */
  flipToEdit: (uuid: string) => void
}

export function useEditorMode(opts: EditorModeOptions): EditorModeHandle {
  const editingUuid = ref<string | null>(null)
  const editingUuids = ref<string[] | null>(null)
  const creatingBase = ref<string | null>(null)
  const creatingSubclass = ref<string | null>(null)
  const creatingParentScope = ref<{
    classEndpoint: string
    createEndpoint: string
    params: Record<string, unknown>
  } | null>(null)
  const gridRef = ref<EditorGridHandle | null>(null)

  const editorLevel = computed<UiLevel>(() => gridRef.value?.editorLevel ?? 'basic')

  const editorList = computed(() => {
    if (creatingBase.value && opts.createList) return opts.createList
    return opts.editList.value
  })

  /* The button or row the editor was opened from gets the keyboard
   * focus back when the editor closes. Not after "Discard unsaved
   * changes?": as that dialog leaves, PrimeVue gives the focus back
   * to what had it before, a field of the drawer that is closing
   * too, and the focus ends on <body>. */
  const editorFocus = createFocusReturn('.idnode-editor')

  function openEditor(selected: BaseRow[]) {
    if (selected.length === 0) return
    if (selected.length === 1) {
      const uuid = selected[0].uuid
      if (typeof uuid === 'string') {
        editorFocus.remember()
        editingUuid.value = uuid
      }
      return
    }
    /* 2+ rows: multi-edit. Collect string uuids defensively —
     * the grid model always emits string uuids on idnode rows
     * but a future row shape (or test fixture) might not, and a
     * silent drop keeps the action semantics tight. */
    const uuids = selected
      .map((r) => r.uuid)
      .filter((u): u is string => typeof u === 'string' && !!u)
    if (uuids.length >= 2) {
      editorFocus.remember()
      editingUuids.value = uuids
    }
  }

  function openCreate(subclass?: string) {
    if (!opts.createBase) return
    editorFocus.remember()
    creatingBase.value = opts.createBase
    creatingSubclass.value = subclass ?? null
    creatingParentScope.value = null
  }

  function openCreateForParent(scope: {
    classEndpoint: string
    createEndpoint: string
    params: Record<string, unknown>
  }) {
    if (!opts.createBase) return
    editorFocus.remember()
    creatingBase.value = opts.createBase
    creatingSubclass.value = null
    creatingParentScope.value = scope
  }

  function closeEditor() {
    const wasOpen =
      editingUuid.value !== null || editingUuids.value !== null || creatingBase.value !== null
    editingUuid.value = null
    editingUuids.value = null
    creatingBase.value = null
    creatingSubclass.value = null
    creatingParentScope.value = null
    if (wasOpen) editorFocus.restore()
  }

  function flipToEdit(uuid: string) {
    creatingBase.value = null
    creatingSubclass.value = null
    creatingParentScope.value = null
    editingUuids.value = null
    editingUuid.value = uuid
  }

  if (opts.urlSync) {
    const route = useRoute()
    const router = useRouter()

    /* URL → editor: open when the query param appears or changes.
     * The equality guard short-circuits the inverse update from the
     * editor → URL watcher below, so the two sides don't ping-pong. */
    watch(
      () => route.query.editUuid,
      (uuid) => {
        if (typeof uuid !== 'string' || !uuid) return
        if (editingUuid.value === uuid) return
        editingUuid.value = uuid
      },
      { immediate: true }
    )

    /* Editor → URL: keep the param in step both when the editor
     * opens (any path — EPG drawer, row click, etc.) and when it
     * closes. Uses router.replace so back-button history isn't
     * polluted with editor open/close steps. */
    watch(editingUuid, (uuid) => {
      const current = route.query.editUuid
      if (uuid === null) {
        if (!current) return
        const rest = { ...route.query }
        delete rest.editUuid
        router.replace({ query: rest })
        return
      }
      if (current === uuid) return
      router.replace({ query: { ...route.query, editUuid: uuid } })
    })
  }

  return {
    editingUuid,
    editingUuids,
    creatingBase,
    creatingSubclass,
    creatingParentScope,
    gridRef,
    editorLevel,
    editorList,
    openEditor,
    openCreate,
    openCreateForParent,
    closeEditor,
    flipToEdit,
  }
}
