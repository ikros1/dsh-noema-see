/**
 * dsh-noema-see — Noema 的眼睛（ESP32-S3 / gimbal-api 2.0）
 *
 * 设计（2026-11-23 简化）：
 *   1. 轴只有两个名字：pitch(俯仰) / yaw(水平)。没有 pan/tilt 别名。
 *   2. **只有一个取帧工具**：see_capture。它把图写到板子的 SD 卡，返回文件名；
 *      要看图就用 see_files(download=...)。所有"直接把 JPEG 吐回内存"的路径都不存在了，
 *      所以也不存在"这是哪一帧/新不新鲜"的问题 —— 板端每次拍摄都是先删旧文件再写新的。
 *   3. 板端只有两个目录：/TMP（固定文件名，开机清空）与 /PERM（永久，必须给名字）。
 *   4. 任何模式都不自动回传，回传只走 see_files(download=...)。
 *
 * 延迟提醒（最容易误判的地方）：
 *   板端 HTTP 实测 ~55~60 KB/s，每个请求另有 ~0.6 s 固定开销。
 *   一次 capture 是"拍一帧 + 写 SD"（0.4~8 s，取决于光照与像素体积），
 *   download 再单独花一次传输时间。**慢不等于失败**，内部已按 409/Retry-After 等待重试。
 *
 * @module dsh-noema-see
 */

import { closeSync, existsSync, mkdirSync, openSync, readFileSync, statSync, writeFileSync, writeSync } from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import crypto from 'node:crypto'
import { fileURLToPath } from 'node:url'

export const name = 'dsh-noema-see'
export const inject = ['tools']

const PLUGIN_ROOT = path.dirname(fileURLToPath(import.meta.url))
const PLUGIN_VERSION = (() => {
  try {
    const pkg = JSON.parse(readFileSync(path.join(PLUGIN_ROOT, 'package.json'), 'utf8'))
    return String(pkg.version || '0.0.0')
  } catch { return 'unknown' }
})()

// ---------------------------------------------------------------- 延迟说明
const LATENCY_NOTE =
  '【延迟】板端 HTTP 实测 ~55~60 KB/s，每请求另有 ~0.6 s 固定开销。capture 是"拍一帧 + 写 SD"：' +
  '明亮处约 0.4~2 s，暗光高增益下单帧 330~360 KB，会到 5~8 s；download 还要再花一次传输时间（350 KB ≈ 6 s）。' +
  '**慢不等于失败** —— 内部已按板端的 409/Retry-After 等待重试，不要按秒数判定失败，也不要因为慢就反复重试。' +
  '要快：给目标补光、用 quality="fast"（640×480，约 11 KB）。'

const DEFAULTS = {
  baseUrl: 'http://192.168.1.201',
  timeoutMs: 30000,
  limits: { pitch: [10, 170], yaw: [25, 155] },
  motion: { vmax: 85, amax: 180 },
  capture: { quality: 'normal' },
  download: { chunkBytes: 262144, idleTimeoutMs: 45000, totalTimeoutMs: 900000, writeWaitMs: 60000 },
  // 相机模组侧装 90°，摆正只能在 Host 侧做（板端只有 hflip/vflip）
  image: { rotation: 90, quality: 80 },
  mediaDir: '',
  logDir: '',
  logLevel: 'info',
  lease: {
    sweepMs: 500,
    waitMs: { exclusive: 2000, shared: 500 },
    maxWaiters: 8,
    maxTtlMs: 120000,
    defaults: { look: 20000, capture: 30000, scan: 120000, record: 20000, files: 20000, status: 5000 },
  },
}

// --------------------------------------------------------------------- helpers
const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v)
const sleep = (ms) => new Promise(r => setTimeout(r, ms))

function rpcError(code, message, data = {}) {
  const error = new Error(message)
  error.code = code
  error.data = data
  return error
}
const nowIso = () => new Date().toISOString()
const parseLevel = (t) => (t === 'warn' || t === 'error' || t === 'info' || t === 'debug' ? t : 'info')

function isPlainObject(value) {
  if (!value || typeof value !== 'object') return false
  const proto = Object.getPrototypeOf(value)
  return proto === Object.prototype || proto === null
}
/** 工具返回值必须能无损 JSON 序列化：undefined/NaN 会让宿主废掉整条调用。 */
function jsonSafe(value) {
  if (Array.isArray(value)) return value.map(jsonSafe)
  if (isPlainObject(value)) {
    const out = {}
    for (const [k, v] of Object.entries(value)) if (v !== undefined) out[k] = jsonSafe(v)
    return out
  }
  if (typeof value === 'number' && !Number.isFinite(value)) return null
  return value
}

// ------------------------------------------------------------------- file log
class FileLog {
  constructor(dir, runId, level = 'info') {
    this.dir = dir
    this.runId = runId
    this.level = level
    this.path = path.join(dir, 'plugin.jsonl')
    this.enabled = true
    try { mkdirSync(dir, { recursive: true }) } catch { this.enabled = false }
  }
  write(level, event, fields = {}) {
    if (!this.enabled) return
    if (level === 'debug' && this.level !== 'debug') return
    try {
      writeFileSync(this.path, JSON.stringify({ ts: nowIso(), level, event, runId: this.runId, ...fields }) + '\n', { flag: 'a' })
    } catch { this.enabled = false }
  }
  debug(e, f) { this.write('debug', e, f) }
  info(e, f) { this.write('info', e, f) }
  warn(e, f) { this.write('warn', e, f) }
  error(e, f) { this.write('error', e, f) }
}

