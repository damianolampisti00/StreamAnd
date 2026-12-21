/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Standalone BlackBerry 10 OpenMAX IL H.264 hardware decoder probe.
 * Targets Qualcomm's OMX.qcom.video.decoder.avc via dlopen("/base/lib/libOmxCore.so")
 * to verify 720x720 (and 720x718 reconfigure) hardware decode, latency, and
 * linear NV12 de-tiling before integrating CAP_H264 into the main client.
 *
 * Usage:
 *   h264probe [-w W] [-h H] [-f FPS] [-a] [-n] [-T secs] [-k dump_idx -o out.nv12] file.h264
 */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_IVCommon.h>
#include <OMX_Video.h>
#include "../src/h264_format.h"

#define MAX_BUFFERS 40
#define MAX_HASHES  4096
#define MAX_LOGGED_ERRS 8

static const char *err_name(OMX_ERRORTYPE e)
{
    static char buf[24];
    switch ((unsigned)e) {
#define E(x) case OMX_Error##x: return "OMX_Error" #x;
    E(None) E(InsufficientResources) E(Undefined) E(InvalidComponentName)
    E(ComponentNotFound) E(InvalidComponent) E(BadParameter) E(NotImplemented)
    E(Underflow) E(Overflow) E(Hardware) E(InvalidState) E(StreamCorrupt)
    E(PortsNotCompatible) E(ResourcesLost) E(NoMore) E(VersionMismatch)
    E(NotReady) E(Timeout) E(SameState) E(ResourcesPreempted)
    E(PortUnresponsiveDuringAllocation) E(PortUnresponsiveDuringDeallocation)
    E(PortUnresponsiveDuringStop) E(IncorrectStateTransition)
    E(IncorrectStateOperation) E(UnsupportedSetting) E(UnsupportedIndex)
    E(BadPortIndex) E(PortUnpopulated) E(ComponentSuspended)
    E(DynamicResourcesUnavailable) E(MbErrorsInFrame) E(FormatNotDetected)
#undef E
    default:
        snprintf(buf, sizeof buf, "0x%x", (unsigned)e);
        return buf;
    }
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static double cpu_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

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

#define INIT_OMX(x) do { \
    memset(&(x), 0, sizeof(x)); \
    (x).nSize = sizeof(x); \
    (x).nVersion.s.nVersionMajor = 1; \
    (x).nVersion.s.nVersionMinor = 1; \
    (x).nVersion.s.nRevision = 2; \
} while (0)

typedef struct {
    OMX_BUFFERHEADERTYPE *hdr;
    double arrived_ms;
} filled_item;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    OMX_HANDLETYPE handle;
    OMX_U32 in_port, out_port;
    OMX_BUFFERHEADERTYPE *in_hdrs[MAX_BUFFERS];
    OMX_BUFFERHEADERTYPE *out_hdrs[MAX_BUFFERS];
    int nin_b, nout_b;

    OMX_BUFFERHEADERTYPE *free_in[MAX_BUFFERS];
    int nfree_in;
    filled_item filled[MAX_BUFFERS];
    int filled_rd, filled_wr, filled_n;

    int state;
    int out_disabled, out_enabled, port_changed;
    unsigned port_index;
    int reconfiguring, stopping, eos_seen;
    int reconfigs, omx_errors;

    int out_w, out_h, out_stride, out_slice;
    unsigned out_color, out_bytes;

    int no_detile;
    uint8_t *nv12_buf;
    size_t nv12_cap;
    int dump_idx;
    const char *dump_path;

    double *tin;
    int nau;
    int frames_out;
    double first_frame_ms, last_out_ms, first_out_ms;
    double lat_sum, lat_max;
    int lat_n;
    double detile_sum, detile_max;
    int detile_ok, detile_fail;
    uint32_t hashes[MAX_HASHES];
    int nhashes;
} st = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .state = -1,
    .dump_idx = -1,
};

static int g_watchdog_s = 30;
static double g_t0;

