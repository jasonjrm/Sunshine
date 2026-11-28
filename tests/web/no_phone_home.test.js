import { mount } from '@vue/test-utils'
import { readFileSync, readdirSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { afterEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))

import Apps from '../../src_assets/common/assets/web/Apps.vue'
import ResourceCard from '../../src_assets/common/assets/web/ResourceCard.vue'
import router from '../../src_assets/common/assets/web/router.js'

const webRoot = resolve(dirname(fileURLToPath(import.meta.url)), '../../src_assets/common/assets/web')
const navbarSource = readFileSync(join(webRoot, 'Navbar.vue'), 'utf8')
const FORBIDDEN_HOSTS = /api\.github\.com|app\.lizardbyte\.dev|docs\.lizardbyte\.dev/
// The one LizardByte request kept on purpose: on-demand cover-art search in the app editor.
const ALLOWED_LIZARDBYTE_URL = 'https://raw.githubusercontent.com/LizardByte/GameDB/gh-pages'

/**
 * @brief List Web UI source files, skipping static locale catalogs and images.
 *
 * @param {string} directory Directory to scan.
 * @return {string[]} Absolute paths of Vue, JS and HTML sources.
 */
function webSources(directory) {
  return readdirSync(directory, { withFileTypes: true }).flatMap(entry => {
    const path = join(directory, entry.name)
    if (entry.isDirectory()) {
      return entry.name === 'public' ? [] : webSources(path)
    }
    return /\.(vue|js|html)$/.test(entry.name) ? [path] : []
  })
}

afterEach(() => {
  vi.unstubAllGlobals()
})

describe('web UI does not call home', () => {
  it('has no source references to GitHub release APIs or LizardByte services', () => {
    const offenders = webSources(webRoot).filter(path => FORBIDDEN_HOSTS.test(readFileSync(path, 'utf8')))
    expect(offenders).toEqual([])
  })

  it('reaches LizardByte only through the on-demand cover-art search', () => {
    const references = webSources(webRoot).flatMap(path =>
      [...readFileSync(path, 'utf8').matchAll(/https?:\/\/[^\s'"`)]*lizardbyte[^\s'"`)]*/gi)].map(match => ({ path, url: match[0] }))
    )
    expect(references.map(reference => reference.url.replace(/\/$/, ''))).toEqual([ALLOWED_LIZARDBYTE_URL])
    expect(references[0].path).toMatch(/Apps\.vue$/)
  })

  it('only requests local endpoints when the applications page is created', async () => {
    vi.stubGlobal('fetch', vi.fn(async () => ({ json: async () => ({ platform: 'windows', version: '1.0.0' }) })))
    const ctx = { loadApps: vi.fn() }

    Apps.created.call(ctx)
    await Promise.resolve()

    const requestedUrls = fetch.mock.calls.map(([url]) => url)
    expect(requestedUrls).toEqual(['./api/config'])
    expect(ctx.loadApps).toHaveBeenCalledOnce()
  })

  it('removes the featured apps route', () => {
    const paths = router.getRoutes().map(route => route.path)
    expect(paths).not.toContain('/featured')
    expect(router.resolve('/featured').matched.at(-1)?.path).not.toBe('/featured')
  })

  it('removes the featured apps navigation entry', () => {
    const targets = [...navbarSource.matchAll(/<RouterLink[^>]*\bto="([^"]+)"/g)].map(([, to]) => to)
    expect(targets).toContain('/apps')
    expect(targets).not.toContain('/featured')
    expect(navbarSource).not.toContain('navbar.featured')
  })

  it('links resources and legal notices to the fork only', () => {
    const wrapper = mount(ResourceCard, { global: { mocks: { $t: key => key } } })
    const links = wrapper.findAll('a').map(link => link.attributes('href'))
    expect(links).toEqual([
      'https://github.com/jasonjrm/Sunshine#readme',
      'https://github.com/jasonjrm/Sunshine/blob/vgamepad/LICENSE',
      'https://github.com/jasonjrm/Sunshine/blob/vgamepad/NOTICE',
    ])
    wrapper.unmount()
  })
})