// -------------------------------------------------------------- lease manager
class LeaseManager {
  constructor(service, config, log) {
    this.service = service
    this.config = config
    this.log = log
    this.exclusive = null
    this.shared = []
    this.waiters = []
    this.timer = setInterval(() => this.sweep(), config.lease.sweepMs)
    if (this.timer.unref) this.timer.unref()
  }
  now() { return Date.now() }
  summary() {
    const lease = this.exclusive || this.shared[0]
    if (!lease) return null
    return {
      mode: lease.mode,
      holder: lease.owner.label,
      purpose: lease.purpose,
      expiresInMs: Math.max(0, lease.expiresAt - this.now()),
    }
  }
  compatible(req) {
    if (req.mode === 'exclusive') return this.exclusive === null && this.shared.length === 0
    return this.exclusive === null
  }
  sameOwnerReentry(req) {
    if (this.exclusive && this.exclusive.owner.agentId === req.owner.agentId) return this.exclusive
    if (req.mode === 'shared') {
      const hit = this.shared.find(l => l.owner.agentId === req.owner.agentId)
      if (hit) return hit
    }
    return null
  }
  make(req) {
    const ttlMs = clamp(req.ttlMs || this.config.lease.defaults[req.purpose] || 10000, 500, this.config.lease.maxTtlMs)
    const lease = {
      token: crypto.randomBytes(16).toString('hex'),
      mode: req.mode, owner: req.owner, purpose: req.purpose,
      acquiredAt: this.now(), expiresAt: this.now() + ttlMs, ttlMs, refs: 1,
    }
    if (lease.mode === 'exclusive') this.exclusive = lease
    else this.shared.push(lease)
    return lease
  }
  acquire(req) {
    const reentry = this.sameOwnerReentry(req)
    if (reentry) { reentry.refs += 1; return Promise.resolve(reentry) }
    if (this.compatible(req)) return Promise.resolve(this.make(req))
    if (this.waiters.length >= this.config.lease.maxWaiters) {
      return Promise.reject(rpcError('GIMBAL_BUSY', 'gimbal is busy', { holder: this.summary() }))
    }
    const waitMs = req.waitMs != null ? req.waitMs
      : (req.mode === 'exclusive' ? this.config.lease.waitMs.exclusive : this.config.lease.waitMs.shared)
    return new Promise((resolve, reject) => {
      const waiter = { req, resolve, reject, timer: null }
      waiter.timer = setTimeout(() => {
        const i = this.waiters.indexOf(waiter)
        if (i >= 0) this.waiters.splice(i, 1)
        reject(rpcError('GIMBAL_BUSY', 'timed out waiting for the gimbal', { holder: this.summary(), waitedMs: waitMs }))
      }, waitMs)
      this.waiters.push(waiter)
      this.grant()
    })
  }
  grant() {
    if (!this.waiters.length) return
    this.waiters.sort((a, b) => (a.req.mode === b.req.mode ? 0 : a.req.mode === 'exclusive' ? -1 : 1))
    for (let i = 0; i < this.waiters.length;) {
      const w = this.waiters[i]
      if (!this.compatible(w.req)) { i += 1; continue }
      this.waiters.splice(i, 1)
      clearTimeout(w.timer)
      try { w.resolve(this.make(w.req)) } catch (e) { w.reject(e) }
    }
  }
  release(token) {
    let lease = this.exclusive && this.exclusive.token === token ? this.exclusive : null
    if (lease) {
      lease.refs -= 1
      if (lease.refs > 0) return false
      this.exclusive = null
    } else {
      const i = this.shared.findIndex(x => x.token === token)
      if (i < 0) return false
      const s = this.shared[i]
      s.refs -= 1
      if (s.refs > 0) return false
      this.shared.splice(i, 1)
      lease = s
    }
    this.log.info('lease.release', { lease: token.slice(0, 8), purpose: lease.purpose, heldMs: this.now() - lease.acquiredAt })
    this.grant()
    return true
  }
  sweep() {
    const expired = []
    if (this.exclusive && this.exclusive.expiresAt <= this.now()) { expired.push(this.exclusive); this.exclusive = null }
    this.shared = this.shared.filter((l) => {
      if (l.expiresAt <= this.now()) { expired.push(l); return false }
      return true
    })
    for (const l of expired) {
      this.log.warn('lease.expired', { lease: l.token.slice(0, 8), purpose: l.purpose })
      try { this.service.onLeaseExpired(l) } catch { /* best effort */ }
    }
    if (expired.length) this.grant()
  }
  revokeAll(reason) {
    const all = [this.exclusive, ...this.shared].filter(Boolean)
    this.exclusive = null
    this.shared = []
    for (const w of this.waiters) { clearTimeout(w.timer); w.reject(rpcError('GIMBAL_BUSY', `gimbal released: ${reason}`)) }
    this.waiters = []
    for (const l of all) this.log.info('lease.release', { lease: l.token.slice(0, 8), purpose: l.purpose, reason })
  }
  dispose() { clearInterval(this.timer); this.revokeAll('dispose') }
}

// ---------------------------------------------------------------- esp32 client
class EspClient {
  constructor(config, log) {
    this.config = config
    this.log = log
    this.baseUrl = String(config.baseUrl || DEFAULTS.baseUrl).replace(/\/+$/, '')
  }

  url(pathname, params) {
    const url = new URL(this.baseUrl + pathname)
    for (const [k, v] of Object.entries(params || {})) if (v != null) url.searchParams.set(k, String(v))
    return url
  }

  async request(pathname, params, timeoutMs = this.config.timeoutMs) {
    const url = this.url(pathname, params)
    let res
    try {
      res = await fetch(url, { signal: AbortSignal.timeout(timeoutMs) })
    } catch (error) {
      const code = error && error.name === 'TimeoutError' ? 'TIMEOUT' : 'DEVICE_OFFLINE'
      throw rpcError(code, `${pathname} failed: ${error && error.message || error}`)
    }
    const text = await res.text()
    if (!res.ok) {
      let body = null
      try { body = JSON.parse(text) } catch { /* not json */ }
      throw rpcError('DEVICE_ERROR', `${pathname} -> HTTP ${res.status}: ${text.slice(0, 200)}`,
        { status: res.status, err: body && body.err, msg: body && body.msg })
    }
    try { return JSON.parse(text) } catch {
      throw rpcError('BAD_RESPONSE', `${pathname} returned non-JSON: ${text.slice(0, 120)}`)
    }
  }