#define LOG(...) do { \
    printf("[%6.0f] ", now_ms() - g_t0); \
    printf(__VA_ARGS__); \
    printf("\n"); \
    fflush(stdout); \
} while (0)

static void *watchdog_thread(void *arg)
{
    (void)arg;
    sleep((unsigned)g_watchdog_s);
    fprintf(stderr, "WATCHDOG %d s exceeded: _exit(9)\n", g_watchdog_s);
    fflush(stderr);
    _exit(9);
    return NULL;
}

static uint32_t sample_fnv1a(const uint8_t *y, int w, int h)
{
    uint32_t hash = 2166136261u;
    int r, c;
    for (r = 0; r < h; r += 8) {
        const uint8_t *row = y + (size_t)r * (size_t)w;
        for (c = 0; c < w; c += 8) {
            hash ^= row[c];
            hash *= 16777619u;
        }
    }
    return hash;
}

static OMX_ERRORTYPE on_event(OMX_HANDLETYPE h, OMX_PTR app, OMX_EVENTTYPE event,
                              OMX_U32 d1, OMX_U32 d2, OMX_PTR extra)
{
    (void)h;
    (void)app;
    (void)extra;
    pthread_mutex_lock(&st.mu);
    if (event == OMX_EventCmdComplete) {
        if (d1 == OMX_CommandStateSet)
            st.state = (int)d2;
        else if (d1 == OMX_CommandPortDisable && d2 == st.out_port)
            st.out_disabled = 1;
        else if (d1 == OMX_CommandPortEnable && d2 == st.out_port)
            st.out_enabled = 1;
    } else if (event == OMX_EventPortSettingsChanged && d1 == st.out_port) {
        st.port_changed = 1;
        st.port_index = (unsigned)d2;
    } else if (event == OMX_EventError) {
        if (++st.omx_errors <= MAX_LOGGED_ERRS)
            fprintf(stderr, "OMX_EventError: %s (%u)\n", err_name((OMX_ERRORTYPE)d1), (unsigned)d2);
    }
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_emptied(OMX_HANDLETYPE h, OMX_PTR app, OMX_BUFFERHEADERTYPE *hdr)
{
    (void)h;
    (void)app;
    pthread_mutex_lock(&st.mu);
    if (st.nfree_in < MAX_BUFFERS)
        st.free_in[st.nfree_in++] = hdr;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE on_filled(OMX_HANDLETYPE h, OMX_PTR app, OMX_BUFFERHEADERTYPE *hdr)
{
    (void)h;
    (void)app;
    pthread_mutex_lock(&st.mu);
    if (st.filled_n < MAX_BUFFERS) {
        st.filled[st.filled_wr].hdr = hdr;
        st.filled[st.filled_wr].arrived_ms = now_ms();
        st.filled_wr = (st.filled_wr + 1) % MAX_BUFFERS;
        st.filled_n++;
    }
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    return OMX_ErrorNone;
}

static int wait_state(int want, int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&st.mu);
    while (st.state != want && !st.stopping) {
        if (pthread_cond_timedwait(&st.cv, &st.mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = (st.state == want);
    pthread_mutex_unlock(&st.mu);
    return ok;
}

static int wait_flag(int *flag, int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&st.mu);
    while (!(*flag)) {
        if (pthread_cond_timedwait(&st.cv, &st.mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = *flag != 0;
    pthread_mutex_unlock(&st.mu);
    return ok;
}

static int wait_output_returned(int timeout_ms)
{
    struct timespec ts;
    int ok;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&st.mu);
    while (st.filled_n < st.nout_b) {
        if (pthread_cond_timedwait(&st.cv, &st.mu, &ts) == ETIMEDOUT)
            break;
    }
    ok = (st.filled_n >= st.nout_b);
    pthread_mutex_unlock(&st.mu);
    return ok;
}

static int read_output_port(void)
{
    OMX_PARAM_PORTDEFINITIONTYPE d;
    OMX_ERRORTYPE e;
    INIT_OMX(d);
    d.nPortIndex = st.out_port;
    e = OMX_GetParameter(st.handle, OMX_IndexParamPortDefinition, &d);
    if (e != OMX_ErrorNone) {
        LOG("GetParameter(out def) -> %s", err_name(e));
        return -1;
    }
    st.out_w = (int)d.format.video.nFrameWidth;
    st.out_h = (int)d.format.video.nFrameHeight;
    st.out_stride = (int)d.format.video.nStride;
    st.out_slice = (int)d.format.video.nSliceHeight;
    st.out_color = (unsigned)d.format.video.eColorFormat;
    st.nout_b = d.nBufferCountActual < MAX_BUFFERS ? (int)d.nBufferCountActual : MAX_BUFFERS;
    st.out_bytes = (unsigned)d.nBufferSize;
    LOG("output port: %dx%d stride %d slice %d color 0x%x (%d bufs x %u bytes)",
        st.out_w, st.out_h, st.out_stride, st.out_slice, st.out_color, st.nout_b, st.out_bytes);
    return 0;
}

static int allocate_output(void)
{
    int i;
    for (i = 0; i < st.nout_b; i++) {
        OMX_BUFFERHEADERTYPE *h = NULL;
        OMX_ERRORTYPE e = OMX_AllocateBuffer(st.handle, &h, st.out_port, NULL, st.out_bytes);
        if (e != OMX_ErrorNone) {
            LOG("AllocateBuffer(out #%d) -> %s", i, err_name(e));
            return -1;
        }
        st.out_hdrs[i] = h;
    }
    return 0;
}

static void reconfigure_output(unsigned index)
{
    int i;
    OMX_ERRORTYPE e;
    if (index == (unsigned)OMX_IndexConfigCommonOutputCrop) {
        LOG("port crop changed");
        read_output_port();
        return;
    }
    LOG("port settings changed (index 0x%x): reconfiguring", index);
    pthread_mutex_lock(&st.mu);
    st.reconfigs++;
    st.reconfiguring = 1;
    st.out_disabled = 0;
    st.out_enabled = 0;
    pthread_mutex_unlock(&st.mu);

    e = OMX_SendCommand(st.handle, OMX_CommandPortDisable, st.out_port, NULL);
    LOG("SendCommand(PortDisable out) -> %s", err_name(e));
    if (!wait_output_returned(1000))
        LOG("WARN: output buffers not all returned within 1 s");
    for (i = 0; i < st.nout_b; i++) {
        if (st.out_hdrs[i]) {
            OMX_FreeBuffer(st.handle, st.out_port, st.out_hdrs[i]);
            st.out_hdrs[i] = NULL;
        }
    }
    if (!wait_flag(&st.out_disabled, 2000))
        LOG("WARN: output port not disabled within 2 s");
    pthread_mutex_lock(&st.mu);
    st.filled_rd = st.filled_wr = st.filled_n = 0;
    pthread_mutex_unlock(&st.mu);

    read_output_port();
    e = OMX_SendCommand(st.handle, OMX_CommandPortEnable, st.out_port, NULL);
    LOG("SendCommand(PortEnable out) -> %s", err_name(e));
    if (allocate_output() == 0) {
        if (!wait_flag(&st.out_enabled, 2000))
            LOG("WARN: output port not enabled within 2 s");
    }
    pthread_mutex_lock(&st.mu);
    st.reconfiguring = 0;
    pthread_mutex_unlock(&st.mu);
    for (i = 0; i < st.nout_b; i++) {
        if (st.out_hdrs[i])
            OMX_FillThisBuffer(st.handle, st.out_hdrs[i]);
    }
}

static void handle_filled(filled_item item)
{
    OMX_BUFFERHEADERTYPE *hdr = item.hdr;
    int idx = (int)hdr->nTimeStamp;
    int stop, reconf;
    if (hdr->nFilledLen > 0) {
        int out_idx;
        pthread_mutex_lock(&st.mu);
        out_idx = st.frames_out++;
        if (out_idx == 0)
            st.first_out_ms = item.arrived_ms;
        st.last_out_ms = item.arrived_ms;
        if (idx >= 0 && idx < st.nau && st.tin[idx] > 0.0) {
            double lat = item.arrived_ms - st.tin[idx];
            if (out_idx == 0)
                st.first_frame_ms = lat;
            st.lat_sum += lat;
            if (lat > st.lat_max)
                st.lat_max = lat;
            st.lat_n++;
        }
        pthread_mutex_unlock(&st.mu);

        if (!st.no_detile && st.out_w > 0 && st.out_h > 0 && (st.out_h & 1) == 0) {
            size_t y_bytes = (size_t)st.out_w * (size_t)st.out_h;
            size_t need = y_bytes + y_bytes / 2;
            size_t avail = hdr->nAllocLen > hdr->nOffset ? (size_t)(hdr->nAllocLen - hdr->nOffset) : 0;
            const uint8_t *src = hdr->pBuffer + hdr->nOffset;
            int rc = -1;
            double dt0;
            if (st.nv12_cap < need) {
                uint8_t *nb = realloc(st.nv12_buf, need);
                if (nb) {
                    st.nv12_buf = nb;
                    st.nv12_cap = need;
                }
            }
            if (st.nv12_buf && st.nv12_cap >= need) {
                dt0 = now_ms();
                if (st.out_color == STREAMAND_OMX_COLOR_TILED_NV12) {
                    rc = streamand_nv12_detile(src, avail, st.out_w, st.out_h,
                                               st.nv12_buf, st.out_w,
                                               st.nv12_buf + y_bytes, st.out_w);
                } else if (st.out_color == STREAMAND_OMX_COLOR_LINEAR_NV12) {
                    rc = streamand_nv12_copy_linear(src, avail, st.out_w, st.out_h,
                                                    st.out_stride, st.out_slice,
                                                    st.nv12_buf, st.out_w,
                                                    st.nv12_buf + y_bytes, st.out_w);
                }
                if (rc == 0) {
                    double dt = now_ms() - dt0;
                    st.detile_sum += dt;
                    if (dt > st.detile_max)
                        st.detile_max = dt;
                    st.detile_ok++;
                    if (st.nhashes < MAX_HASHES)
                        st.hashes[st.nhashes++] = sample_fnv1a(st.nv12_buf, st.out_w, st.out_h);
                    if (st.dump_path && out_idx == st.dump_idx) {
                        FILE *df = fopen(st.dump_path, "wb");
                        if (df) {
                            fwrite(st.nv12_buf, 1, need, df);
                            fclose(df);
                            LOG("dumped frame #%d (%dx%d NV12, %zu bytes) to %s",
                                out_idx, st.out_w, st.out_h, need, st.dump_path);
                        }
                    }
                } else {
                    st.detile_fail++;
                }
            }
        }
    }
    if (hdr->nFlags & OMX_BUFFERFLAG_EOS) {
        pthread_mutex_lock(&st.mu);
        st.eos_seen = 1;
        pthread_cond_broadcast(&st.cv);
        pthread_mutex_unlock(&st.mu);
        return;
    }
    pthread_mutex_lock(&st.mu);
    stop = st.stopping;
    reconf = st.reconfiguring;
    pthread_mutex_unlock(&st.mu);
    if (!stop && !reconf) {
        OMX_ERRORTYPE e = OMX_FillThisBuffer(st.handle, hdr);
        if (e != OMX_ErrorNone && ++st.omx_errors <= MAX_LOGGED_ERRS)
            LOG("FillThisBuffer -> %s", err_name(e));
    }
}

static void *output_thread(void *arg)
{
    (void)arg;
    for (;;) {
        int do_reconf = 0;
        unsigned idx = 0;
        filled_item item = { NULL, 0.0 };
        pthread_mutex_lock(&st.mu);
        while (!st.stopping && !st.port_changed && st.filled_n == 0)
            pthread_cond_wait(&st.cv, &st.mu);
        if (st.stopping) {
            pthread_mutex_unlock(&st.mu);
            return NULL;
        }
        if (st.port_changed) {
            st.port_changed = 0;
            idx = st.port_index;
            do_reconf = 1;
        } else {
            item = st.filled[st.filled_rd];
            st.filled_rd = (st.filled_rd + 1) % MAX_BUFFERS;
            st.filled_n--;
        }
        pthread_mutex_unlock(&st.mu);
        if (do_reconf)
            reconfigure_output(idx);
        else
            handle_filled(item);
    }
}

static OMX_BUFFERHEADERTYPE *take_free_in(int timeout_ms)
{
    struct timespec ts;
    OMX_BUFFERHEADERTYPE *hdr = NULL;
    add_ms(&ts, timeout_ms);
    pthread_mutex_lock(&st.mu);
    while (st.nfree_in == 0 && !st.stopping) {
        if (pthread_cond_timedwait(&st.cv, &st.mu, &ts) == ETIMEDOUT)
            break;
    }
    if (st.nfree_in > 0)
        hdr = st.free_in[--st.nfree_in];
    pthread_mutex_unlock(&st.mu);
    return hdr;
}

static int count_distinct_hashes(void)
{
    int i, j, uniq = 0;
    for (i = 0; i < st.nhashes; i++) {
        int dup = 0;
        for (j = 0; j < i; j++) {
            if (st.hashes[j] == st.hashes[i]) {
                dup = 1;
                break;
            }
        }
        if (!dup)
            uniq++;
    }
    return uniq;
}

int main(int argc, char **argv)
{
    int W = 720, H = 720, fps = 30, realtime = 1, i, rc = 0;
    const char *path = NULL;
    uint8_t *file = NULL, cfg[2048];
    size_t file_len = 0, cfg_len = 0, max_au = 0, max_aus = 16384;
    streamand_h264_au *aus = NULL;
    void *core = NULL;
    OMX_ERRORTYPE (*p_init)(void) = NULL, (*p_deinit)(void) = NULL;
    OMX_ERRORTYPE (*p_get)(OMX_HANDLETYPE *, OMX_STRING, OMX_PTR, OMX_CALLBACKTYPE *) = NULL;
    OMX_ERRORTYPE (*p_free)(OMX_HANDLETYPE) = NULL;
    int inited = 0, out_started = 0;
    pthread_t wt, ot;
    OMX_CALLBACKTYPE cb = { on_event, on_emptied, on_filled };
    OMX_PORT_PARAM_TYPE pp;
    OMX_PARAM_PORTDEFINITIONTYPE di;
    OMX_VIDEO_PARAM_PORTFORMATTYPE pf;
    double c0, t_start, t_last_send;
    int sent = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-w") && i + 1 < argc) W = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") && i + 1 < argc) H = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-a")) realtime = 0;
        else if (!strcmp(argv[i], "-n")) st.no_detile = 1;
        else if (!strcmp(argv[i], "-T") && i + 1 < argc) g_watchdog_s = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) st.dump_idx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) st.dump_path = argv[++i];
        else path = argv[i];
    }
    if (!path || W <= 0 || H <= 0 || fps <= 0) {
        fprintf(stderr, "usage: h264probe [-w W] [-h H] [-f FPS] [-a] [-n] [-T secs] [-k idx -o out.nv12] file.h264\n");
        return 2;
    }

    g_t0 = now_ms();
    pthread_create(&wt, NULL, watchdog_thread, NULL);
    pthread_detach(wt);

    {
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return 2; }
        fseek(f, 0, SEEK_END);
        file_len = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        file = malloc(file_len);
        if (!file || fread(file, 1, file_len, f) != file_len) {
            fprintf(stderr, "failed to read %s\n", path);
            fclose(f);
            free(file);
            return 2;
        }
        fclose(f);
    }

    aus = calloc(max_aus, sizeof *aus);
    if (!aus) { free(file); return 2; }
    st.nau = (int)streamand_h264_split_aus(file, file_len, aus, max_aus);
    if (st.nau <= 0) {
        fprintf(stderr, "no access units found in %s\n", path);
        free(aus);
        free(file);
        return 2;
    }
    for (i = 0; i < st.nau; i++)
        if (aus[i].len > max_au)
            max_au = aus[i].len;
    cfg_len = streamand_h264_extract_config(aus[0].data, aus[0].len, cfg, sizeof cfg);
    st.tin = calloc((size_t)st.nau, sizeof(double));
    if (!st.tin) { free(aus); free(file); return 2; }
    LOG("%s: %zu bytes, %d AUs (max %zu), SPS+PPS %zu bytes | %dx%d@%d %s%s",
        path, file_len, st.nau, max_au, cfg_len, W, H, fps,
        realtime ? "realtime" : "asfast", st.no_detile ? " (no detile)" : "");

    core = dlopen("/base/lib/libOmxCore.so", RTLD_NOW);
    if (!core) {
        LOG("dlopen /base/lib/libOmxCore.so failed: %s; trying libOmxCore.so", dlerror());
        core = dlopen("libOmxCore.so", RTLD_NOW);
    }
    if (!core) { LOG("dlopen libOmxCore.so failed: %s", dlerror()); rc = 1; goto done; }
    p_init = (OMX_ERRORTYPE (*)(void))dlsym(core, "OMX_Init");
    p_deinit = (OMX_ERRORTYPE (*)(void))dlsym(core, "OMX_Deinit");
    p_get = (OMX_ERRORTYPE (*)(OMX_HANDLETYPE *, OMX_STRING, OMX_PTR, OMX_CALLBACKTYPE *))dlsym(core, "OMX_GetHandle");
    p_free = (OMX_ERRORTYPE (*)(OMX_HANDLETYPE))dlsym(core, "OMX_FreeHandle");
    if (!p_init || !p_deinit || !p_get || !p_free) { LOG("missing OMX core symbols"); rc = 1; goto done; }

    {
        OMX_ERRORTYPE e = p_init();
        LOG("OMX_Init -> %s", err_name(e));
        if (e != OMX_ErrorNone) { rc = 1; goto done; }
        inited = 1;
        e = p_get(&st.handle, (OMX_STRING)"OMX.qcom.video.decoder.avc", NULL, &cb);
        LOG("OMX_GetHandle(avc) -> %s", err_name(e));
        if (e != OMX_ErrorNone) { rc = 1; goto done; }
    }

    INIT_OMX(pp);
    if (OMX_GetParameter(st.handle, OMX_IndexParamVideoInit, &pp) != OMX_ErrorNone) {
        LOG("GetParameter(VideoInit) failed"); rc = 1; goto done;
    }
    st.in_port = pp.nStartPortNumber;
    st.out_port = st.in_port + 1;

    INIT_OMX(di);
    di.nPortIndex = st.in_port;
    if (OMX_GetParameter(st.handle, OMX_IndexParamPortDefinition, &di) != OMX_ErrorNone) {
        LOG("GetParameter(in def) failed"); rc = 1; goto done;
    }
    di.format.video.nFrameWidth = (OMX_U32)W;
    di.format.video.nFrameHeight = (OMX_U32)H;
    di.format.video.xFramerate = (OMX_U32)fps << 16;
    di.format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
    if (di.nBufferSize < max_au + 4096)
        di.nBufferSize = (OMX_U32)((max_au + 4096 + 4095) & ~(size_t)4095);
    {
        OMX_ERRORTYPE e = OMX_SetParameter(st.handle, OMX_IndexParamPortDefinition, &di);
        LOG("SetParameter(in def) -> %s (buf %u)", err_name(e), (unsigned)di.nBufferSize);
        if (e != OMX_ErrorNone) { rc = 1; goto done; }
    }
    INIT_OMX(pf);
    pf.nPortIndex = st.in_port;
    pf.eCompressionFormat = OMX_VIDEO_CodingAVC;
    pf.xFramerate = (OMX_U32)fps << 16;
    LOG("SetParameter(in format) -> %s", err_name(OMX_SetParameter(st.handle, OMX_IndexParamVideoPortFormat, &pf)));

    INIT_OMX(di);
    di.nPortIndex = st.in_port;
    if (OMX_GetParameter(st.handle, OMX_IndexParamPortDefinition, &di) != OMX_ErrorNone) {
        LOG("GetParameter(in def) after set failed"); rc = 1; goto done;
    }
    LOG("input port: %dx%d (%u bufs x %u bytes)",
        (int)di.format.video.nFrameWidth, (int)di.format.video.nFrameHeight,
        (unsigned)di.nBufferCountActual, (unsigned)di.nBufferSize);
    if (read_output_port() != 0) { rc = 1; goto done; }
    st.nin_b = di.nBufferCountActual < MAX_BUFFERS ? (int)di.nBufferCountActual : MAX_BUFFERS;

    st.state = -1;
    if (OMX_SendCommand(st.handle, OMX_CommandStateSet, OMX_StateIdle, NULL) != OMX_ErrorNone) {
        LOG("SendCommand(Idle) failed"); rc = 1; goto done;
    }
    for (i = 0; i < st.nin_b; i++) {
        OMX_ERRORTYPE e = OMX_AllocateBuffer(st.handle, &st.in_hdrs[i], st.in_port, NULL, di.nBufferSize);
        if (e != OMX_ErrorNone) { LOG("AllocateBuffer(in #%d) -> %s", i, err_name(e)); rc = 1; goto done; }
        st.free_in[st.nfree_in++] = st.in_hdrs[i];
    }
    if (allocate_output() != 0) { rc = 1; goto done; }
    if (!wait_state(OMX_StateIdle, 3000)) { LOG("never reached Idle"); rc = 1; goto done; }
    st.state = -1;
    if (OMX_SendCommand(st.handle, OMX_CommandStateSet, OMX_StateExecuting, NULL) != OMX_ErrorNone) {
        LOG("SendCommand(Executing) failed"); rc = 1; goto done;
    }
    if (!wait_state(OMX_StateExecuting, 3000)) { LOG("never reached Executing"); rc = 1; goto done; }
    for (i = 0; i < st.nout_b; i++)
        OMX_FillThisBuffer(st.handle, st.out_hdrs[i]);
    pthread_create(&ot, NULL, output_thread, NULL);
    out_started = 1;

    c0 = cpu_ms();
    t_start = t_last_send = now_ms();
    if (cfg_len > 0) {
        OMX_BUFFERHEADERTYPE *b = take_free_in(2000);
        if (!b || b->nAllocLen < cfg_len) { LOG("no input buffer for SPS+PPS"); rc = 1; goto done; }
        memcpy(b->pBuffer, cfg, cfg_len);
        b->nFilledLen = (OMX_U32)cfg_len;
        b->nOffset = 0;
        b->nFlags = OMX_BUFFERFLAG_CODECCONFIG;
        b->nTimeStamp = 0;
        OMX_EmptyThisBuffer(st.handle, b);
    }
    for (i = 0; i < st.nau; i++) {
        OMX_BUFFERHEADERTYPE *b;
        OMX_ERRORTYPE e;
        if (realtime) {
            double due = t_start + (double)i * 1000.0 / fps;
            double wait = due - now_ms();
            if (wait > 0.5)
                usleep((useconds_t)(wait * 1000.0));
        }
        b = take_free_in(2000);
        if (!b) { LOG("timeout waiting for free input buffer at AU %d", i); break; }
        if (b->nAllocLen < aus[i].len) {
            LOG("AU %d (%zu B) exceeds input buffer (%u B)", i, aus[i].len, (unsigned)b->nAllocLen);
            break;
        }
        memcpy(b->pBuffer, aus[i].data, aus[i].len);
        b->nFilledLen = (OMX_U32)aus[i].len;
        b->nOffset = 0;
        b->nFlags = OMX_BUFFERFLAG_ENDOFFRAME | (i == 0 ? OMX_BUFFERFLAG_STARTTIME : 0);
        b->nTimeStamp = (OMX_TICKS)i;
        pthread_mutex_lock(&st.mu);
        st.tin[i] = now_ms();
        pthread_mutex_unlock(&st.mu);
        e = OMX_EmptyThisBuffer(st.handle, b);
        if (e != OMX_ErrorNone) { LOG("EmptyThisBuffer #%d -> %s", i, err_name(e)); rc = 1; break; }
        sent++;
        t_last_send = now_ms();
    }
    {
        OMX_BUFFERHEADERTYPE *b = take_free_in(2000);
        if (b) {
            b->nFilledLen = 0;
            b->nOffset = 0;
            b->nFlags = OMX_BUFFERFLAG_EOS;
            b->nTimeStamp = (OMX_TICKS)sent;
            OMX_EmptyThisBuffer(st.handle, b);
        }
    }

    for (;;) {
        int out_n, eos;
        double ref_t;
        pthread_mutex_lock(&st.mu);
        out_n = st.frames_out;
        eos = st.eos_seen;
        ref_t = st.last_out_ms > t_last_send ? st.last_out_ms : t_last_send;
        pthread_mutex_unlock(&st.mu);
        if ((out_n >= sent && sent > 0) || eos)
            break;
        if (now_ms() - ref_t > 2500.0)
            break;
        usleep(5000);
    }

    {
        double wall = now_ms() - t_start;
        double cpu = cpu_ms() - c0;
        double eff_fps = (st.frames_out > 1 && st.last_out_ms > st.first_out_ms)
            ? (st.frames_out - 1) * 1000.0 / (st.last_out_ms - st.first_out_ms) : 0.0;
        LOG("RESULT frames in=%d out=%d reconfigs=%d omx_errors=%d",
            sent, st.frames_out, st.reconfigs, st.omx_errors);
        LOG("RESULT output fmt=0x%x %dx%d stride=%d slice=%d buf=%u",
            st.out_color, st.out_w, st.out_h, st.out_stride, st.out_slice, st.out_bytes);
        LOG("RESULT first_frame=%.1fms decode_lat mean=%.1fms max=%.1fms",
            st.first_frame_ms, st.lat_n ? st.lat_sum / st.lat_n : 0.0, st.lat_max);
        LOG("RESULT detile mean=%.2fms max=%.2fms ok=%d fail=%d",
            st.detile_ok ? st.detile_sum / st.detile_ok : 0.0, st.detile_max,
            st.detile_ok, st.detile_fail);
        LOG("RESULT distinct=%d/%d eff_fps=%.1f cpu=%.1f%% (%.0fms/%.0fms)",
            count_distinct_hashes(), st.nhashes, eff_fps, wall > 0 ? cpu * 100.0 / wall : 0.0, cpu, wall);
    }

