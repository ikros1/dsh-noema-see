// Mock-context smoke test: proves the module loads, provides the singleton,
// registers the tools and answers see_status without touching hardware.
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { apply } from '../index.mjs'

const HERE = path.dirname(fileURLToPath(import.meta.url))
const LOG_DIR = path.join(os.tmpdir(), 'dsh-noema-see-mock')

const tools = []
const provided = {}
const cleanups = []
const lines = []
const logger = {
  info: (m) => lines.push(['info', m]),
  warn: (m) => lines.push(['warn', m]),
  error: (m) => lines.push(['error', m]),
  debug: () => {},
}
const ctx = {
  logger,
  provide(name, service) { provided[name] = service },
  effect(fn) { cleanups.push(fn()) },
  get() { return undefined },
  tools: { register(def) { tools.push(def) } },
}

const service = apply(ctx, { logDir: LOG_DIR })
const names = tools.map(t => t.name).sort()
console.log('tools:', names.join(', '))
if (!provided.see) throw new Error('see service was not provided')
if (names.length !== 5) throw new Error(`expected 5 tools, got ${names.length}`)
if (!names.includes('see_status')) throw new Error('missing see_status')

const statusTool = tools.find(t => t.name === 'see_status')
const result = await statusTool.execute({}, {
  callId: 'mock-call',
  signal: new AbortController().signal,
})
console.log('status summary:')
console.log(result.summary)
if (!result.summary.includes('service: NEW')) throw new Error('service should start in NEW state')
const rendered = statusTool.output.render({}, result)
console.log('render blocks:', rendered.map(b => b.type).join(','))
if (!rendered.some(b => b.type === 'text')) throw new Error('render must contain text')

for (const cleanup of cleanups) await cleanup()
console.log('mock apply OK')
