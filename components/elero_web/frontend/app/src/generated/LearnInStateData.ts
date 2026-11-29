import {LearnInMode} from './LearnInMode';
import {LearnInState} from './LearnInState';
/**
 * Thin snapshot of the backend learn-in session.
 */
interface LearnInStateData {
  'mode'?: LearnInMode;
  'receiver_address'?: string;
  /**
   * Receivers whose link changes could not be saved.
   */
  'unsaved_receivers'?: string[];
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
}
export type { LearnInStateData };