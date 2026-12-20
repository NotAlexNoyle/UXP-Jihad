/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Jihad Browser (T-695): JIHAD_SEEK_TRACE in the environment (device rounds only) writes a seek's steps, each with its
// time (ms since the epoch, as cubeb_pulse.c's JIHAD_AUDIO_TRACE lines), to stderr, the daemon's log: where a seek's
// time goes (the request, the pipeline's reset, each track's demuxer seek, each sample decoded up to the target, the
// seek task's end, the seeked event's dispatch). MOZ_LOG is compiled out of this release build (Logging.h:
// MOZ_LOGGING_ENABLED is 1 under DEBUG only). Off, one cached getenv a call and nothing written.

#ifndef JihadSeekTrace_h_
#define JihadSeekTrace_h_

#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

static inline bool JihadSeekTraceOn()
{
  static int sOn = -1;
  if (sOn < 0) {
    sOn = getenv("JIHAD_SEEK_TRACE") ? 1 : 0;
  }
  return sOn == 1;
}

static inline long long JihadSeekMs()
{
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

#define JIHAD_SEEK(fmt, ...)                                                    \
  do {                                                                          \
    if (JihadSeekTraceOn()) {                                                   \
      fprintf(stderr, "[jihad-seek] at %lld " fmt "\n", JihadSeekMs(), ##__VA_ARGS__); \
    }                                                                           \
  } while (0)

#endif // JihadSeekTrace_h_
