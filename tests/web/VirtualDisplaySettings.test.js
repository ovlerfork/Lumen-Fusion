import { mount } from '@vue/test-utils'
import { describe, expect, it } from 'vitest'

import VirtualDisplaySettings from '../../src_assets/common/assets/web/configs/tabs/audiovideo/VirtualDisplaySettings.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'
import en from '../../src_assets/common/assets/web/public/assets/locale/en.json'
import zh from '../../src_assets/common/assets/web/public/assets/locale/zh.json'

function mountSettings(platform, messages = en) {
  const missing = []
  const translate = key => {
    const text = key.split('.').reduce((node, part) => node?.[part], messages)
    if (text === undefined) missing.push(key)
    return text ?? key
  }
  const config = structuredClone(configTabs.find(tab => tab.id === 'av').options)
  const wrapper = mount(VirtualDisplaySettings, {
    props: { platform, config },
    global: { mocks: { $t: translate } },
  })
  return { wrapper, missing }
}

const selects = wrapper => wrapper.findAll('select').map(select => select.attributes('id'))

describe('virtual display settings', () => {
  it.each(['windows', 'linux', 'freebsd'])('are hidden on %s', platform => {
    expect(selects(mountSettings(platform).wrapper)).toEqual([])
  })

  it.each([['English', en], ['Simplified Chinese', zh]])('reveal dependent options with %s labels', async (_, messages) => {
    const { wrapper, missing } = mountSettings('macos', messages)
    expect(selects(wrapper)).toEqual(['virtual_display'])

    await wrapper.get('#virtual_display').setValue('enabled')
    expect(selects(wrapper)).toEqual(['virtual_display', 'virtual_display_layout'])

    await wrapper.get('#virtual_display_layout').setValue('adaptive')
    expect(selects(wrapper)).toEqual([
      'virtual_display',
      'virtual_display_layout',
      'virtual_display_local_disconnect',
      'virtual_display_headless_disconnect',
      'virtual_display_retention_power',
      'virtual_display_local_override',
    ])
    for (const select of wrapper.findAll('select')) {
      expect(select.element.selectedIndex).toBeGreaterThanOrEqual(0)
    }
    expect(missing).toEqual([])
  })
})
