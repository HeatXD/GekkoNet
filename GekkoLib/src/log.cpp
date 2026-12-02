#include "log.h"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const size_t MAX_MESSAGE_SIZE = 512;
static const auto REPEAT_WINDOW = std::chrono::seconds(1);

static GekkoLogCallback _callback = gekko_default_logger;
static FILE* _file = nullptr;

static char _last_message[MAX_MESSAGE_SIZE] = {};
static GekkoLogLevel _last_level = GekkoLogInfo;
static unsigned int _repeats = 0;
static std::chrono::steady_clock::time_point _window_start;

static const char* LevelName(GekkoLogLevel level)
{
    switch (level) {
    case GekkoLogError:
        return "error";
    case GekkoLogWarning:
        return "warning";
    default:
        return "info";
    }
}

static void ReportRepeats()
{
    if (_repeats == 0) {
        return;
    }

    char summary[64];
    std::snprintf(summary, sizeof(summary), "previous message repeated %u times", _repeats);
    _repeats = 0;

    if (_callback) {
        _callback(_last_level, summary);
    }
}

void Gekko::Log(GekkoLogLevel level, const char* format, ...)
{
    if (!_callback) {
        return;
    }

    char message[MAX_MESSAGE_SIZE];

    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    const auto now = std::chrono::steady_clock::now();

    if (level == _last_level && now - _window_start < REPEAT_WINDOW &&
        std::strcmp(message, _last_message) == 0) {
        _repeats++;
        return;
    }

    ReportRepeats();

    std::memcpy(_last_message, message, sizeof(message));
    _last_level = level;
    _window_start = now;

    _callback(level, message);
}

void Gekko::Fatal(const char* condition, const char* file, int line)
{
    const char* name = file;
    for (const char* c = file; *c; c++) {
        if (*c == '/' || *c == '\\') {
            name = c + 1;
        }
    }

    char message[MAX_MESSAGE_SIZE];
    std::snprintf(message, sizeof(message), "assertion failed: %s (%s:%d)", condition, name, line);

    ReportRepeats();

    if (_callback) {
        _callback(GekkoLogError, message);
    }
    else {
        DefaultLogger(GekkoLogError, message);
    }

    std::abort();
}

void Gekko::SetLogCallback(GekkoLogCallback callback)
{
    ReportRepeats();

    _callback = callback;
    _last_message[0] = '\0';
    _repeats = 0;
}

void Gekko::DefaultLogger(GekkoLogLevel level, const char* message)
{
    if (!message) {
        return;
    }

    if (level != GekkoLogInfo) {
        std::fprintf(stderr, "[GekkoNet] %s: %s\n", LevelName(level), message);
    }

    if (_file) {
        std::fprintf(_file, "[GekkoNet] %s: %s\n", LevelName(level), message);

        if (level != GekkoLogInfo) {
            std::fflush(_file);
        }
    }
}

bool Gekko::SetDefaultLoggerFile(const char* path)
{
    if (_file) {
        std::fclose(_file);
        _file = nullptr;
    }

    if (!path) {
        return true;
    }

    _file = std::fopen(path, "a");

    return _file != nullptr;
}
