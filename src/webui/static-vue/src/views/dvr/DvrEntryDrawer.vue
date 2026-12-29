<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * DvrEntryDrawer — read-only details of one recording.
 *
 * The Vue counterpart of Classic's "Recording details" window
 * (`static/app/dvr.js`, `tvheadend.dvrDetails`), opened from the
 * info icon of the four entry grids. It shows what the grids have
 * no column for: the description, the image, the credits, the
 * classification and the autorec or timer that made the entry.
 *
 * It looks like EpgEventDrawer on purpose: the same non-modal side
 * drawer, the same collapsible group cards and label/value rows.
 * The styles are a copy, because that component's are scoped.
 *
 * The entry is loaded by uuid (see dvrEntryDetail.ts) and loaded
 * again when the server reports a change to it, so the status and
 * the file size of a running recording stay current. The drawer
 * closes when the entry is deleted.
 *
 * Several values come from the EPG event the entry was made from
 * (credits, categories, keywords, content type, first aired). The
 * server forgets them with the event, so a finished recording
 * mostly shows what the entry itself stores.
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Drawer from 'primevue/drawer'
import { ChevronLeft, ChevronRight } from 'lucide-vue-next'
import ActionMenu from '@/components/ActionMenu.vue'
import ChannelLogo from '@/components/ChannelLogo.vue'
import DvrStateCell from '@/components/DvrStateCell.vue'
import KodiText from '@/components/KodiText.vue'
import { cometClient } from '@/api/comet'
import type { IdnodeNotification } from '@/types/comet'
import type { ActionDef } from '@/types/action'
import type { UiLevel } from '@/types/access'
import { levelMatches } from '@/types/idnode'
import { useAccessStore } from '@/stores/access'
import { useEpgContentTypeStore } from '@/stores/epgContentTypes'
import { useI18n } from '@/composables/useI18n'
import { useResizableDrawerWidth } from '@/composables/useResizableDrawerWidth'
import { serverUrl } from '@/utils/base'
import { dvrStateKind, dvrStateLabel } from '@/utils/dvrState'
import { fmtDateFull, fmtDateOnly } from '@/utils/formatTime'
import { openPlay } from '@/utils/playUrl'
import { classifyRating } from '@/views/epg/epgClassification'
import { categoriseCredits } from '@/views/epg/epgCredits'
import { formatEpisode } from '@/views/epg/epgEpisode'
import { iconUrl } from '@/views/epg/epgGridShared'
import { fmtDuration, fmtSize } from './dvrFieldDefs'
import { loadDvrEntryDetail, type DvrEntryDetail } from './dvrEntryDetail'

const props = withDefaults(
  defineProps<{
    /* The entry to show. Null closes the drawer. */
    uuid: string | null
    /* View level of the grid the drawer belongs to. The file name
     * shows from Advanced up, as in Classic. */
    level?: UiLevel
    /* Whether the grid has a row before and after this entry. */
    canPrevious?: boolean
    canNext?: boolean
  }>(),
  { level: 'basic', canPrevious: false, canNext: false },
)

const emit = defineEmits<{
  close: []
  /* The host opens its editor for the entry. */
  edit: [uuid: string]
  previous: []
  next: []
}>()

const { t, tn } = useI18n()
const access = useAccessStore()
const contentTypes = useEpgContentTypeStore()

/* Own storage key, so this drawer and the EPG one keep their
 * widths apart. Same default and bounds as there. */
const drawerWidth = useResizableDrawerWidth({
  storageKey: 'dvr-entry-drawer:width',
  defaultPx: 480,
  minPx: 320,
  maxPx: 900,
})

const resizeHandleEl = ref<HTMLElement | null>(null)
let detachResizeHandle: (() => void) | null = null

watch(resizeHandleEl, (el) => {
  if (detachResizeHandle) {
    detachResizeHandle()
    detachResizeHandle = null
  }
  if (el) detachResizeHandle = drawerWidth.attachHandle(el)
})

/* ---- Loading ---- */

const detail = ref<DvrEntryDetail | null>(null)
const loading = ref(false)
const notFound = ref(false)
const loadError = ref<string | null>(null)
const imageFailed = ref(false)

