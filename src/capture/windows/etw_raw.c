/* The ETWRAWS1 replay format (etw_raw.h): etw_spike's files read as they are. The
 * EVENT_HEADER and ETW_BUFFER_CONTEXT offsets are evntcons.h's, as
 * tools/spike/etw_spike.c writes them and etw_report.c reads them. */
#include "capture/windows/etw_raw.h"

#include <string.h>

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

bool etw_raw_header_read(const uint8_t *buf, size_t len, EtwRawHeader *out)
{
    if (!buf || len < ETW_RAW_HEADER_SIZE || memcmp(buf, ETW_RAW_MAGIC, 8) != 0) return false;
    if (etw_rd32(buf + 8) != ETW_RAW_VERSION || etw_rd32(buf + 12) != ETW_RAW_HEADER_SIZE) return false;
    EtwRawHeader h;
    h.qpc_freq     = etw_rd64(buf + 16);
    h.target_pid   = etw_rd32(buf + 24);
    h.requested_hz = etw_rd32(buf + 28);
    h.interval_old = etw_rd32(buf + 32);
    h.interval_set = etw_rd32(buf + 36);
    h.enable_flags = etw_rd32(buf + 40);
    h.options      = etw_rd32(buf + 44);
    h.start_qpc    = etw_rd64(buf + 48);
    h.cpu_count    = etw_rd32(buf + 56);
    h.reserved     = etw_rd32(buf + 60);
    if (h.qpc_freq == 0) return false;
    *out = h;
    return true;
}

void etw_raw_header_write(uint8_t out[ETW_RAW_HEADER_SIZE], const EtwRawHeader *h)
{
    memset(out, 0, ETW_RAW_HEADER_SIZE);
    memcpy(out, ETW_RAW_MAGIC, 8);
    wr32(out + 8, ETW_RAW_VERSION);
    wr32(out + 12, ETW_RAW_HEADER_SIZE);
    wr64(out + 16, h->qpc_freq);
    wr32(out + 24, h->target_pid);
    wr32(out + 28, h->requested_hz);
    wr32(out + 32, h->interval_old);
    wr32(out + 36, h->interval_set);
    wr32(out + 40, h->enable_flags);
    wr32(out + 44, h->options);
    wr64(out + 48, h->start_qpc);
    wr32(out + 56, h->cpu_count);
}

size_t etw_raw_frame_read(const uint8_t *buf, size_t len, EtwRecord *rec)
{
    if (!buf || len < ETW_RAW_FRAME_FIXED) return 0;
    uint32_t size = etw_rd32(buf);
    if (size < ETW_RAW_FRAME_FIXED || (size & 7u) || size > len) return 0;
    uint16_t ext = etw_rd16(buf + 4), ulen = etw_rd16(buf + 6);
    const uint8_t *eh = buf + 8;
    size_t at = ETW_RAW_FRAME_FIXED;
    for (uint16_t i = 0; i < ext; i++) {
        if (at + 8 > size) return 0;
        size_t item = 8 + (((size_t)etw_rd16(buf + at + 2) + 7u) & ~(size_t)7u);
        if (item > size - at) return 0;
        at += item;
    }
    if (ulen > size - at) return 0;
    memset(rec, 0, sizeof *rec);
    rec->ts           = etw_rd64(eh + ETW_RAW_EH_TIMESTAMP);
    rec->tid          = etw_rd32(eh + ETW_RAW_EH_TID);
    rec->pid          = etw_rd32(eh + ETW_RAW_EH_PID);
    rec->provider     = etw_provider_of(eh + ETW_RAW_EH_PROVIDER);
    rec->opcode       = eh[ETW_RAW_EH_OPCODE];
    rec->version      = eh[ETW_RAW_EH_VERSION];
    rec->header_flags = etw_rd16(eh + ETW_RAW_EH_FLAGS);
    rec->cpu          = (rec->header_flags & ETW_HDR_FLAG_PROCESSOR_INDEX) ? etw_rd16(buf + 88) : buf[88];
    rec->user_len     = ulen;
    rec->user         = buf + at;
    return size;
}

size_t etw_raw_frame_size(const EtwRecord *rec)
{
    return ETW_RAW_FRAME_FIXED + (((size_t)rec->user_len + 7u) & ~(size_t)7u);
}

size_t etw_raw_frame_write(uint8_t *out, size_t cap, const EtwRecord *rec)
{
    if (rec->user_len > 65535u) return 0;
    size_t size = etw_raw_frame_size(rec);
    if (cap < size) return 0;
    memset(out, 0, size);
    wr32(out, (uint32_t)size);
    wr16(out + 6, (uint16_t)rec->user_len);
    uint8_t *eh = out + 8;
    wr16(eh + ETW_RAW_EH_SIZE, ETW_RAW_EH_BYTES);
    wr16(eh + ETW_RAW_EH_FLAGS, (uint16_t)(rec->header_flags | ETW_HDR_FLAG_CLASSIC_HEADER |
                                           ETW_HDR_FLAG_64_BIT_HEADER | ETW_HDR_FLAG_PROCESSOR_INDEX));
    wr32(eh + ETW_RAW_EH_TID, rec->tid);
    wr32(eh + ETW_RAW_EH_PID, rec->pid);
    wr64(eh + ETW_RAW_EH_TIMESTAMP, rec->ts);
    const uint8_t *g = etw_provider_guid(rec->provider);
    if (g) memcpy(eh + ETW_RAW_EH_PROVIDER, g, 16);
    eh[ETW_RAW_EH_VERSION] = rec->version;
    eh[ETW_RAW_EH_OPCODE] = rec->opcode;
    wr16(out + 88, rec->cpu);
    if (rec->user_len) memcpy(out + ETW_RAW_FRAME_FIXED, rec->user, rec->user_len);
    return size;
}
