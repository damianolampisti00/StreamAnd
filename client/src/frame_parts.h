/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STREAMAND_FRAME_PARTS_H
#define STREAMAND_FRAME_PARTS_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define STREAMAND_FRAME_PART_MAX (8u * 1024u * 1024u)

typedef struct {
    unsigned char *data;
    size_t cap, total, next;
} streamand_frame_parts;

/* body = u32 offset, u32 total, bytes. Returns 1 complete, 0 pending, -1 bad. */
static inline int streamand_frame_parts_add(streamand_frame_parts *p,
                                             const unsigned char *body, size_t len,
                                             const unsigned char **frame, size_t *frame_len)
{
    uint32_t offset, total;
    size_t n;
    unsigned char *grown;
    if (len < 8)
        goto bad;
    offset = (uint32_t)body[0] | (uint32_t)body[1] << 8 |
             (uint32_t)body[2] << 16 | (uint32_t)body[3] << 24;
    total = (uint32_t)body[4] | (uint32_t)body[5] << 8 |
            (uint32_t)body[6] << 16 | (uint32_t)body[7] << 24;
    n = len - 8;
    if (total < 9 || total > STREAMAND_FRAME_PART_MAX || !n ||
        offset > total || n > total - offset)
        goto bad;
    if (!offset) {
        if (total > p->cap) {
            grown = realloc(p->data, total);
            if (!grown)
                goto bad;
            p->data = grown;
            p->cap = total;
        }
        p->total = total;
        p->next = 0;
    }
    if (total != p->total || offset != p->next)
        goto bad;
    memcpy(p->data + offset, body + 8, n);
    p->next += n;
    if (p->next != p->total)
        return 0;
    *frame = p->data;
    *frame_len = p->total;
    p->total = p->next = 0;
    return 1;
bad:
    p->total = p->next = 0;
    return -1;
}

static inline void streamand_frame_parts_free(streamand_frame_parts *p)
{
    free(p->data);
    p->data = NULL;
    p->cap = p->total = p->next = 0;
}

#endif
