/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Hardware H.264 decoder for BlackBerry 10 using Qualcomm's OpenMAX IL core
 * (/base/lib/libOmxCore.so, component OMX.qcom.video.decoder.avc).
 *
 * Verified on Q10 (MSM8960): after SetParameter(in def), Qualcomm overrides
 * nBufferSize (e.g. 777600 B for 720x720), so GetParameter(in def) MUST be
 * re-read before OMX_AllocateBuffer. Output is TiledNV12 (0x7f000004).
 */
#include "omx_h264.h"

#include <bps/bps.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_IVCommon.h>
#include <OMX_Video.h>
#include "h264_format.h"
#include "net.h"

#define OMX_MAX_BUFFERS 40
#define OMX_MAX_LOGGED_ERRS 5

#define INIT_OMX(x) do { \
    memset(&(x), 0, sizeof(x)); \
    (x).nSize = sizeof(x); \
    (x).nVersion.s.nVersionMajor = 1; \
    (x).nVersion.s.nVersionMinor = 1; \
    (x).nVersion.s.nRevision = 2; \
} while (0)

typedef OMX_ERRORTYPE (*omx_init_fn)(void);
typedef OMX_ERRORTYPE (*omx_get_handle_fn)(OMX_HANDLETYPE *, OMX_STRING, OMX_PTR, OMX_CALLBACKTYPE *);
typedef OMX_ERRORTYPE (*omx_free_handle_fn)(OMX_HANDLETYPE);

static struct {
    pthread_mutex_t mu;
    void *lib;
    omx_init_fn init, deinit;
    omx_get_handle_fn get_handle;
    omx_free_handle_fn free_handle;
} g_core = { PTHREAD_MUTEX_INITIALIZER };

static int load_core(void)
{
    void *lib;
    pthread_mutex_lock(&g_core.mu);
    if (g_core.lib) {
        pthread_mutex_unlock(&g_core.mu);
        return 1;
    }
    lib = dlopen("/base/lib/libOmxCore.so", RTLD_NOW);
    if (!lib)
        lib = dlopen("libOmxCore.so", RTLD_NOW);
    if (!lib) {
        pthread_mutex_unlock(&g_core.mu);
        return 0;
    }
    g_core.init = (omx_init_fn)dlsym(lib, "OMX_Init");
    g_core.deinit = (omx_init_fn)dlsym(lib, "OMX_Deinit");
    g_core.get_handle = (omx_get_handle_fn)dlsym(lib, "OMX_GetHandle");
    g_core.free_handle = (omx_free_handle_fn)dlsym(lib, "OMX_FreeHandle");
    if (!g_core.init || !g_core.deinit || !g_core.get_handle || !g_core.free_handle) {
        dlclose(lib);
        pthread_mutex_unlock(&g_core.mu);
        return 0;
    }
    g_core.lib = lib;
    pthread_mutex_unlock(&g_core.mu);
    return 1;
}

int omx_h264_available(void)
{
    return load_core();
}

struct omx_h264 {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t out_th;
    int out_started;

    OMX_HANDLETYPE handle;
    int inited;
    OMX_U32 in_port, out_port;
    OMX_BUFFERHEADERTYPE *in_hdrs[OMX_MAX_BUFFERS];
    OMX_BUFFERHEADERTYPE *out_hdrs[OMX_MAX_BUFFERS];
    int nin_b, nout_b;

    OMX_BUFFERHEADERTYPE *free_in[OMX_MAX_BUFFERS];
    int nfree_in;
    OMX_BUFFERHEADERTYPE *filled[OMX_MAX_BUFFERS];
    int filled_rd, filled_wr, filled_n;

    int state;
    int out_disabled, out_enabled, port_changed;
    unsigned port_index;
    int reconfiguring, stopping, broken;
    int cfg_sent, first_unit, errors;

    int out_w, out_h, out_stride, out_slice;
    unsigned out_color, out_bytes;

    omx_h264_frame_cb cb;
    void *user;
};

