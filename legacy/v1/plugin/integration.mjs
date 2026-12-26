// End-to-end test of the plugin against the real daemon and hardware, without DSH.
// Exercises: lazy startup, lease, look, observe, capture, status, stop, dispose.
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { apply } from '../index.mjs'

const HERE = path.dirname(fileURLToPath(import.meta.url))
const LOG_DIR = path.join(os.tmpdir(), 'dsh-noema-see-integration')

const tools = []
const cleanups = []
const ctx = {
  logger: console,
  provide() {},
  effect(fn) { cleanups.push(fn()) },
  get() { return undefined },
  tools: { register(def) { tools.push(def) } },
}
const tool = (name) => tools.find(t => t.name === name)
const exec = (callId) => ({ callId, signal: new AbortController().signal })

const service = apply(ctx, { logDir: LOG_DIR, startupTimeoutMs: 20000 })
console.log('tools:', tools.map(t => t.name).join(', '))

try {
  const status0 = await tool('see_status').execute({}, exec('status0'))
  console.log('[status0]', status0.summary.split('\n')[0])

  const t0 = Date.now()
  const look = await tool('see_look').execute({ pan: 90, tilt: 35 }, exec('look1'))
  console.log('[look]', look.summary, `(+${Date.now() - t0} ms incl. startup)`)

  const obs = await tool('see_observe').execute({ image: false }, exec('obs1'))
  console.log('[observe]', obs.summary.replace(/\n/g, ' | '))

  const cap = await tool('see_capture').execute({ frames: 5 }, exec('cap1'))
  console.log('[capture]', cap.summary.replace(/\n/g, ' | '))

  const status1 = await tool('see_status').execute({}, exec('status1'))
  console.log('[status1]', status1.summary.replace(/\n/g, ' | '))

  const stopped = await tool('see_stop').execute({}, exec('stop1'))
  console.log('[stop]', stopped.summary)
} finally {
  for (const cleanup of cleanups) await cleanup()
}
console.log('integration OK')
