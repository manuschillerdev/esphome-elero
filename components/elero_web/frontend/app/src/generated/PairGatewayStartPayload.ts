
interface PairGatewayStartPayload {
  'type': 'pair_gateway_start';
  'receiver_address': string;
  'handheld_address': string;
  'handheld_channel': number;
  'gateway_channel': number;
}
export type { PairGatewayStartPayload };