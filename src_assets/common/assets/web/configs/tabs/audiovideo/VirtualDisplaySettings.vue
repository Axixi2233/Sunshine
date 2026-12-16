<script setup>
import { computed, onMounted, ref } from 'vue'
import { useI18n } from 'vue-i18n'
import Checkbox from '../../../Checkbox.vue'

const props = defineProps([
  'platform',
  'config',
])

const { t } = useI18n()
const config = ref(props.config)
const displayDevices = ref([])
const displayDevicesLoaded = ref(false)
const loadingDevices = ref(false)

const isVirtualDisplayEnabled = computed(() => ['enabled', 'true', true].includes(config.value.virtual_display_enabled))
const isExternalBackend = computed(() => config.value.virtual_display_backend === 'external')
const shouldUseDropdown = computed(() => props.platform === 'windows' && displayDevicesLoaded.value)
const hasSavedDisplay = computed(() => displayDevices.value.some((device) => device.device_id === config.value.virtual_display_device_id))

function buildDisplayLabel(device) {
  const parts = []

  if (device.friendly_name) {
    parts.push(device.friendly_name)
  }
  if (device.display_name) {
    parts.push(device.display_name)
  }

  let label = parts.join(' - ')
  if (!label) {
    label = device.device_id
  }

  if (!device.active) {
    label += ` (${t('config.virtual_display_device_inactive')})`
  }

  return label
}

async function loadDisplayDevices() {
  if (props.platform !== 'windows') {
    return
  }

  loadingDevices.value = true
  try {
    const response = await fetch('./api/display-devices')
    const payload = await response.json()
    displayDevices.value = Array.isArray(payload.devices) ? payload.devices : []
    displayDevicesLoaded.value = true
  } catch (e) {
    console.warn('Failed to load display devices for virtual display selector', e)
  } finally {
    loadingDevices.value = false
  }
}

onMounted(() => {
  loadDisplayDevices()
})
</script>

<template>
  <div class="card mb-3">
    <div class="card-body">
      <Checkbox id="virtual_display_enabled" locale-prefix="config"
                v-model="config.virtual_display_enabled" default="false" />

      <div class="mt-3">
        <label for="virtual_display_mode" class="form-label">{{ $t('config.virtual_display_mode') }}</label>
        <select id="virtual_display_mode" class="form-select" v-model.number="config.virtual_display_mode"
                :disabled="!isVirtualDisplayEnabled">
          <option :value="1">{{ $t('config.virtual_display_mode_extend') }}</option>
          <option :value="2">{{ $t('config.virtual_display_mode_exclusive') }}</option>
        </select>
        <div class="form-text">{{ $t('config.virtual_display_mode_desc') }}</div>
      </div>

      <div class="mt-3">
        <label for="virtual_display_backend" class="form-label">{{ $t('config.virtual_display_backend') }}</label>
        <select id="virtual_display_backend" class="form-select" v-model="config.virtual_display_backend">
          <option value="sudovda">{{ $t('config.virtual_display_backend_sudovda') }}</option>
          <option value="external">{{ $t('config.virtual_display_backend_external') }}</option>
        </select>
        <div class="form-text">{{ $t('config.virtual_display_backend_desc') }}</div>
      </div>

      <div v-if="isExternalBackend" class="mt-3">
        <div class="d-flex align-items-center justify-content-between mb-1">
          <label for="virtual_display_device_id" class="form-label mb-0">{{ $t('config.virtual_display_device_id') }}</label>
          <button type="button" class="btn btn-sm btn-outline-secondary" :disabled="loadingDevices" @click="loadDisplayDevices">
            {{ loadingDevices ? $t('_common.loading') : $t('config.virtual_display_device_refresh') }}
          </button>
        </div>

        <select v-if="shouldUseDropdown" id="virtual_display_device_id" class="form-select" v-model="config.virtual_display_device_id">
          <option value="">{{ $t('config.virtual_display_device_id_placeholder') }}</option>
          <option v-if="config.virtual_display_device_id && !hasSavedDisplay" :value="config.virtual_display_device_id">
            {{ $t('config.output_name_saved_value_option') }}: {{ config.virtual_display_device_id }}
          </option>
          <option v-for="device in displayDevices" :key="device.device_id" :value="device.device_id">
            {{ buildDisplayLabel(device) }}
          </option>
        </select>
        <input v-else type="text" class="form-control" id="virtual_display_device_id"
               placeholder="{de9bb7e2-186e-505b-9e93-f48793333810}"
               v-model="config.virtual_display_device_id" />

        <div class="form-text">{{ $t('config.virtual_display_device_id_desc') }}</div>
      </div>
    </div>
  </div>
</template>
