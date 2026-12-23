#pragma once

#include <string>
#include <sstream>

namespace logger {

enum class Level { Debug, Info, Warn, Error };

void init(const char* argv0);
void write(Level level, const std::string& message);

void  set_min_level(Level level);
Level min_level();
bool  would_log(Level level);

std::string log_file_path();
std::string log_directory();

} // namespace logger

#define LOG_AT_LEVEL_(lvl, msg)                                          \
    do {                                                                 \
        if (::logger::would_log(lvl)) {                                  \
            std::ostringstream _log_ss_;                                 \
            _log_ss_ << msg;                                             \
            ::logger::write((lvl), _log_ss_.str());                      \
        }                                                                \
    } while (0)

#define LOG_DEBUG(msg) LOG_AT_LEVEL_(::logger::Level::Debug, msg)
#define LOG_INFO(msg)  LOG_AT_LEVEL_(::logger::Level::Info,  msg)
#define LOG_WARN(msg)  LOG_AT_LEVEL_(::logger::Level::Warn,  msg)
#define LOG_ERROR(msg) LOG_AT_LEVEL_(::logger::Level::Error, msg)
