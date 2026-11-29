// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * AccessCheckDialog: sends the username and address to
 * access/entry/check, shows the rights with the class labels, says why
 * a login gets nothing and lists the entries that applied.
 */
import { describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import AccessCheckDialog from '../AccessCheckDialog.vue'
import { ApiError } from '@/api/errors'
import { useAccessStore } from '@/stores/access'
import type { Access } from '@/types/access'
import {
  DIALOG_PASSTHROUGH_STUB,
  setupApiMockReset,
} from '@/components/__tests__/__helpers__/idnodeEditorTestUtils'

const apiMock = vi.fn()
vi.mock('@/api/client', () => ({
  apiCall: (...args: unknown[]) => apiMock(...args),
}))

setupApiMockReset(apiMock)

/* The parts of the access class the dialog reads. */
const ACCESS_CLASS = {
  props: [
    { id: 'username', caption: 'Username' },
    { id: 'webui', caption: 'Web interface' },
    { id: 'admin', caption: 'Admin' },
    {
      id: 'streaming',
      caption: 'Streaming',
      enum: [
        { key: 'basic', val: 'Basic' },
        { key: 'advanced', val: 'Advanced' },
        { key: 'htsp', val: 'HTSP' },
      ],
    },
    {
      id: 'dvr',
      caption: 'Video recorder',
      enum: [
        { key: 'basic', val: 'Basic' },
        { key: 'all', val: 'View all' },
      ],
    },
    {
      id: 'uilevel',
      caption: 'User interface level',
      enum: [
        { key: -1, val: 'Default' },
        { key: 0, val: 'Basic' },
        { key: 2, val: 'Expert' },
      ],
    },
    {
      id: 'conn_limit_type',
      enum: [
        { key: 0, val: 'All (Streaming plus DVR)' },
        { key: 1, val: 'Streaming' },
        { key: 2, val: 'DVR' },
      ],
    },
    { id: 'conn_limit', caption: 'Limit connections' },
  ],
}

function checkResult(over: Record<string, unknown> = {}) {
  return {
    result: 'entries',
    match: true,
    password: true,
    entries: [
      { uuid: 'u1', username: '*', prefix: '0.0.0.0/0', comment: 'everyone', reset: false },
      { uuid: 'u2', username: 'alice', prefix: '192.0.2.0/24', comment: '', reset: true },
    ],
    webui: true,
    admin: false,
    streaming: ['basic', 'htsp'],
    dvr: [],
    htsp_anonymize: false,
    uilevel: 0,
    channel_min: '50',
    channel_max: '100',
    channel_tag: ['News'],
    conn_limit: 0,
    conn_limit_streaming: 2,
    conn_limit_dvr: 0,
    ...over,
  }
}

function routeApi(check: unknown) {
  apiMock.mockImplementation((endpoint: string) => {
    if (endpoint === 'idnode/class') return Promise.resolve(ACCESS_CLASS)
    if (endpoint === 'access/entry/userlist')
      return Promise.resolve({ entries: [{ key: 'alice', val: 'alice' }] })
    if (endpoint === 'access/entry/check')
      return check instanceof Error ? Promise.reject(check) : Promise.resolve(check)
    return Promise.resolve({})
  })
}

function checkCalls() {
  return apiMock.mock.calls.filter(([endpoint]) => endpoint === 'access/entry/check')
}

function rowsOf(wrapper: ReturnType<typeof mount>) {
  const dts = wrapper.findAll('dt').map((d) => d.text())
  const dds = wrapper.findAll('dd').map((d) => d.text())
  return Object.fromEntries(dts.map((k, i) => [k, dds[i]]))
}

/* address is the session's own, which the dialog reads from the
 * access store. */
function mountDialog({ username, address }: { username?: string; address?: string } = {}) {
  if (address) useAccessStore().data = { address } as Access
  return mount(AccessCheckDialog, {
    props: { visible: true, username },
    global: { stubs: { Dialog: DIALOG_PASSTHROUGH_STUB } },
  })
}

describe('AccessCheckDialog', () => {
  it('runs on open with the prefilled user and the session address', async () => {
    routeApi(checkResult())
    const wrapper = mountDialog({ username: 'alice', address: '192.0.2.5' })
    await flushPromises()
    expect(checkCalls()).toEqual([
      ['access/entry/check', { username: 'alice', address: '192.0.2.5' }],
    ])
    const rows = rowsOf(wrapper)
    expect(rows['Web interface']).toBe('Yes')
    expect(rows['Admin']).toBe('No')
    expect(rows['Streaming']).toBe('Basic, HTSP')
    expect(rows['Video recorder']).toBe('None')
    expect(rows['User interface level']).toBe('Basic')
    expect(rows['Channel numbers']).toBe('50 – 100')
    expect(rows['Channel tags']).toBe('News')
    expect(rows['Limit connections']).toBe('Streaming: 2')
  })

  it('does not run without an address, and sends no username for an anonymous client', async () => {
    routeApi(checkResult({ match: false, password: undefined }))
    const wrapper = mountDialog()
    await flushPromises()
    expect(checkCalls()).toHaveLength(0)
    const check = wrapper.findAll('button').find((b) => b.text() === 'Check')!
    expect(check.attributes('disabled')).toBeDefined()

    const inputs = wrapper.findAll('input')
    await inputs[1].setValue(' 198.51.100.7 ')
    await check.trigger('click')
    await flushPromises()
    expect(checkCalls()).toEqual([
      ['access/entry/check', { username: undefined, address: '198.51.100.7' }],
    ])
    /* An anonymous client keeps the "*" rights, so no warning. */
    expect(wrapper.find('output').exists()).toBe(false)
  })

  it('lists the entries in order, marks the one that clears the rights and opens one on click', async () => {
    routeApi(checkResult())
    const wrapper = mountDialog({ username: 'alice', address: '192.0.2.5' })
    await flushPromises()
    const items = wrapper.findAll('li')
    expect(items.map((li) => li.find('button').text())).toEqual([
      '* · 0.0.0.0/0 · everyone',
      'alice · 192.0.2.0/24',
    ])
    expect(items[0].text()).not.toContain('Clears the rights above')
    expect(items[1].text()).toContain('Clears the rights above')
    await items[1].find('button').trigger('click')
    expect(wrapper.emitted('openEntry')).toEqual([['u2']])
  })

  it('shows no connection limit as No limit, not None', async () => {
    routeApi(checkResult({ conn_limit_streaming: 0 }))
    const wrapper = mountDialog({ username: 'alice', address: '192.0.2.5' })
    await flushPromises()
    expect(rowsOf(wrapper)['Limit connections']).toBe('No limit')
  })

  it('tells an empty restriction list from no restriction', async () => {
    routeApi(checkResult({ channel_tag: [], profile: undefined, dvr_config: [] }))
    const wrapper = mountDialog({ username: 'dave', address: '192.0.2.1' })
    await flushPromises()
    const rows = rowsOf(wrapper)
    expect(rows['Channel tags']).toBe('None')
    expect(rows['Streaming profiles']).toBe('Any')
    expect(rows['DVR configuration profiles']).toBe('None')
  })

  it.each([
    ['100', '0', 'None'],
    ['20', '10', 'None'],
    ['3.2', '3.10', '3.2 – 3.10'],
    ['5', '5', '5 – 5'],
  ])('shows the channel range %s to %s as %s', async (min, max, shown) => {
    routeApi(checkResult({ channel_min: min, channel_max: max }))
    const wrapper = mountDialog({ username: 'erin', address: '192.0.2.1' })
    await flushPromises()
    expect(rowsOf(wrapper)['Channel numbers']).toBe(shown)
  })

  it('says why a named login gets nothing', async () => {
    routeApi(checkResult({ match: false, webui: false, streaming: [] }))
    const wrapper = mountDialog({ username: 'alice', address: '203.0.113.8' })
    await flushPromises()
    expect(wrapper.find('output').text()).toContain(
      'No enabled entry for this username matches this address',
    )
  })

  it('warns when the user has no enabled password', async () => {
    routeApi(checkResult({ password: false }))
    const wrapper = mountDialog({ username: 'bob', address: '203.0.113.8' })
    await flushPromises()
    expect(wrapper.find('output').text()).toContain('no enabled password')
  })

  it.each([
    ['blocked', 'blocked by an IP blocking record'],
    ['superuser', 'This is the superuser'],
    ['noacl', 'Access control is off'],
  ])('explains the %s result', async (result, text) => {
    routeApi(checkResult({ result, entries: [], match: undefined, password: undefined }))
    const wrapper = mountDialog({ username: 'alice', address: '198.51.100.1' })
    await flushPromises()
    expect(wrapper.find('output').text()).toContain(text)
    expect(wrapper.find('ol').exists()).toBe(false)
  })

  it('asks for a real address when the server rejects it', async () => {
    routeApi(new ApiError(400, 'Bad Request', ''))
    const wrapper = mountDialog({ username: 'alice', address: 'nonsense' })
    await flushPromises()
    expect(wrapper.find('[role="alert"]').text()).toBe('Enter an IPv4 or IPv6 address.')
    expect(wrapper.find('dl').exists()).toBe(false)
  })

  it('offers the usernames of the access entries', async () => {
    routeApi(checkResult())
    const wrapper = mountDialog()
    await flushPromises()
    expect(wrapper.findAll('datalist option').map((o) => o.attributes('value'))).toEqual([
      'alice',
    ])
  })
})
