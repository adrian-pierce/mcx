#ifndef DATABASE_H
#define DATABASE_H

#include <stdbool.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    char *path;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    time_t mtime;
    long mtime_nsec;
    int is_symlink;
} file_entry_t;

int db_init(const char *root);

const char *db_dir(void);

int db_install_record(const char *name, const char *version, int release,
                      const file_entry_t *entries, int count,
                      const char *pre_install, const char *post_install,
                      const char *pre_remove, const char *post_remove,
                      const char *depends);

char *db_get_dependents(const char *name);

int db_remove_record(const char *name);

int db_installed(const char *name);

bool db_version(const char *name, char *version_out, size_t vsize,
                int *release_out);

char **db_files(const char *name, int *count);

file_entry_t *db_file_entries(const char *name, int *count);

void free_file_entries(file_entry_t *entries, int count);

char **db_list(int *count);

char *db_owner(const char *path);

void db_cleanup(void);

void db_tx_begin(const char *operation, const char *pkg_name);

void db_tx_record(const char *path, const char *backup_path);

void db_tx_commit(void);

int db_tx_rollback(void);

int db_tx_rollback_force(void);

void db_tx_backup_dir(char *buf, size_t size, const char *pkg_name);

#endif
