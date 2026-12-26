// Lease-manager contract: exclusive/shared, reentry, waiters, TTL expiry.
import assert from 'node:assert/strict'
import { LeaseManager } from '../index.mjs'

const expired = []
const service = { onLeaseExpired: (lease) => expired.push(lease.purpose) }
const log = { info() {}, warn() {}, error() {}, debug() {} }
const config = {
  lease: {
    sweepMs: 50,
    waitMs: { exclusive: 300, shared: 100 },
    maxWaiters: 8,
    maxTtlMs: 60000,
    maxHoldMs: { track: 1000, scan: 1000 },
    defaults: { look: 5000, observe: 3000 },
  },
}
const owner = (id) => ({ agentId: id, sessionId: `s-${id}`, label: id, callId: `${id}-call` })

const leases = new LeaseManager(service, config, log)
const a = await leases.acquire({ owner: owner('A'), purpose: 'look', mode: 'exclusive' })
assert.equal(leases.summary().holder, 'A')

// Same owner reentry does not create a second lease.
const a2 = await leases.acquire({ owner: owner('A'), purpose: 'look', mode: 'exclusive' })
assert.equal(a2.token, a.token)
assert.equal(a.refs, 2)
leases.release(a2.token)

// Another owner gets BUSY while A holds it.
await assert.rejects(
  leases.acquire({ owner: owner('B'), purpose: 'look', mode: 'exclusive', waitMs: 120 }),
  (error) => error.code === 'GIMBAL_BUSY',
)

// A must be released before shared readers can enter.
leases.release(a.token)
assert.equal(leases.exclusive, null)

// Shared readers coexist; an exclusive request waits for both.
const s1 = await leases.acquire({ owner: owner('B'), purpose: 'observe', mode: 'shared' })
const s2 = await leases.acquire({ owner: owner('C'), purpose: 'observe', mode: 'shared' })
assert.equal(leases.shared.length, 2)
const pending = leases.acquire({ owner: owner('D'), purpose: 'look', mode: 'exclusive', waitMs: 2000 })
leases.release(s1.token)
leases.release(s2.token)
const d = await pending
assert.equal(d.mode, 'exclusive')
assert.equal(leases.exclusive.token, d.token)
leases.release(d.token)

// TTL expiry frees the lease and notifies the service.
await leases.acquire({ owner: owner('E'), purpose: 'look', mode: 'exclusive', ttlMs: 500 })
await new Promise((resolve) => setTimeout(resolve, 800))
assert.equal(leases.exclusive, null)
assert.equal(expired.length, 1)

leases.dispose()
console.log('lease contract OK')
