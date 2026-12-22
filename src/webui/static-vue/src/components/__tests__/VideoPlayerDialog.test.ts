// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * VideoPlayerDialog — unit tests. Verifies the <video> src wiring
 * (the profile resolved by the streamProfiles store), the Channel
 * dropdown (fetched from channel/grid on open; the sole way to pick
 * what to watch — issue #2183), the on-close teardown (pause + load)
 * that releases the server-side streaming subscription, the error
 * overlay (including the neutral one for an error before any
 * `progress` event) and the per-channel failed-profile flag.
 *
 * jsdom doesn't implement HTMLMediaElement play/pause/load, so we
 * stub those on the prototype.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { defineComponent, h, ref, type Component } from 'vue'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { setActivePinia, createPinia } from 'pinia'
import PrimeVue from 'primevue/config'
import VideoPlayerDialog from '../VideoPlayerDialog.vue'
import { useVideoPlayer } from '@/composables/useVideoPlayer'
import { useStreamProfilesStore } from '@/stores/streamProfiles'
import { useAccessStore } from '@/stores/access'
import type { Access } from '@/types/access'
import { DIALOG_PASSTHROUGH_STUB } from './__helpers__/idnodeEditorTestUtils'

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({
  apiCall: (...args: unknown[]) => apiMock(...args),
}))

const pauseStub = vi.fn()
const loadStub = vi.fn()

const CHANNELS = [
  { uuid: 'ch-abc', name: 'BBC One', number: 1 },
  { uuid: 'ch-def', name: 'ITV', number: 3 },
]

/* Wire apiMock so the streamProfiles store resolves to the given
 * stream profiles (one named "webtv" by default; the profile dropdown
 * only shows with more than one) and channel/grid returns two
 * channels. */
function mockApi(profiles = ['webtv']) {
  apiMock.mockImplementation((endpoint: string) => {
    if (endpoint === 'profile/list') {
      return Promise.resolve({
        entries: profiles.map((val, i) => ({ key: `p${i + 1}`, val })),
      })
    }
    if (endpoint === 'channel/grid') {
      return Promise.resolve({ entries: CHANNELS })
    }
    return Promise.resolve({ entries: [] })
  })
}

/* Minimal v-model-capable stand-in for PrimeVue's Select — a native
 * <select> so tests can drive channel/profile changes. The attributes
 * land on the <select>, so the channel select keeps its
 * __channel-select class. The `value` and `option` slots render next
 * to it, since an <option> cannot hold markup. */
const SelectStub = defineComponent({
  inheritAttrs: false,
  props: {
    modelValue: { type: [String, Number], default: '' },
    options: { type: Array, default: () => [] },
    optionValue: { type: String, default: '' },
    optionLabel: { type: String, default: '' },
  },
  emits: ['update:modelValue'],
  setup(props, { emit, attrs, slots }) {
    const options = () => props.options as Array<Record<string, unknown>>
    return () => [
      h(
        'select',
        {
          ...attrs,
          class: ['select-stub', attrs.class],
          value: props.modelValue,
          onChange: (e: Event) =>
            emit('update:modelValue', (e.target as HTMLSelectElement).value),
        },
        options().map((o) =>
          h(
            'option',
            { value: props.optionValue ? o[props.optionValue] : o },
            String(props.optionLabel ? o[props.optionLabel] : o),
          ),
        ),
      ),
      slots.value &&
        h(
          'span',
          { class: 'select-stub__value' },
          slots.value({ value: props.modelValue, placeholder: '' }),
        ),
      slots.option &&
        h(
          'ul',
          { class: 'select-stub__options' },
          options().map((o, index) =>
            h('li', slots.option!({ option: o, selected: false, index })),
          ),
        ),
    ]
  },
})

/* Records the v-tooltip text on the element so tests can read it. */
const tooltipStub = {
  mounted(el: HTMLElement, binding: { value: unknown }) {
    el.dataset.tooltip = String(binding.value ?? '')
  },
  updated(el: HTMLElement, binding: { value: unknown }) {
    el.dataset.tooltip = String(binding.value ?? '')
  },
}

