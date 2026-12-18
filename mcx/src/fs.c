#define _GNU_SOURCE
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
#include <time.h>
#include <sys/syscall.h>
#include <linux/openat2.h>
#include <stdint.h>

int fs_mkdir_p(const char *path, mode_t mode) {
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

int fs_copy_file(const char *src, const char *dst) {
    int fd_src = open(src, O_RDONLY);
    if (fd_src < 0) return -1;

    struct stat st;
    if (fstat(fd_src, &st) < 0) { close(fd_src); return -1; }
    mode_t mode = st.st_mode & 07777;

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

    if (fchown(fd_dst, st.st_uid, st.st_gid) < 0) {
        struct stat dst_st;
        if (errno != EPERM || fstat(fd_dst, &dst_st) < 0 ||
            dst_st.st_uid != st.st_uid || dst_st.st_gid != st.st_gid) {
            close(fd_src);
            close(fd_dst);
            return -1;
        }
    }
    if (fchmod(fd_dst, mode) < 0) {
        close(fd_src);
        close(fd_dst);
        return -1;
    }
    struct timespec times[2] = { st.st_atim, st.st_mtim };
    if (futimens(fd_dst, times) < 0) {
        close(fd_src);
        close(fd_dst);
        return -1;
    }

    int result = 0;
    if (close(fd_src) < 0) result = -1;
    if (close(fd_dst) < 0) result = -1;
    return result;
}

int fs_copy_entry(const char *src, const char *dst) {
    struct stat st;
    if (lstat(src, &st) < 0) return -1;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlink(src, target, sizeof(target) - 1);
        if (n < 0) return -1;
        target[n] = '\0';
        if (unlink(dst) < 0 && errno != ENOENT) return -1;
        return symlink(target, dst);
    }
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (unlink(dst) < 0 && errno != ENOENT) return -1;
    return fs_copy_file(src, dst);
}

static int fs_root_rel(const char *path, char *rel, size_t size) {
    const char *root = cfg_root();
    size_t n = strlen(root);
    if (strncmp(path, root, n) != 0 ||
        (strcmp(root, "/") != 0 && path[n] != '/' && path[n] != '\0')) {
        errno = EXDEV;
        return -1;
    }
    const char *p = path + n;
    while (*p == '/') p++;
    if (strlen(p) >= size) { errno = ENAMETOOLONG; return -1; }
    for (const char *q = p; *q; q++) {
        if (*q == '\\' || (*q == '.' && (q == p || q[-1] == '/') &&
            (q[1] == '/' || q[1] == '\0')) ||
            (*q == '.' && q[1] == '.' && (q == p || q[-1] == '/') &&
             (q[2] == '/' || q[2] == '\0'))) {
            errno = EINVAL;
            return -1;
        }
    }
    memcpy(rel, p, strlen(p) + 1);
    return 0;
}

static int fs_root_open(int root_fd, const char *rel, int flags, mode_t mode) {
    struct open_how how = {
        .flags = (uint64_t)flags,
        .mode = mode,
        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2, root_fd, rel[0] ? rel : ".",
                        &how, sizeof(how));
}

static int fs_root_parent(int root_fd, const char *rel,
                          char *leaf, size_t leaf_size) {
    char copy[PATH_MAX];
    if (!rel[0] || strlen(rel) >= sizeof(copy)) { errno = EINVAL; return -1; }
    snprintf(copy, sizeof(copy), "%s", rel);
    char *slash = strrchr(copy, '/');
    if (!slash) {
        if (strlen(copy) >= leaf_size) { errno = ENAMETOOLONG; return -1; }
        strcpy(leaf, copy);
        return dup(root_fd);
    }
    *slash = '\0';
    if (strlen(slash + 1) >= leaf_size) { errno = ENAMETOOLONG; return -1; }
    strcpy(leaf, slash + 1);
    return fs_root_open(root_fd, copy, O_RDONLY | O_DIRECTORY, 0);
}

