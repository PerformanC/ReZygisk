import { exec, fullScreen, toast as ksuToast } from './kernelsu.js'

const STORAGE_KEYS = {
  theme: '/ReZygisk/theme',
  config: '/ReZygisk/webui_config',
  lang: '/ReZygisk/lang'
}

const KNOWN_LANGS = [
  'en_US', 'zh_CN', 'ar_EG', 'de_DE', 'es_AR', 'id_ID', 'it_IT',
  'ja_JP', 'ko_KR', 'pl_PL', 'pt_BR', 'ru_RU', 'tr_TR', 'uk_UA', 'vi_VN'
]

const RTL_LANGS = new Set(['ar_EG', 'fa_IR', 'he_IL'])
const TABS = ['home', 'modules', 'actions', 'settings']

const ICONS = {
  ok: '<svg viewBox="0 0 24 24" fill="currentColor"><path fill-rule="evenodd" d="M1 12L1 11.999Q1.001 7.443 4.222 4.222Q7.444 1 12 1Q16.556 1 19.778 4.222Q23 7.444 23 12Q23 16.556 19.778 19.778Q16.556 23 12 23Q7.444 23 4.222 19.778Q1 16.556 1 12ZM11.207 15.457L16.707 9.957Q16.848 9.816 16.924 9.633Q17 9.449 17 9.25Q17 9.051 16.924 8.867Q16.848 8.684 16.707 8.543Q16.637 8.473 16.556 8.419Q16.474 8.364 16.383 8.326Q16.292 8.288 16.195 8.269Q16.099 8.25 16 8.25Q15.902 8.25 15.805 8.269Q15.708 8.288 15.617 8.326Q15.526 8.364 15.444 8.419Q15.363 8.473 15.293 8.543L10.5 13.336L8.707 11.543Q8.637 11.473 8.556 11.418Q8.474 11.364 8.383 11.326Q8.292 11.288 8.195 11.269Q8.098 11.25 8 11.25Q7.902 11.25 7.805 11.269Q7.708 11.288 7.617 11.326Q7.526 11.364 7.444 11.418Q7.363 11.473 7.293 11.543Q7.223 11.613 7.169 11.694Q7.114 11.776 7.076 11.867Q7.038 11.958 7.019 12.055Q7 12.152 7 12.25Q7 12.348 7.019 12.445Q7.038 12.542 7.076 12.633Q7.114 12.724 7.169 12.806Q7.223 12.887 7.293 12.957L9.793 15.457Q9.863 15.527 9.944 15.582Q10.026 15.636 10.117 15.674Q10.208 15.712 10.305 15.731Q10.402 15.75 10.5 15.75Q10.598 15.75 10.695 15.731Q10.792 15.712 10.883 15.674Q10.974 15.636 11.056 15.582Q11.137 15.527 11.207 15.457Z"/></svg>',
  partial: '<svg viewBox="0 0 24 24" fill="none"><path d="M10.29 3.86L1.82 18a2 2 0 0 0 1.71 3h16.94a2 2 0 0 0 1.71-3L13.71 3.86a2 2 0 0 0-3.42 0z" fill="currentColor" fill-opacity="0.18" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/><path d="M12 9v4M12 17h.01" stroke="currentColor" stroke-width="2.2" stroke-linecap="round"/></svg>',
  error: '<svg viewBox="0 0 24 24" fill="none"><circle cx="12" cy="12" r="10" fill="currentColor" fill-opacity="0.18" stroke="currentColor" stroke-width="2"/><path d="m14.8 9.2-5.6 5.6M9.2 9.2l5.6 5.6" stroke="currentColor" stroke-width="2.2" stroke-linecap="round"/></svg>',
  unknown: '<svg viewBox="0 0 24 24" fill="none"><circle cx="12" cy="12" r="10" fill="currentColor" fill-opacity="0.16" stroke="currentColor" stroke-width="2"/><path d="M9.2 9.2a2.9 2.9 0 0 1 5.6.9c0 1.9-2.8 2.8-2.8 2.8M12 17h.01" stroke="currentColor" stroke-width="2.1" stroke-linecap="round"/></svg>',
  module: '<svg viewBox="0 0 24 24" fill="none"><path d="M11 21.73a2 2 0 0 0 2 0l7-4A2 2 0 0 0 21 16V8a2 2 0 0 0-1-1.73l-7-4a2 2 0 0 0-2 0l-7 4A2 2 0 0 0 3 8v8a2 2 0 0 0 1 1.73z" fill="currentColor" fill-opacity="0.16" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/><path d="M12 22V12M3.29 7 12 12l8.71-5M7.5 4.27l9 5.15" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/></svg>'
}

