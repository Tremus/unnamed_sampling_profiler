/* Throwaway (docs/research/kdebug-interrupts-dyld.md): print this process's shared-cache base and UUID.
 * dyld_priv.h is not in the SDK, so the two exported symbols are declared here. */
#include <stdbool.h>
#include <stdio.h>
#include <uuid/uuid.h>
extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);
int main(void)
{
    size_t len = 0;
    const void *base = _dyld_get_shared_cache_range(&len);
    uuid_t u; char s[40] = "?";
    if (_dyld_get_shared_cache_uuid(u)) uuid_unparse_upper(u, s);
    printf("base=%p len=0x%zx uuid=%s\n", base, len, s);
    return 0;
}
