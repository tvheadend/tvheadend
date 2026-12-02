// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * StreamView — column-wiring tests. StatusGrid and
 * BandwidthChartView are auto-stubbed, and the assertions read the
 * `columns` prop handed to the grid.
 */

import { afterEach, describe, expect, it, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import StreamView from '../StreamView.vue'
import StatusGrid from '@/components/StatusGrid.vue'
import type { ColumnDef } from '@/types/column'

vi.mock('@/composables/useConfirmDialog', () => ({
  useConfirmDialog: () => ({ ask: vi.fn(async () => false) }),
}))
vi.mock('@/composables/useToastNotify', () => ({
  useToastNotify: () => ({ error: vi.fn() }),
}))

function gridColumns(): ColumnDef[] {
  const wrapper = mount(StreamView, {
    global: {
      stubs: {
        StatusGrid: true,
        BandwidthChartView: true,
      },
      directives: { tooltip: () => undefined },
    },
  })
  return wrapper.findComponent(StatusGrid).props('columns') as ColumnDef[]
}

afterEach(() => {
  delete (globalThis as { tvh_locale?: unknown }).tvh_locale
})

describe('StreamView — PID list', () => {
  it('lists the PIDs in ascending order', () => {
    const pids = gridColumns().find((c) => c.field === 'pids')
    expect(pids?.format?.([256, 0, 17], {})).toBe('0, 17, 256')
  })

  it('reuses the Classic "all" msgid for a full-mux subscription', () => {
    ;(globalThis as { tvh_locale?: unknown }).tvh_locale = { all: 'vše' }
    const pids = gridColumns().find((c) => c.field === 'pids')
    expect(pids?.format?.([0, 65535], {})).toBe('vše')
  })
})

describe('StreamView — BER and PER columns', () => {
  const col = (field: string) => gridColumns().find((c) => c.field === field)

  it('computes BER from the bit counts', () => {
    expect(col('ber')?.computeValue?.({ ec_bit: 5, tc_bit: 1000, ber: 99 })).toBeCloseTo(0.005, 6)
  })

  it('falls back to the raw driver BER without a bit count', () => {
    expect(col('ber')?.computeValue?.({ ec_bit: 0, tc_bit: 0, ber: 42 })).toBe(42)
  })

  it('has no BER when neither bit counts nor a raw value exist', () => {
    expect(col('ber')?.computeValue?.({ tc_bit: 0 })).toBeNull()
  })

  it('computes PER from the block counts', () => {
    expect(col('per')?.computeValue?.({ ec_block: 1, tc_block: 4 })).toBeCloseTo(0.25, 6)
  })

  it('has no PER without a total block count', () => {
    expect(col('per')?.computeValue?.({ ec_block: 3, tc_block: 0 })).toBeNull()
  })

  it('keeps zero errors distinct from missing counts', () => {
    expect(col('ber')?.computeValue?.({ ec_bit: 0, tc_bit: 1000 })).toBe(0)
    expect(col('per')?.computeValue?.({ ec_block: 0, tc_block: 1000 })).toBe(0)
  })

  it('formats ratios in exponential notation and zero as 0', () => {
    expect(col('ber')?.format?.(1.234e-7, { tc_bit: 1000 })).toBe('1.23e-7')
    expect(col('per')?.format?.(0.0000123456, {})).toBe('1.23e-5')
    expect(col('per')?.format?.(0, {})).toBe('0')
  })

  it('shows the raw driver BER unchanged', () => {
    expect(col('ber')?.format?.(42, { tc_bit: 0 })).toBe('42')
  })

  it('renders nothing for a missing value', () => {
    expect(col('ber')?.format?.(null, { tc_bit: 0 })).toBe('')
    expect(col('per')?.format?.(null, {})).toBe('')
  })
})
