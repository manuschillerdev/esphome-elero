import { useSignal } from '@preact/signals'
import type { ControlLink } from '@/generated'
import { connected, devices, hub, type Device } from '@/store'
import { sendForgetLink, sendRemoveChannel } from '@/ws'
import { Button } from '@/components/ui/button'
import { Card } from '@/components/ui/card'

const selectClass = 'rounded border border-input bg-background px-2 py-1 text-sm text-foreground'
const label = (device: Device) => device.name ? `${device.name} (${device.address})` : device.address
const linkValue = (link: ControlLink) => `${link.src_address}/${link.channel}`

export function SavedLinksPanel() {
  const receiverAddress = useSignal('')
  const linkSelection = useSignal('')
  const channelSelection = useSignal('')
  if (!hub.value.crud) return null

  const saved = [...devices.value.values()].filter(device => device.updated_at !== null && device.type !== 'remote')
  const covers = saved.filter(device => device.type === 'cover' && device.links.length > 0)
  const receiver = covers.find(cover => cover.address === receiverAddress.value)
  const link = receiver?.links.find(item => linkValue(item) === linkSelection.value)
  const gateway = hub.value.gateway_address
  const receiversByChannel = new Map<number, Device[]>()
  if (gateway) {
    for (const device of saved) {
      const links = device.type === 'cover' ? device.links : [{ src_address: device.remote, channel: device.channel }]
      for (const item of links) {
        if (item.src_address !== gateway) continue
        const receivers = receiversByChannel.get(item.channel) ?? []
        receivers.push(device)
        receiversByChannel.set(item.channel, receivers)
      }
    }
  }
  const affected = channelSelection.value ? receiversByChannel.get(Number(channelSelection.value)) : undefined

  function forgetLink() {
    if (!receiver || !link || !connected.value) return
    if (window.confirm(`Forget ${link.src_address}, channel ${link.channel}, on ${label(receiver)}?`)) {
      sendForgetLink({ receiver_address: receiver.address, ...link })
    }
  }

  function removeChannel() {
    if (!gateway || !affected || !connected.value) return
    const channel = Number(channelSelection.value)
    const receivers = affected.map(label).join('\n')
    if (window.confirm(`Send a removal command for ${gateway}, channel ${channel}?\n\nKnown receivers\n${receivers}\n\nOther receivers in range can share this channel.`)) {
      sendRemoveChannel({ src_address: gateway, channel, expected_receivers: affected.map(device => device.address) })
    }
  }

  return (
    <Card className="gap-0 overflow-hidden p-0">
      <h2 className="border-b border-border px-5 py-4 text-sm font-semibold text-card-foreground">Saved links</h2>
      <section className="space-y-3 px-5 py-4">
        <h3 className="text-sm font-medium">Forget one saved link</h3>
        <p className="text-xs text-muted-foreground">This changes the gateway configuration only.</p>
        <div className="flex flex-wrap items-end gap-3">
          <label className="flex flex-col gap-1 text-xs text-muted-foreground">
            Cover
            <select className={selectClass} value={receiver?.address ?? ''} onChange={(event) => {
              receiverAddress.value = event.currentTarget.value
              linkSelection.value = ''
            }}>
              <option value="">Select a cover</option>
              {covers.map(cover => <option key={cover.address} value={cover.address}>{label(cover)}</option>)}
            </select>
          </label>
          <label className="flex flex-col gap-1 text-xs text-muted-foreground">
            Link
            <select className={selectClass} value={link ? linkValue(link) : ''} disabled={!receiver} onChange={(event) => { linkSelection.value = event.currentTarget.value }}>
              <option value="">Select a link</option>
              {receiver?.links.map(item => <option key={linkValue(item)} value={linkValue(item)}>{item.src_address}, channel {item.channel}</option>)}
            </select>
          </label>
          <Button size="sm" variant="outline" disabled={!link || !connected.value} onClick={forgetLink}>Forget link</Button>
        </div>
      </section>
      <section className="space-y-3 border-t border-border px-5 py-4">
        <h3 className="text-sm font-medium">Remove a gateway radio channel</h3>
        <p className="text-xs text-muted-foreground">Receivers in range can lose this link. The gateway keeps its saved configuration.</p>
        <label className="flex w-fit flex-col gap-1 text-xs text-muted-foreground">
          Channel
          <select className={selectClass} value={affected ? channelSelection.value : ''} onChange={(event) => { channelSelection.value = event.currentTarget.value }}>
            <option value="">Select a gateway channel</option>
            {[...receiversByChannel.keys()].sort((a, b) => a - b).map(channel => <option key={channel} value={channel}>{gateway}, channel {channel}</option>)}
          </select>
        </label>
        {affected && (
          <div className="text-sm">
            <p>Known receivers</p>
            <ul className="list-disc pl-5 text-muted-foreground">
              {affected.map(device => <li key={device.address}>{label(device)}</li>)}
            </ul>
          </div>
        )}
        <Button size="sm" variant="destructive" disabled={!affected || !connected.value} onClick={removeChannel}>Remove channel</Button>
      </section>
    </Card>
  )
}
