import { getStrings } from '../pageLoader.js'
import utils from '../utils.js'
import { exec, toast } from '../../kernelsu.js'

let ptraceBinPromise = null

function _getPtraceBin() {
  if (!ptraceBinPromise) {
    ptraceBinPromise = exec('[ -x /data/adb/modules/rezygisk/bin/zygisk-ptrace64 ] && echo /data/adb/modules/rezygisk/bin/zygisk-ptrace64 || echo /data/adb/modules/rezygisk/bin/zygisk-ptrace32')
      .then((res) => (res && res.stdout && res.stdout.trim()) || '/data/adb/modules/rezygisk/bin/zygisk-ptrace32')
      .catch(() => '/data/adb/modules/rezygisk/bin/zygisk-ptrace32')
  }

  return ptraceBinPromise
}

async function _execPtraceCtl(action) {
  const bin = await _getPtraceBin()
  return exec(`${bin} ctl ${action}`)
}

async function _getMonitorInfo() {
  const stateCmd = await exec('/system/bin/cat /data/adb/rezygisk/state.json')
  if (stateCmd.errno !== 0) {
    toast('Error getting state of ReZygisk!')

    return null;
  }

  try {
    const ReZygiskState = JSON.parse(stateCmd.stdout)
    return ReZygiskState && ReZygiskState.monitor ? ReZygiskState.monitor : null
  } catch {
    return null;
  }
}

function _getAutoDetachedLabel(strings) {
  return (strings && strings.monitor && strings.monitor.status && strings.monitor.status.autoDetached) || 'Auto-detached'
}

async function _updateDynamicElement() {
  const monitor_status = document.getElementById('monitor_status')
  const strings = await getStrings('actions')
  const monitor = await _getMonitorInfo()

  if (!monitor || monitor.state == null || !strings) return;
  if (!monitor_status || monitor_status.id.startsWith('page_')) return;

  switch (monitor.state) {
    case '0': monitor_status.innerHTML = strings.monitor.status.tracing; break;
    case '1': monitor_status.innerHTML = strings.monitor.status.stopping; break;
    case '2':
      monitor_status.innerHTML = monitor.reason === 'auto-detached'
        ? _getAutoDetachedLabel(strings)
        : strings.monitor.status.stopped
      break;
    case '3': monitor_status.innerHTML = strings.monitor.status.exiting; break;
    default: monitor_status.innerHTML = strings.monitor.status.unknown;
  }
}

export async function loadOnce() {

}

export async function loadOnceView() {
  _updateDynamicElement()
}

export async function onceViewAfterUpdate() {
  _updateDynamicElement()
}

export async function load() {
  const monitor_start = document.getElementById('monitor_start_button')
  const monitor_stop = document.getElementById('monitor_stop_button')
  const monitor_pause = document.getElementById('monitor_pause_button')
  const monitor_status = document.getElementById('monitor_status')
  const strings = await getStrings('actions')

  if (!strings || !monitor_status || monitor_status.id.startsWith('page_')) return;

  const autoDetachedLabel = _getAutoDetachedLabel(strings)
  const controllableStates = [
    strings.monitor.status.tracing,
    strings.monitor.status.stopping,
    strings.monitor.status.stopped,
    autoDetachedLabel
  ]

  utils.addListener(monitor_start, 'click', () => {
    if (!controllableStates.includes(monitor_status.innerHTML)) return;
    monitor_status.innerHTML = strings.monitor.status.tracing
    _execPtraceCtl('start')
  })

  utils.addListener(monitor_stop, 'click', () => {
    monitor_status.innerHTML = strings.monitor.status.exiting
    _execPtraceCtl('exit')
  })

  utils.addListener(monitor_pause, 'click', () => {
    if (!controllableStates.includes(monitor_status.innerHTML)) return;
    monitor_status.innerHTML = strings.monitor.status.stopped
    _execPtraceCtl('stop')
  })

  _updateDynamicElement()

  return;
}