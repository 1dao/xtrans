#include "xtrans_text.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char placeholder[24];
    char* original;
} protected_item_t;

struct xtrans_protection_s {
    protected_item_t* items;
    size_t count;
    size_t capacity;
};

typedef struct {
    char* data;
    size_t len;
    size_t capacity;
} text_buffer_t;

static size_t backtick_run(const char* p);
static int escaped_at(const char* start, const char* p);

static int buffer_append(text_buffer_t* buffer, const char* text, size_t len) {
    if (buffer->len + len + 1 > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 128;
        while (capacity < buffer->len + len + 1) {
            if (capacity > ((size_t)-1) / 2) {
                capacity = buffer->len + len + 1;
                break;
            }
            capacity *= 2;
        }
        char* grown = (char*)realloc(buffer->data, capacity);
        if (!grown) return 0;
        buffer->data = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->len, text, len);
    buffer->len += len;
    buffer->data[buffer->len] = '\0';
    return 1;
}

static char* duplicate_range(const char* start, size_t len) {
    char* copy = (char*)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, start, len);
    copy[len] = '\0';
    return copy;
}

static int add_protection(xtrans_protection_t* protection, const char* input,
                          const char* start, size_t len, text_buffer_t* output) {
    if (protection->count == protection->capacity) {
        size_t capacity = protection->capacity ? protection->capacity * 2 : 8;
        protected_item_t* grown = (protected_item_t*)realloc(
            protection->items, capacity * sizeof(*grown));
        if (!grown) return 0;
        protection->items = grown;
        protection->capacity = capacity;
    }

    protected_item_t* item = &protection->items[protection->count];
    unsigned serial = (unsigned)protection->count;
    int collision;
    do {
        snprintf(item->placeholder, sizeof(item->placeholder), "XQZ%04uZQX", serial++);
        collision = strstr(input, item->placeholder) != NULL;
        for (size_t i = 0; !collision && i < protection->count; i++) {
            collision = strcmp(protection->items[i].placeholder, item->placeholder) == 0;
        }
    } while (collision);

    item->original = duplicate_range(start, len);
    if (!item->original) return 0;
    if (!buffer_append(output, item->placeholder, strlen(item->placeholder))) {
        free(item->original);
        item->original = NULL;
        return 0;
    }
    protection->count++;
    return 1;
}

static const char* matching_backticks(const char* opening, size_t run) {
    const char* p = opening + run;
    while (*p) {
        if ((unsigned char)*p == 0x60) {
            size_t candidate = backtick_run(p);
            if (candidate == run) return p + run;
            p += candidate;
        } else {
            p++;
        }
    }
    return NULL;
}

static int technical_token_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '.' || c == '/' || c == '\\' ||
           c == '+' || c == '-' || c == '%' ||
           c == '<' || c == '>' || c == ':';
}

static int contains_percent_escape(const char* start, size_t len) {
    for (size_t i = 0; i + 2 < len; i++) {
        if (start[i] == '%' && isxdigit((unsigned char)start[i + 1]) &&
            isxdigit((unsigned char)start[i + 2])) {
            return 1;
        }
    }
    return 0;
}

static int token_equals(const char* start, size_t len, const char* literal) {
    return strlen(literal) == len && memcmp(start, literal, len) == 0;
}

static int is_technical_token(const char* start, size_t len) {
    if (len == 0) return 0;
    if (contains_percent_escape(start, len)) return 1;
    if (len == 1 && start[0] == '+') return 1;
    if (len >= 3 && start[0] == '-' && start[1] == '-' &&
        isalnum((unsigned char)start[2])) return 1;
    if (len >= 2 && start[0] == '-' && start[1] != '-' &&
        isalnum((unsigned char)start[1])) return 1;
    if (len >= 2 && start[len - 2] == '(' && start[len - 1] == ')') return 1;
    if (len >= 3 && start[0] == '0' && (start[1] == 'x' || start[1] == 'X')) {
        for (size_t i = 2; i < len; i++) {
            if (!isxdigit((unsigned char)start[i])) return 0;
        }
        return 1;
    }
    if (token_equals(start, len, "ls-tree") ||
        token_equals(start, len, "diff-tree") ||
        token_equals(start, len, "rev-parse") ||
        token_equals(start, len, "receive-pack") ||
        token_equals(start, len, "diff-content")) {
        return 1;
    }

    for (size_t i = 0; i < len; i++) {
        if (start[i] == '/' || start[i] == '\\' || start[i] == '_') return 1;
        if (start[i] == '+' && i + 1 < len && start[i + 1] == '+') return 1;
        if (start[i] == '.' && i + 1 < len &&
            (isalnum((unsigned char)start[i + 1]) || start[i + 1] == '_')) {
            return 1;
        }
    }
    return 0;
}

