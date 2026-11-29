import { loadPage } from '../pageLoader.js'
import utils from '../utils.js'
import { exec, fullScreen, toast } from '../../kernelsu.js'

function _writeState(ConfigState) {
  return localStorage.setItem('/ReZygisk/webui_config', JSON.stringify(ConfigState))
}

export async function loadOnce() {

}

export async function loadOnceView() {

}

export async function onceViewAfterUpdate() {

}

export async function load() {
  let ConfigState = {
    disableFullscreen: false,
    enableSystemFont: false
  }

  let webui_config = localStorage.getItem('/ReZygisk/webui_config')

  if (!webui_config) {
    localStorage.setItem('/ReZygisk/webui_config', JSON.stringify(ConfigState))
  } else {
    ConfigState = JSON.parse(webui_config)
  }

  utils.addListener(document.getElementById('lang_page_toggle'), 'click', () => {
    loadPage('mini_settings_language')
  })

  utils.addListener(document.getElementById('theme_page_toggle'), 'click', () => {
    loadPage('mini_settings_theme')
  })

  const rz_webui_fullscreen_switch = document.getElementById('rz_webui_fullscreen_switch')
  /* INFO: The saved setting decides, in both directions */
  rz_webui_fullscreen_switch.checked = !!ConfigState.disableFullscreen

  utils.addListener(rz_webui_fullscreen_switch, 'click', () => {
    /* INFO: This is swapped, as it meant to disable the fullscreen */
    ConfigState.disableFullscreen = !ConfigState.disableFullscreen
    _writeState(ConfigState)

    fullScreen(!ConfigState.disableFullscreen)
  })

  const rz_webui_font_switch = document.getElementById('rz_webui_font_switch')
  rz_webui_font_switch.checked = !!ConfigState.enableSystemFont

  utils.addListener(rz_webui_font_switch, 'click', () => {
    /* INFO: This is swapped, as it meant to enable the system font */
    ConfigState.enableSystemFont = !ConfigState.enableSystemFont

    if (ConfigState.enableSystemFont) {
      const headTag = document.getElementsByTagName('head')[0]
      const styleTag = document.createElement('style')

      styleTag.id = 'font-tag'
      headTag.appendChild(styleTag)
      styleTag.innerHTML = `
        :root {
          --font-family: system-ui, -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, Oxygen, Ubuntu, Cantarell, 'Open Sans', 'Helvetica Neue', sans-serif
        }`
    } else {
      const fontTag = document.getElementById('font-tag')
      if (fontTag) fontTag.remove()
    }

    _writeState(ConfigState)
  })

  const rz_anon_mem_switch = document.getElementById('rz_anon_mem_switch')
  const rz_anon_mem_status = document.getElementById('rz_anon_mem_status')
  const rz_zygote_next_switch = document.getElementById('rz_zygote_next_switch')
  const rz_zygote_next_status = document.getElementById('rz_zygote_next_status')
  const rz_auto_detach_switch = document.getElementById('rz_auto_detach_switch')
  const rz_auto_detach_status = document.getElementById('rz_auto_detach_status')
  const rz_clean_app_mns_switch = document.getElementById('rz_clean_app_mns_switch')
  const rz_clean_app_mns_status = document.getElementById('rz_clean_app_mns_status')

  let anonTouched = false
  let zygoteNextTouched = false
  let autoDetachTouched = false
  let cleanAppMnsTouched = false

  if (rz_anon_mem_switch) {
    utils.addListener(rz_anon_mem_switch, 'change', async () => {
      anonTouched = true
      const wantEnabled = rz_anon_mem_switch.checked
      try {
        const cmd = wantEnabled
          ? 'touch /data/adb/rezygisk_anon_mem && chmod 644 /data/adb/rezygisk_anon_mem'
          : 'rm -f /data/adb/rezygisk_anon_mem'
        const res = await exec(cmd)
        if (!res || res.errno !== 0) {
          if (!rz_anon_mem_switch.id.startsWith('page_')) {
            rz_anon_mem_switch.checked = !wantEnabled
          }
          toast('Failed to update Anonymous Memory setting')
          return
        }

        if (rz_anon_mem_status && !rz_anon_mem_status.id.startsWith('page_')) {
          rz_anon_mem_status.textContent = '[Reboot required]'
        }
        toast('Reboot to apply Anonymous Memory change')
      } catch (_) {
        if (!rz_anon_mem_switch.id.startsWith('page_')) {
          rz_anon_mem_switch.checked = !wantEnabled
        }
        toast('Failed to update Anonymous Memory setting')
      }
    })
  }

  if (rz_zygote_next_switch) {
    utils.addListener(rz_zygote_next_switch, 'change', async () => {
      zygoteNextTouched = true
      const wantEnabled = rz_zygote_next_switch.checked
      try {
        const cmd = wantEnabled
          ? 'touch /data/adb/rezygisk_clean_zygote_next && chmod 644 /data/adb/rezygisk_clean_zygote_next'
          : 'rm -f /data/adb/rezygisk_clean_zygote_next'
        const res = await exec(cmd)
        if (!res || res.errno !== 0) {
          if (!rz_zygote_next_switch.id.startsWith('page_')) {
            rz_zygote_next_switch.checked = !wantEnabled
          }
          toast('Failed to update zygote_next mount cleanup setting')
          return
        }

        if (rz_zygote_next_status && !rz_zygote_next_status.id.startsWith('page_')) {
          rz_zygote_next_status.textContent = '[Reboot required]'
        }
        toast('Reboot to apply zygote_next mount cleanup')
      } catch (_) {
        if (!rz_zygote_next_switch.id.startsWith('page_')) {
          rz_zygote_next_switch.checked = !wantEnabled
        }
        toast('Failed to update zygote_next mount cleanup setting')
      }
    })
  }

  if (rz_auto_detach_switch) {
    utils.addListener(rz_auto_detach_switch, 'change', async () => {
      autoDetachTouched = true
      const wantEnabled = rz_auto_detach_switch.checked
      try {
        const cmd = wantEnabled
          ? 'touch /data/adb/rezygisk_auto_detach_init && chmod 644 /data/adb/rezygisk_auto_detach_init'
          : 'rm -f /data/adb/rezygisk_auto_detach_init'
        const res = await exec(cmd)
        if (!res || res.errno !== 0) {
          if (!rz_auto_detach_switch.id.startsWith('page_')) {
            rz_auto_detach_switch.checked = !wantEnabled
          }
          toast('Failed to update Auto-detach from init setting')
          return
        }

        if (rz_auto_detach_status && !rz_auto_detach_status.id.startsWith('page_')) {
          rz_auto_detach_status.textContent = '[Reboot required]'
        }
        toast('Reboot to apply Auto-detach from init setting')
      } catch (_) {
        if (!rz_auto_detach_switch.id.startsWith('page_')) {
          rz_auto_detach_switch.checked = !wantEnabled
        }
        toast('Failed to update Auto-detach from init setting')
      }
    })
  }

  if (rz_clean_app_mns_switch) {
    utils.addListener(rz_clean_app_mns_switch, 'change', async () => {
      cleanAppMnsTouched = true
      const wantEnabled = rz_clean_app_mns_switch.checked
      try {
        const cmd = wantEnabled
          ? 'touch /data/adb/rezygisk_clean_app_mns && chmod 644 /data/adb/rezygisk_clean_app_mns'
          : 'rm -f /data/adb/rezygisk_clean_app_mns'
        const res = await exec(cmd)
        if (!res || res.errno !== 0) {
          if (!rz_clean_app_mns_switch.id.startsWith('page_')) {
            rz_clean_app_mns_switch.checked = !wantEnabled
          }
          toast('Failed to update Clean mounts for all apps setting')
          return
        }

        if (rz_clean_app_mns_status && !rz_clean_app_mns_status.id.startsWith('page_')) {
          rz_clean_app_mns_status.textContent = wantEnabled ? '[Active]' : '[Off]'
        }
        toast('Applies immediately to newly launched apps')
      } catch (_) {
        if (!rz_clean_app_mns_switch.id.startsWith('page_')) {
          rz_clean_app_mns_switch.checked = !wantEnabled
        }
        toast('Failed to update Clean mounts for all apps setting')
      }
    })
  }

  if (rz_anon_mem_switch) {
    try {
      const check = await exec('[ -f /data/adb/rezygisk_anon_mem ] && echo 1 || echo 0')
      const enabled = (check.stdout || '').trim() === '1'
      if (!rz_anon_mem_switch.id.startsWith('page_') && !anonTouched) {
        rz_anon_mem_switch.checked = enabled
      }

      if (rz_anon_mem_status && !rz_anon_mem_status.id.startsWith('page_') && !anonTouched) {
        const live = await exec('p=$(pidof -s zygote64 || pidof -s zygote); if [ -n "$p" ] && [ -r "/proc/$p/maps" ]; then grep -q "libzygisk.so" "/proc/$p/maps"; rc=$?; [ $rc -eq 0 ] && echo FILE || { [ $rc -eq 1 ] && echo ANON || echo UNKNOWN; }; else echo UNKNOWN; fi')
        if (!rz_anon_mem_status.id.startsWith('page_') && !anonTouched) {
          const state = (live.stdout || '').trim()
          if (enabled && state === 'ANON') rz_anon_mem_status.textContent = '[Active]'
          else if (enabled && state === 'FILE') rz_anon_mem_status.textContent = '[Reboot required]'
          else if (!enabled && state === 'ANON') rz_anon_mem_status.textContent = '[Reboot required]'
          else if (!enabled && state === 'FILE') rz_anon_mem_status.textContent = '[Off]'
          else rz_anon_mem_status.textContent = '[Unknown]'
        }
      }
    } catch (_) {
      if (!rz_anon_mem_switch.id.startsWith('page_') && !anonTouched) {
        rz_anon_mem_switch.checked = false
      }
    }
  }

  if (rz_zygote_next_switch) {
    try {
      const check = await exec('[ -f /data/adb/rezygisk_clean_zygote_next ] && echo 1 || echo 0')
      const enabled = (check.stdout || '').trim() === '1'
      if (!rz_zygote_next_switch.id.startsWith('page_') && !zygoteNextTouched) {
        rz_zygote_next_switch.checked = enabled
      }

      if (rz_zygote_next_status && !rz_zygote_next_status.id.startsWith('page_') && !zygoteNextTouched) {
        const live = await exec('p=$(pidof -s zygote_next); if [ -z "$p" ]; then echo NONE; elif [ -r "/proc/$p/mountinfo" ]; then grep -qE "( /adb/| /data/adb/modules| KSU | magisk | APatch )" "/proc/$p/mountinfo"; rc=$?; [ $rc -eq 0 ] && echo EXPOSED || { [ $rc -eq 1 ] && echo CLEAN || echo UNKNOWN; }; else echo UNKNOWN; fi')
        if (!rz_zygote_next_status.id.startsWith('page_') && !zygoteNextTouched) {
          const state = (live.stdout || '').trim()
          if (state === 'NONE') rz_zygote_next_status.textContent = '[Not present]'
          else if (state === 'CLEAN') rz_zygote_next_status.textContent = '[Clean]'
          else if (state === 'EXPOSED') rz_zygote_next_status.textContent = enabled ? '[Reboot required]' : '[Exposed]'
          else rz_zygote_next_status.textContent = '[Unknown]'
        }
      }
    } catch (_) {
      if (!rz_zygote_next_switch.id.startsWith('page_') && !zygoteNextTouched) {
        rz_zygote_next_switch.checked = false
      }
    }
  }

  if (rz_auto_detach_switch) {
    try {
      const check = await exec('[ -f /data/adb/rezygisk_auto_detach_init ] && echo 1 || echo 0')
      const enabled = (check.stdout || '').trim() === '1'
      if (!rz_auto_detach_switch.id.startsWith('page_') && !autoDetachTouched) {
        rz_auto_detach_switch.checked = enabled
      }

      if (rz_auto_detach_status && !rz_auto_detach_status.id.startsWith('page_') && !autoDetachTouched) {
        const live = await exec('if [ -r /proc/1/status ]; then tp=$(grep -m1 "^TracerPid:" /proc/1/status | tr -dc "0-9"); if [ "$tp" = "0" ]; then echo DETACHED; elif [ -n "$tp" ]; then echo TRACING; else echo UNKNOWN; fi; else echo UNKNOWN; fi')
        if (!rz_auto_detach_status.id.startsWith('page_') && !autoDetachTouched) {
          const state = (live.stdout || '').trim()
          if (state === 'DETACHED') rz_auto_detach_status.textContent = enabled ? '[Detached]' : '[Reboot required]'
          else if (state === 'TRACING') rz_auto_detach_status.textContent = enabled ? '[Reboot required]' : '[Tracing]'
          else rz_auto_detach_status.textContent = '[Unknown]'
        }
      }
    } catch (_) {
      if (!rz_auto_detach_switch.id.startsWith('page_') && !autoDetachTouched) {
        rz_auto_detach_switch.checked = false
      }
    }
  }

  if (rz_clean_app_mns_switch) {
    try {
      const check = await exec('[ -f /data/adb/rezygisk_clean_app_mns ] && echo 1 || echo 0')
      const enabled = (check.stdout || '').trim() === '1'
      if (!rz_clean_app_mns_switch.id.startsWith('page_') && !cleanAppMnsTouched) {
        rz_clean_app_mns_switch.checked = enabled
      }
      if (rz_clean_app_mns_status && !rz_clean_app_mns_status.id.startsWith('page_') && !cleanAppMnsTouched) {
        rz_clean_app_mns_status.textContent = enabled ? '[Active]' : '[Off]'
      }
    } catch (_) {
      if (!rz_clean_app_mns_switch.id.startsWith('page_') && !cleanAppMnsTouched) {
        rz_clean_app_mns_switch.checked = false
      }
    }
  }
}
