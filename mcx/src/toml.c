#define _POSIX_C_SOURCE 200809L
#include "toml.h"
#include "utils.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define TOML_ARRAY_MAX_LEN 4096
#define TOML_ARRAY_MAX_ELEMS 1000

static const char *skip_space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *find_value(const char *text, const char *key) {
    size_t key_len = strlen(key);
    const char *p = text;
    while (*p) {
        const char *line = p;
        while (*line == ' ' || *line == '\t') line++;
        if (strncmp(line, key, key_len) == 0 &&
            (line[key_len] == ' ' || line[key_len] == '\t' || line[key_len] == '=')) {
            const char *eq = line + key_len;
            while (*eq == ' ' || *eq == '\t') eq++;
            if (*eq == '=') return skip_space(eq + 1);
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return NULL;
}

static int append_char(char **out, size_t *len, size_t *cap, char c) {
    if (*len + 1 >= *cap) {
        size_t next = *cap ? *cap * 2 : 64;
        char *tmp = mem_realloc(*out, next);
        if (!tmp) return -1;
        *out = tmp;
        *cap = next;
    }
    (*out)[(*len)++] = c;
    return 0;
}

static int append_utf8(char **out, size_t *len, size_t *cap, unsigned value) {
    if (value <= 0x7f) return append_char(out, len, cap, (char)value);
    if (value <= 0x7ff)
        return append_char(out, len, cap, (char)(0xc0 | (value >> 6))) < 0 ||
               append_char(out, len, cap, (char)(0x80 | (value & 0x3f))) < 0 ? -1 : 0;
    if (value <= 0xffff)
        return append_char(out, len, cap, (char)(0xe0 | (value >> 12))) < 0 ||
               append_char(out, len, cap, (char)(0x80 | ((value >> 6) & 0x3f))) < 0 ||
               append_char(out, len, cap, (char)(0x80 | (value & 0x3f))) < 0 ? -1 : 0;
    return append_char(out, len, cap, (char)(0xf0 | (value >> 18))) < 0 ||
           append_char(out, len, cap, (char)(0x80 | ((value >> 12) & 0x3f))) < 0 ||
           append_char(out, len, cap, (char)(0x80 | ((value >> 6) & 0x3f))) < 0 ||
           append_char(out, len, cap, (char)(0x80 | (value & 0x3f))) < 0 ? -1 : 0;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *parse_quoted(const char **cursor) {
    const char *p = *cursor;
    char quote = *p++;
    int multiline = quote == '"' && p[0] == '"' && p[1] == '"';
    if (multiline) p += 2;
    char *out = NULL;
    size_t len = 0, cap = 0;
    if (multiline && *p == '\n') p++;
    while (*p) {
        if (multiline ? (p[0] == quote && p[1] == quote && p[2] == quote)
                      : (*p == quote)) {
            p += multiline ? 3 : 1;
            if (append_char(&out, &len, &cap, '\0') < 0) goto fail;
            *cursor = p;
            return out;
        }
        if (quote == '"' && *p == '\\') {
            p++;
            if (!*p) goto fail;
            char decoded;
            switch (*p++) {
            case 'b': decoded = '\b'; break; case 't': decoded = '\t'; break;
            case 'n': decoded = '\n'; break; case 'f': decoded = '\f'; break;
            case 'r': decoded = '\r'; break; case '"': decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case 'u': case 'U': {
                unsigned digits = p[-1] == 'u' ? 4 : 8, value = 0;
                for (unsigned i = 0; i < digits; i++) {
                    int h = hex_value(*p++);
                    if (h < 0 || value > 0x10ffff / 16) goto fail;
                    value = value * 16 + (unsigned)h;
                }
                if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff) ||
                    append_utf8(&out, &len, &cap, value) < 0) goto fail;
                continue;
            }
            default: goto fail;
            }
            if (append_char(&out, &len, &cap, decoded) < 0) goto fail;
        } else {
            if (!multiline && (*p == '\n' || *p == '\r')) goto fail;
            if (append_char(&out, &len, &cap, *p++) < 0) goto fail;
        }
    }
fail:
    free(out);
    return NULL;
}

char *toml_get_string(const char *content, const char *key) {
    const char *p = find_value(content, key);
    if (!p || (*p != '"' && *p != '\'')) return NULL;
    return parse_quoted(&p);
}

int toml_get_array(const char *content, const char *key, char ***out) {
    *out = NULL;
    const char *p = find_value(content, key);
    if (!p || *p != '[') return 0;
    p++;
    char **items = NULL;
    int count = 0, cap = 0;
    size_t consumed = 0;
    while (1) {
        p = skip_space(p);
        if (*p == '#') { while (*p && *p != '\n') p++; continue; }
        if (*p == ']') { *out = items; return count; }
        if (!*p || consumed++ > TOML_ARRAY_MAX_LEN) goto malformed;
        if (*p != '"' && *p != '\'') goto malformed;
        char *value = parse_quoted(&p);
        if (!value) goto malformed;
        if (count == TOML_ARRAY_MAX_ELEMS) { free(value); goto malformed; }
        if (count == cap) {
            int next_cap = cap ? cap * 2 : 8;
            char **tmp = mem_realloc(items, (size_t)next_cap * sizeof(*items));
            if (!tmp) { free(value); goto malformed; }
            items = tmp;
            cap = next_cap;
        }
        items[count++] = value;
        p = skip_space(p);
        if (*p == ',') { p++; continue; }
        if (*p == ']') { *out = items; return count; }
        goto malformed;
    }
malformed:
    str_free_array(items, count);
    return -1;
}
