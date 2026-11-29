<!--
  SPDX-License-Identifier: GPL-3.0-or-later
  Copyright (C) 2026 Tvheadend contributors
-->
<script setup lang="ts">
/*
 * Check access: what a login with a username from an address gets
 * from all the access entries together, as `api/access/entry/check`
 * computes it with the same code as a real login.
 *
 * The entries apply top-down. Rights add up, an entry that changes
 * the rights but gives none clears them, and the other parameters
 * are replaced or narrowed. That is hard to follow from the grid, so
 * the dialog shows the result and the entries that made it.
 *
 * Row labels and option names come from the access class metadata,
 * so the server's translations apply.
 */
import { computed, ref, useId, watch } from 'vue'
import Dialog from 'primevue/dialog'
import { apiCall } from '@/api/client'
import { ApiError } from '@/api/errors'
import { useI18n } from '@/composables/useI18n'
import { useIdnodeClassStore } from '@/stores/idnodeClass'
import { useAccessStore } from '@/stores/access'

const { t } = useI18n()

const props = defineProps<{
  visible: boolean
  /* Prefilled username, empty for a client that does not log in. */
  username?: string
}>()

const emit = defineEmits<{
  close: []
  openEntry: [uuid: string]
}>()

interface CheckEntry {
  uuid: string
  username: string
  prefix: string
  comment: string
  reset: boolean
}

interface CheckResult {
  result: 'entries' | 'blocked' | 'superuser' | 'noacl'
  match?: boolean
  password?: boolean
  entries: CheckEntry[]
  webui: boolean
  admin: boolean
  streaming: string[]
  dvr: string[]
  htsp_anonymize: boolean
  uilevel?: number
  profile?: string[]
  dvr_config?: string[]
  channel_min?: string
  channel_max?: string
  channel_tag?: string[]
  channel_tag_exclude?: string[]
  conn_limit: number
  conn_limit_streaming: number
  conn_limit_dvr: number
}

interface UserListResponse {
  entries?: Array<{ key?: unknown }>
}

const userId = useId()
const addressId = useId()
const usersId = useId()

const user = ref('')
const addressInput = ref('')
const users = ref<string[]>([])
const result = ref<CheckResult | null>(null)
/* The username the shown result is for, not the one being typed. */
const checkedUser = ref('')
const error = ref<string | null>(null)
const busy = ref(false)
/* Bumped on every check and every open, so a late answer is dropped. */
let request = 0

const classStore = useIdnodeClassStore()
const accessStore = useAccessStore()

watch(
  () => props.visible,
  (visible) => {
    request++
    busy.value = false
    if (!visible) return
    user.value = props.username ?? ''
    /* The admin's own address, as the server reports it to this
     * session. With it the check runs right away. */
    addressInput.value = accessStore.data?.address ?? ''
    result.value = null
    error.value = null
    void classStore.ensure('access')
    void loadUsers()
    if (addressInput.value) void runCheck()
  },
  { immediate: true },
)

async function loadUsers() {
  try {
    const res = await apiCall<UserListResponse>('access/entry/userlist')
    users.value = (res.entries ?? [])
      .map((e) => e.key)
      .filter((k): k is string => typeof k === 'string' && k.length > 0)
  } catch {
    /* Only the suggestions are lost, the field still takes any name. */
    users.value = []
  }
}

async function runCheck() {
  const addr = addressInput.value.trim()
  if (!addr) return
  const name = user.value.trim()
  const req = ++request
  busy.value = true
  error.value = null
  try {
    const res = await apiCall<CheckResult>('access/entry/check', {
      username: name || undefined,
      address: addr,
    })
    if (req !== request) return
    result.value = res
    checkedUser.value = name
  } catch (e) {
    if (req !== request) return
    result.value = null
    if (e instanceof ApiError && e.status === 400)
      error.value = t('Enter an IPv4 or IPv6 address.')
    else error.value = e instanceof Error ? e.message : String(e)
  } finally {
    if (req === request) busy.value = false
  }
}

/* ---- Labels from the access class ---- */

const classProps = computed(
  () => new Map((classStore.get('access')?.props ?? []).map((p) => [p.id, p])),
)

function caption(id: string, fallback: string): string {
  return classProps.value.get(id)?.caption ?? fallback
}

function optionNames(id: string, keys: Array<string | number>): string[] {
  const opts = classProps.value.get(id)?.enum
  const list = Array.isArray(opts) ? opts : []
  return keys.map((k) => list.find((o) => String(o.key) === String(k))?.val ?? String(k))
}

function joined(values: string[] | undefined, empty: string): string {
  return values && values.length > 0 ? values.join(', ') : empty
}

/* A restriction list: missing means no restriction, present but empty
 * means nothing is allowed (an excluded tag can empty the allowed
 * list, a deleted profile leaves no name). */
function restricted(values: string[] | undefined, any: string, none: string): string {
  return values == null ? any : joined(values, none)
}

