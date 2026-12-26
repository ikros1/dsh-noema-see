#!/usr/bin/env node
/**
 * mjv2avi.mjs —— 把板子录的 .mjv / .mja 解成能直接播的视频
 *
 * 板端格式（固件 gimbal_api.ino 自己写的，没有容器，只有定长记录）：
 *
 *   .mjv  "MJV1" + 重复{ u32 jpegLen(LE), u32 ptsMs(LE), jpegLen 字节 JPEG }
 *   .mja  "MJA1" + 重复{ u32 pcmLen(LE),  u32 ptsMs(LE), pcmLen 字节 PCM }
 *         PCM = 16 bit signed little-endian, 单声道, 16000 Hz, 无压缩
 *
 * 用法：
 *   node tools/mjv2avi.mjs video.mjv                     # -> video.avi（音频自动找同名 .mja）
 *   node tools/mjv2avi.mjs video.mjv -o out.avi --fps 20
 *   node tools/mjv2avi.mjs video.mjv --rotate 90          # 侧装 90° 摆正（需要 jpeg-js，可选）
 *   node tools/mjv2avi.mjs video.mjv --frames ./frames    # 只导出 frame_0001.jpg… + audio.wav
 *   node tools/mjv2avi.mjs --info video.mjv               # 只打印结构，不写文件
 *
 * 也可以先下载再说：
 *   curl -o video.mjv "http://192.168.1.201/download?f=/TMP/video.mjv"
 *   curl -o video.mja "http://192.168.1.201/download?f=/TMP/video.mja"
 */

import { closeSync, mkdirSync, openSync, readFileSync, writeFileSync, writeSync } from 'node:fs'
import path from 'node:path'

const argv = process.argv.slice(2)
const flag = (n) => argv.includes(n)
const opt = (n, d) => {
  const i = argv.indexOf(n)
  return i >= 0 && argv[i + 1] ? argv[i + 1] : d
}
const INFO_ONLY = flag('--info')
const FPS_FORCE = opt('--fps') ? Number(opt('--fps')) : 0
const ROTATE = Number(opt('--rotate', '0')) || 0
const FRAMES_DIR = opt('--frames')
const input = argv.find((a) => !a.startsWith('-') && /\.(mjv|MJV)$/.test(a))
if (!input) {
  console.error(`用法: node mjv2avi.mjs <video.mjv> [-o out.avi] [--fps N] [--rotate 90] [--frames DIR] [--info]`)
  process.exit(1)
}

// ------------------------------------------------------------------ 解析
function parseRecords(buf, expectMagic) {
  if (buf.length < 4) throw new Error('文件太短')
  const magic = buf.toString('ascii', 0, 4)
  if (magic !== expectMagic) throw new Error(`magic 不是 ${expectMagic}（实际 "${magic}"）`)
  const out = []
  let off = 4
  while (off + 8 <= buf.length) {
    const len = buf.readUInt32LE(off)
    const pts = buf.readUInt32LE(off + 4)
    if (off + 8 + len > buf.length) break          // 尾部被截断（比如还在写卡时拷走）
    out.push({ pts, off: off + 8, len })
    off += 8 + len
  }
  return { magic, records: out, tail: buf.length - off }
}

/** 从 JPEG 的 SOF 段读宽高（不解码，几微秒） */
function jpegSize(buf, off, len) {
  let i = off + 2
  const end = off + len
  while (i + 9 < end) {
    if (buf[i] !== 0xff) { i += 1; continue }
    const m = buf[i + 1]
    if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) {
      return { h: buf.readUInt16BE(i + 5), w: buf.readUInt16BE(i + 7) }
    }
    i += 2 + buf.readUInt16BE(i + 2)
  }
  return null
}

const vBuf = readFileSync(input)
const v = parseRecords(vBuf, 'MJV1')
const aPath = opt('--audio') || input.replace(/\.mjv$/i, '.mja')
let a = { records: [], tail: 0, missing: true }
try { a = parseRecords(readFileSync(aPath), 'MJA1') } catch { /* 允许只有视频 */ }

if (!v.records.length) { console.error('MJV 里没有帧'); process.exit(1) }

const first = v.records[0]
const dim = jpegSize(vBuf, first.off, first.len) || { w: 1600, h: 1200 }
const vStart = v.records[0].pts
const vEnd = v.records[v.records.length - 1].pts
const durMs = Math.max(1, vEnd - vStart)

