<script setup>
import { computed, ref, watch } from 'vue'
import { useI18n } from 'vue-i18n'
import { ESPLoader, Transport } from 'esptool-js'
import { checkImage, detectMode, enterLoader, readIdentity, readLoaderRelease, upload, verifyRunning, waitForBoard } from './sf32-dfu'
import { setLocale } from './i18n'
import productPhoto from './assets/sticks3.png'
import packageInfo from '../package.json'

const { locale, t } = useI18n()
const githubUrl = 'https://github.com/78/voicestick'
const releaseUrl = `${githubUrl}/releases`
const macVersion = import.meta.env.VITE_RELEASE_VERSION || packageInfo.version
const windowsVersion = import.meta.env.VITE_WINDOWS_RELEASE_VERSION || packageInfo.version
const macDownloadUrl = import.meta.env.VITE_MAC_DOWNLOAD_URL || `${releaseUrl}/download/v${macVersion}/VoiceStick-${macVersion}.dmg`
const windowsDownloadUrl = import.meta.env.VITE_WINDOWS_DOWNLOAD_URL || `${releaseUrl}/download/v${windowsVersion}/VoiceStick_${windowsVersion}.msi`
const linuxVersion = import.meta.env.VITE_LINUX_RELEASE_VERSION
const linuxDownloadUrl = import.meta.env.VITE_LINUX_DOWNLOAD_URL
const firmwareBase = 'https://xiaozhi-voice-assistant.oss-cn-shenzhen.aliyuncs.com/voicestick/firmwares'
const boards = {
  stick_s3: {
    name: 'M5Stack StickS3',
    chip: 'ESP32-S3',
    manifestUrl: import.meta.env.VITE_FIRMWARE_MANIFEST_URL || `${firmwareBase}/latest/manifest.json`,
    flashFreq: '80m',
  },
  voicestick_c3: {
    name: 'VoiceStick C3 v1',
    chip: 'ESP32-C3',
    manifestUrl: import.meta.env.VITE_C3_FIRMWARE_MANIFEST_URL || `${firmwareBase}/voicestick_c3/latest/manifest.json`,
    flashFreq: 'keep',
  },
  voicestick_sf32: {
    name: 'VoiceStick SF32',
    chip: 'SF32LB52',
    manifestUrl: import.meta.env.DEV ? '/sf32-release/latest/manifest.json' : `${import.meta.env.BASE_URL}firmwares/voicestick_sf32/latest/manifest.json`,
    portFilters: [{ usbVendorId: 0x38f4, usbProductId: 1 }],
  },
  magiclick_2p5: {
    name: 'MagiClick 2P5',
    chip: 'ESP32-S3',
    manifestUrl: import.meta.env.VITE_MAGICLICK_FIRMWARE_MANIFEST_URL || `${firmwareBase}/magiclick_2p5/latest/manifest.json`,
    usbSerialBoot: true,
    portFilters: [{ usbVendorId: 0x303a, usbProductId: 0x1001 }],
    flashMode: 'keep',
    flashFreq: 'keep',
    flashSize: 'keep',
  },
}
const appResetSequence = 'D0|R1|W100|R0|W500|D0'
const usbDownloadReset = [[false, false], [true, false], [true, true], [false, true], [false, false]]
const usbAppReset = [[false, false], [false, true], [false, false]]

const languageLabel = computed(() => (locale.value === 'zh-CN' ? t('language.en') : t('language.zh')))
const nextLocale = computed(() => (locale.value === 'zh-CN' ? 'en-US' : 'zh-CN'))
const serialSupported = computed(() => typeof navigator !== 'undefined' && 'serial' in navigator)
const canFlash = computed(() => serialSupported.value && !flashing.value)

const flashing = ref(false)
const sf32Phase = ref('')
let sf32Update
const flashStatus = ref('idle')
const flashProgress = ref(0)
const showFlashProgress = computed(() =>
  flashProgress.value > 0 && (flashStatus.value === 'flashing' || flashStatus.value === 'resetting'),
)
const flashError = ref('')
const flashLog = ref([])
const connectedChip = ref('')
const loaderRelease = ref('')
const flashAttempt = ref(0)
const selectedBoardID = ref('stick_s3')
const selectedBoard = computed(() => boards[selectedBoardID.value])
const manifests = ref({})
const manifestRequests = new Map()
const firmwareManifest = computed(() => manifests.value[selectedBoardID.value])

watch(selectedBoardID, (boardID) => {
  sf32Phase.value = ''
  sf32Update = undefined
  flashStatus.value = 'idle'
  flashProgress.value = 0
  flashError.value = ''
  flashLog.value = []
  connectedChip.value = ''
  loaderRelease.value = ''
  loadFirmwareManifest(boardID).catch(() => {
    manifests.value[boardID] = null
  })
}, { immediate: true })

