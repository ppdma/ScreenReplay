// Lightweight asynchronous file logger. Hot paths should avoid logging; the logger is for
// errors and state transitions only so it has no measurable impact on recording performance.
#pragma once

#include <atomic>
#include <string>

namespace sr {

enum class LogLevel : int { Debug = 0, Info = 1, Warn = 2, Error = 3 };

class Logger {
public:
    static Logger& Instance();

    void Init(const std::wstring& filePath, LogLevel level = LogLevel::Info);
    void Shutdown();
    bool IsEnabled(LogLevel level) const { return static_cast<int>(level) >= level_.load(std::memory_order_relaxed); }
    void Write(LogLevel level, const char* file, int line, const std::string& message);
    void Flush();
    std::wstring FilePath() const;

private:
    Logger();
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    struct Impl;
    Impl* impl_;
    std::atomic<int> level_{static_cast<int>(LogLevel::Info)};
};

#define SR_LOG(level, ...)                                                       \
    do {                                                                         \
        if (::sr::Logger::Instance().IsEnabled(level))                           \
            ::sr::Logger::Instance().Write(level, __FILE__, __LINE__,            \
                                           ::sr::FormatStr(__VA_ARGS__));        \
    } while (0)

#define SR_DEBUG(...) SR_LOG(::sr::LogLevel::Debug, __VA_ARGS__)
#define SR_INFO(...) SR_LOG(::sr::LogLevel::Info, __VA_ARGS__)
#define SR_WARN(...) SR_LOG(::sr::LogLevel::Warn, __VA_ARGS__)
#define SR_ERROR(...) SR_LOG(::sr::LogLevel::Error, __VA_ARGS__)

}  // namespace sr
