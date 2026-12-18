#ifndef PACKAGE_H
#define PACKAGE_H

#include <stdbool.h>

typedef struct {
    char *name;
    char *version;
    int release;
    char *description;
    char *license;
    char **dependencies;
    int dep_count;
    char **conflicts;
    int conflict_count;

    char *pre_install;
    char *post_install;
    char *pre_remove;
    char *post_remove;
} pkg_meta_t;

int mcx_install(const char *name, int noconf);

int pkg_do_install(const char *archive_path, int noconfirm);

int mcx_remove(const char *name, int noconf);

int mcx_query(const char *name);

int mcx_files(const char *name);

int mcx_owns(const char *path);

int mcx_search(const char *name);

int mcx_update(int noconfirm);

int mcx_rollback(void);

int mcx_clean(void);

int mcx_build(const char *script_path, int keep_workdir, int no_sandbox,
              int add_to_repo, const char *work_dir, int noconf);

#endif
