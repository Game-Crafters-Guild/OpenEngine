#include "FileSystem/AsyncFileLock.h"

#include <emscripten/emscripten.h>

// The Web Locks of the page: the browser frees a lock when its page closes or crashes, and no file is made.
// clang-format off
EM_JS_DEPS(GeWebLocks, "$lengthBytesUTF8,$stringToUTF8,$UTF8ToString");

// Asks for the lock `name` and gives the number of the request in the table of this thread.
EM_JS(int, GeWebRequestLock, (const char* name), {
    const table = globalThis.geWebLocks || (globalThis.geWebLocks = { next: 1, requests: new Map() });
    const number = table.next++;
    const request = { isLocked: false, failure: "", end: () => {} };
    table.requests.set(number, request);
    const fail = (e) => { request.failure = String((e && e.message) || e); };
    const locks = globalThis.navigator && globalThis.navigator.locks;
    if (!locks) {
        fail("the browser has no Web Locks");
        return number;
    }
    const question = new AbortController();
    request.end = () => question.abort();
    // The browser holds the lock until the promise that the callback gives is resolved.
    locks.request(UTF8ToString(name), { signal: question.signal }, () => new Promise((resolve) => {
        request.isLocked = true;
        request.end = resolve;
    })).catch(fail);
    return number;
});

// Frees the lock, or takes the question back when no answer came.
EM_JS(void, GeWebEndLockRequest, (int number), {
    const requests = globalThis.geWebLocks.requests;
    const request = requests.get(number);
    requests.delete(number);
    request.end();
});

EM_JS(bool, GeWebHoldsLock, (int number), { return globalThis.geWebLocks.requests.get(number).isLocked; });

EM_JS(int, GeWebLockFailureSize, (int number), {
    return lengthBytesUTF8(globalThis.geWebLocks.requests.get(number).failure);
});

// Writes the text and its final zero into `text`, which has `capacity` bytes.
EM_JS(void, GeWebReadLockFailure, (int number, char* text, int capacity), {
    stringToUTF8(globalThis.geWebLocks.requests.get(number).failure, text, capacity);
});
// clang-format on

namespace GameEngine::FileSystem
{

AsyncFileLock::AsyncFileLock(const std::filesystem::path& lockFile) : m_Request(GeWebRequestLock(lockFile.c_str())) {}

AsyncFileLock::~AsyncFileLock()
{
    GeWebEndLockRequest(m_Request);
}

bool AsyncFileLock::IsAnswered() const
{
    return IsLocked() || !FailureReason().empty();
}

bool AsyncFileLock::IsLocked() const
{
    return GeWebHoldsLock(m_Request);
}

std::string AsyncFileLock::FailureReason() const
{
    std::string reason(static_cast<size_t>(GeWebLockFailureSize(m_Request)), '\0');
    GeWebReadLockFailure(m_Request, reason.data(), static_cast<int>(reason.size()) + 1);
    return reason;
}

} // namespace GameEngine::FileSystem