/* Channel numbers as the server formats them, 3 or 3.2. */
function chnumAbove(a: string, b: string): boolean {
  const [a1, a2 = 0] = a.split('.').map(Number)
  const [b1, b2 = 0] = b.split('.').map(Number)
  return a1 > b1 || (a1 === b1 && a2 > b2)
}

/* A channel has to be inside the range, so a minimum above the
 * maximum (an entry with only a minimum, or ranges that do not
 * overlap) allows no channel. */
function channelRange(min: string | undefined, max: string | undefined, any: string, none: string): string {
  if (min == null || max == null) return any
  return chnumAbove(min, max) ? none : `${min} – ${max}`
}

interface Row {
  label: string
  value: string
}

const rows = computed<Row[]>(() => {
  const r = result.value
  if (!r) return []
  const yes = t('Yes')
  const no = t('No')
  const any = t('Any')
  const none = t('None')
  const out: Row[] = [
    { label: caption('webui', t('Web interface')), value: r.webui ? yes : no },
    { label: caption('admin', t('Admin')), value: r.admin ? yes : no },
    {
      label: caption('streaming', t('Streaming')),
      value: joined(optionNames('streaming', r.streaming), none),
    },
    {
      label: caption('dvr', t('Video recorder')),
      value: joined(optionNames('dvr', r.dvr), none),
    },
  ]
  if (r.htsp_anonymize)
    out.push({ label: caption('htsp_anonymize', t('Anonymize HTSP access')), value: yes })
  if (r.uilevel != null)
    out.push({
      label: caption('uilevel', t('User interface level')),
      value: optionNames('uilevel', [r.uilevel])[0],
    })
  out.push(
    { label: caption('profile', t('Streaming profiles')), value: restricted(r.profile, any, none) },
    {
      label: caption('dvr_config', t('DVR configuration profiles')),
      value: restricted(r.dvr_config, any, none),
    },
    { label: t('Channel numbers'), value: channelRange(r.channel_min, r.channel_max, any, none) },
    { label: caption('channel_tag', t('Channel tags')), value: restricted(r.channel_tag, any, none) },
  )
  if (r.channel_tag_exclude?.length)
    out.push({ label: t('Excluded channel tags'), value: joined(r.channel_tag_exclude, none) })
  const limits: string[] = []
  const types = optionNames('conn_limit_type', [0, 1, 2])
  if (r.conn_limit) limits.push(`${types[0]}: ${r.conn_limit}`)
  if (r.conn_limit_streaming) limits.push(`${types[1]}: ${r.conn_limit_streaming}`)
  if (r.conn_limit_dvr) limits.push(`${types[2]}: ${r.conn_limit_dvr}`)
  /* 0 is no limit, so "None" would read as no connections at all. */
  out.push({ label: caption('conn_limit', t('Limit connections')), value: joined(limits, t('No limit')) })
  return out
})

/* ---- Why the result is what it is ---- */

const notice = computed<{ tone: 'error' | 'warn' | 'info'; text: string } | null>(() => {
  const r = result.value
  if (!r) return null
  switch (r.result) {
    case 'blocked':
      return { tone: 'error', text: t('This address is blocked by an IP blocking record, so it gets no access.') }
    case 'superuser':
      return { tone: 'info', text: t('This is the superuser. It has full access and the access entries do not apply.') }
    case 'noacl':
      return { tone: 'info', text: t('Access control is off (--noacl), so everyone has full access.') }
  }
  if (!checkedUser.value) return null
  if (r.match === false)
    return {
      tone: 'error',
      text: t('No enabled entry for this username matches this address, so the login gets no access.'),
    }
  if (r.password === false)
    return {
      tone: 'warn',
      text: t('This user has no enabled password, so the login fails. Below is what a login would get.'),
    }
  return null
})

function entryLabel(e: CheckEntry): string {
  return [e.username || '*', e.prefix, e.comment].filter(Boolean).join(' · ')
}
</script>

