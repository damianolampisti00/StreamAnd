/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../src/frame_parts.h"

static void put32(unsigned char *p, uint32_t n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
    p[2] = (unsigned char)(n >> 16);
    p[3] = (unsigned char)(n >> 24);
}

int main(void)
{
    unsigned char source[10000], part[4096 + 8];
    const unsigned char *frame = NULL;
    size_t frame_len = 0, offset, n, i;
    streamand_frame_parts p = {0};
    int rc;

    for (i = 0; i < sizeof source; i++)
        source[i] = (unsigned char)(i * 37u);
    for (offset = 0; offset < sizeof source; offset += 4096) {
        n = sizeof source - offset;
        if (n > 4096)
            n = 4096;
        put32(part, (uint32_t)offset);
        put32(part + 4, sizeof source);
        memcpy(part + 8, source + offset, n);
        rc = streamand_frame_parts_add(&p, part, n + 8, &frame, &frame_len);
        assert(rc == (offset + n == sizeof source ? 1 : 0));
    }
    assert(frame_len == sizeof source);
    assert(memcmp(frame, source, sizeof source) == 0);

    put32(part, 4096); /* a nonzero first offset is rejected */
    put32(part + 4, sizeof source);
    assert(streamand_frame_parts_add(&p, part, 9, &frame, &frame_len) == -1);
    streamand_frame_parts_free(&p);
    puts("frame part assembly: ok");
    return 0;
}