/* Bumped on every change of `uuid`, so a reply that arrives for an
 * entry the drawer has left is dropped. */
let entryToken = 0
/* Numbers the requests. A reply is shown unless a reply to a later
 * request is on screen already. A slow reply so still shows while a
 * newer request is on its way, as during a running recording on a
 * busy server, whose notices can come faster than the replies, and
 * an older reply never covers a newer one. */
let requestToken = 0
let shownToken = 0

async function load(uuid: string, quiet = false): Promise<void> {
  const entry = entryToken
  const token = ++requestToken
  if (!quiet) loading.value = true
  try {
    const d = await loadDvrEntryDetail(uuid)
    if (entry !== entryToken || token < shownToken) return
    shownToken = token
    detail.value = d
    notFound.value = d === null
    loadError.value = null
    loading.value = false
  } catch (e) {
    /* Only the failure of the newest request counts. An older one
     * may fail after a newer reply is on screen. */
    if (entry !== entryToken || token !== requestToken) return
    /* A failed refresh keeps what is on screen. With nothing on
     * screen yet, it took the place of the first load and is the
     * failure to report. */
    if (quiet && detail.value) return
    detail.value = null
    loadError.value = e instanceof Error ? e.message : String(e)
  } finally {
    if (entry === entryToken && token === requestToken) loading.value = false
  }
}

/* ---- Changes pushed by the server ---- */

const REFETCH_DEBOUNCE_MS = 300
let refetchTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribe: (() => void) | null = null

function cancelRefetch(): void {
  if (refetchTimer === null) return
  clearTimeout(refetchTimer)
  refetchTimer = null
}

function onDvrNotification(msg: unknown): void {
  const uuid = props.uuid
  if (!uuid) return
  const note = msg as IdnodeNotification
  if (note.delete?.includes(uuid)) {
    emit('close')
    return
  }
  if (!note.change?.includes(uuid)) return
  /* A running recording reports often. One reload per burst. */
  cancelRefetch()
  refetchTimer = setTimeout(() => {
    refetchTimer = null
    if (props.uuid === uuid) void load(uuid, true)
  }, REFETCH_DEBOUNCE_MS)
}

watch(
  () => props.uuid,
  (uuid) => {
    entryToken++
    cancelRefetch()
    detail.value = null
    notFound.value = false
    loadError.value = null
    loading.value = false
    imageFailed.value = false
    if (!uuid) return
    /* Content type code to localized label. Fetched once. */
    contentTypes.ensure()
    void load(uuid)
  },
  { immediate: true },
)

const visible = computed<boolean>({
  get: () => props.uuid !== null,
  set: (v) => {
    if (!v) emit('close')
  },
})

/* Esc closes. PrimeVue does not handle it for a drawer that is not
 * dismissable. Esc pressed in a text field or in something that is
 * open on top (a menu, a dropdown, a dialog) belongs to that: it
 * cancels an inline cell edit, clears a search or closes the menu,
 * and the drawer stays. */
const ESC_OWNERS =
  'input, textarea, select, [contenteditable="true"], [role="menu"], [role="listbox"], ' +
  '[role="combobox"], [role="dialog"], [role="alertdialog"]'

function onKeyDown(ev: KeyboardEvent): void {
  if (ev.key !== 'Escape' || !visible.value) return
  const el = ev.target
  const owner = el instanceof HTMLElement ? el.closest(ESC_OWNERS) : null
  /* This drawer is not such an owner, whatever role PrimeVue gives it. */
  if (owner && !owner.classList.contains('dvr-entry-drawer__root')) return
  emit('close')
}

onMounted(() => {
  unsubscribe = cometClient.on('dvrentry', onDvrNotification)
  document.addEventListener('keydown', onKeyDown)
})

onBeforeUnmount(() => {
  unsubscribe?.()
  unsubscribe = null
  cancelRefetch()
  document.removeEventListener('keydown', onKeyDown)
  if (detachResizeHandle) {
    detachResizeHandle()
    detachResizeHandle = null
  }
})

/* ---- Actions ---- */

const labelFormatting = computed(() => !!access.data?.label_formatting)