// 音频：每块 4096 B = 2048 样本 = 128 ms @16k
const SR = 16000
const CH = 1
const BITS = 16
const BLOCK = CH * BITS / 8
const audioBytes = a.records.reduce((s, r) => s + r.len, 0)
const audioMs = (audioBytes / BLOCK / SR) * 1000
const fps = FPS_FORCE > 0 ? FPS_FORCE : Math.max(1, Math.round((v.records.length / (durMs / 1000)) * 100) / 100)

console.log(`视频 ${input}`)
console.log(`  ${v.records.length} 帧 · ${dim.w}x${dim.h} · 时长 ${(durMs / 1000).toFixed(2)} s · 平均 ${fps.toFixed(2)} fps · 残余 ${v.tail} B`)
if (!a.missing) {
  console.log(`音频 ${path.basename(aPath)}`)
  console.log(`  ${a.records.length} 块 · ${(audioBytes / 1024).toFixed(0)} KB · ${(audioMs / 1000).toFixed(2)} s @ ${SR} Hz ${CH}ch ${BITS}bit · 残余 ${a.tail} B`)
  console.log(`  与视频时长差 ${((audioMs - durMs) / 1000).toFixed(2)} s（含停止时补写的尾巴，正常在 +0.3 s 内）`)
} else {
  console.log('音频 没找到（只有视频）')
}
if (INFO_ONLY) process.exit(0)

// ------------------------------------------------------------------ 只导出
if (FRAMES_DIR) {
  mkdirSync(FRAMES_DIR, { recursive: true })
  const pad = String(v.records.length).length + 2
  v.records.forEach((r, i) => {
    writeFileSync(path.join(FRAMES_DIR, `frame_${String(i + 1).padStart(pad, '0')}.jpg`), vBuf.subarray(r.off, r.off + r.len))
  })
  if (!a.missing) {
    const pcm = Buffer.concat(a.records.map((r) => readFileSync(aPath).subarray(r.off, r.off + r.len)))
    writeFileSync(path.join(FRAMES_DIR, 'audio.wav'), wav(pcm, SR, CH, BITS))
  }
  // 帧间隔写进 txt，方便用 ffmpeg concat 精确还原时间轴
  const lines = v.records.map((r, i) => `file 'frame_${String(i + 1).padStart(pad, '0')}.jpg'`)
  writeFileSync(path.join(FRAMES_DIR, 'list.txt'), lines.join('\n') + '\n')
  writeFileSync(path.join(FRAMES_DIR, 'timestamps.txt'),
    v.records.map((r, i) => `${i + 1}\t${r.pts - vStart}`).join('\n') + '\n')
  console.log(`\n已导出 ${v.records.length} 帧 -> ${FRAMES_DIR}${a.missing ? '' : ' + audio.wav'}`)
  console.log('想精确还原变帧率时间轴（可选，需要 ffmpeg）：')
  console.log(`  ffmpeg -f image2 -framerate ${fps} -i ${FRAMES_DIR}/frame_%0${pad}d.jpg -i ${FRAMES_DIR}/audio.wav -c:v libx264 -pix_fmt yuv420p -c:a aac out.mp4`)
  process.exit(0)
}

// ------------------------------------------------------------------ 写 AVI
/** 可选：把侧装的 90° 摆正（只有装了 jpeg-js 才做，否则原样） */
let rotateJpeg = null
if (ROTATE) {
  let jpeg
  try {
    // 相对本脚本解析：tools/ -> ../dsh-plugin/node_modules
    for (const c of ['jpeg-js', '../dsh-plugin/node_modules/jpeg-js/index.js']) {
      try { jpeg = await import(c); break } catch { /* next */ }
    }
  } catch { /* fallthrough */ }
  if (!jpeg) {
    console.warn(`! 没找到 jpeg-js，跳过 --rotate ${ROTATE}（在 dsh-plugin 目录下 npm i 就有了）`)
  }
  if (jpeg) {
    const lib = jpeg.default || jpeg
    rotateJpeg = (buf) => {
      const img = lib.decode(buf, { useTArray: true, formatAsRGBA: true })
      const w = img.width, h = img.height, src = img.data
      const out = new Uint8Array(w * h * 4)
      const deg = ((ROTATE % 360) + 360) % 360
      for (let y = 0; y < h; y += 1) {
        for (let x = 0; x < w; x += 1) {
          const si = (y * w + x) * 4
          const dx = deg === 90 ? (h - 1 - y) : (deg === 270 ? y : x)
          const dy = deg === 90 ? x : (deg === 270 ? (w - 1 - x) : y)
          const di = (dy * h + dx) * 4
          out[di] = src[si]; out[di + 1] = src[si + 1]; out[di + 2] = src[si + 2]; out[di + 3] = src[si + 3]
        }
      }
      const enc = lib.encode({ width: h, height: w, data: out }, 85)
      return Buffer.from(enc.data)
    }
  }
}

