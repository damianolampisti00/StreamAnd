/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <limits.h>
#include "../src/audio_jitter.h"

int main(void)
{
    int lan = streamand_audio_target_base(0);
    int remote = streamand_audio_target_base(1);
    int16_t in[2 * 513], out[2 * 512];
    int16_t extreme_in[4] = { INT16_MIN, INT16_MAX, INT16_MAX, INT16_MIN };
    int16_t extreme_out[2 * 8];
    int16_t fade[2 * 10];
    size_t i;

    assert(lan == 4);
    assert(remote == 8);
    assert(streamand_audio_prebuffer_bytes(2048, lan) == 6144);
    assert(streamand_audio_prebuffer_bytes(2048, remote) == 12288);
    assert(streamand_audio_target_raise(lan, 0) == 6);
    assert(streamand_audio_target_raise(9, 0) == 10);
    assert(streamand_audio_target_raise(15, 1) == 16);
    assert(streamand_audio_target_decay(10, lan) == 9);
    assert(streamand_audio_target_decay(lan, lan) == lan);

    /* Unity ratio */
    for (i = 0; i < 513; i++) {
        in[2 * i] = (int16_t)(i * 10);
        in[2 * i + 1] = (int16_t)(-(int)i * 7);
    }
    streamand_audio_resample_s16(out, 512, in, 512);
    for (i = 0; i < 512; i++) {
        assert(out[2 * i] == in[2 * i]);
        assert(out[2 * i + 1] == in[2 * i + 1]);
    }

    /* Slight stretch (-1%) and compress (+1%) */
    streamand_audio_resample_s16(out, 512, in, 507);
    assert(out[0] == in[0]);
    assert(out[2 * 511] >= in[2 * 505] && out[2 * 511] <= in[2 * 507]);
    streamand_audio_resample_s16(out, 507, in, 512);
    assert(out[0] == in[0]);
    assert(out[2 * 506] >= in[2 * 510] && out[2 * 506] <= in[2 * 512]);

    /* Full-scale extremes: must not overflow 32-bit signed arithmetic */
    streamand_audio_resample_s16(extreme_out, 8, extreme_in, 1);
    assert(extreme_out[0] == INT16_MIN && extreme_out[1] == INT16_MAX);
    assert(extreme_out[2 * 4] >= -1 && extreme_out[2 * 4] <= 1);
    assert(extreme_out[2 * 7] > 0 && extreme_out[2 * 7 + 1] < 0);

    /* De-click helpers */
    assert(streamand_audio_declick_frames(48000) == 240);
    assert(streamand_audio_declick_frames(0) == 0);
    assert(streamand_audio_declick_frames(100) == 1);

    for (i = 0; i < 10; i++) {
        fade[2 * i] = 1000;
        fade[2 * i + 1] = -1000;
    }
    streamand_audio_fade_out_s16(fade, 10, 4);
    assert(fade[2 * 5] == 1000 && fade[2 * 5 + 1] == -1000);
    assert(fade[2 * 9] == 0 && fade[2 * 9 + 1] == 0);

    for (i = 0; i < 10; i++) {
        fade[2 * i] = 1000;
        fade[2 * i + 1] = -1000;
    }
    streamand_audio_fade_in_s16(fade, 10, 4);
    assert(fade[0] == 0 && fade[1] == 0);
    assert(fade[2 * 4] == 1000 && fade[2 * 4 + 1] == -1000);

    return 0;
}
