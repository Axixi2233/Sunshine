<script setup>
import { computed, onMounted, onUnmounted, ref } from 'vue'
import { FolderOpen } from '@lucide/vue'
import { apiFetch } from './fetch_utils'
import TransferFolderPicker from './TransferFolderPicker.vue'

const saved = ref(null)
const enabled = ref(true)
const receive = ref('')
const shortcuts = ref([])
const error = ref('')
const busy = ref(false)
const restarting = ref(false)
const picker = ref(null)
let restartPoll
let mounted = true

function normalizePaths(paths) {
  return [paths[0]?.trim() || '', ...paths.slice(1).map(path => path.trim()).filter(Boolean)]
}

function samePaths(first, second) {
  return JSON.stringify(normalizePaths(first)) === JSON.stringify(normalizePaths(second))
}

const editedPaths = computed(() => normalizePaths([receive.value, ...shortcuts.value]))
const dirty = computed(() => saved.value?.supported &&
  (enabled.value !== saved.value.enabled || !samePaths(editedPaths.value, saved.value.paths)))
const pendingRestart = computed(() => saved.value?.supported &&
  (saved.value.enabled !== saved.value.active_enabled || !samePaths(saved.value.paths, saved.value.active_paths)))

function applySettings(settings) {
  saved.value = settings
  if (settings.supported) {
    enabled.value = settings.enabled
    receive.value = settings.paths[0] ?? ''
    shortcuts.value = settings.paths.slice(1).filter(Boolean)
  }
}

async function readSettings() {
  const response = await apiFetch('./api/file-transfer/settings', { cache: 'no-store' })
  if (!response.ok) throw new Error('Settings load failed')
  return response.json()
}

async function load() {
  error.value = ''
  try {
    applySettings(await readSettings())
  } catch {
    error.value = 'file_transfer.load_error'
  }
}

async function post(path, body) {
  const response = await apiFetch('./api/csrf-token', { cache: 'no-store' })
  if (!response.ok) throw new Error('CSRF token unavailable')
  const { csrf_token } = await response.json()
  return apiFetch(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': csrf_token },
    body: JSON.stringify(body)
  })
}

function waitForRestart(attempts = 20) {
  if (!mounted) return
  restartPoll = setTimeout(async () => {
    try {
      const result = await readSettings()
      if (result.supported && result.enabled === result.active_enabled && samePaths(result.paths, result.active_paths)) {
        applySettings(result)
        restarting.value = false
        return
      }
    } catch {
      // The Web UI can be unreachable while StarCore restarts.
    }
    if (attempts > 1) {
      waitForRestart(attempts - 1)
    } else {
      restarting.value = false
      error.value = 'file_transfer.restart_error'
    }
  }, 1500)
}

async function saveAndRestart() {
  if (busy.value || restarting.value || (!dirty.value && !pendingRestart.value)) return
  busy.value = true
  error.value = ''
  try {
    if (dirty.value) {
      const settings = { enabled: enabled.value, paths: editedPaths.value }
      const response = await post('./api/file-transfer/settings', settings)
      if (response.status === 400) {
        error.value = 'file_transfer.invalid_paths'
        return
      }
      if (!response.ok || !(await response.json()).status) throw new Error('Settings save failed')
      applySettings({ ...saved.value, ...settings })
    }
    restarting.value = true
    try {
      const response = await post('./api/restart', {})
      if (!response.ok) {
        error.value = 'file_transfer.restart_error'
        restarting.value = false
        return
      }
    } catch {
      // The restart may close the connection before sending the response.
    }
    waitForRestart()
  } catch {
    error.value = 'file_transfer.save_error'
  } finally {
    busy.value = false
  }
}

function browse(index) {
  const value = index === -1 ? receive.value : shortcuts.value[index]
  picker.value.open(value.trim(), path => {
    if (index === -1) {
      receive.value = path
    } else {
      shortcuts.value[index] = path
    }
  })
}

onMounted(load)
onUnmounted(() => {
  mounted = false
  clearTimeout(restartPoll)
})
</script>

