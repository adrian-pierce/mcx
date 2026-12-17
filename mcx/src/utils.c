#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "utils.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <pthread.h>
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

void *mem_alloc(size_t size) {
    void *ptr = malloc(size);
    if (!ptr) { perror("malloc"); return NULL; }
    return ptr;
}

void *mem_realloc(void *ptr, size_t size) {
    void *new_ptr = realloc(ptr, size);
    if (!new_ptr) { perror("realloc"); return NULL; }
    return new_ptr;
}

char *mem_strdup(const char *s) {
    char *dup = strdup(s);
    if (!dup) { perror("strdup"); return NULL; }
    return dup;
}

static volatile int g_spinner_running = 0;
static pthread_t g_spinner_thread;

static void *ui_download_spinner(void *arg) {
    const char *frames = "|/-\\";
    int i = 0;
    const char *msg = (const char *)arg;
    while (g_spinner_running) {
        printf("\r:: %s... %c", msg, frames[i]);
        fflush(stdout);
        i = (i + 1) % 4;
        usleep(100000);
    }
    printf("\r:: %s... done    \n", msg);
    fflush(stdout);
    return NULL;
}

void ui_download_start(const char *msg) {
    g_spinner_running = 1;
    pthread_create(&g_spinner_thread, NULL, ui_download_spinner, (void *)msg);
}

void ui_download_stop(void) {
    g_spinner_running = 0;
    pthread_join(g_spinner_thread, NULL);
}

static int aria2c_available(void) {
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    char *path_copy = strdup(path);
    if (!path_copy) return 0;
    char *saveptr = NULL;
    char *dir = strtok_r(path_copy, ":", &saveptr);
    int found = 0;
    while (dir) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/aria2c", dir);
        if (access(full, X_OK) == 0) {
            found = 1;
            break;
        }
        dir = strtok_r(NULL, ":", &saveptr);
    }
    free(path_copy);
    return found;
}

int download_file(const char *url, const char *dest) {
    if (aria2c_available()) {
        /* Split dest into directory and filename for aria2c */
        char dest_copy[PATH_MAX * 2];
        strncpy(dest_copy, dest, sizeof(dest_copy) - 1);
        dest_copy[sizeof(dest_copy) - 1] = '\0';

        char *last_slash = strrchr(dest_copy, '/');
        char dir[PATH_MAX * 2];
        char fname[PATH_MAX];

        if (last_slash) {
            *last_slash = '\0';
            strncpy(dir, dest_copy, sizeof(dir) - 1);
            dir[sizeof(dir) - 1] = '\0';
            strncpy(fname, last_slash + 1, sizeof(fname) - 1);
            fname[sizeof(fname) - 1] = '\0';
        } else {
            strncpy(dir, ".", sizeof(dir) - 1);
            dir[sizeof(dir) - 1] = '\0';
            strncpy(fname, dest_copy, sizeof(fname) - 1);
            fname[sizeof(fname) - 1] = '\0';
        }

        char dir_arg[PATH_MAX * 2 + 16];
        snprintf(dir_arg, sizeof(dir_arg), "--dir=%s", dir);

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return -1; }

        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            char *argv[] = {"aria2c", "-x", "8", "-s", "8", "-c",
                            dir_arg, "-o", fname, (char *)url, NULL};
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

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }

    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[] = {"curl", "-L", "-s", "--compressed", "-o",
                        (char *)dest, (char *)url, NULL};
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

static char install_root[PATH_MAX] = "/";
static char cache_dir[PATH_MAX * 2] = "";

const char *cfg_root(void) {
    return install_root;
}

void cfg_set_root(const char *root) {
    strncpy(install_root, root, sizeof(install_root) - 1);
    install_root[sizeof(install_root) - 1] = '\0';

    size_t len = strlen(install_root);
    if (len > 1 && install_root[len - 1] == '/') {
        install_root[len - 1] = '\0';
    }

    cache_dir[0] = '\0';
}

const char *cfg_cache_dir(void) {
    if (cache_dir[0] == '\0') {
        snprintf(cache_dir, sizeof(cache_dir), "%s/var/cache/mcx", install_root);
        fs_mkdir_p(cache_dir, 0755);
    }
    return cache_dir;
}

static int allow_hooks = 1;

int hooks_allowed(void) {
    return allow_hooks;
}

void set_allow_hooks(int allowed) {
    allow_hooks = allowed ? 1 : 0;
}

static char repo_url_override[1024] = "";

