#define _POSIX_C_SOURCE 200809L

#include "database.h"
#include "utils.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>

static char db_dir_path[PATH_MAX] = "";

/* ------------------------------------------------------------------ */
/* Path helpers                                                       */
/* ------------------------------------------------------------------ */

static void db_pkg_path(char *buf, size_t size, const char *name)
{
    snprintf(buf, size, "%s/installed/%s", db_dir_path, name);
}

static void db_files_path(char *buf, size_t size, const char *name)
{
    snprintf(buf, size, "%s/files/%s", db_dir_path, name);
}

/* ------------------------------------------------------------------ */
/* Initialization                                                     */
/* ------------------------------------------------------------------ */

int db_init(const char *root)
{
    snprintf(db_dir_path, sizeof(db_dir_path), "%s/var/lib/mcx", root);

    char installed_dir[PATH_MAX];
    char files_dir[PATH_MAX];
    char tx_dir[PATH_MAX];
    snprintf(installed_dir, sizeof(installed_dir), "%s/installed", db_dir_path);
    snprintf(files_dir, sizeof(files_dir), "%s/files", db_dir_path);
    snprintf(tx_dir, sizeof(tx_dir), "%s/tx", db_dir_path);

    if (fs_mkdir_p(installed_dir, 0755) < 0) {
        fprintf(stderr, "Failed to create database directory\n");
        return -1;
    }
    if (fs_mkdir_p(files_dir, 0755) < 0) {
        fprintf(stderr, "Failed to create files directory\n");
        return -1;
    }
    if (fs_mkdir_p(tx_dir, 0755) < 0) {
        fprintf(stderr, "Failed to create transaction directory\n");
        return -1;
    }

    return 0;
}

const char *db_dir(void)
{
    return db_dir_path;
}

/* ------------------------------------------------------------------ */
/* Package recording                                                  */
/* ------------------------------------------------------------------ */

/* Append formatted text to a dynamically growing buffer.
 * Returns 0 on success, -1 on allocation failure.
 * Handles snprintf truncation by growing the buffer and retrying. */
static int db_appendf(char **buf, size_t *len, size_t *cap, const char *fmt, ...);

int db_install_record(const char *name, const char *version, int release,
                      const file_entry_t *entries, int count,
                      const char *pre_install, const char *post_install,
                      const char *pre_remove, const char *post_remove,
                      const char *depends)
{
    char pkg_path[PATH_MAX];
    db_pkg_path(pkg_path, sizeof(pkg_path), name);

    /* Build package record with dynamic buffer (no silent truncation). */
    size_t cap = 4096;
    size_t len = 0;
    char *content = mem_alloc(cap);
    if (!content) return -1;

    if (db_appendf(&content, &len, &cap,
                   "name=%s\nversion=%s\nrelease=%d\n",
                   name, version, release) < 0) {
        free(content);
        return -1;
    }

    if (depends && depends[0]) {
        if (db_appendf(&content, &len, &cap, "depends=%s\n", depends) < 0) {
            free(content);
            return -1;
        }
    }
    if (pre_install && pre_install[0]) {
        if (db_appendf(&content, &len, &cap,
                       "pre-install = \"\"\"\n%s\"\"\"\n", pre_install) < 0) {
            free(content);
            return -1;
        }
    }
    if (post_install && post_install[0]) {
        if (db_appendf(&content, &len, &cap,
                       "post-install = \"\"\"\n%s\"\"\"\n", post_install) < 0) {
            free(content);
            return -1;
        }
    }
    if (pre_remove && pre_remove[0]) {
        if (db_appendf(&content, &len, &cap,
                       "pre-remove = \"\"\"\n%s\"\"\"\n", pre_remove) < 0) {
            free(content);
            return -1;
        }
    }
    if (post_remove && post_remove[0]) {
        if (db_appendf(&content, &len, &cap,
                       "post-remove = \"\"\"\n%s\"\"\"\n", post_remove) < 0) {
            free(content);
            return -1;
        }
    }

    content[len] = '\0';
    fs_write_file(pkg_path, content);
    free(content);

    char files_path[PATH_MAX];
    db_files_path(files_path, sizeof(files_path), name);

    /* Build file manifest with dynamic buffer (no silent truncation).
     * Format: mode|uid|gid|mtime|mtime_nsec|is_symlink|path
     * Path is last so pipe characters in filenames are safe. */
    cap = 4096;
    len = 0;
    char *manifest = mem_alloc(cap);
    if (!manifest) return -1;

    for (int i = 0; i < count; i++) {
        if (db_appendf(&manifest, &len, &cap,
                       "%o|%u|%u|%ld|%ld|%d|%s\n",
                       (unsigned int)entries[i].mode,
                       (unsigned int)entries[i].uid,
                       (unsigned int)entries[i].gid,
                       (long)entries[i].mtime,
                       (long)entries[i].mtime_nsec,
                       entries[i].is_symlink ? 1 : 0,
                       entries[i].path) < 0) {
            free(manifest);
            return -1;
        }
    }
    manifest[len] = '\0';
    fs_write_file(files_path, manifest);
    free(manifest);

    return 0;
}

