import assert from 'node:assert/strict'
import { test } from 'node:test'
import { envelope, readCommand } from '../mock-contract'

await test('automatic pairing events carry the requested route', () => {
  const link = { receiver_address: '0x040506', src_address: '0x010203', channel: 3 }
  const start = { type: 'learn_in_start', mode: 'auto_pair', receiver_address: link.receiver_address,
    channel: 3, remote_address: '0xb00001', remote_channel: 2, remote_counter: 1 }
  assert.deepEqual(readCommand(JSON.stringify(start)), start)
  for (const state of ['opening_standby', 'probing', 'verifying'] as const) {
    const data = { ...link, mode: 'auto_pair' as const, state, active: true, busy: state !== 'verifying' }
    assert.deepEqual(JSON.parse(envelope('learn_in_state', data)).data, data)
  }
  const error = { ...link, mode: 'remove_link' as const, state: 'storage_error' as const,
    active: false, busy: false, unsaved_receivers: ['0x040507'] }
  assert.deepEqual(JSON.parse(envelope('learn_in_state', error)).data, error)
})