let currentTab = 'home'
let currentStrings = null
let currentLang = 'en_US'
let availableLangs = []
let configState = { disableFullscreen: false, enableSystemFont: false }
let detectedModuleId = 'rezygisk'
let toastTimer = null

function $(id) {
  return document.getElementById(id)
}

function escapeHtml(str) {
  return String(str ?? '')
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;')
}

function showToast(message) {
  if (typeof ksu !== 'undefined') {
    ksuToast(message)
    return
  }
  const el = $('coui_toast')
  el.textContent = message
  el.classList.add('is-visible')
  clearTimeout(toastTimer)
  toastTimer = setTimeout(() => el.classList.remove('is-visible'), 2400)
}

/* ===== Config & Theme ===== */
function loadConfig() {
  try {
    const raw = localStorage.getItem(STORAGE_KEYS.config)
    if (raw) {
      const parsed = JSON.parse(raw)
      configState = {
        disableFullscreen: !!parsed.disableFullscreen,
        enableSystemFont: !!parsed.enableSystemFont
      }
    }
  } catch (_) {}
}

function saveConfig() {
  localStorage.setItem(STORAGE_KEYS.config, JSON.stringify(configState))
}

function getSavedTheme() {
  return localStorage.getItem(STORAGE_KEYS.theme) || 'system_based'
}

function applyTheme(mode) {
  localStorage.setItem(STORAGE_KEYS.theme, mode)
  let resolved = mode
  if (mode === 'system_based') {
    resolved = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light'
  }
  document.documentElement.setAttribute('data-theme', resolved)

  document.querySelectorAll('[data-theme-choice]').forEach((btn) => {
    const active = btn.dataset.themeChoice === mode
    btn.classList.toggle('is-active', active)
    btn.setAttribute('aria-checked', String(active))
  })
  updateThemeLabel()
}

function applyFontSetting() {
  document.documentElement.classList.toggle('use-system-font', !!configState.enableSystemFont)
}

function updateThemeLabel() {
  if (!currentStrings) return
  const t = currentStrings.pages.mini_settings_theme.theme
  const mode = getSavedTheme()
  const map = {
    system_based: t.system_based,
    light: t.light,
    dark: t.dark,
    amoled: t.amoled
  }
  $('current_theme_label').textContent = map[mode] || mode

  document.querySelectorAll('[data-theme-choice]').forEach((btn) => {
    const key = btn.dataset.themeChoice
    btn.textContent = map[key] || key
  })
}

/* ===== i18n ===== */
async function fetchLocale(code) {
  try {
    const resp = await fetch(`lang/${code}.json`)
    if (!resp.ok) return null
    return await resp.json()
  } catch {
    return null
  }
}

function detectInitialLang() {
  const saved = localStorage.getItem(STORAGE_KEYS.lang)
  if (saved) return saved
  const nav = (navigator.language || 'en-US').replace('-', '_')
  if (KNOWN_LANGS.includes(nav)) return nav
  const prefix = nav.split('_')[0]
  const matched = KNOWN_LANGS.find((l) => l.startsWith(prefix + '_'))
  return matched || 'en_US'
}

async function discoverLanguages() {
  let codes = [...KNOWN_LANGS]
  try {
    const ls = await exec(`/system/bin/ls /data/adb/modules/${detectedModuleId}/webroot/lang`)
    if (ls.errno === 0 && ls.stdout) {
      const fromFs = ls.stdout
        .split('\n')
        .map((s) => s.trim())
        .filter((s) => s.endsWith('.json'))
        .map((s) => s.slice(0, -5))
      if (fromFs.length > 0) codes = [...new Set(fromFs)]
    }
  } catch (_) {}

  const entries = await Promise.all(
    codes.map(async (code) => {
      const data = await fetchLocale(code)
      return data ? { code, name: data.langName || code } : null
    })
  )
  availableLangs = entries.filter(Boolean).sort((a, b) => a.name.localeCompare(b.name))
}

