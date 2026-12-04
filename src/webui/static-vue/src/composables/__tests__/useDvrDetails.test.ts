// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * useDvrDetails — which entry the recording details drawer shows,
 * the steps through the rows of the grid and where focus goes when
 * the drawer closes.
 */
import { afterEach, describe, expect, it } from 'vitest'
import { nextTick, ref } from 'vue'
import { useDvrDetails } from '../useDvrDetails'
import type { BaseRow } from '@/types/grid'

function setup(uuids: string[] = ['a', 'b', 'c']) {
  const rows = ref<BaseRow[]>(uuids.map((uuid) => ({ uuid })))
  const details = useDvrDetails(() => ({ effectiveEntries: rows.value }))
  return { rows, details }
}

afterEach(() => {
  document.body.innerHTML = ''
})

describe('useDvrDetails', () => {
  it('is closed at first', () => {
    const { details } = setup()
    expect(details.detailUuid.value).toBeNull()
    expect(details.canPrevious.value).toBe(false)
    expect(details.canNext.value).toBe(false)
  })

  it('opens on a row and closes again', () => {
    const { details } = setup()
    details.openDetails({ uuid: 'b' })
    expect(details.detailUuid.value).toBe('b')
    details.closeDetails()
    expect(details.detailUuid.value).toBeNull()
  })

  it('ignores a row without a uuid', () => {
    const { details } = setup()
    details.openDetails({ title: 'no uuid' })
    details.openDetails({ uuid: '' })
    expect(details.detailUuid.value).toBeNull()
  })

  it('steps through the rows in the order of the grid', () => {
    const { details } = setup()
    details.openDetails({ uuid: 'a' })
    expect(details.canPrevious.value).toBe(false)
    expect(details.canNext.value).toBe(true)
    details.nextDetails()
    expect(details.detailUuid.value).toBe('b')
    expect(details.canPrevious.value).toBe(true)
    details.nextDetails()
    expect(details.detailUuid.value).toBe('c')
    expect(details.canNext.value).toBe(false)
    details.nextDetails()
    expect(details.detailUuid.value).toBe('c')
    details.previousDetails()
    expect(details.detailUuid.value).toBe('b')
  })

  it('steps in the order the grid shows the rows, not the one they came in', () => {
    /* Grouped by channel: the grid shows a, c (one group), then b. */
    const details = useDvrDetails(() => ({
      effectiveEntries: [{ uuid: 'a' }, { uuid: 'b' }, { uuid: 'c' }],
      displayedEntries: [{ uuid: 'a' }, { uuid: 'c' }, { uuid: 'b' }],
    }))
    details.openDetails({ uuid: 'a' })
    details.nextDetails()
    expect(details.detailUuid.value).toBe('c')
    details.nextDetails()
    expect(details.detailUuid.value).toBe('b')
    expect(details.canNext.value).toBe(false)
  })

  it('follows the rows when the grid sorts or reloads them', () => {
    const { rows, details } = setup()
    details.openDetails({ uuid: 'a' })
    rows.value = [{ uuid: 'c' }, { uuid: 'a' }, { uuid: 'b' }]
    expect(details.canPrevious.value).toBe(true)
    details.previousDetails()
    expect(details.detailUuid.value).toBe('c')
  })

  it('has no steps for an entry that left the grid', () => {
    const { rows, details } = setup()
    details.openDetails({ uuid: 'b' })
    rows.value = [{ uuid: 'a' }, { uuid: 'c' }]
    expect(details.canPrevious.value).toBe(false)
    expect(details.canNext.value).toBe(false)
    details.nextDetails()
    expect(details.detailUuid.value).toBe('b')
  })

  it('works before the grid is mounted', () => {
    const details = useDvrDetails(() => null)
    details.openDetails({ uuid: 'a' })
    expect(details.detailUuid.value).toBe('a')
    expect(details.canNext.value).toBe(false)
  })

  it('returns focus to the control that opened the drawer', () => {
    const { details } = setup()
    const opener = document.createElement('button')
    document.body.append(opener)
    opener.focus()
    details.openDetails({ uuid: 'a' })
    opener.blur()
    details.nextDetails()
    details.closeDetails()
    expect(document.activeElement).toBe(opener)
  })

  it('returns focus to the icon clicked last when the drawer moved to another row', () => {
    const { details } = setup()
    const first = document.createElement('button')
    const second = document.createElement('button')
    document.body.append(first, second)
    first.focus()
    details.openDetails({ uuid: 'a' })
    second.focus()
    details.openDetails({ uuid: 'b' })
    details.closeDetails()
    expect(document.activeElement).toBe(second)
  })

  it('does not take a control inside the drawer for the opener', () => {
    const { details } = setup()
    const opener = document.createElement('button')
    const drawer = document.createElement('div')
    drawer.className = 'dvr-entry-drawer__root'
    const inside = document.createElement('button')
    drawer.append(inside)
    document.body.append(opener, drawer)
    opener.focus()
    details.openDetails({ uuid: 'a' })
    inside.focus()
    details.openDetails({ uuid: 'b' })
    details.closeDetails()
    expect(document.activeElement).toBe(opener)
  })

  it('leaves focus alone when the opener is gone', () => {
    const { details } = setup()
    const opener = document.createElement('button')
    const other = document.createElement('button')
    document.body.append(opener, other)
    opener.focus()
    details.openDetails({ uuid: 'a' })
    opener.remove()
    other.focus()
    details.closeDetails()
    expect(document.activeElement).toBe(other)
  })

  it('closes when another drawer of the view opens', async () => {
    const editing = ref<string | null>(null)
    const details = useDvrDetails(
      () => ({ effectiveEntries: [{ uuid: 'a' }] }),
      () => editing.value !== null,
    )
    details.openDetails({ uuid: 'a' })
    editing.value = 'a'
    await nextTick()
    expect(details.detailUuid.value).toBeNull()
  })

  it('stays open when the other drawer closes or was never open', async () => {
    const editing = ref<string | null>('b')
    const details = useDvrDetails(
      () => ({ effectiveEntries: [{ uuid: 'a' }] }),
      () => editing.value !== null,
    )
    editing.value = null
    await nextTick()
    details.openDetails({ uuid: 'a' })
    await nextTick()
    expect(details.detailUuid.value).toBe('a')
  })

  it('does nothing when closed twice', () => {
    const { details } = setup()
    const opener = document.createElement('button')
    const other = document.createElement('button')
    document.body.append(opener, other)
    opener.focus()
    details.openDetails({ uuid: 'a' })
    details.closeDetails()
    other.focus()
    details.closeDetails()
    expect(document.activeElement).toBe(other)
  })
})
