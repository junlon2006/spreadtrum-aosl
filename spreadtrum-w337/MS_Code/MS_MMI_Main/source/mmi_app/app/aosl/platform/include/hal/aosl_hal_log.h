/***************************************************************************
 * Module:	log hal definitions.
 *
 * Copyright © 2025 Agora
 * This file is part of AOSL, an open source project.
 * Licensed under the Apache License, Version 2.0, with certain conditions.
 * Refer to the "LICENSE" file in the root directory for more information.
 ***************************************************************************/
#ifndef __AOSL_HAL_LOG_H__
#define __AOSL_HAL_LOG_H__

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Write preformatted text verbatim. Returns bytes submitted to the trace
 * macro or -1 on error. The BSP can independently filter trace records. */
int aosl_spreadtrum_log_write(const char *text);

/**
 * @brief print formatted output
 * @param format format string
 * @param args variable arguments list
 * @return bytes submitted to the trace macro, or -1 on error
 */
int aosl_hal_printf(const char *format, va_list args);

#ifdef __cplusplus
}
#endif

#endif