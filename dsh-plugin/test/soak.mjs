#!/usr/bin/env node
/**
 * soak.mjs -- 长时间压力测试（gimbal-api 2.0 / 插件 3.0.0）
 *
 * 核心不变量（新架构的立身之本）：
 *   1. /TMP 下永远只有那套固定文件名，没有第 10 个文件冒出来
 *   2. 每次 capture 报的 bytes 与随后 download 拿到的字节数**完全相等**
 *      （这就是"先删后写"的证明：读到的就是刚写的那一份）
 *   3. uptime_ms 单调不回落（板子没重启）
 *   4. heap 不持续下滑、延迟不持续变差
 *
 *   node test/soak.mjs --minutes 12 --hz 1
 *   node test/soak.mjs --minutes 12 --profile mixed     # 混入 look/scan/record/sensor
 */

import { EspClient, apply } from '../index.mjs'
import path from 'node:path'
import { readFileSync, mkdirSync } from 'node:fs'

const argv = process.argv.slice(2)
const arg = (k, d) => {
  const i = argv.indexOf(k)
  return i >= 0 && argv[i + 1] ? argv[i + 1] : d
}
const MINUTES = Number(arg('--minutes', 12))
const HZ = Number(arg('--hz', 1))
const PROFILE = String(arg('--profile', 'mixed'))
const BASE = String(arg('--base', 'http://192.168.1.201'))
const OUT = path.resolve('../../_local/soak')
mkdirSync(OUT, { recursive: true })

const tools = []
const ctx = {
  provide() {}, effect() {},
  get: (k) => (k === 'attachments' ? { async saveImage({ data, mediaType, name }) { return { mediaType, bytes: data.length, name } } } : null),
  tools: { register(d) { tools.push(d) } },
}
const service = apply(ctx, {
  baseUrl: BASE,
  logDir: '../../_local/soak/logs',
  logLevel: 'error',
  mediaDir: '../../_local/soak/media',
})
const client = new EspClient(service.config, service.log)
const call = (name, args, id) => tools.find(t => t.name === name).execute(args || {}, {
  callId: id || `${name}-${Date.now()}`, signal: new AbortController().signal, agent: { id: 'soak' },
})
const sleep = (ms) => new Promise(r => setTimeout(r, ms))
const q = (arr, p) => (arr.length ? arr.slice().sort((a, b) => a - b)[Math.min(arr.length - 1, Math.floor(arr.length * p))] : 0)

const stats = {
  iterations: 0, captures: 0, downloads: 0, records: 0, scans: 0, looks: 0, sensors: 0,
  failures: [], byteMismatch: [], extraFiles: [], reboots: [], heapDrops: [],
  capMs: [], dlMs: [], posBytes: [], heap: [], uptimes: [],
}
let stop = false
process.on('SIGINT', () => { stop = true })

const ALLOWED_TMP = new Set([
  '/TMP/frame.jpg', '/TMP/video.mjv', '/TMP/video.mja', '/TMP/audio.wav',
  ...Array.from({ length: 9 }, (_, i) => `/TMP/scan${i + 1}.jpg`),
])

async function checkInvariants(tag) {
  const fl = await client.files()
  const tmp = (fl.files || []).filter(f => f.name.startsWith('/TMP/'))
  for (const f of tmp) if (!ALLOWED_TMP.has(f.name)) stats.extraFiles.push(`${tag}:${f.name}`)
  return tmp
}

async function cycle(i) {
  stats.iterations++
  // 1) 取帧 + 取回，验证 bytes 完全一致
  const t0 = Date.now()
  const cap = await call('see_capture', { quality: 'fast' }, `cap${i}`)
  stats.capMs.push(Date.now() - t0)
  stats.captures++
  stats.posBytes.push(cap.bytes)

  const t1 = Date.now()
  const dl = await call('see_files', { download: cap.file, attach: false }, `dl${i}`)
  stats.dlMs.push(Date.now() - t1)
  stats.downloads++
  if (dl.savedBytes !== cap.bytes) {
    stats.byteMismatch.push(`${i}: captured ${cap.bytes} but downloaded ${dl.savedBytes}`)
  }
  const onDisk = readFileSync(dl.savedPath).length
  if (onDisk !== cap.bytes) stats.byteMismatch.push(`${i}: local file ${onDisk} != ${cap.bytes}`)

  // 2) 混合作业
  if (PROFILE === 'mixed') {
    if (i % 4 === 0) {
      const st = await client.status()
      const tgt = st.gimbal.pitch > 90 ? 40 : 130
      await call('see_look', { pitch: tgt }, `look${i}`)
      stats.looks++
    }
    if (i % 6 === 0) {
      await call('see_sensor', { preset: i % 12 === 0 ? 'lowlight' : 'auto' }, `sen${i}`)
      stats.sensors++
    }
    if (i % 9 === 0) {
      const rec = await call('see_record', { seconds: 2, quality: 'fast' }, `rec${i}`)
      stats.records++
      const deadline = Date.now() + 60000
      for (;;) {
        const s = await client.status()
        if (s.state !== 'recording') break
        if (Date.now() > deadline) break
        await sleep(400)
      }
      if (rec.file !== '/TMP/video.mjv') stats.failures.push(`${i}: unexpected record path ${rec.file}`)
    }
    if (i % 12 === 0) {
      await call('see_scan', {}, `scan${i}`)
      stats.scans++
    }
  }

  // 3) 状态采样
  const s = await client.status()
  stats.heap.push(s.heap)
  stats.uptimes.push(s.uptime_ms)
  const tmp = await checkInvariants(`i${i}`)
  if (i % 5 === 0) {
    process.stdout.write(`  #${String(i).padStart(4)} pose=${s.gimbal.pitch}/${s.gimbal.yaw} ` +
      `heap=${s.heap} tmp=${tmp.length} uptime=${Math.round(s.uptime_ms / 1000)}s\n`)
  }
}

