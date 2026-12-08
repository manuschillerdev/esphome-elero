import {ChannelRemovalResult} from './ChannelRemovalResult';
interface ChannelRemovalResultEnvelope {
  'event': 'channel_removal_result';
  'data': ChannelRemovalResult;
}
export type { ChannelRemovalResultEnvelope };