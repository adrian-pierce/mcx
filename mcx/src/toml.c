#include "toml.h"
#include "utils.h"

#include <string.h>
#include <stdio.h>

/* Find "key = \"value\"" and return a copy of value (caller frees).
 * Handles both single-quoted and triple-quoted (""") strings. */
char *toml_get_string(const char *content, const char *key)
{
    const char *p = content;
    size_t keylen = strlen(key);

    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;

        if (strncmp(p, key, keylen) == 0 && p[keylen] == ' ') {
            const char *eq = p + keylen + 1;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;

                if (*eq == '"' || *eq == '\'') {
                    /* Triple-quoted string """...""". */
                    if (eq[0] == '"' && eq[1] == '"' && eq[2] == '"') {
                        eq += 3;
                        if (*eq == '\n') eq++;
                        const char *end = strstr(eq, "\"\"\"");
                        if (end) {
                            size_t vlen = (size_t)(end - eq);
                            char *val = mem_alloc(vlen + 1);
                            memcpy(val, eq, vlen);
                            val[vlen] = '\0';
                            char *start = val;
                            while (*start && (*start == ' ' || *start == '\t' ||
                                             *start == '\n' || *start == '\r')) start++;
                            /* Guard against empty string (UB: val + strlen - 1). */
                            if (*start) {
                                char *endp = val + strlen(val) - 1;
                                while (endp > start && (*endp == ' ' || *endp == '\t' ||
                                                        *endp == '\n' || *endp == '\r')) {
                                    *endp = '\0';
                                    endp--;
                                }
                                if (start != val) memmove(val, start, strlen(start) + 1);
                            }
                            return val;
                        }
                    }
                    char quote = *eq++;
                    const char *end = strchr(eq, quote);
                    if (end) {
                        size_t vlen = (size_t)(end - eq);
                        char *val = mem_alloc(vlen + 1);
                        memcpy(val, eq, vlen);
                        val[vlen] = '\0';
                        return val;
                    }
                }
            }
        }

        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }

    return NULL;
}

/* Maximum size of a single TOML array value (prevents buffer overflow). */
#define TOML_ARRAY_MAX_LEN 4096
/* Maximum number of elements in a TOML array. */
#define TOML_ARRAY_MAX_ELEMS 1000

/* Find "key = [\"a\", \"b\"]" and split into an array (caller frees).
 * Returns the element count, or -1 on error. */
int toml_get_array(const char *content, const char *key, char ***out)
{
    const char *p = content;
    size_t keylen = strlen(key);

    while (*p) {
        while (*p && *p != '\n' && (*p == ' ' || *p == '\t')) p++;

        if (strncmp(p, key, keylen) == 0 && p[keylen] == ' ') {
            const char *eq = p + keylen + 1;
            while (*eq && (*eq == ' ' || *eq == '\t')) eq++;
            if (*eq == '=') {
                eq++;
                while (*eq && (*eq == ' ' || *eq == '\t')) eq++;

                if (*eq == '[') {
                    eq++;

                    /* Read the array contents into a bounded buffer. */
                    char buf[TOML_ARRAY_MAX_LEN];
                    int bi = 0;
                    int truncated = 0;
                    while (*eq && *eq != ']') {
                        if (bi < (int)sizeof(buf) - 1) {
                            buf[bi++] = *eq;
                        } else {
                            truncated = 1;
                        }
                        eq++;
                    }
                    buf[bi] = '\0';

                    if (truncated) {
                        fprintf(stderr, "Error: TOML array for '%s' exceeds "
                                "%d bytes\n", key, TOML_ARRAY_MAX_LEN);
                        *out = NULL;
                        return -1;
                    }

                    if (*eq != ']') {
                        fprintf(stderr, "Error: unterminated TOML array for '%s'\n", key);
                        *out = NULL;
                        return -1;
                    }

                    int capacity = 10;
                    int n = 0;
                    char **arr = mem_alloc(capacity * sizeof(char *));

                    char *tok = strtok(buf, ",");
                    while (tok) {
                        if (n >= TOML_ARRAY_MAX_ELEMS) {
                            fprintf(stderr, "Error: TOML array for '%s' has too "
                                    "many elements (%d max)\n",
                                    key, TOML_ARRAY_MAX_ELEMS);
                            str_free_array(arr, n);
                            *out = NULL;
                            return -1;
                        }

                        while (*tok && (*tok == ' ' || *tok == '\t')) tok++;
                        char *end = tok + strlen(tok) - 1;
                        while (end > tok && (*end == ' ' || *end == '\t' ||
                                             *end == '\r' || *end == '\n')) {
                            *end = '\0';
                            end--;
                        }
                        if (*tok == '"' || *tok == '\'') {
                            char quote = *tok++;
                            char *qend = strchr(tok, quote);
                            if (qend) *qend = '\0';
                        }
                        if (strlen(tok) > 0) {
                            if (n >= capacity) {
                                capacity *= 2;
                                arr = mem_realloc(arr, capacity * sizeof(char *));
                            }
                            arr[n++] = mem_strdup(tok);
                        }
                        tok = strtok(NULL, ",");
                    }

                    *out = arr;
                    return n;
                }
            }
        }

        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }

    *out = NULL;
    return 0;
}
