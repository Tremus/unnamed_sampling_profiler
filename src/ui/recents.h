#ifndef UI_RECENTS_H
#define UI_RECENTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Launch configurations and the recent list. No CUI types, so
 * tests can use it. The list is the user's own settings, not session data. */

#define LAUNCH_EXE_MAX  1024u
#define LAUNCH_ARGS_LEN 1024u
#define LAUNCH_ENV_LEN  2048u
#define RECENTS_MAX     24u
#define RECENTS_FILE    "recents.txt"

/* What the launch panel edits. args is a command line (quotes group words);
 * env is one NAME=value per line and is added to the GUI's own environment. */
typedef struct LaunchConfig {
    char exe[LAUNCH_EXE_MAX];
    char args[LAUNCH_ARGS_LEN];
    char cwd[LAUNCH_EXE_MAX];   /* empty: the GUI's working directory */
    char env[LAUNCH_ENV_LEN];
} LaunchConfig;

/* Newest first. */
typedef struct RecentList {
    LaunchConfig items[RECENTS_MAX];
    uint32_t     count;
} RecentList;

bool launch_config_equal(const LaunchConfig *a, const LaunchConfig *b);

/* Put cfg first; an equal entry is moved rather than repeated; the oldest
 * falls off. A config with an empty executable is refused. */
bool recents_add(RecentList *rl, const LaunchConfig *cfg);
void recents_remove(RecentList *rl, uint32_t index);
void recents_clear(RecentList *rl);

/* Text form: a header line, then one line per entry of four tab separated
 * fields (exe, args, cwd, env) with \\ \t \n \r escaped. format returns the
 * length it needs (excluding the NUL) and writes when it fits in cap. parse
 * replaces the list; a bad header gives false and an empty list, a bad line is
 * skipped. */
size_t recents_format(const RecentList *rl, char *buf, size_t cap);
bool   recents_parse(RecentList *rl, const char *text);

bool recents_load(RecentList *rl);       /* from the user's config directory */
bool recents_save(const RecentList *rl);

/* Splits a command line into words: whitespace separates, '...' is literal,
 * "..." keeps spaces and takes \" and \\, and a backslash outside quotes takes
 * the next character. Words are written NUL terminated one after another into
 * out; returns the word count, or -1 when out is too small or a quote is left
 * open. On Windows the rules are CommandLineToArgvW's instead (what
 * os_argv_to_cmdline writes back): only " quotes, a backslash is literal unless
 * a quote follows it, "" inside quotes is one quote, no single quotes. A quote
 * still open at the end is an error (-1) there too, where CommandLineToArgvW
 * would quote to the end. */
int launch_split_args(const char *line, char *out, size_t cap);

/* The helper changes directory and then execs the path as given, with no PATH
 * search, so the path must mean the same file everywhere: makes cfg->exe
 * absolute (realpath, against the GUI's directory). False with a sentence in
 * err when the file does not exist, or is not a file the user can execute.
 * A path to an application bundle (*.app, bundle.h) becomes the bundle's own
 * executable, and an empty cwd becomes the directory that holds the bundle. */
bool launch_resolve_exe(LaunchConfig *cfg, char *err, size_t err_cap);

/* True when path is something the helper can run: POSIX an executable regular
 * file; Windows a regular file named .exe that holds a PE image. Reads at most
 * a few bytes. For the recent list's red-entry check. */
bool launch_exe_ok(const char *path);

/* Builds a CMD_LAUNCH record (malloc; the caller frees) for cfg. argv[0] is
 * the executable path (which must be absolute, see above). environ_in is the GUI's own NULL terminated
 * environment; entries the config's env overrides are dropped. On failure
 * returns NULL and writes a sentence into err. */
void *launch_build_command(const LaunchConfig *cfg, uint32_t seq, uint32_t rate_hz, uint32_t flags,
                           char *const *environ_in, char *err, size_t err_cap);

#endif
