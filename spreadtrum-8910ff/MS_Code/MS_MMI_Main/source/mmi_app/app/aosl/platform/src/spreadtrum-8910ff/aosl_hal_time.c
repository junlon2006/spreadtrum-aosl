#include "os_api.h"
#include <RTOS/export/inc/threadx_os.h>
#include <stdio.h>

#include <hal/aosl_hal_time.h>

/* This BSP converts a wrapping 32-bit 32768 Hz counter to milliseconds.
 * One whole cycle is exactly 131072000 ms, so extending the converted
 * value by that period preserves the original rounding. */
#define TICK_PERIOD_MS (131072000ULL)

uint64_t aosl_hal_get_tick_ms(void)
{
  static uint32_t last_ms;
  static uint32_t wraps;
  uint32_t now;
  uint32_t epoch;

  /* Sample and update together on this single-core ThreadX target. A late
   * sample from a preempted caller must not be mistaken for another wrap.
   * Elapsed time is exact when sampled at least once per counter period. */
  TX_IRQ_SAVE_AREA
  TX_DISABLE_IRQ
  now = SCI_GetTickCount();
  if (now < last_ms) {
    ++wraps;
  }
  last_ms = now;
  epoch = wraps;
  TX_RESTORE_IRQ

  return (uint64_t)epoch * TICK_PERIOD_MS + now;
}

uint64_t aosl_hal_get_time_ms(void)
{
  /* Keep the existing uptime timebase shared with the RTC transport. */
  return aosl_hal_get_tick_ms();
}

int aosl_hal_get_time_str(char *buf, int len)
{
  if (buf == NULL || len <= 0) {
    return -1;
  }

  snprintf(buf, (size_t)len, "%llu", (unsigned long long)aosl_hal_get_tick_ms());
  return 0;
}

void aosl_hal_msleep(uint64_t ms)
{
  if (0 == ms) {
    ms = 1;
  }

  SCI_Sleep(ms);
}
