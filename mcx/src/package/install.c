#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "package.h"
#include "database.h"
#include "repository.h"
#include "utils.h"
#include "fs.h"
#include "toml.h"
#include "internal.h"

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
#include <sys/syscall.h>
#include <linux/openat2.h>
#include <stdint.h>

static char *extract_dir = NULL;

static int pkg_rollback_or_report(const char *context) {
    if (db_tx_rollback() == 0) return 0;
    ui_error("CRITICAL: rollback failed after %s; manual recovery may be required",
             context);
    return -1;
}

int pkg_version_compare(const char *a, const char *b) {
    return strverscmp(a, b);
}

int pkg_backup_path(const char *full_path, const char *root,
                    const char *pkg_name, char *out, size_t out_size) {
    size_t root_len = strlen(root);
    if (strncmp(full_path, root, root_len) != 0 ||
        (strcmp(root, "/") != 0 && full_path[root_len] != '/' &&
         full_path[root_len] != '\0'))
        return -1;
    const char *rel = full_path + root_len;
    while (*rel == '/') rel++;
    char backup_dir[PATH_MAX];
    db_tx_backup_dir(backup_dir, sizeof(backup_dir), pkg_name);
    if (snprintf(out, out_size, "%s/%s", backup_dir, rel) >= (int)out_size)
        return -1;
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", out);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = '\0';
    return pkg_root_mkdirs(root, parent, 0755);
}

static int pkg_prepare_install_path(const char *src, const char *dst,
                                   const char *root, const char *pkg_name,
                                   int noconfirm, int *skip) {
    struct stat src_st, dst_st;
    *skip = 0;
    if (lstat(src, &src_st) < 0) return -1;
    if (pkg_root_stat(root, dst, &dst_st, 1) < 0) {
        if (errno != ENOENT) return -1;
        return db_tx_record(dst, NULL);
    }

    struct stat followed_dst_st;
    int directory_merge = S_ISDIR(src_st.st_mode) &&
                          pkg_root_stat(root, dst, &followed_dst_st, 0) == 0 &&
                          S_ISDIR(followed_dst_st.st_mode);
    if (directory_merge) return 0;

    char *owner = db_owner(dst);
    if (!owner || strcmp(owner, pkg_name) != 0) {
        ui_warning("Conflict: %s already exists%s%s", dst,
                   owner ? " and is owned by " : "",
                   owner ? owner : " (unowned)");
        if (noconfirm) {
            ui_error("Refusing unresolved file conflict in non-interactive mode: %s",
                     dst);
            free(owner);
            return -1;
        }
        printf("  Options: [s]kip, [o]verwrite, [c]ancel: ");
        fflush(stdout);
        char choice[16];
        if (!fgets(choice, sizeof(choice), stdin)) {
            free(owner);
            return -1;
        }
        char c = choice[0];
        if (c == 's' || c == 'S') {
            ui_info("  Skipping %s", dst);
            *skip = 1;
            free(owner);
            return 0;
        }
        if (c != 'o' && c != 'O') {
            ui_error("Installation cancelled at %s", dst);
            free(owner);
            return -1;
        }
    }
    free(owner);

    char backup_path[PATH_MAX];
    if (pkg_backup_path(dst, root, pkg_name, backup_path,
                        sizeof(backup_path)) < 0 ||
        pkg_root_copy_entry(root, dst, backup_path) < 0 ||
        db_tx_record(dst, backup_path) < 0) {
        ui_error("Could not safely back up %s: %s", dst, strerror(errno));
        return -1;
    }

    if (S_ISDIR(dst_st.st_mode) && !S_ISDIR(src_st.st_mode)) {
        if (pkg_root_unlink(root, dst, 1) < 0) {
            ui_error("Cannot replace non-empty directory %s", dst);
            return -1;
        }
    } else if (!S_ISDIR(dst_st.st_mode) && S_ISDIR(src_st.st_mode)) {
        if (pkg_root_unlink(root, dst, 0) < 0) return -1;
    } else if (S_ISLNK(dst_st.st_mode) || S_ISLNK(src_st.st_mode)) {
        if (pkg_root_unlink(root, dst, 0) < 0) return -1;
    }
    return 0;
}

