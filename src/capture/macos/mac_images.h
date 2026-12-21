#ifndef CAPTURE_MACOS_MAC_IMAGES_H
#define CAPTURE_MACOS_MAC_IMAGES_H

#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"

/* Module facts the decoder cannot get from the trace (T1h, plan 4.6 "Module
 * load order", 5.2 "Modules"). macOS only; real system calls, no files
 * opened: the root helper never opens a path a trace or a target supplied.
 *
 * mac_own_shared_cache: the helper's own dyld shared cache (UUID, base,
 * length, file path), from libdyld's _dyld_get_shared_cache_range,
 * _dyld_get_shared_cache_uuid and dyld_shared_cache_file_path (exported, in
 * dyld's private dyld_priv.h). A traced process whose SHARED_CACHE record
 * has the same UUID gets this length (R2: the base always comes from the
 * process's own record). 0, or ENOENT when there is no cache.
 *
 * mac_task_images: a live process's images from its dyld image list
 * (task_info TASK_DYLD_INFO, the SDK's mach-o/dyld_images.h
 * dyld_all_image_infos, read with mach_vm_read_overwrite), for an attach.
 * Each is passed to fn as an EVENT_MODULE_LOADED record with MODULE_AT_START
 * and time_ns, pid set, size 0 (the GUI fills it, as for trace events):
 * first dyld itself (outside the load order, as in the trace), then the
 * infoArray in dyld's load order with the shared-cache region (MODULE_SHARED_
 * CACHE, the process's own cache UUID and base) in place of its first cache
 * image and every other cache image left out. An image is outside the cache
 * when the uuidArray has it ("only images not in dyld shared cache"), or,
 * when the cache has the helper's UUID, when it lies outside the helper's
 * range. The target's memory is untrusted: counts are capped, strings
 * bounded and NUL-checked. 0, or an errno: EPERM when the task port is
 * refused (a process that denies debuggers), ESRCH when gone, EIO when the
 * list cannot be read (dyld still starting). */

typedef void (*MacImageFn)(void *arg, const RecordHeader *rec); /* an EventModule */

int mac_own_shared_cache(uint8_t uuid[16], uint64_t *base, uint64_t *size, char *path, size_t path_cap);
int mac_task_images(int32_t pid, uint64_t time_ns, MacImageFn fn, void *arg);

#endif
