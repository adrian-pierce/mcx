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

int pkg_parse_metadata(const char *extract_dir, pkg_meta_t *meta) {
    memset(meta, 0, sizeof(*meta));
    char metadata_path[PATH_MAX];
    snprintf(metadata_path, sizeof(metadata_path), "%s/metadata.toml", extract_dir);

    char *content = fs_read_file(metadata_path);
    if (!content) {
        fprintf(stderr, "Failed to read metadata.toml\n");
        return -1;
    }

    meta->name = toml_get_string(content, "name");
    meta->version = toml_get_string(content, "version");
    meta->description = toml_get_string(content, "description");
    meta->license = toml_get_string(content, "license");

    int release_found = 0;
    const char *rp = content;
    while (*rp) {
        while (*rp == ' ' || *rp == '\t') rp++;
        if (strncmp(rp, "release", 7) == 0 &&
            (rp[7] == ' ' || rp[7] == '\t' || rp[7] == '=')) {
            const char *eq = rp + 7;
            while (*eq == ' ' || *eq == '\t') eq++;
            if (*eq == '=') {
                eq++;
                while (*eq == ' ' || *eq == '\t') eq++;
                if (*eq == '"' || *eq == '\'') eq++;
                const char *end = eq;
                while (*end >= '0' && *end <= '9') end++;
                if (end > eq && (*end == '\0' || *end == '\n' ||
                                 *end == '\r' || *end == '"' || *end == '\'' ||
                                 *end == ' ' || *end == '\t')) {
                    char number[32];
                    size_t n = (size_t)(end - eq);
                    if (n < sizeof(number)) {
                        memcpy(number, eq, n);
                        number[n] = '\0';
                        char *number_end = NULL;
                        long parsed = strtol(number, &number_end, 10);
                        if (*number_end == '\0' && parsed <= INT_MAX) {
                            meta->release = (int)parsed;
                            release_found = 1;
                        }
                    }
                }
                break;
            }
        }
        while (*rp && *rp != '\n') rp++;
        if (*rp == '\n') rp++;
    }

    meta->dep_count = toml_get_array(content, "dependencies", &meta->dependencies);
    meta->conflict_count = toml_get_array(content, "conflicts", &meta->conflicts);

    meta->pre_install = toml_get_string(content, "pre-install");
    meta->post_install = toml_get_string(content, "post-install");
    meta->pre_remove = toml_get_string(content, "pre-remove");
    meta->post_remove = toml_get_string(content, "post-remove");

    free(content);
    if (!release_found || meta->dep_count < 0 || meta->conflict_count < 0)
        return -1;
    return 0;
}

static int pkg_valid_identifier(const char *value) {
    if (!value || !*value || strcmp(value, ".") == 0 ||
        strcmp(value, "..") == 0)
        return 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (!( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
               (*p >= '0' && *p <= '9') || *p == '+' || *p == '_' ||
               *p == '.' || *p == '-'))
            return 0;
    }
    return 1;
}

static int pkg_valid_release(int release) {
    return release >= 0;
}

int pkg_validate_metadata(const pkg_meta_t *meta) {
    if (!pkg_valid_identifier(meta->name) ||
        !pkg_valid_identifier(meta->version) || !pkg_valid_release(meta->release)) {
        ui_error("metadata must contain a safe name, version, and non-negative release");
        return -1;
    }
    for (int i = 0; i < meta->dep_count; i++) {
        if (!pkg_valid_identifier(meta->dependencies[i])) {
            ui_error("invalid dependency name in package metadata");
            return -1;
        }
    }
    for (int i = 0; i < meta->conflict_count; i++) {
        if (!pkg_valid_identifier(meta->conflicts[i])) {
            ui_error("invalid conflict name in package metadata");
            return -1;
        }
    }
    return 0;
}

static const char *dependency_stack[128];
static size_t dependency_stack_len;

int pkg_resolve_dependencies(const pkg_meta_t *meta, int noconfirm) {
    if (dependency_stack_len >= sizeof(dependency_stack) / sizeof(dependency_stack[0])) {
        ui_error("dependency nesting exceeds the supported limit");
        return -1;
    }
    for (size_t i = 0; i < dependency_stack_len; i++) {
        if (strcmp(dependency_stack[i], meta->name) == 0) {
            ui_error("dependency cycle detected at %s", meta->name);
            return -1;
        }
    }

    dependency_stack[dependency_stack_len++] = meta->name;
    int result = 0;
    for (int i = 0; i < meta->dep_count; i++) {
        const char *dep = meta->dependencies[i];
        if (db_installed(dep)) continue;
        ui_info("Installing dependency %s for %s", dep, meta->name);
        if (mcx_install(dep, noconfirm) < 0) {
            ui_error("Could not install dependency %s required by %s",
                     dep, meta->name);
            result = -1;
            break;
        }
    }
    dependency_stack_len--;
    return result;
}

void pkg_free_meta(pkg_meta_t *meta) {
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

int pkg_check_deps(pkg_meta_t *meta) {
    for (int i = 0; i < meta->dep_count; i++) {
        if (!db_installed(meta->dependencies[i])) {
          ui_error("dependency not satisfied: %s", meta->dependencies[i]);
          return -1;
        }
    }
    return 0;
}

int pkg_check_conflicts(pkg_meta_t *meta) {
    for (int i = 0; i < meta->conflict_count; i++) {
        if (db_installed(meta->conflicts[i])) {
          ui_error("conflicting package installed: %s", meta->conflicts[i]);
          return -1;
        }
    }
    return 0;
}