  async status() { return this.request('/status', null, 8000) }

  /** 等板端不再写 SD（下载前必须过这一关）。 */
  async waitIdle(timeoutMs = this.config.download.writeWaitMs) {
    const deadline = Date.now() + timeoutMs
    while (Date.now() < deadline) {
      const s = await this.status()
      if (!s.writing && s.state !== 'moving') return s
      await sleep(400)
    }
    throw rpcError('BUSY_WRITING', `board is still writing after ${timeoutMs} ms`)
  }

  async capture({ quality, permanent, name } = {}) {
    return this.request('/capture', { q: quality, save: permanent ? 1 : null, name: permanent ? name : null }, 60000)
  }

  // 两个轴一次请求（板端并行驱动两个通道）；speed/accel 不传就让板端用自己的上限
  async move({ pitch, yaw, speed, accel } = {}) {
    return this.request('/move', {
      pitch: pitch == null ? null : pitch,
      yaw: yaw == null ? null : yaw,
      speed: speed == null ? null : speed,
      accel: accel == null ? null : accel,
    }, 15000)
  }

  async goLevel() { return this.request('/golevel', null, 15000) }

  async record(seconds, quality, { permanent, name } = {}) {
    return this.request('/record', { seconds, q: quality, save: permanent ? 1 : null, name: permanent ? name : null }, 20000)
  }

  async audio(seconds, { permanent, name } = {}) {
    return this.request('/audio', { seconds, save: permanent ? 1 : null, name: permanent ? name : null }, 20000)
  }

  async scan({ permanent, name } = {}) {
    return this.request('/scan', { save: permanent ? 1 : null, name: permanent ? name : null }, 20000)
  }

  async transcode({ src, permanent, name } = {}) {
    return this.request('/transcode', { src, save: permanent ? 1 : null, name: permanent ? name : null }, 20000)
  }

  async sensor(preset) { return this.request('/sensor', preset ? { preset } : null, 20000) }

  async files() { return this.request('/files', null, 20000) }

  async deleteFile(p) { return this.request('/delete', { f: p }, 15000) }

  async stopAll() { return this.request('/stop', null, 10000) }

  /**
   * 分段 + 流式写盘下载。板端在写 SD 时会回 409 wait_for_write —— 这里等它写完再下。
   */
  async downloadToFile(remotePath, targetPath, { onProgress } = {}) {
    const chunk = Math.max(16384, Number(this.config.download.chunkBytes) || 262144)
    const deadline = Date.now() + (Number(this.config.download.totalTimeoutMs) || 900000)
    const waitDeadline = Date.now() + (Number(this.config.download.writeWaitMs) || 60000)
    const fd = openSync(targetPath, 'w')
    let start = 0
    try {
      for (;;) {
        if (Date.now() > deadline) throw rpcError('TIMEOUT', `download exceeded total budget at ${start} bytes`)
        let res
        try {
          res = await fetch(this.url('/download', { f: remotePath, start, len: chunk }), {
            signal: AbortSignal.timeout(this.config.download.idleTimeoutMs),
          })
        } catch (error) {
          const code = error && error.name === 'TimeoutError' ? 'TIMEOUT' : 'DEVICE_OFFLINE'
          throw rpcError(code, `download @${start} failed: ${error && error.message || error}`)
        }
        if (res.status === 409) {
          // 板端正在写卡：等它写完，不算失败
          if (Date.now() > waitDeadline) throw rpcError('BUSY_WRITING', `board kept writing for ${this.config.download.writeWaitMs} ms`)
          this.log.info('download.wait_for_write', { at: start })
          await sleep(600)
          continue
        }
        if (!res.ok) {
          const t = await res.text().catch(() => '')
          throw rpcError('DEVICE_ERROR', `/download -> HTTP ${res.status}: ${t.slice(0, 160)}`, { status: res.status })
        }
        const reader = res.body.getReader()
        let got = 0
        for (;;) {
          const { done, value } = await reader.read()
          if (done) break
          if (value && value.length) { writeSync(fd, value); got += value.length }
        }
        start += got
        if (onProgress) onProgress(start)
        if (got < chunk) break
      }
    } finally {
      closeSync(fd)
    }
    return start
  }
}

// ------------------------------------------------------------------- jpeg fix
let jpegLib
let jpegLibWarned = false
async function loadJpeg() {
  if (jpegLib !== undefined) return jpegLib
  try {
    const mod = await import('jpeg-js')
    jpegLib = mod.default || mod
  } catch (error) {
    jpegLib = null
    if (!jpegLibWarned) {
      jpegLibWarned = true
      console.warn(`[dsh-noema-see] jpeg-js 不可用，图像不做旋转: ${error && error.message}`)
    }
  }
  return jpegLib
}

function transposeRgba(img, degrees) {
  const w = img.width, h = img.height, src = img.data
  const out = new Uint8Array(w * h * 4)
  if (degrees === 180) {
    const last = w * h - 1
    for (let i = 0; i <= last; i += 1) {
      const si = i * 4, di = (last - i) * 4
      out[di] = src[si]; out[di + 1] = src[si + 1]; out[di + 2] = src[si + 2]; out[di + 3] = src[si + 3]
    }
    return { width: w, height: h, data: out }
  }
  for (let y = 0; y < h; y += 1) {
    for (let x = 0; x < w; x += 1) {
      const si = (y * w + x) * 4
      const dx = degrees === 90 ? (h - 1 - y) : y
      const dy = degrees === 90 ? x : (w - 1 - x)
      const di = (dy * h + dx) * 4
      out[di] = src[si]; out[di + 1] = src[si + 1]; out[di + 2] = src[si + 2]; out[di + 3] = src[si + 3]
    }
  }
  return { width: h, height: w, data: out }
}

