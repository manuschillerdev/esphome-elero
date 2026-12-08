
interface ForgetLinkPayload {
  'type': 'forget_link';
  'receiver_address': string;
  'src_address': string;
  'channel': number;
}
export type { ForgetLinkPayload };