int db_remove_record(const char *name)
{
    char pkg_path[PATH_MAX];
    db_pkg_path(pkg_path, sizeof(pkg_path), name);
    unlink(pkg_path);

    char files_path[PATH_MAX];
    db_files_path(files_path, sizeof(files_path), name);
    unlink(files_path);

    return 0;
}

int db_installed(const char *name)
{
    char pkg_path[PATH_MAX];
    db_pkg_path(pkg_path, sizeof(pkg_path), name);
    return fs_file_exists(pkg_path);
}

bool db_version(const char *name, char *version_out, size_t vsize,
                int *release_out)
{
    char pkg_path[PATH_MAX];
    db_pkg_path(pkg_path, sizeof(pkg_path), name);

    char *content = fs_read_file(pkg_path);
    if (!content) return false;

    bool found_ver = false;
    bool found_rel = false;
    bool in_triple_quote = false;

    char *p = content;
    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;

        /* Track triple-quoted hook bodies so we don't mistake
         * version=/release= lines inside them for package metadata. */
        if (!in_triple_quote) {
            if ((strncmp(p, "pre-install = \"\"\"", 17) == 0 ||
                 strncmp(p, "post-install = \"\"\"", 18) == 0 ||
                 strncmp(p, "pre-remove = \"\"\"", 16) == 0 ||
                 strncmp(p, "post-remove = \"\"\"", 17) == 0)) {
                in_triple_quote = true;
            }
        } else if (strncmp(p, "\"\"\"", 3) == 0) {
            in_triple_quote = false;
        }

        if (!in_triple_quote && strncmp(p, "version", 7) == 0 &&
            (p[7] == '=' || p[7] == ' ' || p[7] == '\t')) {
            const char *eq = p + 7;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                size_t vlen = strcspn(eq, "\n\r");
                if (vlen < vsize) {
                    memcpy(version_out, eq, vlen);
                    version_out[vlen] = '\0';
                    found_ver = true;
                }
            }
        }

        if (!in_triple_quote && strncmp(p, "release", 7) == 0 &&
            (p[7] == '=' || p[7] == ' ' || p[7] == '\t')) {
            const char *eq = p + 7;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                *release_out = atoi(eq);
                found_rel = true;
            }
        }

        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }

    free(content);
    return found_ver && found_rel;
}

/* Append formatted text to a dynamically growing buffer.
 * Returns 0 on success, -1 on allocation failure.
 * Handles snprintf truncation by growing the buffer and retrying. */
static int db_appendf(char **buf, size_t *len, size_t *cap, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(*buf + *len, *cap - *len, fmt, ap);
        va_end(ap);
        if (n < 0) return -1;
        if ((size_t)n < *cap - *len) {
            *len += (size_t)n;
            return 0;
        }
        /* Truncated: grow and retry. */
        *cap = *len + (size_t)n + 256;
        char *new_buf = mem_realloc(*buf, *cap);
        if (!new_buf) return -1;
        *buf = new_buf;
    }
}