function wav(pcm, rate, ch, bits) {
  const h = Buffer.alloc(44)
  h.write('RIFF', 0); h.writeUInt32LE(36 + pcm.length, 4); h.write('WAVE', 8)
  h.write('fmt ', 12); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(ch, 22)
  h.writeUInt32LE(rate, 24); h.writeUInt32LE(rate * ch * bits / 8, 28)
  h.writeUInt16LE(ch * bits / 8, 32); h.writeUInt16LE(bits, 34)
  h.write('data', 36); h.writeUInt32LE(pcm.length, 40)
  return Buffer.concat([h, pcm])
}

const outPath = opt('-o') || input.replace(/\.mjv$/i, '.avi')
const fd = openSync(outPath, 'w')
const le = (n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n >>> 0); return b }
const cc = (s) => Buffer.from(s, 'ascii')

// 帧（可选旋转）
const frames = v.records.map((r) => {
  const jpg = vBuf.subarray(r.off, r.off + r.len)
  return rotateJpeg ? rotateJpeg(jpg) : jpg
})
const W = rotateJpeg ? dim.h : dim.w
const H = rotateJpeg ? dim.w : dim.h

// ---- header ----
const videoStrh = 56
const audioStrh = 56
const hdrlInner =
  cc('avih') .length + 8 + 56 +
  12 + (8 + videoStrh + 8 + 40) +
  (a.missing ? 0 : 12 + (8 + audioStrh + 8 + 16))
const hdrlSize = 4 + hdrlInner   // 'hdrl'

// 先把头部整体拼出来（尺寸后面能算出来，因为 header 长度固定）
const avih = Buffer.alloc(56)
avih.writeUInt32LE(Math.round(1e6 / fps), 0)          // dwMicroSecPerFrame
avih.writeUInt32LE(Math.min(0xffffffff, Math.round(frames.reduce((s, f) => s + f.length, 0) / (durMs / 1000))), 4)
avih.writeUInt32LE(0, 8)                              // padding
avih.writeUInt32LE(0x10, 12)                          // AVIF_HASINDEX
avih.writeUInt32LE(frames.length, 16)                 // total frames
avih.writeUInt32LE(0, 20)                             // initial frames
avih.writeUInt32LE(a.missing ? 1 : 2, 24)             // streams
avih.writeUInt32LE(frames[0].length, 28)              // suggested buffer
avih.writeUInt32LE(W, 32)
avih.writeUInt32LE(H, 36)

const vStrh = Buffer.alloc(videoStrh)
vStrh.write('vids', 0); vStrh.write('MJPG', 4)
vStrh.writeUInt32LE(0, 8)                             // flags
vStrh.writeUInt16LE(0, 12); vStrh.writeUInt16LE(0, 14)
vStrh.writeUInt32LE(0, 16)                            // initial frames
vStrh.writeUInt32LE(1000, 20)                         // dwScale
vStrh.writeUInt32LE(Math.round(fps * 1000), 24)       // dwRate -> fps = rate/scale
vStrh.writeUInt32LE(0, 28)                            // start
vStrh.writeUInt32LE(frames.length, 32)                // length
vStrh.writeUInt32LE(frames[0].length, 36)
vStrh.writeInt32LE(-1, 40)                            // quality
vStrh.writeUInt32LE(0, 44)                            // sample size (video=0)
vStrh.writeInt16LE(0, 48); vStrh.writeInt16LE(0, 50)
vStrh.writeInt16LE(W, 52); vStrh.writeInt16LE(H, 54)

const vStrf = Buffer.alloc(40)
vStrf.writeUInt32LE(40, 0); vStrf.writeInt32LE(W, 4); vStrf.writeInt32LE(H, 8)
vStrf.writeUInt16LE(1, 12); vStrf.writeUInt16LE(24, 14)
vStrf.write('MJPG', 16)
vStrf.writeUInt32LE(W * H * 3, 20)

