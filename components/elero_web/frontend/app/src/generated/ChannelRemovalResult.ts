
interface ChannelRemovalResult {
  'src_address': string;
  'channel': number;
  /**
   * The radio reports that it sent the frame. Receivers send no acknowledgment.
   */
  'sent': boolean;
}
export type { ChannelRemovalResult };