const terminal = {
  clean() {
    flashLog.value = []
  },
  write(data) {
    appendLog(data)
  },
  writeLine(data) {
    appendLog(data)
  },
}

function toggleLanguage() {
  setLocale(nextLocale.value)
}

function appendLog(data) {
  const lines = String(data)
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean)

  if (lines.length === 0) {
    return
  }

  flashLog.value = [...flashLog.value, ...lines].slice(-12)
}

function formatBytes(bytes) {
  if (!Number.isFinite(bytes) || bytes <= 0) {
    return ''
  }

  if (bytes < 1024 * 1024) {
    return `${Math.round(bytes / 1024)} KB`
  }

  return `${(bytes / 1024 / 1024).toFixed(1)} MB`
}

async function resetUsbSerial(transport, sequence) {
  // Allow the host driver to deliver each DTR/RTS state to the ESP32-S3.
  for (const [dtr, rts] of sequence) {
    await transport.setSignals(dtr, rts)
    await new Promise((resolve) => setTimeout(resolve, 200))
  }
}

async function fetchFirmware(boardID) {
  flashStatus.value = 'downloading'
  appendLog(t('flasher.log.downloading'))

  const manifest = await loadFirmwareManifest(boardID)
  let url = manifest.merged_url
  if (boardID === 'voicestick_sf32') {
    url = manifest.ota_url
    const base = firmwareBase + '/voicestick_sf32/'
    if (import.meta.env.DEV && url.startsWith(base)) url = '/sf32-release/' + url.slice(base.length)
  }
  const response = await fetch(url, { cache: 'no-store' })
  if (!response.ok) {
    throw new Error(t('flasher.error.downloadFailed', { status: response.status }))
  }

  const firmware = new Uint8Array(await response.arrayBuffer())
  appendLog(t('flasher.log.downloaded', { size: formatBytes(firmware.byteLength) }))
  return firmware
}

function loadFirmwareManifest(boardID) {
  const cached = manifests.value[boardID]
  if (cached) {
    return Promise.resolve(cached)
  }
  if (!manifestRequests.has(boardID)) {
    const request = fetch(boards[boardID].manifestUrl, { cache: 'no-store' })
      .then(async (response) => {
        if (!response.ok) {
          throw new Error()
        }
        const manifest = await response.json()
        if (manifest?.hardware !== boardID || !manifest.version || !(boardID === 'voicestick_sf32'
          ? manifest.ota_url && /^[a-f0-9]{64}$/.test(manifest.ota_sha256) && Number.isSafeInteger(manifest.ota_size)
          : manifest.merged_url)) {
          throw new Error()
        }
        manifests.value[boardID] = manifest
        return manifest
      })
      .catch(() => {
        throw new Error(t('flasher.error.manifestUnavailable'))
      })
      .finally(() => manifestRequests.delete(boardID))
    manifestRequests.set(boardID, request)
  }
  return manifestRequests.get(boardID)
}