static void add_ms(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static OMX_ERRORTYPE on_event(OMX_HANDLETYPE h, OMX_PTR app, OMX_EVENTTYPE event,
                              OMX_U32 d1, OMX_U32 d2, OMX_PTR extra)
{
    omx_h264_t *d = (omx_h264_t *)app;
    (void)h;
    (void)extra;
    pthread_mutex_lock(&d->mu);
    if (event == OMX_EventCmdComplete) {
        if (d1 == OMX_CommandStateSet)
            d->state = (int)d2;
        else if (d1 == OMX_CommandPortDisable && d2 == d->out_port)
            d->out_disabled = 1;
        else if (d1 == OMX_CommandPortEnable && d2 == d->out_port)
            d->out_enabled = 1;
    } else if (event == OMX_EventPortSettingsChanged && d1 == d->out_port) {
        d->port_changed = 1;
        d->port_index = (unsigned)d2;
    } else if (event == OMX_EventError) {
        if (++d->errors <= OMX_MAX_LOGGED_ERRS)
            logmsg("omx h264 error: 0x%x (%u)\n", (unsigned)d1, (unsigned)d2);
    }
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_emptied(OMX_HANDLETYPE h, OMX_PTR app, OMX_BUFFERHEADERTYPE *hdr)
{
    omx_h264_t *d = (omx_h264_t *)app;
    (void)h;
    pthread_mutex_lock(&d->mu);
    if (d->nfree_in < OMX_MAX_BUFFERS)
        d->free_in[d->nfree_in++] = hdr;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_filled(OMX_HANDLETYPE h, OMX_PTR app, OMX_BUFFERHEADERTYPE *hdr)
{
    omx_h264_t *d = (omx_h264_t *)app;
    (void)h;
    pthread_mutex_lock(&d->mu);
    if (d->filled_n < OMX_MAX_BUFFERS) {
        d->filled[d->filled_wr] = hdr;
        d->filled_wr = (d->filled_wr + 1) % OMX_MAX_BUFFERS;
        d->filled_n++;
    }
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return OMX_ErrorNone;
}

static int wait_state(omx_h264_t *d, int want, int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&d->mu);
    while (d->state != want && !d->stopping) {
        if (pthread_cond_timedwait(&d->cv, &d->mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = (d->state == want);
    pthread_mutex_unlock(&d->mu);
    return ok;
}

static int wait_flag(omx_h264_t *d, int *flag, int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&d->mu);
    while (!(*flag)) {
        if (pthread_cond_timedwait(&d->cv, &d->mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = (*flag != 0);
    pthread_mutex_unlock(&d->mu);
    return ok;
}

static int wait_output_returned(omx_h264_t *d, int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&d->mu);
    while (d->filled_n < d->nout_b) {
        if (pthread_cond_timedwait(&d->cv, &d->mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = (d->filled_n >= d->nout_b);
    pthread_mutex_unlock(&d->mu);
    return ok;
}

static int read_output_port(omx_h264_t *d)
{
    OMX_PARAM_PORTDEFINITIONTYPE def;
    INIT_OMX(def);
    def.nPortIndex = d->out_port;
    if (OMX_GetParameter(d->handle, OMX_IndexParamPortDefinition, &def) != OMX_ErrorNone)
        return -1;
    d->out_w = (int)def.format.video.nFrameWidth;
    d->out_h = (int)def.format.video.nFrameHeight;
    d->out_stride = (int)def.format.video.nStride;
    d->out_slice = (int)def.format.video.nSliceHeight;
    d->out_color = (unsigned)def.format.video.eColorFormat;
    d->nout_b = def.nBufferCountActual < OMX_MAX_BUFFERS ? (int)def.nBufferCountActual : OMX_MAX_BUFFERS;
    d->out_bytes = (unsigned)def.nBufferSize;
    logmsg("omx h264 output: %dx%d stride %d slice %d fmt 0x%x (%d x %u B)\n",
           d->out_w, d->out_h, d->out_stride, d->out_slice, d->out_color, d->nout_b, d->out_bytes);
    return 0;
}

static int allocate_output(omx_h264_t *d)
{
    int i;
    for (i = 0; i < d->nout_b; i++) {
        OMX_BUFFERHEADERTYPE *h = NULL;
        if (OMX_AllocateBuffer(d->handle, &h, d->out_port, NULL, d->out_bytes) != OMX_ErrorNone)
            return -1;
        d->out_hdrs[i] = h;
    }
    return 0;
}

static void reconfigure_output(omx_h264_t *d, unsigned index)
{
    int i, ok = 1;
    if (index == (unsigned)OMX_IndexConfigCommonOutputCrop) {
        read_output_port(d);
        return;
    }
    logmsg("omx h264 reconfiguring output (index 0x%x)\n", index);
    pthread_mutex_lock(&d->mu);
    d->reconfiguring = 1;
    d->out_disabled = d->out_enabled = 0;
    pthread_mutex_unlock(&d->mu);

    if (OMX_SendCommand(d->handle, OMX_CommandPortDisable, d->out_port, NULL) != OMX_ErrorNone)
        ok = 0;
    if (!wait_output_returned(d, 1000))
        logmsg("omx h264: output buffers not all returned in 1 s\n");
    for (i = 0; i < d->nout_b; i++) {
        if (d->out_hdrs[i]) {
            OMX_FreeBuffer(d->handle, d->out_port, d->out_hdrs[i]);
            d->out_hdrs[i] = NULL;
        }
    }
    if (!wait_flag(d, &d->out_disabled, 2000))
        ok = 0;
    pthread_mutex_lock(&d->mu);
    d->filled_rd = d->filled_wr = d->filled_n = 0;
    pthread_mutex_unlock(&d->mu);

    if (read_output_port(d) != 0)
        ok = 0;
    if (OMX_SendCommand(d->handle, OMX_CommandPortEnable, d->out_port, NULL) != OMX_ErrorNone)
        ok = 0;
    if (allocate_output(d) != 0 || !wait_flag(d, &d->out_enabled, 2000))
        ok = 0;
    pthread_mutex_lock(&d->mu);
    d->reconfiguring = 0;
    if (!ok)
        d->broken = 1;
    pthread_mutex_unlock(&d->mu);
    for (i = 0; i < d->nout_b; i++) {
        if (d->out_hdrs[i])
            OMX_FillThisBuffer(d->handle, d->out_hdrs[i]);
    }
    if (!ok)
        logmsg("omx h264: output reconfiguration failed\n");
}

static void *output_thread(void *arg)
{
    omx_h264_t *d = (omx_h264_t *)arg;
    bps_initialize();
    for (;;) {
        int do_reconf = 0, stop, reconf;
        unsigned idx = 0;
        OMX_BUFFERHEADERTYPE *hdr = NULL;
        pthread_mutex_lock(&d->mu);
        while (!d->stopping && !d->port_changed && d->filled_n == 0)
            pthread_cond_wait(&d->cv, &d->mu);
        if (d->stopping) {
            pthread_mutex_unlock(&d->mu);
            bps_shutdown();
            return NULL;
        }
        if (d->port_changed) {
            d->port_changed = 0;
            idx = d->port_index;
            do_reconf = 1;
        } else {
            hdr = d->filled[d->filled_rd];
            d->filled_rd = (d->filled_rd + 1) % OMX_MAX_BUFFERS;
            d->filled_n--;
        }
        pthread_mutex_unlock(&d->mu);
        if (do_reconf) {
            reconfigure_output(d, idx);
            continue;
        }
        if (hdr->nFilledLen > 0 && d->cb) {
            size_t avail = hdr->nAllocLen > hdr->nOffset ? (size_t)(hdr->nAllocLen - hdr->nOffset) : 0;
            d->cb(hdr->pBuffer + hdr->nOffset, avail, d->out_w, d->out_h,
                  d->out_stride, d->out_slice, d->out_color, d->user);
        }
        pthread_mutex_lock(&d->mu);
        stop = d->stopping;
        reconf = d->reconfiguring;
        pthread_mutex_unlock(&d->mu);
        if (!stop && !reconf && !(hdr->nFlags & OMX_BUFFERFLAG_EOS))
            OMX_FillThisBuffer(d->handle, hdr);
    }
}

static OMX_BUFFERHEADERTYPE *take_free_in(omx_h264_t *d, int timeout_ms)
{
    struct timespec ts;
    OMX_BUFFERHEADERTYPE *hdr = NULL;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&d->mu);
    while (d->nfree_in == 0 && !d->stopping && !d->broken) {
        if (pthread_cond_timedwait(&d->cv, &d->mu, &ts) == ETIMEDOUT)
            break;
    }
    if (d->nfree_in > 0)
        hdr = d->free_in[--d->nfree_in];
    pthread_mutex_unlock(&d->mu);
    return hdr;
}

omx_h264_t *omx_h264_open(int w, int h, int fps, omx_h264_frame_cb cb, void *user)
{
    omx_h264_t *d;
    OMX_CALLBACKTYPE cbs = { on_event, on_emptied, on_filled };
    OMX_PORT_PARAM_TYPE pp;
    OMX_PARAM_PORTDEFINITIONTYPE di;
    OMX_VIDEO_PARAM_PORTFORMATTYPE pf;
    int i;

    if (w <= 0 || h <= 0 || fps <= 0 || !load_core())
        return NULL;
    d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->cv, NULL);
    d->state = -1;
    d->first_unit = 1;
    d->cb = cb;
    d->user = user;

    if (g_core.init() != OMX_ErrorNone) {
        logmsg("omx h264: OMX_Init failed\n");
        goto fail;
    }
    d->inited = 1;
    if (g_core.get_handle(&d->handle, (OMX_STRING)"OMX.qcom.video.decoder.avc", d, &cbs) != OMX_ErrorNone) {
        logmsg("omx h264: OMX_GetHandle failed\n");
        goto fail;
    }
    INIT_OMX(pp);
    if (OMX_GetParameter(d->handle, OMX_IndexParamVideoInit, &pp) != OMX_ErrorNone)
        goto fail;
    d->in_port = pp.nStartPortNumber;
    d->out_port = d->in_port + 1;

    INIT_OMX(di);
    di.nPortIndex = d->in_port;
    if (OMX_GetParameter(d->handle, OMX_IndexParamPortDefinition, &di) != OMX_ErrorNone)
        goto fail;
    di.format.video.nFrameWidth = (OMX_U32)w;
    di.format.video.nFrameHeight = (OMX_U32)h;
    di.format.video.xFramerate = (OMX_U32)fps << 16;
    di.format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
    if (di.nBufferSize < 128 * 1024)
        di.nBufferSize = 128 * 1024;
    if (OMX_SetParameter(d->handle, OMX_IndexParamPortDefinition, &di) != OMX_ErrorNone)
        goto fail;

    INIT_OMX(pf);
    pf.nPortIndex = d->in_port;
    pf.eCompressionFormat = OMX_VIDEO_CodingAVC;
    pf.xFramerate = (OMX_U32)fps << 16;
    OMX_SetParameter(d->handle, OMX_IndexParamVideoPortFormat, &pf);

    /* Re-read input port after SetParameter: Qualcomm MSM8960 raises nBufferSize
     * (e.g. 777600 B for 720x720); AllocateBuffer rejects stale values. */
    INIT_OMX(di);
    di.nPortIndex = d->in_port;
    if (OMX_GetParameter(d->handle, OMX_IndexParamPortDefinition, &di) != OMX_ErrorNone)
        goto fail;
    if (read_output_port(d) != 0)
        goto fail;
    d->nin_b = di.nBufferCountActual < OMX_MAX_BUFFERS ? (int)di.nBufferCountActual : OMX_MAX_BUFFERS;

    d->state = -1;
    if (OMX_SendCommand(d->handle, OMX_CommandStateSet, OMX_StateIdle, NULL) != OMX_ErrorNone)
        goto fail;
    for (i = 0; i < d->nin_b; i++) {
        if (OMX_AllocateBuffer(d->handle, &d->in_hdrs[i], d->in_port, NULL, di.nBufferSize) != OMX_ErrorNone)
            goto fail;
        d->free_in[d->nfree_in++] = d->in_hdrs[i];
    }
    if (allocate_output(d) != 0 || !wait_state(d, OMX_StateIdle, 3000))
        goto fail;
    d->state = -1;
    if (OMX_SendCommand(d->handle, OMX_CommandStateSet, OMX_StateExecuting, NULL) != OMX_ErrorNone)
        goto fail;
    if (!wait_state(d, OMX_StateExecuting, 3000))
        goto fail;
    for (i = 0; i < d->nout_b; i++)
        OMX_FillThisBuffer(d->handle, d->out_hdrs[i]);
    if (pthread_create(&d->out_th, NULL, output_thread, d) != 0)
        goto fail;
    d->out_started = 1;
    logmsg("omx h264 opened: %dx%d@%d (in %d x %u B)\n", w, h, fps, d->nin_b, (unsigned)di.nBufferSize);
    return d;

fail:
    omx_h264_close(d);
    return NULL;
}

static int send_in(omx_h264_t *d, const uint8_t *data, size_t len, OMX_U32 flags, uint64_t ts_us)
{
    OMX_BUFFERHEADERTYPE *hdr = take_free_in(d, 200);
    if (!hdr)
        return -1;
    if (len > hdr->nAllocLen) {
        pthread_mutex_lock(&d->mu);
        if (d->nfree_in < OMX_MAX_BUFFERS)
            d->free_in[d->nfree_in++] = hdr;
        pthread_mutex_unlock(&d->mu);
        return -1;
    }
    memcpy(hdr->pBuffer, data, len);
    hdr->nFilledLen = (OMX_U32)len;
    hdr->nOffset = 0;
    hdr->nFlags = flags;
    hdr->nTimeStamp = (OMX_TICKS)ts_us;
    if (OMX_EmptyThisBuffer(d->handle, hdr) != OMX_ErrorNone)
        return -1;
    return 0;
}

int omx_h264_feed(omx_h264_t *d, const uint8_t *au, size_t len, uint64_t ts_us)
{
    OMX_U32 flags = OMX_BUFFERFLAG_ENDOFFRAME;
    if (!d || !au || !len || omx_h264_broken(d))
        return -1;
    if (!d->cfg_sent) {
        uint8_t cfg[2048];
        size_t cfg_len = streamand_h264_extract_config(au, len, cfg, sizeof cfg);
        if (!cfg_len || !streamand_h264_has_idr(au, len))
            return 1;
        if (send_in(d, cfg, cfg_len, OMX_BUFFERFLAG_CODECCONFIG, 0) != 0)
            return -1;
        d->cfg_sent = 1;
    }
    if (d->first_unit) {
        flags |= OMX_BUFFERFLAG_STARTTIME;
        d->first_unit = 0;
    }
    return send_in(d, au, len, flags, ts_us);
}

int omx_h264_broken(const omx_h264_t *d)
{
    int b;
    if (!d)
        return 1;
    pthread_mutex_lock((pthread_mutex_t *)&d->mu);
    b = d->broken;
    pthread_mutex_unlock((pthread_mutex_t *)&d->mu);
    return b;
}

void omx_h264_close(omx_h264_t *d)
{
    int i;
    if (!d)
        return;
    if (d->out_started) {
        pthread_mutex_lock(&d->mu);
        d->stopping = 1;
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->mu);
        pthread_join(d->out_th, NULL);
        d->out_started = 0;
    }
    if (d->handle) {
        pthread_mutex_lock(&d->mu);
        d->stopping = 0;
        d->state = -1;
        pthread_mutex_unlock(&d->mu);
        OMX_SendCommand(d->handle, OMX_CommandStateSet, OMX_StateIdle, NULL);
        wait_state(d, OMX_StateIdle, 3000);
        pthread_mutex_lock(&d->mu);
        d->state = -1;
        pthread_mutex_unlock(&d->mu);
        OMX_SendCommand(d->handle, OMX_CommandStateSet, OMX_StateLoaded, NULL);
        for (i = 0; i < d->nin_b; i++)
            if (d->in_hdrs[i])
                OMX_FreeBuffer(d->handle, d->in_port, d->in_hdrs[i]);
        for (i = 0; i < d->nout_b; i++)
            if (d->out_hdrs[i])
                OMX_FreeBuffer(d->handle, d->out_port, d->out_hdrs[i]);
        wait_state(d, OMX_StateLoaded, 3000);
        g_core.free_handle(d->handle);
        d->handle = NULL;
    }
    if (d->inited) {
        g_core.deinit();
        d->inited = 0;
    }
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
}