async function rotateJpeg(buffer, degrees, quality) {
  const deg = ((Number(degrees) || 0) % 360 + 360) % 360
  if (deg === 0 || !buffer || !buffer.length) return { buffer, degrees: 0 }
  if (deg !== 90 && deg !== 180 && deg !== 270) return { buffer, degrees: 0, warning: `unsupported rotation ${deg}` }
  const jpeg = await loadJpeg()
  if (!jpeg) return { buffer, degrees: 0, warning: 'jpeg-js missing' }
  try {
    const img = jpeg.decode(buffer, { useTArray: true, formatAsRGBA: true })
    const rotated = transposeRgba(img, deg)
    const encoded = jpeg.encode(rotated, clamp(Number(quality) || 80, 30, 100))
    return { buffer: Buffer.from(encoded.data), degrees: deg }
  } catch (error) {
    return { buffer, degrees: 0, warning: `rotate failed: ${error && error.message}` }
  }
}

async function attachImage(ctx, buffer, mediaType = 'image/jpeg', imageName = 'see.jpg') {
  if (!buffer || !buffer.length) return null
  let attachments = null
  try {
    attachments = ctx && typeof ctx.get === 'function' ? ctx.get('attachments') : (ctx && ctx.attachments)
  } catch { /* optional */ }
  if (!attachments || typeof attachments.saveImage !== 'function') return null
  try {
    return await attachments.saveImage({ data: buffer, mediaType, name: imageName })
  } catch { return null }
}

// ------------------------------------------------------------------- service
class SeeService {
  constructor(ctx, config, log, runId) {
    this.ctx = ctx
    this.config = config
    this.log = log
    this.runId = runId
    this.client = new EspClient(config, log)
    this.leases = new LeaseManager(this, config, log)
    this.counters = { calls: 0, errors: 0, busy: 0, expired: 0 }
    this.lastError = null
    this.disposed = false
  }

  onLeaseExpired() {
    this.counters.expired += 1
    this.client.stopAll().catch(() => {})
  }

  async status() {
    const raw = await this.client.status()
    let wifi = null
    try { wifi = await this.client.request('/wifi/info', null, 8000) } catch { /* optional */ }
    return {
      service: this.disposed ? 'STOPPED' : 'READY',
      plugin: { name, version: PLUGIN_VERSION, runId: this.runId },
      board: {
        fw: raw.fw,
        state: raw.state,
        busy: raw.busy,
        writing: raw.writing,
        msg: raw.msg,
        progress: raw.progress,
        ip: raw.ip,
        rssi: raw.rssi,
        heap: raw.heap,
        uptimeMs: raw.uptime_ms,
      },
      pose: { pitch: raw.gimbal.pitch, yaw: raw.gimbal.yaw, moving: raw.gimbal.moving },
      limits: raw.limits,
      level: raw.level,
      preset: raw.preset,
      sensor: raw.sensor,
      hardware: raw.hw,
      batteryV: raw.battery_v,
      wifi,
      lease: this.leases.summary(),
      counters: { ...this.counters },
      lastError: this.lastError,
    }
  }

  async withLease(exec, request, fn) {
    const owner = {
      agentId: String(exec && exec.agent && exec.agent.id || 'unknown'),
      sessionId: String(exec && exec.agent && exec.agent.session && exec.agent.session.id || 'unknown'),
      label: String(exec && exec.agent && exec.agent.id || 'agent'),
      callId: String(exec && exec.callId || ''),
    }
    const lease = await this.leases.acquire({ ...request, owner })
    const abort = () => {
      if (request.mode === 'exclusive') this.client.stopAll().catch(() => {})
      this.leases.release(lease.token)
    }
    if (exec && exec.signal) exec.signal.addEventListener('abort', abort, { once: true })
    try {
      return await fn(lease)
    } finally {
      if (exec && exec.signal) exec.signal.removeEventListener('abort', abort)
      this.leases.release(lease.token)
    }
  }

  /** 等云台停稳（state 不再是 moving） */
  async waitSettled(timeoutMs = 25000, settleMs = 250) {
    const deadline = Date.now() + timeoutMs
    let last = null
    while (Date.now() < deadline) {
      last = await this.client.status()
      if (!last.gimbal.moving && last.state !== 'moving') {
        if (settleMs > 0) await sleep(settleMs)
        return last
      }
      await sleep(130)
    }
    throw rpcError('TIMEOUT', `gimbal did not settle within ${timeoutMs} ms`, { last })
  }

  dispose() {
    if (this.disposed) return
    this.disposed = true
    this.leases.dispose()
    this.log.info('plugin.dispose', { runId: this.runId })
  }
}

// ---------------------------------------------------------------------- tools
function ownerLogFields(exec) {
  return {
    callId: exec && exec.callId,
    agentId: exec && exec.agent && exec.agent.id,
    sessionId: exec && exec.agent && exec.agent.session && exec.agent.session.id,
  }
}

function makeTool(toolName, description, parameters, execute, opts = {}) {
  return {
    name: toolName,
    description,
    parameters,
    timeoutMs: opts.timeoutMs,
    output: {
      schema: {},
      render(_args, value) {
        const text = value && value.summary ? value.summary : `${toolName} done`
        const blocks = [{ type: 'text', text }]
        if (value && value.imageRef) blocks.push({ type: 'image', attachment: value.imageRef })
        return blocks
      },
    },
    // 边界兜底：一个 undefined/NaN 不该废掉整条调用
    execute: async (...args) => jsonSafe(await execute(...args)),
  }
}

const QUALITY_ENUM = ['high', 'normal', 'fast']

