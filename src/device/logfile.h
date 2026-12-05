// The log, kept for the SD card as well as sent over USB (v3.1.49).
//
// Everything the panel prints goes through logfile::tee: on to the USB serial port as before, and into a buffer
// in PSRAM. The card task writes that buffer to /scopething/logs on the SD card every few seconds, and the
// settings page hands the file out, so a log can be had without a serial cable.
//
// Files that print include "device/serial_log.h" as their LAST include: it makes `Serial` mean the tee.
// This file itself must not be confused with it: logfile.cpp talks to the real port.
#pragma once
#include <Arduino.h>

namespace logfile {

constexpr size_t BUF = 32 * 1024;  // two of these in PSRAM: one being filled, one being written to the card

void wanted(bool on);   // the setting "Keep a log on the SD card" (on until the settings are read, so the start-up lines are kept)
void cardThere(bool ok);  // the card has been looked for: without one nothing is kept
bool keeping();

void add(const uint8_t *b, size_t n);  // any task
// Card task: the lines waiting to be written. False when there is nothing. `lost` = bytes that did not fit since last time.
bool take(const char *&data, size_t &n, size_t &lost);
bool due(uint32_t nowMs);  // card task: is it time to write?
void askFlush();           // settings page: write what is waiting now
uint32_t flushCount();     // goes up each time the card task has dealt with a flush
void flushed();

class Tee : public Print {
 public:
  void begin(unsigned long baud);
  void setTxBufferSize(size_t n);
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *b, size_t n) override;
  using Print::write;
};
extern Tee tee;

}  // namespace logfile
