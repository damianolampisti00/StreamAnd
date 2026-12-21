/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Pure-C helpers for Annex-B H.264 access units and Qualcomm OpenMAX IL
 * tiled/linear NV12 output buffers (no Qt, no external dependencies).
 *
 * Tile order and buffer sizing match bb10-skills/samples/video/VideoFormat.cpp.
 */
#ifndef STREAMAND_H264_FORMAT_H
#define STREAMAND_H264_FORMAT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define STREAMAND_OMX_COLOR_TILED_NV12  0x7f000004u /* QOMX_COLOR_FormatYUV420PackedSemiPlanar64x32Tile2m8ka */
#define STREAMAND_OMX_COLOR_LINEAR_NV12 21u         /* OMX_COLOR_FormatYUV420SemiPlanar */

typedef struct {
    const uint8_t *data;
    size_t len;
} streamand_h264_au;

/* Split an Annex-B byte stream into access units. A new AU starts when a slice
 * (NAL 1 or 5) has already been seen and the next NAL is 1, 5, 6, 7, 8, or 9.
 * Returns the number of access units written to `out` (at most `max_out`). */
static inline size_t streamand_h264_split_aus(const uint8_t *buf, size_t len,
                                              streamand_h264_au *out, size_t max_out)
{
    size_t i, au_start = 0, count = 0;
    int started = 0, have_slice = 0;
    if (!buf || len < 4 || !out || !max_out)
        return 0;
    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            size_t nal_start = (i > 0 && buf[i - 1] == 0) ? i - 1 : i;
            int nal_type = buf[i + 3] & 31;
            if (!started) {
                au_start = nal_start;
                started = 1;
            } else if (have_slice && (nal_type == 1 || nal_type == 5 || nal_type == 6 ||
                                      nal_type == 7 || nal_type == 8 || nal_type == 9)) {
                out[count].data = buf + au_start;
                out[count].len = nal_start - au_start;
                count++;
                if (count == max_out)
                    return count;
                au_start = nal_start;
                have_slice = 0;
            }
            if (nal_type == 1 || nal_type == 5)
                have_slice = 1;
            i += 2;
        }
    }
    if (started && count < max_out) {
        out[count].data = buf + au_start;
        out[count].len = len - au_start;
        count++;
    }
    return count;
}

/* Copy all SPS (7) and PPS (8) NAL units (with start codes) into `out`,
 * stopping before overflowing `cap`. Returns bytes written. */
static inline size_t streamand_h264_extract_config(const uint8_t *buf, size_t len,
                                                   uint8_t *out, size_t cap)
{
    size_t i, prev_start = 0, written = 0;
    int prev_type = -1;
    if (!buf || len < 4 || !out || !cap)
        return 0;
    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            size_t nal_start = (i > 0 && buf[i - 1] == 0) ? i - 1 : i;
            int nal_type = buf[i + 3] & 31;
            if (prev_type == 7 || prev_type == 8) {
                size_t nal_len = nal_start - prev_start;
                if (written + nal_len > cap)
                    return written;
                memcpy(out + written, buf + prev_start, nal_len);
                written += nal_len;
            }
            prev_start = nal_start;
            prev_type = nal_type;
            i += 2;
        }
    }
    if (prev_type == 7 || prev_type == 8) {
        size_t nal_len = len - prev_start;
        if (written + nal_len <= cap) {
            memcpy(out + written, buf + prev_start, nal_len);
            written += nal_len;
        }
    }
    return written;
}

/* Returns 1 if the Annex-B buffer contains an IDR slice (NAL type 5). */
static inline int streamand_h264_has_idr(const uint8_t *buf, size_t len)
{
    size_t i;
    if (!buf || len < 4)
        return 0;
    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            if ((buf[i + 3] & 31) == 5)
                return 1;
            i += 2;
        }
    }
    return 0;
}

/* Qualcomm 64x32 Tile2m8ka tile index inside a plane. */
static inline size_t streamand_nv12_tile_pos(size_t x, size_t y, size_t w, size_t h)
{
    size_t f = x + (y & ~(size_t)1) * w;
    if (y & 1)
        f += (x & ~(size_t)3) + 2;
    else if ((h & 1) == 0 || y != h - 1)
        f += (x + 2) & ~(size_t)3;
    return f;
}

