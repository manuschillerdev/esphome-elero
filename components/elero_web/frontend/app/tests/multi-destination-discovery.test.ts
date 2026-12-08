import assert from 'node:assert/strict'
import { test } from 'node:test'
import { addRfPacket, devices, onDeviceUpserted, updateDevice } from '../src/store'
import type { RfData } from '../src/generated'

// The two-receiver CHECK in issue #70 uses type 0x6a. Type 0x69 has the same address layout.
for (const type of ['0x6a', '0x69']) {
  await test(`discovery associates both receivers in a ${type} CHECK with the same remote channel`, () => {
    const remote = '0xaaaaaa'
    const destinations = ['0x111111', '0x222222']
    const packet: RfData = {
      t: 0, src: remote, dst: destinations[0], destinations, channel: 69, type, type2: '0x10',
      cnt: 1, command: '0x00', state: '0x00', hop: '0x00', rssi: -50, raw: '',
    }
    devices.value = new Map()
    addRfPacket(packet)

    for (const address of destinations) {
      const cover = devices.value.get(address)
      assert.equal(cover?.type, 'cover', address)
      assert.equal(cover.remote, remote)
      assert.equal(cover.channel, 69)
      assert.deepEqual(cover.pairings, [{ remote, channel: 69 }])
    }
  })
}

await test('a name edit preserves an empty default when a handheld sends a command', () => {
  const address = '0x123456'
  const known = { src_address: '0x111111', channel: 1 }
  devices.value = new Map()
  onDeviceUpserted({
    address, device_type: 'cover', updated_at: 10, links: [known], default_link: null,
  })
  updateDevice(address, { name: 'Pantry' })
  addRfPacket({
    t: 1, src: '0x222222', dst: address, destinations: [address], channel: 8,
    type: '0x6a', type2: '0x10', cnt: 1, command: '0x20', state: '0x00',
    hop: '0x00', rssi: -50, raw: '',
  })
  const form = devices.value.get(address)!
  assert.equal(form.name, 'Pantry')
  assert.equal(form.remote, '')
  assert.equal(form.channel, 0)
  assert.equal(form.default_link, null)
  assert.deepEqual(form.links, [known])
  assert.ok(form.pairings.some(pair => pair.remote === '0x222222' && pair.channel === 8))
})
