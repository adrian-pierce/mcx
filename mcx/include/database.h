#ifndef DATABASE_H
#define DATABASE_H

#include <stdbool.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>

/* File manifest entry with stat info for modification detection.
 * Format on disk: mode|uid|gid|mtime|mtime_nsec|is_symlink|path
 * (path is last so pipe characters in filenames are safe) */
typedef struct {
    char *path;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    time_t mtime;
    long mtime_nsec;
    int is_symlink;
} file_entry_t;

/* Initialize the package database at the install root. */
int db_init(const char *root);

/* Get the database directory path. */
const char *db_dir(void);

/* Record a package as installed with full file metadata and hook scripts.
 * Hook scripts may be NULL if not present. depends is a comma-separated
 * list of dependency names, or NULL if none. */
int db_install_record(const char *name, const char *version, int release,
                      const file_entry_t *entries, int count,
                      const char *pre_install, const char *post_install,
                      const char *pre_remove, const char *post_remove,
                      const char *depends);

/* Get a comma-separated list of packages that depend on the given package.
 * Returns a newly allocated string (caller frees), or NULL if none. */
char *db_get_dependents(const char *name);

/* Remove a package record from the database. */
int db_remove_record(const char *name);

/* Check if a package is installed. */
int db_installed(const char *name);

/* Get the version and release of an installed package. */
bool db_version(const char *name, char *version_out, size_t vsize,
                int *release_out);

/* Get the file manifest paths for an installed package. */
char **db_files(const char *name, int *count);

/* Get file entries for a package (with stat info). */
file_entry_t *db_file_entries(const char *name, int *count);
void free_file_entries(file_entry_t *entries, int count);

/* Get all installed package names. */
char **db_list(int *count);

/* Check if a file is owned by some package; returns the package name. */
char *db_owner(const char *path);

/* Cleanup database state. */
void db_cleanup(void);

/* ------------------------------------------------------------------ */
/* Transaction journal                                                */
/* ------------------------------------------------------------------ */

void db_tx_begin(const char *operation, const char *pkg_name);
void db_tx_record(const char *path, const char *backup_path);
void db_tx_commit(void);
int db_tx_rollback(void);
/* Force rollback even if journal status is "completed" or headers missing. */
int db_tx_rollback_force(void);
void db_tx_backup_dir(char *buf, size_t size, const char *pkg_name);

#endif /* DATABASE_H */
