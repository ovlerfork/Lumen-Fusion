<script setup>
import { computed, onMounted, ref } from 'vue'
import {$tp} from '../../platform-i18n'
import PlatformLayout from '../../PlatformLayout.vue'
import AdapterNameSelector from './audiovideo/AdapterNameSelector.vue'
import AudioSinkSelector from './audiovideo/AudioSinkSelector.vue'
import DisplayOutputSelector from './audiovideo/DisplayOutputSelector.vue'
import DisplayDeviceOptions from "./audiovideo/DisplayDeviceOptions.vue";
import DisplayModesSettings from "./audiovideo/DisplayModesSettings.vue";
import VirtualDisplaySettings from './audiovideo/VirtualDisplaySettings.vue'
import Checkbox from "../../Checkbox.vue";

const props = defineProps({
  platform: String,
  config: Object,
})

const config = ref(props.config)
const sinks = ref(null)
const micSinks = ref(null)

function describeDevices(found) {
  if (!found) return null

  const counts = new Map()
  for (const name of Object.values(found)) {
    counts.set(name, (counts.get(name) ?? 0) + 1)
  }

  return Object.entries(found).map(([id, name]) => {
    // Hide long Windows endpoint IDs unless they're needed to distinguish identical names.
    const showId = id !== name && (props.platform !== 'windows' || counts.get(name) > 1)
    return { id, name, label: showId ? `${name} (${id})` : name }
  })
}

const devices = computed(() => describeDevices(sinks.value))
const micDevices = computed(() => describeDevices(micSinks.value))

onMounted(async () => {
  try {
    const response = await fetch('./api/audio-sinks')
    if (response.ok) {
      const found = await response.json()
      sinks.value = found.sinks ?? null
      micSinks.value = found.mic_devices ?? null
    }
  } catch {
    // Automatic selection and manual entry still work without device discovery.
  }
})
</script>

<template>
  <div id="audio-video" class="config-page">
    <!-- Audio Sink -->
    <div class="mb-3">
      <AudioSinkSelector
          id="audio_sink"
          v-model="config.audio_sink"
          :platform="platform"
          :devices="devices"
          :placeholder="$tp('config.audio_sink_placeholder', 'alsa_output.pci-0000_09_00.3.analog-stereo')"
      />
      <div class="form-text">
        {{ $tp('config.audio_sink_desc', $t('config.audio_sink_desc_linux')) }}<br>
        <PlatformLayout :platform="platform">
          <template #windows>
            <pre>tools\audio-info.exe</pre>
          </template>
          <template #freebsd>
            <pre>pacmd list-sinks | grep "name:"</pre>
            <pre>pactl list short sinks</pre>
          </template>
          <template #linux>
            <pre>pacmd list-sinks | grep "name:"</pre>
            <pre>pactl list short sinks</pre>
          </template>
          <template #macos>
            <a href="https://github.com/mattingalls/Soundflower" target="_blank">Soundflower</a><br>
            <a href="https://github.com/ExistentialAudio/BlackHole" target="_blank">BlackHole</a>.
          </template>
        </PlatformLayout>
      </div>
    </div>


    <PlatformLayout :platform="platform">
      <template #windows>
        <!-- Virtual Sink -->
        <div class="mb-3">
          <AudioSinkSelector
              id="virtual_sink"
              v-model="config.virtual_sink"
              :platform="platform"
              :devices="devices"
              :placeholder="$t('config.virtual_sink_placeholder')"
          />
          <div class="form-text">{{ $t('config.virtual_sink_desc') }}</div>
        </div>

        <!-- Install Steam Audio Drivers -->
        <Checkbox class="mb-3"
                  id="install_steam_audio_drivers"
                  locale-prefix="config"
                  v-model="config.install_steam_audio_drivers"
                  default="true"
        ></Checkbox>
      </template>
    </PlatformLayout>

    <!-- Disable Audio -->
    <Checkbox class="mb-3"
              id="stream_audio"
              locale-prefix="config"
              v-model="config.stream_audio"
              default="true"
    ></Checkbox>

    <PlatformLayout :platform="platform">
      <template #windows>
        <!-- Externally Managed Audio -->
        <Checkbox class="mb-3"
                  id="external_audio"
                  locale-prefix="config"
                  v-model="config.external_audio"
                  default="false"
        ></Checkbox>
      </template>
      <template #macos>
        <!-- Client Microphone -->
        <Checkbox class="mb-3"
                  id="stream_mic"
                  locale-prefix="config"
                  v-model="config.stream_mic"
                  default="true"
        ></Checkbox>

        <!-- Client Microphone Device -->
        <div class="mb-3">
          <AudioSinkSelector
              id="mic_device"
              v-model="config.mic_device"
              :platform="platform"
              :devices="micDevices"
              placeholder="BlackHole 2ch"
          />
          <div class="form-text">
            {{ $t('config.mic_device_desc') }}<br>
            <a href="https://github.com/ExistentialAudio/BlackHole" target="_blank">BlackHole</a>
          </div>
        </div>

        <!-- Client Microphone Volume -->
        <div class="mb-3">
          <label for="mic_volume" class="form-label">{{ $t('config.mic_volume') }}</label>
          <input type="number" class="form-control" id="mic_volume" min="0" max="400" placeholder="100"
                 v-model="config.mic_volume" />
          <div class="form-text">{{ $t('config.mic_volume_desc') }}</div>
        </div>
      </template>
    </PlatformLayout>

    <AdapterNameSelector
        :platform="platform"
        :config="config"
    />

    <DisplayOutputSelector
      :platform="platform"
      :config="config"
    />

    <VirtualDisplaySettings
      :platform="platform"
      :config="config"
    />

    <DisplayDeviceOptions
      :platform="platform"
      :config="config"
    />

    <!-- Display Modes -->
    <DisplayModesSettings
        :platform="platform"
        :config="config"
    />

  </div>
</template>
