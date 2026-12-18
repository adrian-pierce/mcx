#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "package.h"
#include "database.h"
#include "repository.h"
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

#include "internal.h"

static int pkg_root_relative(const char *root, const char *path,
                             char *relative, size_t size) {
    size_t n = strlen(root);
    if (strncmp(root, path, n) != 0 ||
        (strcmp(root, "/") != 0 && path[n] != '/' && path[n] != '\0')) {
        errno = EXDEV;
        return -1;
    }
    const char *p = path + n;
    while (*p == '/') p++;
    if (strlen(p) >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (const char *q = p; *q; q++) {
        if (*q == '\\' || (*q == '.' && (q == p || q[-1] == '/') &&
            (q[1] == '/' || q[1] == '\0')) ||
            (*q == '.' && q[1] == '.' && (q == p || q[-1] == '/') &&
             (q[2] == '/' || q[2] == '\0'))) {
            errno = EINVAL;
            return -1;
        }
    }
    memcpy(relative, p, strlen(p) + 1);
    return 0;
}

static int pkg_openat2(int root_fd, const char *relative, int flags,
                       mode_t mode) {
    struct open_how how = {
        .flags = (uint64_t)flags,
        .mode = mode,
        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2, root_fd,
                        relative[0] ? relative : ".", &how, sizeof(how));
}

static int pkg_root_parent_fd(int root_fd, const char *relative,
                              char *leaf, size_t leaf_size, int create) {
    if (!relative[0] || strlen(relative) >= PATH_MAX) {
        errno = EINVAL;
        return -1;
    }
    char work[PATH_MAX];
    snprintf(work, sizeof(work), "%s", relative);
    char *last = strrchr(work, '/');
    const char *parent = ".";
    if (last) {
        *last = '\0';
        parent = work;
        const char *name = last + 1;
        if (strlen(name) >= leaf_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(leaf, name);
    } else {
        if (strlen(work) >= leaf_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(leaf, work);
        return dup(root_fd);
    }

    if (create) {
        char prefix[PATH_MAX];
        size_t prefix_len = 0;
        const char *p = parent;
        while (*p) {
            const char *slash = strchr(p, '/');
            size_t component_len = slash ? (size_t)(slash - p) : strlen(p);
            if (prefix_len) prefix[prefix_len++] = '/';
            memcpy(prefix + prefix_len, p, component_len);
            prefix_len += component_len;
            prefix[prefix_len] = '\0';
            int fd = pkg_openat2(root_fd, prefix, O_PATH | O_DIRECTORY, 0);
            if (fd < 0 && errno == ENOENT) {
                char *last_slash = strrchr(prefix, '/');
                char component[NAME_MAX + 1];
                const char *parent_prefix = ".";
                if (last_slash) {
                    *last_slash = '\0';
                    parent_prefix = prefix;
                    snprintf(component, sizeof(component), "%s", last_slash + 1);
                    *last_slash = '/';
                } else {
                    snprintf(component, sizeof(component), "%s", prefix);
                }
                int pfd = pkg_openat2(root_fd, parent_prefix,
                                      O_RDONLY | O_DIRECTORY, 0);
                if (pfd < 0) return -1;
                if (mkdirat(pfd, component, 0755) < 0 && errno != EEXIST) {
                    close(pfd);
                    return -1;
                }
                close(pfd);
                fd = pkg_openat2(root_fd, prefix, O_PATH | O_DIRECTORY, 0);
            }
            if (fd < 0) return -1;
            close(fd);
            if (!slash) break;
            p = slash + 1;
        }
    }
    return pkg_openat2(root_fd, parent, O_RDONLY | O_DIRECTORY, 0);
}

int pkg_root_stat(const char *root, const char *path,
                  struct stat *st, int nofollow) {
    char rel[PATH_MAX];
    if (pkg_root_relative(root, path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(root, O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int fd = pkg_openat2(root_fd, rel,
                         O_PATH | (nofollow ? O_NOFOLLOW : 0), 0);
    int saved = errno;
    close(root_fd);
    if (fd < 0) { errno = saved; return -1; }
    int result = fstat(fd, st);
    saved = errno;
    close(fd);
    errno = saved;
    return result;
}

int pkg_root_mkdir(const char *root, const char *path, mode_t mode) {
    char rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (pkg_root_relative(root, path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(root, O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = pkg_root_parent_fd(root_fd, rel, leaf, sizeof(leaf), 1);
    if (parent_fd < 0) { close(root_fd); return -1; }
    int result = mkdirat(parent_fd, leaf, mode);
    if (result < 0 && errno == EEXIST) {
        int fd = pkg_openat2(root_fd, rel, O_RDONLY | O_DIRECTORY, 0);
        if (fd >= 0) {
            result = 0;
            close(fd);
        } else result = -1;
    } else if (result == 0) {
        int fd = pkg_openat2(root_fd, rel, O_RDONLY | O_DIRECTORY, 0);
        if (fd < 0) result = -1;
        else {
            result = fchmod(fd, mode & 07777);
            close(fd);
        }
    }
    int saved = errno;
    close(parent_fd);
    close(root_fd);
    errno = saved;
    return result;
}

int pkg_root_mkdirs(const char *root, const char *path, mode_t mode) {
    char rel[PATH_MAX];
    if (pkg_root_relative(root, path, rel, sizeof(rel)) < 0) return -1;
    for (char *p = rel; *p; p++) {
        if (*p != '/') continue;
        char saved = *p;
        *p = '\0';
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, rel);
        if (pkg_root_mkdir(root, full, mode) < 0) return -1;
        *p = saved;
    }
    return pkg_root_mkdir(root, path, mode);
}

int pkg_root_unlink(const char *root, const char *path, int directory) {
    char rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (pkg_root_relative(root, path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(root, O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = pkg_root_parent_fd(root_fd, rel, leaf, sizeof(leaf), 0);
    if (parent_fd < 0) { close(root_fd); return -1; }
    int result = unlinkat(parent_fd, leaf, directory ? AT_REMOVEDIR : 0);
    int saved = errno;
    close(parent_fd);
    close(root_fd);
    errno = saved;
    return result;
}

int pkg_root_copy_file(const char *root, const char *src, const char *dst) {
    char rel[PATH_MAX], src_rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (pkg_root_relative(root, dst, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(root, O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = pkg_root_parent_fd(root_fd, rel, leaf, sizeof(leaf), 1);
    if (parent_fd < 0) { close(root_fd); return -1; }
    int src_fd;
    if (pkg_root_relative(root, src, src_rel, sizeof(src_rel)) == 0)
        src_fd = pkg_openat2(root_fd, src_rel, O_RDONLY | O_NOFOLLOW, 0);
    else
        src_fd = open(src, O_RDONLY | O_NOFOLLOW);
    if (src_fd < 0) { close(parent_fd); close(root_fd); return -1; }
    struct stat st;
    if (fstat(src_fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(src_fd); close(parent_fd); close(root_fd);
        errno = EINVAL;
        return -1;
    }
    int dst_fd = openat(parent_fd, leaf,
                        O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                        st.st_mode & 07777);
    if (dst_fd < 0) {
        close(src_fd); close(parent_fd); close(root_fd);
        return -1;
    }
    char buffer[16384];
    int failed = 0;
    for (;;) {
        ssize_t n = read(src_fd, buffer, sizeof(buffer));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            failed = 1; break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t wrote = write(dst_fd, buffer + off, (size_t)n - off);
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) { failed = 1; break; }
            off += (size_t)wrote;
        }
        if (failed) break;
    }
    if (!failed && fchown(dst_fd, st.st_uid, st.st_gid) < 0) {
        struct stat dst_st;
        if (errno != EPERM || fstat(dst_fd, &dst_st) < 0 ||
            dst_st.st_uid != st.st_uid || dst_st.st_gid != st.st_gid)
            failed = 1;
    }
    if (!failed && (fchmod(dst_fd, st.st_mode & 07777) < 0)) failed = 1;
    struct timespec times[2] = { st.st_atim, st.st_mtim };
    if (!failed && futimens(dst_fd, times) < 0) failed = 1;
    if (fsync(dst_fd) < 0) failed = 1;
    if (close(dst_fd) < 0) failed = 1;
    close(src_fd); close(parent_fd); close(root_fd);
    return failed ? -1 : 0;
}

int pkg_root_copy_entry(const char *root, const char *src, const char *dst) {
    struct stat st;
    if (pkg_root_stat(root, src, &st, 1) < 0) return -1;
    if (S_ISLNK(st.st_mode)) {
        char src_rel[PATH_MAX], src_leaf[NAME_MAX + 1];
        if (pkg_root_relative(root, src, src_rel, sizeof(src_rel)) < 0) return -1;
        int root_fd = open(root, O_PATH | O_DIRECTORY);
        if (root_fd < 0) return -1;
        int src_parent = pkg_root_parent_fd(root_fd, src_rel, src_leaf,
                                            sizeof(src_leaf), 0);
        if (src_parent < 0) { close(root_fd); return -1; }
        char target[PATH_MAX];
        ssize_t n = readlinkat(src_parent, src_leaf, target, sizeof(target) - 1);
        close(src_parent);
        if (n < 0) { close(root_fd); return -1; }
        target[n] = '\0';
        char dst_rel[PATH_MAX], dst_leaf[NAME_MAX + 1];
        if (pkg_root_relative(root, dst, dst_rel, sizeof(dst_rel)) < 0) {
            close(root_fd); return -1;
        }
        int dst_parent = pkg_root_parent_fd(root_fd, dst_rel, dst_leaf,
                                            sizeof(dst_leaf), 1);
        if (dst_parent < 0) { close(root_fd); return -1; }
        if (unlinkat(dst_parent, dst_leaf, 0) < 0 && errno != ENOENT) {
            close(dst_parent); close(root_fd); return -1;
        }
        int result = symlinkat(target, dst_parent, dst_leaf);
        int saved = errno;
        close(dst_parent); close(root_fd);
        errno = saved;
        return result;
    }
    if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    struct stat dst_st;
    if (pkg_root_stat(root, dst, &dst_st, 1) == 0) {
        if (S_ISDIR(dst_st.st_mode)) {
            if (pkg_root_unlink(root, dst, 1) < 0) return -1;
        } else if (pkg_root_unlink(root, dst, 0) < 0) {
            return -1;
        }
    } else if (errno != ENOENT) {
        return -1;
    }
    return pkg_root_copy_file(root, src, dst);
}

int pkg_root_symlink(const char *root, const char *target, const char *path) {
    char rel[PATH_MAX], leaf[NAME_MAX + 1];
    if (pkg_root_relative(root, path, rel, sizeof(rel)) < 0) return -1;
    int root_fd = open(root, O_PATH | O_DIRECTORY);
    if (root_fd < 0) return -1;
    int parent_fd = pkg_root_parent_fd(root_fd, rel, leaf, sizeof(leaf), 1);
    if (parent_fd < 0) { close(root_fd); return -1; }
    int result = symlinkat(target, parent_fd, leaf);
    int saved = errno;
    close(parent_fd); close(root_fd);
    errno = saved;
    return result;
}