function play(d: DvrEntryDetail): void {
  /* Same URL and title as the Play icon of the grid row. */
  const title = d.episode ? `${d.title} / ${d.episode}` : d.title
  const query = title ? `?title=${encodeURIComponent(title)}` : ''
  openPlay(`dvrfile/${d.uuid}${query}`)
}

function download(d: DvrEntryDetail): void {
  globalThis.open(serverUrl(`dvrfile/${d.uuid}`), '_blank')
}

const actions = computed<ActionDef[]>(() => {
  const d = detail.value
  if (!d) return []
  const out: ActionDef[] = [
    {
      id: 'edit',
      label: t('Edit'),
      tooltip: t('Edit the selected entry'),
      onClick: () => emit('edit', d.uuid),
    },
  ]
  if (d.fileSize > 0) {
    out.push(
      {
        id: 'play',
        label: t('Play'),
        tooltip: t('Play this stream'),
        onClick: () => play(d),
      },
      {
        id: 'download',
        label: t('Download'),
        tooltip: t('Download the selected recording'),
        onClick: () => download(d),
      },
    )
  }
  return out
})

/* ---- Values ---- */

/* Classic's rule: a subtitle equal to the description is the same
 * text twice, and so is a summary equal to the subtitle. */
const subtitle = computed(() => {
  const d = detail.value
  if (!d?.subtitle || d.subtitle === d.description) return ''
  return d.subtitle
})

const summary = computed(() => {
  const d = detail.value
  if (!d?.summary || d.summary === d.subtitle) return ''
  return d.summary
})

/* The status text of the server, or the state name when the server
 * sends none. */
const statusText = computed(() => {
  const d = detail.value
  if (!d) return ''
  return d.status.trim() || dvrStateLabel(dvrStateKind(d.schedStatus), t)
})

const showFileName = computed(
  () => !!detail.value?.fileName && levelMatches('advanced', props.level),
)

const genreLabels = computed<string[]>(() =>
  (detail.value?.genre ?? []).map((c) => contentTypes.labels.get(c) ?? `0x${c.toString(16)}`),
)

const rating = computed(() => {
  const d = detail.value
  if (!d) return { showIcon: false, showLabel: false, showAge: false }
  return classifyRating({
    ratingLabelIcon: d.ratingIcon,
    ratingLabel: d.ratingLabel,
    ageRating: d.ageRating,
  })
})

const episodeLabel = computed(() => {
  const d = detail.value
  if (!d) return ''
  return formatEpisode({
    seasonNumber: d.seasonNumber,
    seasonCount: d.seasonCount,
    episodeNumber: d.episodeNumber,
    episodeCount: d.episodeCount,
    partNumber: d.partNumber,
    partCount: d.partCount,
    fallback: d.episode,
  })
})

const hasClassification = computed(() => {
  const d = detail.value
  if (!d) return false
  return Boolean(
    episodeLabel.value ||
      d.ratingIcon ||
      d.ratingLabel ||
      d.ageRating ||
      d.genre.length ||
      d.category.length ||
      d.keyword.length ||
      d.firstAired > 0 ||
      d.copyrightYear,
  )
})

const credits = computed(() => categoriseCredits(detail.value?.credits))

/* The episode image, or the fanart when there is none. */
const image = computed(() => {
  const d = detail.value
  if (!d) return ''
  return d.image || d.fanartImage
})
</script>

