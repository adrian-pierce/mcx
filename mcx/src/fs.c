#define _POSIX_C_SOURCE 200809L

#include "fs.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>

int fs_mkdir_p(const char *path, mode_t mode)
{
    char *pp = mem_strdup(path);
    if (!pp) return -1;
    char *sp = pp;
    int status = 0;

    for (; *sp == '/'; sp++) {}

    while (*sp) {
        char *next = strchr(sp, '/');
        if (next) {
            *next = '\0';
            if (mkdir(pp, mode) == -1 && errno != EEXIST) {
                status = -1;
                goto out;
            }
            *next = '/';
            sp = next + 1;
        } else {
            break;
        }
    }

    if (mkdir(pp, mode) == -1 && errno != EEXIST) {
        status = -1;
    }

out:
    free(pp);
    return status;
}

int fs_copy_file(const char *src, const char *dst)
{
    int fd_src = open(src, O_RDONLY);
    if (fd_src < 0) return -1;

    struct stat st;
    if (fstat(fd_src, &st) < 0) { close(fd_src); return -1; }
    mode_t mode = st.st_mode & 0777;

    /* O_NOFOLLOW: refuse to write through a symlink at the destination.
     * Prevents symlink-based arbitrary file overwrites. */
    int fd_dst = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode);
    if (fd_dst < 0) {
        if (errno == ELOOP || errno == EEXIST) {
            fprintf(stderr, "Refusing to copy over symlink: %s\n", dst);
        }
        close(fd_src);
        return -1;
    }

    char buf[4096];
    ssize_t nread;
    while ((nread = read(fd_src, buf, sizeof(buf))) > 0) {
        char *out_ptr = buf;
        ssize_t nwritten;
        do {
            nwritten = write(fd_dst, out_ptr, nread);
            if (nwritten >= 0) {
                nread -= nwritten;
                out_ptr += nwritten;
            } else if (errno != EINTR) {
                close(fd_src);
                close(fd_dst);
                return -1;
            }
        } while (nread > 0);
    }

    if (nread < 0) {
        close(fd_src);
        close(fd_dst);
        return -1;
    }

    close(fd_src);
    close(fd_dst);
    return 0;
}

void fs_remove_directory(const char *path)
{
    DIR *dp = opendir(path);
    if (!dp) return;

    struct dirent *entry;
    struct stat st;
    char full_path[PATH_MAX];

    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        if (lstat(full_path, &st) < 0) continue;

        if (S_ISDIR(st.st_mode)) {
            fs_remove_directory(full_path);
        } else {
            unlink(full_path);
        }
    }

    closedir(dp);
    rmdir(path);
}

int fs_file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int fs_dir_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

char *fs_read_file(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len < 0) { fclose(fp); return NULL; }

    char *buf = mem_alloc((size_t)len + 1);
    size_t read_len = fread(buf, 1, (size_t)len, fp);
    buf[read_len] = '\0';
    fclose(fp);
    return buf;
}

void fs_write_file(const char *path, const char *content)
{
    /* O_NOFOLLOW: refuse to write through a symlink. */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        fprintf(stderr, "Failed to open %s for writing: %s\n", path, strerror(errno));
        return;
    }
    ssize_t len = (ssize_t)strlen(content);
    ssize_t written = write(fd, content, (size_t)len);
    if (written < 0 || (size_t)written != (size_t)len) {
        fprintf(stderr, "Failed to write to %s: %s\n", path, strerror(errno));
    }
    close(fd);
}
