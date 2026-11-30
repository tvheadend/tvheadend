<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * IdnodePickClassDialog — modal that asks "which class?" before
 * opening an IdnodeEditor for a class with multiple subclasses.
 *
 * Mirrors the legacy ExtJS pattern where idnode_grid's `add.select`
 * surfaces a builders dropdown before the create dialog opens
 * (`static/app/mpegts.js:67-83` for Networks; the same shape will
 * apply to Muxes + any other class with a `<base>/builders`
 * endpoint).
 *
 * Lifecycle:
 *   - parent passes `:visible` true → component fetches the
 *     builders list (cached per session per endpoint), renders a
 *     labelled `<select>` + Continue / Cancel.
 *   - Continue → emits `pick(value, entry)`, the chosen value and
 *     the entry it came from. Parent then opens its IdnodeEditor.
 *   - Cancel / X / Esc / outside-click → emits `close`.
 *
 * A `<base>/builders` entry carries `class` + `caption` (plus
 * `props`). A `codec/list` entry is a serialized codec class, so it
 * carries `class` too, next to the codec `name` and a `title`. The
 * picker emits the class by default. `valueKey="name"` emits the
 * name instead, which codec/list needs: libvpx and libvpx-vp9 share
 * one class, and codec_profile/create takes the codec name.
 */
import { computed, ref, watch } from 'vue'
import Dialog from 'primevue/dialog'
import { apiCall } from '@/api/client'
import { useI18n } from '@/composables/useI18n'

const { t } = useI18n()

/* Builders endpoints emit `class` + `caption`. `codec/list` also
 * sends the codec `name` and a `title`, and plain lists may send only
 * `name` + `title`. The picker accepts any of these. */
interface BuilderEntry {
  class?: string
  name?: string
  caption?: string
  title?: string
}

/* A list entry's selectable value (`class` for builders, `name`
 * for plain lists) and its display label.
 *
 * Display preference: `title` > `caption` > selectable key. The
 * `title` field is opt-in — most builders responses
 * (`mpegts/network/builders`, `profile/builders`,
 * `caclient/builders`) don't set it, so they naturally fall
 * through to caption. Endpoints that DO set title use it to
 * disambiguate beyond the bare class caption — e.g. `codec/list`
 * returns caption `"libvpx"` (class caption) AND title
 * `"libvpx: libvpx VP8"` so the picker can distinguish libvpx
 * VP8 from libvpx-vp9 (which legacy ExtJS does by reading
 * `title` directly). Preferring title here matches that
 * behaviour without per-endpoint code. */
function entryKey(e: BuilderEntry): string {
  return e.class ?? e.name ?? ''
}
function entryLabel(e: BuilderEntry): string {
  return e.title ?? e.caption ?? entryKey(e)
}

interface BuildersResponse {
  entries?: BuilderEntry[]
}

const props = defineProps<{
  /* Toggles the dialog open/closed. Two-way via the close emit so
   * the parent owns the visibility state. */
  visible: boolean
  /* API endpoint to fetch the builders list from
   * (e.g. `'mpegts/network/builders'`). The component is class-
   * agnostic; the endpoint determines what subclasses appear. */
  buildersEndpoint: string
  /* What a pick emits. `class` (the default) for builders. `name`
   * for codec/list, where libvpx and libvpx-vp9 share one class and
   * the server creates a profile from the codec name. */
  valueKey?: 'class' | 'name'
  /* Title shown at the top of the dialog (e.g. "Add Network"). */
  title: string
  /* Label for the picker field (e.g. "Network type"). */
  label: string
}>()

const emit = defineEmits<{
  /* The picked value and the entry it came from. */
  pick: [value: string, entry: BuilderEntry]
  close: []
}>()

function entryValue(e: BuilderEntry): string {
  return props.valueKey === 'name' ? (e.name ?? '') : entryKey(e)
}

const loading = ref(false)
const error = ref<string | null>(null)
const entries = ref<BuilderEntry[]>([])
const selected = ref<string>('')

/* Builders list is small (typically < 20 entries) and stable per
 * server build; cache one fetch per visible-true transition.
 * Re-fetch on every open so a server config change (newly
 * compiled-in subclass, capability flip) is picked up without a
 * page reload. */