async function flashFirmware() {
  if (!canFlash.value) {
    return
  }

  let port
  let transport
  const boardID = selectedBoardID.value
  const board = boards[boardID]

  try {
    flashing.value = true
    flashAttempt.value += 1
    flashStatus.value = 'selecting'
    flashProgress.value = 0
    flashError.value = ''
    connectedChip.value = ''
    flashLog.value = []
    appendLog(t('flasher.log.selectPort'))

    port = await navigator.serial.requestPort({ filters: board.portFilters })
    flashStatus.value = 'connecting'
    if (boardID === 'voicestick_sf32') {
      if (!sf32Phase.value) {
        loaderRelease.value = ''
        const image = await fetchFirmware(boardID)
        const layout = await checkImage(image, firmwareManifest.value)
        const identity = await detectMode(port)
        if (identity.mode === 'VSA1') await enterLoader(port, layout.slots)
        sf32Update = { image, layout, uid: identity.uid }
        sf32Phase.value = 'loader'
        if (identity.mode === 'VSA1') {
          flashStatus.value = 'waitingLoader'
          port = await waitForBoard(identity.uid, 'VSL1')
        }
      } else if (sf32Update.uid) {
        const identity = await readIdentity(port)
        if (identity && (identity.uid !== sf32Update.uid ||
            identity.mode !== (sf32Phase.value === 'loader' ? 'VSL1' : 'VSA1')))
          throw new Error(t('flasher.error.wrongSf32Port'))
      }

      if (sf32Phase.value === 'loader') {
        if (!port) {
          flashStatus.value = 'selectLoader'
          return
        }
        loaderRelease.value = await readLoaderRelease(port) || ''
        flashStatus.value = 'flashing'
        await upload(port, sf32Update.image, sf32Update.layout, loaderRelease.value, percent => { flashProgress.value = percent })
        sf32Phase.value = 'verify'
        flashStatus.value = 'waitingApp'
        port = await waitForBoard(sf32Update.uid, 'VSA1')
      }
      if (!port) {
        flashStatus.value = 'selectApp'
        return
      }
      const crc = await verifyRunning(port, sf32Update.image.length, sf32Update.layout.checksum)
      appendLog('CRC32 ' + crc)
      sf32Phase.value = ''
      sf32Update = undefined
      flashStatus.value = 'done'
      return
    }
    transport = new Transport(port, false)
    const loader = new ESPLoader({
      transport,
      // Keeping the ROM baud rate avoids reopening the native USB port mid-session.
      baudrate: board.usbSerialBoot ? 115200 : 460800,
      resetConstructors: board.usbSerialBoot ? {
        usbJTAGSerialReset: (usbTransport) => ({
          reset: () => resetUsbSerial(usbTransport, usbDownloadReset),
        }),
      } : undefined,
      terminal,
      debugLogging: false,
    })

    appendLog(t('flasher.log.connecting'))
    const chip = await loader.main(board.usbSerialBoot ? 'usb_reset' : 'default_reset')
    connectedChip.value = chip

    if (loader.chip.CHIP_NAME !== board.chip) {
      throw new Error(t('flasher.error.wrongChip', { chip, board: board.name, expected: board.chip }))
    }

    const firmware = await fetchFirmware(boardID)

    flashStatus.value = 'flashing'
    appendLog(t('flasher.log.flashing'))
    await loader.writeFlash({
      fileArray: [{ data: firmware, address: 0x0 }],
      flashMode: board.flashMode ?? 'dio',
      flashFreq: board.flashFreq,
      flashSize: board.flashSize ?? '8MB',
      eraseAll: false,
      compress: true,
      reportProgress: (_fileIndex, written, total) => {
        flashProgress.value = Math.min(100, Math.round((written / total) * 100))
      },
    })

    flashProgress.value = 100
    flashStatus.value = 'resetting'
    if (board.usbSerialBoot) {
      try {
        await resetUsbSerial(transport, usbAppReset)
      } catch (error) {
        flashStatus.value = 'restartRequired'
        appendLog(error?.message || String(error))
        return
      }
    } else {
      await loader.after('custom_reset', undefined, appResetSequence)
    }
    flashStatus.value = 'done'
    appendLog(t('flasher.log.done'))
  } catch (error) {
    if (flashStatus.value === 'selecting' && error?.name === 'NotFoundError') {
      flashStatus.value = sf32Phase.value === 'loader' ? 'selectLoader' : sf32Phase.value === 'verify' ? 'selectApp' : 'idle'
    } else {
      const message = error?.message || String(error)
      flashError.value = message
      if (board.usbSerialBoot && port?.connected === false) {
        flashError.value = t('flasher.error.portLost')
      } else if (board.usbSerialBoot && flashStatus.value === 'connecting' && !connectedChip.value) {
        flashError.value = t('flasher.error.usbBootFailed')
      }
      flashStatus.value = 'error'
      appendLog(message)
    }
  } finally {
    if (transport) {
      try {
        await transport.disconnect()
      } catch {
        // The device may already have reset and closed the stream.
      }
    }
    flashing.value = false
  }
}
</script>