<template>
  <section class="card p-4 my-4" aria-labelledby="file-transfer-title">
    <div class="d-flex flex-wrap align-items-center justify-content-between gap-3">
      <h1 id="file-transfer-title" class="h3 mb-0">{{ $t('file_transfer.title') }}</h1>
      <fieldset v-if="saved?.supported" class="ms-auto" :disabled="busy || restarting">
        <div class="form-check form-switch mb-0">
          <input id="file-transfer-enabled" v-model="enabled" form="file-transfer-settings"
                 class="form-check-input" type="checkbox" role="switch" aria-describedby="file-transfer-enable-help">
          <label for="file-transfer-enabled" class="form-check-label fw-semibold">{{ $t('file_transfer.enable') }}</label>
        </div>
      </fieldset>
    </div>
    <div v-if="saved?.supported" class="my-3">
      <p class="text-body-secondary mb-1">{{ $t('file_transfer.intro') }}</p>
      <p id="file-transfer-enable-help" class="form-text mb-0">{{ $t('file_transfer.enable_desc') }}</p>
    </div>
    <div v-if="error" class="alert alert-warning" role="alert">
      {{ $t(error) }}
      <button v-if="!saved" type="button" class="btn btn-sm btn-outline-secondary ms-2" @click="load">
        {{ $t('remote_play.retry') }}
      </button>
    </div>
    <p v-else-if="!saved" role="status">{{ $t('_common.loading') }}</p>
    <p v-else-if="!saved.supported">{{ $t('file_transfer.unsupported') }}</p>

    <form v-if="saved?.supported" id="file-transfer-settings" @submit.prevent="saveAndRestart">
      <fieldset :disabled="busy || restarting">
        <div class="mb-4">
          <label for="file-transfer-receive" class="form-label fw-semibold">{{ $t('file_transfer.receive') }}</label>
          <div class="input-group">
            <input id="file-transfer-receive" v-model="receive" class="form-control"
                   :placeholder="saved.default_path || $t('file_transfer.default_path')" aria-describedby="receive-help">
            <button type="button" class="btn btn-outline-secondary" @click="browse(-1)">
              <FolderOpen :size="16" class="icon me-1" />{{ $t('file_browser.select_directory') }}
            </button>
          </div>
          <div id="receive-help" class="form-text">{{ $t('file_transfer.receive_desc') }}</div>
        </div>
        <div class="mb-4">
          <h2 class="h6">{{ $t('file_transfer.shortcuts') }}</h2>
          <p class="form-text">{{ $t('file_transfer.shortcuts_desc') }}</p>
          <div v-for="(_, index) in shortcuts" :key="index" class="input-group mb-2">
            <input v-model="shortcuts[index]" class="form-control" :aria-label="$t('file_transfer.shortcut_number', { number: index + 1 })">
            <button type="button" class="btn btn-outline-secondary" @click="browse(index)">
              <FolderOpen :size="16" class="icon me-1" />{{ $t('file_browser.select_directory') }}
            </button>
            <button type="button" class="btn btn-outline-secondary" @click="shortcuts.splice(index, 1)">
              {{ $t('file_transfer.remove') }}
            </button>
          </div>
          <button type="button" class="btn btn-outline-primary" :disabled="shortcuts.length >= 64" @click="shortcuts.push('')">
            {{ $t('file_transfer.add') }}
          </button>
        </div>
      </fieldset>
      <div class="d-flex flex-wrap align-items-center justify-content-between gap-2 border-top pt-3">
        <small class="text-body-secondary" role="status">
          {{ $t(restarting ? 'remote_play.restarting' : pendingRestart ? 'remote_play.saved_pending_restart' : 'remote_play.restart_note') }}
        </small>
        <button class="btn btn-primary" type="submit" :disabled="busy || restarting || (!dirty && !pendingRestart)">
          {{ $t('remote_play.save_restart') }}
        </button>
      </div>
    </form>
    <TransferFolderPicker ref="picker" />
  </section>
</template>
