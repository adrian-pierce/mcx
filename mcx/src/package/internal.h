#ifndef MCX_PACKAGE_INTERNAL_H
#define MCX_PACKAGE_INTERNAL_H

#include "package.h"

#include <stddef.h>
#include <sys/stat.h>

int pkg_root_stat(const char *root, const char *path, struct stat *st,
                  int nofollow);
int pkg_root_mkdir(const char *root, const char *path, mode_t mode);
int pkg_root_mkdirs(const char *root, const char *path, mode_t mode);
int pkg_root_unlink(const char *root, const char *path, int directory);
int pkg_root_copy_file(const char *root, const char *src, const char *dst);
int pkg_root_copy_entry(const char *root, const char *src, const char *dst);
int pkg_root_symlink(const char *root, const char *target, const char *path);
int pkg_backup_path(const char *full_path, const char *root,
                    const char *pkg_name, char *out, size_t out_size);
int pkg_run_hook(const char *pkg_name, const char *hook_name,
                 const char *script);
int pkg_version_compare(const char *a, const char *b);
int pkg_parse_metadata(const char *extract_dir, pkg_meta_t *meta);
int pkg_validate_metadata(const pkg_meta_t *meta);
int pkg_resolve_dependencies(const pkg_meta_t *meta, int noconfirm);
void pkg_free_meta(pkg_meta_t *meta);
int pkg_check_deps(pkg_meta_t *meta);
int pkg_check_conflicts(pkg_meta_t *meta);

#endif
