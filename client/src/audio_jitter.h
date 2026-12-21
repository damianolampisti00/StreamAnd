/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STREAMAND_AUDIO_JITTER_H
#define STREAMAND_AUDIO_JITTER_H

#include <stddef.h>
#include <stdint.h>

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

/* Linear stereo S16 resampler using Q16 position and Q15 fraction (no float,
 * no libm, no signed 32-bit overflow even at full-scale deltas). Caller must
 * provide at least n_in + 1 stereo frames in `in`. */
static inline void streamand_audio_resample_s16(int16_t *out, size_t n_out, const int16_t *in, size_t n_in)
{
    uint32_t step, pos = 0;
    size_t k;
    if (!n_out)
        return;
    step = (uint32_t)(((uint64_t)n_in << 16) / n_out);
    for (k = 0; k < n_out; k++) {
        size_t i = pos >> 16;
        int32_t f = (int32_t)((pos & 0xFFFFu) >> 1);
        int32_t l0 = in[2 * i], l1 = in[2 * i + 2];
        int32_t r0 = in[2 * i + 1], r1 = in[2 * i + 3];
        out[2 * k] = (int16_t)(l0 + ((l1 - l0) * f) / 32768);
        out[2 * k + 1] = (int16_t)(r0 + ((r1 - r0) * f) / 32768);
        pos += step;
    }
}

static inline size_t streamand_audio_declick_frames(int rate)
{
    size_t n;
    if (rate <= 0)
        return 0;
    n = (size_t)rate * 5 / 1000;
    return n > 0 ? n : 1;
}

static inline void streamand_audio_fade_out_s16(int16_t *pcm, size_t frames, size_t fade_frames)
{
    size_t n = frames < fade_frames ? frames : fade_frames;
    size_t base, k;
    if (!n)
        return;
    base = frames - n;
    for (k = 0; k < n; k++) {
        int32_t gain = (int32_t)(n - 1 - k);
        pcm[2 * (base + k)] = (int16_t)((int32_t)pcm[2 * (base + k)] * gain / (int32_t)n);
        pcm[2 * (base + k) + 1] = (int16_t)((int32_t)pcm[2 * (base + k) + 1] * gain / (int32_t)n);
    }
}

static inline void streamand_audio_fade_in_s16(int16_t *pcm, size_t frames, size_t fade_frames)
{
    size_t n = frames < fade_frames ? frames : fade_frames;
    size_t k;
    if (!n)
        return;
    for (k = 0; k < n; k++) {
        int32_t gain = (int32_t)k;
        pcm[2 * k] = (int16_t)((int32_t)pcm[2 * k] * gain / (int32_t)n);
        pcm[2 * k + 1] = (int16_t)((int32_t)pcm[2 * k + 1] * gain / (int32_t)n);
    }
}

#endif
