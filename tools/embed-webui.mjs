#!/usr/bin/env node
/**
 * embed-webui.mjs —— 把 firmware/gimbal_api/webui.html 嵌进 gimbal_api.ino
 *
 * Arduino 只编译 .ino/.h/.cpp，所以网页必须以 C 字符串的形式待在 .ino 里。
 * 这里把它当"源码"维护：改完 webui.html 跑一次本脚本，再编译烧录。
 *
 *   node tools/embed-webui.mjs           # 嵌入
 *   node tools/embed-webui.mjs --check   # 只检查两边是否一致（不一致退出码 1）
 */

import { readFileSync, writeFileSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..')
const htmlPath = path.join(root, 'firmware', 'gimbal_api', 'webui.html')
const inoPath = path.join(root, 'firmware', 'gimbal_api', 'gimbal_api.ino')

const BEGIN = '// ==== EMBEDDED-WEBUI-BEGIN (由 tools/embed-webui.mjs 生成，别手改这一段) ===='
const END = '// ==== EMBEDDED-WEBUI-END ===='

const html = readFileSync(htmlPath, 'utf8')
if (html.includes(')WEBUI"')) {
  console.error('webui.html 里出现了 C++ 原始字符串的结束符 )WEBUI" —— 请改掉那一处')
  process.exit(1)
}
const block = `${BEGIN}
static const char PAGE[] PROGMEM = R"WEBUI(
${html})WEBUI";
${END}`

const ino = readFileSync(inoPath, 'utf8')
const i = ino.indexOf(BEGIN)
const j = ino.indexOf(END)
let next
if (i >= 0 && j > i) {
  next = ino.slice(0, i) + block + ino.slice(j + END.length)
} else {
  console.error('gimbal_api.ino 里找不到 EMBEDDED-WEBUI 标记段')
  process.exit(1)
}

if (process.argv.includes('--check')) {
  if (next === ino) {
    console.log('ok：.ino 里的页面与 webui.html 一致')
    process.exit(0)
  }
  console.error('不一致：webui.html 改过了，需要重新 embed')
  process.exit(1)
}

writeFileSync(inoPath, next)
console.log(`已嵌入 webui.html（${(html.length / 1024).toFixed(1)} KB）-> gimbal_api.ino`)
