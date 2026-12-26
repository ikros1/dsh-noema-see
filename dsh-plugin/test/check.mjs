#!/usr/bin/env node
/**
 * check.mjs -- 10 个工具的全量功能检查（走 apply() + tool.execute()，和宿主同一条路径）。
 *
 *   node test/check.mjs                 # 全测（会动云台、会拍照/录像/扫描）
 *   node test/check.mjs --readonly      # 只读（status / files / sensor 读取）
 *   node test/check.mjs --base http://192.168.1.201
 *
 * 一律以工具为单位验证：取帧只有 see_capture，取回只有 see_files(download=...)。
 */

import { readFileSync } from 'node:fs'
import path from 'node:path'
import { EspClient, apply } from '../index.mjs'

const argv = process.argv.slice(2)
const READONLY = argv.includes('--readonly')
const BASE = (() => {
  const i = argv.indexOf('--base')
  return i >= 0 ? argv[i + 1] : (process.env.SEE_BASE || 'http://192.168.1.201')
})()

const results = []
function report(id, title, ok, detail) {
  results.push({ id, title, ok })
  const mark = ok ? '\x1b[32mPASS\x1b[0m' : '\x1b[31mFAIL\x1b[0m'
  console.log(`${mark} ${id.padEnd(4)} ${title}${detail ? `\n          ${detail}` : ''}`)
}

const tools = []
const ctx = {
  provide() {},
  effect() {},
  get: (k) => (k === 'attachments'
    ? { async saveImage({ data, mediaType, name }) { return { mediaType, bytes: data.length, name } } }
    : null),
  tools: { register(d) { tools.push(d) } },
}
const config = {
  baseUrl: BASE,
  logDir: 'C:/Users/ikaros/.dsh/logs/dsh-noema-see-check',
  logLevel: 'warn',
  mediaDir: 'C:/Users/ikaros/Desktop/dsh-noema/_local/captures',
}
const service = apply(ctx, config)
const client = new EspClient(service.config, service.log)
const tool = (n) => {
  const t = tools.find(x => x.name === n)
  if (!t) throw new Error(`tool not registered: ${n}`)
  return t
}
const call = (name, args, id) => tool(name).execute(args || {}, {
  callId: id || `${name}-1`,
  signal: new AbortController().signal,
  agent: { id: 'check' },
})
const sleep = (ms) => new Promise(r => setTimeout(r, ms))

async function waitJobDone(timeoutMs = 180000) {
  const deadline = Date.now() + timeoutMs
  for (;;) {
    const s = await client.status()
    if (!s.writing && s.state !== 'moving' && s.state !== 'scanning') return s
    if (Date.now() > deadline) return s
    await sleep(800)
  }
}

console.log(`\n=== 10 工具功能检查 @ ${BASE} ===\n`)

// 1) see_status
try {
  const st = await call('see_status', {}, 'st')
  const s = st.status
  report('status', 'see_status 给出固件/姿态/限位/预设/硬件/写卡状态',
    Boolean(s.board.fw && s.pose && s.limits && s.hardware),
    `fw=${s.board.fw} state=${s.board.state} pose=${s.pose.pitch}/${s.pose.yaw} ` +
    `limits pitch=${s.limits.pitch.join('..')} yaw=${s.limits.yaw.join('..')} ` +
    `preset=${s.preset} sensor=${s.sensor} writing=${s.board.writing} hw=${JSON.stringify(s.hardware)}`)
} catch (e) { report('status', 'see_status', false, e.message) }

// 2) see_files（列表）
try {
  const fl = await call('see_files', {}, 'files')
  report('files', 'see_files 列出 /TMP 与 /PERM',
    Array.isArray(fl.files),
    `${fl.files.length} 个文件：` + fl.files.map(f => f.name).join(' '))
} catch (e) { report('files', 'see_files(list)', false, e.message) }

// 3) see_sensor
try {
  const low = await call('see_sensor', { preset: 'lowlight' }, 'sen1')
  const auto = await call('see_sensor', { preset: 'auto' }, 'sen2')
  report('sensor', 'see_sensor 两档预设可切换',
    low.sensor === 'lowlight' && auto.sensor === 'auto',
    `${low.sensor} -> ${auto.sensor}`)
} catch (e) { report('sensor', 'see_sensor', false, e.message) }

