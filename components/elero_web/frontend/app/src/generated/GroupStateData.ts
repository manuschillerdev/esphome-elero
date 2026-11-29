import {DeviceType} from './DeviceType';
import {AnonymousSchema_57} from './AnonymousSchema_57';
interface GroupStateData {
  'id': string;
  'available': boolean;
  /**
   * Type of device (cover, light, or remote control)
   */
  'device_type': DeviceType;
  'supports_position': boolean;
  'position': number;
  'operation': AnonymousSchema_57;
  'is_on': boolean;
}
export type { GroupStateData };