async function loadBuilders() {
  loading.value = true
  error.value = null
  try {
    const res = await apiCall<BuildersResponse>(props.buildersEndpoint)
    const list = (res.entries ?? []).filter((e) => !!entryValue(e))
    /* Sort by label so the dropdown reads alphabetically; the
     * server's order is registration-order, which is fine but
     * label-sorted is more findable. */
    list.sort((a, b) => entryLabel(a).localeCompare(entryLabel(b)))
    entries.value = list
    /* Pre-select the first option so Continue is immediately
     * clickable; the user can change before continuing. */
    selected.value = list[0] ? entryValue(list[0]) : ''
  } catch (e) {
    error.value = e instanceof Error ? e.message : String(e)
    entries.value = []
    selected.value = ''
  } finally {
    loading.value = false
  }
}

/* `immediate: true` so an initial-mount-with-visible=true also
 * triggers the load (production callers always start with visible
 * false and toggle, but tests sometimes mount with true). The
 * gate inside the callback skips the load when visible is false,
 * so the immediate fire on a closed dialog is a no-op. */
watch(
  () => props.visible,
  (open) => {
    if (open) loadBuilders()
  },
  { immediate: true }
)

const canContinue = computed(() => !loading.value && !!selected.value)

function onContinue() {
  if (!canContinue.value) return
  const entry = entries.value.find((e) => entryValue(e) === selected.value)
  if (entry) emit('pick', selected.value, entry)
}

function onClose() {
  emit('close')
}
</script>

<template>
  <Dialog
    :visible="visible"
    :header="title"
    modal
    :closable="true"
    :draggable="false"
    :style="{ width: '420px' }"
    @update:visible="(v) => { if (!v) onClose() }"
  >
    <div class="idnode-pick-class">
      <p v-if="error" class="idnode-pick-class__error" role="alert">{{ error }}</p>
      <p v-else-if="loading" class="idnode-pick-class__status">{{ t('Loading types…') }}</p>
      <p v-else-if="entries.length === 0" class="idnode-pick-class__status">
        {{ t('No types available.') }}
      </p>
      <label v-else class="idnode-pick-class__field">
        <span class="idnode-pick-class__label">{{ label }}</span>
        <select
          v-model="selected"
          class="idnode-pick-class__select"
          :aria-label="label"
        >
          <option v-for="opt in entries" :key="entryValue(opt)" :value="entryValue(opt)">
            {{ entryLabel(opt) }}
          </option>
        </select>
      </label>
    </div>
    <template #footer>
      <button type="button" class="idnode-pick-class__btn" @click="onClose">{{ t('Cancel') }}</button>
      <button
        type="button"
        class="idnode-pick-class__btn idnode-pick-class__btn--primary"
        :disabled="!canContinue"
        @click="onContinue"
      >
        {{ t('Continue') }}
      </button>
    </template>
  </Dialog>
</template>

<style scoped>
.idnode-pick-class {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2) 0;
}

.idnode-pick-class__field {
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.idnode-pick-class__label {
  font-size: var(--tvh-text-md);
  font-weight: 500;
  color: var(--tvh-text);
}

.idnode-pick-class__select {
  background: var(--tvh-bg-page);
  color: var(--tvh-text);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  padding: 6px 10px;
  font: inherit;
  min-height: 36px;
}

.idnode-pick-class__select:focus {
  outline: 2px solid var(--tvh-primary);
  outline-offset: 1px;
}

.idnode-pick-class__status {
  color: var(--tvh-text-muted);
  font-size: var(--tvh-text-md);
  margin: 0;
}

.idnode-pick-class__error {
  color: var(--tvh-danger, #b00020);
  font-size: var(--tvh-text-md);
  margin: 0;
}

.idnode-pick-class__btn {
  background: var(--tvh-bg-surface);
  color: var(--tvh-text);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  padding: 6px var(--tvh-space-3);
  font: inherit;
  font-size: var(--tvh-text-md);
  cursor: pointer;
  transition: background var(--tvh-transition);
}

.idnode-pick-class__btn:hover:not(:disabled) {
  background: color-mix(in srgb, var(--tvh-primary) var(--tvh-hover-strength), transparent);
}

.idnode-pick-class__btn:disabled {
  opacity: 0.5;
  cursor: not-allowed;
}

.idnode-pick-class__btn--primary {
  background: var(--tvh-primary);
  color: var(--tvh-on-primary, #fff);
  border-color: var(--tvh-primary);
}

.idnode-pick-class__btn--primary:hover:not(:disabled) {
  background: color-mix(in srgb, var(--tvh-primary) 90%, black);
}
</style>