/* ------------------------------------------------------------------ */
/* File manifest                                                      */
/* ------------------------------------------------------------------ */

char **db_files(const char *name, int *count)
{
    char files_path[PATH_MAX];
    db_files_path(files_path, sizeof(files_path), name);

    char *content = fs_read_file(files_path);
    if (!content) {
        *count = 0;
        return NULL;
    }

    char **lines = NULL;
    int n = 0;
    int capacity = 10;
    lines = mem_alloc(capacity * sizeof(char *));
    if (!lines) { free(content); *count = 0; return NULL; }

    char *p = content;
    while (*p) {
        char *line_start = p;
        while (*p && *p != '\n') p++;
        if (*p == '\n') { *p = '\0'; p++; }

        if (strlen(line_start) > 0) {
            /* Format: mode|uid|gid|mtime|mtime_nsec|is_symlink|path
             * Path is after the 6th '|'. */
            char *p1 = strchr(line_start, '|');
            char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
            char *p3 = p2 ? strchr(p2 + 1, '|') : NULL;
            char *p4 = p3 ? strchr(p3 + 1, '|') : NULL;
            char *p5 = p4 ? strchr(p4 + 1, '|') : NULL;
            char *p6 = p5 ? strchr(p5 + 1, '|') : NULL;

            if (!p6) continue;

            if (n >= capacity) {
                capacity *= 2;
                char **new_lines = mem_realloc(lines, capacity * sizeof(char *));
                if (!new_lines) break;
                lines = new_lines;
            }
            lines[n++] = mem_strdup(p6 + 1);
        }
    }

    free(content);
    *count = n;
    return lines;
}

file_entry_t *db_file_entries(const char *name, int *count)
{
    char files_path[PATH_MAX];
    db_files_path(files_path, sizeof(files_path), name);

    char *content = fs_read_file(files_path);
    if (!content) {
        *count = 0;
        return NULL;
    }

    int capacity = 10;
    int n = 0;
    file_entry_t *entries = mem_alloc(capacity * sizeof(file_entry_t));
    if (!entries) { free(content); *count = 0; return NULL; }

    char *p = content;
    while (*p) {
        char *line_start = p;
        while (*p && *p != '\n') p++;
        if (*p == '\n') { *p = '\0'; p++; }

        if (strlen(line_start) == 0) continue;

        /* Format: mode|uid|gid|mtime|mtime_nsec|is_symlink|path
         * Path is last; everything after the 6th '|' is the path. */
        char *p1 = strchr(line_start, '|');
        char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
        char *p3 = p2 ? strchr(p2 + 1, '|') : NULL;
        char *p4 = p3 ? strchr(p3 + 1, '|') : NULL;
        char *p5 = p4 ? strchr(p4 + 1, '|') : NULL;
        char *p6 = p5 ? strchr(p5 + 1, '|') : NULL;

        if (!p6) {
            /* Malformed line, skip. */
            continue;
        }

        *p1 = '\0'; *p2 = '\0'; *p3 = '\0';
        *p4 = '\0'; *p5 = '\0'; *p6 = '\0';

        char *path = mem_strdup(p6 + 1);
        if (!path) continue;
        mode_t mode = (mode_t)strtoul(line_start, NULL, 8);
        uid_t uid = (uid_t)strtoul(p1 + 1, NULL, 10);
        gid_t gid = (gid_t)strtoul(p2 + 1, NULL, 10);
        time_t mtime = (time_t)strtoll(p3 + 1, NULL, 10);
        long mtime_nsec = strtol(p4 + 1, NULL, 10);
        int is_symlink = atoi(p5 + 1);

        if (n >= capacity) {
            capacity *= 2;
            file_entry_t *new_entries = mem_realloc(entries, capacity * sizeof(file_entry_t));
            if (!new_entries) { free(path); break; }
            entries = new_entries;
        }
        entries[n].path = path;
        entries[n].mode = mode;
        entries[n].uid = uid;
        entries[n].gid = gid;
        entries[n].mtime = mtime;
        entries[n].mtime_nsec = mtime_nsec;
        entries[n].is_symlink = is_symlink;
        n++;
    }

    free(content);
    *count = n;
    return entries;
}

