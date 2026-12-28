#import "Engine/Video/PackedClipLoader.h"

#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "Engine/Video/PackedClipSource.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

using GameEngine::Video::kPackedClipQueueLabel;
using GameEngine::Video::PackedClipReadCounts;
using GameEngine::Video::PackedClipSource;
using GameEngine::Video::WatchedPackedClipReads;

namespace
{
// A request is answered in blocks of this many bytes, so that a cancel is seen between blocks.
constexpr NSUInteger kBlockBytes = 256 * 1024;
// One request gets at most this many bytes, then finishes: AVFoundation asks again from where it needs. An answer
// to "the rest of the clip" in one request reads far ahead of the play and holds what it read.
constexpr uint64_t kAnswerBytes = 1024 * 1024;
} // namespace

@implementation GEPackedClipLoader
{
    std::shared_ptr<PackedClipSource> _source;
    std::vector<uint8_t> _block; // the bytes of one block; used on the delegate's queue only
    std::atomic<bool> _closed;
}

+ (NSURL*)urlForExtension:(const std::string&)extension
{
    // AVFoundation needs a type or a file name extension to read the container: the URL names one.
    NSString* name = extension.empty() ? @"ge-packed://clip/clip"
                                       : [@"ge-packed://clip/clip." stringByAppendingString:@(extension.c_str())];
    return [NSURL URLWithString:name];
}

- (instancetype)initWithSource:(std::shared_ptr<PackedClipSource>)source
{
    if ((self = [super init]))
    {
        _source = std::move(source);
        _block.resize(kBlockBytes);
        _closed.store(false);
    }
    return self;
}

- (void)dealloc
{
    _source.reset();
    [super dealloc];
}

- (void)close
{
    _closed.store(true);
}

- (BOOL)resourceLoader:(AVAssetResourceLoader*)resourceLoader
    shouldWaitForLoadingOfRequestedResource:(AVAssetResourceLoadingRequest*)request
{
    if (PackedClipReadCounts* counts = WatchedPackedClipReads())
        if (std::strcmp(dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL), kPackedClipQueueLabel) != 0)
            ++counts->OffQueueRequests;
    if (_closed.load())
        return NO;
    if (AVAssetResourceLoadingContentInformationRequest* info = request.contentInformationRequest)
    {
        UTType* type = _source->Extension().empty() ? nil
                                                     : [UTType typeWithFilenameExtension:@(_source->Extension().c_str())];
        info.contentType = type ? type.identifier : nil;
        info.contentLength = _source->Size();
        info.byteRangeAccessSupported = YES;
    }
    if (request.dataRequest)
        [self serve:request];
    else
        [request finishLoading];
    return YES;
}

// Answers the request from its current offset, at most kAnswerBytes, in blocks of kBlockBytes. Between blocks it stops
// when the request was cancelled or finished, or the delegate closed: AVFoundation can cancel a request while this
// call holds the queue, and then owns the request.
- (void)serve:(AVAssetResourceLoadingRequest*)request
{
    AVAssetResourceLoadingDataRequest* data = request.dataRequest;
    const int64_t size = _source->Size();
    const int64_t offset = data.currentOffset;
    const int64_t end = data.requestsAllDataToEndOfResource
                            ? size
                            : std::min<int64_t>(size, data.requestedOffset + data.requestedLength);
    const int64_t want = std::clamp<int64_t>(end - offset, 0, static_cast<int64_t>(kAnswerBytes));
    const int64_t given = _source->ReadInBlocks(
        static_cast<uint64_t>(offset), static_cast<uint64_t>(want), _block,
        [&] { return !_closed.load() && !request.isCancelled && !request.isFinished; },
        [&](const uint8_t* bytes, uint64_t count) {
            NSData* block = [[NSData alloc] initWithBytes:bytes length:static_cast<NSUInteger>(count)];
            [data respondWithData:block];
            [block release];
        });
    if (given < 0)
    {
        // The source logged the one line that names the clip; the player ends the clip on the source's failed flag.
        [request finishLoadingWithError:[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil]];
        return;
    }
    if (PackedClipReadCounts* counts = WatchedPackedClipReads())
        counts->NoteAnswer(static_cast<uint64_t>(given));
    if (given == want)
        [request finishLoading];
    else if (!request.isCancelled && !request.isFinished)
        [request finishLoadingWithError:[NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil]];
}

@end
