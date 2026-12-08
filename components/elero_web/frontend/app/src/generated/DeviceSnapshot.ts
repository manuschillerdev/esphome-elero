import {DeviceType} from './DeviceType';
import {ControlLink} from './ControlLink';
import {CoverMovementMode} from './CoverMovementMode';
import {CoverTiltMode} from './CoverTiltMode';
/**
 * One device. Mirrors `NvsDeviceConfig` fields. Address fields are
 * hex strings (e.g., "0xa831e5"); the import handler accepts both
 * hex strings and decimal integers for backward compatibility.
 * Version 3 covers contain links and default_link. Earlier cover entries
 * use src_address and channel.
 */
interface DeviceSnapshot {
  /**
   * Type of device (cover, light, or remote control)
   */
  'device_type': DeviceType;
  /**
   * @example 0xa831e5
   */
  'dst_address': string;
  /**
   * Transmitter address for lights and for covers in versions 1 and 2.
   * @example 0xb42f01
   */
  'src_address'?: string;
  'links'?: ControlLink[];
  /**
   * Index in links. Null if the cover has no default route.
   */
  'default_link'?: number | null;
  /**
   * Transmitter channel for lights and for covers in versions 1 and 2.
   * @example 5
   */
  'channel'?: number;
  /**
   * @example Living Room Blind
   */
  'name'?: string;
  'enabled'?: boolean;
  /**
   * Cover open duration in ms (0 = position tracking disabled).
   * @example 25000
   */
  'open_duration_ms'?: number;
  /**
   * Cover close duration in ms (0 = position tracking disabled).
   * @example 22000
   */
  'close_duration_ms'?: number;
  /**
   * Light dim duration in ms (0 = on/off only).
   * @example 5000
   */
  'dim_duration_ms'?: number;
  /**
   * Cover supports tilt.
   */
  'supports_tilt'?: boolean;
  /**
   * HaCoverClass enum value (cover only). 0 = shutter.
   * @example 0
   */
  'ha_device_class'?: number;
  /**
   * Hop count byte (hex string, default "0x0a").
   * @example 0x0a
   */
  'hop'?: string;
  /**
   * Payload byte 1 (hex string, default "0x00").
   * @example 0x00
   */
  'payload_1'?: string;
  /**
   * Payload byte 2 (hex string, default "0x04").
   * @example 0x04
   */
  'payload_2'?: string;
  /**
   * Message type byte (hex string, default "0x6a").
   * @example 0x6a
   */
  'msg_type'?: string;
  /**
   * Secondary type byte (hex string, default "0x00").
   * @example 0x00
   */
  'type2'?: string;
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
export type { DeviceSnapshot };