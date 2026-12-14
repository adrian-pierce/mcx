#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "package.h"
#include "database.h"
#include "repository.h"
#include "utils.h"
#include "fs.h"
#include "toml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <sys/wait.h>

/* Temporary extraction directory for the current install operation. */
static char *extract_dir = NULL;

/* ------------------------------------------------------------------ */
/* Version comparison (numeric, not strcmp)                           */
/* ------------------------------------------------------------------ */

/* Compare two version strings numerically (e.g. "1.10" > "1.9").
 * Returns -1 if a < b, 0 if equal, 1 if a > b. */
static int pkg_version_compare(const char *a, const char *b)
{
    const char *pa = a;
    const char *pb = b;

    while (*pa || *pb) {
        long na = 0, nb = 0;

        while (*pa && *pa >= '0' && *pa <= '9') {
            na = na * 10 + (*pa - '0');
            pa++;
        }
        while (*pb && *pb >= '0' && *pb <= '9') {
            nb = nb * 10 + (*pb - '0');
            pb++;
        }

        if (na < nb) return -1;
        if (na > nb) return 1;

        /* Skip any non-digit separator ('.', '-', etc.) on both sides. */
        if (*pa && !(*pa >= '0' && *pa <= '9')) pa++;
        if (*pb && !(*pb >= '0' && *pb <= '9')) pb++;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/* Flatten a path under install root into a backup-safe filename.
 * e.g. /tmp/mcx_test/usr/lib/libc.so -> usr_lib_libc.so */
static void pkg_flatten_path(const char *full_path, const char *root,
                             char *out, size_t out_size)
{
    const char *rel = full_path + strlen(root);
    if (*rel == '/') rel++;
    snprintf(out, out_size, "%s", rel);
    for (char *fp = out; *fp; fp++) {
        if (*fp == '/') *fp = '_';
    }
}

/* ------------------------------------------------------------------ */
/* Hook execution                                                     */
/* ------------------------------------------------------------------ */

static int pkg_run_hook(const char *hook_name, const char *script)
{
    if (!script || script[0] == '\0') return 0;

    if (!hooks_allowed()) {
        ui_print(COLOR_YELLOW, "  Skipping hook: %s (use --allow-hooks to enable)\n", hook_name);
        return 0;
    }

    ui_print(COLOR_YELLOW, "  Running hook: %s\n", hook_name);

    char hooks_dir[PATH_MAX];
    snprintf(hooks_dir, sizeof(hooks_dir), "%s/tx/hooks", db_dir());
    if (fs_mkdir_p(hooks_dir, 0755) < 0) {
        fprintf(stderr, "Failed to create hooks directory %s: %s\n",
                hooks_dir, strerror(errno));
        return -1;
    }

    char script_path[PATH_MAX];
    snprintf(script_path, sizeof(script_path), "%s/%s.sh", hooks_dir, hook_name);

    FILE *f = fopen(script_path, "w");
    if (!f) {
        fprintf(stderr, "Failed to write hook script %s: %s\n",
                script_path, strerror(errno));
        return -1;
    }
    fputs(script, f);
    fclose(f);

    if (chmod(script_path, 0755) < 0) {
        fprintf(stderr, "Failed to make hook script executable: %s\n",
                strerror(errno));
    }

    char *argv[] = { "sh", script_path, NULL };
    int ret = exec_run_sandboxed(argv);
    if (ret != 0) {
        fprintf(stderr, "Hook %s exited with status %d\n", hook_name, ret);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Validation                                                         */
/* ------------------------------------------------------------------ */

static int pkg_validate(const char *path)
{
    if (!path) return 0;
    size_t len = strlen(path);
    if (len < 5) return 0;
    return strcmp(path + len - 4, ".mcx") == 0 && fs_file_exists(path);
}

/* ------------------------------------------------------------------ */
/* Metadata parsing                                                   */
/* ------------------------------------------------------------------ */

static int pkg_parse_metadata(const char *extract_dir, pkg_meta_t *meta)
{
    char metadata_path[PATH_MAX];
    snprintf(metadata_path, sizeof(metadata_path), "%s/metadata.toml", extract_dir);

    char *content = fs_read_file(metadata_path);
    if (!content) {
        fprintf(stderr, "Failed to read metadata.toml\n");
        return -1;
    }

    memset(meta, 0, sizeof(*meta));

    meta->name = toml_get_string(content, "name");
    meta->version = toml_get_string(content, "version");
    meta->description = toml_get_string(content, "description");
    meta->license = toml_get_string(content, "license");

    char *release_str = toml_get_string(content, "release");
    if (release_str) {
        meta->release = atoi(release_str);
        free(release_str);
    } else {
        const char *p = content;
        while (*p) {
            while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;
            if (strncmp(p, "release", 7) == 0 && p[7] == ' ') {
                const char *eq = p + 8;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                if (*eq == '=') {
                    eq++;
                    while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                    meta->release = atoi(eq);
                    break;
                }
            }
            while (*p && *p != '\n') p++;
            if (*p == '\n') p++;
        }
    }

    meta->dep_count = toml_get_array(content, "dependencies", &meta->dependencies);
    meta->conflict_count = toml_get_array(content, "conflicts", &meta->conflicts);

    meta->pre_install = toml_get_string(content, "pre-install");
    meta->post_install = toml_get_string(content, "post-install");
    meta->pre_remove = toml_get_string(content, "pre-remove");
    meta->post_remove = toml_get_string(content, "post-remove");

    free(content);
    return 0;
}

static void pkg_free_meta(pkg_meta_t *meta)
{
    free(meta->name);
    free(meta->version);
    free(meta->description);
    free(meta->license);

    if (meta->dependencies) str_free_array(meta->dependencies, meta->dep_count);
    if (meta->conflicts) str_free_array(meta->conflicts, meta->conflict_count);

    free(meta->pre_install);
    free(meta->post_install);
    free(meta->pre_remove);
    free(meta->post_remove);

    memset(meta, 0, sizeof(*meta));
}

/* ------------------------------------------------------------------ */
/* Dependency and conflict checking                                   */
/* ------------------------------------------------------------------ */

static int pkg_check_deps(pkg_meta_t *meta)
{
    for (int i = 0; i < meta->dep_count; i++) {
        if (!db_installed(meta->dependencies[i])) {
            ui_print(COLOR_RED, "Error: dependency not satisfied: %s\n",
                     meta->dependencies[i]);
            return -1;
        }
    }
    return 0;
}

static int pkg_check_conflicts(pkg_meta_t *meta)
{
    for (int i = 0; i < meta->conflict_count; i++) {
        if (db_installed(meta->conflicts[i])) {
            ui_print(COLOR_RED, "Error: conflicting package installed: %s\n",
                     meta->conflicts[i]);
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* File installation with tracking                                    */
/* ------------------------------------------------------------------ */

static int pkg_record_entry(file_entry_t **entries, int *entry_count, int *capacity,
                            const char *dst)
{
    struct stat st;
    if (lstat(dst, &st) < 0) {
        fprintf(stderr, "Failed to stat %s: %s\n", dst, strerror(errno));
        return -1;
    }

    if (*entry_count >= *capacity) {
        *capacity *= 2;
        file_entry_t *new_entries = mem_realloc(*entries, *capacity * sizeof(file_entry_t));
        if (!new_entries) return -1;
        *entries = new_entries;
    }
    (*entries)[*entry_count].path = mem_strdup(dst);
    if (!(*entries)[*entry_count].path) return -1;
    (*entries)[*entry_count].mode = st.st_mode;
    (*entries)[*entry_count].uid = st.st_uid;
    (*entries)[*entry_count].gid = st.st_gid;
    (*entries)[*entry_count].mtime = st.st_mtim.tv_sec;
    (*entries)[*entry_count].mtime_nsec = st.st_mtim.tv_nsec;
    (*entries)[*entry_count].is_symlink = S_ISLNK(st.st_mode) ? 1 : 0;
    (*entry_count)++;
    return 0;
}

static int pkg_install_entry(const char *src, const char *dst,
                             file_entry_t **entries, int *entry_count,
                             int *capacity)
{
    struct stat st;
    if (lstat(src, &st) < 0) {
        fprintf(stderr, "Failed to stat %s: %s\n", src, strerror(errno));
        return -1;
    }

    if (S_ISLNK(st.st_mode)) {
        char link_target[PATH_MAX];
        ssize_t link_len = readlink(src, link_target, sizeof(link_target) - 1);
        if (link_len < 0) {
            fprintf(stderr, "Failed to readlink %s: %s\n", src, strerror(errno));
            return -1;
        }
        link_target[link_len] = '\0';

        if (symlink(link_target, dst) < 0) {
            if (errno == EEXIST) {
                /* Destination exists: remove it first, then create the symlink. */
                if (unlink(dst) < 0) {
                    fprintf(stderr, "Failed to remove existing %s for symlink: %s\n",
                            dst, strerror(errno));
                    return -1;
                }
                if (symlink(link_target, dst) < 0) {
                    fprintf(stderr, "Failed to create symlink %s: %s\n",
                            dst, strerror(errno));
                    return -1;
                }
            } else {
                fprintf(stderr, "Failed to create symlink %s: %s\n",
                        dst, strerror(errno));
                return -1;
            }
        }

        return pkg_record_entry(entries, entry_count, capacity, dst);
    }

    if (S_ISDIR(st.st_mode)) {
        if (fs_mkdir_p(dst, st.st_mode) < 0 && errno != EEXIST) {
            fprintf(stderr, "Failed to create directory %s: %s\n",
                    dst, strerror(errno));
            return -1;
        }

        if (pkg_record_entry(entries, entry_count, capacity, dst) < 0) {
            return -1;
        }

        DIR *dp = opendir(src);
        if (!dp) {
            fprintf(stderr, "Cannot open directory %s: %s\n", src, strerror(errno));
            return -1;
        }

        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

            char sub_src[PATH_MAX];
            char sub_dst[PATH_MAX];
            snprintf(sub_src, sizeof(sub_src), "%s/%s", src, ent->d_name);
            snprintf(sub_dst, sizeof(sub_dst), "%s/%s", dst, ent->d_name);

            if (pkg_install_entry(sub_src, sub_dst, entries, entry_count, capacity) < 0) {
                closedir(dp);
                return -1;
            }
        }
        closedir(dp);
        return 0;
    }

    {
        struct stat dst_st;
        if (lstat(dst, &dst_st) == 0 && S_ISLNK(dst_st.st_mode)) {
            fprintf(stderr, "Refusing to install over symlink %s\n", dst);
            return -1;
        }
    }

    if (fs_copy_file(src, dst) < 0) {
        fprintf(stderr, "Failed to copy %s to %s\n", src, dst);
        return -1;
    }

    return pkg_record_entry(entries, entry_count, capacity, dst);
}

/* ------------------------------------------------------------------ */
/* Archive path validation (traversal defense)                        */
/* ------------------------------------------------------------------ */

static int pkg_is_safe_component(const char *name)
{
    if (!name || name[0] == '\0') return 0;
    if (strcmp(name, ".") == 0) return 1;
    if (strcmp(name, "..") == 0) return 0;
    if (name[0] == '/') return 0;
    for (const char *p = name; *p; p++) {
        if (*p == '/') return 0;
    }
    return 1;
}

static int pkg_is_safe_path(const char *path)
{
    if (!path || path[0] == '\0') return 0;
    if (path[0] == '/') return 0;

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);

    char *save = NULL;
    char *tok = strtok_r(tmp, "/", &save);
    while (tok) {
        if (!pkg_is_safe_component(tok)) return 0;
        tok = strtok_r(NULL, "/", &save);
    }
    return 1;
}

static int pkg_validate_archive(const char *archive_path)
{
    int pipefd[2];
    if (pipe(pipefd) < 0) {
        fprintf(stderr, "Failed to create pipe for archive validation\n");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        char *argv[] = { "tar", "-I", "zstd", "-tf",
                         (char *)archive_path, NULL };
        execvp("tar", argv);
        _exit(127);
    }

    /* Archive safety limits */
    #define MAX_ARCHIVE_MEMBERS 10000
    #define MAX_ARCHIVE_OUTPUT (10 * 1024 * 1024)

    close(pipefd[1]);

    size_t cap = 8192;
    size_t len = 0;
    char *buf = mem_alloc(cap);

    int member_count = 0;

    for (;;) {
        if (len + 1 >= cap) {
            cap *= 2;
            buf = mem_realloc(buf, cap);
        }
        ssize_t n = read(pipefd[0], buf + len, cap - len - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(pipefd[0]);
            return -1;
        }
        if (n == 0) break;
        len += (size_t)n;

        /* Reject archives whose listing is absurdly large (zip bomb) */
        if (len > MAX_ARCHIVE_OUTPUT) {
            free(buf);
            close(pipefd[0]);
            ui_print(COLOR_RED, "Error: archive listing too large (%zu bytes max)\n",
                     MAX_ARCHIVE_OUTPUT);
            return -1;
        }
    }
    close(pipefd[0]);
    buf[len] = '\0';

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        free(buf);
        return -1;
    }

    if (len == 0) {
        free(buf);
        fprintf(stderr, "Failed to list archive contents\n");
        return -1;
    }

    char *p = buf;
    while (*p) {
        char *line_start = p;
        while (*p && *p != '\n') p++;
        if (*p == '\n') { *p = '\0'; p++; }

        if (line_start[0] == '\0') continue;

        member_count++;
        if (member_count > MAX_ARCHIVE_MEMBERS) {
            ui_print(COLOR_RED, "Error: archive has too many members (%d max)\n",
                     MAX_ARCHIVE_MEMBERS);
            free(buf);
            return -1;
        }

        const char *member = line_start;
        while (member[0] == '.' && member[1] == '/') member += 2;

        if (!pkg_is_safe_path(member)) {
            ui_print(COLOR_RED, "Error: unsafe path in archive: %s\n", line_start);
            free(buf);
            return -1;
        }
    }

    free(buf);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Cleanup                                                            */
/* ------------------------------------------------------------------ */

static void pkg_cleanup(void)
{
    if (extract_dir && fs_dir_exists(extract_dir)) {
        fs_remove_directory(extract_dir);
        free(extract_dir);
        extract_dir = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Core install logic                                                 */
/* ------------------------------------------------------------------ */

int pkg_do_install(const char *archive_path)
{
    if (!pkg_validate(archive_path)) {
        ui_print(COLOR_RED, "Invalid or missing .mcx archive: %s\n", archive_path);
        return -1;
    }

    if (pkg_validate_archive(archive_path) < 0) return -1;

    const char *root = cfg_root();

    char tmp_template[] = "/tmp/mcx_install_XXXXXX";
    char *tmp = mkdtemp(tmp_template);
    if (!tmp) { perror("mkdtemp"); return -1; }
    extract_dir = mem_strdup(tmp);

    /* Extract archive. Path validation (pkg_validate_archive) is the real
 * defense against malicious archives; sandboxing tar here breaks as root
 * because mkdtemp creates 0700 root:root and tar (dropped to nobody)
 * cannot chdir into it. */
    char *argv[] = { "tar", "-I", "zstd", "-xf",
                     (char *)archive_path, "-C",
                     (char *)extract_dir, NULL };
    if (exec_run(argv) != 0) {
        ui_print(COLOR_RED, "Failed to extract archive %s\n", archive_path);
        if (mcx_interrupted()) {
            pkg_cleanup();
            return -1;
        }
        pkg_cleanup();
        return -1;
    }

    ui_print(COLOR_CYAN, "Unpacking %s...\n", archive_path);

    pkg_meta_t meta;
    if (pkg_parse_metadata(extract_dir, &meta) < 0) {
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    const char *pkg_name = meta.name;

    ui_print(COLOR_BLUE, "Processing %s\n", pkg_name);

    if (db_installed(pkg_name)) {
        ui_print(COLOR_RED, "Error: package %s is already installed\n", pkg_name);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    if (pkg_check_deps(&meta) < 0) {
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    if (pkg_check_conflicts(&meta) < 0) {
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    char payload_path[PATH_MAX];
    snprintf(payload_path, sizeof(payload_path), "%s/payload", extract_dir);
    if (!fs_dir_exists(payload_path)) {
        fprintf(stderr, "payload directory not found in archive\n");
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    if (pkg_run_hook("pre-install", meta.pre_install) < 0) {
        ui_print(COLOR_RED, "Pre-install hook failed for %s\n", pkg_name);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    db_tx_begin("install", pkg_name);

    file_entry_t *entries = mem_alloc(10 * sizeof(file_entry_t));
    if (!entries) {
        db_tx_rollback();
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }
    int entry_count = 0;
    int capacity = 10;

    DIR *dp = opendir(payload_path);
    if (!dp) {
        fprintf(stderr, "Cannot open payload directory: %s\n", strerror(errno));
        db_tx_rollback();
        free(entries);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    int install_failed = 0;

    struct dirent *pent;
    while ((pent = readdir(dp)) != NULL) {
        if (mcx_interrupted()) {
            ui_print(COLOR_YELLOW, "\nInterrupted during installation.\n");
            install_failed = 1;
            break;
        }
        if (strcmp(pent->d_name, ".") == 0 || strcmp(pent->d_name, "..") == 0) continue;

        char src[PATH_MAX];
        char dst[PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s", payload_path, pent->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", root, pent->d_name);

        struct stat dst_st;
        int dst_exists = (lstat(dst, &dst_st) == 0);

        if (dst_exists) {
            char *owner = db_owner(dst);
            if (owner && strcmp(owner, pkg_name) != 0) {
                ui_print(COLOR_YELLOW, "Conflict: %s is already owned by %s\n", dst, owner);
                printf("  Options: [s]kip, [o]verwrite, [c]ancel: ");
                fflush(stdout);
                char choice[16];
                if (!fgets(choice, sizeof(choice), stdin)) {
                    free(owner);
                    install_failed = 1;
                    break;
                }
                char c = choice[0];
                if (c == 'c' || c == 'C') {
                    ui_print(COLOR_RED, "Installation cancelled.\n");
                    free(owner);
                    install_failed = 1;
                    break;
                } else if (c == 's' || c == 'S') {
                    ui_print(COLOR_YELLOW, "  Skipping %s\n", dst);
                    free(owner);
                    continue;
                } else if (c == 'o' || c == 'O') {
                    ui_print(COLOR_GREEN, "  Overwriting %s\n", dst);
                    char backup_dir[PATH_MAX];
                    db_tx_backup_dir(backup_dir, sizeof(backup_dir), pkg_name);
                    fs_mkdir_p(backup_dir, 0755);
                    char flat[PATH_MAX];
                    pkg_flatten_path(dst, root, flat, sizeof(flat));
                    char backup_path[PATH_MAX];
                    snprintf(backup_path, sizeof(backup_path), "%s/%s", backup_dir, flat);
                    fs_copy_file(dst, backup_path);
                    db_tx_record(dst, backup_path);
                    free(owner);
                } else {
                    ui_print(COLOR_YELLOW, "  Invalid choice, skipping %s\n", dst);
                    free(owner);
                    continue;
                }
            } else if (owner) {
                free(owner);
            }

            char backup_dir[PATH_MAX];
            db_tx_backup_dir(backup_dir, sizeof(backup_dir), pkg_name);
            fs_mkdir_p(backup_dir, 0755);
            char flat[PATH_MAX];
            pkg_flatten_path(dst, root, flat, sizeof(flat));
            char backup_path[PATH_MAX];
            snprintf(backup_path, sizeof(backup_path), "%s/%s", backup_dir, flat);
            fs_copy_file(dst, backup_path);
            db_tx_record(dst, backup_path);
        } else {
            db_tx_record(dst, NULL);
        }

        if (pkg_install_entry(src, dst, &entries, &entry_count, &capacity) < 0) {
            fprintf(stderr, "Failed to install %s\n", dst);
            install_failed = 1;
            break;
        }
    }
    closedir(dp);

    if (!install_failed) {
        /* Build comma-separated dependency list for the database record. */
        char *depends_str = NULL;
        if (meta.dep_count > 0) {
            size_t dlen = 0;
            for (int i = 0; i < meta.dep_count; i++)
                dlen += strlen(meta.dependencies[i]) + 1;
            depends_str = mem_alloc(dlen + 1);
            if (depends_str) {
                depends_str[0] = '\0';
                for (int i = 0; i < meta.dep_count; i++) {
                    if (i > 0) {
                        strcat(depends_str, ",");
                    }
                    strcat(depends_str, meta.dependencies[i]);
                }
            }
        }

        if (db_install_record(pkg_name, meta.version, meta.release,
                              entries, entry_count,
                              meta.pre_install, meta.post_install,
                              meta.pre_remove, meta.post_remove,
                              depends_str) < 0) {
            fprintf(stderr, "Failed to record package in database\n");
            install_failed = 1;
        }
        free(depends_str);
    }

    if (install_failed) {
        db_tx_rollback();
        free(entries);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    free(entries);

    if (pkg_run_hook("post-install", meta.post_install) < 0) {
        ui_print(COLOR_RED, "Post-install hook failed for %s\n", pkg_name);
    }

    db_tx_commit();

    char pkg_name_copy[256];
    snprintf(pkg_name_copy, sizeof(pkg_name_copy), "%s", pkg_name);

    pkg_free_meta(&meta);
    pkg_cleanup();

    ui_print(COLOR_GREEN, "Installing %s...\n", pkg_name_copy);
    ui_print(COLOR_GREEN, "Successfully installed %s\n", pkg_name_copy);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Public install (resolve filename from repository)                  */
/* ------------------------------------------------------------------ */

int mcx_install(const char *name, int noconf)
{
    repo_list_t *list = repo_list();
    int idx = repo_find(name);
    if (idx < 0) {
        ui_print(COLOR_RED, "Error: package '%s' not found in repository\n", name);
        return -1;
    }

    /* Skip everything if already installed: no download, no SHA-256, no prompt. */
    if (db_installed(name)) {
        ui_print(COLOR_GREEN, "Package %s is already installed (%s-%d)\n",
                 name, list->packages[idx].version, list->packages[idx].release);
        return 0;
    }

    repo_pkg_t *pkg = &list->packages[idx];

    char filename[PATH_MAX];
    snprintf(filename, sizeof(filename), "%s-%s-%d.mcx",
             pkg->name, pkg->version, pkg->release);

    const char *cache_dir = cfg_cache_dir();

    char cached_path[PATH_MAX];
    snprintf(cached_path, sizeof(cached_path), "%s/%s", cache_dir, filename);

    const char *archive_path = NULL;

    if (pkg_validate(cached_path)) {
        archive_path = cached_path;
    } else if (pkg_validate(filename)) {
        archive_path = filename;
    } else {
        char repo_packages_path[PATH_MAX];
        snprintf(repo_packages_path, sizeof(repo_packages_path),
                 "packages/%s", filename);

        if (pkg_validate(repo_packages_path)) {
            archive_path = repo_packages_path;
            ui_print(COLOR_GREEN,
                "Found package in local packages/ folder: %s\n",
                repo_packages_path);
        } else {
            ui_print(COLOR_BLUE, "Downloading %s...\n", pkg->name);

            char url[PATH_MAX * 2];
            snprintf(url, sizeof(url), "%s/packages/%s",
                     repo_url(), filename);

            /* Download in a sandbox to limit blast radius from malicious repos. */
            char *argv[] = { "curl", "-L", "-s", "-o",
                             (char *)cached_path, (char *)url, NULL };
            if (exec_run_sandboxed(argv) != 0) {
                ui_print(COLOR_RED, "Error: failed to download %s\n", filename);
                return -1;
            }

            archive_path = cached_path;
        }
    }

    if (pkg->sha256 && pkg->sha256[0] && archive_path) {
        char actual_hash[65];
        if (sha256_file(archive_path, actual_hash, sizeof(actual_hash)) == 0) {
            if (strcmp(actual_hash, pkg->sha256) != 0) {
                ui_print(COLOR_RED, "Error: SHA-256 mismatch for %s\n", filename);
                ui_print(COLOR_RED, "  Expected: %s\n", pkg->sha256);
                ui_print(COLOR_RED, "  Got:      %s\n", actual_hash);
                if (archive_path == cached_path) unlink(cached_path);
                return -1;
            }
            ui_print(COLOR_GREEN, "  SHA-256 verified\n");
        } else {
            /* SHA-256 verification is mandatory when the repository provides
             * a hash. If we cannot verify (sha256sum missing, command failed),
             * refuse to install rather than risk installing unverified code. */
            ui_print(COLOR_RED, "Error: SHA-256 verification unavailable for %s\n", filename);
            if (archive_path == cached_path) unlink(cached_path);
            return -1;
        }
    }

    if (!noconf && !ui_confirm(name)) {
        ui_print(COLOR_YELLOW, "Installation cancelled by user.\n");
        return -1;
    }

    return pkg_do_install(archive_path);
}

/* ------------------------------------------------------------------ */
/* Removal with hooks, transaction, and modification checks           */
/* ------------------------------------------------------------------ */

int mcx_remove(const char *name, int noconf)
{
    if (!db_installed(name)) {
        ui_print(COLOR_RED, "Error: package %s is not installed\n", name);
        return -1;
    }

    if (!noconf && !ui_confirm(name)) {
        ui_print(COLOR_YELLOW, "Removal cancelled by user.\n");
        return -1;
    }

    /* Reverse-dependency check: refuse to remove if another installed
     * package depends on this one. */
    char *dependents = db_get_dependents(name);
    if (dependents) {
        ui_print(COLOR_RED, "Error: cannot remove %s; required by installed package(s): %s\n",
                 name, dependents);
        free(dependents);
        return -1;
    }

    char pkg_path[PATH_MAX];
    snprintf(pkg_path, sizeof(pkg_path), "%s/installed/%s", db_dir(), name);

    char *content = fs_read_file(pkg_path);
    char *pre_remove_script = NULL;
    char *post_remove_script = NULL;

    if (content) {
        pre_remove_script = toml_get_string(content, "pre-remove");
        post_remove_script = toml_get_string(content, "post-remove");
        free(content);
    }

    if (pkg_run_hook("pre-remove", pre_remove_script) < 0) {
        free(pre_remove_script);
        free(post_remove_script);
        return -1;
    }

    int count = 0;
    file_entry_t *entries = db_file_entries(name, &count);
    int remove_interrupted = 0;

    db_tx_begin("remove", name);

    if (entries) {
        for (int i = 0; i < count; i++) {
            const char *full_path = entries[i].path;
            if (fs_file_exists(full_path)) {
                char backup_dir[PATH_MAX];
                db_tx_backup_dir(backup_dir, sizeof(backup_dir), name);
                fs_mkdir_p(backup_dir, 0755);
                char flat[PATH_MAX];
                pkg_flatten_path(full_path, cfg_root(), flat, sizeof(flat));
                char backup_path[PATH_MAX];
                snprintf(backup_path, sizeof(backup_path), "%s/%s", backup_dir, flat);
                fs_copy_file(full_path, backup_path);
                db_tx_record(full_path, backup_path);
            } else {
                db_tx_record(full_path, NULL);
            }
        }
    }

    ui_print(COLOR_YELLOW, "Removing %s...\n", name);

    if (entries) {
        for (int i = count - 1; i >= 0; i--) {
            if (mcx_interrupted()) {
                ui_print(COLOR_YELLOW, "\nInterrupted during removal.\n");
                remove_interrupted = 1;
                break;
            }
            const char *full_path = entries[i].path;

            struct stat st;
            if (lstat(full_path, &st) == 0) {
                /* Only check mtime/ownership/mode for non-directories.
                 * Directories have their mtime updated when children are
                 * removed, so they'd always appear "modified". */
                if (!S_ISDIR(st.st_mode) && !entries[i].is_symlink) {
                    if (st.st_mtim.tv_sec != entries[i].mtime ||
                        st.st_mtim.tv_nsec != entries[i].mtime_nsec) {
                        ui_print(COLOR_YELLOW,
                            "Warning: %s was modified, skipping removal\n", full_path);
                        continue;
                    }
                    if (st.st_uid != entries[i].uid || st.st_gid != entries[i].gid) {
                        ui_print(COLOR_YELLOW,
                            "Warning: %s ownership changed, skipping removal\n", full_path);
                        continue;
                    }
                    if ((st.st_mode & 07777) != (entries[i].mode & 07777)) {
                        ui_print(COLOR_YELLOW,
                            "Warning: %s permissions changed, skipping removal\n", full_path);
                        continue;
                    }
                }
            }

            if (entries[i].is_symlink) {
                if (unlink(full_path) < 0 && errno != ENOENT) {
                    fprintf(stderr, "Failed to remove symlink %s: %s\n",
                            full_path, strerror(errno));
                }
            } else if (S_ISDIR(entries[i].mode)) {
                if (rmdir(full_path) < 0 && errno != ENOTEMPTY && errno != ENOENT) {
                    fprintf(stderr, "Failed to remove directory %s: %s\n",
                            full_path, strerror(errno));
                }
            } else {
                if (unlink(full_path) < 0 && errno != ENOENT) {
                    fprintf(stderr, "Failed to remove %s: %s\n",
                            full_path, strerror(errno));
                }
            }
        }
        free(entries);
    }

    if (post_remove_script && post_remove_script[0]) {
        if (pkg_run_hook("post-remove", post_remove_script) < 0) {
            ui_print(COLOR_RED, "Post-remove hook failed for %s\n", name);
        }
    }

    free(pre_remove_script);
    free(post_remove_script);

    if (remove_interrupted) {
        db_tx_rollback();
        ui_print(COLOR_YELLOW, "Removal interrupted; transaction rolled back.\n");
        return -1;
    }

    db_remove_record(name);
    db_tx_commit();

    ui_print(COLOR_GREEN, "Removed %s\n", name);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Query                                                              */
/* ------------------------------------------------------------------ */

int mcx_query(const char *name)
{
    if (!db_installed(name)) {
        ui_print(COLOR_RED, "Error: package %s is not installed\n", name);
        return -1;
    }

    char pkg_path[PATH_MAX];
    snprintf(pkg_path, sizeof(pkg_path), "%s/installed/%s", db_dir(), name);

    char *content = fs_read_file(pkg_path);
    if (!content) {
        ui_print(COLOR_RED, "Failed to read package record for %s\n", name);
        return -1;
    }

    printf("%s", content);
    free(content);
    return 0;
}

/* ------------------------------------------------------------------ */
/* List files                                                         */
/* ------------------------------------------------------------------ */

int mcx_files(const char *name)
{
    if (!db_installed(name)) {
        ui_print(COLOR_RED, "Error: package %s is not installed\n", name);
        return -1;
    }

    int count = 0;
    char **files = db_files(name, &count);

    for (int i = 0; i < count; i++) {
        printf("%s\n", files[i]);
    }

    str_free_array(files, count);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Query owner                                                        */
/* ------------------------------------------------------------------ */

int mcx_owns(const char *path)
{
    char *owner = db_owner(path);
    if (!owner) {
        printf("No package owns %s\n", path);
        return -1;
    }

    printf("%s is owned by %s\n", path, owner);
    free(owner);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Search                                                             */
/* ------------------------------------------------------------------ */

int mcx_search(const char *name)
{
    repo_list_t *list = repo_list();
    int idx = repo_find(name);
    if (idx < 0) {
        ui_print(COLOR_RED, "Package '%s' not found in repository\n", name);
        return -1;
    }

    repo_pkg_t *pkg = &list->packages[idx];
    printf("Repository package: %s\n", pkg->name);
    printf("  Version: %s\n", pkg->version);
    printf("  Release: %d\n", pkg->release);
    printf("  File: %s-%s-%d.mcx\n", pkg->name, pkg->version, pkg->release);
    printf("  URL: %s/packages/%s-%s-%d.mcx\n",
           repo_url(), pkg->name, pkg->version, pkg->release);
    if (pkg->sha256 && pkg->sha256[0]) {
        printf("  SHA-256: %s\n", pkg->sha256);
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Update all installed packages                                      */
/* ------------------------------------------------------------------ */

int mcx_update(void)
{
    ui_print(COLOR_BLUE, "Updating repository...\n");
    if (!repo_init(NULL)) {
        ui_print(COLOR_YELLOW, "Warning: failed to refresh repository configuration\n");
    }

    int count = 0;
    char **installed = db_list(&count);

    if (count == 0) {
        printf("No installed packages to update.\n");
        str_free_array(installed, count);
        return 0;
    }

    printf("Checking %d installed package(s) for updates...\n", count);

    repo_list_t *repo = repo_list();

    for (int i = 0; i < count; i++) {
        const char *name = installed[i];

        char cur_version[64] = "";
        int cur_release = 0;
        if (!db_version(name, cur_version, sizeof(cur_version), &cur_release)) {
            ui_print(COLOR_YELLOW, "Warning: could not read version for %s, skipping\n", name);
            continue;
        }

        int idx = repo_find(name);
        if (idx < 0) {
            ui_print(COLOR_YELLOW, "  %s: not in repository anymore, skipping\n", name);
            continue;
        }

        repo_pkg_t *rpkg = &repo->packages[idx];

        if (pkg_version_compare(cur_version, rpkg->version) == 0 &&
            cur_release == rpkg->release) {
            ui_print(COLOR_GREEN, "  %s: already up to date (%s-%d)\n",
                     name, rpkg->version, rpkg->release);
            continue;
        }

        ui_print(COLOR_BLUE,
            "  %s: updating %s-%d -> %s-%d\n",
            name, cur_version, cur_release, rpkg->version, rpkg->release);

        /* Save old package record BEFORE removing, so we can restore
         * if the install fails. */
        char pkg_path[PATH_MAX];
        snprintf(pkg_path, sizeof(pkg_path), "%s/installed/%s", db_dir(), name);
        char *old_record = fs_read_file(pkg_path);

        char files_path[PATH_MAX];
        snprintf(files_path, sizeof(files_path), "%s/files/%s", db_dir(), name);
        char *old_files = fs_read_file(files_path);

        /* Save the remove transaction journal so we can restore it if
         * the install fails (mcx_install's db_tx_begin truncates it). */
        char journal_path[PATH_MAX];
        snprintf(journal_path, sizeof(journal_path), "%s/tx/journal", db_dir());
        char *old_journal = fs_read_file(journal_path);

        if (mcx_remove(name, 0) != 0) {
            ui_print(COLOR_YELLOW, "Warning: failed to remove %s, skipping update\n", name);
            free(old_record);
            free(old_files);
            free(old_journal);
            continue;
        }

        if (mcx_install(name, 0) != 0) {
            ui_print(COLOR_RED, "Warning: failed to install updated %s\n", name);
            /* Restore the remove journal and force-rollback to recover files. */
            if (old_journal) {
                fs_write_file(journal_path, old_journal);
                free(old_journal);
            }
            db_tx_rollback_force();

            if (old_record) {
                fs_write_file(pkg_path, old_record);
                free(old_record);
            }
            if (old_files) {
                fs_write_file(files_path, old_files);
                free(old_files);
            }

            ui_print(COLOR_YELLOW, "Attempted recovery of %s after failed update\n", name);
            continue;
        }

        free(old_record);
        free(old_files);
        free(old_journal);
    }

    str_free_array(installed, count);

    mcx_clean();

    ui_print(COLOR_GREEN, "Update complete.\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Rollback                                                           */
/* ------------------------------------------------------------------ */

int mcx_rollback(void)
{
    return db_tx_rollback();
}

/* ------------------------------------------------------------------ */
/* Clean package cache                                                */
/* ------------------------------------------------------------------ */

int mcx_clean(void)
{
    const char *cache_dir = cfg_cache_dir();

    DIR *dp = opendir(cache_dir);
    if (!dp) return 0;

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", cache_dir, entry->d_name);

        struct stat st;
        if (lstat(full, &st) < 0) continue;

        if (S_ISDIR(st.st_mode)) {
            fs_remove_directory(full);
        } else {
            unlink(full);
        }
    }
    closedir(dp);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Build a .mcx package from a shell script (mcx build)               */
/* ------------------------------------------------------------------ */

#define BWRAP_MAX_ARGS 256

/* Append to bwrap_argv, bailing out cleanly if we run out of room.
 * Reserves the last slot for the terminating NULL, so bi never reaches
 * BWRAP_MAX_ARGS. The bounds check runs BEFORE each write. */
#define BWRAP_APPEND(arg) do {                                   \
    if (bi >= BWRAP_MAX_ARGS - 1) {                              \
        fprintf(stderr, "Error: bwrap argument list too long.\n"); \
        goto build_cleanup;                                      \
    }                                                            \
    bwrap_argv[bi++] = (char *)(arg);                            \
} while (0)

/* Search PATH for an executable named "bwrap". access("bwrap", X_OK) does
 * NOT search PATH, so we do it manually — avoids running bwrap --version
 * (which prints to stdout on every build). */
static int bwrap_available(void)
{
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";

    char *path_copy = strdup(path);
    if (!path_copy) return 0;

    char *saveptr = NULL;
    char *dir = strtok_r(path_copy, ":", &saveptr);
    int found = 0;
    while (dir) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/bwrap", dir);
        if (access(full, X_OK) == 0) {
            found = 1;
            break;
        }
        dir = strtok_r(NULL, ":", &saveptr);
    }

    free(path_copy);
    return found;
}

/* Parse a bare (unquoted) TOML value: "key = value" on its own line.
 * Leading whitespace is allowed before the key. Trailing whitespace on the
 * value is trimmed. Returns a malloc'd string, or NULL if not found. */
static char *toml_parse_bare_value(const char *toml, const char *key)
{
    size_t keylen = strlen(key);
    const char *p = toml;

    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;
        if (strncmp(p, key, keylen) == 0 && p[keylen] == ' ') {
            const char *eq = p + keylen + 1;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                /* Find the end of the value (end of line or end of string). */
                const char *end = eq;
                while (*end && *end != '\n') end++;
                size_t vlen = (size_t)(end - eq);
                char *val = mem_alloc(vlen + 1);
                if (val) {
                    memcpy(val, eq, vlen);
                    val[vlen] = '\0';
                    /* Trim trailing whitespace. */
                    while (vlen > 0 &&
                           (val[vlen - 1] == ' ' || val[vlen - 1] == '\t' ||
                            val[vlen - 1] == '\n' || val[vlen - 1] == '\r'))
                        val[--vlen] = '\0';
                }
                return val;
            }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return NULL;
}

int mcx_build(const char *script_path, int keep_workdir, int no_sandbox,
              int add_to_repo, const char *work_dir_override, int noconf)
{
    /* 1. Resolve script to an absolute path. */
    char script_abs[PATH_MAX];
    if (realpath(script_path, script_abs) == NULL) {
        fprintf(stderr, "Error: cannot resolve script path '%s': %s\n",
                script_path, strerror(errno));
        return -1;
    }

    const char *script_basename = strrchr(script_abs, '/');
    script_basename = script_basename ? script_basename + 1 : script_abs;

    /* Refuse directories — realpath succeeds for them but fs_copy_file fails
     * with EISDIR, giving a confusing "cannot copy script" error. */
    if (fs_dir_exists(script_abs)) {
        fprintf(stderr, "Error: '%s' is a directory, not a script file.\n",
                script_path);
        return -1;
    }

    /* Directory containing the .sh file — where the .mcx will be written. */
    char script_dir[PATH_MAX];
    strncpy(script_dir, script_abs, sizeof(script_dir) - 1);
    script_dir[sizeof(script_dir) - 1] = '\0';
    char *last_slash = strrchr(script_dir, '/');
    if (last_slash) *last_slash = '\0';

    /* 2. Check bwrap availability (unless --no-sandbox). */
    if (!no_sandbox) {
        if (!bwrap_available()) {
            fprintf(stderr,
                    "Error: bwrap (bubblewrap) is required for mcx build.\n");
            fprintf(stderr,
                    "  Install it (e.g. 'apt install bubblewrap') or pass --no-sandbox.\n");
            fprintf(stderr,
                    "  --unshare-user may require: sysctl kernel.unprivileged_userns_clone=1\n");
            return -1;
        }
    }

    /* 3. Determine the work directory base. */
    char work_base[PATH_MAX * 2];
    if (work_dir_override) {
        strncpy(work_base, work_dir_override, sizeof(work_base) - 1);
        work_base[sizeof(work_base) - 1] = '\0';
    } else {
        const char *cache_dir = cfg_cache_dir();
        snprintf(work_base, sizeof(work_base), "%s/build", cache_dir);
    }

    if (fs_mkdir_p(work_base, 0755) < 0) {
        fprintf(stderr, "Error: cannot create work directory '%s': %s\n",
                work_base, strerror(errno));
        fprintf(stderr, "  Try --work-dir=<writable-directory>\n");
        return -1;
    }

    if (access(work_base, W_OK) != 0) {
        fprintf(stderr, "Error: work directory '%s' is not writable\n", work_base);
        fprintf(stderr, "  Try --work-dir=<writable-directory>\n");
        return -1;
    }

    /* Resolve to an absolute path. bwrap rejects relative --bind paths,
     * and the work base feeds --bind for SRCDIR/PKGDIR. */
    char work_base_abs[PATH_MAX * 2];
    if (realpath(work_base, work_base_abs) == NULL) {
        fprintf(stderr, "Error: cannot resolve work directory '%s': %s\n",
                work_base, strerror(errno));
        fprintf(stderr, "  Try --work-dir=<absolute-writable-directory>\n");
        return -1;
    }
    strncpy(work_base, work_base_abs, sizeof(work_base) - 1);
    work_base[sizeof(work_base) - 1] = '\0';

    /* 4. Create mkdtemp work directories under work_base. */
    char srcdir_template[PATH_MAX * 2];
    snprintf(srcdir_template, sizeof(srcdir_template),
             "%s/mcx_build_src_XXXXXX", work_base);
    char *srcdir = mkdtemp(srcdir_template);
    if (!srcdir) {
        fprintf(stderr, "Error: mkdtemp failed: %s\n", strerror(errno));
        return -1;
    }

    char pkgdir_template[PATH_MAX * 2];
    snprintf(pkgdir_template, sizeof(pkgdir_template),
             "%s/mcx_build_pkg_XXXXXX", work_base);
    char *pkgdir = mkdtemp(pkgdir_template);
    if (!pkgdir) {
        fprintf(stderr, "Error: mkdtemp failed: %s\n", strerror(errno));
        if (!keep_workdir) fs_remove_directory(srcdir);
        return -1;
    }

    int ret = -1; /* assume failure until we succeed */

    /* 5. Copy the script into SRCDIR so bwrap can see it at /src/<basename>. */
    char src_script_path[PATH_MAX];
    snprintf(src_script_path, sizeof(src_script_path), "%s/%s", srcdir, script_basename);
    if (fs_copy_file(script_abs, src_script_path) < 0) {
        fprintf(stderr, "Error: cannot copy script to work directory: %s\n",
                strerror(errno));
        goto build_cleanup;
    }

    /* 6. Run the script inside bwrap (or directly with --no-sandbox). */
    if (no_sandbox) {
        /* Run on the host with SRCDIR/PKGDIR in the environment.
         * chdir to $SRCDIR so the script's relative paths resolve there,
         * matching the sandbox path's --chdir /src. */
        setenv("SRCDIR", srcdir, 1);
        setenv("PKGDIR", pkgdir, 1);

        char orig_dir[PATH_MAX];
        if (getcwd(orig_dir, sizeof(orig_dir)) == NULL) {
            fprintf(stderr, "Error: getcwd failed: %s\n", strerror(errno));
            goto build_cleanup;
        }
        if (chdir(srcdir) < 0) {
            fprintf(stderr, "Error: cannot chdir to %s: %s\n",
                    srcdir, strerror(errno));
            goto build_cleanup;
        }

        /* Execute the script with /bin/sh and separate argv elements.
         * No sh -c, so spaces in the filename are fine. /bin/sh <file>
         * ignores the shebang line, so scripts must be POSIX sh
         * (see mcxBuilder.txt section 4). We run the copy from $SRCDIR
         * so the script behaves identically inside and outside the sandbox.
         * When -y is passed, forward --noconfirm to the script. */
        char *sh_argv[4];
        int sh_argc = 0;
        sh_argv[sh_argc++] = "/bin/sh";
        sh_argv[sh_argc++] = src_script_path;
        if (noconf) {
            sh_argv[sh_argc++] = "--noconfirm";
        }
        sh_argv[sh_argc++] = NULL;
        if (exec_run(sh_argv) != 0) {
            fprintf(stderr, "Error: build script failed (non-zero exit).\n");
            chdir(orig_dir);
            goto build_cleanup;
        }
        chdir(orig_dir);
    } else {
        /* Run inside the bwrap sandbox. */
        char *bwrap_argv[BWRAP_MAX_ARGS];
        int bi = 0;

        bwrap_argv[bi++] = "bwrap";

        /* Read-only system binds (only include paths that exist on the host). */
        const char *ro_binds[][2] = {
            { "/usr", "/usr" },
            { "/lib", "/lib" },
            { "/lib64", "/lib64" },
            { "/bin", "/bin" },
            { "/sbin", "/sbin" },
            { "/etc/alternatives", "/etc/alternatives" },
            { "/etc/ld.so.cache", "/etc/ld.so.cache" },
            { "/etc/ld.so.conf", "/etc/ld.so.conf" },
            { "/etc/ld.so.conf.d", "/etc/ld.so.conf.d" },
            { "/etc/ssl", "/etc/ssl" },
            { "/etc/resolv.conf", "/etc/resolv.conf" },
            { "/etc/hosts", "/etc/hosts" },
            { "/etc/passwd", "/etc/passwd" },
            { "/etc/group", "/etc/group" },
            { "/etc/nsswitch.conf", "/etc/nsswitch.conf" },
            { "/etc/localtime", "/etc/localtime" },
        };
        for (size_t i = 0; i < sizeof(ro_binds) / sizeof(ro_binds[0]); i++) {
            /* Skip bind sources that don't exist on this host. */
            if (access(ro_binds[i][0], F_OK) != 0) continue;
            BWRAP_APPEND("--ro-bind");
            BWRAP_APPEND((char *)ro_binds[i][0]);
            BWRAP_APPEND((char *)ro_binds[i][1]);
        }

        /* Writable binds: SRCDIR -> /src, PKGDIR -> /pkg. */
        BWRAP_APPEND("--bind");
        BWRAP_APPEND(srcdir);
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--bind");
        BWRAP_APPEND(pkgdir);
        BWRAP_APPEND("/pkg");

        /* Devices and filesystems. */
        BWRAP_APPEND("--dev");
        BWRAP_APPEND("/dev");
        BWRAP_APPEND("--proc");
        BWRAP_APPEND("/proc");
        BWRAP_APPEND("--tmpfs");
        BWRAP_APPEND("/tmp");

        /* Namespace isolation and working directory.
         * --die-with-parent: Ctrl-C on mcx build kills the sandbox
         * instead of leaving it running until the script exits. */
        BWRAP_APPEND("--die-with-parent");
        BWRAP_APPEND("--chdir");
        BWRAP_APPEND("/src");
        /* --uid 0 --gid 0: root-inside, unprivileged-outside (matches Flatpak).
         * Without these, file ownership inside the sandbox can be surprising. */
        BWRAP_APPEND("--uid");
        BWRAP_APPEND("0");
        BWRAP_APPEND("--gid");
        BWRAP_APPEND("0");
        BWRAP_APPEND("--unshare-user");
        BWRAP_APPEND("--unshare-pid");
        BWRAP_APPEND("--unshare-ipc");
        BWRAP_APPEND("--unshare-uts");
        BWRAP_APPEND("--share-net");

        /* Environment variables visible inside the sandbox. */
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("HOME");
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("SRCDIR");
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("PKGDIR");
        BWRAP_APPEND("/pkg");

        /* The build script to execute.
         * Separate argv elements (no sh -c): spaces in the filename are fine.
         * /bin/sh <file> ignores the shebang line, so scripts must be POSIX sh
         * (see mcxBuilder.txt section 4).
         * When -y is passed, forward --noconfirm to the script. */
        char sandbox_script_path[PATH_MAX];
        snprintf(sandbox_script_path, sizeof(sandbox_script_path), "/src/%s", script_basename);
        BWRAP_APPEND("/bin/sh");
        BWRAP_APPEND(sandbox_script_path);
        if (noconf) {
            BWRAP_APPEND("--noconfirm");
        }
        BWRAP_APPEND(NULL);

        int rc = exec_run(bwrap_argv);
        if (rc != 0) {
            fprintf(stderr,
                    "Error: build script failed inside sandbox (exit %d).\n", rc);
            fprintf(stderr,
                    "  If this is a user namespace error, try:\n");
            fprintf(stderr,
                    "    sysctl kernel.unprivileged_userns_clone=1\n");
            fprintf(stderr,
                    "  Or pass --no-sandbox to build without sandboxing.\n");
            goto build_cleanup;
        }
    }

    /* 7. Validate that $PKGDIR/metadata.toml exists with name, version, release. */
    char metadata_path[PATH_MAX];
    snprintf(metadata_path, sizeof(metadata_path), "%s/metadata.toml", pkgdir);

    if (!fs_file_exists(metadata_path)) {
        fprintf(stderr, "Error: build script did not create %s/metadata.toml\n",
                pkgdir);
        goto build_cleanup;
    }

    char *metadata = fs_read_file(metadata_path);
    if (!metadata) {
        fprintf(stderr, "Error: cannot read %s\n", metadata_path);
        goto build_cleanup;
    }

    char *pkg_name = toml_get_string(metadata, "name");
    char *pkg_version = toml_get_string(metadata, "version");
    char *release_str = toml_get_string(metadata, "release");

    /* release and version may be unquoted in TOML; fall back to manual parse. */
    if (!release_str)
        release_str = toml_parse_bare_value(metadata, "release");
    if (!pkg_version)
        pkg_version = toml_parse_bare_value(metadata, "version");

    if (!pkg_name || !pkg_name[0] || !pkg_version || !pkg_version[0] ||
        !release_str || !release_str[0]) {
        fprintf(stderr,
                "Error: metadata.toml must contain name, version, and release.\n");
        free(pkg_name);
        free(pkg_version);
        free(release_str);
        free(metadata);
        goto build_cleanup;
    }

    int release = atoi(release_str);
    /* Validate release is a non-negative integer. */
    for (const char *r = release_str; *r; r++) {
        if (*r < '0' || *r > '9') {
            fprintf(stderr,
                    "Error: release must be a non-negative integer, got '%s'\n",
                    release_str);
            free(pkg_name);
            free(pkg_version);
            free(release_str);
            free(metadata);
            goto build_cleanup;
        }
    }
    free(release_str);
    free(metadata);

    /* 8. Create payload/ and move everything except metadata.toml into it. */
    char payload_dir[PATH_MAX];
    snprintf(payload_dir, sizeof(payload_dir), "%s/payload", pkgdir);
    if (fs_mkdir_p(payload_dir, 0755) < 0) {
        fprintf(stderr, "Error: cannot create payload directory: %s\n",
                strerror(errno));
        free(pkg_name);
        free(pkg_version);
        goto build_cleanup;
    }

    DIR *dp = opendir(pkgdir);
    if (dp) {
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 ||
                strcmp(ent->d_name, "..") == 0 ||
                strcmp(ent->d_name, "metadata.toml") == 0 ||
                strcmp(ent->d_name, "payload") == 0)
                continue;

            char src_path[PATH_MAX];
            char dst_path[PATH_MAX];
            snprintf(src_path, sizeof(src_path), "%s/%s", pkgdir, ent->d_name);
            snprintf(dst_path, sizeof(dst_path), "%s/%s", payload_dir, ent->d_name);

            if (rename(src_path, dst_path) < 0) {
                fprintf(stderr, "Warning: cannot move %s into payload/: %s\n",
                        ent->d_name, strerror(errno));
            }
        }
        closedir(dp);
    }

    /* 9. Package: tar --zstd --owner=root --group=root --mtime=@0
     *    -cf out.mcx metadata.toml payload/   (run from $PKGDIR). */
    char build_cwd[PATH_MAX];
    if (!getcwd(build_cwd, sizeof(build_cwd))) {
        fprintf(stderr, "Error: getcwd failed: %s\n", strerror(errno));
        free(pkg_name);
        free(pkg_version);
        goto build_cleanup;
    }

    if (chdir(pkgdir) < 0) {
        fprintf(stderr, "Error: cannot chdir to %s: %s\n", pkgdir, strerror(errno));
        free(pkg_name);
        free(pkg_version);
        goto build_cleanup;
    }

    char *tar_argv[] = {
        "tar", "--zstd",
        "--owner=root", "--group=root",
        "--mtime=@0",
        "-cf", "out.mcx",
        "metadata.toml", "payload/",
        NULL
    };

    if (exec_run(tar_argv) != 0) {
        fprintf(stderr, "Error: tar failed to create package.\n");
        chdir(build_cwd);
        free(pkg_name);
        free(pkg_version);
        goto build_cleanup;
    }

    chdir(build_cwd);

    /* 10. Write the .mcx next to the .sh file. */
    char output_path[PATH_MAX * 2];
    snprintf(output_path, sizeof(output_path), "%s/%s-%s-%d.mcx",
             script_dir, pkg_name, pkg_version, release);

    char built_path[PATH_MAX];
    snprintf(built_path, sizeof(built_path), "%s/out.mcx", pkgdir);

    /* Only remove a pre-existing .mcx if it wasn't there before this build,
     * so we don't delete a valid package from a previous run on copy failure. */
    int output_existed = fs_file_exists(output_path);
    if (fs_copy_file(built_path, output_path) < 0) {
        fprintf(stderr, "Error: cannot write output package: %s\n",
                strerror(errno));
        if (!output_existed)
            unlink(output_path);
        free(pkg_name);
        free(pkg_version);
        goto build_cleanup;
    }

    /* 11. Print sha256. */
    char hash[65];
    if (sha256_file(output_path, hash, sizeof(hash)) == 0) {
        ui_print(COLOR_GREEN, "Successfully built %s\n", output_path);
        ui_print(COLOR_CYAN, "  sha256: %s\n", hash);
    } else {
        ui_print(COLOR_GREEN, "Successfully built %s\n", output_path);
    }

    /* 12. --add-to-repo: append to repository.toml and copy to packages/. */
    if (add_to_repo) {
        char repo_path[PATH_MAX * 2];
        snprintf(repo_path, sizeof(repo_path), "%s/repository.toml", script_dir);

        char *repo_content = fs_read_file(repo_path);

        /* Skip if [[pkg_name]] already exists — avoids dead duplicate entries
         * on rebuild (repo_find returns the first match). */
        int repo_has_entry = 0;
        if (repo_content) {
            char entry_marker[256];
            snprintf(entry_marker, sizeof(entry_marker), "[[%s]]", pkg_name);
            if (strstr(repo_content, entry_marker) != NULL)
                repo_has_entry = 1;
        }

        if (repo_has_entry) {
            ui_print(COLOR_YELLOW,
                     "  Warning: [[%s]] already in repository.toml; skipping\n",
                     pkg_name);
        } else {
            FILE *repo_fp = fopen(repo_path, "a");
            if (!repo_fp) {
                fprintf(stderr, "Warning: cannot append to %s: %s\n",
                        repo_path, strerror(errno));
            } else {
                if (repo_content) {
                    size_t rlen = strlen(repo_content);
                    if (rlen > 0 && repo_content[rlen - 1] != '\n') {
                        fputc('\n', repo_fp);
                    }
                }
                free(repo_content);
                repo_content = NULL;

                fprintf(repo_fp, "\n[[%s]]\n", pkg_name);
                fprintf(repo_fp, "version = \"%s\"\n", pkg_version);
                fprintf(repo_fp, "release = %d\n", release);
                fprintf(repo_fp, "sha256 = \"%s\"\n", hash);
                fclose(repo_fp);
            }
        }
        if (repo_content) free(repo_content);

        /* Copy .mcx into packages/. */
        char packages_dir[PATH_MAX * 2];
        snprintf(packages_dir, sizeof(packages_dir), "%s/packages", script_dir);
        fs_mkdir_p(packages_dir, 0755);

        char pkg_dest[PATH_MAX * 2];
        snprintf(pkg_dest, sizeof(pkg_dest), "%s/%s-%s-%d.mcx",
                 packages_dir, pkg_name, pkg_version, release);

        if (fs_copy_file(output_path, pkg_dest) < 0) {
            fprintf(stderr, "Warning: cannot copy package to packages/: %s\n",
                    strerror(errno));
        } else if (!repo_has_entry) {
            ui_print(COLOR_GREEN, "  Added to repository.toml and packages/\n");
        } else {
            ui_print(COLOR_GREEN, "  Copied to packages/\n");
        }
    }

    free(pkg_name);
    free(pkg_version);
    ret = 0;

build_cleanup:
    /* Clear SRCDIR/PKGDIR so they don't leak into the caller's environment
     * on either success or failure (no-sandbox path set them via setenv). */
    unsetenv("SRCDIR");
    unsetenv("PKGDIR");

    if (!keep_workdir) {
        fs_remove_directory(srcdir);
        fs_remove_directory(pkgdir);
    } else {
        ui_print(COLOR_YELLOW, "Keeping work directories:\n");
        ui_print(COLOR_YELLOW, "  SRCDIR: %s\n", srcdir);
        ui_print(COLOR_YELLOW, "  PKGDIR: %s\n", pkgdir);
    }

    return ret;
}
