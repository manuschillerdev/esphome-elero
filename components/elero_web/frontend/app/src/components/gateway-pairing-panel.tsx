import { useSignal } from '@preact/signals'
import { useEffect } from 'preact/hooks'
import { connected, devices, hub, learnIn } from '@/store'
import { sendPairGatewayAction, sendPairGatewayStart } from '@/ws'
import type { PairGatewayActionPayload } from '@/generated'
import { Button } from './ui/button'
import { Card } from './ui/card'
import { Input } from './ui/input'

const selectClass = 'h-9 w-full rounded-md border border-input bg-background px-2 text-sm'
const linkKey = (link: { src_address: string; channel: number }) => `${link.src_address}/${link.channel}`

export function GatewayPairingPanel() {
  const receiver = useSignal('')
  const handset = useSignal('')
  const channel = useSignal(1)
  const makeDefault = useSignal(false)
  const session = learnIn.value
  const receiverAddress = session.receiver_address
  const pairing = receiverAddress !== undefined && session.active

  useEffect(() => {
    makeDefault.value = false
  }, [session.pairing_session, makeDefault])

  if (!hub.value.crud) return null

  const gateway = hub.value.default_src_address
  const saved = [...devices.value.values()].filter((device) =>
    device.type === 'cover' && device.links.some((link) => link.src_address !== gateway))
  const selected = saved.find((device) => device.address === receiver.value)
  const links = selected?.links.filter((link) => link.src_address !== gateway) ?? []
  const link = links.find((option) => linkKey(option) === handset.value) ?? links[0]
  const available = connected.value && !session.active
  const validChannel = Number.isInteger(channel.value) && channel.value >= 1 && channel.value <= 255
  const candidateExists = selected?.links.some((item) => item.src_address === gateway && item.channel === channel.value)
  const name = (address: string) => devices.value.get(address)?.name || address

  function start() {
    if (!selected || !link || !validChannel || candidateExists) return
    sendPairGatewayStart({
      receiver_address: selected.address,
      handheld_address: link.src_address,
      handheld_channel: link.channel,
      gateway_channel: channel.value,
    })
  }

  function send(action: PairGatewayActionPayload['action']) {
    if (session.pairing_session === undefined) return
    sendPairGatewayAction({
      action,
      session: session.pairing_session,
      ...(action === 'save' ? { select_as_default: makeDefault.value } : {}),
    })
  }

  const directionStep = session.state === 'pair_wait_direction' || session.state === 'pair_wait_up' || session.state === 'pair_wait_down' || session.state === 'pair_test'
  const test = session.state === 'pair_test' || session.state === 'pair_can_save'
  const canSend = connected.value && !session.busy

  return (
    <Card className="gap-0 overflow-hidden p-0">
      <div className="border-b border-border px-5 py-4">
        <h2 className="text-sm font-semibold">Pair gateway with a blind</h2>
      </div>
      <div className="flex flex-col gap-3 px-5 py-4 text-sm">
        {!pairing && (
          <>
            {saved.length === 0 ? (
              <p>Save a blind with its working handheld link first.</p>
            ) : (
              <>
                <fieldset className="grid gap-3 sm:grid-cols-3" disabled={!available}>
                  <label>
                    Blind
                    <select className={selectClass} value={receiver.value} onChange={(e) => {
                      receiver.value = e.currentTarget.value
                      handset.value = ''
                    }}>
                      <option value="">Select a blind</option>
                      {saved.map((device) => <option key={device.address} value={device.address}>{device.name || device.address}</option>)}
                    </select>
                  </label>
                  <label>
                    Working handheld link
                    <select className={selectClass} value={link && linkKey(link)} disabled={links.length === 0}
                      onChange={(e) => { handset.value = e.currentTarget.value }}>
                      {links.length === 0 && <option value="">Select a blind first</option>}
                      {links.map((item) => <option key={linkKey(item)} value={linkKey(item)}>
                        {name(item.src_address)} · Channel {item.channel}
                      </option>)}
                    </select>
                  </label>
                  <label>
                    Gateway channel
                    <Input type="number" min={1} max={255} value={channel.value}
                      onInput={(e) => { channel.value = e.currentTarget.valueAsNumber }} />
                  </label>
                </fieldset>
                {candidateExists && <p>This gateway channel is already saved for the blind.</p>}
                {selected && (
                  <p>
                    On the working handheld, select the channel for this blind.
                    Hold UP, DOWN, and P together for 3 seconds.
                    Start only if this blind is the only one that moves.
                  </p>
                )}
                <div><Button onClick={start} disabled={!available || !link || !validChannel || candidateExists}>Start after the blind moves</Button></div>
              </>
            )}
          </>
        )}

        {receiverAddress !== undefined && (
          <div className="flex flex-col gap-3" aria-live="polite">
            <p className="font-medium">{name(receiverAddress)} · Gateway channel {session.channel}</p>
            {session.busy && <p>Sending the pairing step.</p>}
            {directionStep && (
              <>
                <p>Watch the blind. Confirm each direction within one second after it starts to move. Start with the direction you see first.</p>
                {session.state === 'pair_wait_up' && <p>UP confirmation is still required.</p>}
                {session.state === 'pair_wait_down' && <p>DOWN confirmation is still required.</p>}
                {session.state === 'pair_test' && <p>If the blind continues to move up and down, repeat the direction steps before the test.</p>}
                <div className="flex flex-wrap gap-2">
                  <Button onClick={() => send('confirm_up')} disabled={!canSend} variant="secondary">Confirm UP</Button>
                  <Button onClick={() => send('confirm_down')} disabled={!canSend} variant="secondary">Confirm DOWN</Button>
                </div>
              </>
            )}
            {test && (
              <>
                <p>Use a test button and watch the blind. Send STOP before it reaches its end position.</p>
                <div className="flex flex-wrap gap-2">
                  <Button onClick={() => send('test_up')} disabled={!canSend} variant="secondary">Test UP</Button>
                  <Button onClick={() => send('test_down')} disabled={!canSend} variant="secondary">Test DOWN</Button>
                </div>
              </>
            )}
            {session.state === 'pair_need_stop' && (
              <div><Button onClick={() => send('stop')} disabled={!canSend}>Send STOP</Button></div>
            )}
            {session.state === 'pair_can_save' && (
              <>
                <p>Save the link only if the selected blind moved and stopped when you sent the two commands.</p>
                <label className="flex items-center gap-2">
                  <input type="checkbox" checked={makeDefault.value} onChange={(e) => { makeDefault.value = e.currentTarget.checked }} />
                  Use the gateway link as the default
                </label>
                <div><Button onClick={() => send('save')} disabled={!canSend}>Confirm movement and save link</Button></div>
              </>
            )}
            {pairing ? (
              <>
                <p>Use the handheld if you need to stop the blind. If you cancel, the blind can keep the new link.</p>
                <div><Button onClick={() => send('cancel')} disabled={!connected.value} variant="outline">Cancel pairing</Button></div>
              </>
            ) : session.state === 'complete' ? <p>Gateway link saved.</p> : (
              <p>
                {session.state === 'cancelled' ? 'Pairing cancelled.' : session.state === 'timed_out' ? 'Pairing time expired.' : 'The gateway could not send the pairing step.'}
                {' '}The gateway did not save the link. The blind can keep the link.
              </p>
            )}
          </div>
        )}
      </div>
    </Card>
  )
}
