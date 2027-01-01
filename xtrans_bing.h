#ifndef BING_LONG_H
#define BING_LONG_H

#include <stddef.h>

// Dictionary lookup returns -1 for unsupported language pairs.
int translate_bing(const char* text, const char* source_lang, const char* target_lang, char* result, size_t result_len, int verbose, const char* proxy);

// Full-text translation.
int translate_bing_long(const char* text, const char* source_lang, const char* target_lang, char* result, size_t result_len, int verbose, const char* proxy);

#endif // BING_LONG_H
