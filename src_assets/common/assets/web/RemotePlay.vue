<script setup>
import { computed, onMounted, onUnmounted, ref } from 'vue'
import { marked } from 'marked'
import { apiFetch } from './fetch_utils'
import derpGuide from '../../../../docs/remote_play_derp.md?raw'

const devices = ref([])
const available = ref(false)
const busy = ref(false)
const error = ref(false)
const copied = ref(false)
const invite = ref('')
const qr = ref('')
const saved = ref(null)
const enabled = ref(false)
const derpMap = ref('')
const checkingDerp = ref(false)
const derpCheck = ref(null)
const advancedSettings = ref(null)
const saving = ref(false)
const restarting = ref(false)
const settingsError = ref('')
const guideHtml = marked.parse(derpGuide)
const dirty = computed(() => saved.value &&
  (enabled.value !== saved.value.enabled || derpMap.value.trim() !== saved.value.derp_map))
const pendingRestart = computed(() => saved.value &&
  (saved.value.enabled !== saved.value.active_enabled || saved.value.derp_map !== saved.value.active_derp_map))
const actionsBlocked = computed(() => saving.value || restarting.value || pendingRestart.value)
let expiry
let restartPoll

function clearInvite() {
  clearTimeout(expiry)
  invite.value = ''
  qr.value = ''
}

async function manage(action, peer) {
  busy.value = true
  error.value = false
  try {
    const request = await post('./api/remote-play', { action, peer })
    const result = await request.json()
    available.value = result.status === true
    if (!available.value) error.value = true
    return result
  } catch {
    error.value = true
    return {}
  } finally {
    busy.value = false
  }
}

async function post(path, body) {
  const token = await (await apiFetch('./api/csrf-token', { cache: 'no-store' })).json()
  return apiFetch(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': token.csrf_token },
    body: JSON.stringify(body)
  })
}

async function readSettings() {
  const response = await apiFetch('./api/remote-play/settings', { cache: 'no-store' })
  if (!response.ok) throw new Error('Could not read Remote Play settings')
  return response.json()
}

function derpCheckMessage(error) {
  switch (error) {
    case 'invalid_url':
      return 'remote_play.settings_invalid'
    case 'invalid_map':
      return 'remote_play.derp_check_invalid_map'
    case 'fetch_failed':
      return 'remote_play.derp_check_fetch_failed'
    case 'timeout':
      return 'remote_play.derp_check_timeout'
    default:
      return 'remote_play.derp_check_unavailable'
  }
}

function showDerpSaveFailure(error) {
  derpCheck.value = { ok: false, message: derpCheckMessage(error) }
  if (advancedSettings.value) advancedSettings.value.open = true
}

async function checkDerpMap() {
  const url = derpMap.value.trim()
  if (!url || checkingDerp.value || saving.value || restarting.value) return
  checkingDerp.value = true
  derpCheck.value = null
  try {
    const response = await post('./api/remote-play/derp-check', { derp_map: url })
    if (!response.ok) throw new Error('DERP check failed')
    const result = await response.json()
    derpCheck.value = result.status
      ? { ok: true, message: 'remote_play.derp_check_success' }
      : { ok: false, message: derpCheckMessage(result.error) }
  } catch {
    derpCheck.value = { ok: false, message: 'remote_play.derp_check_unavailable' }
  } finally {
    checkingDerp.value = false
  }
}

async function load() {
  settingsError.value = ''
  derpCheck.value = null
  try {
    const result = await readSettings()
    saved.value = result
    enabled.value = result.enabled
    derpMap.value = result.derp_map
    if (result.supported && result.active_enabled && !pendingRestart.value) await refresh()
  } catch {
    settingsError.value = 'remote_play.settings_load_error'
  }
}

function waitForRestart(attempts = 20) {
  restartPoll = setTimeout(async () => {
    try {
      const result = await readSettings()
      if (result.enabled === result.active_enabled && result.derp_map === result.active_derp_map) {
        restarting.value = false
        await load()
        return
      }
    } catch {
      // The settings endpoint may be unreachable while the host restarts.
    }
    if (!restarting.value) return
    if (attempts > 1) {
      waitForRestart(attempts - 1)
    } else {
      restarting.value = false
      settingsError.value = 'remote_play.restart_unconfirmed'
    }
  }, 1500)
}

