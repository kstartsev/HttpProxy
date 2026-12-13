#pragma once

#include <sstream>
#include <string>

namespace logger {
enum class Level { Debug = 0, Info = 1, Notice = 2, Warn = 3, Error = 4 };

void set_level(Level level);
bool enabled(Level level);
void write(Level level, const std::string& message);

}

#define LOG_AT(level, expr)                          \
    do {                                             \
        if (::logger::enabled(level)) {              \
            std::ostringstream log_stream_;          \
            log_stream_ << expr;                     \
            ::logger::write(level, log_stream_.str()); \
        }                                            \
    } while (0)

#define LOG_DEBUG(expr) LOG_AT(::logger::Level::Debug, expr)
#define LOG_INFO(expr) LOG_AT(::logger::Level::Info, expr)
#define LOG_WARN(expr) LOG_AT(::logger::Level::Warn, expr)
#define LOG_ERROR(expr) LOG_AT(::logger::Level::Error, expr)

#define LOG_NOTICE(expr) LOG_AT(::logger::Level::Notice, expr)
