/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Pure-C OpenMAX IL hardware H.264 decoder wrapper for BlackBerry 10
 * (Qualcomm OMX.qcom.video.decoder.avc loaded dynamically via dlopen).
 */
#ifndef STREAMAND_OMX_H264_H
#define STREAMAND_OMX_H264_H

#include <stddef.h>
#include <stdint.h>

typedef struct omx_h264 omx_h264_t;

typedef void (*omx_h264_frame_cb)(const uint8_t *data, size_t size,
                                  int w, int h, int stride, int slice,
                                  unsigned color_fmt, void *user);

/* Returns 1 if libOmxCore.so and required symbols can be loaded, else 0. */
int omx_h264_available(void);

/* Open the hardware AVC decoder for w x h @ fps. Returns NULL on failure. */
omx_h264_t *omx_h264_open(int w, int h, int fps, omx_h264_frame_cb cb, void *user);

/* Feed one Annex-B access unit.
 * Returns 0 on success, 1 while waiting for initial SPS/PPS+IDR, -1 on error. */
int omx_h264_feed(omx_h264_t *d, const uint8_t *au, size_t len, uint64_t ts_us);

/* Non-zero if a reconfiguration failed and the decoder should be reopened. */
int omx_h264_broken(const omx_h264_t *d);

/* Safe to call with NULL. */
void omx_h264_close(omx_h264_t *d);

#endif