<template>
  <header class="topbar">
    <div class="topbar-inner">
      <a class="brand" href="./" aria-label="VoiceStick">
        <span class="brand-mark" aria-hidden="true"></span>
        <span>VoiceStick</span>
      </a>
      <nav>
        <a :href="locale === 'zh-CN' ? './a3/index.html' : './a3/index.html?lang=en'">SF32 A3</a>
        <a href="#flash">{{ t('nav.flash') }}</a>
        <a :href="githubUrl">{{ t('nav.github') }}</a>
        <button class="language-button" type="button" :aria-label="t('language.label')" @click="toggleLanguage">
          {{ languageLabel }}
        </button>
      </nav>
    </div>
  </header>

  <main>
    <section class="hero">
      <div class="hero-copy">
        <p class="eyebrow">{{ t('hero.eyebrow') }}</p>
        <h1>{{ t('hero.title') }}</h1>
        <p class="lead">{{ t('hero.lead') }}</p>
        <div class="actions">
          <a class="button primary mac" :href="macDownloadUrl">
            {{ t('hero.downloadMac') }} <span class="download-version">{{ macVersion }}</span>
          </a>
          <a class="button primary windows" :href="windowsDownloadUrl">
            {{ t('hero.downloadWindows') }} <span class="download-version">{{ windowsVersion }}</span>
          </a>
          <a v-if="linuxDownloadUrl && linuxVersion" class="button primary" :href="linuxDownloadUrl">
            {{ t('hero.downloadLinux') }} <span class="download-version">{{ linuxVersion }}</span>
          </a>
        </div>
      </div>
      <div class="product-visual" :aria-label="t('hero.imageAlt')">
        <img class="product-photo" :src="productPhoto" :alt="t('hero.imageAlt')">
      </div>
    </section>

    <section class="features" :aria-label="t('features.label')">
      <div class="section-inner features-grid">
        <article>
          <h2>{{ t('features.ble.title') }}</h2>
          <p>{{ t('features.ble.body') }}</p>
        </article>
        <article>
          <h2>{{ t('features.model.title') }}</h2>
          <p>{{ t('features.model.body') }}</p>
        </article>
        <article>
          <h2>{{ t('features.feedback.title') }}</h2>
          <p>{{ t('features.feedback.body') }}</p>
        </article>
      </div>
    </section>

    <section class="story">
      <div class="section-inner story-grid">
        <div>
          <p class="eyebrow">{{ t('story.eyebrow') }}</p>
          <h2>{{ t('story.title') }}</h2>
        </div>
        <p>{{ t('story.body') }}</p>
      </div>
    </section>

    <section class="flasher" id="flash">
      <div class="section-inner flasher-grid">
        <div class="flasher-copy">
          <h2>{{ t('flasher.title') }}</h2>
          <p>{{ t('flasher.body') }}</p>
          <ol class="flash-steps">
            <li>{{ t('flasher.steps.usb', { board: selectedBoard.name }) }}</li>
            <li>{{ t(selectedBoard.usbSerialBoot ? 'flasher.steps.flashEspUsb' : 'flasher.steps.flash') }}</li>
            <li>{{ t(`flasher.boot.${selectedBoardID}`) }}</li>
          </ol>
        </div>

        <div class="flasher-panel">
          <fieldset class="flasher-board" :disabled="flashing">
            <legend>{{ t('flasher.board') }}</legend>
            <div class="board-options">
              <label v-for="(board, id) in boards" :key="id">
                <input v-model="selectedBoardID" type="radio" name="flash-board" :value="id">
                <span>{{ board.name }}</span>
              </label>
            </div>
          </fieldset>

          <div class="flasher-actions">
            <button class="button primary" type="button" :disabled="!canFlash" @click="flashFirmware">
              {{ t('flasher.button.' + (sf32Phase || 'start')) }}
            </button>
            <a v-if="firmwareManifest" class="button secondary" :href="firmwareManifest.merged_url || firmwareManifest.ota_url">
              {{ t('flasher.button.download') }}
            </a>
            <button v-else class="button secondary" type="button" disabled>{{ t('flasher.button.download') }}</button>
          </div>

          <p v-if="!serialSupported" class="browser-warning">{{ t('flasher.unsupported') }}</p>
          <p v-if="firmwareManifest" class="firmware-note">{{ t('flasher.firmware.version', { version: firmwareManifest.version }) }}</p>
          <p v-else-if="firmwareManifest === null && flashStatus === 'idle'" class="firmware-note">{{ t('flasher.error.manifestUnavailable') }}</p>

          <div v-if="flashStatus !== 'idle'" class="flash-activity">
            <p class="flash-status" role="status">{{ t(`flasher.status.${flashStatus}`) }}</p>
            <p v-if="flashError" class="flash-error" role="alert">{{ flashError }}</p>

            <div v-if="showFlashProgress" class="flash-progress">
              <div class="progress-track" role="progressbar" :aria-label="t('flasher.progress')" :aria-valuenow="flashProgress">
                <span :style="{ width: `${flashProgress}%` }"></span>
              </div>
              <span aria-hidden="true">{{ flashProgress }}%</span>
            </div>

            <p v-if="loaderRelease" class="flash-chip">VoiceStick Updater {{ loaderRelease }}</p>
            <details v-if="flashLog.length || connectedChip" :key="flashAttempt" class="flash-details">
              <summary>{{ t('flasher.details') }}</summary>
              <p v-if="connectedChip" class="flash-chip">{{ t('flasher.chip', { chip: connectedChip }) }}</p>
              <div v-if="flashLog.length" class="flash-log" role="region" :aria-label="t('flasher.log.label')" tabindex="0">
                <p v-for="(line, index) in flashLog" :key="`${index}-${line}`">{{ line }}</p>
              </div>
            </details>
          </div>
        </div>
      </div>
    </section>

    <section class="download-band" id="download">
      <div class="section-inner download-inner">
        <div>
          <h2>{{ t('download.title') }}</h2>
          <p>{{ t('download.body') }}</p>
        </div>
        <a class="button secondary" :href="releaseUrl">{{ t('download.cta') }}</a>
      </div>
    </section>
  </main>

  <footer>
    <div class="section-inner footer-inner">
      <span>VoiceStick</span>
      <a href="./appcast.xml">{{ t('footer.appcast') }}</a>
    </div>
  </footer>
</template>
