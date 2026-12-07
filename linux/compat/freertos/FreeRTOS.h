// MESHtop on Linux: the FreeRTOS critical section that src/device/logfile.cpp (3.1.49) uses, so that file builds
// unchanged. Here it is a mutex: the log is added to from several threads.
#pragma once
#include <mutex>

struct portMUX_TYPE {
  std::mutex m;
};
#define portMUX_INITIALIZER_UNLOCKED {}
#define portENTER_CRITICAL(mux) (mux)->m.lock()
#define portEXIT_CRITICAL(mux) (mux)->m.unlock()
