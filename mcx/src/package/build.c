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

#define BWRAP_MAX_ARGS 256

#define BWRAP_APPEND(arg) do {                                   \
    if (bi >= BWRAP_MAX_ARGS - 1) {                              \
        fprintf(stderr, "Error: bwrap argument list too long.\n"); \
        goto build_cleanup;                                      \
    }                                                            \
    bwrap_argv[bi++] = (char *)(arg);                            \
} while (0)

static int bwrap_available(void) {
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";

    char *path_copy = strdup(path);
    if (!path_copy) return 0;

    char *saveptr = NULL;
    char *dir = strtok_r(path_copy, ":", &saveptr);
    int found = 0;
    while (dir) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/bwrap", dir);
        if (access(full, X_OK) == 0) {
            found = 1;
            break;
        }
        dir = strtok_r(NULL, ":", &saveptr);
    }

    free(path_copy);
    return found;
}

static char *toml_parse_bare_value(const char *toml, const char *key) {
    size_t keylen = strlen(key);
    const char *p = toml;

    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;
        if (strncmp(p, key, keylen) == 0 && p[keylen] == ' ') {
            const char *eq = p + keylen + 1;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;

                const char *end = eq;
                while (*end && *end != '\n') end++;
                size_t vlen = (size_t)(end - eq);
                char *val = mem_alloc(vlen + 1);
                if (val) {
                    memcpy(val, eq, vlen);
                    val[vlen] = '\0';

                    while (vlen > 0 &&
                           (val[vlen - 1] == ' ' || val[vlen - 1] == '\t' ||
                            val[vlen - 1] == '\n' || val[vlen - 1] == '\r'))
                        val[--vlen] = '\0';
                }
                return val;
            }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return NULL;
}