static const char* matching_quote(const char* opening) {
    char quote = *opening;
    const char* p = opening + 1;
    while (*p && (size_t)(p - opening) <= 80) {
        if (*p == quote && !escaped_at(opening + 1, p)) return p + 1;
        if (*p == '\r' || *p == '\n') return NULL;
        p++;
    }
    return NULL;
}

static int quoted_technical_literal(const char* opening, const char* end) {
    const char* start = opening + 1;
    size_t len = (size_t)(end - start - 1);
    if (is_technical_token(start, len)) return 1;
    if (len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        if (start[i] != '.' && start[i] != '+' && start[i] != '-' &&
            start[i] != '\\') {
            return 0;
        }
    }
    return 1;
}

void xtrans_free_protection(xtrans_protection_t* protection) {
    if (!protection) return;
    for (size_t i = 0; i < protection->count; i++) {
        free(protection->items[i].original);
    }
    free(protection->items);
    free(protection);
}

int xtrans_protect_text(const char* input, char** protected_text,
                        xtrans_protection_t** protection_out) {
    if (!input || !protected_text || !protection_out) return 0;

    xtrans_protection_t* protection =
        (xtrans_protection_t*)calloc(1, sizeof(*protection));
    if (!protection) return 0;

    text_buffer_t output = {0};
    const char* p = input;
    while (*p) {
        if ((*p == '\'' || *p == '"') &&
            (p == input || !isalnum((unsigned char)p[-1]))) {
            const char* end = matching_quote(p);
            if (end && quoted_technical_literal(p, end)) {
                if (!add_protection(protection, input, p, (size_t)(end - p), &output)) {
                    free(output.data);
                    xtrans_free_protection(protection);
                    return 0;
                }
                p = end;
                continue;
            }
        }

        if ((unsigned char)*p == 0x60) {
            size_t run = backtick_run(p);
            const char* end = matching_backticks(p, run);
            if (end) {
                if (!add_protection(protection, input, p, (size_t)(end - p), &output)) {
                    free(output.data);
                    xtrans_free_protection(protection);
                    return 0;
                }
                p = end;
                continue;
            }
        }

        if (technical_token_char((unsigned char)*p)) {
            const char* end = p;
            while (*end && technical_token_char((unsigned char)*end)) end++;
            // Keep a function's own () but leave surrounding prose parentheses alone.
            if (end[0] == '(' && end[1] == ')') end += 2;
            size_t len = (size_t)(end - p);
            while (len > 0 && (p[len - 1] == ':' || p[len - 1] == '.')) len--;
            int option_inside_word = p > input && p[0] == '-' &&
                                     isalnum((unsigned char)p[-1]);
            if (!option_inside_word && is_technical_token(p, len)) {
                if (!add_protection(protection, input, p, len, &output)) {
                    free(output.data);
                    xtrans_free_protection(protection);
                    return 0;
                }
                p += len;
                continue;
            }
        }

        if (!buffer_append(&output, p, 1)) {
            free(output.data);
            xtrans_free_protection(protection);
            return 0;
        }
        p++;
    }

    if (!output.data) {
        output.data = duplicate_range("", 0);
        if (!output.data) {
            xtrans_free_protection(protection);
            return 0;
        }
    }
    *protected_text = output.data;
    *protection_out = protection;
    return 1;
}

static size_t placeholder_occurrences(const char* text, const char* placeholder) {
    size_t count = 0;
    size_t len = strlen(placeholder);
    const char* p = text;
    while ((p = strstr(p, placeholder)) != NULL) {
        count++;
        p += len;
    }
    return count;
}

int xtrans_validate_text(const char* translated, const xtrans_protection_t* protection) {
    if (!translated || !protection) return 0;

    for (size_t i = 0; i < protection->count; i++) {
        size_t expected = 0;
        int first = 1;
        for (size_t j = 0; j < i; j++) {
            if (strcmp(protection->items[i].original, protection->items[j].original) == 0) {
                first = 0;
                break;
            }
        }
        if (!first) continue;

        // A token may also appear inside another protected span, e.g. --root
        // alongside a Markdown example containing the same option.
        for (size_t j = 0; j < protection->count; j++) {
            expected += placeholder_occurrences(protection->items[j].original,
                                                protection->items[i].original);
        }
        if (placeholder_occurrences(translated, protection->items[i].original) != expected) {
            return 0;
        }
    }
    return 1;
}

