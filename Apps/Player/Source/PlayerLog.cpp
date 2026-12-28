#include "PlayerLog.h"

#if LOGGER_ENABLE_FILE_LOGGING

#include "Logger/DeferredSink.h"
#include "Logger/FileSink.h"
#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include <string>
#include <utility>

namespace GameEngine
{

Logger::DeferredSink& StartPlayerLog()
{
    auto sink = std::make_unique<Logger::DeferredSink>();
    Logger::DeferredSink& heldRecords = *sink;
    Logger::Log::AddSink(std::move(sink));
    return heldRecords;
}

void OpenPlayerLogFile(Logger::DeferredSink& heldRecords, const std::filesystem::path& logsDirectory)
{
    const std::filesystem::path logFile =
        logsDirectory / ("game-" + std::to_string(Platform::GetCurrentProcessId()) + ".log");

    const Logger::FileLogLevel fileLevel = Logger::ResolveFileLogLevel();

    Logger::FileSink::Config fileConfig;
    fileConfig.path = logFile;
    // This process owns the file: a reused process id starts it clean rather than
    // continuing an unrelated earlier session.
    fileConfig.append = false;
    fileConfig.minLevel = fileLevel.level;
    fileConfig.includeTimestamp = true;
    fileConfig.includeSource = false;
    // The file is read after a crash; losing its tail to buffering defeats it.
    fileConfig.autoFlush = true;
    auto fileSink = std::make_unique<Logger::FileSink>(fileConfig);
    const bool fileOpened = fileSink->IsAvailable();
    heldRecords.Attach(std::move(fileSink));
    if (fileOpened)
        Logger::AnnounceFileSink("Player: log file", fileConfig.path, fileLevel);
    else
        Logger::Log::Error("Player: cannot open the log file '{}'; this run keeps no log file. "
                           "Make the directory writable to restore it.",
                           PathToNativeUtf8(fileConfig.path));
}

} // namespace GameEngine

#endif // LOGGER_ENABLE_FILE_LOGGING
