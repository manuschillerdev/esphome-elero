import {LearnInState} from './LearnInState';
/**
 * Thin snapshot of the backend learn-in session.
 */
interface LearnInStateData {
  /**
   * Backend learn-in session state.
   */
  'state': LearnInState;
  /**
   * True while a learn-in session is logically in progress.
   */
  'active': boolean;
  /**
   * True while RF transmissions for the current learn-in step are pending.
   */
  'busy': boolean;
  /**
   * Virtual remote source address for the current session, if any.
   * @example 0x17a753
   */
  'src_address'?: string;
  /**
   * RF channel for the current session, if any.
   * @example 5
   */
  'channel'?: number;
  /**
   * Address of the blind in a gateway pairing session.
   */
  'receiver_address'?: string;
  /**
   * Session number for gateway pairing actions.
   */
  'pairing_session'?: number;
}
export type { LearnInStateData };