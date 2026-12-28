#include "Platform/Trash.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#import <Foundation/Foundation.h>

namespace GameEngine::Platform
{

namespace
{
TrashResult MoveOneToTrash(const std::filesystem::path& path)
{
    NSString* text = path.empty() ? nil : [NSString stringWithUTF8String:path.c_str()];
    if (!text)
        return TrashResult::Failed;
    NSError* error = nil;
    if ([[NSFileManager defaultManager] trashItemAtURL:[NSURL fileURLWithPath:text] resultingItemURL:nil error:&error])
        return TrashResult::Moved;
    if ([error.domain isEqualToString:NSCocoaErrorDomain] && error.code == NSFeatureUnsupportedError)
        return TrashResult::NoTrash;
    Logger::Log::Warning("Platform: the trash did not take '{}': {}", PathToNativeUtf8(path),
                         error ? error.localizedDescription.UTF8String : "the system gave no reason");
    return TrashResult::Failed;
}
} // namespace

std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths)
{
    std::vector<TrashResult> results;
    results.reserve(paths.size());
    @autoreleasepool
    {
        for (const std::filesystem::path& path : paths)
            results.push_back(MoveOneToTrash(path));
    }
    return results;
}

} // namespace GameEngine::Platform