async function setLanguage(code) {
  let data = await fetchLocale(code)
  if (!data) {
    code = 'en_US'
    data = await fetchLocale('en_US')
  }
  if (!data) return
  currentLang = code
  currentStrings = data
  localStorage.setItem(STORAGE_KEYS.lang, code)

  const html = document.documentElement
  html.lang = code.replace('_', '-')
  html.dir = RTL_LANGS.has(code) ? 'rtl' : 'ltr'

  applyStaticStrings()
  positionIndicator(TABS.indexOf(currentTab))
}

function applyStaticStrings() {
  if (!currentStrings) return
  const p = currentStrings.pages

  $('nav_home_title').textContent = p.home.title
  $('nav_modules_title').textContent = p.modules.title
  $('nav_actions_title').textContent = p.actions.title
  $('nav_settings_title').textContent = p.settings.title

  $('label_root_impl').textContent = p.home.info.root
  $('label_android_ver').textContent = p.home.androidVersion
  $('label_kernel_ver').textContent = p.home.linuxKernelVersion

  $('modules_large_title').textContent = p.modules.title
  $('actions_large_title').textContent = p.actions.title
  $('actions_monitor_title').textContent = p.actions.monitor.title
  $('actions_monitor_row_title').textContent = p.actions.monitor.title
  $('btn_start_text').textContent = p.actions.monitor.button.start
  $('btn_pause_text').textContent = p.actions.monitor.button.pause
  $('btn_stop_text').textContent = p.actions.monitor.button.stop

  $('settings_large_title').textContent = p.settings.title
  $('settings_theme_title').textContent = p.settings.theme.title
  $('settings_theme_desc').textContent = p.settings.theme.description
  $('settings_lang_title').textContent = p.settings.language.title
  $('settings_lang_desc').textContent = p.settings.language.description
  $('settings_fullscreen_title').textContent = p.settings.fullscreen.title
  $('settings_fullscreen_desc').textContent = p.settings.fullscreen.description
  $('settings_font_title').textContent = p.settings.font.title
  $('settings_font_desc').textContent = p.settings.font.description
  $('settings_mod_devs').textContent = p.settings.moduleDevelopers
  $('settings_webui_devs').textContent = p.settings.WebUIDevelopers
  $('settings_orig_devs').textContent = p.settings.orginalDevelopers
  $('settings_license').textContent = p.settings.moduleLicense

  $('current_lang_label').textContent = currentStrings.langName || currentLang
  updateThemeLabel()
  updateTopbarTitle()
}

/* ===== Backend Data Fetching ===== */
async function readStateJson() {
  for (const id of ['vexzygisk', 'rezygisk']) {
    const res = await exec(`/system/bin/cat /data/adb/${id}/state.json`)
    if (res.errno === 0 && res.stdout) {
      try {
        detectedModuleId = id
        return JSON.parse(res.stdout)
      } catch {
        return null
      }
    }
  }
  return null
}

async function readModuleProp() {
  for (const id of [detectedModuleId, 'rezygisk', 'vexzygisk']) {
    const res = await exec(`cat /data/adb/modules/${id}/module.prop`)
    if (res.errno === 0 && res.stdout) {
      const props = {}
      res.stdout.split('\n').forEach((line) => {
        const idx = line.indexOf('=')
        if (idx > 0) props[line.slice(0, idx).trim()] = line.slice(idx + 1).trim()
      })
      return props
    }
  }
  return {}
}

async function readSystemInfo() {
  const [unameRes, androidRes] = await Promise.all([
    exec('/system/bin/uname -r'),
    exec('/system/bin/getprop ro.build.version.release')
  ])
  return {
    kernel: unameRes.errno === 0 && unameRes.stdout ? unameRes.stdout.trim() : '???',
    android: androidRes.errno === 0 && androidRes.stdout ? androidRes.stdout.trim() : '???'
  }
}

async function readModuleNames(modules) {
  if (!modules.length) return []
  const cmd = modules
    .map((mod) => {
      const safeId = String(mod.id).replace(/[^a-zA-Z0-9._-]/g, '')
      const propPath = `/data/adb/modules/${safeId}/module.prop`
      return `printf % ; if test -f "${propPath}"; then /system/bin/grep '^name=' "${propPath}" | /system/bin/cut -d '=' -f 2- 2>/dev/null || true; else true; fi ; printf "\\n"`
    })
    .join(' ; ')

  const res = await exec(cmd)
  if (res.errno !== 0 || !res.stdout) return modules.map((m) => m.id)
  return res.stdout.split('\n\n').map((s, i) => {
    const cleaned = s.replace(/^%/, '').trim()
    return cleaned || modules[i]?.id || ''
  })
}

