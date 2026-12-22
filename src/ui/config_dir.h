#ifndef UI_CONFIG_DIR_H
#define UI_CONFIG_DIR_H

#include <stdbool.h>
#include <stddef.h>

/* The user's own configuration directory for the profiler: the GUI
 * runs unprivileged, so this is always the invoking user's, never root's.
 * macOS: ~/Library/Application Support/profiler; Windows: %APPDATA%\profiler;
 * elsewhere $XDG_CONFIG_HOME/profiler or ~/.config/profiler. */

/* Writes the path of file `name` inside the directory into buf and creates the
 * directory when missing. False when there is no home directory, the path does
 * not fit, or the directory cannot be created. */
bool ui_config_path(char *buf, size_t cap, const char *name);

/* Whole-file helpers for small text files (layouts, recents). read: NUL
 * terminated into buf, false when missing or too big. write: via a temporary
 * file and rename, false on failure. */
bool ui_config_read(const char *name, char *buf, size_t cap);
bool ui_config_write(const char *name, const char *text);

#endif
