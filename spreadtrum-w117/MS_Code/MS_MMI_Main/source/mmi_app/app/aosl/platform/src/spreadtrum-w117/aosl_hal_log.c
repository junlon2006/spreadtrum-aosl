#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <RTOS/export/inc/os_api.h>

#include <hal/aosl_hal_log.h>
#include <hal/aosl_hal_memory.h>

/* Leave room for the BSP trace prefix and terminating NUL. */
#define TRACE_CHUNK_BYTES 192
#define FORMAT_BUFFER_MAX 1024

static void trace_chunks(const char *text, size_t len, char *chunk)
{
  while (len > TRACE_CHUNK_BYTES) {
    size_t n = TRACE_CHUNK_BYTES;
    /* Start the next record at a UTF-8 character boundary. */
    while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) {
      --n;
    }
    if (n == 0) {
      n = TRACE_CHUNK_BYTES; /* Make progress even on invalid input. */
    }
    memcpy(chunk, text, n);
    chunk[n] = '\0';
    SCI_TRACE_LOW("%s", chunk);
    text += n;
    len -= n;
  }
  SCI_TRACE_LOW("%s", text);
}

/* Keep the scratch buffer off the stack for short, preformatted RTC logs. */
static __attribute__((noinline)) void trace_long_text(const char *text, size_t len)
{
  char chunk[TRACE_CHUNK_BYTES + 1];
  trace_chunks(text, len, chunk);
}

int aosl_spreadtrum_log_write(const char *text)
{
  size_t len;
  if (text == NULL) {
    return -1;
  }
  len = strlen(text);
  if (len > INT_MAX) {
    return -1;
  }
  if (len > TRACE_CHUNK_BYTES) {
    trace_long_text(text, len);
  } else if (len > 0) {
    SCI_TRACE_LOW("%s", text);
  }
  return (int)len;
}

int aosl_hal_printf(const char *format, va_list args)
{
  char buffer[TRACE_CHUNK_BYTES + 1];
  char *full;
  va_list copy;
  int len;
  int written;

  if (format == NULL) {
    return -1;
  }
  va_copy(copy, args);
  len = vsnprintf(buffer, sizeof(buffer), format, copy);
  va_end(copy);
  if (len < 0 || len >= FORMAT_BUFFER_MAX) {
    return -1;
  }
  if (len <= TRACE_CHUNK_BYTES) {
    if (len > 0) {
      SCI_TRACE_LOW("%s", buffer);
    }
    return len;
  }

  /* Only long AOSL format strings need a second pass. Reuse the first
   * buffer for trace chunks and keep allocation bounded on low-memory RTOS. */
  full = aosl_hal_malloc((size_t)len + 1);
  if (full == NULL) {
    return -1;
  }
  written = vsnprintf(full, (size_t)len + 1, format, args);
  if (written == len) {
    trace_chunks(full, (size_t)len, buffer);
  }
  aosl_hal_free(full);
  return written == len ? len : -1;
}
