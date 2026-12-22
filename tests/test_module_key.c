/* The resolver's module keys (base/module_id.h, SymModuleDesc in symbols/symbols.h).
 * Portable: no image is read, only registration is checked.
 *  - Ids are one module when kind, length and bytes all match. A PE id is not a
 *    Mach-O id even when its 8 bytes are the first 8 bytes of the Mach-O UUID.
 *  - An id that module_id_valid() rejects counts as no id: the module is keyed by
 *    (path, epoch), and the id bytes are ignored. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "base/module_id.h"
#include "symbols/symbols.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Register path/epoch with an id of the given kind and length (len <= MODULE_ID_MAX). */
static SymModule add_id(Symbols *s, const char *path, uint32_t epoch, uint32_t kind,
                        const uint8_t *id, uint32_t len)
{
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = path;
    d.path_len = path ? (uint32_t)strlen(path) : 0;
    d.id_kind = kind;
    d.id_len = len;
    if (id && len) memcpy(d.id, id, len);
    d.epoch = epoch;
    return s->ops->add_module(s, &d);
}

static void test_pe_is_not_macho(Symbols *s)
{
    uint8_t mo[16], pe[8], other[8];
    for (int i = 0; i < 16; i++) mo[i] = (uint8_t)(0xA0 + i);
    memcpy(pe, mo, 8);              /* a PE id with the same bytes as the Mach-O id */
    memcpy(other, mo + 8, 8);       /* other bytes, same kind and length */

    const char *path = "C:/app/target.exe";
    SymModule m = add_id(s, path, 1, MODULE_ID_MACHO_UUID, mo, 16);
    SymModule p = add_id(s, path, 1, MODULE_ID_PE, pe, 8);
    CHECK(m != 0 && p != 0);
    CHECK(m != p);

    /* Same kind, length and bytes is the same module, whatever the path or epoch given. */
    CHECK(add_id(s, path, 1, MODULE_ID_PE, pe, 8) == p);
    CHECK(add_id(s, path, 1, MODULE_ID_MACHO_UUID, mo, 16) == m);
    CHECK(add_id(s, NULL, 0, MODULE_ID_PE, pe, 8) == p);

    /* Same kind and length, other bytes: another module. */
    CHECK(add_id(s, path, 1, MODULE_ID_PE, other, 8) != p);

    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi) && mi.id_kind == MODULE_ID_MACHO_UUID && mi.id_len == 16);
    CHECK(s->ops->module_info(s, p, &mi) && mi.id_kind == MODULE_ID_PE && mi.id_len == 8);
}

static void test_invalid_id_keyed_by_path(Symbols *s)
{
    const char *path = "C:/app/other.exe";
    uint8_t a[16], b[16];
    memset(a, 0x11, sizeof a);
    memset(b, 0x22, sizeof b);

    /* A PE id is 8 bytes; 16 does not fit the kind, so the id is unknown. */
    SymModule x = add_id(s, path, 5, MODULE_ID_PE, a, 16);
    CHECK(x != 0);
    CHECK(add_id(s, path, 5, MODULE_ID_PE, b, 16) == x);      /* the id bytes are ignored */
    CHECK(add_id(s, path, 5, MODULE_ID_NONE, NULL, 0) == x);  /* no id at all: same key */
    CHECK(add_id(s, path, 5, 99, a, 16) == x);                /* unknown kind */
    CHECK(add_id(s, path, 5, MODULE_ID_PE, NULL, 0) == x);    /* length 0 */

    /* The key is (path, epoch): another epoch or another path is another module. */
    CHECK(add_id(s, path, 6, MODULE_ID_PE, a, 16) != x);
    CHECK(add_id(s, "C:/app/else.exe", 5, MODULE_ID_PE, a, 16) != x);

    /* Unknown id: the module reports no id. */
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, x, &mi) && mi.id_kind == MODULE_ID_NONE && mi.id_len == 0);
}

int test_module_key(void)
{
    failures = 0;
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (s) {
        test_pe_is_not_macho(s);
        test_invalid_id_keyed_by_path(s);
        s->ops->destroy(s);
    }
    printf("module_key: %s\n", failures ? "FAILED" : "ok");
    return failures;
}
