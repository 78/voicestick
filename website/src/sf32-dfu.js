// SiFli DFU V2 over a Web Serial CDC port. All multibyte fields are little-endian.
const text = new TextEncoder()
const blockSize = 2048
const legacyLayout = [0x12100000, 0x300000, 0x12400000, 0x300000]
const view = bytes => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
const wait = ms => new Promise(resolve => setTimeout(resolve, ms))
const words = value => {
  const bytes = new Uint8Array(4)
  view(bytes).setUint32(0, value, true)
  return bytes
}
function join(...parts) {
  const result = new Uint8Array(parts.reduce((length, part) => length + part.length, 0))
  let pos = 0
  for (const part of parts) {
    result.set(part, pos)
    pos += part.length
  }
  return result
}

function crc16(data) {
  let crc = 0xffff
  for (const byte of data) {
    crc ^= byte << 8
    for (let bit = 0; bit < 8; bit++) crc = ((crc << 1) ^ (crc & 0x8000 ? 0x1021 : 0)) & 0xffff
  }
  return crc
}

function crc32(data) {
  let crc = 0xffffffff
  for (const byte of data) {
    crc ^= byte
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ (crc & 1 ? 0xedb88320 : 0)
  }
  return (crc ^ 0xffffffff) >>> 0
}

export async function checkImage(image, manifest) {
  if (image.length < 36 || image.length > 0x800000 || image.length !== manifest.ota_size)
    throw new Error('Incorrect SF32 image length')
  const hash = new Uint8Array(await crypto.subtle.digest('SHA-256', image))
  if (Array.from(hash, byte => byte.toString(16).padStart(2, '0')).join('') !== manifest.ota_sha256)
    throw new Error('SF32 SHA-256 mismatch')
  const header = view(image)
  const sp = header.getUint32(0, true)
  const pc = header.getUint32(4, true)
  const marker = new Uint8Array(20)
  marker.set(text.encode('VS-SF32-app-v1'))
  const layout = image.findIndex((byte, index) => byte === marker[0] && index % 4 === 0 &&
    index + 36 <= image.length && marker.every((b, i) => image[index + i] === b))
  if (layout < 0) throw new Error('Missing VoiceStick image layout')
  const slots = Array.from({ length: 4 }, (_, i) => header.getUint32(layout + 20 + i * 4, true))
  const [base, capacity, stage, stageSize] = slots
  if (sp <= 0x20000000 || sp > 0x20080000 || sp % 8 || !(pc & 1) ||
      pc - 1 < base || pc - 1 >= base + image.length ||
      slots.some(n => n % 4096) || Math.min(capacity, stageSize) < image.length ||
      Math.min(base, stage) < 0x12000000 || Math.max(base + capacity, stage + stageSize) > 0x12800000 ||
      (base < stage + stageSize && stage < base + capacity))
    throw new Error('Invalid VoiceStick SF32 application layout')
  return { checksum: crc32(image), slots }
}

async function session(port, action) {
  const info = port.getInfo()
  if (info.usbVendorId !== 0x38f4 || info.usbProductId !== 1) throw new Error('Expected a SiFli USB port')
  await port.open({ baudRate: 115200, bufferSize: 8192 })
  const reader = port.readable.getReader()
  const writer = port.writable.getWriter()
  let buffered = new Uint8Array()
  async function read(length, timeout = 5000) {
    // A timeout cancels the pending stream read, so it cannot consume the next reply.
    let expired = false
    const timer = setTimeout(() => { expired = true; reader.cancel().catch(() => {}) }, timeout)
    try {
      while (buffered.length < length) {
        const { done, value } = await reader.read()
        if (done || expired) throw new Error(expired ? 'Serial response timed out' : 'Serial port disconnected')
        buffered = join(buffered, value)
      }
      const result = buffered.subarray(0, length)
      buffered = buffered.subarray(length)
      return result
    } finally {
      clearTimeout(timer)
    }
  }
  try {
    await port.setSignals({ dataTerminalReady: true })
    return await action({ write: bytes => writer.write(bytes), read })
  } finally {
    await port.setSignals({ dataTerminalReady: false }).catch(() => {})
    await reader.cancel().catch(() => {})
    reader.releaseLock()
    writer.releaseLock()
    await port.close().catch(() => {}) // A reboot can remove the USB device first.
  }
}

