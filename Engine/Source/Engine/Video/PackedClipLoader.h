#pragma once

#import <AVFoundation/AVFoundation.h>

#include <memory>
#include <string>

namespace GameEngine::Video
{
class PackedClipSource;

/// The label of the private serial queue that a player gives its packed clip's loader delegate.
inline constexpr char kPackedClipQueueLabel[] = "ge.video.packed-clip";
} // namespace GameEngine::Video

/// AVFoundation's resource loader delegate for a clip in the packed file: it answers the asset's byte requests from a
/// PackedClipSource, each request whole within the call that brings it. Every call comes on a private serial queue
/// labelled kPackedClipQueueLabel: never the caller's, because the asset's blocking reads on the caller would wait for
/// it. The asset's loader holds the delegate weakly, so its player owns it.
@interface GEPackedClipLoader : NSObject <AVAssetResourceLoaderDelegate>

/// The URL of the clip for AVURLAsset: an own scheme that the loader sends to this delegate.
+ (NSURL*)urlForExtension:(const std::string&)extension;

- (instancetype)initWithSource:(std::shared_ptr<GameEngine::Video::PackedClipSource>)source;

/// Call from any thread, after the asset is released: a request in progress stops at its next block, and the delegate
/// answers no more requests.
- (void)close;

@end
