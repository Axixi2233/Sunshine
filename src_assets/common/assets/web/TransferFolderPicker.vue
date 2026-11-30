<script setup>
import { onUnmounted, ref } from 'vue'
import { Folder, FolderUp, HardDrive } from '@lucide/vue'

const dialog = ref(null)
const current = ref('')
const parent = ref('')
const folders = ref([])
const loading = ref(false)
const failed = ref(false)
let request
let selected

async function navigate(path, fallback = false) {
  request?.abort()
  const controller = new AbortController()
  request = controller
  loading.value = true
  failed.value = false
  try {
    const params = new URLSearchParams({ path })
    const response = await fetch('./api/file-transfer/browse?' + params, { signal: controller.signal })
    if (!response.ok) throw new Error('Folder listing unavailable')
    const result = await response.json()
    if (controller.signal.aborted) return
    current.value = result.path
    parent.value = result.parent
    folders.value = result.entries
  } catch {
    if (controller.signal.aborted) return
    if (fallback && path) return navigate('')
    failed.value = true
  } finally {
    if (request === controller) loading.value = false
  }
}

function open(path, onSelect) {
  selected = onSelect
  current.value = ''
  parent.value = ''
  folders.value = []
  dialog.value.showModal()
  navigate(path, true)
}

function confirm() {
  if (!current.value || loading.value || failed.value) return
  selected(current.value)
  dialog.value.close()
}

function close() {
  request?.abort()
  selected = null
}

onUnmounted(close)
defineExpose({ open })
</script>

<template>
  <dialog ref="dialog" class="folder-picker border rounded bg-body text-body p-0 shadow"
          aria-labelledby="transfer-folder-title" @close="close">
    <div class="d-flex align-items-center justify-content-between gap-3 p-3 border-bottom">
      <h2 id="transfer-folder-title" class="h5 mb-0">{{ $t('file_browser.select_directory') }}</h2>
      <button type="button" class="btn-close" :aria-label="$t('_common.close')" @click="dialog.close()" autofocus />
    </div>
    <div class="p-3">
      <div class="d-flex align-items-center gap-2 mb-3">
        <button type="button" class="btn btn-sm btn-outline-secondary" :disabled="loading || !current" @click="navigate(parent)">
          <FolderUp :size="16" class="icon me-1" />{{ $t('file_browser.up') }}
        </button>
        <code class="text-break">{{ current || $t('file_transfer.local_drives') }}</code>
      </div>
      <p v-if="loading" role="status">{{ $t('_common.loading') }}</p>
      <div v-else-if="failed" class="alert alert-warning mb-0" role="alert">
        {{ $t('file_transfer.browse_error') }}
        <button type="button" class="btn btn-sm btn-outline-secondary ms-2" @click="navigate('')">
          {{ $t('file_transfer.local_drives') }}
        </button>
      </div>
      <div v-else class="list-group folder-list">
        <p v-if="!folders.length" class="list-group-item mb-0">{{ $t('file_browser.empty') }}</p>
        <button v-for="folder in folders" :key="folder.path" type="button" class="list-group-item list-group-item-action"
                @click="navigate(folder.path)">
          <Folder v-if="current" :size="16" class="icon me-2" />
          <HardDrive v-else :size="16" class="icon me-2" />
          {{ folder.name }}
        </button>
      </div>
    </div>
    <div class="d-flex justify-content-end gap-2 border-top p-3">
      <button type="button" class="btn btn-secondary" @click="dialog.close()">{{ $t('_common.cancel') }}</button>
      <button type="button" class="btn btn-primary" :disabled="!current || loading || failed" @click="confirm">
        {{ $t('file_browser.select') }}
      </button>
    </div>
  </dialog>
</template>

<style scoped>
.folder-picker {
  width: min(40rem, calc(100vw - 2rem));
}
.folder-picker::backdrop {
  background: rgba(0, 0, 0, 0.55);
}
.folder-list {
  max-height: min(24rem, 45vh);
  overflow-y: auto;
}
</style>
