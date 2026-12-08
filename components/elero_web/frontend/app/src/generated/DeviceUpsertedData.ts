import {DeviceType} from './DeviceType';
import {ControlLink} from './ControlLink';
import {CoverMovementMode} from './CoverMovementMode';
import {CoverTiltMode} from './CoverTiltMode';
/**
 * Full device config returned by the server after a successful upsert.
 * Contains all fields needed to construct a client-side Device entry.
 * Fields vary by device_type: covers include open_ms/close_ms/poll_ms/supports_tilt,
 * lights include dim_ms, remotes have only address/device_type/name.
 */
interface DeviceUpsertedData {
  /**
   * 3-byte device address (hex string)
   * @example 0xa831e5
   */
  'address': string;
  /**
   * Type of device (cover, light, or remote control)
   */
  'device_type': DeviceType;
  /**
   * Display name
   * @example Living Room Blind
   */
  'name'?: string;
  'links'?: ControlLink[];
  /**
   * Index in links. Null if the cover has no default route.
   */
  'default_link'?: number | null;
  /**
   * RF channel number (covers and lights only)
   * @example 5
   */
  'channel'?: number;
  /**
   * 3-byte remote address (hex string, covers and lights only)
   * @example 0xb42f01
   */
  'remote'?: string;
  /**
   * Whether the device is published to Home Assistant
   */
  'enabled'?: boolean;
  /**
   * Full open duration in ms (covers only)
   * @example 25000
   */
  'open_ms'?: number;
  /**
   * Full close duration in ms (covers only)
   * @example 23000
   */
  'close_ms'?: number;
  /**
   * Status poll interval in ms (covers only)
   * @example 300000
   */
  'poll_ms'?: number;
  /**
   * Whether the cover supports tilt (covers only)
   */
  'supports_tilt'?: boolean;
  /**
   * Dim duration in ms (lights only, 0 = on/off only)
   * @example 5000
   */
  'dim_ms'?: number;
  /**
   * Timestamp (millis()) when the device was last persisted to NVS. Non-zero means the device is server-confirmed.
   * @example 1234567
   */
  'updated_at'?: number;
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
export type { DeviceUpsertedData };