void free_file_entries(file_entry_t *entries, int count)
{
    if (!entries) return;
    for (int i = 0; i < count; i++) free(entries[i].path);
    free(entries);
}

/* ------------------------------------------------------------------ */
/* Listing and querying                                               */
/* ------------------------------------------------------------------ */

char **db_list(int *count)
{
    char installed_dir[PATH_MAX];
    snprintf(installed_dir, sizeof(installed_dir), "%s/installed", db_dir_path);

    DIR *dp = opendir(installed_dir);
    if (!dp) {
        *count = 0;
        return NULL;
    }

    int capacity = 10;
    int n = 0;
    char **arr = mem_alloc(capacity * sizeof(char *));
    if (!arr) { closedir(dp); *count = 0; return NULL; }

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        if (n >= capacity) {
            capacity *= 2;
            char **new_arr = mem_realloc(arr, capacity * sizeof(char *));
            if (!new_arr) break;
            arr = new_arr;
        }
        char *dup = mem_strdup(entry->d_name);
        if (!dup) break;
        arr[n++] = dup;
    }

    closedir(dp);
    *count = n;
    return arr;
}

char *db_owner(const char *path)
{
    char installed_dir[PATH_MAX];
    snprintf(installed_dir, sizeof(installed_dir), "%s/installed", db_dir_path);

    DIR *dp = opendir(installed_dir);
    if (!dp) return NULL;

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        char files_path[PATH_MAX];
        db_files_path(files_path, sizeof(files_path), entry->d_name);

        char *content = fs_read_file(files_path);
        if (!content) continue;

        char *p = content;
        while (*p) {
            char *line_start = p;
            while (*p && *p != '\n') p++;
            if (*p == '\n') { *p = '\0'; p++; }

            /* Format: mode|uid|gid|mtime|mtime_nsec|is_symlink|path
             * Path is after the 6th '|'. */
            char *p1 = strchr(line_start, '|');
            char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
            char *p3 = p2 ? strchr(p2 + 1, '|') : NULL;
            char *p4 = p3 ? strchr(p3 + 1, '|') : NULL;
            char *p5 = p4 ? strchr(p4 + 1, '|') : NULL;
            char *p6 = p5 ? strchr(p5 + 1, '|') : NULL;

            if (!p6) continue;

            *p6 = '\0';
            if (strcmp(p6 + 1, path) == 0) {
                char *owner = mem_strdup(entry->d_name);
                free(content);
                closedir(dp);
                return owner;
            }
        }

        free(content);
    }

    closedir(dp);
    return NULL;
}

/* Get a comma-separated list of packages that depend on the given package.
 * Returns a newly allocated string (caller frees), or NULL if none. */