done:
    if (out_started) {
        pthread_mutex_lock(&st.mu);
        st.stopping = 1;
        pthread_cond_broadcast(&st.cv);
        pthread_mutex_unlock(&st.mu);
        pthread_join(ot, NULL);
    }
    if (st.handle) {
        pthread_mutex_lock(&st.mu);
        st.stopping = 0;
        st.state = -1;
        pthread_mutex_unlock(&st.mu);
        OMX_SendCommand(st.handle, OMX_CommandStateSet, OMX_StateIdle, NULL);
        wait_state(OMX_StateIdle, 3000);
        pthread_mutex_lock(&st.mu);
        st.state = -1;
        pthread_mutex_unlock(&st.mu);
        OMX_SendCommand(st.handle, OMX_CommandStateSet, OMX_StateLoaded, NULL);
        for (i = 0; i < st.nin_b; i++)
            if (st.in_hdrs[i])
                OMX_FreeBuffer(st.handle, st.in_port, st.in_hdrs[i]);
        for (i = 0; i < st.nout_b; i++)
            if (st.out_hdrs[i])
                OMX_FreeBuffer(st.handle, st.out_port, st.out_hdrs[i]);
        wait_state(OMX_StateLoaded, 3000);
        p_free(st.handle);
    }
    if (inited)
        p_deinit();
    free(st.nv12_buf);
    free(st.tin);
    free(aus);
    free(file);
    return rc;
}