static void pkg_report_skipped_hook(const char *pkg_name,
                                   const char *hook_name,
                                   const char *script,
                                   const char *reason) {
    fprintf(stderr,
            "Hook not run: package '%s', hook '%s' (%s)\n"
            "Hook contents:\n%s\n",
            pkg_name ? pkg_name : "(unknown)", hook_name, reason,
            script ? script : "");
}

int pkg_run_hook(const char *pkg_name, const char *hook_name,
                 const char *script) {
    if (!script || script[0] == '\0') return 0;

    if (!hooks_allowed()) {
      pkg_report_skipped_hook(pkg_name, hook_name, script,
                              "hooks are disabled (use --allow-hooks to enable)");
      return 0;
    }

    ui_step("  Running hook: %s", hook_name);

    char hooks_dir[PATH_MAX];
    snprintf(hooks_dir, sizeof(hooks_dir), "%s/tx/hooks", db_dir());
    if (fs_mkdir_p(hooks_dir, 0755) < 0) {
        fprintf(stderr, "Failed to create hooks directory %s: %s\n",
                hooks_dir, strerror(errno));
        pkg_report_skipped_hook(pkg_name, hook_name, script,
                                "could not create the hook directory");
        return 0;
    }

    char script_path[PATH_MAX];
    snprintf(script_path, sizeof(script_path), "%s/%s.sh", hooks_dir, hook_name);

    FILE *f = fopen(script_path, "w");
    if (!f) {
        fprintf(stderr, "Failed to write hook script %s: %s\n",
                script_path, strerror(errno));
        pkg_report_skipped_hook(pkg_name, hook_name, script,
                                "could not write the hook script");
        return 0;
    }
    fputs(script, f);
    fclose(f);

    if (chmod(script_path, 0755) < 0) {
        fprintf(stderr, "Failed to make hook script executable: %s\n",
                strerror(errno));
    }

    const char *root = cfg_root();
    char root_abs[PATH_MAX];
    if (!realpath(root, root_abs)) {
        pkg_report_skipped_hook(pkg_name, hook_name, script,
                                "could not resolve install root");
        return 0;
    }

    int ret;
    if (strcmp(root_abs, "/") == 0) {
        char *argv[] = { "sh", script_path, NULL };
        ret = exec_run(argv);
    } else {
        char target_shell[PATH_MAX];
        snprintf(target_shell, sizeof(target_shell), "%s/bin/sh", root_abs);
        if (geteuid() != 0) {
            pkg_report_skipped_hook(pkg_name, hook_name, script,
                                    "alternate-root hooks require root privileges for chroot");
            return 0;
        }
        if (access(target_shell, X_OK) < 0) {
            pkg_report_skipped_hook(pkg_name, hook_name, script,
                                    "target root does not contain an executable /bin/sh");
            return 0;
        }

        char hook_in_root[PATH_MAX];
        snprintf(hook_in_root, sizeof(hook_in_root),
                 "/var/lib/mcx/tx/hooks/%s.sh", hook_name);
        char *argv[] = { "chroot", root_abs, "/bin/sh",
                         hook_in_root, NULL };
        ret = exec_run(argv);
    }
    if (ret != 0) {
        fprintf(stderr, "Hook '%s' for package '%s' exited with status %d\n",
                hook_name, pkg_name, ret);
        return -1;
    }
    return 0;
}

static int pkg_validate(const char *path) {
    if (!path) return 0;
    size_t len = strlen(path);
    if (len < 5) return 0;
    return strcmp(path + len - 4, ".mcx") == 0 && fs_file_exists(path);
}

