/* The platform layer's headers must compile on their own on
 * every platform: this file includes them and nothing platform-specific (only
 * the C library). Each function is assigned to a pointer of the type the
 * header promises, so a signature change breaks the build here.
 *
 * Built as the object library os_headers_check (compile only) until the
 * implementations land; then test_os_headers joins prof_tests. */
#include <stdio.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static OsOnce g_once = OS_ONCE_INIT;
static OsFile g_file = OS_FILE_INIT;   /* both initialisers work for a static */

/* Returns the number of failed checks. */
int test_os_headers(void)
{
    int failures = 0;

    /* os_thread.h */
    bool (*thread_start)(OsThread *, OsThreadFn, void *) = os_thread_start;
    void (*thread_join)(OsThread *) = os_thread_join;
    void (*thread_detach)(OsThread *) = os_thread_detach;
    bool (*mutex_init)(OsMutex *) = os_mutex_init;
    void (*mutex_op[3])(OsMutex *) = { os_mutex_destroy, os_mutex_lock, os_mutex_unlock };
    bool (*cond_init)(OsCond *) = os_cond_init;
    void (*cond_op[3])(OsCond *) = { os_cond_destroy, os_cond_signal, os_cond_broadcast };
    void (*cond_wait)(OsCond *, OsMutex *) = os_cond_wait;
    void (*once)(OsOnce *, void (*)(void)) = os_once;
    void (*sleep_ms)(uint32_t) = os_sleep_ms;
    void (*yield)(void) = os_yield;
    CHECK(sizeof(OsMutex) >= OS_MUTEX_BYTES && sizeof(OsCond) >= OS_COND_BYTES);
    CHECK(sizeof(OsThread) >= sizeof(void *));
    CHECK(g_once.state == 0);

    /* os_time.h */
    uint64_t (*clock[3])(void) = { os_mono_ns, os_mono_ms, os_wall_ns };

    /* os_file.h */
    OsError (*open_read)(const char *, uint32_t, OsFile *) = os_file_open_read;
    OsError (*read_at)(OsFile, void *, size_t, uint64_t, size_t *) = os_file_read_at;
    OsError (*file_size)(OsFile, uint64_t *) = os_file_size;
    void (*file_close)(OsFile *) = os_file_close;
    OsError (*read_all)(const char *, uint32_t, size_t, char **, size_t *) = os_file_read_all;
    OsError (*map)(const char *, const void **, uint64_t *) = os_file_map;
    void (*unmap)(const void *, uint64_t) = os_file_unmap;
    OsError (*write_atomic)(const char *, const void *, size_t) = os_file_write_atomic;
    OsError (*stat_)(const char *, bool, OsFileInfo *) = os_stat;
    bool (*is_exec)(const char *) = os_file_is_executable;
    OsError (*path_op[3])(const char *) = { os_mkdir, os_remove_file, os_remove_dir };
    OsError (*rename_)(const char *, const char *) = os_rename;
    OsError (*temp_dir)(const char *, char *, size_t) = os_temp_dir;
    OsError (*symlink_)(const char *, const char *, bool) = os_symlink;
    OsError (*real_path)(const char *, char *, size_t) = os_real_path;
    OsError (*dir_open)(const char *, OsDir **) = os_dir_open;
    const char *(*dir_next)(OsDir *, OsKind *) = os_dir_next;
    void (*dir_close)(OsDir **) = os_dir_close;
    OsFile none = OS_FILE_INIT;
    CHECK(none.h == -1 && g_file.h == -1);
    CHECK(OS_OK == 0 && OS_KIND_NONE == 0);
    CHECK((OS_OPEN_NOFOLLOW & OS_OPEN_NO_LINKS) == 0 && (OS_OPEN_NO_LINKS & OS_OPEN_REGULAR) == 0);

    /* os_path.h */
    bool (*is_sep)(char) = os_path_is_sep;
    bool (*is_abs)(const char *) = os_path_is_absolute;
    const char *(*base)(const char *) = os_path_basename;
    size_t (*dir_len)(const char *) = os_path_dir_len;
    bool (*join)(char *, size_t, const char *, const char *) = os_path_join;
    bool (*path_cmp[2])(const char *, const char *) = { os_path_equal, os_path_has_prefix };
    CHECK(OS_PATH_SEP == OS_PATH_SEP_STR[0]);

    /* os_proc.h */
    OsError (*spawn)(OsProc *, const char *, const char *const *) = os_proc_spawn;
#ifndef _WIN32
    OsError (*adopt)(uint32_t, OsProc *) = os_proc_adopt;
    CHECK(adopt != NULL);
#endif
    OsProcState (*wait)(OsProc *, uint32_t, int *) = os_proc_wait;
    bool (*terminate)(OsProc *) = os_proc_terminate;
    void (*release)(OsProc *) = os_proc_release;
    OsError (*str_out[2])(char *, size_t) = { os_proc_self_path, os_cwd };
    OsError (*get_env)(const char *, char *, size_t) = os_getenv;
    OsError (*image_path)(uint32_t, char *, size_t) = os_proc_image_path;
    CHECK(image_path != NULL);
    OsError (*chdir_)(const char *) = os_chdir;
#ifdef _WIN32
    bool (*to_cmdline)(const char *const *, char *, size_t) = os_argv_to_cmdline;
    CHECK(to_cmdline != NULL);
#endif
    CHECK(OS_PROC_RUNNING == 0 && OS_WAIT_FOREVER == UINT32_MAX);

    const void *all[] = {
        (const void *)&thread_start, (const void *)&thread_join, (const void *)&thread_detach,
        (const void *)&mutex_init, (const void *)mutex_op, (const void *)&cond_init, (const void *)cond_op,
        (const void *)&cond_wait, (const void *)&once, (const void *)&sleep_ms, (const void *)&yield,
        (const void *)clock, (const void *)&open_read, (const void *)&read_at, (const void *)&file_size,
        (const void *)&file_close, (const void *)&read_all, (const void *)&map, (const void *)&unmap,
        (const void *)&write_atomic, (const void *)&stat_, (const void *)&is_exec, (const void *)path_op,
        (const void *)&rename_, (const void *)&temp_dir, (const void *)&symlink_, (const void *)&real_path,
        (const void *)&dir_open, (const void *)&dir_next, (const void *)&dir_close, (const void *)&is_sep,
        (const void *)&is_abs, (const void *)&base, (const void *)&dir_len, (const void *)&join,
        (const void *)path_cmp, (const void *)&spawn, (const void *)&wait,
        (const void *)&terminate, (const void *)&release, (const void *)str_out, (const void *)&get_env,
        (const void *)&chdir_,
    };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) CHECK(all[i] != NULL);
    return failures;
}
