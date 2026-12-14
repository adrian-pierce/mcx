#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "utils.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/param.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <grp.h>

/* ================================================================== */
/* Memory helpers                                                     */
/* ================================================================== */

void *mem_alloc(size_t size)
{
    void *ptr = malloc(size);
    if (!ptr) { perror("malloc"); return NULL; }
    return ptr;
}

void *mem_realloc(void *ptr, size_t size)
{
    void *new_ptr = realloc(ptr, size);
    if (!new_ptr) { perror("realloc"); return NULL; }
    return new_ptr;
}

char *mem_strdup(const char *s)
{
    char *dup = strdup(s);
    if (!dup) { perror("strdup"); return NULL; }
    return dup;
}

/* ================================================================== */
/* Install root / cache directory                                     */
/* ================================================================== */

static char install_root[PATH_MAX] = "/";
static char cache_dir[PATH_MAX * 2] = "";

const char *cfg_root(void)
{
    return install_root;
}

void cfg_set_root(const char *root)
{
    strncpy(install_root, root, sizeof(install_root) - 1);
    install_root[sizeof(install_root) - 1] = '\0';

    /* Drop trailing slash (except for the root "/"). */
    size_t len = strlen(install_root);
    if (len > 1 && install_root[len - 1] == '/') {
        install_root[len - 1] = '\0';
    }

    cache_dir[0] = '\0';
}

const char *cfg_cache_dir(void)
{
    if (cache_dir[0] == '\0') {
        snprintf(cache_dir, sizeof(cache_dir), "%s/var/cache/mcx", install_root);
        fs_mkdir_p(cache_dir, 0755);
    }
    return cache_dir;
}

/* ================================================================== */
/* Hook control                                                       */
/* ================================================================== */

static int allow_hooks = 0;

int hooks_allowed(void)
{
    return allow_hooks;
}

void set_allow_hooks(int allowed)
{
    allow_hooks = allowed ? 1 : 0;
}

/* ================================================================== */
/* Repository configuration                                           */
/* ================================================================== */

static char repo_url_override[1024] = "";

/* Parse a simple key = "value" line from a config file.
 * Returns a copy of the value (caller frees), or NULL if not found. */
static char *config_get_string(const char *content, const char *key)
{
    const char *p = content;
    size_t keylen = strlen(key);

    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;

        if (strncmp(p, key, keylen) == 0 && p[keylen] == ' ') {
            const char *eq = p + keylen + 1;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                if (*eq == '"' || *eq == '\'') {
                    char quote = *eq++;
                    const char *end = strchr(eq, quote);
                    if (end) {
                        size_t vlen = (size_t)(end - eq);
                        char *val = mem_alloc(vlen + 1);
                        memcpy(val, eq, vlen);
                        val[vlen] = '\0';
                        return val;
                    }
                }
            }
        }

        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }

    return NULL;
}

int cfg_load_repo_config(const char *root)
{
    char config_path[PATH_MAX];
    snprintf(config_path, sizeof(config_path), "%s/etc/mcx.conf", root);

    char *content = fs_read_file(config_path);
    if (!content) {
        /* Config file not present is not an error. */
        return 0;
    }

    char *url = config_get_string(content, "repo_url");
    free(content);

    if (!url) {
        return 0;
    }

    /* Enforce HTTPS-only transport. */
    if (strncmp(url, "https://", 8) != 0) {
        fprintf(stderr, "Error: repo URL must use https://, got: %s\n", url);
        free(url);
        return -1;
    }

    cfg_set_repo_url(url);
    free(url);
    return 0;
}

const char *cfg_repo_url(void)
{
    if (repo_url_override[0] != '\0') {
        return repo_url_override;
    }
    return "https://github.com/adrian-pierce/mcxPackages";
}

void cfg_set_repo_url(const char *url)
{
    strncpy(repo_url_override, url, sizeof(repo_url_override) - 1);
    repo_url_override[sizeof(repo_url_override) - 1] = '\0';
}

/* ================================================================== */
/* Safe process execution (no shell, no injection)                    */
/* ================================================================== */

int exec_run(char *const argv[])
{
    if (!argv || !argv[0]) return -1;

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }

    if (pid == 0) {
        execvp(argv[0], argv);
        perror("execvp");
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("waitpid");
        return -1;
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -1;
    return -1;
}