/* Stub vue-router so <router-link> mounts without a router. The
 * target lands on `data-to` so tests can check the destination. */
const routerLinkStub = {
  name: 'RouterLink',
  props: ['to'],
  template: '<a :data-to="JSON.stringify(to)"><slot /></a>',
}

beforeEach(() => {
  setActivePinia(createPinia())
  apiMock.mockReset()
  pauseStub.mockReset()
  loadStub.mockReset()
  localStorage.clear()
  HTMLMediaElement.prototype.pause = pauseStub
  HTMLMediaElement.prototype.load = loadStub
})

afterEach(() => {
  const player = useVideoPlayer()
  player.close()
  player.profile.value = ''
})

function mountDialog(dialog: Component = DIALOG_PASSTHROUGH_STUB) {
  return mount(VideoPlayerDialog, {
    global: {
      stubs: {
        /* Tested on its own, see PlayerRecordButton.test.ts. */
        PlayerRecordButton: true,
        Dialog: dialog,
        Select: SelectStub,
        'router-link': routerLinkStub,
      },
      directives: { tooltip: tooltipStub },
    },
  })
}

const TARGET = { channelUuid: 'ch-abc', title: 'News at Ten' }

/* happy-dom leaves <video>.error null; plant a MediaError, then fire
 * the error event. */
async function failWith(
  wrapper: ReturnType<typeof mountDialog>,
  code: number,
  message = '',
) {
  const video = wrapper.find('video')
  Object.defineProperty(video.element, 'error', {
    configurable: true,
    value: { code, message },
  })
  await video.trigger('error')
}

/* The neutral message for an error before any `progress` event. */
const NOT_STARTED = /The stream did not start/

/* Unmount each mounted dialog after its test — VideoPlayerDialog
 * subscribes to the `useVideoPlayer` module singleton, so a
 * lingering instance would react to a later test's open()/close(). */
enableAutoUnmount(afterEach)

/* Plant the media time and, unless `counters` is false, Chromium's
 * decoded-byte counters on the <video> (happy-dom has neither
 * counter), for the "No sound" check. */
function setMedia(
  wrapper: ReturnType<typeof mountDialog>,
  time: number,
  audioBytes: number,
  videoBytes: number,
  counters = true,
) {
  const el = wrapper.find('video').element
  Object.defineProperty(el, 'currentTime', { configurable: true, value: time })
  if (!counters) return
  Object.defineProperty(el, 'webkitAudioDecodedByteCount', {
    configurable: true,
    value: audioBytes,
  })
  Object.defineProperty(el, 'webkitVideoDecodedByteCount', {
    configurable: true,
    value: videoBytes,
  })
}

/* Start playback at media time 0, then report the counters at `time`. */
async function playFor(
  wrapper: ReturnType<typeof mountDialog>,
  time: number,
  audioBytes: number,
  videoBytes: number,
  counters = true,
) {
  setMedia(wrapper, 0, 0, 0, counters)
  await wrapper.find('video').trigger('playing')
  setMedia(wrapper, time, audioBytes, videoBytes, counters)
  await wrapper.find('video').trigger('timeupdate')
}

