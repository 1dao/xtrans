#ifndef XTRANS_TEXT_H
#define XTRANS_TEXT_H

#include <stddef.h>

/*
 * Return the end of the next translation chunk. The returned pointer is on a
 * UTF-8 code-point boundary and always advances when start is non-empty.
 */
const char* xtrans_next_chunk_end(const char* start, size_t max_bytes);

typedef struct xtrans_protection_s xtrans_protection_t;

/*
 * Replace Markdown code spans and technical literals with stable placeholders.
 * The translated output must be passed through xtrans_restore_text before use.
 */
int xtrans_protect_text(const char* input, char** protected_text,
                        xtrans_protection_t** protection);
int xtrans_validate_text(const char* translated, const xtrans_protection_t* protection);
int xtrans_restore_text(const char* translated, const xtrans_protection_t* protection,
                        char** restored_text);
void xtrans_free_protection(xtrans_protection_t* protection);

/*
 * Apply narrowly scoped Chinese technical terminology corrections. Rules run
 * only when their English source phrase is present in the same chunk.
 */
int xtrans_apply_zh_technical_glossary(const char* source, const char* target_lang,
                                       const char* translated, char** polished_text);

#endif
