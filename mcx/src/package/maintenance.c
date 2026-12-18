#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "package.h"
#include "database.h"
#include "utils.h"
#include "fs.h"
#include "toml.h"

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

int mcx_rollback(void) {
    return db_tx_rollback();
}

int mcx_clean(void) {
    const char *cache_dir = cfg_cache_dir();

    DIR *dp = opendir(cache_dir);
    if (!dp) return 0;

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", cache_dir, entry->d_name);

        struct stat st;
        if (lstat(full, &st) < 0) continue;

        if (S_ISDIR(st.st_mode)) {
            fs_remove_directory(full);
        } else {
            unlink(full);
        }
    }
    closedir(dp);

    ui_success("Package cache cleaned.");
    return 0;
}