/* ===== Rendering ===== */
function renderZygoteBadge(el, val, zStrings) {
  el.className = 'coui-badge'
  if (val === 1) {
    el.classList.add('is-success')
    el.innerHTML = `<span class="coui-badge-dot"></span>${escapeHtml(zStrings.injected)}`
  } else if (val === 0) {
    el.classList.add('is-danger')
    el.innerHTML = `<span class="coui-badge-dot"></span>${escapeHtml(zStrings.notInjected)}`
  } else {
    el.innerHTML = `<span class="coui-badge-dot"></span>${escapeHtml(zStrings.unknown)}`
  }
}

function renderHome(state, props, sys) {
  const s = currentStrings.pages.home
  const modName = props.name || 'ReZygisk'
  document.title = modName
  $('home_large_title').textContent = modName
  if (props.description) $('home_subtitle').textContent = props.description
  $('version_code').textContent = props.version || s.unknown
  $('kernel_version_div').textContent = sys.kernel
  $('android_version_div').textContent = sys.android

  let rootImpl = state && state.root ? state.root : s.unknown
  if (rootImpl === 'Multiple' && s.rootImpls && s.rootImpls.multiple) {
    rootImpl = s.rootImpls.multiple
  }
  $('root_impl').textContent = rootImpl

  const hero = $('hero_card')
  const heroIcon = $('hero_icon')
  const stateLabel = $('rz_state')
  const zGroup = $('zygote_group_wrap')
  const z64Row = $('zygote64_row')
  const z32Row = $('zygote32_row')
  const zDiv = $('zygote_divider')

  z64Row.style.display = 'none'
  z32Row.style.display = 'none'
  zDiv.style.display = 'none'

  if (!state) {
    hero.dataset.state = 'unknown'
    heroIcon.innerHTML = ICONS.unknown
    stateLabel.textContent = s.unknown
    zGroup.style.display = 'none'
    return
  }

  const zygote = state.zygote || {}
  const has64 = zygote['64'] !== undefined
  const has32 = zygote['32'] !== undefined
  let expected = 0
  let working = 0

  if (has64) {
    expected++
    if (zygote['64'] === 1) working++
    z64Row.style.display = 'flex'
    renderZygoteBadge($('zygote64_badge'), zygote['64'], s.info.zygote)
  }
  if (has32) {
    expected++
    if (zygote['32'] === 1) working++
    z32Row.style.display = 'flex'
    renderZygoteBadge($('zygote32_badge'), zygote['32'], s.info.zygote)
  }
  if (has64 && has32) zDiv.style.display = 'block'
  zGroup.style.display = (has64 || has32) ? 'block' : 'none'

  if (expected === 0 || working === 0) {
    hero.dataset.state = 'error'
    heroIcon.innerHTML = ICONS.error
    stateLabel.textContent = s.status.notWorking
  } else if (working === expected) {
    hero.dataset.state = 'ok'
    heroIcon.innerHTML = ICONS.ok
    stateLabel.textContent = s.status.ok
  } else {
    hero.dataset.state = 'partial'
    heroIcon.innerHTML = ICONS.partial
    stateLabel.textContent = s.status.partially
  }
}