static char *config_get_string(const char *content, const char *key) {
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

int cfg_load_repo_config(const char *root) {
    char config_path[PATH_MAX];
    snprintf(config_path, sizeof(config_path), "%s/etc/mcx.conf", root);

    char *content = fs_read_file(config_path);
    if (!content) {

        return 0;
    }

    char *url = config_get_string(content, "repo_url");
    free(content);

    if (!url) {
        return 0;
    }

    if (strncmp(url, "https://", 8) != 0) {
        fprintf(stderr, "Error: repo URL must use https://, got: %s\n", url);
        free(url);
        return -1;
    }

    cfg_set_repo_url(url);
    free(url);
    return 0;
}

const char *cfg_repo_url(void) {
    if (repo_url_override[0] != '\0') {
        return repo_url_override;
    }
    return "https://github.com/adrian-pierce/mcxPackages";
}

void cfg_set_repo_url(const char *url) {
    strncpy(repo_url_override, url, sizeof(repo_url_override) - 1);
    repo_url_override[sizeof(repo_url_override) - 1] = '\0';
}

int exec_run(char *const argv[]) {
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

int exec_run_sandboxed(char *const argv[]) {
    if (!argv || !argv[0]) return -1;

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }

    if (pid == 0) {

        setgroups(0, NULL);

        struct passwd *pw = getpwnam("nobody");
        if (pw) {
            setgid(pw->pw_gid);
            setuid(pw->pw_uid);
        } else {
            setgid(65534);
            setuid(65534);
        }

        struct rlimit rl;

        rl.rlim_cur = 128 * 1024 * 1024;
        rl.rlim_max = 128 * 1024 * 1024;
        setrlimit(RLIMIT_AS, &rl);

        rl.rlim_cur = 16 * 1024 * 1024;
        rl.rlim_max = 16 * 1024 * 1024;
        setrlimit(RLIMIT_FSIZE, &rl);

        rl.rlim_cur = 64;
        rl.rlim_max = 64;
        setrlimit(RLIMIT_NOFILE, &rl);

        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &rl);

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

int sha256_file(const char *path, char *out, size_t out_size) {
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

const char *mcx_version(void) {
    return "mcx 1.0.0";
}

void str_free_array(char **arr, int count) {
    if (!arr) return;
    for (int i = 0; i < count; i++) free(arr[i]);
    free(arr);
}

void ui_print(const char *color, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("%s", color);
    vprintf(fmt, ap);
    printf("%s", COLOR_RESET);
    va_end(ap);
    fflush(stdout);
}

void ui_banner(const char *title) {
    printf(COLOR_BOLD "%s" COLOR_RESET "\n", title);
    printf(COLOR_DIM "  ");
    for (int i = 0; title[i]; i++) putchar('-');
    printf(COLOR_DIM "\n\n" COLOR_RESET);
}

void ui_section(const char *title) {
    printf(COLOR_BOLD COLOR_BLUE ":: %s" COLOR_RESET "\n", title);
    printf(COLOR_DIM "  ");
    for (int i = 0; title[i]; i++) putchar('-');
    printf(COLOR_DIM "\n" COLOR_RESET);
}

void ui_success(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf(COLOR_BOLD COLOR_GREEN ":: " COLOR_RESET COLOR_GREEN);
    vprintf(fmt, ap);
    va_end(ap);
    printf(COLOR_RESET "\n");
    fflush(stdout);
}

void ui_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf(COLOR_BOLD COLOR_RED ":: " COLOR_RESET COLOR_RED);
    vprintf(fmt, ap);
    va_end(ap);
    printf(COLOR_RESET "\n");
    fflush(stdout);
}

void ui_warning(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf(COLOR_BOLD COLOR_YELLOW ":: " COLOR_RESET COLOR_YELLOW);
    vprintf(fmt, ap);
    va_end(ap);
    printf(COLOR_RESET "\n");
    fflush(stdout);
}

void ui_info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf(COLOR_BOLD COLOR_CYAN ":: " COLOR_RESET COLOR_CYAN);
    vprintf(fmt, ap);
    va_end(ap);
    printf(COLOR_RESET "\n");
    fflush(stdout);
}

void ui_step(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf(COLOR_BOLD COLOR_BLUE ":: " COLOR_RESET);
    vprintf(fmt, ap);
    va_end(ap);
    printf(COLOR_RESET "\n");
    fflush(stdout);
}

void ui_progress(int current, int total, const char *label) {
    int width = 30;
    int filled = (current * width) / total;
    printf(COLOR_BOLD COLOR_BLUE "\r:: [" COLOR_RESET);
    for (int i = 0; i < width; i++) {
        if (i < filled) printf(COLOR_GREEN "█" COLOR_RESET);
        else printf(COLOR_DIM "░" COLOR_RESET);
    }
    printf(COLOR_BOLD COLOR_BLUE "] " COLOR_RESET);
    printf(COLOR_DIM "%d/%d %s" COLOR_RESET, current, total, label ? label : "");
    fflush(stdout);
}

int ui_confirm(const char *prompt) {
    printf(COLOR_BOLD COLOR_CYAN "%s " COLOR_RESET
           COLOR_BOLD "[" COLOR_RESET COLOR_GREEN "y" COLOR_RESET COLOR_BOLD "/" COLOR_RESET COLOR_RED "N" COLOR_RESET COLOR_BOLD "] " COLOR_RESET, prompt);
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