/* ================================================================== */
/* Sandboxed process execution                                        */
/* ================================================================== */

/* Run a child process with restricted privileges and resources.
 * Drops to nobody/nogroup and sets rlimits to limit the blast radius
 * of untrusted hook scripts. */
int exec_run_sandboxed(char *const argv[])
{
    if (!argv || !argv[0]) return -1;

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }

    if (pid == 0) {
        /* Best-effort: drop supplementary groups (requires privileges). */
        setgroups(0, NULL);

        /* Best-effort: drop to nobody/nogroup (requires privileges).
         * When running as an unprivileged user, these calls simply fail
         * and we continue with resource limits only. */
        struct passwd *pw = getpwnam("nobody");
        if (pw) {
            setgid(pw->pw_gid);
            setuid(pw->pw_uid);
        } else {
            setgid(65534);
            setuid(65534);
        }

        /* Resource limits to constrain the sandboxed process.
         * These can be set by any process on itself. */
        struct rlimit rl;

        /* Address space: cap at 128 MB. */
        rl.rlim_cur = 128 * 1024 * 1024;
        rl.rlim_max = 128 * 1024 * 1024;
        setrlimit(RLIMIT_AS, &rl);

        /* File size: cap at 16 MB. */
        rl.rlim_cur = 16 * 1024 * 1024;
        rl.rlim_max = 16 * 1024 * 1024;
        setrlimit(RLIMIT_FSIZE, &rl);

        /* Open file descriptors: cap at 64. */
        rl.rlim_cur = 64;
        rl.rlim_max = 64;
        setrlimit(RLIMIT_NOFILE, &rl);

        /* Max processes: not limited (shell scripts need to fork). */

        /* Core dumps disabled. */
        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &rl);

        /* Restrictive umask. */
        umask(0077);

        execvp(argv[0], argv);
        perror("execvp");
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("waitpid");
        return -1;
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -1;
    return -1;
}

/* ================================================================== */
/* SHA-256 file verification                                          */
/* ================================================================== */

int sha256_file(const char *path, char *out, size_t out_size)
{
    if (!path || out_size < 65) return -1;

    int pipefd[2];
    if (pipe(pipefd) < 0) return -1;

    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return -1; }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        char *argv[] = { "sha256sum", (char *)path, NULL };
        execvp("sha256sum", argv);
        _exit(127);
    }

    close(pipefd[1]);
    char line[512];
    ssize_t n = read(pipefd[0], line, sizeof(line) - 1);
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return -1;
    }

    if (n <= 0) return -1;
    line[n] = '\0';

    char *hash = strtok(line, " \t\n\r");
    if (!hash) return -1;

    size_t hlen = strlen(hash);
    if (hlen >= out_size) return -1;

    memcpy(out, hash, hlen);
    out[hlen] = '\0';
    return 0;
}

/* ================================================================== */
/* Version                                                            */
/* ================================================================== */

const char *mcx_version(void)
{
    return "mcx 1.0.0";
}

/* ================================================================== */
/* String utilities                                                   */
/* ================================================================== */

void str_free_array(char **arr, int count)
{
    if (!arr) return;
    for (int i = 0; i < count; i++) free(arr[i]);
    free(arr);
}

/* ================================================================== */
/* Colored output and confirmation                                    */
/* ================================================================== */

void ui_print(const char *color, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%s", color);
    vprintf(fmt, ap);
    printf("%s", COLOR_RESET);
    va_end(ap);
    fflush(stdout);
}

int ui_confirm(const char *prompt)
{
    printf("%s%s%s [%sy%s/%sN%s]: ", COLOR_BOLD, COLOR_CYAN, prompt,
           COLOR_GREEN, COLOR_RESET, COLOR_RED, COLOR_RESET);
    fflush(stdout);
    char buf[16];
    if (!fgets(buf, sizeof(buf), stdin)) return 0;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
        buf[--len] = '\0';
    }
    return (strcmp(buf, "y") == 0 || strcmp(buf, "Y") == 0 ||
            strcmp(buf, "yes") == 0 || strcmp(buf, "Yes") == 0);
}
