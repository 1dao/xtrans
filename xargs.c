#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "xargs.h"

typedef struct HashNode {
    char* key;
    char* value;
    struct HashNode* next;
} HashNode;

#define HASH_SIZE 64

// Argument parsing has no partial-success mode. Never translate a truncated input.
static void* checked_resize(void* buffer, size_t size) {
    void* result = realloc(buffer, size);
    if (!result) {
        fprintf(stderr, "Cannot allocate memory for command-line arguments\n");
        exit(EXIT_FAILURE);
    }
    return result;
}

static HashNode* hash_table[HASH_SIZE];
static int hash_initialized = 0;
static xArgsCFG* internal_configs = NULL;
static int internal_count = 0;
static char* other_args = NULL;
static size_t other_args_len = 0;
static size_t other_args_capacity = 0;

static void hash_init() {
    if (!hash_initialized) {
        for (int i = 0; i < HASH_SIZE; i++) {
            hash_table[i] = NULL;
        }
        hash_initialized = 1;
    }
}

static unsigned int hash(const char* str) {
    unsigned int h = 0;
    while (*str) h = h * 31 + *str++;
    return h % HASH_SIZE;
}

static void hash_set(const char* key, const char* value) {
    hash_init();
    unsigned int idx = hash(key);

    HashNode* node = checked_resize(NULL, sizeof(*node));
    node->key = strcpy(checked_resize(NULL, strlen(key) + 1), key);
    node->value = strcpy(checked_resize(NULL, strlen(value) + 1), value);
    node->next = hash_table[idx];
    hash_table[idx] = node;
}

static const char* hash_get(const char* key) {
    hash_init();
    unsigned int idx = hash(key);
    HashNode* node = hash_table[idx];
    while (node) {
        if (strcmp(node->key, key) == 0) return node->value;
        node = node->next;
    }
    return NULL;
}

static xArgsCFG* find_config(const char* key) {
    size_t len = strlen(key);

    if (len == 1) {
        char s = key[0];
        for (int i = 0; i < internal_count; i++) {
            if (internal_configs[i].short_opt == s) return &internal_configs[i];
        }
    } else {
        for (int i = 0; i < internal_count; i++) {
            if (internal_configs[i].long_opt && strcmp(internal_configs[i].long_opt, key) == 0) return &internal_configs[i];
        }
    }
    return NULL;
}

static void set_config_value(xArgsCFG* config, const char* value) {
    char key[8];
    snprintf(key, sizeof(key), "-%c", config->short_opt);
    hash_set(key, value);
    if (config->long_opt) {
        hash_set(config->long_opt, value);
    }
}

static void add_to_other(const char* arg) {
    size_t arg_len = strlen(arg);
    size_t separator_len = other_args_len ? 1 : 0;
    if (arg_len > (size_t)-1 - other_args_len - separator_len - 1) {
        fprintf(stderr, "Command line too long\n");
        exit(EXIT_FAILURE);
    }
    size_t required = other_args_len + separator_len + arg_len + 1;
    if (required > other_args_capacity) {
        size_t capacity = other_args_capacity ? other_args_capacity : 256;
        while (capacity < required) {
            if (capacity > (size_t)-1 / 2) {
                capacity = required;
                break;
            }
            capacity *= 2;
        }
        other_args = checked_resize(other_args, capacity);
        other_args_capacity = capacity;
    }

    if (separator_len) other_args[other_args_len++] = ' ';
    memcpy(other_args + other_args_len, arg, arg_len + 1);
    other_args_len += arg_len;
}

static int parse_arg(char* arg, int i, int argc, char* argv[], int is_long) {
    char* name_start = is_long ? arg + 2 : arg + 1;

    char* eq = strchr(name_start, '=');
    if (eq) {
        *eq = '\0';
        xArgsCFG* c = find_config(name_start);
        if (c) {
            set_config_value(c, eq + 1);
        } else {
            *eq = '=';
            add_to_other(arg);
        }
        return 0;
    }

    if (is_long) {
        xArgsCFG* c = find_config(name_start);
        if (c) {
            if (c->is_flag) {
                set_config_value(c, "");
                return 0;
            }
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                set_config_value(c, argv[i + 1]);
                return 1;
            } else {
                set_config_value(c, "");
            }
        } else {
            add_to_other(arg);
        }
    } else {
        char short_key[2] = {name_start[0], '\0'};
        xArgsCFG* c = find_config(short_key);
        if (c) {
            // Check if this is a flag option (no value)
            if (c->is_flag) {
                set_config_value(c, "");
            } else {
                char* value_start = name_start + 1;
                if (*value_start) {
                    set_config_value(c, value_start);
                } else if (i + 1 < argc && argv[i + 1][0] != '-') {
                    set_config_value(c, argv[i + 1]);
                    return 1;
                } else {
                    set_config_value(c, "");
                }
            }
        } else {
            add_to_other(arg);
        }
    }
    return 0;
}