async function saveAndRestart() {
  if (saving.value || restarting.value || busy.value || checkingDerp.value) return
  saving.value = true
  settingsError.value = ''
  try {
    if (dirty.value) {
      const edited = { enabled: enabled.value, derp_map: derpMap.value.trim() }
      const response = await post('./api/remote-play/settings', edited)
      if (response.status === 400) {
        showDerpSaveFailure('invalid_url')
        return
      }
      if (!response.ok) throw new Error('Could not save Remote Play settings')
      const result = await response.json()
      if (result.derp_check_error) {
        showDerpSaveFailure(result.derp_check_error)
        return
      }
      if (!result.status) throw new Error('Could not save Remote Play settings')
      saved.value = { ...saved.value, ...edited }
      derpMap.value = edited.derp_map
    }
    clearInvite()
    restarting.value = true
    try {
      const response = await post('./api/restart', {})
      if (!response.ok) {
        restarting.value = false
        settingsError.value = 'remote_play.restart_unconfirmed'
        return
      }
    } catch {
      // The restart handler can disconnect before it sends a response.
    }
    waitForRestart()
  } catch {
    settingsError.value = 'remote_play.settings_save_error'
  } finally {
    saving.value = false
  }
}

async function refresh() {
  const result = await manage('list')
  if (result.status) devices.value = result.devices
}

async function generate() {
  clearInvite()
  copied.value = false
  const result = await manage('invite')
  if (result.status) {
    invite.value = result.invite
    qr.value = result.qr ? 'data:image/png;base64,' + result.qr : ''
    expiry = setTimeout(clearInvite, result.expires_in * 1000)
  }
}

async function copy() {
  try {
    await navigator.clipboard.writeText(invite.value)
    copied.value = true
  } catch {
    copied.value = false
  }
}

async function revoke(peer) {
  if ((await manage('revoke', peer)).status) {
    devices.value = devices.value.filter(device => device.key !== peer)
  }
}

onMounted(load)
onUnmounted(() => {
  restarting.value = false
  clearTimeout(restartPoll)
  clearInvite()
})
</script>

