#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "common/logging/log.h"

namespace Common::Log {

static Level threshold() {
    static const Level level = [] {
        const char* v = std::getenv("RC_GPU_LOG");
        if (!v) v = std::getenv("BB_GPU_LOG");
        if (!v) return Level::Warning;
        static const char* names[] = {"trace", "debug", "info", "warning", "error", "critical", "off"};
        for (int i = 0; i < 7; ++i)
            if (!std::strcmp(v, names[i])) return Level(i);
        return Level::Warning;
    }();
    return level;
}

bool ShouldLog(Class, Level level) {
    return level >= threshold();
}

void VLog(Class log_class, Level level, const char* file, int line, const char* func,
          fmt::string_view format, fmt::format_args args) {
    if (!ShouldLog(log_class, level)) return;
    static std::mutex mutex;
    static const char* names[] = {"Trace", "Debug", "Info", "Warning", "Error", "Critical", "Off"};
    const char* base = std::strrchr(file, '/');
    std::string msg = fmt::vformat(format, args);
    std::scoped_lock lock{mutex};
    std::fprintf(stderr, "RC GPU [%u] <%s> %s:%d %s: %s\n",
                 static_cast<unsigned>(log_class),
                 names[static_cast<int>(level)],
                 base ? base + 1 : file, line, func, msg.c_str());
}

} // namespace Common::Log
