// startup.h - [Startup] and [Unlocks] (Startup.cpp), driven by ConvictionSystem.cpp.
#pragma once

// Logs one line; opens the log first if the worker has not yet (ConvictionSystem.cpp).
void SystemLog(const char* fmt, ...);

namespace startup {
void Install(const char* ini);  // DllMain: checks every site, applies what is on
void Report();                  // worker: logs what Install found
void Reload();                  // ConvictionReload: live keys on / off, one log line
}  // namespace startup