const aStrh = Buffer.alloc(audioStrh)
const aStrf = Buffer.alloc(16)
const audioChunks = a.missing ? 0 : a.records.length
if (!a.missing) {
  aStrh.write('auds', 0); aStrh.writeUInt32LE(1, 4)
  aStrh.writeUInt32LE(0, 8)
  aStrh.writeUInt16LE(0, 12); aStrh.writeUInt16LE(0, 14)
  aStrh.writeUInt32LE(0, 16)
  aStrh.writeUInt32LE(BLOCK, 20)                      // scale = block align
  aStrh.writeUInt32LE(SR * BLOCK, 24)                 // rate
  aStrh.writeUInt32LE(0, 28)
  aStrh.writeUInt32LE(audioBytes / BLOCK, 32)         // length = 样本数
  aStrh.writeUInt32LE(4096, 36)
  aStrh.writeInt32LE(-1, 40)
  aStrh.writeUInt32LE(BLOCK, 44)                      // sample size = block align
  aStrf.writeUInt16LE(1, 0); aStrf.writeUInt16LE(CH, 2)
  aStrf.writeUInt32LE(SR, 4); aStrf.writeUInt32LE(SR * BLOCK, 8)
  aStrf.writeUInt16LE(BLOCK, 12); aStrf.writeUInt16LE(BITS, 14)
}

function listChunk(tag, body) {
  const pad = body.length % 2
  const head = Buffer.concat([cc('LIST'), le(body.length + 4 + pad), cc(tag)])
  const padBuf = Buffer.alloc(pad)
  return Buffer.concat([head, body, padBuf])
}

const strlV = listChunk('strl', Buffer.concat([cc('strh'), le(56), vStrh, cc('strf'), le(40), vStrf]))
const strlA = a.missing ? Buffer.alloc(0) : listChunk('strl', Buffer.concat([cc('strh'), le(56), aStrh, cc('strf'), le(16), aStrf]))
const hdrl = listChunk('hdrl', Buffer.concat([cc('avih'), le(56), avih, strlV, strlA]))

const moviDataStart = 12 + hdrl.length + 8      // 'movi' fourcc 之后的位置
let pos = 12 + hdrl.length + 8
const idx = []
const moviParts = []
let moviBytes = 0

function chunk(tag, buf) {
  const pad = buf.length % 2
  const head = Buffer.concat([cc(tag), le(buf.length)])
  const padBuf = Buffer.alloc(pad)
  idx.push({ tag, offset: pos - (moviDataStart - 4), len: buf.length })   // 相对 'movi' 四字符码
  moviParts.push(head, buf, padBuf)
  const size = head.length + buf.length + padBuf.length
  pos += size
  moviBytes += size
}

// 音视频按 pts 交错（播放器顺序读才不会卡）
let vi = 0, ai = 0
const aPcm = a.missing ? null : readFileSync(aPath)
while (vi < frames.length || ai < audioChunks) {
  const vPts = vi < frames.length ? v.records[vi].pts - vStart : Infinity
  const aPts = ai < audioChunks ? a.records[ai].pts : Infinity
  if (vPts <= aPts) { chunk('00dc', frames[vi++]) }
  else {
    const r = a.records[ai++]
    // 板子是 ESP32（小端），PCM 本身就是 s16le，AVI 要的也是小端 —— 原样写，不要交换字节序
    const pcm = aPcm.subarray(r.off, r.off + r.len)
    chunk('01wb', pcm)
  }
}

const idxBody = Buffer.concat(idx.map((e) => {
  const b = Buffer.alloc(16)
  b.write(e.tag, 0); b.writeUInt32LE(0x10, 4); b.writeUInt32LE(e.offset, 8); b.writeUInt32LE(e.len, 12)
  return b
}))
const idx1 = Buffer.concat([cc('idx1'), le(idxBody.length), idxBody])
const movi = Buffer.concat([cc('LIST'), le(4 + moviBytes), cc('movi'), ...moviParts])

const riffSize = 4 + hdrl.length + movi.length + idx1.length
writeSync(fd, cc('RIFF'))
writeSync(fd, le(riffSize))
writeSync(fd, cc('AVI '))
writeSync(fd, hdrl)
writeSync(fd, movi)
writeSync(fd, idx1)
if (riffSize % 2) writeSync(fd, Buffer.alloc(1))
closeSync(fd)

const outSize = 12 + riffSize
console.log(`\n-> ${outPath}  ${(outSize / 1024 / 1024).toFixed(2)} MB · ${idx.length} 个 chunk`)
console.log(`   ${W}x${H} · ${fps.toFixed(2)} fps · ${a.missing ? '无音轨' : SR + ' Hz 单声道 PCM'}`)
console.log('   直接双击用播放器打开即可（VLC / PotPlayer / Windows 电影和电视）。')