int fs_root_remove(const char *path, int directory) {
    char rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (fs_root_rel(path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(cfg_root(), O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = fs_root_parent(root_fd, rel, leaf, sizeof(leaf));
    if (parent_fd < 0) { close(root_fd); return -1; }
    int result = unlinkat(parent_fd, leaf, directory ? AT_REMOVEDIR : 0);
    int saved = errno;
    close(parent_fd); close(root_fd); errno = saved;
    return result;
}

int fs_root_mkdir(const char *path, mode_t mode) {
    char rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (fs_root_rel(path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(cfg_root(), O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = fs_root_parent(root_fd, rel, leaf, sizeof(leaf));
    if (parent_fd < 0) { close(root_fd); return -1; }
    int result = mkdirat(parent_fd, leaf, mode);
    if (result < 0 && errno == EEXIST) {
        result = 0;
    } else if (result == 0) {
        int dir_fd = fs_root_open(root_fd, rel, O_RDONLY | O_DIRECTORY, 0);
        if (dir_fd < 0) result = -1;
        else {
            result = fchmod(dir_fd, mode & 07777);
            close(dir_fd);
        }
    }
    int saved = errno;
    close(parent_fd); close(root_fd); errno = saved;
    return result;
}

int fs_root_copy_entry(const char *src, const char *dst) {
    char src_rel[PATH_MAX], dst_rel[PATH_MAX], dst_leaf[NAME_MAX + 1];
    if (fs_root_rel(src, src_rel, sizeof(src_rel)) < 0 ||
        fs_root_rel(dst, dst_rel, sizeof(dst_rel)) < 0) return -1;
    int root_fd = open(cfg_root(), O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int src_fd = fs_root_open(root_fd, src_rel, O_PATH | O_NOFOLLOW, 0);
    if (src_fd < 0) { close(root_fd); return -1; }
    struct stat st;
    if (fstat(src_fd, &st) < 0) { close(src_fd); close(root_fd); return -1; }
    int dst_parent = fs_root_parent(root_fd, dst_rel, dst_leaf,
                                    sizeof(dst_leaf));
    if (dst_parent < 0) { close(src_fd); close(root_fd); return -1; }
    (void)unlinkat(dst_parent, dst_leaf, 0);

    int result = -1;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlinkat(src_fd, "", target, sizeof(target) - 1);
        if (n >= 0) {
            target[n] = '\0';
            result = symlinkat(target, dst_parent, dst_leaf);
        }
    } else if (S_ISREG(st.st_mode)) {
        int in = fs_root_open(root_fd, src_rel, O_RDONLY | O_NOFOLLOW, 0);
        int out = openat(dst_parent, dst_leaf,
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         st.st_mode & 07777);
        if (in >= 0 && out >= 0) {
            char buffer[16384];
            int failed = 0;
            for (;;) {
                ssize_t n = read(in, buffer, sizeof(buffer));
                if (n == 0) break;
                if (n < 0) {
                    if (errno == EINTR) continue;
                    failed = 1; break;
                }
                size_t off = 0;
                while (off < (size_t)n) {
                    ssize_t wrote = write(out, buffer + off, (size_t)n - off);
                    if (wrote < 0 && errno == EINTR) continue;
                    if (wrote <= 0) { failed = 1; break; }
                    off += (size_t)wrote;
                }
                if (failed) break;
            }
            if (!failed && fchown(out, st.st_uid, st.st_gid) < 0) {
                struct stat actual;
                if (errno != EPERM || fstat(out, &actual) < 0 ||
                    actual.st_uid != st.st_uid || actual.st_gid != st.st_gid)
                    failed = 1;
            }
            if (!failed && fchmod(out, st.st_mode & 07777) < 0) failed = 1;
            struct timespec times[2] = { st.st_atim, st.st_mtim };
            if (!failed && futimens(out, times) < 0) failed = 1;
            if (!failed && fsync(out) < 0) failed = 1;
            result = failed ? -1 : 0;
        }
        if (in >= 0) close(in);
        if (out >= 0) close(out);
    } else {
        errno = EINVAL;
    }
    int saved = errno;
    close(dst_parent); close(src_fd); close(root_fd); errno = saved;
    return result;
}

void fs_remove_directory(const char *path) {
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

int fs_file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int fs_dir_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

char *fs_read_file(const char *path) {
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

int fs_write_file(const char *path, const char *content) {
    char tmp_path[PATH_MAX];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path) >=
        (int)sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        fprintf(stderr, "Failed to create temporary file for %s: %s\n",
                path, strerror(errno));
        return -1;
    }
    (void)fchmod(fd, 0644);
    size_t len = strlen(content);
    size_t offset = 0;
    while (offset < len) {
        ssize_t written = write(fd, content + offset, len - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            fprintf(stderr, "Failed to write to %s: %s\n", path,
                    written == 0 ? "short write" : strerror(errno));
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        offset += (size_t)written;
    }
    if (fsync(fd) < 0) {
        fprintf(stderr, "Failed to sync %s: %s\n", path, strerror(errno));
        close(fd);
        unlink(tmp_path);
        return -1;
    }
    if (close(fd) < 0) {
        fprintf(stderr, "Failed to close %s: %s\n", path, strerror(errno));
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) < 0) {
        fprintf(stderr, "Failed to replace %s: %s\n", path, strerror(errno));
        unlink(tmp_path);
        return -1;
    }
    return 0;
}
