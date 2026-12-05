/* Copyright (c) 2026 bhgv
 * EN: Build-time limits for complete Styx messages, including the header.
 * RU: Пределы сборки для полного сообщения Styx вместе с заголовком.
 */
#ifndef STYX_MSIZE_H
#define STYX_MSIZE_H

#define STYX_MIN_MSIZE 256U /* Minimum version offer and initial client buffer in bytes. */
#define STYX_MAX_MSIZE (8UL * 1024UL * 1024UL) /* Maximum configurable message in bytes. */

#endif