int mcx_build(const char *script_path, int keep_workdir, int no_sandbox,
              int add_to_repo, const char *work_dir_override, int noconf) {

    char script_abs[PATH_MAX];
    if (realpath(script_path, script_abs) == NULL) {
      ui_error("cannot resolve script path '%s': %s", script_path,
               strerror(errno));
      return -1;
    }

    const char *script_basename = strrchr(script_abs, '/');
    script_basename = script_basename ? script_basename + 1 : script_abs;

    if (fs_dir_exists(script_abs)) {
      ui_error("'%s' is a directory, not a script file.", script_path);
      return -1;
    }

    char script_dir[PATH_MAX];
    strncpy(script_dir, script_abs, sizeof(script_dir) - 1);
    script_dir[sizeof(script_dir) - 1] = '\0';
    char *last_slash = strrchr(script_dir, '/');
    if (last_slash) *last_slash = '\0';

    if (!no_sandbox) {
        if (!bwrap_available()) {
          ui_error("bwrap (bubblewrap) is required for mcx build");
          ui_info("  Install it (e.g. 'apt install bubblewrap') or pass "
                  "--no-sandbox.");
          ui_info("  --unshare-user may require: sysctl "
                  "kernel.unprivileged_userns_clone=1");
          return -1;
        }
    }

    char work_base[PATH_MAX * 2];
    if (work_dir_override) {
        strncpy(work_base, work_dir_override, sizeof(work_base) - 1);
        work_base[sizeof(work_base) - 1] = '\0';
    } else {
        const char *cache_dir = cfg_cache_dir();
        snprintf(work_base, sizeof(work_base), "%s/build", cache_dir);
    }

    if (fs_mkdir_p(work_base, 0755) < 0) {
      ui_error("cannot create work directory '%s': %s", work_base,
               strerror(errno));
      ui_info("  Try --work-dir=<writable-directory>");
      return -1;
    }

    if (access(work_base, W_OK) != 0) {
      ui_error("work directory '%s' is not writable", work_base);
      ui_info("  Try --work-dir=<writable-directory>");
      return -1;
    }

    char work_base_abs[PATH_MAX * 2];
    if (realpath(work_base, work_base_abs) == NULL) {
        fprintf(stderr, "Error: cannot resolve work directory '%s': %s\n",
                work_base, strerror(errno));
        fprintf(stderr, "  Try --work-dir=<absolute-writable-directory>\n");
        return -1;
    }
    strncpy(work_base, work_base_abs, sizeof(work_base) - 1);
    work_base[sizeof(work_base) - 1] = '\0';

    char srcdir_template[PATH_MAX * 2];
    snprintf(srcdir_template, sizeof(srcdir_template),
             "%s/mcx_build_src_XXXXXX", work_base);
    char *srcdir = mkdtemp(srcdir_template);
    if (!srcdir) {
      ui_error("mkdtemp failed: %s", strerror(errno));
      return -1;
    }

    char pkgdir_template[PATH_MAX * 2];
    snprintf(pkgdir_template, sizeof(pkgdir_template),
             "%s/mcx_build_pkg_XXXXXX", work_base);
    char *pkgdir = mkdtemp(pkgdir_template);
    if (!pkgdir) {
      ui_error("mkdtemp failed: %s", strerror(errno));
      if (!keep_workdir)
        fs_remove_directory(srcdir);
      return -1;
    }

    int ret = -1;

    char src_script_path[PATH_MAX];
    snprintf(src_script_path, sizeof(src_script_path), "%s/%s", srcdir, script_basename);
    if (fs_copy_file(script_abs, src_script_path) < 0) {
      ui_error("cannot copy script to work directory: %s", strerror(errno));
      goto build_cleanup;
    }

    if (no_sandbox) {

        setenv("SRCDIR", srcdir, 1);
        setenv("PKGDIR", pkgdir, 1);

        char orig_dir[PATH_MAX];
        if (getcwd(orig_dir, sizeof(orig_dir)) == NULL) {
          ui_error("getcwd failed: %s", strerror(errno));
          goto build_cleanup;
        }
        if (chdir(srcdir) < 0) {
          ui_error("cannot chdir to %s: %s", srcdir, strerror(errno));
          goto build_cleanup;
        }

        char *sh_argv[4];
        int sh_argc = 0;
        sh_argv[sh_argc++] = "/bin/sh";
        sh_argv[sh_argc++] = src_script_path;
        if (noconf) {
            sh_argv[sh_argc++] = "--noconfirm";
        }
        sh_argv[sh_argc++] = NULL;
        if (exec_run(sh_argv) != 0) {
          ui_error("build script failed (non-zero exit)");
          chdir(orig_dir);
          goto build_cleanup;
        }
        chdir(orig_dir);
    } else {

        char *bwrap_argv[BWRAP_MAX_ARGS];
        int bi = 0;

        bwrap_argv[bi++] = "bwrap";

        const char *ro_binds[][2] = {
            {"/usr", "/usr"},
            {"/lib", "/lib"},
            {"/lib64", "/lib64"},
            {"/bin", "/bin"},
            {"/sbin", "/sbin"},
            {"/etc/alternatives", "/etc/alternatives"},
            {"/etc/ld.so.cache", "/etc/ld.so.cache"},
            {"/etc/ld.so.conf", "/etc/ld.so.conf"},
            {"/etc/ld.so.conf.d", "/etc/ld.so.conf.d"},
            {"/etc/ssl", "/etc/ssl"},
            {"/etc/ca-certificates", "/etc/ca-certificates"},
            {"/etc/pki", "/etc/pki"},
            {"/etc/resolv.conf", "/etc/resolv.conf"},
            {"/etc/hosts", "/etc/hosts"},
            {"/etc/passwd", "/etc/passwd"},
            {"/etc/group", "/etc/group"},
            {"/etc/nsswitch.conf", "/etc/nsswitch.conf"},
            {"/etc/localtime", "/etc/localtime"},
        };

        for (size_t i = 0; i < sizeof(ro_binds) / sizeof(ro_binds[0]); i++) {

            if (access(ro_binds[i][0], F_OK) != 0) continue;
            BWRAP_APPEND("--ro-bind");
            BWRAP_APPEND((char *)ro_binds[i][0]);
            BWRAP_APPEND((char *)ro_binds[i][1]);
        }

        BWRAP_APPEND("--bind");
        BWRAP_APPEND(srcdir);
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--bind");
        BWRAP_APPEND(pkgdir);
        BWRAP_APPEND("/pkg");

        BWRAP_APPEND("--dev");
        BWRAP_APPEND("/dev");
        BWRAP_APPEND("--proc");
        BWRAP_APPEND("/proc");
        BWRAP_APPEND("--tmpfs");
        BWRAP_APPEND("/tmp");

        BWRAP_APPEND("--die-with-parent");
        BWRAP_APPEND("--chdir");
        BWRAP_APPEND("/src");

        BWRAP_APPEND("--uid");
        BWRAP_APPEND("0");
        BWRAP_APPEND("--gid");
        BWRAP_APPEND("0");
        BWRAP_APPEND("--unshare-user");
        BWRAP_APPEND("--unshare-pid");
        BWRAP_APPEND("--unshare-ipc");
        BWRAP_APPEND("--unshare-uts");
        BWRAP_APPEND("--share-net");

        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("HOME");
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("SRCDIR");
        BWRAP_APPEND("/src");
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("PKGDIR");
        BWRAP_APPEND("/pkg");
        BWRAP_APPEND("--setenv");
        BWRAP_APPEND("TMPDIR");
        BWRAP_APPEND("/tmp");

        char sandbox_script_path[PATH_MAX];
        snprintf(sandbox_script_path, sizeof(sandbox_script_path), "/src/%s", script_basename);
        BWRAP_APPEND("/bin/sh");
        BWRAP_APPEND(sandbox_script_path);
        if (noconf) {
            BWRAP_APPEND("--noconfirm");
        }
        BWRAP_APPEND(NULL);

        int rc = exec_run(bwrap_argv);
        if (rc != 0) {
          ui_error("build script failed inside sandbox (exit %d)", rc);
          ui_info("  If this is a user namespace error, try:");
          ui_info("    sysctl kernel.unprivileged_userns_clone=1");
          ui_info("  Or pass --no-sandbox to build without sandboxing.");
          goto build_cleanup;
        }
    }

    char metadata_path[PATH_MAX];
    snprintf(metadata_path, sizeof(metadata_path), "%s/metadata.toml", pkgdir);

    if (!fs_file_exists(metadata_path)) {
      ui_error("build script did not create %s/metadata.toml", pkgdir);
      goto build_cleanup;
    }

    char *metadata = fs_read_file(metadata_path);
    if (!metadata) {
      ui_error("cannot read %s", metadata_path);
      goto build_cleanup;
    }

    char *pkg_name = toml_get_string(metadata, "name");
    char *pkg_version = toml_get_string(metadata, "version");
    char *release_str = toml_get_string(metadata, "release");

    if (!release_str)
        release_str = toml_parse_bare_value(metadata, "release");
    if (!pkg_version)
        pkg_version = toml_parse_bare_value(metadata, "version");

    if (!pkg_name || !pkg_name[0] || !pkg_version || !pkg_version[0] ||
        !release_str || !release_str[0]) {
        fprintf(stderr,
                "Error: metadata.toml must contain name, version, and release.\n");
        free(pkg_name);
        free(pkg_version);
        free(release_str);
        free(metadata);
        goto build_cleanup;
    }

    errno = 0;
    char *release_end = NULL;
    long release_value = strtol(release_str, &release_end, 10);
    for (const char *r = release_str; *r; r++) {
        if (*r < '0' || *r > '9') {
          ui_error("release must be a non-negative integer, got '%s'",
                   release_str);
          free(pkg_name);
          free(pkg_version);
          free(release_str);
          free(metadata);
          goto build_cleanup;
        }
    }
    if (errno == ERANGE || !release_end || *release_end != '\0' ||
        release_value > INT_MAX) {
        ui_error("release is out of range: '%s'", release_str);
        free(pkg_name); free(pkg_version); free(release_str); free(metadata);
        goto build_cleanup;
    }
    int release = (int)release_value;
    const char *safe_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+_.-";
    if (!pkg_name[0] || !pkg_version[0] ||
        strspn(pkg_name, safe_chars) != strlen(pkg_name) ||
        strspn(pkg_version, safe_chars) != strlen(pkg_version) ||
        strcmp(pkg_name, ".") == 0 || strcmp(pkg_name, "..") == 0 ||
        strcmp(pkg_version, ".") == 0 || strcmp(pkg_version, "..") == 0) {
        ui_error("package name and version must be safe filename components");
        free(pkg_name); free(pkg_version); free(metadata);
        goto build_cleanup;
    }
    free(release_str);
    free(metadata);

    char payload_dir[PATH_MAX];
    snprintf(payload_dir, sizeof(payload_dir), "%s/payload", pkgdir);
    if (fs_mkdir_p(payload_dir, 0755) < 0) {
      ui_error("cannot create payload directory: %s", strerror(errno));
      free(pkg_name);
      free(pkg_version);
      goto build_cleanup;
    }

    DIR *dp = opendir(pkgdir);
    if (dp) {
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 ||
                strcmp(ent->d_name, "..") == 0 ||
                strcmp(ent->d_name, "metadata.toml") == 0 ||
                strcmp(ent->d_name, "payload") == 0)
                continue;

            char src_path[PATH_MAX];
            char dst_path[PATH_MAX];
            snprintf(src_path, sizeof(src_path), "%s/%s", pkgdir, ent->d_name);
            snprintf(dst_path, sizeof(dst_path), "%s/%s", payload_dir, ent->d_name);

            if (rename(src_path, dst_path) < 0) {
                fprintf(stderr, "Warning: cannot move %s into payload/: %s\n",
                        ent->d_name, strerror(errno));
            }
        }
        closedir(dp);
    }

    char build_cwd[PATH_MAX];
    if (!getcwd(build_cwd, sizeof(build_cwd))) {
      ui_error("getcwd failed: %s", strerror(errno));
      free(pkg_name);
      free(pkg_version);
      goto build_cleanup;
    }

    if (chdir(pkgdir) < 0) {
      ui_error("cannot chdir to %s: %s", pkgdir, strerror(errno));
      free(pkg_name);
      free(pkg_version);
      goto build_cleanup;
    }

    char *tar_argv[] = {
        "tar", "--zstd",
        "--owner=root", "--group=root",
        "--mtime=@0",
        "-cf", "out.mcx",
        "metadata.toml", "payload/",
        NULL
    };

    if (exec_run(tar_argv) != 0) {
      ui_error("tar failed to create package");
      chdir(build_cwd);
      free(pkg_name);
      free(pkg_version);
      goto build_cleanup;
    }

    chdir(build_cwd);

    char output_path[PATH_MAX * 2];
    snprintf(output_path, sizeof(output_path), "%s/%s-%s-%d.mcx",
             script_dir, pkg_name, pkg_version, release);

    char built_path[PATH_MAX];
    snprintf(built_path, sizeof(built_path), "%s/out.mcx", pkgdir);

    int output_existed = fs_file_exists(output_path);
    if (fs_copy_file(built_path, output_path) < 0) {
      ui_error("cannot write output package: %s", strerror(errno));
      if (!output_existed)
        unlink(output_path);
      free(pkg_name);
      free(pkg_version);
      goto build_cleanup;
    }

    char hash[65];
    if (sha256_file(output_path, hash, sizeof(hash)) == 0) {
      ui_success("Successfully built %s", output_path);
      ui_info("  sha256: %s", hash);
    } else {
      ui_success("Successfully built %s", output_path);
    }

    if (add_to_repo) {
        char repo_path[PATH_MAX * 2];
        snprintf(repo_path, sizeof(repo_path), "%s/repository.toml", script_dir);

        char *repo_content = fs_read_file(repo_path);

        int repo_has_entry = 0;
        if (repo_content) {
            char entry_marker[256];
            snprintf(entry_marker, sizeof(entry_marker), "[[%s]]", pkg_name);
            if (strstr(repo_content, entry_marker) != NULL)
                repo_has_entry = 1;
        }

        if (repo_has_entry) {
          ui_warning("  [[%s]] already in repository.toml; skipping", pkg_name);
        } else {
            FILE *repo_fp = fopen(repo_path, "a");
            if (!repo_fp) {
                fprintf(stderr, "Warning: cannot append to %s: %s\n",
                        repo_path, strerror(errno));
            } else {
                if (repo_content) {
                    size_t rlen = strlen(repo_content);
                    if (rlen > 0 && repo_content[rlen - 1] != '\n') {
                        fputc('\n', repo_fp);
                    }
                }
                free(repo_content);
                repo_content = NULL;

                fprintf(repo_fp, "\n[[%s]]\n", pkg_name);
                fprintf(repo_fp, "version = \"%s\"\n", pkg_version);
                fprintf(repo_fp, "release = %d\n", release);
                fprintf(repo_fp, "sha256 = \"%s\"\n", hash);
                fclose(repo_fp);
            }
        }
        if (repo_content) free(repo_content);

        char packages_dir[PATH_MAX * 2];
        snprintf(packages_dir, sizeof(packages_dir), "%s/packages", script_dir);
        fs_mkdir_p(packages_dir, 0755);

        char pkg_dest[PATH_MAX * 2];
        snprintf(pkg_dest, sizeof(pkg_dest), "%s/%s-%s-%d.mcx",
                 packages_dir, pkg_name, pkg_version, release);

        if (fs_copy_file(output_path, pkg_dest) < 0) {
            fprintf(stderr, "Warning: cannot copy package to packages/: %s\n",
                    strerror(errno));
        } else if (!repo_has_entry) {
          ui_success("  Added to repository.toml and packages/");
        } else {
          ui_success("  Copied to packages/");
        }
    }

    free(pkg_name);
    free(pkg_version);
    ret = 0;

build_cleanup:

    unsetenv("SRCDIR");
    unsetenv("PKGDIR");

    if (!keep_workdir) {
        fs_remove_directory(srcdir);
        fs_remove_directory(pkgdir);
    } else {
      ui_warning("Keeping work directories:");
      ui_info("  SRCDIR: %s", srcdir);
      ui_info("  PKGDIR: %s", pkgdir);
    }

    return ret;
}
