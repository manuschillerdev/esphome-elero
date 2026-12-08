
interface RemoveChannelPayload {
  'type': 'remove_channel';
  'src_address': string;
  'channel': number;
  'expected_receivers': string[];
  'confirmed': boolean;
}
export type { RemoveChannelPayload };