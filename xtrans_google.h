#ifndef XTRANS_GOOGLE_H
#define XTRANS_GOOGLE_H

#include <stddef.h>

char* translate_google(const char* text, const char* source, const char* target, int verbose, const char* proxy);

// Concatenate translated segments in a Google response. Caller frees the result.
char* google_extract_translation(const char* json);

#endif // XTRANS_GOOGLE_H