char *db_get_dependents(const char *name)
{
    char installed_dir[PATH_MAX];
    snprintf(installed_dir, sizeof(installed_dir), "%s/installed", db_dir_path);

    DIR *dp = opendir(installed_dir);
    if (!dp) return NULL;

    size_t cap = 256;
    size_t len = 0;
    char *result = mem_alloc(cap);
    if (!result) { closedir(dp); return NULL; }
    result[0] = '\0';

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strcmp(entry->d_name, name) == 0) continue;

        char pkg_path[PATH_MAX];
        db_pkg_path(pkg_path, sizeof(pkg_path), entry->d_name);

        char *content = fs_read_file(pkg_path);
        if (!content) continue;

        char *p = content;
        bool in_triple_quote = false;
        while (*p) {
            char *line_start = p;
            while (*p && *p != '\n') p++;
            if (*p == '\n') { *p = '\0'; p++; }

            /* Track triple-quoted hook bodies so we don't mistake
             * depends= lines inside them for package metadata. */
            if (!in_triple_quote) {
                if ((strncmp(line_start, "pre-install = \"\"\"", 17) == 0 ||
                     strncmp(line_start, "post-install = \"\"\"", 18) == 0 ||
                     strncmp(line_start, "pre-remove = \"\"\"", 16) == 0 ||
                     strncmp(line_start, "post-remove = \"\"\"", 17) == 0)) {
                    in_triple_quote = true;
                }
            } else if (strncmp(line_start, "\"\"\"", 3) == 0) {
                in_triple_quote = false;
            }

            if (!in_triple_quote && strncmp(line_start, "depends=", 8) == 0) {
                char *deps = line_start + 8;
                char *save = NULL;
                char *dep = strtok_r(deps, ",", &save);
                while (dep) {
                    /* Trim whitespace */
                    while (*dep && (*dep == ' ' || *dep == '\t')) dep++;
                    char *end = dep + strlen(dep) - 1;
                    while (end > dep && (*end == ' ' || *end == '\t' ||
                                         *end == '\n' || *end == '\r'))
                        *end-- = '\0';
                    if (strcmp(dep, name) == 0) {
                        /* This package depends on 'name'. Add to result. */
                        size_t dep_len = strlen(entry->d_name);
                        if (len + dep_len + 2 >= cap) {
                            cap = len + dep_len + 256;
                            char *new_result = mem_realloc(result, cap);
                            if (!new_result) { free(result); free(content); closedir(dp); return NULL; }
                            result = new_result;
                        }
                        if (len > 0) {
                            result[len++] = ',';
                            result[len] = '\0';
                        }
                        memcpy(result + len, entry->d_name, dep_len);
                        len += dep_len;
                        result[len] = '\0';
                        break;
                    }
                    dep = strtok_r(NULL, ",", &save);
                }
            }
        }

        free(content);
    }

    closedir(dp);

    if (len == 0) {
        free(result);
        return NULL;
    }
    return result;
}

