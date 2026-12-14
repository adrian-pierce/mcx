#ifndef TOML_H
#define TOML_H

char *toml_get_string(const char *content, const char *key);
int toml_get_array(const char *content, const char *key, char ***out);

#endif /* TOML_H */
