#ifndef UI_BUNDLE_H
#define UI_BUNDLE_H

#include <stdbool.h>
#include <stddef.h>

/* Application bundles. A bundle is a directory named
 * *.app whose Contents/Info.plist names its executable (CFBundleExecutable) in
 * Contents/MacOS. No CUI types, so tests can use it. Bundles exist on macOS only:
 * elsewhere bundle_is_app and bundle_name_is_app are false, and bundle_resolve
 * gives the path back unchanged (exe = path, dir = its directory part). */

/* True when path (trailing slashes ignored) ends in ".app" and is a directory
 * (symbolic links followed). Reads nothing else. */
bool bundle_is_app(const char *path);

/* True when the name ends in ".app" (trailing slashes ignored). Looks at the text only: no file access. */
bool bundle_name_is_app(const char *path);

/* Resolves the bundle at path: exe gets the absolute path of
 * <bundle>/Contents/MacOS/<CFBundleExecutable> (the bundle itself made absolute
 * with realpath), dir the absolute directory that holds the bundle (the default
 * working directory). The Info.plist is untrusted input: XML or binary, at most
 * 1 MiB, only a plain file name is accepted as the executable (no '/', not "."
 * or ".."), only its top level dictionary is read. The executable must be a
 * regular file the user can run (a link is followed). False with a sentence in
 * err (may be NULL) otherwise; exe and dir are then untouched. Either of exe
 * and dir may be NULL. Nothing is executed. */
bool bundle_resolve(const char *path, char *exe, size_t exe_cap, char *dir, size_t dir_cap, char *err, size_t err_cap);

/* The CFBundleExecutable of a property list held in memory (the part of
 * bundle_resolve that reads untrusted bytes), for tests. Same rules. */
bool bundle_plist_executable(const unsigned char *data, size_t len, char *name, size_t cap);

#endif
