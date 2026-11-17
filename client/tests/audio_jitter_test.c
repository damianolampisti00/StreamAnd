/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include "../src/audio_jitter.h"

int main(void)
{
    int lan = streamand_audio_target_base(0);
    int remote = streamand_audio_target_base(1);

    assert(lan == 4);
    assert(remote == 8);
    assert(streamand_audio_prebuffer_bytes(2048, lan) == 6144);
    assert(streamand_audio_prebuffer_bytes(2048, remote) == 12288);
    assert(streamand_audio_target_raise(lan, 0) == 6);
    assert(streamand_audio_target_raise(9, 0) == 10);
    assert(streamand_audio_target_raise(15, 1) == 16);
    assert(streamand_audio_target_decay(10, lan) == 9);
    assert(streamand_audio_target_decay(lan, lan) == lan);
    return 0;
}
