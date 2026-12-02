#pragma once

#include "gekkonet.h"

namespace Gekko {
    void Log(GekkoLogLevel level, const char* format, ...);

    void SetLogCallback(GekkoLogCallback callback);

    void DefaultLogger(GekkoLogLevel level, const char* message);

    bool SetDefaultLoggerFile(const char* path);
}