const started = Date.now()
const budgetMs = MINUTES * 60000
let i = 0
console.log(`\n=== soak @ ${BASE} · ${MINUTES} min · ${HZ} Hz · profile=${PROFILE} ===\n`)
try {
  const first = await client.status()
  stats.uptimes.push(first.uptime_ms)
  while (!stop && Date.now() - started < budgetMs) {
    const t = Date.now()
    try { await cycle(++i) } catch (e) { stats.failures.push(`#${i} ${e.code || ''} ${e.message}`) }
    const spent = Date.now() - t
    const wait = Math.max(0, Math.round(1000 / HZ) - spent)
    if (wait) await sleep(wait)
  }
} finally {
  // 收尾：回平视
  try { await call('see_look', { pitch: 31, yaw: 101.2 }, 'home') } catch { /* ignore */ }
}

// ---- 判定 ----
const reboots = []
for (let k = 1; k < stats.uptimes.length; k++) {
  if (stats.uptimes[k] + 500 < stats.uptimes[k - 1]) reboots.push(`${stats.uptimes[k - 1]} -> ${stats.uptimes[k]}`)
}
const heapFirst = stats.heap[0] ?? 0
const heapLast = stats.heap[stats.heap.length - 1] ?? 0
const heapMin = stats.heap.length ? Math.min(...stats.heap) : 0
const results = []
const check = (name, ok, detail) => results.push({ name, ok, detail })

check('零失败调用', stats.failures.length === 0, `${stats.failures.length} 次失败${stats.failures.length ? '：' + stats.failures.slice(0, 3).join(' | ') : ''}`)
check('capture/download 字节完全一致', stats.byteMismatch.length === 0,
  `${stats.byteMismatch.length} 次不一致${stats.byteMismatch.length ? '：' + stats.byteMismatch.slice(0, 3).join(' | ') : ''}`)
check('/TMP 只有固定文件名', stats.extraFiles.length === 0,
  `${stats.extraFiles.length} 次越界${stats.extraFiles.length ? '：' + stats.extraFiles.slice(0, 3).join(' | ') : ''}`)
check('板子没重启（uptime 单调）', reboots.length === 0, reboots.length ? reboots.join(' | ') : '未回落')
check('板端 heap 没有持续下滑', heapLast > heapMin + 20000 || heapLast > 180000,
  `${heapFirst} -> ${heapLast} (min ${heapMin})`)
check('取帧延迟没有退化',
  stats.capMs.length < 8 || q(stats.capMs, 0.9) < 4000,
  `p50=${q(stats.capMs, 0.5)} ms p90=${q(stats.capMs, 0.9)} ms max=${Math.max(0, ...stats.capMs)} ms`)
check('下载延迟没有退化',
  stats.dlMs.length < 8 || q(stats.dlMs, 0.9) < 6000,
  `p50=${q(stats.dlMs, 0.5)} ms p90=${q(stats.dlMs, 0.9)} ms`)
// 体积会随画面变（soak 会转云台），所以只校验"落在 fast 档的合理区间"；
// "读到的就是刚写的那份"由上面的 capture/download 字节一致那条负责。
const sizes = stats.posBytes
check('取帧体积在 fast 档合理区间',
  sizes.every(b => b > 2000 && b < 250000),
  `${Math.min(...sizes)}~${Math.max(...sizes)} bytes`)

console.log('\n=== 结果 ===')
for (const r of results) {
  const mark = r.ok ? '\x1b[32mPASS\x1b[0m' : '\x1b[31mFAIL\x1b[0m'
  console.log(`${mark} ${r.name}  (${r.detail})`)
}
console.log(`\n统计: ${stats.iterations} 轮 · capture ${stats.captures} · download ${stats.downloads} · ` +
  `record ${stats.records} · scan ${stats.scans} · look ${stats.looks} · sensor ${stats.sensors}`)
console.log(`耗时 ${((Date.now() - started) / 60000).toFixed(1)} min`)
const failed = results.filter(r => !r.ok)
console.log(`\n=== ${results.length - failed.length}/${results.length} 通过 ===`)
service.dispose()
process.exit(failed.length ? 1 : 0)