async function renderModules(state) {
  const s = currentStrings.pages.modules
  const listEl = $('modules_list')
  const daemonMap = state ? (state.vexzygiskd || state.rezygiskd) : null
  const modules = []

  if (daemonMap) {
    Object.keys(daemonMap).forEach((bit) => {
      const daemon = daemonMap[bit]
      if (daemon && Array.isArray(daemon.modules)) {
        daemon.modules.forEach((modId) => {
          const existing = modules.find((m) => m.id === modId)
          if (existing) {
            if (!existing.bits.includes(bit)) existing.bits.push(bit)
          } else {
            modules.push({ id: modId, name: modId, bits: [bit] })
          }
        })
      }
    })
  }

  $('modules_count_badge').textContent = String(modules.length)

  if (modules.length === 0) {
    listEl.innerHTML = `
      <div class="coui-empty">
        <div class="coui-empty-icon">${ICONS.module}</div>
        <div class="coui-empty-text">${escapeHtml(s.notAvaliable)}</div>
      </div>`
    return
  }

  const names = await readModuleNames(modules)
  modules.forEach((m, i) => {
    if (names[i]) m.name = names[i]
  })

  listEl.innerHTML = modules
    .map((m, idx) => {
      const bitBadges = m.bits
        .map((b) => `<span class="coui-badge is-accent">${escapeHtml(b)}-bit</span>`)
        .join('')
      const divider = idx > 0 ? '<div class="coui-divider has-icon"></div>' : ''
      return `${divider}
        <div class="coui-item">
          <div class="coui-item-icon">${ICONS.module}</div>
          <div class="coui-item-content">
            <div class="coui-item-title">${escapeHtml(m.name)}</div>
            <div class="coui-item-summary">${escapeHtml(m.id)}</div>
          </div>
          <div class="coui-item-trailing">${bitBadges}</div>
        </div>`
    })
    .join('')
}

function renderMonitor(state) {
  const st = currentStrings.pages.actions.monitor.status
  const badge = $('monitor_status')
  const code = state && state.monitor ? String(state.monitor.state) : null

  badge.className = 'coui-badge'
  let label = st.unknown
  switch (code) {
    case '0':
      label = st.tracing
      badge.classList.add('is-success')
      break
    case '1':
      label = st.stopping
      badge.classList.add('is-warning')
      break
    case '2':
      label = st.stopped
      badge.classList.add('is-warning')
      break
    case '3':
      label = st.exiting
      badge.classList.add('is-danger')
      break
    default:
      label = st.unknown
  }
  badge.innerHTML = `<span class="coui-badge-dot"></span>${escapeHtml(label)}`
}

async function refreshAll(spin = false) {
  const btn = $('refresh_btn')
  if (spin) btn.classList.add('is-spinning')
  try {
    const [state, props, sys] = await Promise.all([
      readStateJson(),
      readModuleProp(),
      readSystemInfo()
    ])
    renderHome(state, props, sys)
    renderMonitor(state)
    await renderModules(state)
  } finally {
    if (spin) setTimeout(() => btn.classList.remove('is-spinning'), 300)
    $('loading_screen').classList.add('is-hidden')
  }
}

/* ===== Liquid Glass Navigation Bar (Sliding Indicator + Drag + Spotlight) ===== */
function positionIndicator(fractionalIndex, { pressed = false, velocity = 0 } = {}) {
  const indicator = $('nav_indicator')
  const capsule = $('nav_capsule')
  if (!indicator || !capsule) return

  const rtl = document.documentElement.dir === 'rtl'
  const idx = Math.max(0, Math.min(TABS.length - 1, fractionalIndex))
  const visualIdx = rtl ? (TABS.length - 1 - idx) : idx
  const innerWidth = capsule.clientWidth - 20
  const itemWidth = innerWidth / TABS.length
  const x = visualIdx * itemWidth
  const baseScale = pressed ? 1.12 : 1
  const v = Math.max(-0.14, Math.min(0.14, velocity * 0.012))
  const sx = baseScale * (1 + Math.abs(v))
  const sy = (pressed ? 1.16 : 1) * (1 - Math.abs(v) * 0.45)
  indicator.style.transform = `translate3d(${x}px, 0, 0) scale(${sx.toFixed(3)}, ${sy.toFixed(3)})`
}

function updateTopbarTitle() {
  const titles = {
    home: $('home_large_title').textContent,
    modules: $('modules_large_title').textContent,
    actions: $('actions_large_title').textContent,
    settings: $('settings_large_title').textContent
  }
  $('topbar_title').textContent = titles[currentTab] || 'ReZygisk'
}

function switchTab(tab) {
  const idx = TABS.indexOf(tab)
  if (idx === -1) return
  if (tab !== currentTab) {
    currentTab = tab
    document.querySelectorAll('.coui-page').forEach((sec) => {
      sec.classList.toggle('is-active', sec.id === `page_${tab}`)
    })
    document.querySelectorAll('.coui-nav-item').forEach((btn) => {
      const active = btn.dataset.tab === tab
      btn.classList.toggle('is-active', active)
      btn.setAttribute('aria-selected', String(active))
    })
    window.scrollTo({ top: 0, behavior: 'instant' })
    updateTopbarTitle()
    onScroll()
  }
  positionIndicator(idx)
}

