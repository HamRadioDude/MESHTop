// Include this LAST in a file that prints: `Serial` then means the tee that also keeps the log for the SD card.
#pragma once
#include "device/logfile.h"
#undef Serial
#define Serial ::logfile::tee
