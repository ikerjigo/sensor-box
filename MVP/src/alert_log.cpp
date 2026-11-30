#include <Arduino.h>
#include "alert_log.h"

static AlertEntry alertLog[ALERT_LOG_MAX];
static uint8_t alertLogHead = 0;
static uint8_t alertLogCount = 0;

void alertLogAdd(const char* type, const char* message) {
  AlertEntry& entry = alertLog[alertLogHead];

  uint32_t seconds = millis() / 1000;
  snprintf(entry.time, sizeof(entry.time), "%02lu:%02lu:%02lu",
           (unsigned long)((seconds / 3600) % 24),
           (unsigned long)((seconds / 60) % 60),
           (unsigned long)(seconds % 60));

  snprintf(entry.type, sizeof(entry.type), "%s", type ? type : "");
  snprintf(entry.message, sizeof(entry.message), "%s", message ? message : "");

  alertLogHead = (alertLogHead + 1) % ALERT_LOG_MAX;
  if (alertLogCount < ALERT_LOG_MAX) {
    alertLogCount++;
  }
}

size_t alertLogGet(AlertEntry* out, size_t max) {
  if (out == nullptr || max == 0) {
    return 0;
  }

  size_t count = alertLogCount < max ? alertLogCount : max;
  for (size_t i = 0; i < count; i++) {
    out[i] = alertLog[(alertLogHead - alertLogCount + i + ALERT_LOG_MAX) % ALERT_LOG_MAX];
  }
  return count;
}
