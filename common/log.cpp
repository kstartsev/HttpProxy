#include "log.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>

namespace logger {
namespace {
std::atomic<int> g_level{static_cast<int>(Level::Info)};
std::mutex g_mutex;
std::atomic<unsigned> g_next_thread{1};

unsigned thread_number() {
    thread_local const unsigned number = g_next_thread++;
    return number;
}

const char* level_name(Level level) {
    switch (level) {
        case Level::Debug: return "DEBUG";
        case Level::Info: return "LOG";
        case Level::Notice: return "NOTICE";
        case Level::Warn: return "WARN";
        case Level::Error: return "ERROR";
    }
    return "?";
}

}

void set_level(Level level) { g_level.store(static_cast<int>(level)); }

bool enabled(Level level) {
    return static_cast<int>(level) >= g_level.load(std::memory_order_relaxed);
}

void write(Level level, const std::string& message) {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t seconds = system_clock::to_time_t(now);
    const auto millis = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;

    std::tm local{};
    localtime_r(&seconds, &local);
    char time_buf[16];
    std::strftime(time_buf, sizeof time_buf, "%H:%M:%S", &local);

    const unsigned thread = thread_number();
    std::lock_guard<std::mutex> lock(g_mutex);
    std::fprintf(stderr, "%s.%03d %-5s [t%u] %s\n", time_buf, static_cast<int>(millis),
                 level_name(level), thread, message.c_str());
}

}
