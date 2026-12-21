/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../src/h264_format.h"

static void test_annexb_helpers(void)
{
    /* Mixed 4-byte and 3-byte start codes:
     * AU 0: [SPS][PPS][SEI][IDR]
     * AU 1: [P-slice]
     * AU 2: [SPS][PPS][IDR]
     */
    const uint8_t sps[] = { 0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f };
    const uint8_t pps[] = { 0, 0, 1, 0x68, 0xce, 0x3c, 0x80 };
    const uint8_t sei[] = { 0, 0, 1, 0x06, 0x05, 0x01, 0xaa };
    const uint8_t idr[] = { 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x80 };
    const uint8_t psl[] = { 0, 0, 1, 0x41, 0x9a, 0x22, 0x11 };
    uint8_t stream[256], cfg[64];
    size_t pos = 0, n_au, cfg_len;
    streamand_h264_au aus[8];

    memcpy(stream + pos, sps, sizeof sps); pos += sizeof sps;
    memcpy(stream + pos, pps, sizeof pps); pos += sizeof pps;
    memcpy(stream + pos, sei, sizeof sei); pos += sizeof sei;
    memcpy(stream + pos, idr, sizeof idr); pos += sizeof idr;
    memcpy(stream + pos, psl, sizeof psl); pos += sizeof psl;
    memcpy(stream + pos, sps, sizeof sps); pos += sizeof sps;
    memcpy(stream + pos, pps, sizeof pps); pos += sizeof pps;
    memcpy(stream + pos, idr, sizeof idr); pos += sizeof idr;

    n_au = streamand_h264_split_aus(stream, pos, aus, 8);
    assert(n_au == 3);
    assert(aus[0].len == sizeof sps + sizeof pps + sizeof sei + sizeof idr);
    assert(aus[1].len == sizeof psl);
    assert(aus[2].len == sizeof sps + sizeof pps + sizeof idr);

    assert(streamand_h264_has_idr(aus[0].data, aus[0].len) == 1);
    assert(streamand_h264_has_idr(aus[1].data, aus[1].len) == 0);
    assert(streamand_h264_has_idr(aus[2].data, aus[2].len) == 1);

    cfg_len = streamand_h264_extract_config(aus[0].data, aus[0].len, cfg, sizeof cfg);
    assert(cfg_len == sizeof sps + sizeof pps);
    assert(memcmp(cfg, sps, sizeof sps) == 0);
    assert(memcmp(cfg + sizeof sps, pps, sizeof pps) == 0);

    /* Respect cap: only SPS fits in 10 bytes */
    cfg_len = streamand_h264_extract_config(aus[0].data, aus[0].len, cfg, 10);
    assert(cfg_len == sizeof sps);
    assert(memcmp(cfg, sps, sizeof sps) == 0);
}

static void check_detile_size(int W, int H)
{
    size_t tw = ((size_t)W + 63) / 64;
    size_t twa = (tw + 1) & ~(size_t)1;
    size_t th = ((size_t)H + 31) / 32;
    size_t cth = ((size_t)H / 2 + 31) / 32;
    size_t luma_bytes = (twa * th * 2048 + 8191) & ~(size_t)8191;
    size_t total = streamand_nv12_tiled_min_size(W, H);
    uint8_t *tiled = calloc(1, total);
    uint8_t *y_out = calloc(1, (size_t)W * (size_t)H);
    uint8_t *uv_out = calloc(1, (size_t)W * (size_t)(H / 2));
    size_t ty, tx, r, x;

    assert(tiled && y_out && uv_out);
    assert(total == luma_bytes + twa * cth * 2048);

    /* Pack unique deterministic patterns into Y and UV tiles */
    for (ty = 0; ty < th; ty++) {
        for (tx = 0; tx < tw; tx++) {
            uint8_t *tile = tiled + streamand_nv12_tile_pos(tx, ty, twa, th) * 2048;
            for (r = 0; r < 32 && ty * 32 + r < (size_t)H; r++) {
                size_t row = ty * 32 + r;
                for (x = 0; x < 64 && tx * 64 + x < (size_t)W; x++) {
                    size_t col = tx * 64 + x;
                    tile[r * 64 + x] = (uint8_t)((row * 37 + col * 13) & 0xFF);
                }
            }
        }
    }
    for (ty = 0; ty < cth; ty++) {
        for (tx = 0; tx < tw; tx++) {
            uint8_t *tile = tiled + luma_bytes + streamand_nv12_tile_pos(tx, ty, twa, cth) * 2048;
            for (r = 0; r < 32 && ty * 32 + r < (size_t)(H / 2); r++) {
                size_t row = ty * 32 + r;
                for (x = 0; x < 64 && tx * 64 + x < (size_t)W; x++) {
                    size_t col = tx * 64 + x;
                    tile[r * 64 + x] = (uint8_t)((0x55 + row * 29 + col * 7) & 0xFF);
                }
            }
        }
    }

    assert(streamand_nv12_detile(tiled, total - 1, W, H, y_out, W, uv_out, W) == -1);
    assert(streamand_nv12_detile(tiled, total, W, H, y_out, W, uv_out, W) == 0);

    for (r = 0; r < (size_t)H; r++)
        for (x = 0; x < (size_t)W; x++)
            assert(y_out[r * (size_t)W + x] == (uint8_t)((r * 37 + x * 13) & 0xFF));
    for (r = 0; r < (size_t)(H / 2); r++)
        for (x = 0; x < (size_t)W; x++)
            assert(uv_out[r * (size_t)W + x] == (uint8_t)((0x55 + r * 29 + x * 7) & 0xFF));

    free(tiled);
    free(y_out);
    free(uv_out);
}

static void test_copy_linear(void)
{
    const int W = 32, H = 16, S = 48, SH = 20;
    size_t sz = (size_t)S * (size_t)(SH + H / 2);
    uint8_t *src = calloc(1, sz);
    uint8_t y_out[32 * 16], uv_out[32 * 8];
    int r, x;

    assert(src);
    for (r = 0; r < H; r++)
        for (x = 0; x < W; x++)
            src[r * S + x] = (uint8_t)(r * 11 + x);
    for (r = 0; r < H / 2; r++)
        for (x = 0; x < W; x++)
            src[(SH + r) * S + x] = (uint8_t)(128 + r * 5 + x);

    assert(streamand_nv12_copy_linear(src, (size_t)S * (size_t)SH, W, H, S, SH, y_out, W, uv_out, W) == -1);
    assert(streamand_nv12_copy_linear(src, sz, W, H, S, SH, y_out, W, uv_out, W) == 0);
    for (r = 0; r < H; r++)
        for (x = 0; x < W; x++)
            assert(y_out[r * W + x] == (uint8_t)(r * 11 + x));
    for (r = 0; r < H / 2; r++)
        for (x = 0; x < W; x++)
            assert(uv_out[r * W + x] == (uint8_t)(128 + r * 5 + x));
    free(src);
}

int main(void)
{
    test_annexb_helpers();
    check_detile_size(720, 720);
    check_detile_size(720, 718);
    check_detile_size(320, 240);
    test_copy_linear();
    return 0;
}