if (!READONLY) {
  // 4) see_capture 临时文件（固定名覆盖）
  let tmpFile = null
  try {
    const a = await call('see_capture', {}, 'cap1')
    const b = await call('see_capture', { quality: 'fast' }, 'cap2')
    tmpFile = b.file
    report('capture', 'see_capture 写 /TMP/frame.jpg（同名覆盖，两档画质）',
      a.file === '/TMP/frame.jpg' && b.file === '/TMP/frame.jpg' && b.quality === 'fast' && b.bytes > 1000,
      `normal=${(a.bytes / 1024).toFixed(0)}KB -> fast=${(b.bytes / 1024).toFixed(0)}KB，同一路径 ${b.file}`)
  } catch (e) { report('capture', 'see_capture(临时)', false, e.message) }

  // 5) see_files 下载（唯一取回方式）
  try {
    const dl = await call('see_files', { download: '/TMP/frame.jpg' }, 'dl1')
    report('download', 'see_files(download=) 取回 jpg 并附上图片',
      dl.savedBytes > 1000 && Boolean(dl.imageRef),
      `${dl.savedPath} · ${(dl.savedBytes / 1024).toFixed(0)} KB · imageRef=${Boolean(dl.imageRef)}`)
  } catch (e) { report('download', 'see_files(download)', false, e.message) }

  // 6) see_capture 永久文件（必须给 name）
  try {
    let needName = null
    try { await call('see_capture', { permanent: true }, 'cap-perm-1') } catch (err) { needName = err }
    const made = await call('see_capture', { permanent: true, name: 'check_demo' }, 'cap-perm-2')
    const okName = Boolean(needName && needName.code === 'BAD_ARGS')
    report('permanent', 'permanent=true 缺 name 会报错；给了 name 写 /PERM/',
      okName && made.file === '/PERM/check_demo.jpg',
      `缺 name -> ${needName && needName.code}；给了 -> ${made.file}`)
    await client.deleteFile('/PERM/check_demo.jpg').catch(() => {})
  } catch (e) { report('permanent', 'see_capture(permanent)', false, e.message) }

  // 7) see_look
  try {
    const before = await client.status()
    const look = await call('see_look', { pitch: before.gimbal.pitch > 90 ? 50 : 120, speed: { vmax: 30, amax: 60 } }, 'look1')
    const after = await client.status()
    report('look', 'see_look 能转到目标角并回读',
      Math.abs(after.gimbal.pitch - after.gimbal.pitch) < 1e-6 && look.pose.pitch === after.gimbal.pitch,
      `pitch ${before.gimbal.pitch} -> ${after.gimbal.pitch} (residual dpitch=${look.residual.pitch})`)
    // 越界应被夹住
    const clampTest = await call('see_look', { pitch: 999 }, 'look2')
    report('look', '超限目标被夹到行程限位',
      clampTest.pose.pitch <= 170.5,
      `请求 999 -> 实际 ${clampTest.pose.pitch}`)
    await call('see_look', { pitch: 31, yaw: 101.2 }, 'look3')
  } catch (e) { report('look', 'see_look', false, e.message) }

  // 8) see_scan（3x3 九宫格）
  try {
    const sc = await call('see_scan', {}, 'scan1')
    const st = await waitJobDone(180000)
    report('scan', 'see_scan 拍 9 格并回到平视',
      sc.files.length === 9 && sc.files.every(f => /^\/TMP\/scan[1-9]\.jpg$/.test(f)) && !st.writing,
      `${st.state} · ${st.frames} 帧 · pose=${st.gimbal.pitch}/${st.gimbal.yaw} · ${sc.files.length} 个固定名`)
    const dl = await call('see_files', { download: '/TMP/scan5.jpg', attach: false }, 'scan-dl')
    report('scan', 'scan5（摆正视角）能下载',
      dl.savedBytes > 1000, `${(dl.savedBytes / 1024).toFixed(0)} KB`)
  } catch (e) { report('scan', 'see_scan', false, e.message) }

  // 9) see_record（固定名 + 覆盖）
  try {
    const rec = await call('see_record', { seconds: 3, quality: 'fast' }, 'rec1')
    const st = await waitJobDone(120000)
    report('record', 'see_record 录到 /TMP/video.mjv + .mja',
      rec.file === '/TMP/video.mjv' && rec.audio === '/TMP/video.mja' && st.bytes > 10000,
      `${rec.file} · ${st.frames} 帧 · ${(st.bytes / 1024).toFixed(0)} KB`)
  } catch (e) { report('record', 'see_record', false, e.message) }

  // 10) 写卡期间下载必须被等（409 wait_for_write 由插件自动等）
  try {
    const rec = await call('see_record', { seconds: 4, quality: 'fast' }, 'rec2')
    await sleep(300)
    const t0 = Date.now()
    const dl = await call('see_files', { download: rec.file, attach: false }, 'dl-busy')
    report('download', '录像中发起下载会等写完再下（不失败）',
      dl.savedBytes > 10000,
      `等了 ${Date.now() - t0} ms，取回 ${(dl.savedBytes / 1024).toFixed(0)} KB`)
    await waitJobDone(60000)
  } catch (e) { report('download', '写卡期间下载', false, e.message) }

  // 11) see_audio（单独录音，固定名）
  try {
    const au = await call('see_audio', { seconds: 2 }, 'audio1')
    const st = await waitJobDone(60000)
    report('audio', 'see_audio 录到 /TMP/audio.wav',
      au.file === '/TMP/audio.wav' && st.bytes > 1000,
      `${au.file} · ${(st.bytes / 1024).toFixed(0)} KB · state=${st.state}`)
  } catch (e) { report('audio', 'see_audio', false, e.message) }

  // 11.5) 板端转码 .mjv -> AVI（无损重打包）
  try {
    await call('see_record', { seconds: 2, quality: 'fast' }, 'rec-tc')
    await waitJobDone(60000)
    const tc = await call('see_transcode', {}, 'tc1')
    const st = await client.status()
    const fl = await client.files()
    const avi = (fl.files || []).find(f => f.name === '/TMP/video.avi')
    report('transcode', '板端把 .mjv 封成 /TMP/video.avi',
      tc.out === '/TMP/video.avi' && Boolean(avi) && avi.size > 1000 && st.state !== 'transcoding',
      `${tc.out} · ${avi ? (avi.size / 1024).toFixed(0) + ' KB' : 'missing'} · state=${st.state}`)
    const dl = await call('see_files', { download: '/TMP/video.avi', attach: false }, 'tc-dl')
    const head = readFileSync(dl.savedPath)
    report('transcode', 'AVI 头合法（RIFF / AVI / hdrl）',
      head.toString('ascii', 0, 4) === 'RIFF' && head.toString('ascii', 8, 12) === 'AVI ' &&
        head.toString('ascii', 20, 24) === 'hdrl',
      `${(head.length / 1024).toFixed(0)} KB · ${head.toString('ascii', 0, 4)} / ${head.toString('ascii', 8, 12)} / ${head.toString('ascii', 20, 24)}`)
  } catch (e) { report('transcode', 'see_transcode', false, e.message) }

  // 12) 永久录像 / 永久扫描
  try {
    const rec = await call('see_record', { seconds: 2, quality: 'fast', permanent: true, name: 'check_rec' }, 'rec-perm')
    await waitJobDone(60000)
    const sc = await call('see_scan', { permanent: true, name: 'check_scan' }, 'scan-perm')
    report('permanent', '永久录像/永久扫描写到 /PERM 并按名字命名',
      rec.file === '/PERM/check_rec.mjv' && sc.dir === '/PERM' && sc.files[0] === '/PERM/check_scan_1.jpg',
      `${rec.file} · ${rec.audio} · ${sc.files.length} 张 -> ${sc.dir}`)
    for (let k = 1; k <= 9; k += 1) await client.deleteFile(`/PERM/check_scan_${k}.jpg`).catch(() => {})
    for (const p of ['/PERM/check_rec.mjv', '/PERM/check_rec.mja']) await client.deleteFile(p).catch(() => {})
  } catch (e) { report('permanent', '永久录像/扫描', false, e.message) }

  // 13) 录像中途 see_stop（中止路径要能干净落盘）
  try {
    await call('see_record', { seconds: 20, quality: 'fast' }, 'rec-abort')
    await sleep(1200)
    const stop = await call('see_stop', {}, 'stop2')
    await sleep(1500)
    const st = await client.status()
    const fl = await client.files()
    const vf = (fl.files || []).find(f => f.name === '/TMP/video.mjv')
    report('stop', '录像中途 see_stop：任务收尾、文件仍在',
      stop.stopped === true && st.state !== 'recording' && Boolean(vf) && vf.size > 0,
      `state=${st.state} · video.mjv=${vf ? (vf.size / 1024).toFixed(0) + ' KB' : 'missing'}`)
  } catch (e) { report('stop', '录像中途停止', false, e.message) }

  // 14) 空闲时 see_stop
  try {
    const stop = await call('see_stop', {}, 'stop3')
    report('stop', '空闲时 see_stop 也能安全调用', stop.stopped === true, stop.summary)
  } catch (e) { report('stop', 'see_stop(空闲)', false, e.message) }

  // 12) 回平视 + 清理临时文件
  try {
    await call('see_look', { pitch: 31, yaw: 101.2 }, 'home')
    const fl = await client.files()
    for (const f of fl.files || []) {
      if (f.name.startsWith('/TMP/')) await client.deleteFile(f.name).catch(() => {})
    }
    const st = await client.status()
    report('--', '收尾：回平视并清空 /TMP',
      Math.abs(st.gimbal.pitch - 31) <= 2 && Math.abs(st.gimbal.yaw - 101.2) <= 2,
      `pose=${st.gimbal.pitch}/${st.gimbal.yaw}`)
  } catch (e) { report('--', '收尾', false, e.message) }
}

service.dispose()
const fails = results.filter(r => !r.ok)
console.log(`\n=== ${results.length - fails.length}/${results.length} 通过 ===`)
if (fails.length) {
  for (const f of fails) console.log(`  FAIL ${f.id} ${f.title}`)
  process.exit(1)
}
process.exit(0)
