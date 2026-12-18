#define _POSIX_C_SOURCE 200809L

#include "repository.h"
#include "utils.h"
#include "fs.h"
#include "toml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static repo_list_t repo_pkgs;

bool repo_init(const char *config_path) {
    const char *path = config_path ? config_path : "./repository.toml";

    char *content = fs_read_file(path);
    if (!content) {
        fprintf(stderr, "Failed to read repository config %s: %s\n",
                path, strerror(errno));
        return false;
    }

    repo_list_t parsed = {0};
    int capacity = 10;
    parsed.packages = mem_alloc((size_t)capacity * sizeof(repo_pkg_t));
    if (!parsed.packages) { free(content); return false; }
    memset(parsed.packages, 0, (size_t)capacity * sizeof(repo_pkg_t));

    repo_pkg_t *current = NULL;
    char *p = content;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        char saved = *p;
        *p = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (line[0] == '[' && line[1] == '[') {
            char *close = strstr(line + 2, "]]" );
            if (!close) goto parse_error;
            *close = '\0';
            const char *name_start = line + 2;
            while (*name_start == ' ' || *name_start == '\t') name_start++;
            char *name = NULL;
            if (*name_start == '"' || *name_start == '\'') {
                char temp[4096];
                if (snprintf(temp, sizeof(temp), "v=%s", name_start) >= (int)sizeof(temp))
                    goto parse_error;
                name = toml_get_string(temp, "v");
            } else name = mem_strdup(name_start);
            if (!name || !*name) { free(name); goto parse_error; }
            if (parsed.count == capacity) {
                int new_capacity = capacity * 2;
                repo_pkg_t *tmp = mem_realloc(parsed.packages,
                    (size_t)new_capacity * sizeof(*tmp));
                if (!tmp) { free(name); goto parse_error; }
                parsed.packages = tmp;
                memset(parsed.packages + capacity, 0,
                       (size_t)(new_capacity - capacity) * sizeof(*tmp));
                capacity = new_capacity;
            }
            current = &parsed.packages[parsed.count++];
            current->name = name;
            current->version = mem_strdup("");
            if (!current->version) goto parse_error;
        } else if (current) {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = '\0';
                char *key_end = line + strlen(line);
                while (key_end > line && (key_end[-1] == ' ' || key_end[-1] == '\t')) *--key_end = '\0';
                const char *value = eq + 1;
                while (*value == ' ' || *value == '\t') value++;
                if (strcmp(line, "version") == 0 || strcmp(line, "sha256") == 0) {
                    char *decoded = NULL;
                    char temp[4096];
                    snprintf(temp, sizeof(temp), "v=%s", value);
                    decoded = toml_get_string(temp, "v");
                    if (!decoded) goto parse_error;
                    char **field = strcmp(line, "version") == 0 ? &current->version : &current->sha256;
                    free(*field); *field = decoded;
                } else if (strcmp(line, "release") == 0) {
                    char *end = NULL;
                    errno = 0;
                    long release = strtol(value, &end, 10);
                    while (end && (*end == ' ' || *end == '\t' || *end == '\r')) end++;
                    if (errno || end == value || !end || (*end && *end != '#') || release < 0 || release > 2147483647L) goto parse_error;
                    current->release = (int)release;
                }
            }
        }
        *p = saved;
        if (*p == '\n') p++;
    }

    free(content);
    repo_cleanup();
    repo_pkgs = parsed;
    return true;
parse_error:
    free(content);
    repo_free(&parsed);
    fprintf(stderr, "Invalid repository TOML in %s\n", path);
    return false;
}

const char *repo_url(void) {
    return cfg_repo_url();
}

repo_list_t *repo_list(void) {
    return &repo_pkgs;
}

int repo_find(const char *name) {
    for (int i = 0; i < repo_pkgs.count; i++) {
        if (strcmp(repo_pkgs.packages[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

void repo_free(repo_list_t *list) {
    if (!list) return;
    for (int i = 0; i < list->count; i++) {
        free(list->packages[i].name);
        free(list->packages[i].version);
        free(list->packages[i].sha256);
    }
    free(list->packages);
    list->packages = NULL;
    list->count = 0;
}

void repo_cleanup(void) {
    repo_free(&repo_pkgs);
}