// getInfo() hides the USB serial number. Check a read-only, mode-tagged UID
// before automatically handing a newly enumerated port to the writer.
export async function readIdentity(port) {
  return session(port, async ({ write, read }) => {
    await write(text.encode('UID?'))
    let reply
    try {
      reply = await read(36, 600)
    } catch (error) {
      if (error.message === 'Serial response timed out') return null // Legacy firmware.
      throw error
    }
    const identity = /^(VSA1|VSL1)([0-9A-F]{32})$/.exec(new TextDecoder().decode(reply))
    return identity ? { mode: identity[1], uid: identity[2] } : null
  })
}

export async function waitForBoard(uid, mode) {
  if (!uid) return null
  const deadline = Date.now() + 12000
  while (Date.now() < deadline) {
    await wait(300)
    for (const port of await navigator.serial.getPorts()) {
      const info = port.getInfo()
      if (info.usbVendorId !== 0x38f4 || info.usbProductId !== 1) continue
      try {
        const identity = await readIdentity(port)
        if (identity?.uid === uid && identity.mode === mode) return port
      } catch {
        // USB may still be disconnecting or its replacement may not be ready yet.
      }
    }
  }
  return null
}

async function readAppLayout({ write, read }, timeout, expected) {
  await write(text.encode('APP?'))
  const reply = await read(16, timeout)
  if (new TextDecoder().decode(reply.subarray(0, 4)) !== 'VSF1' ||
      (expected && (view(reply).getUint32(4, true) !== expected[0] || view(reply).getUint32(8, true) !== expected[1])))
    throw new Error('Incompatible application partition')
}

export function enterLoader(port, slots) {
  return session(port, async ({ write, read }) => {
    await readAppLayout({ write, read }, undefined, slots)
    await write(Uint8Array.of(0xaa, 0x55, 0xdf, 0))
    if (view(await read(4)).getUint32(0) !== 0xaa55df01) throw new Error('DFU trigger rejected')
  })
}

function frame(id, payload = new Uint8Array()) {
  const bytes = new Uint8Array(8 + payload.length)
  bytes.set([0xaa, 0x55])
  view(bytes).setUint16(2, id, true)
  view(bytes).setUint16(4, payload.length, true)
  bytes.set(payload, 6)
  view(bytes).setUint16(bytes.length - 2, crc16(bytes.subarray(2, -2)), true)
  return bytes
}

async function dfuRequest({ write, read }, id, response, payload, timeout) {
  await write(frame(id, payload))
  const header = await read(6, timeout)
  const length = view(header).getUint16(4, true)
  if (view(header).getUint16(0) !== 0xaa55 || view(header).getUint16(2, true) !== response || length > 1024)
    throw new Error('Unexpected DFU response to command ' + id)
  const body = await read(length + 2)
  const data = body.subarray(0, length)
  if (crc16(join(header.subarray(2), data)) !== view(body).getUint16(length, true))
    throw new Error('Corrupt DFU response')
  if (id !== 18 && data[0] !== 0) throw new Error('DFU command ' + id + ' returned status ' + data[0])
  return data
}

async function checkDfuProtocol(link) {
  const version = await dfuRequest(link, 18, 19, undefined, 1500)
  if (version.length !== 12) throw new Error('Invalid DFU loader version response')
}

