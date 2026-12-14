#ifndef UTILS_H
#define UTILS_H

/* ------------------------------------------------------------------ */
/* Memory helpers                                                     */
/* ------------------------------------------------------------------ */

#include <stddef.h>

void *mem_alloc(size_t size);
void *mem_realloc(void *ptr, size_t size);
char *mem_strdup(const char *s);

/* ------------------------------------------------------------------ */
/* Install root / cache directory                                     */
/* ------------------------------------------------------------------ */

const char *cfg_root(void);
void cfg_set_root(const char *root);
const char *cfg_cache_dir(void);

/* ------------------------------------------------------------------ */
/* Safe process execution (no shell, no injection)                    */
/* ------------------------------------------------------------------ */

int exec_run(char *const argv[]);

/* Run argv in a restricted sandbox: drops to nobody/nogroup, sets
 * resource limits (memory, file size, open files, processes). */
int exec_run_sandboxed(char *const argv[]);

/* ------------------------------------------------------------------ */
/* SHA-256 file verification                                          */
/* ------------------------------------------------------------------ */

int sha256_file(const char *path, char *out, size_t out_size);

/* ------------------------------------------------------------------ */
/* Version                                                            */
/* ------------------------------------------------------------------ */

const char *mcx_version(void);

/* ------------------------------------------------------------------ */
/* String utilities                                                   */
/* ------------------------------------------------------------------ */

void str_free_array(char **arr, int count);

/* ------------------------------------------------------------------ */
/* Colored output and confirmation                                    */
/* ------------------------------------------------------------------ */

#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_RED     "\033[31m"
#define COLOR_GREEN   "\033[32m"
#define COLOR_YELLOW  "\033[33m"
#define COLOR_BLUE    "\033[34m"
#define COLOR_CYAN    "\033[36m"

void ui_print(const char *color, const char *fmt, ...);
int ui_confirm(const char *prompt);

/* ------------------------------------------------------------------ */
/* Hook control                                                       */
/* Hooks are disabled by default for security; use --allow-hooks      */
/* ------------------------------------------------------------------ */

int hooks_allowed(void);
void set_allow_hooks(int allowed);

/* ------------------------------------------------------------------ */
/* Repository configuration                                           */
/* Repository URL can be overridden via $ROOT/etc/mcx.conf            */
/* Only HTTPS URLs are allowed (transport security).                  */
/* ------------------------------------------------------------------ */

/* Load repository config from <root>/etc/mcx.conf.
 * Overrides the hardcoded repo URL if found. Returns 0 on success. */
int cfg_load_repo_config(const char *root);

/* Return the effective repo URL (config override, or hardcoded default). */
const char *cfg_repo_url(void);

/* Set the repo URL directly (used by cfg_load_repo_config). */
void cfg_set_repo_url(const char *url);

/* Return 1 if a signal (SIGINT/SIGTERM) was received. */
int mcx_interrupted(void);

#endif /* UTILS_H */