int xtrans_restore_text(const char* translated, const xtrans_protection_t* protection,
                        char** restored_text) {
    if (!translated || !protection || !restored_text) return 0;

    for (size_t i = 0; i < protection->count; i++) {
        if (placeholder_occurrences(translated, protection->items[i].placeholder) != 1) {
            return 0;
        }
    }

    text_buffer_t output = {0};
    const char* p = translated;
    while (*p) {
        const protected_item_t* matched = NULL;
        for (size_t i = 0; i < protection->count; i++) {
            size_t placeholder_len = strlen(protection->items[i].placeholder);
            if (strncmp(p, protection->items[i].placeholder, placeholder_len) == 0) {
                matched = &protection->items[i];
                break;
            }
        }

        if (matched) {
            if (!buffer_append(&output, matched->original, strlen(matched->original))) {
                free(output.data);
                return 0;
            }
            p += strlen(matched->placeholder);
        } else {
            if (!buffer_append(&output, p, 1)) {
                free(output.data);
                return 0;
            }
            p++;
        }
    }

    if (!output.data) {
        output.data = duplicate_range("", 0);
        if (!output.data) return 0;
    }
    *restored_text = output.data;
    return 1;
}

typedef struct {
    const char* source_trigger;
    const char* mistranslation;
    const char* preferred;
} glossary_rule_t;

static const glossary_rule_t ZH_TECHNICAL_GLOSSARY[] = {
    {"percent-decoded", "百分比解码", "百分号解码"},
    {"percent-decoded", "百分号编码 -decoded", "百分号解码"},
    {"percent-decoded", "百分比编码 -decoded", "百分号解码"},
    {"form-encoding", "form-encoding", "表单编码"},
    {"short allowlist", "短期允许列表", "小型允许列表"},
    {"attachment disposition", "附件处理方式", "Content-Disposition: attachment"},
    {"attachment disposition", "附件处置", "Content-Disposition: attachment"},
    {"content-type headers", "内容类型头", "Content-Type 响应头"},
    {"content-type headers", "内容-type 头部", "Content-Type 响应头"},
    {"returning hunks", "返回hunks", "返回差异块"}
};

static char* replace_all(const char* input, const char* needle, const char* replacement) {
    size_t needle_len = strlen(needle);
    if (needle_len == 0 || !strstr(input, needle)) return duplicate_range(input, strlen(input));

    text_buffer_t output = {0};
    const char* p = input;
    const char* match;
    while ((match = strstr(p, needle)) != NULL) {
        if (!buffer_append(&output, p, (size_t)(match - p)) ||
            !buffer_append(&output, replacement, strlen(replacement))) {
            free(output.data);
            return NULL;
        }
        p = match + needle_len;
    }
    if (!buffer_append(&output, p, strlen(p))) {
        free(output.data);
        return NULL;
    }
    return output.data;
}

static int source_contains_phrase(const char* source, const char* phrase) {
    for (const char* candidate = source; *candidate; candidate++) {
        const char* s = candidate;
        const char* p = phrase;
        while (*p) {
            if (isspace((unsigned char)*p)) {
                if (!isspace((unsigned char)*s)) break;
                while (isspace((unsigned char)*p)) p++;
                while (isspace((unsigned char)*s)) s++;
            } else if (*s == *p) {
                s++;
                p++;
            } else {
                break;
            }
        }
        if (*p == '\0') return 1;
    }
    return 0;
}

