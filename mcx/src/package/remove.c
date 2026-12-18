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

int mcx_remove(const char *name, int noconf) {
    const char *root = cfg_root();
    if (!db_installed(name)) {
      ui_error("package %s is not installed", name);
      return -1;
    }

    if (!noconf && !ui_confirm(name)) {
      ui_warning("Removal cancelled by user.");
      return -1;
    }

    char *dependents = db_get_dependents(name);
    if (dependents) {
      ui_error("cannot remove %s; required by installed package(s): %s", name,
               dependents);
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

    if (pkg_run_hook(name, "pre-remove", pre_remove_script) < 0) {
        free(pre_remove_script);
        free(post_remove_script);
        return -1;
    }

    int count = 0;
    file_entry_t *entries = db_file_entries(name, &count);
    int remove_interrupted = 0;

#define REMOVE_ROLLBACK_OR_WARN() do { \
    if (db_tx_rollback() < 0) \
        ui_error("CRITICAL: rollback failed while removing %s; manual recovery may be required", name); \
} while (0)

    if (db_tx_begin("remove", name) < 0) {
        ui_error("Could not start remove transaction for %s", name);
        free(entries);
        free(pre_remove_script);
        free(post_remove_script);
        return -1;
    }

    if (entries) {
        for (int i = 0; i < count; i++) {
            const char *full_path = entries[i].path;
            struct stat existing_st;
            if (pkg_root_stat(root, full_path, &existing_st, 1) == 0) {
                if (S_ISDIR(entries[i].mode)) {
                    char marker[64];
                    snprintf(marker, sizeof(marker), "@dir:%o",
                             (unsigned int)entries[i].mode);
                    if (db_tx_record(full_path, marker) < 0) {
                        ui_error("Could not journal directory %s", full_path);
                        REMOVE_ROLLBACK_OR_WARN();
                        free(entries);
                        free(pre_remove_script);
                        free(post_remove_script);
                        return -1;
                    }
                } else {
                    char backup_path[PATH_MAX];
                    if (pkg_backup_path(full_path, cfg_root(), name,
                                        backup_path, sizeof(backup_path)) < 0 ||
                        pkg_root_copy_entry(root, full_path, backup_path) < 0 ||
                        db_tx_record(full_path, backup_path) < 0) {
                        ui_error("Could not safely back up %s: %s", full_path,
                                 strerror(errno));
                        REMOVE_ROLLBACK_OR_WARN();
                        free(entries);
                        free(pre_remove_script);
                        free(post_remove_script);
                        return -1;
                    }
                }
            } else if (errno == ENOENT) {
                if (db_tx_record(full_path, NULL) < 0) {
                    ui_error("Could not journal path %s", full_path);
                    REMOVE_ROLLBACK_OR_WARN();
                    free(entries);
                    free(pre_remove_script);
                    free(post_remove_script);
                    return -1;
                }
            } else {
                ui_error("Could not inspect %s safely: %s", full_path,
                         strerror(errno));
                REMOVE_ROLLBACK_OR_WARN();
                free(entries);
                free(pre_remove_script);
                free(post_remove_script);
                return -1;
            }
        }
    }

    ui_step("Removing %s...", name);

    int remove_failed = 0;
    if (entries) {
        for (int i = count - 1; i >= 0; i--) {
            if (mcx_interrupted()) {
              ui_warning("Interrupted during removal.");
              remove_interrupted = 1;
              break;
            }
            const char *full_path = entries[i].path;

            struct stat st;
            if (pkg_root_stat(root, full_path, &st, 1) == 0) {

                if (!S_ISDIR(st.st_mode) && !entries[i].is_symlink) {
                    if (st.st_mtim.tv_sec != entries[i].mtime ||
                        st.st_mtim.tv_nsec != entries[i].mtime_nsec) {
                      ui_warning("%s was modified; refusing to remove package records",
                                 full_path);
                      remove_failed = 1;
                      continue;
                    }
                    if (st.st_uid != entries[i].uid || st.st_gid != entries[i].gid) {
                      ui_warning("%s ownership changed; refusing to remove package records",
                                 full_path);
                      remove_failed = 1;
                      continue;
                    }
                    if ((st.st_mode & 07777) != (entries[i].mode & 07777)) {
                      ui_warning("%s permissions changed; refusing to remove package records",
                                 full_path);
                      remove_failed = 1;
                      continue;
                    }
                }
            } else if (errno != ENOENT) {
                ui_error("Could not inspect %s safely: %s", full_path,
                         strerror(errno));
                remove_failed = 1;
                continue;
            }

            if (entries[i].is_symlink) {
                if (pkg_root_unlink(root, full_path, 0) < 0 && errno != ENOENT) {
                    fprintf(stderr, "Failed to remove symlink %s: %s\n",
                            full_path, strerror(errno));
                    remove_failed = 1;
                }
            } else if (S_ISDIR(entries[i].mode)) {
                /* A manifest cannot distinguish package-created directories
                 * from merged/pre-existing directories. Leave them intact. */
                continue;
            } else {
                if (pkg_root_unlink(root, full_path, 0) < 0 && errno != ENOENT) {
                    fprintf(stderr, "Failed to remove %s: %s\n",
                            full_path, strerror(errno));
                    remove_failed = 1;
                }
            }
        }
        free(entries);
    }

    if (remove_failed) {
        if (db_tx_rollback() < 0)
            ui_error("CRITICAL: rollback failed while removing %s; manual recovery may be required", name);
        ui_error("Removal of %s failed; attempted to restore its files", name);
        free(pre_remove_script);
        free(post_remove_script);
        return -1;
    }

    if (post_remove_script && post_remove_script[0]) {
    if (pkg_run_hook(name, "post-remove", post_remove_script) < 0) {
          ui_error("Post-remove hook failed for %s", name);
        }
    }

    free(pre_remove_script);
    free(post_remove_script);

    if (remove_interrupted) {
        if (db_tx_rollback() < 0)
            ui_error("CRITICAL: rollback failed after interrupted removal of %s", name);
        ui_warning("Removal interrupted; transaction rolled back.");
        return -1;
    }

    char installed_record_path[PATH_MAX];
    snprintf(installed_record_path, sizeof(installed_record_path),
             "%s/installed/%s", db_dir(), name);
    char installed_files_path[PATH_MAX];
    snprintf(installed_files_path, sizeof(installed_files_path),
             "%s/files/%s", db_dir(), name);
    char *record_backup = fs_read_file(installed_record_path);
    char *files_backup = fs_read_file(installed_files_path);
    if (!record_backup || !files_backup) {
        ui_error("Could not preserve package database records for rollback");
        free(record_backup);
        free(files_backup);
        if (db_tx_rollback() < 0)
            ui_error("CRITICAL: rollback failed while preserving %s", name);
        return -1;
    }

    if (db_remove_record(name) < 0) {
        ui_error("Could not remove database records for %s; rolling back files", name);
        int recovery_failed = db_tx_rollback() < 0;
        if (fs_write_file(installed_record_path, record_backup) < 0)
            recovery_failed = 1;
        if (fs_write_file(installed_files_path, files_backup) < 0)
            recovery_failed = 1;
        free(record_backup);
        free(files_backup);
        if (recovery_failed)
            ui_error("CRITICAL: removal recovery for %s was incomplete", name);
        return -1;
    }
    if (db_tx_commit() < 0) {
        ui_error("Removal completed, but transaction commit could not be recorded");
        int recovery_failed = db_tx_rollback_force() < 0;
        if (fs_write_file(installed_record_path, record_backup) < 0)
            recovery_failed = 1;
        if (fs_write_file(installed_files_path, files_backup) < 0)
            recovery_failed = 1;
        free(record_backup);
        free(files_backup);
        if (recovery_failed)
            ui_error("CRITICAL: removal recovery for %s was incomplete", name);
        return -1;
    }
    free(record_backup);
    free(files_backup);

    ui_success("Removed %s", name);
    return 0;
}