/* Minimum byte size of a Qualcomm tiled NV12 buffer for width x height. */
static inline size_t streamand_nv12_tiled_min_size(int width, int height)
{
    size_t w, h, tw, twa, th, cth, luma;
    if (width <= 0 || height <= 0 || (height & 1) != 0)
        return 0;
    w = (size_t)width;
    h = (size_t)height;
    tw = (w + 63) / 64;
    twa = (tw + 1) & ~(size_t)1;
    th = (h + 31) / 32;
    cth = (h / 2 + 31) / 32;
    luma = (twa * th * 2048 + 8191) & ~(size_t)8191;
    return luma + twa * cth * 2048;
}

/* De-tile Qualcomm tiled NV12 into linear Y and interleaved UV planes.
 * Returns 0 on success, -1 on invalid arguments or truncated buffer. */
static inline int streamand_nv12_detile(const uint8_t *src, size_t src_len,
                                        int width, int height,
                                        uint8_t *y_dst, int y_stride,
                                        uint8_t *uv_dst, int uv_stride)
{
    size_t W, H, tw, twa, th, cth, luma_bytes;
    int p;
    if (!src || !y_dst || !uv_dst || width <= 0 || height <= 0 || (height & 1) != 0)
        return -1;
    if (y_stride < width || uv_stride < width)
        return -1;
    W = (size_t)width;
    H = (size_t)height;
    tw = (W + 63) / 64;
    twa = (tw + 1) & ~(size_t)1;
    th = (H + 31) / 32;
    cth = (H / 2 + 31) / 32;
    luma_bytes = (twa * th * 2048 + 8191) & ~(size_t)8191;
    if (src_len < luma_bytes + twa * cth * 2048)
        return -1;
    for (p = 0; p < 2; p++) {
        size_t rows = p ? H / 2 : H;
        size_t tile_rows = p ? cth : th;
        const uint8_t *plane = src + (p ? luma_bytes : 0);
        uint8_t *dst = p ? uv_dst : y_dst;
        size_t stride = (size_t)(p ? uv_stride : y_stride);
        size_t ty, tx, r;
        for (ty = 0; ty < tile_rows; ty++) {
            for (tx = 0; tx < tw; tx++) {
                const uint8_t *tile = plane + streamand_nv12_tile_pos(tx, ty, twa, tile_rows) * 2048;
                size_t n = W - tx * 64 < 64 ? W - tx * 64 : 64;
                for (r = 0; r < 32 && ty * 32 + r < rows; r++)
                    memcpy(dst + (ty * 32 + r) * stride + tx * 64, tile + r * 64, n);
            }
        }
    }
    return 0;
}

/* Copy plain linear NV12 (OMX_COLOR_FormatYUV420SemiPlanar) into caller planes.
 * Chroma starts at stride * slice_height. Returns 0 on success, -1 on error. */
static inline int streamand_nv12_copy_linear(const uint8_t *src, size_t src_len,
                                             int width, int height,
                                             int stride, int slice_height,
                                             uint8_t *y_dst, int y_stride,
                                             uint8_t *uv_dst, int uv_stride)
{
    size_t W, H, s, sh, chroma_off, uv_rows, need, r;
    if (!src || !y_dst || !uv_dst || width <= 0 || height <= 0 || (height & 1) != 0)
        return -1;
    if (stride < width || slice_height < height || y_stride < width || uv_stride < width)
        return -1;
    W = (size_t)width;
    H = (size_t)height;
    s = (size_t)stride;
    sh = (size_t)slice_height;
    uv_rows = H / 2;
    chroma_off = s * sh;
    need = chroma_off + (uv_rows - 1) * s + W;
    if (src_len < need)
        return -1;
    for (r = 0; r < H; r++)
        memcpy(y_dst + r * (size_t)y_stride, src + r * s, W);
    for (r = 0; r < uv_rows; r++)
        memcpy(uv_dst + r * (size_t)uv_stride, src + chroma_off + r * s, W);
    return 0;
}

#endif
