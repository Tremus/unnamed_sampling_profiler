#ifndef DBGHELP_ORACLE_H
#define DBGHELP_ORACLE_H

/* Test-only: DbgHelp's answers about a PE file with a PDB, used as the oracle for our own PE and PDB
 * readers. Windows only. The file is mapped as a symbol module at a fake base, never run.
 * An RVA is relative to the image base. */

#include <stdbool.h>
#include <stdint.h>

#define ORACLE_MAX_FRAMES 16
#define ORACLE_MAX_FOUND 8

typedef struct {
    char name[256];
    char file[260];   /* empty when there is no line */
    uint32_t line;    /* 0 when there is no line */
} OracleFrame;

/* The inline chain at an RVA, innermost first; the last frame is the real function. */
typedef struct {
    OracleFrame f[ORACLE_MAX_FRAMES];
    int n;
} OracleChain;

typedef struct {
    void *proc;       /* the fake process handle DbgHelp is keyed by */
    uint64_t base;
} Oracle;

bool oracle_open(Oracle *o, const char *exe_path);
void oracle_close(Oracle *o);

/* Functions named `name` (all of them, for statics): start RVAs and sizes. Returns the count. */
int oracle_find(Oracle *o, const char *name, uint32_t rva[ORACLE_MAX_FOUND], uint32_t size[ORACLE_MAX_FOUND]);

/* Name, line and inline chain at one RVA. False when DbgHelp knows no symbol there. */
bool oracle_at(Oracle *o, uint32_t rva, OracleChain *out);

/* Every symbol DbgHelp lists for the module that is code (a procedure, a public symbol or an export in
 * an executable section): rva and size as DbgHelp has them, size 0 when it has none. Not in address
 * order. Returns the number of calls. For prof-symcheck. */
typedef void (*OracleFuncFn)(void *user, const char *name, uint32_t rva, uint32_t size);
int oracle_enum_functions(Oracle *o, OracleFuncFn fn, void *user);

/* Whether DbgHelp loaded a PDB for the module (SymType is SymPdb), not just exports. Call after a search
 * or enumeration: modules load on first use. */
bool oracle_has_pdb(Oracle *o);

/* The displacement DbgHelp reports for the line at rva: 0 when a line row starts exactly there. False when
 * DbgHelp has no line. */
bool oracle_line_disp(Oracle *o, uint32_t rva, uint32_t *disp);

#endif
