// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/* The Enable and Disable items of the Enable/Disable submenu, shared
 * by Muxes and Services. */
import type { BulkActionHandle } from '@/composables/useBulkAction'
import type { ActionDef } from '@/types/action'
import type { BaseRow } from '@/types/grid'
import { t } from '@/composables/useI18n'

export interface EnableDisableOptions {
  selection: BaseRow[]
  clearSelection: () => void
  enable: BulkActionHandle
  disable: BulkActionHandle
  /* A save of the same rows is on its way. */
  busy: boolean
  tooltips: { enable: string; disable: string }
}

export function enableDisableItems(o: EnableDisableOptions): ActionDef[] {
  const disabled = o.selection.length === 0 || o.busy
  return [
    {
      id: 'enable',
      label: t('Enable'),
      tooltip: o.tooltips.enable,
      disabled,
      onClick: () => o.enable.run(o.selection, o.clearSelection),
    },
    {
      id: 'disable',
      label: t('Disable'),
      tooltip: o.tooltips.disable,
      disabled,
      onClick: () => o.disable.run(o.selection, o.clearSelection),
    },
  ]
}
