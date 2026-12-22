/* The capture and protocol headers must compile on their own: this file
 * includes them and nothing platform-specific (only the C library). */
#include <stdio.h>
#include <string.h>

#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/events.h"
#include "helper/helper.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

/* HelperConfig.belongs takes the connection's user. */
static bool null_belongs(uint32_t pid, const OsUser *user) { (void)user; return pid == 1; }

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

    /* module flags are distinct bits; 0x0001 (version 1's MODULE_UUID_KNOWN) stays unused */
    CHECK((MODULE_SHARED_CACHE & MODULE_AT_START) == 0 && ((MODULE_SHARED_CACHE | MODULE_AT_START) & 0x0001u) == 0);

    /* lost flags are distinct bits; LOST_STACK (version 2) is 0x0008 */
    CHECK(LOST_COUNT_KNOWN == 0x0001u && LOST_IN_KERNEL == 0x0002u && LOST_IN_HELPER == 0x0004u && LOST_STACK == 0x0008u);
    CHECK((LOST_COUNT_KNOWN & LOST_IN_KERNEL) == 0 && (LOST_COUNT_KNOWN & LOST_IN_HELPER) == 0 &&
          (LOST_COUNT_KNOWN & LOST_STACK) == 0 && (LOST_IN_KERNEL & LOST_IN_HELPER) == 0 &&
          (LOST_IN_KERNEL & LOST_STACK) == 0 && (LOST_IN_HELPER & LOST_STACK) == 0);

    /* protocol version 2: a module id with a kind */
    CHECK(PROTOCOL_VERSION == 2);
    CHECK(sizeof(EventModule) == 72 && offsetof(EventModule, path) == 72);
    CHECK(offsetof(EventModule, id) == 32 && sizeof(((EventModule *)0)->id) == MODULE_ID_MAX);
    CHECK(offsetof(EventModule, id_kind) == 52 && offsetof(EventModule, id_len) == 56);
    CHECK(offsetof(EventModule, pid) == 60 && offsetof(EventModule, flags) == 64 && offsetof(EventModule, path_len) == 68);
    CHECK(MODULE_ID_MAX == 20 && MODULE_ID_NONE == 0 && MODULE_ID_MACHO_UUID == 1 && MODULE_ID_PE == 2 &&
          MODULE_ID_ELF_BUILD_ID == 3);
    {
        uint64_t mb[16] = { 0 };
        EventModule *m = (EventModule *)mb;
        m->h.type = EVENT_MODULE_LOADED;
        m->id_kind = MODULE_ID_PE;
        m->id_len = 8;
        m->path_len = 5;
        memcpy(m->path, "a.exe", 5);
        m->h.size = (uint32_t)RECORD_PAD(sizeof *m + m->path_len);
        CHECK(m->h.size == 80);
    }

    /* the hello's uid word is reserved now */
    CHECK(sizeof(ProtoHello) == 24 && offsetof(ProtoHello, reserved) == 16 && sizeof(((ProtoHello *)0)->reserved) == 8);

    /* a launch names its user by OsUser, opaque here */
    {
        OsUser u;
        memset(&u, 0, sizeof u);
        LaunchSpec spec;
        memset(&spec, 0, sizeof spec);
        spec.user = &u;
        CHECK(spec.user == &u && sizeof(OsUser) == OS_USER_BYTES);
        HelperConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.user = &u;
        cfg.belongs = null_belongs;
        CHECK(cfg.belongs(1, cfg.user) && !cfg.belongs(2, cfg.user));
        IpcConn c;
        memset(&c, 0, sizeof c);
        CHECK(c.ch == NULL && IPC_QUEUE_MIN > RECORD_SIZE_MAX && IPC_ENDPOINT_MAX >= 128);
    }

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