void xargs_init(xArgsCFG* configs, int count, int argc, char* argv[]) {
    hash_init();
    internal_configs = configs;
    internal_count = count;
    free(other_args);
    other_args = NULL;
    other_args_len = 0;
    other_args_capacity = 0;

    for (int i = 0; i < count; i++) {
        if (configs[i].short_opt && configs[i].default_value) {
            char key[8];
            snprintf(key, sizeof(key), "-%c", configs[i].short_opt);
            hash_set(key, configs[i].default_value);
        }
        if (configs[i].long_opt && configs[i].default_value) {
            hash_set(configs[i].long_opt, configs[i].default_value);
        }
    }

    int used = 0;
    int positional = 0;
    for (int i = 1; i < argc; i += 1 + used) {
        used = 0;
        char* arg = argv[i];

        if (positional) {
            add_to_other(arg);
        } else if (strcmp(arg, "--") == 0) {
            positional = 1;
        } else if (strncmp(arg, "--", 2) == 0) {
            used = parse_arg(arg, i, argc, argv, 1);
        } else if (arg[0] == '-' && arg[1]) {
            used = parse_arg(arg, i, argc, argv, 0);
        } else {
            add_to_other(arg);
        }
    }
}

static inline const char* xargs_get_raw(const char* key) {
    size_t len = strlen(key);
    if (len == 1) {
        char hash_key[8];
        snprintf(hash_key, sizeof(hash_key), "-%c", key[0]);
        const char* val = hash_get(hash_key);
        if (val) return val;

        xArgsCFG* c = find_config(key);
        if (c && c->default_value) return c->default_value;
    } else {
        const char* val = hash_get(key);
        if (val) return val;

        xArgsCFG* c = find_config(key);
        if (c && c->default_value) return c->default_value;
    }
    return NULL;
}

const char* xargs_get_other() {
    return other_args ? other_args : "";
}

const char* xargs_get(const char* key) {
    if (!key || !*key) return NULL;
    const char* val = xargs_get_raw(key);
    // Positional input is arbitrary text, never a source of options or proxy settings.
    return val || find_config(key) ? val : getenv(key);
}

void xargs_cleanup() {
    for (int i = 0; i < HASH_SIZE; i++) {
        HashNode* node = hash_table[i];
        while (node) {
            HashNode* next = node->next;
            free(node->key);
            free(node->value);
            free(node);
            node = next;
        }
        hash_table[i] = NULL;
    }
    free(other_args);
    other_args = NULL;
    other_args_len = 0;
    other_args_capacity = 0;
    internal_configs = NULL;
    internal_count = 0;
    hash_initialized = 0;
}

#ifdef _WIN32
#include <windows.h>
void console_set_consolas_font() {
    BOOL output_utf8 = SetConsoleOutputCP(CP_UTF8);
    BOOL input_utf8 = SetConsoleCP(CP_UTF8);
    if (!output_utf8 || !input_utf8) {
        fprintf(stderr, "Warning：Failed to set console output to UTF-8; Chinese text may appear garbled.\n");
    }

    HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hConsole == INVALID_HANDLE_VALUE) {
        return;
    }

    CONSOLE_FONT_INFOEX cfi;
    cfi.cbSize = sizeof(CONSOLE_FONT_INFOEX);
    if (!GetCurrentConsoleFontEx(hConsole, FALSE, &cfi)) {
        return;
    }

    wcscpy_s(cfi.FaceName, LF_FACESIZE, L"Consolas");
    cfi.dwFontSize.X = 12;
    cfi.dwFontSize.Y = 24;
    cfi.FontWeight = FW_NORMAL;

    SetCurrentConsoleFontEx(hConsole, FALSE, &cfi);
}
#else
void console_set_consolas_font() {}
#endif