<template>
  <!--
    Not modal and not dismissable, like EpgEventDrawer: a click on
    another row's info icon has to reach the grid and move the
    drawer to that entry. Close with the X or Esc.
  -->
  <Drawer
    v-model:visible="visible"
    position="right"
    :modal="false"
    :dismissable="false"
    class="dvr-entry-drawer"
    :style="drawerWidth.widthStyle.value"
    :pt="{ root: { class: 'dvr-entry-drawer__root' } }"
  >
    <div
      ref="resizeHandleEl"
      class="dvr-entry-drawer__resize-handle"
      role="separator"
      aria-orientation="vertical"
      :title="t('Drag to resize · double-click to reset')"
      @dblclick="drawerWidth.reset()"
    />
    <template #header>
      <div class="dvr-entry-drawer__header">
        <span class="dvr-entry-drawer__title">
          <KodiText :text="detail?.title || t('Recording details')" :enabled="labelFormatting" />
        </span>
        <span v-if="subtitle" class="dvr-entry-drawer__subtitle">
          <KodiText :text="subtitle" :enabled="labelFormatting" />
        </span>
      </div>
    </template>
    <div class="dvr-entry-drawer__body">
      <!-- Steps through the rows of the grid, in the order shown there. -->
      <div class="dvr-entry-drawer__steps">
        <button
          type="button"
          class="dvr-entry-drawer__step"
          :disabled="!canPrevious"
          @click="emit('previous')"
        >
          <ChevronLeft :size="16" aria-hidden="true" />
          {{ t('Previous') }}
        </button>
        <button
          type="button"
          class="dvr-entry-drawer__step"
          :disabled="!canNext"
          @click="emit('next')"
        >
          {{ t('Next') }}
          <ChevronRight :size="16" aria-hidden="true" />
        </button>
      </div>

      <p v-if="loading" class="dvr-entry-drawer__state">{{ t('Loading…') }}</p>
      <p
        v-else-if="loadError"
        class="dvr-entry-drawer__state dvr-entry-drawer__state--error"
        role="alert"
      >
        {{ t('Failed to load: {0}', loadError) }}
      </p>
      <p v-else-if="notFound" class="dvr-entry-drawer__state">{{ t('Entry not found') }}</p>

      <template v-if="detail">
        <ActionMenu :actions="actions" class="dvr-entry-drawer__actions" />

        <!-- Classic's red note. Same msgids, so the translations apply. -->
        <p v-if="detail.duplicateOf > 0" class="dvr-entry-drawer__skip-note">
          {{ t('Will be skipped') }}
          {{ t('because it is a rerun of:') }}
          {{ fmtDateFull(detail.duplicateOf) }}
        </p>

        <div v-if="detail.channelName" class="dvr-entry-drawer__channel">
          <ChannelLogo
            :src="iconUrl(detail.channelIcon)"
            :name="detail.channelName"
            class="dvr-entry-drawer__channel-icon"
          />
          <div class="dvr-entry-drawer__channel-name">{{ detail.channelName }}</div>
        </div>

        <details class="dvr-entry-drawer__group" open>
          <summary class="dvr-entry-drawer__group-title">{{ t('Recording') }}</summary>
          <div class="dvr-entry-drawer__group-body">
            <div v-if="statusText" class="ifld">
              <span class="ifld__label">{{ t('Status') }}</span>
              <span class="ifld__value dvr-entry-drawer__status">
                <!-- The text beside it says the same. -->
                <span aria-hidden="true">
                  <DvrStateCell :value="detail.schedStatus" />
                </span>
                {{ statusText }}
              </span>
            </div>
            <div v-if="summary" class="ifld">
              <span class="ifld__label">{{ t('Summary') }}</span>
              <span class="ifld__value">
                <KodiText :text="summary" :enabled="labelFormatting" />
              </span>
            </div>
            <div v-if="detail.start > 0" class="ifld">
              <span class="ifld__label">{{ t('Scheduled Start Time') }}</span>
              <span class="ifld__value">{{ fmtDateFull(detail.start) }}</span>
            </div>
            <div v-if="detail.stop > 0" class="ifld">
              <span class="ifld__label">{{ t('Scheduled Stop Time') }}</span>
              <span class="ifld__value">{{ fmtDateFull(detail.stop) }}</span>
            </div>
            <div v-if="detail.duration > 0" class="ifld">
              <span class="ifld__label">{{ t('Duration') }}</span>
              <span class="ifld__value">{{ fmtDuration(detail.duration) }}</span>
            </div>
            <div v-if="detail.fileSize > 0" class="ifld">
              <span class="ifld__label">{{ t('File size') }}</span>
              <span class="ifld__value">{{ fmtSize(detail.fileSize) }}</span>
            </div>
            <div v-if="showFileName" class="ifld">
              <span class="ifld__label">{{ t('File name') }}</span>
              <span class="ifld__value dvr-entry-drawer__path">{{ detail.fileName }}</span>
            </div>
            <div v-if="detail.comment" class="ifld">
              <span class="ifld__label">{{ t('Comment') }}</span>
              <span class="ifld__value">{{ detail.comment }}</span>
            </div>
            <div v-if="detail.autorecCaption" class="ifld">
              <span class="ifld__label">{{ t('Autorec') }}</span>
              <span class="ifld__value">{{ detail.autorecCaption }}</span>
            </div>
            <div v-if="detail.timerecCaption" class="ifld">
              <span class="ifld__label">{{ t('Time Scheduler') }}</span>
              <span class="ifld__value">{{ detail.timerecCaption }}</span>
            </div>
          </div>
        </details>

        <details
          v-if="detail.description"
          class="dvr-entry-drawer__group dvr-entry-drawer__group--readonly"
          open
        >
          <summary class="dvr-entry-drawer__group-title">{{ t('Description') }}</summary>
          <div class="dvr-entry-drawer__group-body">
            <p class="dvr-entry-drawer__description">
              <KodiText :text="detail.description" :enabled="labelFormatting" />
            </p>
          </div>
        </details>

        <details v-if="hasClassification" class="dvr-entry-drawer__group" open>
          <summary class="dvr-entry-drawer__group-title">{{ t('Classification') }}</summary>
          <div class="dvr-entry-drawer__group-body">
            <div v-if="episodeLabel" class="ifld">
              <span class="ifld__label">{{ t('Episode') }}</span>
              <span class="ifld__value">{{ episodeLabel }}</span>
            </div>
            <div v-if="rating.showIcon" class="ifld">
              <span class="ifld__label">{{ t('Parental rating') }}</span>
              <span class="ifld__value">
                <img
                  :src="iconUrl(detail.ratingIcon) ?? detail.ratingIcon"
                  :alt="detail.ratingLabel"
                  class="dvr-entry-drawer__rating-icon"
                />
              </span>
            </div>
            <div v-if="rating.showLabel" class="ifld">
              <span class="ifld__label">{{ t('Parental rating') }}</span>
              <span class="ifld__value">{{ detail.ratingLabel }}</span>
            </div>
            <div v-if="rating.showAge" class="ifld">
              <span class="ifld__label">{{ t('Age rating') }}</span>
              <span class="ifld__value">{{ tn('{0} year', '{0} years', detail.ageRating) }}</span>
            </div>
            <div v-if="genreLabels.length" class="ifld">
              <span class="ifld__label">{{ t('Content type') }}</span>
              <span class="ifld__value">
                <span v-for="g in genreLabels" :key="g" class="dvr-entry-drawer__badge">{{ g }}</span>
              </span>
            </div>
            <div v-if="detail.category.length" class="ifld">
              <span class="ifld__label">{{ t('Categories') }}</span>
              <span class="ifld__value">
                <span v-for="c in detail.category" :key="c" class="dvr-entry-drawer__badge">
                  {{ c }}
                </span>
              </span>
            </div>
            <div v-if="detail.keyword.length" class="ifld">
              <span class="ifld__label">{{ t('Keywords') }}</span>
              <span class="ifld__value">
                <span v-for="k in detail.keyword" :key="k" class="dvr-entry-drawer__badge">
                  {{ k }}
                </span>
              </span>
            </div>
            <div v-if="detail.firstAired > 0" class="ifld">
              <span class="ifld__label">{{ t('First Aired') }}</span>
              <span class="ifld__value">{{ fmtDateOnly(detail.firstAired) }}</span>
            </div>
            <div v-if="detail.copyrightYear" class="ifld">
              <span class="ifld__label">{{ t('Copyright') }}</span>
              <span class="ifld__value">{{ detail.copyrightYear }}</span>
            </div>
          </div>
        </details>

        <details v-if="credits" class="dvr-entry-drawer__group" open>
          <summary class="dvr-entry-drawer__group-title">{{ t('Credits') }}</summary>
          <div class="dvr-entry-drawer__group-body">
            <div v-if="credits.starring.length > 0" class="ifld">
              <span class="ifld__label">{{ t('Starring') }}</span>
              <span class="ifld__value">{{ credits.starring.join(', ') }}</span>
            </div>
            <div v-if="credits.director.length > 0" class="ifld">
              <span class="ifld__label">{{ t('Director') }}</span>
              <span class="ifld__value">{{ credits.director.join(', ') }}</span>
            </div>
            <div v-if="credits.writer.length > 0" class="ifld">
              <span class="ifld__label">{{ t('Writer') }}</span>
              <span class="ifld__value">{{ credits.writer.join(', ') }}</span>
            </div>
            <div v-if="credits.crew.length > 0" class="ifld">
              <span class="ifld__label">{{ t('Crew') }}</span>
              <span class="ifld__value">{{ credits.crew.join(', ') }}</span>
            </div>
          </div>
        </details>

        <details
          v-if="image && !imageFailed"
          class="dvr-entry-drawer__group dvr-entry-drawer__group--readonly"
          open
        >
          <summary class="dvr-entry-drawer__group-title">{{ t('Image') }}</summary>
          <div class="dvr-entry-drawer__group-body">
            <img
              :src="iconUrl(image) ?? image"
              :alt="detail.title || t('Programme poster')"
              class="dvr-entry-drawer__poster"
              loading="lazy"
              @error="imageFailed = true"
            />
          </div>
        </details>
      </template>
    </div>
  </Drawer>
