import {ControlLink} from './ControlLink';
import {DeviceType} from './DeviceType';
import {CoverMovementMode} from './CoverMovementMode';
import {CoverTiltMode} from './CoverTiltMode';
/**
 * Create or update a device in NVS. The combination of `dst_address` + `device_type`
 * identifies the device. All other fields are updateable.
 * Only available when `crud` is `true` in the config event.
 */
interface UpsertDevicePayload {
  /**
   * Configured links for this cover, including the selected command route.
   */
  'links'?: ControlLink[];
  'type': 'upsert_device';
  /**
   * Type of device (cover, light, or remote control)
   */
  'device_type': DeviceType;
  /**
   * 3-byte destination address (hex string)
   * @example 0xa831e5
   */
  'dst_address': string;
  /**
   * Display name for the device
   * @example Living Room Blind
   */
  'name'?: string;
  /**
   * Whether the device is enabled (default true)
   */
  'enabled'?: boolean;
  /**
   * 3-byte source/remote address (hex string). Required for cover and light, ignored for remote.
   * @example 0xb42f01
   */
  'src_address'?: string;
  /**
   * RF channel number. Required for cover and light, ignored for remote.
   * @example 5
   */
  'channel'?: number;
  /**
   * Hop count (hex string, default 0x0a). Ignored for remote.
   * @example 0x0a
   */
  'hop'?: string;
  /**
   * Payload byte 1 (hex string, default 0x00). Ignored for remote.
   * @example 0x00
   */
  'payload_1'?: string;
  /**
   * Payload byte 2 (hex string, default 0x04). Ignored for remote.
   * @example 0x04
   */
  'payload_2'?: string;
  /**
   * Message type byte (hex string, default 0x6a). Ignored for remote.
   * @example 0x6a
   */
  'msg_type'?: string;
  /**
   * Secondary type byte (hex string, default 0x00). Ignored for remote.
   * @example 0x00
   */
  'type2'?: string;
  /**
   * Full open duration in milliseconds (cover only, 0 = position tracking disabled)
   * @example 25000
   */
  'open_duration_ms'?: number;
  /**
   * Full close duration in milliseconds (cover only, 0 = position tracking disabled)
   * @example 23000
   */
  'close_duration_ms'?: number;
  /**
   * Dim duration in milliseconds (light only, 0 = on/off only)
   * @example 5000
   */
  'dim_duration_ms'?: number;
  /**
   * Whether the cover supports tilt (cover only, default false)
   */
  'supports_tilt'?: boolean;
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
export type { UpsertDevicePayload };