function setupLiquidCapsuleNav() {
  const capsule = $('nav_capsule')
  let dragging = false
  let pointerId = null
  let startX = 0
  let lastX = 0
  let moved = false
  let dragIndex = 0

  const updateSpotlight = (e) => {
    const rect = capsule.getBoundingClientRect()
    const x = ((e.clientX - rect.left) / rect.width) * 100
    const y = ((e.clientY - rect.top) / rect.height) * 100
    capsule.style.setProperty('--spot-x', `${x.toFixed(1)}%`)
    capsule.style.setProperty('--spot-y', `${y.toFixed(1)}%`)
  }

  const indexFromClientX = (clientX) => {
    const rect = capsule.getBoundingClientRect()
    const inner = Math.max(1, rect.width - 20)
    const rel = Math.max(0, Math.min(1, (clientX - rect.left - 10) / inner))
    const raw = rel * TABS.length - 0.5
    const clamped = Math.max(0, Math.min(TABS.length - 1, raw))
    return document.documentElement.dir === 'rtl' ? (TABS.length - 1 - clamped) : clamped
  }

  capsule.addEventListener('pointerdown', (e) => {
    pointerId = e.pointerId
    startX = e.clientX
    lastX = e.clientX
    moved = false
    dragging = true
    capsule.classList.add('is-pressed')
    capsule.style.setProperty('--spot-opacity', '1')
    updateSpotlight(e)
    positionIndicator(TABS.indexOf(currentTab), { pressed: true })
  })

  capsule.addEventListener('pointermove', (e) => {
    updateSpotlight(e)
    if (e.pointerType === 'mouse' && !dragging) {
      capsule.style.setProperty('--spot-opacity', '0.65')
    }
    if (!dragging || e.pointerId !== pointerId) return
    if (!moved && Math.abs(e.clientX - startX) > 10) {
      moved = true
      capsule.classList.add('is-dragging')
      capsule.setPointerCapture(pointerId)
    }
    if (moved) {
      const velocity = e.clientX - lastX
      lastX = e.clientX
      dragIndex = indexFromClientX(e.clientX)
      positionIndicator(dragIndex, { pressed: true, velocity })
      const nearest = Math.round(dragIndex)
      document.querySelectorAll('.coui-nav-item').forEach((btn, i) => {
        btn.classList.toggle('is-active', i === nearest)
      })
    }
  })

  const endGesture = (e) => {
    if (!dragging || e.pointerId !== pointerId) return
    dragging = false
    capsule.classList.remove('is-pressed', 'is-dragging')
    capsule.style.setProperty('--spot-opacity', '0')
    if (moved) {
      const targetIdx = Math.max(0, Math.min(TABS.length - 1, Math.round(dragIndex)))
      switchTab(TABS[targetIdx])
    } else {
      positionIndicator(TABS.indexOf(currentTab))
    }
  }

  capsule.addEventListener('pointerup', endGesture)
  capsule.addEventListener('pointercancel', endGesture)
  capsule.addEventListener('pointerleave', () => {
    if (!dragging) capsule.style.setProperty('--spot-opacity', '0')
  })

  document.querySelectorAll('.coui-nav-item').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (!moved) switchTab(btn.dataset.tab)
    })
  })

  window.addEventListener('resize', () => positionIndicator(TABS.indexOf(currentTab)))
}

function onScroll() {
  const collapsed = window.scrollY > 38
  $('topbar').classList.toggle('is-collapsed', collapsed)
  $('top_blur').classList.toggle('is-visible', window.scrollY > 6)
}

/* ===== BottomSheet ===== */
function openSheet(title, options, selectedValue, onSelect) {
  const backdrop = $('sheet_backdrop')
  $('sheet_title').textContent = title
  const list = $('sheet_list')
  list.innerHTML = options
    .map(
      (opt) => `
      <div class="coui-radio-row ${opt.value === selectedValue ? 'is-selected' : ''}" data-value="${escapeHtml(opt.value)}">
        <span class="coui-radio-label">${escapeHtml(opt.label)}</span>
        <span class="coui-radio-circle"></span>
      </div>`
    )
    .join('')

  list.querySelectorAll('.coui-radio-row').forEach((row) => {
    row.addEventListener('click', () => {
      onSelect(row.dataset.value)
      closeSheet()
    })
  })

  backdrop.classList.add('is-open')
  backdrop.setAttribute('aria-hidden', 'false')
}