void db_cleanup(void)
{
    db_dir_path[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* Transaction journal                                                */
/* ------------------------------------------------------------------ */

void db_tx_backup_dir(char *buf, size_t size, const char *pkg_name)
{
    snprintf(buf, size, "%s/tx/backup/%s", db_dir_path, pkg_name);
}

static void tx_journal_path(char *buf, size_t size)
{
    snprintf(buf, size, "%s/tx/journal", db_dir_path);
}

void db_tx_begin(const char *operation, const char *pkg_name)
{
    char journal[PATH_MAX];
    tx_journal_path(journal, sizeof(journal));

    /* If an interrupted transaction journal exists, roll it back first
     * so we don't lose its backup files or overwrite its state. */
    FILE *check = fopen(journal, "r");
    if (check) {
        char line[256];
        int last_was_in_progress = 0;
        while (fgets(line, sizeof(line), check)) {
            size_t llen = strlen(line);
            while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r'))
                line[--llen] = '\0';
            if (strncmp(line, "status=", 7) == 0) {
                /* Track the LAST status line; a completed journal has
                 * both in_progress and completed. */
                last_was_in_progress = (strcmp(line + 7, "in_progress") == 0);
            }
        }
        fclose(check);
        if (last_was_in_progress) {
            ui_print(COLOR_YELLOW,
                "Warning: rolling back interrupted transaction before starting new one\n");
            db_tx_rollback();
        }
    }

    FILE *f = fopen(journal, "w");
    if (f) {
        fprintf(f, "operation=%s\n", operation);
        fprintf(f, "package=%s\n", pkg_name);
        fprintf(f, "status=in_progress\n");
        fprintf(f, "---\n");
        fclose(f);
    }

    char backup_dir[PATH_MAX];
    db_tx_backup_dir(backup_dir, sizeof(backup_dir), pkg_name);
    fs_mkdir_p(backup_dir, 0755);
}

void db_tx_record(const char *path, const char *backup_path)
{
    char journal[PATH_MAX];
    tx_journal_path(journal, sizeof(journal));

    FILE *f = fopen(journal, "a");
    if (f) {
        fprintf(f, "file=%s\n", path);
        if (backup_path) {
            fprintf(f, "backup=%s\n", backup_path);
        } else {
            fprintf(f, "backup=\n");
        }
        fclose(f);
    }
}

void db_tx_commit(void)
{
    char journal[PATH_MAX];
    tx_journal_path(journal, sizeof(journal));

    FILE *f = fopen(journal, "a");
    if (f) {
        fprintf(f, "status=completed\n");
        fclose(f);
    }
}

/* Common rollback logic. force=1 skips the "completed" status check. */
static int db_tx_rollback_internal(int force);

int db_tx_rollback(void)
{
    return db_tx_rollback_internal(0);
}

int db_tx_rollback_force(void)
{
    return db_tx_rollback_internal(1);
}

/* Common rollback logic. force=1 skips the "completed" status check. */
static int db_tx_rollback_internal(int force)
{
    char journal[PATH_MAX];
    tx_journal_path(journal, sizeof(journal));

    FILE *f = fopen(journal, "r");
    if (!f) {
        ui_print(COLOR_YELLOW, "Nothing to rollback: no transaction journal found.\n");
        return 0;
    }

    char line[PATH_MAX * 2];
    char journal_status[32] = "";
    char journal_operation[64] = "";
    char journal_package[256] = "";
    int has_operation = 0, has_package = 0, has_status = 0;

    while (fgets(line, sizeof(line), f)) {
        size_t llen = strlen(line);
        while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r')) {
            line[--llen] = '\0';
        }

        if (strncmp(line, "status=", 7) == 0) {
            snprintf(journal_status, sizeof(journal_status), "%s", line + 7);
            has_status = 1;
        } else if (strncmp(line, "operation=", 10) == 0) {
            snprintf(journal_operation, sizeof(journal_operation), "%s", line + 10);
            has_operation = 1;
        } else if (strncmp(line, "package=", 8) == 0) {
            snprintf(journal_package, sizeof(journal_package), "%s", line + 8);
            has_package = 1;
        }
    }

    /* Validate that the journal has required headers. */
    if (!has_operation || !has_package || !has_status) {
        ui_print(COLOR_RED, "Error: transaction journal is missing required headers\n");
        fclose(f);
        return -1;
    }

    if (!force && strcmp(journal_status, "completed") == 0) {
        ui_print(COLOR_YELLOW,
            "Nothing to rollback: previous job (%s) completed successfully.\n",
            journal_operation);
        fclose(f);
        return 0;
    }

    ui_print(COLOR_YELLOW,
        "Rolling back transaction: %s for package %s\n",
        journal_operation, journal_package);

    rewind(f);

    char current_file[PATH_MAX] = "";
    char current_backup[PATH_MAX] = "";

    while (fgets(line, sizeof(line), f)) {
        size_t llen = strlen(line);
        while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r')) {
            line[--llen] = '\0';
        }

        if (strncmp(line, "file=", 5) == 0) {
            strncpy(current_file, line + 5, sizeof(current_file) - 1);
            current_file[sizeof(current_file) - 1] = '\0';
            current_backup[0] = '\0';
        } else if (strncmp(line, "backup=", 7) == 0) {
            strncpy(current_backup, line + 7, sizeof(current_backup) - 1);
            current_backup[sizeof(current_backup) - 1] = '\0';

            if (current_backup[0] != '\0' && fs_file_exists(current_backup)) {
                if (fs_copy_file(current_backup, current_file) < 0) {
                    ui_print(COLOR_RED, "Failed to restore %s from backup\n", current_file);
                } else {
                    ui_print(COLOR_GREEN, "Restored %s\n", current_file);
                }
            } else {
                if (fs_file_exists(current_file)) {
                    if (unlink(current_file) < 0) {
                        ui_print(COLOR_RED, "Failed to remove %s during rollback\n", current_file);
                    } else {
                        ui_print(COLOR_GREEN, "Removed %s\n", current_file);
                    }
                }
            }
        }
    }

    fclose(f);

    f = fopen(journal, "a");
    if (f) {
        fprintf(f, "status=rolled_back\n");
        fclose(f);
    }

    ui_print(COLOR_GREEN, "Rollback complete.\n");
    return 0;
}
