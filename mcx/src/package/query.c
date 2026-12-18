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

int mcx_query(const char *name) {
    if (!db_installed(name)) {
      ui_error("package %s is not installed", name);
      return -1;
    }

    char pkg_path[PATH_MAX];
    snprintf(pkg_path, sizeof(pkg_path), "%s/installed/%s", db_dir(), name);

    char *content = fs_read_file(pkg_path);
    if (!content) {
      ui_error("Failed to read package record for %s", name);
      return -1;
    }

    printf("%s", content);
    free(content);
    return 0;
}

int mcx_files(const char *name) {
    if (!db_installed(name)) {
      ui_error("package %s is not installed", name);
      return -1;
    }

    int count = 0;
    char **files = db_files(name, &count);

    for (int i = 0; i < count; i++) {
      printf("  %s\n", files[i]);
    }

    str_free_array(files, count);
    return 0;
}

int mcx_owns(const char *path) {
    char *owner = db_owner(path);
    if (!owner) {
      ui_warning("No package owns %s", path);
      return -1;
    }

    ui_info("%s is owned by %s", path, owner);
    free(owner);
    return 0;
}

int mcx_search(const char *name) {
    repo_list_t *list = repo_list();
    int idx = repo_find(name);
    if (idx < 0) {
      ui_error("package '%s' not found in repository", name);
      return -1;
    }

    repo_pkg_t *pkg = &list->packages[idx];
    ui_section("Repository package");
    ui_info("  Name:    %s", pkg->name);
    ui_info("  Version: %s", pkg->version);
    ui_info("  Release: %d", pkg->release);
    ui_info("  File:    %s-%s-%d.mcx", pkg->name, pkg->version, pkg->release);
    ui_info("  URL:     %s/releases/download/x86_64/%s-%s-%d.mcx", repo_url(), pkg->name,
            pkg->version, pkg->release);
    if (pkg->sha256 && pkg->sha256[0]) {
      ui_info("  SHA-256: %s", pkg->sha256);
    }

    return 0;
}

static int pkg_refresh_repository(const char *repo_path) {
    char temp_path[PATH_MAX * 2];
    if (snprintf(temp_path, sizeof(temp_path), "%s.tmp.XXXXXX", repo_path) >=
        (int)sizeof(temp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemp(temp_path);
    if (fd < 0) return -1;
    if (close(fd) < 0) {
        unlink(temp_path);
        return -1;
    }

    if (download_file(cfg_repo_index_url(), temp_path) != 0) {
        unlink(temp_path);
        return -1;
    }
    if (!repo_init(temp_path)) {
        unlink(temp_path);
        return -1;
    }
    if (rename(temp_path, repo_path) < 0) {
        unlink(temp_path);
        return -1;
    }
    return 0;
}

int mcx_update(int noconfirm) {
  int update_failed = 0;
  ui_step("Updating repository...");

  const char *cache_dir = cfg_cache_dir();
  char repo_path[PATH_MAX * 2];
  snprintf(repo_path, sizeof(repo_path), "%s/repository.toml", cache_dir);

  ui_download_start("Refreshing repository index");
  int refresh_result = pkg_refresh_repository(repo_path);
  ui_download_stop();
  if (refresh_result < 0) {
    ui_error("Could not refresh repository index; keeping the previous copy");
    return -1;
  }

    int count = 0;
    char **installed = db_list(&count);

    if (count == 0) {
      ui_info("No installed packages to update.");
      str_free_array(installed, count);
      return 0;
    }

    ui_info("Checking %d installed package(s) for updates...", count);

    repo_list_t *repo = repo_list();

    for (int i = 0; i < count; i++) {
        const char *name = installed[i];

        char cur_version[64] = "";
        int cur_release = 0;
        if (!db_version(name, cur_version, sizeof(cur_version), &cur_release)) {
          ui_warning("could not read version for %s, skipping", name);
          continue;
        }

        int idx = repo_find(name);
        if (idx < 0) {
          ui_info("  %s: not in repository anymore, skipping", name);
          continue;
        }

        repo_pkg_t *rpkg = &repo->packages[idx];

        if (pkg_version_compare(cur_version, rpkg->version) == 0 &&
            cur_release == rpkg->release) {
          ui_success("  %s: already up to date (%s-%d)", name, rpkg->version,
                     rpkg->release);
          continue;
        }

        ui_step("  %s: updating %s-%d -> %s-%d", name, cur_version, cur_release,
                rpkg->version, rpkg->release);

        char pkg_path[PATH_MAX];
        snprintf(pkg_path, sizeof(pkg_path), "%s/installed/%s", db_dir(), name);
        char *old_record = fs_read_file(pkg_path);

        char files_path[PATH_MAX];
        snprintf(files_path, sizeof(files_path), "%s/files/%s", db_dir(), name);
        char *old_files = fs_read_file(files_path);

        char journal_path[PATH_MAX];
        snprintf(journal_path, sizeof(journal_path), "%s/tx/journal", db_dir());
    if (!old_record || !old_files) {
            ui_error("Cannot safely update %s: installed metadata is incomplete", name);
            update_failed = 1;
            free(old_record);
            free(old_files);
            continue;
        }

        if (mcx_remove(name, 1) != 0) {
          ui_warning("failed to remove %s, skipping update", name);
          update_failed = 1;
          free(old_record);
          free(old_files);
          continue;
        }

        char *remove_journal = fs_read_file(journal_path);
        if (!remove_journal) {
            ui_error("Cannot safely recover %s: removal journal is missing", name);
            update_failed = 1;
            free(old_record);
            free(old_files);
            continue;
        }

        if (mcx_install(name, noconfirm) != 0) {
          ui_error("failed to install updated %s", name);
          int recovery_failed = 0;
          if (fs_write_file(journal_path, remove_journal) < 0) recovery_failed = 1;
          if (db_tx_rollback_force() < 0) recovery_failed = 1;
          if (fs_write_file(pkg_path, old_record) < 0) recovery_failed = 1;
          if (fs_write_file(files_path, old_files) < 0) recovery_failed = 1;
          free(remove_journal);
          free(old_record);
          free(old_files);
          if (recovery_failed)
              ui_error("CRITICAL: automatic recovery of %s was incomplete", name);
          else
              ui_warning("restored %s after failed update", name);
          update_failed = 1;
            continue;
        }

        free(old_record);
        free(old_files);
        free(remove_journal);
    }

    str_free_array(installed, count);

    if (update_failed) {
        ui_warning("Update finished with one or more failures");
        return -1;
    }
    ui_success("Update complete.");
    return 0;
}

