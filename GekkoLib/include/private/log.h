#pragma once

#include "gekkonet.h"

namespace Gekko {
    void Log(GekkoLogLevel level, const char* format, ...);

    [[noreturn]] void Fatal(const char* condition, const char* file, int line);

    void SetLogCallback(GekkoLogCallback callback);

    void DefaultLogger(GekkoLogLevel level, const char* message);

    bool SetDefaultLoggerFile(const char* path);
}

#define GEKKO_ASSERT(condition) \
    do { if (!(condition)) Gekko::Fatal(#condition, __FILE__, __LINE__); } while (0)