</template>

<style scoped>
/* The rules below are EpgEventDrawer's under this component's
 * names. See there for why each one is the way it is. */
.dvr-entry-drawer__body {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2);
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
}

.dvr-entry-drawer__header {
  display: flex;
  flex-direction: column;
  gap: 2px;
  flex: 1;
  min-width: 0;
}

.dvr-entry-drawer__title {
  font-size: var(--tvh-text-2xl);
  font-weight: 600;
  color: var(--tvh-text);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.dvr-entry-drawer__subtitle {
  font-size: var(--tvh-text-md);
  font-weight: 400;
  color: var(--tvh-text-muted);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.dvr-entry-drawer__steps {
  display: flex;
  justify-content: space-between;
  gap: var(--tvh-space-2);
  flex: 0 0 auto;
}

.dvr-entry-drawer__step {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 4px var(--tvh-space-2);
  background: transparent;
  color: var(--tvh-text);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  font: inherit;
  font-size: var(--tvh-text-sm);
  cursor: pointer;
}

.dvr-entry-drawer__step:hover:not(:disabled) {
  background: color-mix(in srgb, var(--tvh-primary) var(--tvh-hover-strength), transparent);
}

.dvr-entry-drawer__step:focus-visible {
  outline: 2px solid var(--tvh-primary);
  outline-offset: 2px;
}

.dvr-entry-drawer__step:disabled {
  opacity: 0.5;
  cursor: not-allowed;
}

.dvr-entry-drawer__state {
  flex: 0 0 auto;
  margin: 0;
  padding: var(--tvh-space-2) var(--tvh-space-3);
  color: var(--tvh-text-muted);
  font-size: var(--tvh-text-md);
}

.dvr-entry-drawer__state--error {
  background: color-mix(in srgb, var(--tvh-error) 15%, var(--tvh-bg-surface));
  border: 1px solid var(--tvh-error);
  border-radius: var(--tvh-radius-sm);
  color: var(--tvh-error);
}

/* ActionMenu grows to fill a toolbar. In this column it must not. */
.dvr-entry-drawer__actions {
  flex: 0 0 auto !important;
}

.dvr-entry-drawer__skip-note {
  flex: 0 0 auto;
  margin: 0;
  padding: var(--tvh-space-2) var(--tvh-space-3);
  border: 1px solid var(--tvh-warning);
  border-radius: var(--tvh-radius-sm);
  background: color-mix(in srgb, var(--tvh-warning) 12%, transparent);
  color: var(--tvh-text);
  font-size: var(--tvh-text-md);
}

.dvr-entry-drawer__channel {
  display: flex;
  align-items: center;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2) var(--tvh-space-3);
  background: color-mix(in srgb, var(--tvh-primary) 6%, transparent);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-md);
}

