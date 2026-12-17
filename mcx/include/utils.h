#ifndef UTILS_H
#define UTILS_H

#include <stddef.h>

void *mem_alloc(size_t size);
void *mem_realloc(void *ptr, size_t size);
char *mem_strdup(const char *s);

const char *cfg_root(void);
void cfg_set_root(const char *root);
const char *cfg_cache_dir(void);

int exec_run(char *const argv[]);
int exec_run_sandboxed(char *const argv[]);

int sha256_file(const char *path, char *out, size_t out_size);

const char *mcx_version(void);

void str_free_array(char **arr, int count);

#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_DIM     "\033[2m"
#define COLOR_RED     "\033[31m"
#define COLOR_GREEN   "\033[32m"
#define COLOR_YELLOW  "\033[33m"
#define COLOR_BLUE    "\033[34m"
#define COLOR_MAGENTA "\033[35m"
#define COLOR_CYAN    "\033[36m"

void ui_print(const char *color, const char *fmt, ...);
void ui_banner(const char *title);
void ui_section(const char *title);
void ui_success(const char *fmt, ...);
void ui_error(const char *fmt, ...);
void ui_warning(const char *fmt, ...);
void ui_info(const char *fmt, ...);
void ui_step(const char *fmt, ...);
void ui_progress(int current, int total, const char *label);
int ui_confirm(const char *prompt);
void ui_download_start(const char *msg);
void ui_download_stop(void);
int download_file(const char *url, const char *dest);

int hooks_allowed(void);
void set_allow_hooks(int allowed);

int cfg_load_repo_config(const char *root);

const char *cfg_repo_url(void);

void cfg_set_repo_url(const char *url);

int mcx_interrupted(void);

#endif
