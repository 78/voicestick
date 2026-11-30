// SiFli DFU V2 over a Web Serial CDC port. All multibyte fields are little-endian.
const text = new TextEncoder()
const blockSize = 2048
const appBase = 0x12100000
const slotSize = 0x300000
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
  if (image.length < 36 || image.length > slotSize || image.length !== manifest.ota_size)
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
  if (layout < 0 || sp <= 0x20000000 || sp > 0x20080000 || sp % 8 || !(pc & 1) ||
      pc - 1 < appBase || pc - 1 >= appBase + image.length ||
      ![appBase, slotSize, appBase + slotSize, slotSize].every((n, i) => header.getUint32(layout + 20 + i * 4, true) === n))
    throw new Error('Invalid VoiceStick SF32 application layout')
  return crc32(image)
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
    await reader.cancel().catch(() => {})
    reader.releaseLock()
    writer.releaseLock()
    await port.close().catch(() => {}) // A reboot can remove the USB device first.
  }
}

export function enterLoader(port) {
  return session(port, async ({ write, read }) => {
    await write(text.encode('APP?'))
    const reply = await read(16)
    if (new TextDecoder().decode(reply.subarray(0, 4)) !== 'VSF1' ||
        view(reply).getUint32(4, true) !== appBase || view(reply).getUint32(8, true) !== slotSize)
      throw new Error('Incompatible application partition')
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

export function upload(port, image, checksum, progress) {
  return session(port, async ({ write, read }) => {
    async function request(id, response, payload, timeout) {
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
    const version = await request(18, 19)
    if (version.length < 12) throw new Error('Invalid DFU loader version response')
    const init = new Uint8Array(31)
    const fields = view(init)
    fields.setUint32(1, image.length, true)
    fields.setUint32(5, Math.ceil(image.length / blockSize), true)
    fields.setUint16(13, blockSize, true)
    init[15] = 1 // One image, index 0.
    fields.setUint32(19, image.length, true)
    fields.setUint32(23, appBase, true)
    fields.setUint32(27, Math.ceil(image.length / 4096) * 4096, true)
    const state = await request(0, 1, init, 120000)
    let offset = state.length >= 9 ? view(state).getUint32(1, true) : 0
    let packet = state.length >= 9 ? view(state).getUint32(5, true) : 0
    if (offset > image.length || packet !== Math.ceil(offset / blockSize) ||
        (offset !== image.length && offset % blockSize)) throw new Error('Invalid DFU resume offset')
    await write(frame(2))
    await wait(100)
    await request(6, 7, Uint8Array.of(0), 120000)
    while (offset < image.length) {
      const chunk = image.subarray(offset, offset + blockSize)
      await request(10, 11, join(words(packet), chunk))
      offset += chunk.length
      packet++
      progress(Math.floor(offset * 100 / image.length))
    }
    await request(8, 9, words(checksum), 120000)
    await request(12, 13, undefined, 120000)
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
