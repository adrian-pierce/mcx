#ifndef FS_H
#define FS_H

#include <sys/types.h>
#include <sys/stat.h>

int fs_mkdir_p(const char *path, mode_t mode);

int fs_copy_file(const char *src, const char *dst);

int fs_copy_entry(const char *src, const char *dst);

void fs_remove_directory(const char *path);

int fs_file_exists(const char *path);

int fs_dir_exists(const char *path);

char *fs_read_file(const char *path);

int fs_write_file(const char *path, const char *content);

int fs_root_remove(const char *path, int directory);

int fs_root_mkdir(const char *path, mode_t mode);

int fs_root_copy_entry(const char *src, const char *dst);

#endif
