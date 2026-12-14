#ifndef PACKAGE_H
#define PACKAGE_H

#include <stdbool.h>

/* Package metadata parsed from metadata.toml inside an .mcx archive. */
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

    /* Hook scripts from metadata.toml. */
    char *pre_install;
    char *post_install;
    char *pre_remove;
    char *post_remove;
} pkg_meta_t;

/* Install a package by name (resolves filename from the repository).
 * If noconfirm is non-zero, skip the interactive confirmation prompt. */
int mcx_install(const char *name, int noconf);

/* Install a package directly from a local .mcx archive path (no repo lookup).
 * Used by `mcx install --from-archive <file>`. */
int pkg_do_install(const char *archive_path);

/* Remove an installed package by name.
 * If noconfirm is non-zero, skip the interactive confirmation prompt. */
int mcx_remove(const char *name, int noconf);

/* Show installed package information. */
int mcx_query(const char *name);

/* List files owned by a package. */
int mcx_files(const char *name);

/* Show which package owns a file. */
int mcx_owns(const char *path);

/* Show package information from the repository. */
int mcx_search(const char *name);

/* Update the repository and all installed packages. */
int mcx_update(void);

/* Rollback the last failed transaction. */
int mcx_rollback(void);

/* Clean the package cache. */
int mcx_clean(void);

/* Build a .mcx package from a shell script using bwrap sandboxing.
 * The script receives $SRCDIR and $PKGDIR in its environment and generates
 * $PKGDIR/metadata.toml itself. mcx build only validates and packages. */
int mcx_build(const char *script_path, int keep_workdir, int no_sandbox,
              int add_to_repo, const char *work_dir, int noconf);

#endif /* PACKAGE_H */