describe('VideoPlayerDialog', () => {
  it('renders nothing while closed', () => {
    const wrapper = mountDialog()
    expect(wrapper.find('video').exists()).toBe(false)
  })

  it('renders a <video> with the selected-profile stream URL when open', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    const video = wrapper.find('video')
    expect(video.exists()).toBe(true)
    expect(video.attributes('src')).toBe('/stream/channel/ch-abc?profile=webtv')
  })

  it("hides the native controls' Download and Playback speed items", async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    /* An attribute, not a property: the DOM property is controlsList. */
    expect(wrapper.find('video').attributes('controlslist')).toBe('nodownload noplaybackrate')
  })

  /* The "No sound" notice: best effort, Chromium's counters only. */
  it('says when the browser plays the picture without sound', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    /* The live region is there, empty, before the notice. */
    const region = wrapper.find('[aria-live="polite"]')
    expect(region.exists()).toBe(true)
    expect(region.text()).toBe('')

    /* Chrome with MP2 audio: video bytes grow, audio bytes stay 0. */
    await playFor(wrapper, 3.5, 0, 5000)

    expect(region.text()).toMatch(/No sound/)
    /* The profile did play, so it is not flagged. */
    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBeFalsy()
  })

  it('shows no notice without the Chromium counters', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* Safari, Firefox: no counters, so the check cannot tell. */
    await playFor(wrapper, 3.5, 0, 5000, false)

    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('waits 3 s of media time before checking the audio', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 2.5, 0, 5000)

    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('shows no notice when the browser decodes audio', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 3.5, 10, 5000)

    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('hides the notice behind the error overlay', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 3.5, 0, 5000)
    expect(wrapper.text()).toMatch(/No sound/)

    await failWith(wrapper, 3)
    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('clears the notice on a profile switch and checks again', async () => {
    mockApi(['matroska', 'pass'])
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 3.5, 0, 5000)
    expect(wrapper.text()).toMatch(/No sound/)

    await wrapper.find('.video-player-dialog__profile-select').setValue('pass')
    await flushPromises()
    expect(wrapper.text()).not.toMatch(/No sound/)

    /* Once the new stream plays, the old notice is gone. */
    await playFor(wrapper, 1, 0, 5000)
    expect(wrapper.text()).not.toMatch(/No sound/)

    /* The new profile gets its own check. */
    setMedia(wrapper, 3.5, 0, 9000)
    await wrapper.find('video').trigger('timeupdate')
    expect(wrapper.text()).toMatch(/No sound/)
  })

  it('clears the notice when reopened without a channel', async () => {
    mockApi()
    const player = useVideoPlayer()
    player.open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 3.5, 0, 5000)
    expect(wrapper.text()).toMatch(/No sound/)

    /* Without a channel the stream URL stays empty, so only the reset
     * on open clears the notice. */
    player.close()
    await flushPromises()
    player.open()
    await flushPromises()

    expect(wrapper.text()).toMatch(/Select a channel to watch/)
    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('counts the 3 s from the media time playback started at', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    setMedia(wrapper, 100, 0, 0)
    await wrapper.find('video').trigger('playing')
    setMedia(wrapper, 102.5, 0, 5000)
    await wrapper.find('video').trigger('timeupdate')
    expect(wrapper.text()).not.toMatch(/No sound/)

    setMedia(wrapper, 103.5, 0, 6000)
    await wrapper.find('video').trigger('timeupdate')
    expect(wrapper.text()).toMatch(/No sound/)
  })

  it('checks once per load, not again after a stall', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await playFor(wrapper, 3.5, 10, 5000)
    expect(wrapper.text()).not.toMatch(/No sound/)

    /* Chrome fires `playing` again after a stall. That must not arm a
     * second check, even if the counters would now read as silence. */
    setMedia(wrapper, 10, 0, 9000)
    await wrapper.find('video').trigger('playing')
    setMedia(wrapper, 20, 0, 10000)
    await wrapper.find('video').trigger('timeupdate')

    expect(wrapper.text()).not.toMatch(/No sound/)
  })

  it('fetches enabled channels for the Channel dropdown on open', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    mountDialog()
    await flushPromises()
    expect(apiMock).toHaveBeenCalledWith(
      'channel/grid',
      expect.objectContaining({ sort: 'number', dir: 'ASC' }),
    )
  })

  it('opens channel-less with a prompt and no stream when no channel is passed', async () => {
    mockApi()
    useVideoPlayer().open() /* Live TV launcher: no channel preselected */
    const wrapper = mountDialog()
    await flushPromises()
    expect(wrapper.text()).toMatch(/Select a channel to watch/)
    expect(wrapper.find('video').attributes('src')).toBeFalsy()
  })

  it('points the stream at the channel picked from the dropdown', async () => {
    mockApi()
    useVideoPlayer().open()
    const wrapper = mountDialog()
    await flushPromises()

    await wrapper.find('.video-player-dialog__channel-select').setValue('ch-def')
    await flushPromises()
    expect(wrapper.find('video').attributes('src')).toBe(
      '/stream/channel/ch-def?profile=webtv',
    )
  })

  it('tears the video down on close (pause + load)', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    expect(wrapper.find('video').exists()).toBe(true)

    useVideoPlayer().close()
    await flushPromises()

    /* The isOpen→false watcher runs before the dialog content
     * unmounts, so the teardown reaches the still-mounted element. */
    expect(pauseStub).toHaveBeenCalled()
    expect(loadStub).toHaveBeenCalled()
    expect(wrapper.find('video').exists()).toBe(false)
  })

  it('tears down a <video> that the dialog drops while it stays open', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    /* PrimeVue's Dialog rebuilds its content while it stays open when
     * the player is reopened during the close animation. This stand-in
     * rebuilds it whenever `generation` changes. */
    const generation = ref(0)
    const RebuildingDialog = {
      template: '<div v-if="visible" :key="generation"><slot /></div>',
      props: ['visible'],
      setup: () => ({ generation }),
    }
    const wrapper = mountDialog(RebuildingDialog)
    await flushPromises()
    const dropped = wrapper.find('video').element
    loadStub.mockClear()

    generation.value++
    await flushPromises()

    /* The dropped element lets go of its stream, the new one plays. */
    expect(dropped.hasAttribute('src')).toBe(false)
    expect(loadStub.mock.contexts).toContain(dropped)
    const video = wrapper.find('video')
    expect(video.element).not.toBe(dropped)
    expect(video.attributes('src')).toBe('/stream/channel/ch-abc?profile=webtv')
  })

  it('keeps playing on a click outside the dialog, closes on Escape', async () => {
    mockApi()
    mount(VideoPlayerDialog, {
      global: {
        plugins: [PrimeVue],
        /* The Dialog listens for Escape only after its real
         * transition's enter hook. */
        stubs: {
          PlayerRecordButton: true,
          Select: SelectStub,
          'router-link': routerLinkStub,
          transition: false,
        },
        directives: { tooltip: tooltipStub },
      },
    })
    useVideoPlayer().open(TARGET)
    await flushPromises()
    const mask = document.querySelector('.p-dialog-mask')!
    expect(mask.querySelector('video')).not.toBeNull()

    mask.dispatchEvent(new MouseEvent('mousedown', { bubbles: true }))
    mask.dispatchEvent(new MouseEvent('mouseup', { bubbles: true }))
    await flushPromises()
    expect(useVideoPlayer().isOpen.value).toBe(true)
    expect(pauseStub).not.toHaveBeenCalled()

    document.dispatchEvent(new KeyboardEvent('keydown', { code: 'Escape' }))
    await flushPromises()
    expect(useVideoPlayer().isOpen.value).toBe(false)
  })

  it('shows the error overlay (video stays mounted) on a media error', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await wrapper.find('video').trigger('progress')
    await wrapper.find('video').trigger('error')
    /* The <video> stays mounted across errors; the failure renders
     * as an overlay so teardown / reload keep a stable element. */
    expect(wrapper.find('video').exists()).toBe(true)
    expect(wrapper.text()).toMatch(/Playback failed/)
  })

  it('flags the profile in the store on a decode error', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    const video = wrapper.find('video')
    /* Media data arrived, so the error is about the stream itself. */
    await video.trigger('progress')
    /* jsdom leaves <video>.error null; plant a decode MediaError. */
    Object.defineProperty(video.element, 'error', {
      configurable: true,
      value: { code: 3 },
    })
    await video.trigger('error')

    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBe(true)
  })

  it('does not flag the profile on a transient network error', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    const video = wrapper.find('video')
    await video.trigger('progress')
    Object.defineProperty(video.element, 'error', {
      configurable: true,
      value: { code: 2 },
    })
    await video.trigger('error')

    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBeFalsy()
  })

  it('clears an earlier failure flag when the profile plays', async () => {
    mockApi()
    const store = useStreamProfilesStore()
    store.markProfileFailed('webtv', 'ch-abc')
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* The stream starts on webtv — its earlier-this-session flag
     * should drop. */
    await wrapper.find('video').trigger('playing')
    expect(store.failedProfiles.get('ch-abc')?.has('webtv')).toBeFalsy()
  })

  it('flags a failed profile in the list and on the selected value, with a tooltip', async () => {
    mockApi(['matroska', 'pass'])
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    expect(wrapper.find('.video-player-dialog__profile-warn').exists()).toBe(false)

    await wrapper.find('video').trigger('progress')
    await failWith(wrapper, 4)

    const text = 'Failed to play this channel earlier this session'
    const value = wrapper.find('.select-stub__value')
    expect(value.text()).toBe('matroska')
    const warn = value.find('.video-player-dialog__profile-warn')
    expect(warn.attributes('data-tooltip')).toBe(text)
    expect(warn.attributes('aria-label')).toBe(text)
    const options = wrapper.findAll('.select-stub__options li')
    expect(options.map((o) => o.find('.video-player-dialog__profile-warn').exists())).toEqual([
      true,
      false,
    ])
    const optionWarn = options[0].find('.video-player-dialog__profile-warn')
    expect(optionWarn.attributes('data-tooltip')).toBe(text)
    expect(optionWarn.attributes('aria-label')).toBe(text)
  })

  it('flags a failed profile only on the channel it failed on', async () => {
    mockApi(['matroska', 'pass'])
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* matroska fails on an MPEG-2 channel and plays an H.264 one. */
    await wrapper.find('video').trigger('progress')
    await failWith(wrapper, 3)
    expect(wrapper.find('.video-player-dialog__profile-warn').exists()).toBe(true)

    await wrapper.find('.video-player-dialog__channel-select').setValue('ch-def')
    await flushPromises()
    expect(wrapper.find('.video-player-dialog__profile-warn').exists()).toBe(false)

    await wrapper.find('.video-player-dialog__channel-select').setValue('ch-abc')
    await flushPromises()
    expect(wrapper.find('.video-player-dialog__profile-warn').exists()).toBe(true)
  })

  it('flags two profiles on one channel and clears only the one that plays', async () => {
    mockApi(['matroska', 'pass'])
    const store = useStreamProfilesStore()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    const listIcons = () =>
      wrapper
        .findAll('.select-stub__options li')
        .map((o) => o.find('.video-player-dialog__profile-warn').exists())
    const valueIcon = () =>
      wrapper.find('.select-stub__value .video-player-dialog__profile-warn').exists()

    /* Nothing else changes between the two flags, so the second icon
     * shows only if adding to the channel's set is reactive. */
    store.markProfileFailed('matroska', 'ch-abc')
    await flushPromises()
    store.markProfileFailed('pass', 'ch-abc')
    await flushPromises()
    expect(listIcons()).toEqual([true, true])
    expect(valueIcon()).toBe(true)

    /* The selected profile, matroska, plays. */
    await wrapper.find('video').trigger('playing')
    expect(listIcons()).toEqual([false, true])
    expect(valueIcon()).toBe(false)
  })

  it("clears only the playing channel's failure flag", async () => {
    mockApi(['pass', 'webtv'])
    const store = useStreamProfilesStore()
    store.markProfileFailed('pass', 'ch-abc')
    store.markProfileFailed('pass', 'ch-def')
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await wrapper.find('video').trigger('playing')
    expect(store.failedProfiles.get('ch-abc')?.has('pass')).toBe(false)
    expect(store.failedProfiles.get('ch-def')?.has('pass')).toBe(true)
  })

  it('names both causes and flags nothing on an error before any progress', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* A zero-byte close or a 503 (Chrome and WebKit), or a stream
     * WebKit cannot play: code 4 and no progress event. */
    await failWith(wrapper, 4)

    expect(wrapper.find('video').exists()).toBe(true)
    expect(wrapper.text()).toMatch(NOT_STARTED)
    expect(wrapper.text()).toMatch(/no free tuner/)
    expect(wrapper.text()).toMatch(/cannot play it with profile "webtv"/)
    expect(wrapper.text()).not.toMatch(/Playback failed/)
    /* Code 4 would point at the profile, so the detail is left out. */
    expect(wrapper.text()).not.toMatch(/format not supported/)
    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBeFalsy()
  })

  it('does not read the error message', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* Only the progress event decides. The message is engine-specific
     * text and gets no say. */
    await failWith(wrapper, 4, 'any engine-specific text')
    expect(wrapper.text()).toMatch(NOT_STARTED)
  })

  it('blames and flags the profile on an error after progress', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* Chrome with a stream it cannot decode: progress, then code 4. */
    await wrapper.find('video').trigger('progress')
    await failWith(wrapper, 4)

    expect(wrapper.text()).toMatch(/Playback failed/)
    expect(wrapper.text()).toMatch(/format not supported/)
    expect(wrapper.text()).not.toMatch(NOT_STARTED)
    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBe(true)
  })

  it('links an admin to Status → Log and closes the player on click', async () => {
    mockApi()
    useAccessStore().data = { admin: true, dvr: true } as Access
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await failWith(wrapper, 4)

    const link = wrapper.find('a[data-to]')
    expect(link.exists()).toBe(true)
    expect(JSON.parse(link.attributes('data-to')!)).toEqual({ name: 'status-log' })
    await link.trigger('click')
    expect(useVideoPlayer().isOpen.value).toBe(false)
  })

  it('offers no Log link to a non-admin user', async () => {
    mockApi()
    useAccessStore().data = { admin: false, dvr: true } as Access
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await failWith(wrapper, 4)

    expect(wrapper.text()).toMatch(NOT_STARTED)
    expect(wrapper.find('a[data-to]').exists()).toBe(false)
  })

  it('offers no Log link on an error after progress', async () => {
    mockApi()
    useAccessStore().data = { admin: true, dvr: true } as Access
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await wrapper.find('video').trigger('progress')
    await failWith(wrapper, 4)

    expect(wrapper.find('a[data-to]').exists()).toBe(false)
  })

  it('clears the not-started message on a channel switch', async () => {
    mockApi()
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    await failWith(wrapper, 4)
    expect(wrapper.text()).toMatch(NOT_STARTED)

    await wrapper.find('.video-player-dialog__channel-select').setValue('ch-def')
    await flushPromises()
    expect(wrapper.text()).not.toMatch(NOT_STARTED)
  })

  it("forgets the previous load's progress on a profile switch", async () => {
    mockApi(['matroska', 'pass'])
    useVideoPlayer().open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()

    /* The first profile's stream got going… */
    await wrapper.find('video').trigger('progress')

    /* …the next one never does. Its error must not count the earlier
     * progress, or the new profile would be flagged. */
    await wrapper.find('.video-player-dialog__profile-select').setValue('pass')
    await flushPromises()
    await failWith(wrapper, 4)

    expect(wrapper.text()).toMatch(NOT_STARTED)
    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('pass')).toBeFalsy()
  })

  it('forgets the progress when reopened', async () => {
    mockApi()
    const player = useVideoPlayer()
    player.open(TARGET)
    const wrapper = mountDialog()
    await flushPromises()
    await wrapper.find('video').trigger('progress')

    /* Reopening starts a new load, so the earlier progress must not
     * count for it. */
    player.close()
    await flushPromises()
    player.open(TARGET)
    await flushPromises()
    await failWith(wrapper, 4)

    expect(wrapper.text()).toMatch(NOT_STARTED)
    expect(useStreamProfilesStore().failedProfiles.get('ch-abc')?.has('webtv')).toBeFalsy()
  })
})
