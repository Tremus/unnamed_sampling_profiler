#include "posix_priv.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "base/os_user.h"

/* The opaque storage. valid tells a user that was set from a zeroed one, so
 * that os_user_same never takes two zeroed users for uid 0. */
typedef struct {
    uint32_t valid;
    uint32_t uid, gid;
} PosixUser;

#define OS_STATIC_ASSERT(name, cond) typedef char os_assert_##name[(cond) ? 1 : -1]
OS_STATIC_ASSERT(user_size, sizeof(PosixUser) <= sizeof(OsUser));

static PosixUser *pu(OsUser *u) { return (PosixUser *)(void *)u->u.b; }
static const PosixUser *cpu(const OsUser *u) { return (const PosixUser *)(const void *)u->u.b; }

static void set(OsUser *u, uint32_t uid, uint32_t gid)
{
    memset(u, 0, sizeof *u);
    pu(u)->valid = 1;
    pu(u)->uid = uid;
    pu(u)->gid = gid;
}

OsError os_user_current(OsUser *u)
{
    set(u, (uint32_t)getuid(), (uint32_t)getgid());
    return OS_OK;
}

OsError os_user_from_ids(OsUser *u, uint32_t uid, uint32_t gid)
{
    memset(u, 0, sizeof *u);
    if (uid == 0 || gid == 0) return OS_ERR_DENIED;
    set(u, uid, gid);
    return OS_OK;
}

bool os_user_same(const OsUser *a, const OsUser *b)
{
    return cpu(a)->valid && cpu(b)->valid && cpu(a)->uid == cpu(b)->uid;
}

OsError os_user_id_string(const OsUser *u, char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!cpu(u)->valid) return OS_ERR_IO;
    int n = snprintf(buf, cap, "%u", (unsigned)cpu(u)->uid);
    if (n < 0 || (size_t)n >= cap) {
        buf[0] = 0;
        return OS_ERR_TOO_LONG;
    }
    return OS_OK;
}

void os_user_release(OsUser *u) { (void)u; }

uint32_t os_user_uid(const OsUser *u) { return cpu(u)->uid; }
uint32_t os_user_gid(const OsUser *u) { return cpu(u)->gid; }
