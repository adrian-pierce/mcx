#define _POSIX_C_SOURCE 200809L

#include "repository.h"
#include "utils.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static repo_list_t repo_pkgs;

/* ------------------------------------------------------------------ */
/* TOML parsing for repository.toml                                   */
/* Format:                                                            */
/*   [[pkgname]]                                                      */
/*   version = "1.2.3"                                                */
/*   release = 1                                                      */
/*   sha256 = "..."                                                   */
/* ------------------------------------------------------------------ */

static char *trim_quotes(char *s)
{
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        return s + 1;
    }
    return s;
}

bool repo_init(const char *config_path)
{
    const char *path = config_path ? config_path : "./repository.toml";

    char *content = fs_read_file(path);
    if (!content) {
        fprintf(stderr, "Failed to read repository config %s: %s\n",
                path, strerror(errno));
        return false;
    }

    repo_pkgs.count = 0;
    int capacity = 10;
    repo_pkgs.packages = mem_alloc(capacity * sizeof(repo_pkg_t));

    repo_pkg_t *current = NULL;

    char *p = content;
    while (*p) {
        while (*p && (*p == ' ' || *p == '\t')) p++;

        if (p[0] == '[' && p[1] == '[') {
            p += 2;
            while (*p && (*p == ' ' || *p == '\t')) p++;

            char *start = p;
            while (*p && *p != ']' && *p != '\n') p++;
            if (*p == ']') {
                *p = '\0';
                p++;
                if (*p == ']') p++;

                char *name = trim_quotes(start);

                if (repo_pkgs.count >= capacity) {
                    capacity *= 2;
                    repo_pkgs.packages = mem_realloc(repo_pkgs.packages,
                                                     capacity * sizeof(repo_pkg_t));
                }

                current = &repo_pkgs.packages[repo_pkgs.count];
                current->name = mem_strdup(name);
                current->version = mem_strdup("");
                current->release = 0;
                current->sha256 = NULL;
                repo_pkgs.count++;
            }
        }

        if (strncmp(p, "version", 7) == 0 && p[7] == ' ') {
            const char *eq = p + 8;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                if (*eq == '"' || *eq == '\'') {
                    char quote = *eq++;
                    const char *end = strchr(eq, quote);
                    if (end && current) {
                        size_t vlen = (size_t)(end - eq);
                        free(current->version);
                        current->version = mem_alloc(vlen + 1);
                        memcpy(current->version, eq, vlen);
                        current->version[vlen] = '\0';
                    }
                }
            }
        }

        if (strncmp(p, "release", 7) == 0 && p[7] == ' ') {
            const char *eq = p + 8;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                if (current) current->release = atoi(eq);
            }
        }

        if (strncmp(p, "sha256", 6) == 0 && p[6] == ' ') {
            const char *eq = p + 7;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
                if (*eq == '"' || *eq == '\'') {
                    char quote = *eq++;
                    const char *end = strchr(eq, quote);
                    if (end && current) {
                        size_t vlen = (size_t)(end - eq);
                        free(current->sha256);
                        current->sha256 = mem_alloc(vlen + 1);
                        memcpy(current->sha256, eq, vlen);
                        current->sha256[vlen] = '\0';
                    }
                }
            }
        }

        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }

    free(content);
    return true;
}

const char *repo_url(void)
{
    return cfg_repo_url();
}

repo_list_t *repo_list(void)
{
    return &repo_pkgs;
}

int repo_find(const char *name)
{
    for (int i = 0; i < repo_pkgs.count; i++) {
        if (strcmp(repo_pkgs.packages[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

void repo_free(repo_list_t *list)
{
    (void)list;
    for (int i = 0; i < repo_pkgs.count; i++) {
        free(repo_pkgs.packages[i].name);
        free(repo_pkgs.packages[i].version);
        free(repo_pkgs.packages[i].sha256);
    }
    free(repo_pkgs.packages);
    repo_pkgs.packages = NULL;
    repo_pkgs.count = 0;
}

void repo_cleanup(void)
{
    repo_free(&repo_pkgs);
}