// Old firmware predates UID?. Require a positive, read-only protocol reply
// before choosing either path. Timeouts alone cannot identify a loader.
export async function detectMode(port) {
  const identity = await readIdentity(port)
  if (identity) return identity
  try {
    await session(port, link => readAppLayout(link, 800))
    return { mode: 'VSA1', uid: null }
  } catch (error) {
    if (error.message !== 'Serial response timed out') throw error
  }
  await session(port, checkDfuProtocol)
  return { mode: 'VSL1', uid: null }
}

// Probe on a separate CDC open: an old loader silently ignores LVR? and
// timing out cancels that stream. Always start DFU with a fresh stream.
export function readLoaderRelease(port) {
  return session(port, async ({ write, read }) => {
    await write(text.encode('LVR?'))
    let reply
    try {
      reply = await read(7, 600)
    } catch (error) {
      if (error.message === 'Serial response timed out') return null
      throw error
    }
    if (new TextDecoder().decode(reply.subarray(0, 4)) !== 'VLV1') return null
    return reply.subarray(4).join('.')
  })
}

export async function upload(port, image, { checksum, slots }, release, progress) {
  const deviceSlots = await session(port, async ({ write, read }) => {
    await write(text.encode('PART'))
    let prefix
    try {
      prefix = await read(4, 800)
    } catch (error) {
      if (error.message === 'Serial response timed out' && (!release || release === '1.0.0')) return legacyLayout
      throw error
    }
    if (new TextDecoder().decode(prefix) === 'NMAP') throw new Error('Invalid board partition map')
    const data = join(prefix, await read(52))
    return Array.from({ length: 4 }, (_, i) => view(data).getUint32(40 + 4 * i, true))
  })
  if (!slots.every((n, i) => n === deviceSlots[i])) throw new Error('Image and board partitions differ (image ' + slots.map(n => n.toString(16)).join('/') + ', board ' + deviceSlots.map(n => n.toString(16)).join('/') + ')')
  return session(port, async ({ write, read }) => {
    const link = { write, read }
    await checkDfuProtocol(link)
    const init = new Uint8Array(31)
    const fields = view(init)
    fields.setUint32(1, image.length, true)
    fields.setUint32(5, Math.ceil(image.length / blockSize), true)
    fields.setUint32(9, checksum, true) // Distinguish equal-size images when resuming.
    fields.setUint16(13, blockSize, true)
    init[15] = 1 // One image, index 0.
    fields.setUint32(19, image.length, true)
    fields.setUint32(23, slots[0], true)
    fields.setUint32(27, Math.ceil(image.length / 4096) * 4096, true)
    const state = await dfuRequest(link, 0, 1, init, 120000)
    let offset = state.length >= 9 ? view(state).getUint32(1, true) : 0
    let packet = state.length >= 9 ? view(state).getUint32(5, true) : 0
    if (offset > image.length || packet !== Math.ceil(offset / blockSize) ||
        (offset !== image.length && offset % blockSize)) throw new Error('Invalid DFU resume offset')
    await write(frame(2))
    await wait(100)
    await dfuRequest(link, 6, 7, Uint8Array.of(0), 120000)
    while (offset < image.length) {
      const chunk = image.subarray(offset, offset + blockSize)
      await dfuRequest(link, 10, 11, join(words(packet), chunk))
      offset += chunk.length
      packet++
      progress(Math.floor(offset * 100 / image.length))
    }
    await dfuRequest(link, 8, 9, words(checksum), 120000)
    await dfuRequest(link, 12, 13, undefined, 120000)
    await write(frame(20))
  })
}

export function verifyRunning(port, length, checksum) {
  return session(port, async ({ write, read }) => {
    await write(join(text.encode('IMG?'), words(length)))
    const reply = await read(12, 10000)
    if (new TextDecoder().decode(reply.subarray(0, 4)) !== 'VSC1' || view(reply).getUint32(4, true) !== checksum)
      throw new Error('Running firmware CRC32 mismatch')
    return checksum.toString(16).padStart(8, '0')
  })
}
