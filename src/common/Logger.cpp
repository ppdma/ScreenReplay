#include "common/Logger.h"

#include "common/Common.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

namespace sr {

struct Logger::Impl {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable idleCv;
    std::deque<std::string> queue;
    std::thread worker;
    bool running = false;
    FILE* fp = nullptr;
    std::wstring path;
    size_t writtenSinceFlush = 0;
    bool busy = false;

    static const char* LevelName(LogLevel l) {
        switch (l) {
            case LogLevel::Debug: return "DEBUG";
            case LogLevel::Info: return "INFO";
            case LogLevel::Warn: return "WARN";
            case LogLevel::Error: return "ERROR";
        }
        return "?";
    }

    void Run() {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [this] { return !queue.empty() || !running; });
            if (queue.empty() && !running) break;
            std::string line = std::move(queue.front());
            queue.pop_front();
            lk.unlock();
            if (fp) {
                std::fwrite(line.data(), 1, line.size(), fp);
                if (++writtenSinceFlush >= 16) {
                    writtenSinceFlush = 0;
                    std::fflush(fp);
                }
            }
            lk.lock();
            if (queue.empty()) {
                if (fp) std::fflush(fp);
                busy = false;
                idleCv.notify_all();
            }
        }
        if (fp) {
            std::fflush(fp);
            std::fclose(fp);
            fp = nullptr;
        }
    }
};

Logger::Logger() : impl_(new Impl()) {}
Logger::~Logger() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

Logger& Logger::Instance() {
    static Logger inst;
    return inst;
}

void Logger::Init(const std::wstring& filePath, LogLevel level) {
    level_.store(static_cast<int>(level), std::memory_order_relaxed);
    EnsureParentDir(filePath);
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->running) return;
    impl_->path = filePath;
    impl_->fp = _wfsopen(filePath.c_str(), L"ab", _SH_DENYWR);
    impl_->running = true;
    impl_->worker = std::thread([this] { impl_->Run(); });
}

void Logger::Shutdown() {
    std::thread t;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->running) return;
        impl_->running = false;
        impl_->cv.notify_all();
        t = std::move(impl_->worker);
    }
    if (t.joinable()) t.join();
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->path.clear();
}

void Logger::Write(LogLevel level, const char* file, int line, const std::string& message) {
    const char* base = file;
    for (const char* p = file; *p; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    char tbuf[32];
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string lineStr = FormatStr("%s [%s] %s(%d): %s\n", tbuf, Impl::LevelName(level), base, line, message.c_str());
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->running) return;
    if (impl_->queue.size() > 4096) impl_->queue.pop_front();  // never grow unbounded
    impl_->queue.push_back(std::move(lineStr));
    impl_->cv.notify_one();
}

void Logger::Flush() {
    std::unique_lock<std::mutex> lk(impl_->mu);
    impl_->busy = true;
    impl_->cv.notify_one();
    impl_->idleCv.wait_for(lk, std::chrono::milliseconds(500), [this] { return !impl_->busy || impl_->queue.empty(); });
}

std::wstring Logger::FilePath() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->path;
}

}  // namespace sr