function registerTools(ctx, service) {
  const tools = []

  tools.push(makeTool(
    'see_status',
    '读取云台相机状态：固件、任务状态、当前 pitch/yaw、行程限位、当前画质预设、传感器预设、硬件自检、是否正在写 SD、WiFi、租约。不碰硬件。',
    { type: 'object', properties: {}, additionalProperties: false },
    async (_args, exec) => {
      const s = await service.status()
      const lines = [
        `plugin: ${s.plugin.name}/${s.plugin.version} (run ${s.plugin.runId}) · service=${s.service}`,
        `board: ${s.board.fw} state=${s.board.state}${s.board.busy ? ' [busy]' : ''} writing=${s.board.writing} msg=${s.board.msg}`,
        `pose: pitch ${s.pose.pitch}, yaw ${s.pose.yaw}${s.pose.moving ? ' [moving]' : ''} · limits pitch ${s.limits.pitch.join('..')} yaw ${s.limits.yaw.join('..')}`,
        `preset: quality=${s.preset} sensor=${s.sensor} · level pitch ${s.level.pitch} yaw ${s.level.yaw}${s.level.saved ? '' : ' (未保存)'}`,
        `hardware: cam=${s.hardware.cam} sd=${s.hardware.sd} mic=${s.hardware.mic} pca=${s.hardware.pca}`,
        `net: ${s.board.ip} rssi=${s.board.rssi} dBm${s.wifi ? ` ch=${s.wifi.channel} ${s.wifi.bw}` : ''}`,
        `lease: ${s.lease ? `${s.lease.holder} / ${s.lease.purpose} (${s.lease.expiresInMs} ms left)` : 'free'}`,
        `lastError: ${s.lastError ? `${s.lastError.code}: ${s.lastError.message}` : 'none'}`,
      ]
      service.log.debug('verb.end', { verb: 'status', ...ownerLogFields(exec) })
      return { summary: lines.join('\n'), status: s }
    },
    { timeoutMs: 20000 },
  ))

  tools.push(makeTool(
    'see_capture',
    '**唯一的取帧工具**：让板子拍一帧、写到 SD 卡，返回文件路径（不自动回传，要看图用 see_files(download=...)）。' +
    '默认写 /TMP/frame.jpg（固定文件名，每次覆盖，开机清空）；' +
    'permanent=true 时必须给 name，写到 /PERM/<name>.jpg 并在重启后保留。' +
    '板端每次都会"先删旧文件再写新文件"，所以下载到的必然是最后一次拍摄的结果，不存在旧帧问题。' +
    'quality 只有三档预设：high(1600×1200 最清晰) / normal(默认) / fast(640×480 最快)。' +
    LATENCY_NOTE,
    {
      type: 'object',
      properties: {
        quality: { type: 'string', enum: QUALITY_ENUM, description: '画质预设：high / normal / fast（默认 normal）。' },
        permanent: { type: 'boolean', description: 'true=存到 /PERM（永久，需同时给 name）；默认 false=写 /TMP（临时，开机清空）。' },
        name: { type: 'string', description: 'permanent=true 时必填，文件名（不含扩展名，不要带 /）。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'capture', mode: 'exclusive', ttlMs: 30000 }, async () => {
        const quality = QUALITY_ENUM.includes(args.quality) ? args.quality : service.config.capture.quality
        if (args.permanent && !args.name) throw rpcError('BAD_ARGS', 'permanent=true 时必须给 name')
        const res = await service.client.capture({ quality, permanent: args.permanent === true, name: args.name })
        const summary = [
          `captured: ${res.file} (${(res.bytes / 1024).toFixed(0)} KB, quality=${res.preset})`,
          `pose: pitch ${res.pitch}, yaw ${res.yaw}`,
          `取回：see_files(download="${res.file}")`,
        ].join('\n')
        service.log.info('verb.end', { verb: 'capture', ...ownerLogFields(exec), file: res.file, bytes: res.bytes, quality: res.preset })
        return {
          summary, file: res.file, bytes: res.bytes, quality: res.preset,
          pose: { pitch: res.pitch, yaw: res.yaw },
        }
      })
    },
    { timeoutMs: 90000 },
  ))

  tools.push(makeTool(
    'see_look',
    '把云台转到指定角度或相对增量，等到停稳再返回。pitch 越大越抬头（10..170），yaw 越大越向左（25..155）。' +
    '板端一次只动一个轴，这里给两个就分两次走。' +
    '注意：没有编码器，返回值是指令角；死区约 2–3°，只改 1–2° 可能不动。要确认看到什么就 see_capture + see_files。',
    {
      type: 'object',
      properties: {
        pitch: { type: 'number', description: '绝对俯仰角 10..170。' },
        yaw: { type: 'number', description: '绝对水平角 25..155。' },
        relative: {
          type: 'object',
          properties: { dpitch: { type: 'number' }, dyaw: { type: 'number' } },
          additionalProperties: false,
          description: '相对增量；与绝对角度互斥。',
        },
        speed: {
          type: 'object',
          properties: { vmax: { type: 'number' }, amax: { type: 'number' } },
          additionalProperties: false,
        },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      const hasAbs = args.pitch != null || args.yaw != null
      if (hasAbs && args.relative) throw rpcError('BAD_ARGS', 'absolute 与 relative 只能二选一')
      if (!hasAbs && !args.relative) throw rpcError('BAD_ARGS', '需要 pitch/yaw 或 relative')
      const st = await service.client.status()
      const cur = { pitch: st.gimbal.pitch, yaw: st.gimbal.yaw }
      let want = { ...cur }
      if (args.relative) {
        want.pitch = cur.pitch + Number(args.relative.dpitch || 0)
        want.yaw = cur.yaw + Number(args.relative.dyaw || 0)
      }
      if (args.pitch != null) want.pitch = Number(args.pitch)
      if (args.yaw != null) want.yaw = Number(args.yaw)
      const lim = service.config.limits
      const target = {
        pitch: clamp(want.pitch, lim.pitch[0], lim.pitch[1]),
        yaw: clamp(want.yaw, lim.yaw[0], lim.yaw[1]),
      }
      const vmax = Number(args.speed && args.speed.vmax || service.config.motion.vmax)
      const amax = Number(args.speed && args.speed.amax || service.config.motion.amax)

      return service.withLease(exec, { purpose: 'look', mode: 'exclusive', ttlMs: 30000 }, async () => {
        const t0 = Date.now()
        const steps = []
        const dp = Math.abs(target.pitch - cur.pitch)
        const dy = Math.abs(target.yaw - cur.yaw)
        if (dp >= 0.5 || dy >= 0.5) {
          // 一次请求把两个轴同时给过去：两个舵机是独立通道，并行走只花 max(轴向时间)
          await service.client.move({
            pitch: dp >= 0.5 ? target.pitch : null,
            yaw: dy >= 0.5 ? target.yaw : null,
            speed: args.speed ? vmax : null,
            accel: args.speed ? amax : null,
          })
          await service.waitSettled(25000)
          if (dp >= 0.5) steps.push(`pitch -> ${target.pitch}`)
          if (dy >= 0.5) steps.push(`yaw -> ${target.yaw}`)
        }
        const after = await service.client.status()
        const pose = { pitch: after.gimbal.pitch, yaw: after.gimbal.yaw }
        const durationMs = Date.now() - t0
        const residual = {
          pitch: Number((pose.pitch - target.pitch).toFixed(1)),
          yaw: Number((pose.yaw - target.yaw).toFixed(1)),
        }
        const summary = [
          `moved to pitch ${pose.pitch}, yaw ${pose.yaw} in ${durationMs} ms${steps.length ? ` (${steps.join(', ')})` : '（无需移动）'}`,
          `residual vs target: dpitch=${residual.pitch} dyaw=${residual.yaw}` +
            (Math.abs(residual.pitch) > 3 || Math.abs(residual.yaw) > 3 ? '  ⚠ 偏差超过 3°' : ''),
          '（无编码器：这些是指令角，要确认画面就得 see_capture 再 see_files 看一眼）',
        ].join('\n')
        service.log.info('verb.end', { verb: 'look', ...ownerLogFields(exec), pose, residual, durationMs })
        return { summary, pose, residual, from: cur, durationMs }
      })
    },
    { timeoutMs: 90000 },
  ))

  tools.push(makeTool(
    'see_files',
    '列出板子 SD 卡上两个目录：/TMP（固定文件名的临时素材，开机清空）与 /PERM（永久素材）。' +
    '**这是唯一把数据取回本机的方式**：给 download="/TMP/frame.jpg" 才会下载（.jpg 会顺带附上图片）。' +
    '板端正在写 SD 时下载会被拒（409 wait_for_write），本工具会自动等它写完再下。' +
    LATENCY_NOTE,
    {
      type: 'object',
      properties: {
        download: { type: 'string', description: '要下载的板端路径，例如 /TMP/frame.jpg 或 /PERM/demo.jpg。' },
        target: { type: 'string', description: '保存到本机的路径；省略则存到 mediaDir。' },
        limit: { type: 'number', description: '列表最多显示多少条，默认 40。' },
        attach: { type: 'boolean', description: '下载的是 jpg 时是否附上图片（默认 true）。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'files', mode: 'shared', ttlMs: 60000 }, async () => {
        const listing = await service.client.files()
        const files = Array.isArray(listing.files) ? listing.files : []
        const limit = clamp(Number(args.limit || 40), 1, 200)
        const lines = [
          `sd: ${files.length} 个文件 · 板端${listing.writing ? '正在写 SD' : '空闲'}`,
        ]
        const tmp = files.filter(f => f.name.startsWith('/TMP/'))
        const perm = files.filter(f => f.name.startsWith('/PERM/'))
        if (tmp.length) {
          lines.push('/TMP（临时，开机清空）：')
          for (const f of tmp.slice(0, limit)) lines.push(`  ${String(f.name).padEnd(20)} ${(Number(f.size) / 1024).toFixed(0).padStart(7)} KB`)
        } else lines.push('/TMP：空')
        if (perm.length) {
          lines.push('/PERM（永久）：')
          for (const f of perm.slice(0, limit)) lines.push(`  ${String(f.name).padEnd(20)} ${(Number(f.size) / 1024).toFixed(0).padStart(7)} KB`)
        } else lines.push('/PERM：空')

        let savedPath = null
        let savedBytes = 0
        let imageRef = null
        if (args.download) {
          const remote = String(args.download)
          const base = path.basename(remote)
          const dir = service.config.mediaDir || path.join(os.homedir(), 'Downloads')
          mkdirSync(dir, { recursive: true })
          savedPath = args.target ? String(args.target) : path.join(dir, base)
          const t0 = Date.now()
          savedBytes = await service.client.downloadToFile(remote, savedPath)
          lines.push(`downloaded: ${remote} -> ${savedPath} (${(savedBytes / 1024).toFixed(0)} KB, ${Date.now() - t0} ms)`)
          if (/\.jpe?g$/i.test(base) && args.attach !== false) {
            const raw = readFileSync(savedPath)
            const cfg = service.config.image
            const rot = await rotateJpeg(raw, cfg.rotation, cfg.quality)
            if (rot.warning) service.log.warn('image.rotate.warning', { warning: rot.warning })
            imageRef = await attachImage(ctx, rot.buffer, 'image/jpeg', base)
            lines.push(`image: rotated ${rot.degrees}°${imageRef ? ', attached' : ''}`)
          }
          service.log.info('verb.end', { verb: 'files', ...ownerLogFields(exec), remote, savedBytes })
        }
        return { summary: lines.join('\n'), files, listing, savedPath, savedBytes, imageRef }
      })
    },
    { timeoutMs: 900000 },
  ))

  tools.push(makeTool(
    'see_scan',
    '让板子扫 3×3 九宫格（4 个极限角 + 4 个居中极限角 + 1 张摆正视角），共 9 张，' +
    '文件名写死为 /TMP/scan1.jpg … /TMP/scan9.jpg（scan5 是摆正视角）。扫完自动回平视。' +
    'permanent=true 时必须给 name，9 张会存成 /PERM/<name>_1.jpg … _9.jpg。' +
    '结果用 see_files(download=...) 逐张取回。整轮约 20 s，期间板子不接受取帧/运动请求。' +
    LATENCY_NOTE,
    {
      type: 'object',
      properties: {
        permanent: { type: 'boolean', description: 'true=存到 /PERM（需同时给 name）。' },
        name: { type: 'string', description: 'permanent=true 时必填，作为 9 张图的文件名前缀。' },
        shots: { type: 'number', description: '固定 9 格；留空即可（保留此参数仅用于将来扩展）。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'scan', mode: 'exclusive', ttlMs: 120000 }, async () => {
        if (args.permanent && !args.name) throw rpcError('BAD_ARGS', 'permanent=true 时必须给 name')
        const res = await service.client.scan({ permanent: args.permanent === true, name: args.name })
        const deadline = Date.now() + 180000
        for (;;) {
          const s = await service.client.status()
          if (s.state !== 'scanning') break
          if (Date.now() > deadline) throw rpcError('TIMEOUT', 'scan did not finish in 3 min')
          await sleep(400)
        }
        const after = await service.client.status()
        const dir = res.dir || '/TMP'
        const names = res.dir === '/PERM'
          ? Array.from({ length: 9 }, (_, i) => `/PERM/${args.name}_${i + 1}.jpg`)
          : Array.from({ length: 9 }, (_, i) => `/TMP/scan${i + 1}.jpg`)
        const summary = [
          `scan done: ${res.shots} shots -> ${dir} (${after.state})`,
          `pose: pitch ${after.gimbal.pitch}, yaw ${after.gimbal.yaw}（已回平视）`,
          `files: ${names.join(' ')}`,
          `取回：see_files(download="${names[0]}")`,
        ].join('\n')
        service.log.info('verb.end', { verb: 'scan', ...ownerLogFields(exec), dir, shots: res.shots })
        return { summary, dir, files: names, pose: { pitch: after.gimbal.pitch, yaw: after.gimbal.yaw } }
      })
    },
    { timeoutMs: 300000 },
  ))

  tools.push(makeTool(
    'see_record',
    '录一段带声音的视频到 SD（板端 MJPEG 素材：MJV + MJA 音轨）。默认写 /TMP/video.mjv + /TMP/video.mja（覆盖写）；' +
    'permanent=true 时必须给 name，写 /PERM/<name>.mjv + .mja 并在重启后保留。**不自动回传**，要用 see_files 下载（材料很大，注意延迟）。' +
    LATENCY_NOTE,
    {
      type: 'object',
      properties: {
        seconds: { type: 'number', description: '录制秒数，默认 10，最大 600。' },
        quality: { type: 'string', enum: QUALITY_ENUM, description: '画质预设，默认 normal。' },
        permanent: { type: 'boolean', description: 'true=存到 /PERM（需同时给 name）。' },
        name: { type: 'string', description: 'permanent=true 时必填。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'record', mode: 'exclusive', ttlMs: 30000 }, async () => {
        if (args.permanent && !args.name) throw rpcError('BAD_ARGS', 'permanent=true 时必须给 name')
        const seconds = clamp(Number(args.seconds || 10), 1, 600)
        const quality = QUALITY_ENUM.includes(args.quality) ? args.quality : 'normal'
        const res = await service.client.record(seconds, quality, { permanent: args.permanent === true, name: args.name })
        const deadline = Date.now() + (seconds + 60) * 1000
        let st = res.status
        for (;;) {
          await sleep(1000)
          st = await service.client.status()
          if (st.state !== 'recording') break
          if (Date.now() > deadline) { await service.client.stopAll().catch(() => {}); break }
        }
        const summary = [
          `record: ${res.file} (+ ${res.audio}) ${seconds}s q=${quality} -> state=${st.state} frames=${st.frames} bytes=${st.bytes}`,
          `取回：see_files(download="${res.file}")（${(st.bytes / 1048576).toFixed(1)} MB，在 ~55 KB/s 下约 ${Math.round(st.bytes / 56320)} s）`,
        ].join('\n')
        service.log.info('verb.end', { verb: 'record', ...ownerLogFields(exec), file: res.file, seconds, frames: st.frames })
        return { summary, file: res.file, audio: res.audio, frames: st.frames, bytes: st.bytes }
      })
    },
    { timeoutMs: 700000 },
  ))

  tools.push(makeTool(
    'see_transcode',
    '在板子上把 .mjv(+.mja) **无损重打包**成 AVI（MJPEG + PCM），写到 SD，可直接用播放器打开。' +
    '默认 src=/TMP/video.mjv，输出 /TMP/video.avi（固定名覆盖写）；permanent=true 时给 name，输出 /PERM/<name>.avi。' +
    '转码期间板子 state=transcoding、writing=true，其它读写任务会被挡；' +
    '实测 4.4 MB 录像约 5 s。**不自动回传**，转完用 see_files 下载。',
    {
      type: 'object',
      properties: {
        src: { type: 'string', description: '源文件，默认 /TMP/video.mjv。' },
        permanent: { type: 'boolean', description: 'true=输出到 /PERM（需同时给 name）。' },
        name: { type: 'string', description: 'permanent=true 时必填（不含扩展名）。' },
        wait: { type: 'boolean', description: '是否等到转码结束再返回（默认 true）。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'record', mode: 'exclusive', ttlMs: 60000 }, async () => {
        if (args.permanent && !args.name) throw rpcError('BAD_ARGS', 'permanent=true 时必须给 name')
        const res = await service.client.transcode({ src: args.src, permanent: args.permanent === true, name: args.name })
        let st = res.status
        if (args.wait !== false) {
          const deadline = Date.now() + 300000
          for (;;) {
            if (st.state !== 'transcoding') break
            if (Date.now() > deadline) throw rpcError('TIMEOUT', 'transcode did not finish in 5 min')
            await sleep(400)
            st = await service.client.status()
          }
        }
        const fl = await service.client.files().catch(() => ({ files: [] }))
        const f = (fl.files || []).find(x => x.name === res.out) || null
        const summary = [
          `transcode: ${res.src} -> ${res.out}  state=${st.state}${st.state === 'transcoding' ? ' (还在跑)' : ''}`,
          f ? ` ${(f.size / 1024).toFixed(0)} KB · 取回：see_files(download="${res.out}")` : ' 完成后用 see_files 查大小',
          '（板端只做重打包，不改像素：AVI 里的帧与 .mjv 逐字节相同）',
        ].join('\n')
        service.log.info('verb.end', { verb: 'transcode', ...ownerLogFields(exec), src: res.src, out: res.out, bytes: f && f.size })
        return { summary, src: res.src, out: res.out, bytes: f ? f.size : null }
      })
    },
    { timeoutMs: 360000 },
  ))

  tools.push(makeTool(
    'see_audio',
    '单独录一段声音到 SD（/TMP/audio.wav，固定名覆盖写），不带视频。' +
    'permanent=true 时必须给 name，写 /PERM/<name>.wav 并在重启后保留。**不自动回传**，用 see_files 下载。' +
    LATENCY_NOTE,
    {
      type: 'object',
      properties: {
        seconds: { type: 'number', description: '录音秒数，默认 10，最大 600。' },
        permanent: { type: 'boolean', description: 'true=存到 /PERM（需同时给 name）。' },
        name: { type: 'string', description: 'permanent=true 时必填。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      return service.withLease(exec, { purpose: 'record', mode: 'exclusive', ttlMs: 30000 }, async () => {
        if (args.permanent && !args.name) throw rpcError('BAD_ARGS', 'permanent=true 时必须给 name')
        const seconds = clamp(Number(args.seconds || 10), 1, 600)
        const res = await service.client.audio(seconds, { permanent: args.permanent === true, name: args.name })
        const deadline = Date.now() + (seconds + 60) * 1000
        let st = res.status
        for (;;) {
          await sleep(500)
          st = await service.client.status()
          if (st.state !== 'recording_audio') break
          if (Date.now() > deadline) { await service.client.stopAll().catch(() => {}); break }
        }
        const summary = [
          `audio: ${res.file} ${seconds}s -> state=${st.state} bytes=${st.bytes}`,
          `取回：see_files(download="${res.file}")`,
        ].join('\n')
        service.log.info('verb.end', { verb: 'audio', ...ownerLogFields(exec), file: res.file, bytes: st.bytes })
        return { summary, file: res.file, bytes: st.bytes, seconds }
      })
    },
    { timeoutMs: 700000 },
  ))
  tools.push(makeTool(
    'see_sensor',
    '切换相机传感器预设（只有两档，写死）：auto（默认）与 lowlight（增益上限 128x、AE 偏亮、开去噪）。' +
    '不带参数就只读取当前值。想更亮只能补光——提增益会把噪声一起放大。',
    {
      type: 'object',
      properties: {
        preset: { type: 'string', enum: ['auto', 'lowlight'], description: '传感器预设。' },
      },
      additionalProperties: false,
    },
    async (args, exec) => {
      const res = await service.client.sensor(args.preset)
      service.log.info('verb.end', { verb: 'sensor', ...ownerLogFields(exec), sensor: res.sensor })
      return { summary: `sensor preset: ${res.sensor}`, sensor: res.sensor }
    },
    { timeoutMs: 40000 },
  ))

  tools.push(makeTool(
    'see_stop',
    '停止当前任务（录像/录音/扫描收尾落盘，运动中止）。任何时候都能安全调用。',
    { type: 'object', properties: {}, additionalProperties: false },
    async (_args, exec) => {
      service.leases.revokeAll('stop')
      const res = await service.client.stopAll().catch(() => null)
      service.log.warn('verb.stop', { ...ownerLogFields(exec) })
      return {
        summary: `stopped (state=${res && res.status ? res.status.state : 'unknown'})`,
        stopped: Boolean(res),
      }
    },
    { timeoutMs: 20000 },
  ))

  for (const tool of tools) ctx.tools.register({ ...tool, isConcurrencySafe: () => false })
  return tools.map(t => t.name)
}

// ---------------------------------------------------------------- config/apply
function resolveConfig(input = {}) {
  const dshHome = process.env.DSH_HOME || path.join(os.homedir(), '.dsh')
  const lease = input.lease || {}
  return {
    ...DEFAULTS,
    ...input,
    baseUrl: String(input.baseUrl || DEFAULTS.baseUrl).replace(/\/+$/, ''),
    limits: {
      pitch: (input.limits && input.limits.pitch) || DEFAULTS.limits.pitch,
      yaw: (input.limits && input.limits.yaw) || DEFAULTS.limits.yaw,
    },
    motion: { ...DEFAULTS.motion, ...(input.motion || {}) },
    capture: { ...DEFAULTS.capture, ...(input.capture || {}) },
    download: { ...DEFAULTS.download, ...(input.download || {}) },
    image: { ...DEFAULTS.image, ...(input.image || {}) },
    logDir: input.logDir || path.join(dshHome, 'logs', 'dsh-noema-see'),
    logLevel: parseLevel(input.logLevel || DEFAULTS.logLevel),
    lease: {
      ...DEFAULTS.lease,
      ...lease,
      waitMs: { ...DEFAULTS.lease.waitMs, ...(lease.waitMs || {}) },
      defaults: { ...DEFAULTS.lease.defaults, ...(lease.defaults || {}) },
    },
  }
}


export function apply(ctx, config = {}) {
  const resolved = resolveConfig(config)
  const runId = crypto.randomBytes(4).toString('hex')
  const log = new FileLog(resolved.logDir, runId, resolved.logLevel)
  const service = new SeeService(ctx, resolved, log, runId)

  ctx.provide('see', service)
  if (typeof ctx.effect === 'function') ctx.effect(() => () => service.dispose(), 'dsh-noema-see.lifecycle')

  const registered = registerTools(ctx, service)
  log.info('plugin.apply', { runId, pid: process.pid, baseUrl: resolved.baseUrl, tools: registered })

  service.client.status()
    .then(s => log.info('board.probe.ok', { fw: s.fw, state: s.state, ip: s.ip, rssi: s.rssi }))
    .catch((error) => {
      service.lastError = { code: error.code || 'PROBE_FAILED', message: error.message, at: nowIso() }
      log.warn('board.probe.failed', { code: error.code, message: error.message })
    })

  return service
}

export { EspClient, LeaseManager, SeeService, resolveConfig, rotateJpeg }
