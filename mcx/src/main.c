#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <limits.h>
#include <errno.h>
#include <sys/types.h>
#include <pwd.h>
#include <grp.h>

#include "package.h"
#include "repository.h"
#include "database.h"
#include "utils.h"
#include "fs.h"

static volatile sig_atomic_t g_interrupted = 0;

static int g_keep_workdir = 0;
static int g_no_sandbox = 0;
static int g_add_to_repo = 0;
static const char *g_work_dir = NULL;

static int g_from_archive = 0;

static int g_noconfirm = 0;

static void signal_handler(int sig) {
    (void)sig;
    g_interrupted = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

int mcx_interrupted(void) {
    return g_interrupted;
}

static void print_help(const char *progname) {
    ui_banner("mcx - The Mercury Package Manager");
    printf(COLOR_DIM "  Version: %s\n\n" COLOR_RESET, mcx_version());
    printf(COLOR_DIM "  Usage: %s [options] <command> [arguments]\n\n" COLOR_RESET, progname);

    ui_section("Global Options");
    printf("  " COLOR_BOLD "-ROOT=<dir>" COLOR_RESET "   Set the install root directory (default: /)\n");
    printf("  " COLOR_BOLD "--allow-hooks" COLOR_RESET " Allow package hook scripts to run (enabled by default)\n");
    printf("  " COLOR_BOLD "--no-hooks" COLOR_RESET "      Disable package hook scripts\n");
    printf("  " COLOR_BOLD "--user=<name>" COLOR_RESET " Drop privileges to the given user before operating\n");
    printf("  " COLOR_BOLD "-y" COLOR_RESET "              Skip interactive confirmation prompts\n");
    printf("  " COLOR_BOLD "--version" COLOR_RESET "         Show the version of mcx\n\n");

    ui_section("Commands");
    printf("  " COLOR_BOLD "install <name> [name...]" COLOR_RESET "\n");
    printf("              Install one or more packages by name (resolved from repository)\n");
    printf("  " COLOR_BOLD "install --from-archive <file.mcx>" COLOR_RESET "\n");
    printf("              Install directly from a local .mcx archive\n");
    printf("  " COLOR_BOLD "remove <name>" COLOR_RESET "\n");
    printf("              Remove an installed package\n");
    printf("  " COLOR_BOLD "query <name>" COLOR_RESET "\n");
    printf("              Show installed package information\n");
    printf("  " COLOR_BOLD "files <name>" COLOR_RESET "\n");
    printf("              List files owned by a package\n");
    printf("  " COLOR_BOLD "owns <path>" COLOR_RESET "\n");
    printf("              Show which package owns a file\n");
    printf("  " COLOR_BOLD "list" COLOR_RESET "\n");
    printf("              List all installed packages\n");
    printf("  " COLOR_BOLD "search <name>" COLOR_RESET "\n");
    printf("              Show package information from the repository\n");
    printf("  " COLOR_BOLD "repo" COLOR_RESET "\n");
    printf("              Show the repository URL\n");
    printf("  " COLOR_BOLD "packages" COLOR_RESET "\n");
    printf("              List all available packages in the repository\n");
    printf("  " COLOR_BOLD "update" COLOR_RESET "\n");
    printf("              Update the repository and all installed packages\n");
    printf("  " COLOR_BOLD "rollback" COLOR_RESET "\n");
    printf("              Rollback the last failed transaction\n");
    printf("  " COLOR_BOLD "clean" COLOR_RESET "\n");
    printf("              Clean the package cache\n");
    printf("  " COLOR_BOLD "build <script.sh>" COLOR_RESET "\n");
    printf("              Build a .mcx package from a shell script (uses bwrap)\n");
    printf("  " COLOR_BOLD "help" COLOR_RESET "\n");
    printf("              Show this help\n");

    printf("\n");
    ui_section("Examples");
    printf("  " COLOR_CYAN "%s install firefox" COLOR_RESET "\n", progname);
    printf("  " COLOR_CYAN "%s install firefox thunderbird" COLOR_RESET "\n", progname);
    printf("  " COLOR_CYAN "%s -y install --from-archive ./firefox-120-1.mcx" COLOR_RESET "\n", progname);
    printf("  " COLOR_CYAN "%s remove firefox" COLOR_RESET "\n", progname);
    printf("  " COLOR_CYAN "%s build ./recipes/firefox.sh" COLOR_RESET "\n", progname);
    printf("  " COLOR_CYAN "%s -ROOT=/home/user/mcx list" COLOR_RESET "\n", progname);
    printf("\n");
}

static int cmd_install(int argc, char *argv[]) {

    if (g_from_archive) {

        int archive_index = -1;
        for (int i = 1; i < argc; i++) {
            if (argv[i][0] != '-') {
                archive_index = i;
                break;
            }
        }

        if (archive_index < 0) {
            fprintf(stderr, "Error: missing archive path\n");
            print_help(argv[0]);
            return EXIT_FAILURE;
        }

        if (pkg_do_install(argv[archive_index], g_noconfirm) != 0) {
            fprintf(stderr, "Failed to install archive %s\n", argv[archive_index]);
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    /* Collect all package names (pacman style: mcx install pkg1 pkg2 ...) */
    char *pkg_names[64];
    int pkg_count = 0;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            if (pkg_count == 64) {
                ui_error("Too many package names (maximum 64)");
                return EXIT_FAILURE;
            }
            pkg_names[pkg_count++] = argv[i];
        }
    }

    if (pkg_count == 0) {
        fprintf(stderr, "Error: missing package name\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    int any_failed = 0;
    for (int j = 0; j < pkg_count; j++) {
        if (mcx_install(pkg_names[j], g_noconfirm) != 0) {
            fprintf(stderr, "Failed to install package %s\n", pkg_names[j]);
            any_failed = 1;
        }
    }

    return any_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

static int cmd_remove(int argc, char *argv[]) {
    int package_index = -1;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { package_index = i; break; }
    if (package_index < 0) {
        fprintf(stderr, "Error: missing package name\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_remove(argv[package_index], g_noconfirm) != 0) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static int cmd_query(int argc, char *argv[]) {
    int index = -1;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { index = i; break; }
    if (index < 0) {
        fprintf(stderr, "Error: missing package name\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_query(argv[index]) != 0) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static int cmd_files(int argc, char *argv[]) {
    int index = -1;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { index = i; break; }
    if (index < 0) {
        fprintf(stderr, "Error: missing package name\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_files(argv[index]) != 0) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static int cmd_owns(int argc, char *argv[]) {
    int index = -1;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { index = i; break; }
    if (index < 0) {
        fprintf(stderr, "Error: missing file path\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_owns(argv[index]) != 0) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static int cmd_list(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    int count = 0;
    char **pkgs = db_list(&count);

    if (count == 0) {
        printf("No packages installed.\n");
    } else {
        printf("Installed packages:\n");
        for (int i = 0; i < count; i++) {
            char version[64];
            int release = 0;
            if (db_version(pkgs[i], version, sizeof(version), &release)) {
                printf("  %s %s-%d\n", pkgs[i], version, release);
            } else {
                printf("  %s\n", pkgs[i]);
            }
        }
    }

    str_free_array(pkgs, count);
    return EXIT_SUCCESS;
}

static int cmd_repo(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    printf("%s\n", repo_url());
    return EXIT_SUCCESS;
}

static int cmd_packages(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    repo_list_t *list = repo_list();
    if (list->count == 0) {
        printf("No packages available in repository.\n");
        return EXIT_SUCCESS;
    }

    printf("Available packages:\n");
    for (int i = 0; i < list->count; i++) {
        printf("  %s %s-%d\n", list->packages[i].name,
               list->packages[i].version, list->packages[i].release);
    }

    return EXIT_SUCCESS;
}

static int cmd_search(int argc, char *argv[]) {
    int index = -1;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { index = i; break; }
    if (index < 0) {
        fprintf(stderr, "Error: missing package name\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_search(argv[index]) != 0) {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static int cmd_update(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    if (mcx_update(g_noconfirm) != 0) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static int cmd_rollback(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    if (mcx_rollback() != 0) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static int cmd_clean(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    if (mcx_clean() != 0) {
        return EXIT_FAILURE;
    }
    ui_print(COLOR_GREEN, "Package cache cleaned.\n");
    return EXIT_SUCCESS;
}

static int cmd_build(int argc, char *argv[]) {

    int script_index = -1;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            script_index = i;
            break;
        }
    }

    if (script_index < 0) {
        fprintf(stderr, "Error: missing script path\n");
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    if (mcx_build(argv[script_index], g_keep_workdir, g_no_sandbox,
                  g_add_to_repo, g_work_dir, g_noconfirm) != 0) {
        fprintf(stderr, "Failed to build package from %s\n", argv[script_index]);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

static char g_repo_path[PATH_MAX * 2] = "";

static int ensure_repository_toml(void) {
    const char *cache_dir = cfg_cache_dir();
    snprintf(g_repo_path, sizeof(g_repo_path), "%s/repository.toml", cache_dir);

    if (fs_file_exists(g_repo_path)) {
        return 0;
    }

    ui_download_start("Downloading repository index");

    if (download_file(
            cfg_repo_index_url(),
            g_repo_path) != 0) {
        ui_download_stop();
        ui_warning("failed to download repository index (continuing without it)");
        return -1;
    }

    ui_download_stop();

    ui_success("Repository index downloaded.");
    return 0;
}

int main(int argc, char *argv[]) {
    const char *drop_user = NULL;
    int cmd_index = -1;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "-ROOT=", 6) == 0) {
            if (cfg_set_root(argv[i] + 6) < 0) {
                fprintf(stderr, "Error: invalid -ROOT value: %s\n", strerror(errno));
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--allow-hooks") == 0) {
            set_allow_hooks(1);
        } else if (strcmp(argv[i], "--no-hooks") == 0) {
            set_allow_hooks(0);
        } else if (strcmp(argv[i], "--keep-workdir") == 0) {
            g_keep_workdir = 1;
        } else if (strcmp(argv[i], "--no-sandbox") == 0) {
            g_no_sandbox = 1;
        } else if (strcmp(argv[i], "--add-to-repo") == 0) {
            g_add_to_repo = 1;
        } else if (strncmp(argv[i], "--work-dir=", 11) == 0) {
            g_work_dir = argv[i] + 11;
        } else if (strncmp(argv[i], "--user=", 7) == 0) {
            drop_user = argv[i] + 7;
        } else if (strcmp(argv[i], "--from-archive") == 0) {
            g_from_archive = 1;
        } else if (strcmp(argv[i], "-y") == 0) {
            g_noconfirm = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("%s\n", mcx_version());
            return EXIT_SUCCESS;
        } else if (cmd_index < 0) {
            cmd_index = i;
        }
    }

    if (cmd_index < 0) {
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    install_signal_handlers();

    if (getuid() == 0) {
        ui_warning("Running as root is discouraged. Use -ROOT=<dir> to install to a user-owned directory, or --user=<name> to drop privileges.");
    }

    const char *root = cfg_root();

    if (drop_user) {
        struct passwd *pw = getpwnam(drop_user);
        if (!pw) {
            fprintf(stderr, "Error: unknown user '%s'\n", drop_user);
            return EXIT_FAILURE;
        }

        setgroups(0, NULL);

        if (setgid(pw->pw_gid) < 0) {
            perror("setgid");
            return EXIT_FAILURE;
        }
        if (setuid(pw->pw_uid) < 0) {
            perror("setuid");
            return EXIT_FAILURE;
        }
    }

    int cmd_argc = argc - cmd_index;
    char **cmd_argv = argv + cmd_index;
    const char *command = cmd_argv[0];

    if (strcmp(command, "help") == 0) {
        print_help(argv[0]);
        return EXIT_SUCCESS;
    }
    if (strcmp(command, "version") == 0) {
        printf("%s\n", mcx_version());
        return EXIT_SUCCESS;
    }

    if (db_init(root) < 0) {
        fprintf(stderr, "Failed to initialize package database\n");
        return EXIT_FAILURE;
    }

    char root_abs[PATH_MAX];
    if (!realpath(root, root_abs) || cfg_set_root(root_abs) < 0) {
        fprintf(stderr, "Failed to resolve install root: %s\n", strerror(errno));
        db_cleanup();
        return EXIT_FAILURE;
    }
    root = cfg_root();
    db_cleanup();
    if (db_init(root) < 0) {
        fprintf(stderr, "Failed to initialize package database at %s\n", root);
        return EXIT_FAILURE;
    }

    if (g_interrupted) {
        ui_warning("Interrupted.");
        return EXIT_FAILURE;
    }

    int ret;
    int repo_initialized = 0;

    if (strcmp(command, "install") == 0) {
        ensure_repository_toml();
        if (!repo_init(g_repo_path)) {
            ui_warning("Failed to load repository configuration");
        }
        repo_initialized = 1;
        ret = cmd_install(cmd_argc, cmd_argv);
    } else if (strcmp(command, "remove") == 0) {
        ret = cmd_remove(cmd_argc, cmd_argv);
    } else if (strcmp(command, "query") == 0) {
        ret = cmd_query(cmd_argc, cmd_argv);
    } else if (strcmp(command, "files") == 0) {
        ret = cmd_files(cmd_argc, cmd_argv);
    } else if (strcmp(command, "owns") == 0) {
        ret = cmd_owns(cmd_argc, cmd_argv);
    } else if (strcmp(command, "list") == 0) {
        ret = cmd_list(cmd_argc, cmd_argv);
    } else if (strcmp(command, "search") == 0) {
        ensure_repository_toml();
        if (!repo_init(g_repo_path)) {
            ui_warning("Failed to load repository configuration");
        }
        repo_initialized = 1;
        ret = cmd_search(cmd_argc, cmd_argv);
    } else if (strcmp(command, "repo") == 0) {
        ensure_repository_toml();
        if (!repo_init(g_repo_path)) {
            ui_warning("Failed to load repository configuration");
        }
        repo_initialized = 1;
        ret = cmd_repo(cmd_argc, cmd_argv);
    } else if (strcmp(command, "packages") == 0) {
        ensure_repository_toml();
        if (!repo_init(g_repo_path)) {
            ui_warning("Failed to load repository configuration");
        }
        repo_initialized = 1;
        ret = cmd_packages(cmd_argc, cmd_argv);
    } else if (strcmp(command, "update") == 0) {
        ret = cmd_update(cmd_argc, cmd_argv);
    } else if (strcmp(command, "rollback") == 0) {
        ret = cmd_rollback(cmd_argc, cmd_argv);
    } else if (strcmp(command, "clean") == 0) {
        ret = cmd_clean(cmd_argc, cmd_argv);
    } else if (strcmp(command, "build") == 0) {
        ret = cmd_build(cmd_argc, cmd_argv);
    } else {
        fprintf(stderr, "Unknown command: %s\n", command);
        print_help(argv[0]);
        ret = EXIT_FAILURE;
    }

    if (repo_initialized) {
        repo_cleanup();
    }
    db_cleanup();
    return ret;
}
