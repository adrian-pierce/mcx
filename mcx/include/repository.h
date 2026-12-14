#ifndef REPOSITORY_H
#define REPOSITORY_H

#include <stdbool.h>

typedef struct {
    char *name;
    char *version;
    int release;
    char *sha256;
} repo_pkg_t;

typedef struct {
    repo_pkg_t *packages;
    int count;
} repo_list_t;

bool repo_init(const char *config_path);

const char *repo_url(void);

repo_list_t *repo_list(void);

int repo_find(const char *name);

void repo_free(repo_list_t *list);

void repo_cleanup(void);

#endif