<template>
  <section class="card p-4 my-4" aria-labelledby="remote-play-title">
    <form id="remote-play-settings" @submit.prevent="saveAndRestart">
      <div class="d-flex flex-wrap align-items-center justify-content-between gap-3">
        <div class="d-flex flex-wrap align-items-baseline gap-2">
          <h1 id="remote-play-title" class="h3 mb-0">{{ $t('remote_play.title') }}</h1>
          <span v-if="saved?.supported" class="remote-play-status text-body-secondary" role="status">
            {{ $t(saved.active_enabled ? 'remote_play.enabled' : 'remote_play.disabled') }}
          </span>
        </div>
        <fieldset v-if="saved?.supported" class="ms-auto" :disabled="saving || restarting">
          <div class="form-check form-switch mb-0">
            <input id="remote-play-enabled" v-model="enabled" class="form-check-input" type="checkbox" role="switch">
            <label for="remote-play-enabled" class="form-check-label fw-semibold">{{ $t('remote_play.enable') }}</label>
          </div>
        </fieldset>
      </div>
      <div v-if="saved?.supported && (restarting || pendingRestart || dirty)" class="mt-3">
        <p class="form-text" role="status">
          {{ $t(restarting ? 'remote_play.restarting' : pendingRestart ? 'remote_play.saved_pending_restart' : 'remote_play.restart_note') }}
        </p>
        <button v-if="dirty || pendingRestart" type="submit" class="btn btn-primary" :disabled="busy || saving || restarting || checkingDerp">
          {{ $t('remote_play.save_restart') }}
        </button>
      </div>
    </form>
    <p v-if="settingsError" class="alert alert-danger mt-3 mb-0" role="alert">
      {{ $t(settingsError) }}
      <button v-if="!saved" type="button" class="btn btn-sm btn-outline-secondary ms-2" @click="load">{{ $t('remote_play.retry') }}</button>
    </p>
    <p v-if="saved && !saved.supported" class="mt-3 mb-0">{{ $t('remote_play.unsupported') }}</p>
    <p v-if="saved?.supported" class="remote-play-connection-help small text-body-secondary mt-3 mb-0">
      {{ $t('remote_play.connection_help') }}
      <a class="ms-1" href="https://github.com/tailscale/tailcat" target="_blank" rel="noopener noreferrer">{{ $t('remote_play.tailcat_project') }}</a>
    </p>
    <section v-if="saved?.supported" class="mt-4 border-top pt-4" aria-labelledby="remote-play-instructions">
      <h2 id="remote-play-instructions" class="h5">{{ $t('remote_play.how_to') }}</h2>
      <ol class="ps-4">
        <li>{{ $t('remote_play.step_pair') }} <a href="./pin">{{ $t('pin.pin_pairing') }}</a></li>
        <li>{{ $t('remote_play.step_bind') }}</li>
        <li>{{ $t('remote_play.step_play') }}</li>
      </ol>
      <p v-if="!saved.active_enabled" class="text-body-secondary mb-0">{{ $t('remote_play.disabled_hint') }}</p>
      <template v-else>
      <p v-if="error" role="alert">{{ $t('remote_play.unavailable') }}</p>
      <div class="d-flex flex-wrap gap-2">
        <button id="remote-play-generate" type="button" class="btn btn-primary" :disabled="busy || !available || actionsBlocked" @click="generate">{{ $t('remote_play.generate') }}</button>
        <button type="button" class="btn btn-outline-secondary" :disabled="busy || actionsBlocked" @click="refresh">{{ $t('remote_play.refresh') }}</button>
      </div>
      <div v-if="invite" class="mt-3">
        <img v-if="qr" :src="qr" width="256" height="256" class="img-fluid" :alt="$t('remote_play.invitation_qr')" />
        <p class="mt-2">{{ $t('remote_play.invitation_help') }}</p>
        <div class="input-group">
          <input class="form-control" :value="invite" :aria-label="$t('remote_play.invitation')" readonly autocomplete="off" />
          <button type="button" class="btn btn-outline-secondary" @click="copy">{{ $t(copied ? 'remote_play.copied' : 'remote_play.copy') }}</button>
        </div>
      </div>
      <h3 class="h6 mt-4">{{ $t('remote_play.bound_devices') }}</h3>
      <p v-if="available && !devices.length" class="text-body-secondary mb-0">{{ $t('remote_play.no_devices') }}</p>
      <ul v-if="devices.length" class="list-group">
        <li v-for="device in devices" :key="device.key" class="list-group-item d-flex justify-content-between align-items-center gap-2">
          <span class="text-break">{{ device.name }}</span>
          <button type="button" class="btn btn-sm btn-outline-danger" :disabled="busy || actionsBlocked" @click="revoke(device.key)">{{ $t('remote_play.revoke') }}</button>
        </li>
      </ul>
      </template>
    </section>
    <details v-if="saved?.supported" ref="advancedSettings" class="mt-4 border-top pt-3">
      <summary class="fw-semibold">{{ $t('remote_play.advanced') }}</summary>
      <div class="mt-3">
        <label for="remote-play-derp-map" class="form-label">{{ $t('config.tailcat_derp_map') }}</label>
        <div class="input-group">
          <input id="remote-play-derp-map" form="remote-play-settings" v-model="derpMap" type="url"
                 class="form-control" placeholder="https://config.example.com/derpmap.json"
                 aria-describedby="remote-play-derp-help remote-play-derp-result remote-play-derp-rebind"
                 :disabled="saving || restarting || checkingDerp" autocomplete="off" @input="derpCheck = null">
          <button type="button" class="btn btn-outline-secondary" @click="checkDerpMap"
                  :disabled="!derpMap.trim() || saving || restarting || checkingDerp">
            {{ $t(checkingDerp ? 'remote_play.derp_checking' : 'remote_play.derp_check') }}
          </button>
        </div>
        <div id="remote-play-derp-result" role="status">
          <p v-if="derpCheck" class="form-text mb-0" :class="derpCheck.ok ? 'text-success' : 'text-danger'">
            {{ $t(derpCheck.message) }}
          </p>
        </div>
        <p id="remote-play-derp-help" class="form-text">{{ $t('config.tailcat_derp_map_desc') }}</p>
        <p id="remote-play-derp-rebind" class="form-text">{{ $t('config.tailcat_derp_map_rebind') }}</p>
        <details class="mt-2">
          <summary class="link-primary">{{ $t('remote_play.derp_guide') }}</summary>
          <div class="mt-3 text-break" v-html="guideHtml"></div>
        </details>
      </div>
    </details>
  </section>
</template>

<style scoped>
.remote-play-status {
  font-size: 0.8125rem;
}
</style>
