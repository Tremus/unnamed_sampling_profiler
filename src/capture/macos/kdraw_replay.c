/* Replay of a kperf_spike -o trace (see kdraw_replay.h). The header layout is
 * the one tools/spike/kperf_spike.c writes; tests/capture/macos/test_decode.c reads it the same
 * way. */
#include "capture/macos/kdraw_replay.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/macos/decode.h"

typedef struct {
    KdrawFn  fn;
    void    *user;
    uint64_t last;
} Fwd;

static void forward(void *ctx, const RecordHeader *h)
{
    Fwd *f = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
    if (t > f->last) f->last = t;
    f->fn(f->user, h);
}

KdrawStatus kdraw_replay(const char *path, KdrawFn fn, void *user, KdrawInfo *info)
{
    memset(info, 0, sizeof *info);
    FILE *f = fopen(path, "rb");
    if (!f) return KDRAW_ABSENT;
    uint8_t hdr[48];
    uint32_t hf[10];
    if (fread(hdr, sizeof hdr, 1, f) != 1 || memcmp(hdr, "KDRAWSP1", 8) != 0) {
        fclose(f);
        return KDRAW_FORMAT;
    }
    memcpy(hf, hdr + 8, sizeof hf);
    if (hf[0] != 1 || hf[1] < 48 || hf[2] != sizeof(KdBuf) || !hf[3] || !hf[4]) {
        fclose(f);
        return KDRAW_FORMAT;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (size < (long)hf[1]) {
        fclose(f);
        return KDRAW_FORMAT;
    }
    size_t n = (size_t)(size - (long)hf[1]) / sizeof(KdBuf);
    KdBuf *evs = n ? malloc(n * sizeof *evs) : NULL; /* test input, freed below */
    if (n && !evs) {
        fclose(f);
        return KDRAW_MEMORY;
    }
    fseek(f, (long)hf[1], SEEK_SET);
    bool ok = !n || fread(evs, sizeof *evs, n, f) == n;
    fclose(f);
    if (!ok || !n) {
        free(evs);
        return KDRAW_FORMAT;
    }

    DecodeConfig c;
    memset(&c, 0, sizeof c);
    c.tb_numer = hf[3];
    c.tb_denom = hf[4];
    c.pid = hf[5];
    c.flags = CAPTURE_WAIT_STACKS;
    c.action_timer = hf[7];
    c.action_wait = hf[8];
    c.offline = true; /* a recording: no live process to check at its exec */
    Decoder *d = decode_create(&c);
    if (!d) {
        free(evs);
        return KDRAW_MEMORY;
    }
    info->pid = hf[5];
    info->sample_hz = hf[6];
    info->kd_events = n;
    info->first_ns = kd_ticks_to_ns(evs[0].timestamp, c.tb_numer, c.tb_denom);

    EventCaptureStarted st;
    memset(&st, 0, sizeof st);
    st.h.size = sizeof st;
    st.h.type = EVENT_CAPTURE_STARTED;
    st.time_ns = info->first_ns;
    st.pid = c.pid;
    st.rate_hz = hf[6];
    st.mode = CAPTURE_LAUNCHED;
    st.flags = CAPTURE_WAIT_STACKS;
    fn(user, &st.h);

    Fwd fw = { fn, user, info->first_ns };
    DecodeSink sink = { forward, &fw };
    for (size_t off = 0; off < n; off += 4096) decode_batch(d, evs + off, n - off < 4096 ? n - off : 4096, &sink);
    decode_flush(d, &sink);
    decode_destroy(d);
    free(evs);
    info->last_ns = fw.last;
    return KDRAW_OK;
}
