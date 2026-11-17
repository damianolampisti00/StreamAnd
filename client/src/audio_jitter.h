/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STREAMAND_AUDIO_JITTER_H
#define STREAMAND_AUDIO_JITTER_H

#include <stddef.h>

static inline int streamand_audio_target_base(int remote)
{
    return remote ? 8 : 4;
}

static inline int streamand_audio_target_raise(int target, int remote)
{
    int maximum = remote ? 16 : 10;
    target += 2;
    return target > maximum ? maximum : target;
}

static inline int streamand_audio_target_decay(int target, int base)
{
    return target > base ? target - 1 : target;
}

static inline size_t streamand_audio_prebuffer_bytes(size_t fragment, int target)
{
    return fragment * (size_t)target * 3 / 4;
}

#endif