static int pkg_record_entry(file_entry_t **entries, int *entry_count, int *capacity,
                            const char *dst, const char *root) {
    struct stat st;
    if (pkg_root_stat(root, dst, &st, 1) < 0) {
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

static int pkg_ensure_parent_dirs(const char *dst, const char *root,
                                  file_entry_t **entries, int *entry_count,
                                  int *capacity) {
    size_t root_len = strlen(root);
    if (strncmp(dst, root, root_len) != 0 ||
        (strcmp(root, "/") != 0 && dst[root_len] != '/')) {
        errno = EXDEV;
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s", dst) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char *p = path + root_len;
    while (*p == '/') p++;
    for (; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        struct stat st;
        if (pkg_root_stat(root, path, &st, 1) < 0) {
            if (errno != ENOENT || db_tx_record(path, NULL) < 0 ||
                pkg_root_mkdir(root, path, 0755) < 0 ||
                pkg_record_entry(entries, entry_count, capacity, path, root) < 0) {
                *p = '/';
                return -1;
            }
        } else if (!S_ISDIR(st.st_mode)) {
            *p = '/';
            errno = ENOTDIR;
            return -1;
        }
        *p = '/';
    }
    return 0;
}

static int pkg_install_entry(const char *src, const char *dst,
                             file_entry_t **entries, int *entry_count,
                             int *capacity, const char *root,
                             const char *pkg_name, int noconfirm) {
    struct stat st;
    if (lstat(src, &st) < 0) {
        fprintf(stderr, "Failed to stat %s: %s\n", src, strerror(errno));
        return -1;
    }
    if (!S_ISLNK(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
        ui_error("Unsupported special file in package payload: %s", src);
        return -1;
    }

    if (pkg_ensure_parent_dirs(dst, root, entries, entry_count, capacity) < 0) {
        ui_error("Could not safely create parent directories for %s: %s",
                 dst, strerror(errno));
        return -1;
    }

    int skip = 0;
    if (pkg_prepare_install_path(src, dst, root, pkg_name, noconfirm,
                                 &skip) < 0)
        return -1;
    if (skip) return 0;

    if (S_ISLNK(st.st_mode)) {
        char link_target[PATH_MAX];
        ssize_t link_len = readlink(src, link_target, sizeof(link_target) - 1);
        if (link_len < 0) {
            fprintf(stderr, "Failed to readlink %s: %s\n", src, strerror(errno));
            return -1;
        }
        link_target[link_len] = '\0';

        if (pkg_root_symlink(root, link_target, dst) < 0) {
            if (errno == EEXIST) {
                if (pkg_root_unlink(root, dst, 0) < 0) {
                    fprintf(stderr, "Failed to remove existing %s for symlink: %s\n",
                            dst, strerror(errno));
                    return -1;
                }
                if (pkg_root_symlink(root, link_target, dst) < 0) {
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

        return pkg_record_entry(entries, entry_count, capacity, dst, root);
    }

    if (S_ISDIR(st.st_mode)) {
        struct stat existing;
        int existed = pkg_root_stat(root, dst, &existing, 1) == 0 &&
                      S_ISDIR(existing.st_mode);
        if (pkg_root_mkdir(root, dst, st.st_mode) < 0) {
            fprintf(stderr, "Failed to create directory %s: %s\n",
                    dst, strerror(errno));
            return -1;
        }

        /* Merged directories aren't owned by this package. */
        if (!existed &&
            pkg_record_entry(entries, entry_count, capacity, dst, root) < 0) {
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

            if (pkg_install_entry(sub_src, sub_dst, entries, entry_count,
                                  capacity, root, pkg_name, noconfirm) < 0) {
                closedir(dp);
                return -1;
            }
        }
        closedir(dp);
        return 0;
    }

    if (pkg_root_copy_file(root, src, dst) < 0) {
        fprintf(stderr, "Failed to copy %s to %s\n", src, dst);
        return -1;
    }

    return pkg_record_entry(entries, entry_count, capacity, dst, root);
}

static int pkg_is_safe_component(const char *name) {
    if (!name || name[0] == '\0') return 0;
    if (strcmp(name, ".") == 0) return 1;
    if (strcmp(name, "..") == 0) return 0;
    if (name[0] == '/') return 0;
    for (const char *p = name; *p; p++) {
        if (*p == '/') return 0;
    }
    return 1;
}

static int pkg_is_safe_path(const char *path) {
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

static int pkg_validate_archive(const char *archive_path) {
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

    #define MAX_ARCHIVE_MEMBERS 10000
    #define MAX_ARCHIVE_OUTPUT (10 * 1024 * 1024)

    close(pipefd[1]);

    size_t cap = 8192;
    size_t len = 0;
    char *buf = mem_alloc(cap);
    if (!buf) {
        close(pipefd[0]);
        (void)waitpid(pid, NULL, 0);
        return -1;
    }

    int member_count = 0;
    int too_large = 0;

    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= MAX_ARCHIVE_OUTPUT + 1) {
                char discard[8192];
                ssize_t discarded = read(pipefd[0], discard, sizeof(discard));
                if (discarded < 0 && errno == EINTR) continue;
                if (discarded <= 0) break;
                too_large = 1;
                continue;
            }
            cap *= 2;
            if (cap > MAX_ARCHIVE_OUTPUT + 1) cap = MAX_ARCHIVE_OUTPUT + 1;
            char *new_buf = mem_realloc(buf, cap);
            if (!new_buf) {
                free(buf);
                close(pipefd[0]);
                (void)waitpid(pid, NULL, 0);
                return -1;
            }
            buf = new_buf;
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

        if (len > MAX_ARCHIVE_OUTPUT) too_large = 1;
    }
    close(pipefd[0]);
    buf[len] = '\0';

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        free(buf);
        return -1;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        ui_error("could not validate archive listing (tar failed)");
        return -1;
    }
    if (too_large) {
        free(buf);
        ui_error("archive listing exceeds %d bytes", MAX_ARCHIVE_OUTPUT);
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
          ui_error("archive has too many members (%d max)",
                   MAX_ARCHIVE_MEMBERS);
          free(buf);
          return -1;
        }

        const char *member = line_start;
        while (member[0] == '.' && member[1] == '/') member += 2;

        if (!pkg_is_safe_path(member)) {
          ui_error("unsafe path in archive: %s", line_start);
          free(buf);
          return -1;
        }
    }

    free(buf);
    return 0;
}

static void pkg_cleanup(void) {
    if (extract_dir && fs_dir_exists(extract_dir)) {
        fs_remove_directory(extract_dir);
        free(extract_dir);
        extract_dir = NULL;
    }
}

int pkg_do_install(const char *archive_path, int noconfirm) {
    if (!pkg_validate(archive_path)) {
      ui_error("Invalid or missing .mcx archive: %s", archive_path);
      return -1;
    }

    if (pkg_validate_archive(archive_path) < 0) return -1;

    const char *root = cfg_root();

    char tmp_template[] = "/tmp/mcx_install_XXXXXX";
    char *tmp = mkdtemp(tmp_template);
    if (!tmp) { perror("mkdtemp"); return -1; }
    extract_dir = mem_strdup(tmp);
    if (!extract_dir) {
        (void)rmdir(tmp);
        return -1;
    }

    char *argv[] = { "tar", "-I", "zstd", "-xf",
                     (char *)archive_path, "-C",
                     (char *)extract_dir, NULL };
    if (exec_run(argv) != 0) {
      ui_error("Failed to extract archive %s", archive_path);
      if (mcx_interrupted()) {
        pkg_cleanup();
        return -1;
      }
        pkg_cleanup();
        return -1;
    }

    ui_step("Unpacking %s...", archive_path);

    pkg_meta_t meta = {0};
    if (pkg_parse_metadata(extract_dir, &meta) < 0) {
        ui_error("Invalid package metadata");
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    if (pkg_validate_metadata(&meta) < 0) {
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    const char *pkg_name = meta.name;

    if (db_installed(pkg_name)) {
      ui_error("package %s is already installed", pkg_name);
      pkg_free_meta(&meta);
      pkg_cleanup();
      return -1;
    }

    if (pkg_resolve_dependencies(&meta, noconfirm) < 0 ||
        pkg_check_deps(&meta) < 0) {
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

    if (pkg_run_hook(pkg_name, "pre-install", meta.pre_install) < 0) {
      ui_error("Pre-install hook failed for %s", pkg_name);
      pkg_free_meta(&meta);
      pkg_cleanup();
      return -1;
    }

    if (db_tx_begin("install", pkg_name) < 0) {
        ui_error("Could not start install transaction for %s", pkg_name);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    file_entry_t *entries = mem_alloc(10 * sizeof(file_entry_t));
    if (!entries) {
        pkg_rollback_or_report("allocation failure during install");
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }
    int entry_count = 0;
    int capacity = 10;

    DIR *dp = opendir(payload_path);
    if (!dp) {
        fprintf(stderr, "Cannot open payload directory: %s\n", strerror(errno));
        pkg_rollback_or_report("opening package payload");
        free(entries);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    int install_failed = 0;

    struct dirent *pent;
    while ((pent = readdir(dp)) != NULL) {
        if (mcx_interrupted()) {
          ui_warning("Interrupted during installation.");
          install_failed = 1;
          break;
        }
        if (strcmp(pent->d_name, ".") == 0 || strcmp(pent->d_name, "..") == 0) continue;

        char src[PATH_MAX];
        char dst[PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s", payload_path, pent->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", root, pent->d_name);

        if (pkg_install_entry(src, dst, &entries, &entry_count, &capacity,
                              root, pkg_name, noconfirm) < 0) {
            fprintf(stderr, "Failed to install %s\n", dst);
            install_failed = 1;
            break;
        }
    }
    closedir(dp);

    if (!install_failed) {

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
        int rollback_failed = pkg_rollback_or_report("failed package installation") < 0;
        if (db_remove_record(pkg_name) < 0) {
            ui_error("Could not clean up partial database records for %s", pkg_name);
            rollback_failed = 1;
        }
        if (rollback_failed)
            ui_error("CRITICAL: installation recovery for %s was incomplete", pkg_name);
        free(entries);
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    free(entries);

    if (pkg_run_hook(pkg_name, "post-install", meta.post_install) < 0) {
      ui_error("Post-install hook failed for %s", pkg_name);
    }

    if (db_tx_commit() < 0) {
        ui_error("Could not commit installation of %s; attempting rollback", pkg_name);
        int rollback_failed = db_tx_rollback_force() < 0;
        if (db_remove_record(pkg_name) < 0) rollback_failed = 1;
        if (rollback_failed)
            ui_error("CRITICAL: installation rollback was incomplete");
        pkg_free_meta(&meta);
        pkg_cleanup();
        return -1;
    }

    char pkg_name_copy[256];
    snprintf(pkg_name_copy, sizeof(pkg_name_copy), "%s", pkg_name);

    pkg_free_meta(&meta);
    pkg_cleanup();

    ui_step("Installing %s...", pkg_name_copy);
    ui_success("Successfully installed %s", pkg_name_copy);
    return 0;
}

int mcx_install(const char *name, int noconf) {
    repo_list_t *list = repo_list();
    int idx = repo_find(name);

    char filename[PATH_MAX];
    const char *pkg_sha256 = NULL;
    const char *display_name = name;

    if (idx >= 0) {
        repo_pkg_t *pkg = &list->packages[idx];
        snprintf(filename, sizeof(filename), "%s-%s-%d.mcx",
                 pkg->name, pkg->version, pkg->release);
        pkg_sha256 = pkg->sha256;
        display_name = pkg->name;

        if (db_installed(pkg->name)) {
            ui_success("Package %s is already installed (%s-%d)",
                       pkg->name, pkg->version, pkg->release);
            return 0;
        }
    } else {
        snprintf(filename, sizeof(filename), "%s", name);
    }

    const char *cache_dir = cfg_cache_dir();

    char cached_path[PATH_MAX];
    snprintf(cached_path, sizeof(cached_path), "%s/%s", cache_dir, filename);

    const char *archive_path = NULL;

    if (pkg_validate(cached_path)) {
        archive_path = cached_path;
    } else if (pkg_validate(filename)) {
        archive_path = filename;
    } else {
        char url[PATH_MAX * 2];
        snprintf(url, sizeof(url), "%s/releases/download/x86_64/%s",
                 repo_url(), filename);

        ui_download_start("Downloading");
        if (download_file(url, cached_path) != 0) {
            ui_error("failed to download %s", filename);
            return -1;
        }
        ui_download_stop();

        archive_path = cached_path;
    }

    if (pkg_sha256 && pkg_sha256[0] && archive_path) {
        char actual_hash[65];
        if (sha256_file(archive_path, actual_hash, sizeof(actual_hash)) == 0) {
            if (strcmp(actual_hash, pkg_sha256) != 0) {
                ui_error("SHA-256 mismatch for %s", filename);
                ui_info("  Expected: %s", pkg_sha256);
                ui_info("  Got:      %s", actual_hash);
                if (archive_path == cached_path)
                    unlink(cached_path);
                return -1;
            }
            ui_success("SHA-256 verified");
        } else {
            ui_error("SHA-256 verification unavailable for %s", filename);
            if (archive_path == cached_path)
                unlink(cached_path);
            return -1;
        }
    }

    if (!noconf && !ui_confirm(display_name)) {
        ui_warning("Installation cancelled by user.");
        return -1;
    }

    return pkg_do_install(archive_path, noconf);
}

