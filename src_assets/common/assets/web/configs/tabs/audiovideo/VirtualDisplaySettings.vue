<script setup>
import { ref } from 'vue'

const props = defineProps({
  platform: String,
  config: Object,
})

const config = ref(props.config)

const layouts = ['extend', 'mirror', 'system', 'adaptive', 'primary']
</script>

<template>
  <div v-if="platform === 'macos'">
    <!-- Virtual Display -->
    <div class="mb-3">
      <label for="virtual_display" class="form-label">{{ $t('config.virtual_display') }}</label>
      <select id="virtual_display" class="form-select" v-model="config.virtual_display">
        <option value="disabled">{{ $t('_common.disabled_def') }}</option>
        <option value="enabled">{{ $t('_common.enabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.virtual_display_desc') }}</div>
    </div>

    <template v-if="config.virtual_display === 'enabled'">
      <!-- Layout -->
      <div class="mb-3">
        <label for="virtual_display_layout" class="form-label">{{ $t('config.virtual_display_layout') }}</label>
        <select id="virtual_display_layout" class="form-select" v-model="config.virtual_display_layout">
          <option v-for="layout in layouts" :key="layout" :value="layout">
            {{ $t(`config.virtual_display_layout_${layout}`) }}
          </option>
        </select>
        <div class="form-text">{{ $t('config.virtual_display_layout_desc') }}</div>
      </div>

      <template v-if="config.virtual_display_layout === 'adaptive'">
        <!-- Disconnect Behavior -->
        <div class="mb-3">
          <label for="virtual_display_local_disconnect" class="form-label">{{ $t('config.virtual_display_local_disconnect') }}</label>
          <select id="virtual_display_local_disconnect" class="form-select" v-model="config.virtual_display_local_disconnect">
            <option value="remove">{{ $t('config.virtual_display_remove') }}</option>
            <option value="retain">{{ $t('config.virtual_display_retain') }}</option>
          </select>
        </div>
        <div class="mb-3">
          <label for="virtual_display_headless_disconnect" class="form-label">{{ $t('config.virtual_display_headless_disconnect') }}</label>
          <select id="virtual_display_headless_disconnect" class="form-select" v-model="config.virtual_display_headless_disconnect">
            <option value="retain">{{ $t('config.virtual_display_retain') }}</option>
            <option value="remove">{{ $t('config.virtual_display_remove') }}</option>
          </select>
          <div class="form-text">{{ $t('config.virtual_display_disconnect_desc') }}</div>
        </div>

        <!-- Sleep Prevention -->
        <div class="mb-3">
          <label for="virtual_display_retention_power" class="form-label">{{ $t('config.virtual_display_retention_power') }}</label>
          <select id="virtual_display_retention_power" class="form-select" v-model="config.virtual_display_retention_power">
            <option value="display">{{ $t('config.virtual_display_retention_power_display') }}</option>
            <option value="system">{{ $t('config.virtual_display_retention_power_system') }}</option>
            <option value="none">{{ $t('config.virtual_display_retention_power_none') }}</option>
          </select>
          <div class="form-text">{{ $t('config.virtual_display_retention_power_desc') }}</div>
        </div>

        <!-- Local Display Detection -->
        <div class="mb-3">
          <label for="virtual_display_local_override" class="form-label">{{ $t('config.virtual_display_local_override') }}</label>
          <select id="virtual_display_local_override" class="form-select" v-model="config.virtual_display_local_override">
            <option value="auto">{{ $t('config.virtual_display_local_override_auto') }}</option>
            <option value="present">{{ $t('config.virtual_display_local_override_present') }}</option>
            <option value="absent">{{ $t('config.virtual_display_local_override_absent') }}</option>
          </select>
          <div class="form-text">{{ $t('config.virtual_display_local_override_desc') }}</div>
        </div>
      </template>
    </template>
  </div>
</template>