.dvr-entry-drawer__channel-icon {
  width: 40px;
  height: 40px;
  object-fit: contain;
  border-radius: var(--tvh-radius-sm);
  background: var(--tvh-bg-page);
  flex: 0 0 auto;
}

.dvr-entry-drawer__channel-name {
  font-weight: 600;
  color: var(--tvh-text);
  font-size: var(--tvh-text-lg);
}

.dvr-entry-drawer__group {
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-md);
  background: var(--tvh-bg-page);
}

.dvr-entry-drawer__group--readonly {
  background: color-mix(in srgb, var(--tvh-text-muted) 6%, transparent);
}

.dvr-entry-drawer__group-title {
  font-size: var(--tvh-text-md);
  font-weight: 600;
  color: var(--tvh-text);
  padding: var(--tvh-space-2) var(--tvh-space-3);
  cursor: pointer;
  user-select: none;
  list-style: revert;
}

.dvr-entry-drawer__group-title:hover {
  background: color-mix(in srgb, var(--tvh-primary) var(--tvh-hover-strength), transparent);
}

.dvr-entry-drawer__group-title:focus-visible {
  outline: 2px solid var(--tvh-primary);
  outline-offset: -2px;
  border-radius: var(--tvh-radius-md);
}

.dvr-entry-drawer__group[open] > .dvr-entry-drawer__group-title {
  border-bottom: 1px solid var(--tvh-border);
}

