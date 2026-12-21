/* The capture and protocol headers must compile on their own: this file
 * includes them and nothing platform-specific (only the C library). */
#include <stdio.h>

#include "capture/backend.h"
#include "capture/events.h"
#include "ipc/protocol.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* A backend that does nothing, to check BackendOps can be filled in. */
static BackendStatus null_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{
    (void)b; (void)c; (void)s; *pid = 0;
    return BACKEND_ERR_UNSUPPORTED;
}
static BackendStatus null_attach(Backend *b, const CaptureConfig *c, uint32_t pid)
{
    (void)b; (void)c; (void)pid;
    return BACKEND_ERR_UNSUPPORTED;
}
static BackendStatus null_call(Backend *b) { (void)b; return BACKEND_OK; }
static BackendStatus null_rate(Backend *b, uint32_t hz) { (void)b; (void)hz; return BACKEND_OK; }
static BackendStatus null_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t timeout_ms)
{
    (void)b; (void)buf; (void)cap; (void)timeout_ms; *len = 0;
    return BACKEND_END;
}
static void null_destroy(Backend *b) { (void)b; }

static const BackendOps null_ops = {
    "null", null_launch, null_attach, null_call, null_call, null_rate, null_call, null_poll, null_destroy
};

/* Returns the number of failed checks. */
int test_capture_headers(void)
{
    int failures = 0;

    /* layouts the wire depends on (the headers assert the sizes too) */
    CHECK(sizeof(RecordHeader) == 8);
    CHECK(sizeof(EventSample) % RECORD_ALIGN == 0);
    CHECK(sizeof(EventModule) % RECORD_ALIGN == 0);
    CHECK(RECORD_PAD(1) == 8 && RECORD_PAD(8) == 8 && RECORD_PAD(57) == 64);
    CHECK(RECORD_PAD(sizeof(EventSample) + STACK_FRAMES_MAX * 8) <= RECORD_SIZE_MAX);
    CHECK(RECORD_PAD(sizeof(EventModule) + PATH_LEN_MAX) <= RECORD_SIZE_MAX);

    /* build a sample record with three frames in an aligned buffer */
    uint64_t buf[32] = { 0 };
    EventSample *s = (EventSample *)buf;
    s->frame_count = 3;
    s->h.type = EVENT_SAMPLE;
    s->h.size = (uint32_t)RECORD_PAD(sizeof *s + s->frame_count * sizeof s->frames[0]);
    s->frames[2] = 0x1000;
    CHECK(s->h.size == 80);
    CHECK(buf[(offsetof(EventSample, frames) / 8) + 2] == 0x1000);

    /* module flags are distinct bits */
    CHECK((MODULE_UUID_KNOWN & MODULE_AT_START) == 0 && (MODULE_SHARED_CACHE & (MODULE_UUID_KNOWN | MODULE_AT_START)) == 0);

    /* type ranges do not overlap */
    CHECK((int)EVENT_MESSAGE < (int)PROTO_HELLO && PROTO_REPLY < CMD_HELLO);

    Backend b = { &null_ops };
    uint32_t pid = 1;
    CHECK(b.ops->launch(&b, 0, 0, &pid) == BACKEND_ERR_UNSUPPORTED && pid == 0);
    size_t len = 1;
    CHECK(b.ops->poll(&b, buf, sizeof buf, &len, 0) == BACKEND_END && len == 0);
    CHECK(b.ops->attach(&b, 0, 1) == BACKEND_ERR_UNSUPPORTED);
    b.ops->destroy(&b);
    return failures;
}