int xtrans_apply_zh_technical_glossary(const char* source, const char* target_lang,
                                       const char* translated, char** polished_text) {
    if (!source || !target_lang || !translated || !polished_text) return 0;
    int is_simplified_zh =
        (target_lang[0] == 'z' || target_lang[0] == 'Z') &&
        (target_lang[1] == 'h' || target_lang[1] == 'H') &&
        (target_lang[2] == '\0' ||
         (target_lang[2] == '-' &&
          (target_lang[3] == 'c' || target_lang[3] == 'C') &&
          (target_lang[4] == 'n' || target_lang[4] == 'N') &&
          target_lang[5] == '\0'));
    if (!is_simplified_zh) {
        *polished_text = duplicate_range(translated, strlen(translated));
        return *polished_text != NULL;
    }

    char* current = duplicate_range(translated, strlen(translated));
    if (!current) return 0;
    size_t rule_count = sizeof(ZH_TECHNICAL_GLOSSARY) / sizeof(ZH_TECHNICAL_GLOSSARY[0]);
    for (size_t i = 0; i < rule_count; i++) {
        const glossary_rule_t* rule = &ZH_TECHNICAL_GLOSSARY[i];
        if (!source_contains_phrase(source, rule->source_trigger) ||
            !strstr(current, rule->mistranslation)) {
            continue;
        }
        char* replaced = replace_all(current, rule->mistranslation, rule->preferred);
        if (!replaced) {
            free(current);
            return 0;
        }
        free(current);
        current = replaced;
    }
    *polished_text = current;
    return 1;
}

static int utf8_next(const char* s, unsigned* cp) {
    const unsigned char* u = (const unsigned char*)s;
    unsigned char c = u[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && (u[1] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x1F) << 6) | (unsigned)(u[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && (u[1] & 0xC0) == 0x80 &&
        (u[2] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x0F) << 12) |
              ((unsigned)(u[1] & 0x3F) << 6) |
              (unsigned)(u[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && (u[1] & 0xC0) == 0x80 &&
        (u[2] & 0xC0) == 0x80 && (u[3] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x07) << 18) |
              ((unsigned)(u[1] & 0x3F) << 12) |
              ((unsigned)(u[2] & 0x3F) << 6) |
              (unsigned)(u[3] & 0x3F);
        return 4;
    }
    *cp = c;
    return 1;
}

static int is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int escaped_at(const char* start, const char* p) {
    size_t slashes = 0;
    while (p > start && p[-1] == '\\') {
        slashes++;
        p--;
    }
    return (slashes & 1U) != 0;
}

static size_t backtick_run(const char* p) {
    size_t count = 0;
    while ((unsigned char)p[count] == 0x60) count++;
    return count;
}

static int ascii_sentence_end(const char* start, const char* punctuation,
                              const char* after, unsigned cp) {
    if (cp != '.' && cp != '!' && cp != '?' && cp != ';') return 0;
    if (*after && !is_ascii_space((unsigned char)*after)) return 0;

    if (cp == '.') {
        const char* q = punctuation;
        while (q > start && !is_ascii_space((unsigned char)q[-1])) q--;
        for (const char* r = q; r < punctuation; r++) {
            if (*r == '.') return 0;
        }
    }
    return 1;
}

const char* xtrans_next_chunk_end(const char* start, size_t max_bytes) {
    if (!start || !*start || max_bytes == 0) return start;

    const char* p = start;
    const char* last_strong = NULL;
    const char* last_space = NULL;
    size_t bytes = 0;
    size_t code_ticks = 0;

    while (*p) {
        if ((unsigned char)*p == 0x60 && !escaped_at(start, p)) {
            size_t run = backtick_run(p);
            if (bytes + run > max_bytes && bytes > 0) break;
            if (code_ticks == 0) {
                code_ticks = run;
            } else if (code_ticks == run) {
                code_ticks = 0;
            }
            p += run;
            bytes += run;
            continue;
        }

        unsigned cp;
        int width = utf8_next(p, &cp);
        if (bytes + (size_t)width > max_bytes && bytes > 0) break;

        const char* current = p;
        p += width;
        bytes += (size_t)width;

        if (code_ticks != 0) continue;

        if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF1B ||
            ascii_sentence_end(start, current, p, cp)) {
            last_strong = p;
        }

        if (cp == '\n') {
            const char* next = p;
            if (*next == '\r') next++;
            if (*next == '\n') {
                last_strong = p;
            } else {
                while (*next == ' ' || *next == '\t') next++;
                if ((*next == '-' || *next == '*' || *next == '+') && next[1] == ' ') {
                    last_strong = p;
                }
            }
            last_space = p;
        } else if (cp == ' ' || cp == '\t' || cp == '\r') {
            last_space = p;
        }
    }

    if (!*p) return p;
    if (last_strong && last_strong > start) return last_strong;
    if (last_space && last_space > start) return last_space;
    if (p > start) return p;

    unsigned ignored;
    return start + utf8_next(start, &ignored);
}
