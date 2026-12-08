import {GatewayPairingAction} from './GatewayPairingAction';
interface PairGatewayActionPayload {
  'type': 'pair_gateway_action';
  'session': number;
  'action': GatewayPairingAction;
  /**
   * Make the verified gateway link the default when saving.
   */
  'select_as_default'?: boolean;
}
export type { PairGatewayActionPayload };