function closeSheet() {
  const backdrop = $('sheet_backdrop')
  backdrop.classList.remove('is-open')
  backdrop.setAttribute('aria-hidden', 'true')
}

/* ===== Wire Up Interactions ===== */
function bindEvents() {
  window.addEventListener('scroll', onScroll, { passive: true })

  if (window.matchMedia) {
    window.matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => {
      if (getSavedTheme() === 'system_based') applyTheme('system_based')
    })
  }

  setupLiquidCapsuleNav()

  $('refresh_btn').addEventListener('click', () => refreshAll(true))

  $('sheet_backdrop').addEventListener('click', (e) => {
    if (e.target === $('sheet_backdrop')) closeSheet()
  })

  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && $('sheet_backdrop').classList.contains('is-open')) {
      closeSheet()
    }
  })

  // Monitor actions
  const ctlButtons = ['monitor_start_button', 'monitor_pause_button', 'monitor_stop_button'].map($)
  const runCtl = async (cmd, optimisticCode) => {
    ctlButtons.forEach((b) => { if (b) b.disabled = true })
    renderMonitor({ monitor: { state: optimisticCode } })
    try {
      const res = await exec(`/data/adb/modules/${detectedModuleId}/bin/zygisk-ptrace64 ctl ${cmd}`)
      if (res && res.errno !== 0 && res.stderr) showToast(res.stderr.trim())
    } catch (err) {
      showToast(String(err))
    } finally {
      setTimeout(async () => {
        await refreshAll(false)
        ctlButtons.forEach((b) => { if (b) b.disabled = false })
      }, 400)
    }
  }

  $('monitor_start_button').addEventListener('click', () => runCtl('start', '0'))
  $('monitor_pause_button').addEventListener('click', () => runCtl('stop', '2'))
  $('monitor_stop_button').addEventListener('click', () => runCtl('exit', '3'))

  // Segmented theme control
  document.querySelectorAll('[data-theme-choice]').forEach((btn) => {
    btn.addEventListener('click', () => applyTheme(btn.dataset.themeChoice))
  })

  // Theme bottom sheet
  $('theme_row').addEventListener('click', () => {
    const t = currentStrings.pages.mini_settings_theme
    openSheet(
      t.title,
      [
        { value: 'system_based', label: t.theme.system_based },
        { value: 'light', label: t.theme.light },
        { value: 'dark', label: t.theme.dark },
        { value: 'amoled', label: t.theme.amoled }
      ],
      getSavedTheme(),
      (val) => applyTheme(val)
    )
  })

  // Language bottom sheet
  $('lang_row').addEventListener('click', async () => {
    if (availableLangs.length === 0) await discoverLanguages()
    openSheet(
      currentStrings.pages.mini_settings_language.title,
      availableLangs.map((l) => ({ value: l.code, label: l.name })),
      currentLang,
      async (code) => {
        await setLanguage(code)
        await refreshAll(false)
      }
    )
  })

  // Switches
  const fsSwitch = $('rz_webui_fullscreen_switch')
  fsSwitch.checked = configState.disableFullscreen
  fsSwitch.addEventListener('change', () => {
    configState.disableFullscreen = fsSwitch.checked
    saveConfig()
    fullScreen(!configState.disableFullscreen)
  })

  const fontSwitch = $('rz_webui_font_switch')
  fontSwitch.checked = configState.enableSystemFont
  fontSwitch.addEventListener('change', () => {
    configState.enableSystemFont = fontSwitch.checked
    saveConfig()
    applyFontSetting()
  })
}

async function init() {
  loadConfig()
  applyFontSetting()
  fullScreen(!configState.disableFullscreen)
  bindEvents()

  await setLanguage(detectInitialLang())
  applyTheme(getSavedTheme())
  positionIndicator(0)
  await refreshAll(false)
  discoverLanguages()
}

init().catch((err) => {
  showToast(String(err))
  $('loading_screen').classList.add('is-hidden')
})
