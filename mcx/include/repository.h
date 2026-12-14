#ifndef REPOSITORY_H
#define REPOSITORY_H

#include <stdbool.h>

/* Available package entry from repository.toml. */
typedef struct {
    char *name;
    char *version;
    int release;
    char *sha256;
} repo_pkg_t;

/* Repository package list. */
typedef struct {
    repo_pkg_t *packages;
    int count;
} repo_list_t;

/* Initialize repository: load repository.toml and build the package list. */
bool repo_init(const char *config_path);

/* Get the hardcoded repository URL. */
const char *repo_url(void);

/* Get the list of available packages from repository.toml. */
repo_list_t *repo_list(void);

/* Find a package by name; returns its index, or -1 if not found. */
int repo_find(const char *name);

/* Free the repository package list. */
void repo_free(repo_list_t *list);

/* Cleanup repository state. */
void repo_cleanup(void);

#endif /* REPOSITORY_H */
