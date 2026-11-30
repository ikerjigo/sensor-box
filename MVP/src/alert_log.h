#pragma once

#include <stddef.h>

#define ALERT_LOG_MAX 32

struct AlertEntry {
  char time[16];
  char type[16];
  char message[56];
};

void alertLogAdd(const char* type, const char* message);
size_t alertLogGet(AlertEntry* out, size_t max);