<template>
  <Dialog
    :visible="visible"
    :header="t('Check access')"
    class="access-check-dialog"
    modal
    :draggable="false"
    :style="{ width: '560px', maxWidth: 'calc(100vw - 32px)', maxHeight: '90vh' }"
    :breakpoints="{ '768px': '100vw' }"
    @update:visible="(v) => { if (!v) emit('close') }"
  >
    <div class="access-check">
      <p class="access-check__hint">
        {{ t('What a login with this username from this address gets from all the entries together, as if the password was right. Leave the username empty for a client that does not log in.') }}
      </p>
      <div class="access-check__fields">
        <label :for="userId" class="access-check__label">{{ caption('username', t('Username')) }}</label>
        <input
          :id="userId"
          v-model="user"
          class="access-check__input"
          type="text"
          autocomplete="off"
          :list="usersId"
          @keydown.enter.prevent="runCheck"
        />
        <datalist :id="usersId">
          <option v-for="u in users" :key="u" :value="u" />
        </datalist>
        <label :for="addressId" class="access-check__label">{{ t('Client address') }}</label>
        <input
          :id="addressId"
          v-model="addressInput"
          class="access-check__input"
          type="text"
          autocomplete="off"
          placeholder="192.168.1.10"
          @keydown.enter.prevent="runCheck"
        />
      </div>

      <p v-if="error" class="access-check__notice access-check__notice--error" role="alert">
        {{ error }}
      </p>

      <template v-if="result">
        <output
          v-if="notice"
          class="access-check__notice"
          :class="`access-check__notice--${notice.tone}`"
        >
          {{ notice.text }}
        </output>
        <dl class="access-check__rows">
          <template v-for="row in rows" :key="row.label">
            <dt>{{ row.label }}</dt>
            <dd>{{ row.value }}</dd>
          </template>
        </dl>
        <template v-if="result.entries.length > 0">
          <h3 class="access-check__heading">{{ t('Entries that apply, in order') }}</h3>
          <ol class="access-check__entries">
            <li v-for="e in result.entries" :key="e.uuid">
              <button type="button" class="access-check__entry" @click="emit('openEntry', e.uuid)">
                {{ entryLabel(e) }}
              </button>
              <span v-if="e.reset" class="access-check__reset">{{ t('Clears the rights above') }}</span>
            </li>
          </ol>
        </template>
      </template>
    </div>
    <template #footer>
      <button type="button" class="access-check__btn" @click="emit('close')">
        {{ t('Close') }}
      </button>
      <button
        type="button"
        class="access-check__btn access-check__btn--primary"
        :disabled="busy || !addressInput.trim()"
        @click="runCheck"
      >
        {{ t('Check') }}
      </button>
    </template>
  </Dialog>
</template>

<style scoped>
.access-check {
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-3);
  padding: var(--tvh-space-2) 0;
}

.access-check__hint {
  margin: 0;
  color: var(--tvh-text-muted);
  font-size: var(--tvh-text-md);
}

.access-check__fields {
  display: grid;
  grid-template-columns: max-content 1fr;
  align-items: center;
  gap: var(--tvh-space-2) var(--tvh-space-3);
}

.access-check__label {
  font-size: var(--tvh-text-md);
  font-weight: 500;
}

.access-check__input {
  min-height: 36px;
  padding: 6px 10px;
  background: var(--tvh-bg-page);
  color: var(--tvh-text);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  font: inherit;
  font-size: var(--tvh-text-md);
}

.access-check__notice {
  display: block;
  margin: 0;
  padding: var(--tvh-space-2) var(--tvh-space-3);
  border: 1px solid var(--tvh-border);
  border-radius: var(--tvh-radius-sm);
  font-size: var(--tvh-text-md);
}

.access-check__notice--error {
  background: color-mix(in srgb, var(--tvh-error) 15%, var(--tvh-bg-surface));
  border-color: var(--tvh-error);
  color: var(--tvh-error);
}

.access-check__notice--warn {
  background: color-mix(in srgb, var(--tvh-warning) 15%, var(--tvh-bg-surface));
  border-color: var(--tvh-warning);
}

.access-check__notice--info {
  background: color-mix(in srgb, var(--tvh-primary) 10%, var(--tvh-bg-surface));
  border-color: var(--tvh-primary);
}

.access-check__rows {
  display: grid;
  grid-template-columns: max-content 1fr;
  gap: var(--tvh-space-1) var(--tvh-space-3);
  margin: 0;
  font-size: var(--tvh-text-md);
}

.access-check__rows dt {
  color: var(--tvh-text-muted);
}

.access-check__rows dd {
  margin: 0;
  overflow-wrap: anywhere;
}

.access-check__heading {
  margin: var(--tvh-space-2) 0 0;
  font-size: var(--tvh-text-md);
  font-weight: 600;
}

.access-check__entries {
  margin: 0;
  padding-left: var(--tvh-space-6);
  display: flex;
  flex-direction: column;
  gap: var(--tvh-space-1);
  font-size: var(--tvh-text-md);
}

.access-check__entry {
  padding: 0;
  background: none;
  border: none;
  color: var(--tvh-primary);
  font: inherit;
  text-align: left;
  cursor: pointer;
}

.access-check__entry:hover {
  text-decoration: underline;
}

.access-check__reset {
  margin-left: var(--tvh-space-2);
  padding: 0 var(--tvh-space-2);
  border: 1px solid var(--tvh-warning);
  border-radius: var(--tvh-radius-sm);
  font-size: var(--tvh-text-sm);
}

.access-check__input:focus,
.access-check__entry:focus-visible,
.access-check__btn:focus-visible {
  outline: 2px solid var(--tvh-primary);
  outline-offset: 1px;
}

/* Footer buttons, the same look as RecordLengthDialog's. */
.access-check__btn {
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

.access-check__btn:hover:not(:disabled) {
  background: color-mix(in srgb, var(--tvh-primary) var(--tvh-hover-strength), transparent);
}

.access-check__btn:disabled {
  opacity: 0.5;
  cursor: not-allowed;
}

.access-check__btn--primary {
  background: var(--tvh-primary);
  color: var(--tvh-on-primary, #fff);
  border-color: var(--tvh-primary);
}

.access-check__btn--primary:hover:not(:disabled) {
  background: color-mix(in srgb, var(--tvh-primary) 90%, black);
}
</style>