.dvr-entry-drawer__group-body {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-3);
}

.dvr-entry-drawer__group-body .ifld {
  display: grid;
  grid-template-columns: 180px 1fr;
  align-items: center;
  gap: var(--tvh-space-3);
}

.dvr-entry-drawer__group-body .ifld__label {
  font-size: var(--tvh-text-md);
  color: var(--tvh-text-muted);
}

.dvr-entry-drawer__group-body .ifld__value {
  font-size: var(--tvh-text-md);
  color: var(--tvh-text);
  min-width: 0;
}

.dvr-entry-drawer__status {
  display: flex;
  align-items: center;
  gap: var(--tvh-space-2);
}

/* A path has no spaces to wrap at. */
.dvr-entry-drawer__path {
  overflow-wrap: anywhere;
}

.dvr-entry-drawer__badge {
  display: inline-block;
  padding: 1px 6px;
  margin-right: 4px;
  background: color-mix(in srgb, var(--tvh-primary) 12%, var(--tvh-bg-surface));
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  font-size: var(--tvh-text-xs);
  color: var(--tvh-text);
}

.dvr-entry-drawer__rating-icon {
  height: 24px;
  width: auto;
  vertical-align: middle;
  margin-right: var(--tvh-space-2);
}

.dvr-entry-drawer__description {
  margin: 0;
  white-space: pre-wrap;
  line-height: 1.5;
  color: var(--tvh-text);
  font-size: var(--tvh-text-md);
}

.dvr-entry-drawer__poster {
  display: block;
  max-width: 100%;
  max-height: 280px;
  height: auto;
  margin: 0 auto;
  border-radius: var(--tvh-radius-sm);
  background: var(--tvh-bg-page);
}

:deep(.dvr-entry-drawer__root) {
  position: relative;
}

.dvr-entry-drawer__resize-handle {
  position: absolute;
  inset-block: 0;
  inset-inline-start: 0;
  width: 6px;
  cursor: col-resize;
  z-index: 10;
  background: transparent;
  transition: background 120ms ease;
  touch-action: none;
}

.dvr-entry-drawer__resize-handle:hover {
  background: color-mix(in srgb, var(--tvh-primary) 30%, transparent);
}

@media (max-width: 767px) {
  .dvr-entry-drawer__resize-handle {
    display: none;
  }

  .dvr-entry-drawer__group-body .ifld {
    grid-template-columns: 1fr;
  }
}
</style>

<!-- Not scoped: PrimeVue teleports the drawer to the body. -->
<style>
.dvr-entry-drawer__root.p-drawer {
  width: 480px;
  max-width: 100%;
  background: var(--tvh-bg-surface);
  color: var(--tvh-text);
}

.dvr-entry-drawer__root .p-drawer-header {
  padding: var(--tvh-space-3) var(--tvh-space-4);
  border-bottom: 1px solid var(--tvh-border);
}

.dvr-entry-drawer__root .p-drawer-content {
  padding: 0;
  display: flex;
  flex-direction: column;
  flex: 1 1 auto;
  min-height: 0;
}

@media (max-width: 767px) {
  .dvr-entry-drawer__root.p-drawer {
    width: 100%;
  }
}
</style>
