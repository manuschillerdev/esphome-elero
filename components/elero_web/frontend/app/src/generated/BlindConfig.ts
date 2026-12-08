import {ControlLink} from './ControlLink';
import {HaCoverState} from './HaCoverState';
import {CoverMovementMode} from './CoverMovementMode';
import {CoverTiltMode} from './CoverTiltMode';
interface BlindConfig {
  /**
   * 3-byte destination address (hex string)
   * @example 0xa831e5
   */
  'address': string;
  /**
   * Entity name
   * @example Living Room Blind
   */
  'name': string;
  'links'?: ControlLink[];
  /**
   * Index in links. Null if the cover has no default route.
   */
  'default_link'?: number | null;
  /**
   * RF channel number
   * @example 5
   */
  'channel': number;
  /**
   * 3-byte source/remote address (hex string)
   * @example 0xb42f01
   */
  'remote': string;
  /**
   * Whether the device is published to Home Assistant
   */
  'enabled': boolean;
  /**
   * Full open duration in milliseconds (0 = position tracking disabled)
   * @example 25000
   */
  'open_ms': number;
  /**
   * Full close duration in milliseconds (0 = position tracking disabled)
   * @example 23000
   */
  'close_ms': number;
  /**
   * Status poll interval in milliseconds
   * @example 300000
   */
  'poll_ms': number;
  /**
   * Whether the blind supports tilt
   */
  'supports_tilt': boolean;
  /**
   * Timestamp (millis()) when last persisted to NVS (0 = YAML-defined)
   * @example 1234567
   */
  'updated_at'?: number;
  /**
   * Last known cover position (0.0 = closed, 1.0 = open)
   */
  'position'?: number;
  /**
   * HA-compatible cover state. Cover only.
   */
  'ha_state'?: HaCoverState;
  /**
   * Last reported receiver status name, or a hexadecimal byte from older firmware
   * @example 0x0d
   */
  'state'?: string;
  /**
   * Last known RSSI in dBm
   * @example -65.5
   */
  'rssi'?: number;
  /**
   * Timestamp (millis()) of last RF packet from this blind
   * @example 408
   */
  'last_seen'?: number;
  /**
   * Standard uses configured commands. Step uses targeted full travel for Open/Close; explicit step actions remain available.
   */
  'movement_mode'?: CoverMovementMode;
  /**
   * HA tilt requests recall the saved preset by default. Step mode selects one short DOWN below 50 percent or one short UP at or above 50 percent; no absolute angle is set.
   */
  'tilt_mode'?: CoverTiltMode;
  /**
   * Per-cover RF command byte; defaults to 0x20.
   */
  'command_up'?: string;
  /**
   * Per-cover RF command byte; defaults to 0x40.
   */
  'command_down'?: string;
  /**
   * Per-cover RF command byte; defaults to 0x10.
   */
  'command_stop'?: string;
  /**
   * Per-cover RF command byte; defaults to 0x00.
   */
  'command_check'?: string;
  /**
   * Per-cover RF command byte; defaults to 0x24.
   */
  'command_tilt'?: string;
}
export type { BlindConfig };