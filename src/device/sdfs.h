// The memory card's file system object: SPI on the CrowPanel 7" (ESP32-S3), SDMMC on the ESP32-P4 panels.
#pragma once
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32P4
#include <SD_MMC.h>
#define SDFS SD_MMC
#else
#include <SD.h>
#define SDFS SD
#endif
