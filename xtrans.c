#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "xargs.h"
#include "xhttpc.h"
#include "xtrans_bing.h"
#include "xtrans_google.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <sys/select.h>
#endif

// Output buffer size for Bing engines. Input is chunked before it gets here, but
// one chunk can still expand past the old 1024-byte cap, and bing_translate
// silently drops any result that does not fit in result_len.
#define XTRANS_RESULT_MAX 8192

// Language codes mapping
typedef struct {
    const char* code;
    const char* name;
} lang_info_t;

static const lang_info_t LANGUAGE_NAMES[] = {
    {"af", "Afrikaans"}, {"sq", "Albanian"}, {"ar", "Arabic"}, {"hy", "Armenian"},
    {"az", "Azerbaijani"}, {"eu", "Basque"}, {"bn", "Bengali"}, {"bs", "Bosnian"},
    {"bg", "Bulgarian"}, {"ca", "Catalan"}, {"zh", "Chinese"}, {"zh-cn", "Chinese Simplified"},
    {"zh-tw", "Chinese Traditional"}, {"hr", "Croatian"}, {"cs", "Czech"}, {"da", "Danish"},
    {"nl", "Dutch"}, {"en", "English"}, {"eo", "Esperanto"}, {"et", "Estonian"},
    {"tl", "Filipino"}, {"fi", "Finnish"}, {"fr", "French"}, {"gl", "Galician"},
    {"ka", "Georgian"}, {"de", "German"}, {"el", "Greek"}, {"gu", "Gujarati"},
    {"ht", "Haitian Creole"}, {"ha", "Hausa"}, {"he", "Hebrew"}, {"hi", "Hindi"},
    {"hu", "Hungarian"}, {"is", "Icelandic"}, {"id", "Indonesian"}, {"ga", "Irish"},
    {"it", "Italian"}, {"ja", "Japanese"}, {"kn", "Kannada"}, {"kk", "Kazakh"},
    {"km", "Khmer"}, {"ko", "Korean"}, {"ku", "Kurdish"}, {"ky", "Kyrgyz"},
    {"lo", "Lao"}, {"la", "Latin"}, {"lv", "Latvian"}, {"lt", "Lithuanian"},
    {"lb", "Luxembourgish"}, {"mk", "Macedonian"}, {"mg", "Malagasy"}, {"ms", "Malay"},
    {"ml", "Malayalam"}, {"mt", "Maltese"}, {"mi", "Maori"}, {"mr", "Marathi"},
    {"mn", "Mongolian"}, {"my", "Myanmar"}, {"ne", "Nepali"}, {"no", "Norwegian"},
    {"ps", "Pashto"}, {"fa", "Persian"}, {"pl", "Polish"}, {"pt", "Portuguese"},
    {"pa", "Punjabi"}, {"ro", "Romanian"}, {"ru", "Russian"}, {"sm", "Samoan"},
    {"gd", "Scots Gaelic"}, {"sr", "Serbian"}, {"sn", "Shona"}, {"sd", "Sindhi"},
    {"si", "Sinhala"}, {"sk", "Slovak"}, {"sl", "Slovenian"}, {"so", "Somali"},
    {"es", "Spanish"}, {"su", "Sundanese"}, {"sw", "Swahili"}, {"sv", "Swedish"},
    {"tg", "Tajik"}, {"ta", "Tamil"}, {"te", "Telugu"}, {"th", "Thai"},
    {"tr", "Turkish"}, {"uk", "Ukrainian"}, {"ur", "Urdu"}, {"ug", "Uyghur"},
    {"uz", "Uzbek"}, {"vi", "Vietnamese"}, {"cy", "Welsh"}, {"xh", "Xhosa"},
    {"yi", "Yiddish"}, {"yo", "Yoruba"}, {"zu", "Zulu"},
    {NULL, NULL}
};

// MyMemory translation function
char* translate_mymemory(const char* text, const char* source, const char* target, int verbose, const char* proxy) {
    // Convert text to UTF-8. Callers chunk the input first, so a fixed buffer is
    // enough here (see engine_chunk_bytes).
    char utf8_buf[2048] = { 0 };
    int utf8_len = httpc_any_to_utf8(text, utf8_buf, sizeof(utf8_buf));
    if (utf8_len < 0) {
        fprintf(stderr, "Failed to convert text to UTF-8\n");
        return NULL;
    }

    // URL encode text
    char* encoded_text = httpc_url_encode(utf8_buf);
    if (!encoded_text) {
        fprintf(stderr, "Failed to encode text\n");
        return NULL;
    }

    char url[4096];
    snprintf(url, sizeof(url),
             "/get?q=%s&langpair=%s|%s",
             encoded_text, source, target);
    free(encoded_text);

    // Configure HTTP client
    httpc_config_t config = {
        .server_host = "api.mymemory.translated.net",
        .server_port = "443",
        .is_https = 1,
        .ca_cert_path = "",
        .debug_level = verbose ? 1 : 0,

        // HTTP request (complete string)
        .request = NULL,

        // HTTP request components (not used when request is provided)
        .method = "GET",
        .url_path = url,
        .content_type = NULL,
        .user_agent = NULL,
        .data = NULL,
        .data_length = 0,
        .extra_headers = "Accept: application/json",

        // Proxy configuration
        .proxy = proxy
    };

    // Initialize client and send request
    httpc_client_t* client = httpc_client_init(&config);
    if (!client) {
        fprintf(stderr, "Failed to initialize HTTP client\n");
        return NULL;
    }

    // Receive response
    char response_buffer[512*1024];
    size_t actual_read = 0;

    httpc_err_t err = httpc_client_request(client, response_buffer, sizeof(response_buffer), &actual_read);
    httpc_client_free(client);

    if (err != HTTPC_SUCCESS) {
        fprintf(stderr, "HTTP request failed with error %d\n", err);
        return NULL;
    }
    response_buffer[actual_read] = '\0';
    if (verbose) {
        printf("[DEBUG] HTTP Response Data:\n%s\n", response_buffer);
    }

    // Extract JSON body from HTTP response
    char* json_start = strstr(response_buffer, "\r\n\r\n");
    if (!json_start) {
        fprintf(stderr, "Invalid HTTP response format\n");
        return NULL;
    }
    json_start += 4;

    char buff[1024*10];
    if (!httpc_extract_pattern(json_start, "\"translatedText\":\"", "\"", buff, sizeof(buff))) {
        fprintf(stderr, "Failed to extract params_AbusePreventionHelper from response\n");
        return NULL;
    }

    char* result = malloc(strlen(buff) + 1);
    if (!result) {
        fprintf(stderr, "Failed to allocate memory\n");
        return NULL;
    }
    strcpy(result, buff);
    return result;
}

// Bing translation function (from xtrans.c)
// Returns: >0 on success, 0 on failure, -1 on unsupported language pair
int translate_bing(const char* text, const char* source_lang, const char* target_lang, char* result, size_t result_len, int verbose, const char* proxy) {
    if (!text || !result || result_len == 0) return 0;

    if (!source_lang || !target_lang) {
        fprintf(stderr, "[DEBUG] translate_bing: source_lang or target_lang is NULL\n");
        return 0;
    }

    // Check if Bing supports this language pair (Bing dict only supports Chinese and English)
    int is_zh_source = (strcmp(source_lang, "zh") == 0 || strcmp(source_lang, "zh-cn") == 0 || strcmp(source_lang, "zh-tw") == 0);
    int is_zh_target = (strcmp(target_lang, "zh") == 0 || strcmp(target_lang, "zh-cn") == 0 || strcmp(target_lang, "zh-tw") == 0);
    int is_en_source = (strcmp(source_lang, "en") == 0);
    int is_en_target = (strcmp(target_lang, "en") == 0);

    // Bing dict only supports Chinese <-> English
    int is_supported = ((is_zh_source && is_en_target) || (is_en_source && is_zh_target));

    if (!is_supported) {
        return -1;  // Signal unsupported language pair
    }

    // URL encode text
    char* encoded_text = httpc_url_encode(text);
    if (!encoded_text) {
        fprintf(stderr, "Failed to encode text\n");
        return 0;
    }

    // Build request - use proper setlang parameter based on language direction
    char url[2048];
    if (is_zh_source && is_en_target) {
        // Chinese to English
        snprintf(url, sizeof(url), "/dict/search?q=%s&mkt=zh-CN&setlang=en", encoded_text);
    } else {
        // English to Chinese
        snprintf(url, sizeof(url), "/dict/search?q=%s&mkt=zh-CN&setlang=zh", encoded_text);
    }
    free(encoded_text);

    // Configure HTTP client
    httpc_config_t config = {
        .server_host = "cn.bing.com",
        .server_port = "443",
        .is_https = 1,
        .ca_cert_path = "",
        .debug_level = verbose ? 1 : 0,

        // HTTP request (complete string)
        .request = NULL,

        // HTTP request components (not used when request is provided)
        .method = "GET",
        .url_path = url,
        .content_type = NULL,
        .user_agent = NULL,
        .data = NULL,
        .data_length = 0,
        .extra_headers = NULL,

        // Proxy configuration
        .proxy = proxy
    };

    // Initialize client and send request
    httpc_client_t* client = httpc_client_init(&config);
    if (!client) {
        fprintf(stderr, "Failed to initialize HTTP client\n");
        return 0;
    }

    // Receive response
    char response_buffer[16384];
    size_t actual_read = 0;

    httpc_err_t err = httpc_client_request(client, response_buffer, sizeof(response_buffer), &actual_read);
    httpc_client_free(client);

    if (err != HTTPC_SUCCESS) {
        if (verbose) {
            fprintf(stderr, "Bing request failed with error %d\n", err);
        }
        return 0;
    }

    if (verbose) {
        printf("Bing Response:\n%s\n", response_buffer);
    }

    // Parse Bing response
    const char* meta_start = strstr(response_buffer, "<meta name=\"description\" content=\"");
    if (!meta_start) {
        if (verbose) {
            fprintf(stderr, "Bing parse failed: no meta description found\n");
        }
        return 0;
    }

    meta_start += strlen("<meta name=\"description\" content=\"");

    const char* web_end = strstr(meta_start, "\" />");
    if (!web_end) {
        web_end = response_buffer + strlen(response_buffer);
    }

    size_t web_len = web_end - meta_start;
    size_t copy_len = (web_len > result_len - 1) ? result_len - 1 : web_len;
    strncpy(result, meta_start, copy_len);
    result[copy_len] = '\0';

    if (verbose) {
        printf("Extracted Bing result: %s\n", result);
    }

    return 1;
}

// Helper function to check if Bing result indicates failed translation
int is_bing_translation_failed(const char* result) {
    if (!result || strlen(result) == 0) return 1;

    // Check for failed/placeholder responses
    if (strstr(result, "search?q=") != NULL) return 1;

    // Check for generic dictionary responses (no actual translation)
    if (strcmp(result, "Dictionary") == 0) return 1;
    if (strcmp(result, "词典") == 0) return 1;

    // Check if result just repeats the input or is too short
    if (strlen(result) < 3) return 1;

    return 0;
}

// Hybrid translation function with engine tracking
char* translate_hybrid_with_engine(const char* text, const char* source_lang, const char* target_lang, int verbose, const char** engine_used, const char* proxy) {
    *engine_used = "Bing";  // Default to Bing Long

    size_t input_len = strlen(text);
    if (input_len > (((size_t)-1) - 1) / 3) {
        fprintf(stderr, "Input text is too large\n");
        return NULL;
    }

    size_t utf8_buf_len = input_len * 3 + 1;
    char* utf8_buf = (char*)malloc(utf8_buf_len);
    if (!utf8_buf) {
        fprintf(stderr, "Failed to allocate memory for UTF-8 input\n");
        return NULL;
    }
    utf8_buf[0] = '\0';

    int utf8_len = httpc_any_to_utf8(text, utf8_buf, utf8_buf_len);
    if (utf8_len < 0) {
        fprintf(stderr, "Encode input failed\n");
        free(utf8_buf);
        return NULL;
    }

    if (verbose) {
        printf("Trying Bing translation first (text length: %zu)\n", strlen(text));
    }

    char* result = NULL;

    // 1) Try the Bing dictionary for short phrases.
    char* bing_result = malloc(XTRANS_RESULT_MAX);
    if (bing_result) {
        int bing_status = translate_bing(utf8_buf, source_lang, target_lang, bing_result, XTRANS_RESULT_MAX, verbose, proxy);
        if (bing_status > 0 && !is_bing_translation_failed(bing_result)) {
            if (verbose) printf("[DEBUG] Bing dictionary result is valid\n");
            *engine_used = "Bing";
            result = bing_result;
        } else {
            free(bing_result);
        }
    }

    // 2) Fall back to the Bing full-text translator (www.bing.com).
    if (!result) {
        if (verbose) printf("[DEBUG] Falling back to Bing Long\n");
        char* long_result = malloc(XTRANS_RESULT_MAX);
        if (long_result) {
            if (translate_bing_long(utf8_buf, source_lang, target_lang, long_result, XTRANS_RESULT_MAX, verbose, proxy) > 0) {
                *engine_used = "Bing Long";
                result = long_result;
            } else {
                free(long_result);
            }
        }
    }

    // 3) Last resort: MyMemory. Reachable where www.bing.com is blocked
    //    (e.g. mainland China without a proxy), so long text still translates.
    if (!result) {
        if (verbose) printf("[DEBUG] Falling back to MyMemory\n");
        char* mm = translate_mymemory(utf8_buf, source_lang, target_lang, verbose, proxy);
        if (mm) {
            *engine_used = "MyMemory";
            result = mm;
        }
    }

    free(utf8_buf);
    return result;
}

// List supported languages
void list_languages() {
    printf("Supported languages:\n");
    for (int i = 0; LANGUAGE_NAMES[i].code; i++) {
        printf("  %-8s - %s\n", LANGUAGE_NAMES[i].code, LANGUAGE_NAMES[i].name);
    }
}

// Print usage
void print_usage(const char* program_name) {
    printf("Usage: %s [OPTIONS] TEXT\n\n", program_name);
    printf("Translation tool using hybrid approach (Bing + MyMemory) with mbedtls HTTPS support\n\n");
    printf("Options:\n");
    printf("  -s, --source LANG    Source language (default: auto)\n");
    printf("  -t, --target LANG    Target language (default: auto-detect)\n");
    printf("  -e, --engine ENGINE   Translation engine (default: hybrid)\n");
    printf("  -l, --list           List supported languages\n");
    printf("  -v, --verbose        Verbose output\n");
    printf("  -h, --help           Show this help message\n");
    printf("  -x, --proxy URL      Proxy server URL (e.g., socks5://127.0.0.1:1080 or http://127.0.0.1:8888)\n");
    printf("  --no-bing           Disable Bing translation, use MyMemory only\n");
    printf("\n");
    printf("Engines:\n");
    printf("  hybrid (default) - Try Bing for short sentences, fallback to MyMemory\n");
    printf("  mymemory        - Use MyMemory only\n");
    printf("  bing            - Use Bing only\n");
    printf("  google          - Use Google only\n");
    printf("\n");
    printf("Examples:\n");
    printf("  %s \"Hello world\"           # Auto-detect, translate to Chinese\n", program_name);
    printf("  %s \"Hello\" -t zh-cn        # English to Chinese\n", program_name);
    printf("  %s \"你好\" -t en             # Chinese to English\n", program_name);
    printf("  %s --engine bing 你好      # Force Bing translation\n", program_name);
    printf("  %s -e mymemory Hello       # Force MyMemory translation\n", program_name);
    printf("  %s --list                  # Show supported languages\n", program_name);
    printf("\n");
    printf("NOTICE: \n");
    printf("    Optimization: Short sentences (<100 chars) use Bing for fast translation,\n");
    printf("    Long sentences use MyMemory. Enable --verbose to see which service is used.\n");
    printf("\n");
}

// ---------------------------------------------------------------------------
// Interactive input + output formatting helpers
// ---------------------------------------------------------------------------

// Append n bytes to a growable string buffer; returns 1 on success.
static int sb_append(char** buf, size_t* len, size_t* cap, const char* src, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap : 256;
        while (nc < *len + n + 1) {
            if (nc > ((size_t)-1) / 2) { nc = *len + n + 1; break; }
            nc *= 2;
        }
        char* p = (char*)realloc(*buf, nc);
        if (!p) return 0;
        *buf = p;
        *cap = nc;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 1;
}

// Read one logical line (newline stripped) from stdin, appending into buf.
// Returns 1 if any data was read, 0 on EOF before reading anything.
static int read_line_append(char** buf, size_t* len, size_t* cap) {
    char chunk[4096];
    int got = 0;
    for (;;) {
        if (!fgets(chunk, sizeof(chunk), stdin)) {
            return got;
        }
        got = 1;
        size_t cl = strlen(chunk);
        int has_nl = (cl > 0 && chunk[cl - 1] == '\n');
        if (has_nl) {
            cl--;
            if (cl > 0 && chunk[cl - 1] == '\r') cl--;
        }
        if (!sb_append(buf, len, cap, chunk, cl)) return got;
        if (has_nl) break;
    }
    return 1;
}

// Is stdin an interactive console (where we can peek for pasted input)?
static int stdin_is_console(void) {
#ifdef _WIN32
    DWORD mode;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    return h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
#else
    return isatty(STDIN_FILENO);
#endif
}

// Return 1 if more input is already queued (i.e. a multi-line paste is in
// progress) within wait_ms milliseconds, 0 otherwise. A paste delivers all of
// its lines to the input buffer at once, so right after reading one line the
// remaining lines are already waiting; manual typing leaves nothing queued.
static int input_pending(unsigned wait_ms) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD start = GetTickCount();
    if (h == INVALID_HANDLE_VALUE) return 0;
    for (;;) {
        DWORD elapsed = GetTickCount() - start;
        if (elapsed >= wait_ms) return 0;

        // The console input handle is signaled while its buffer is non-empty,
        // so block in the kernel rather than polling for the remaining budget.
        if (WaitForSingleObject(h, wait_ms - elapsed) != WAIT_OBJECT_0) return 0;

        INPUT_RECORD recs[64];
        DWORD got = 0;
        if (!PeekConsoleInputW(h, recs, 64, &got)) return 0;
        if (got == 0) continue;

        for (DWORD i = 0; i < got; i++) {
            if (recs[i].EventType == KEY_EVENT &&
                recs[i].Event.KeyEvent.bKeyDown &&
                (recs[i].Event.KeyEvent.uChar.UnicodeChar != 0 ||
                 recs[i].Event.KeyEvent.wVirtualKeyCode == VK_RETURN)) {
                return 1;  // a real keystroke, left in the buffer for the reader
            }
        }

        // Only mouse / resize / focus events. Drain exactly the records we just
        // peeked - leaving them would keep the handle signaled and turn the wait
        // above into a busy loop. Records arriving later sit past this range, so
        // an incoming keystroke cannot be swallowed here.
        DWORD dropped = 0;
        if (!ReadConsoleInputW(h, recs, got, &dropped) || dropped == 0) return 0;
    }
#else
    fd_set set;
    struct timeval tv;
    FD_ZERO(&set);
    FD_SET(STDIN_FILENO, &set);
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    return select(STDIN_FILENO + 1, &set, NULL, NULL, &tv) > 0;
#endif
}

// Convert the backslash escapes the response parsers leave behind (newline, tab,
// carriage return, quote, slash, backslash) in place. \uXXXX is already decoded
// upstream by httpc_decode_unicode. The result is never longer than the input,
// so the in-place rewrite is safe.
static void unescape_inplace(char* s) {
    char* r = s;
    char* w = s;
    while (*r) {
        if (*r != '\\' || r[1] == '\0') {
            *w++ = *r++;
            continue;
        }
        switch (r[1]) {
            case 'n': *w++ = '\n'; r += 2; break;
            case 't': *w++ = '\t'; r += 2; break;
            case 'r': *w++ = '\r'; r += 2; break;
            case '"': *w++ = '"';  r += 2; break;
            case '/': *w++ = '/';  r += 2; break;
            case '\\': *w++ = '\\'; r += 2; break;
            default:
                *w++ = *r++;  // unknown escape: keep backslash, copy next normally
                break;
        }
    }
    *w = '\0';
}

// Decode one UTF-8 code point at s; returns bytes consumed, stores it in *cp.
static int utf8_next(const char* s, unsigned* cp) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x1F) << 6) | (unsigned)(s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x0F) << 12) | ((unsigned)(s[1] & 0x3F) << 6) |
              (unsigned)(s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
        (s[3] & 0xC0) == 0x80) {
        *cp = ((unsigned)(c & 0x07) << 18) | ((unsigned)(s[1] & 0x3F) << 12) |
              ((unsigned)(s[2] & 0x3F) << 6) | (unsigned)(s[3] & 0x3F);
        return 4;
    }
    *cp = c;  // invalid byte, pass through
    return 1;
}

// Safe per-request chunk size (bytes) for each engine's upstream limit.
static size_t engine_chunk_bytes(const char* engine) {
    if (!engine) return 400;
    if (strcmp(engine, "mymemory") == 0) return 400;   // MyMemory ~500 char cap
    if (strcmp(engine, "google") == 0) return 1200;
    // Bing silently returns a partial translation for long input (measured: an
    // 800-byte block came back translated only through its first ~530 bytes),
    // so stay well under that.
    if (strcmp(engine, "bing") == 0) return 400;
    return 400;                                         // hybrid: small enough to fall back to MyMemory
}

// Targets that don't use spaces between words (no separator when stitching).
static int is_cjk_lang(const char* lang) {
    if (!lang) return 0;
    return strncmp(lang, "zh", 2) == 0 || strcmp(lang, "ja") == 0 ||
           strcmp(lang, "ko") == 0 || strcmp(lang, "yue") == 0;
}

// Return the end of the next chunk starting at `start`: at most max_bytes,
// preferring to break right after sentence punctuation, then after whitespace,
// never splitting a UTF-8 code point. Always advances by at least one code point.
static const char* next_chunk_end(const char* start, size_t max_bytes) {
    const char* p = start;
    const char* last_sentence = NULL;  // just after sentence-ending punctuation
    const char* last_space = NULL;     // just after a space / newline
    size_t bytes = 0;

    while (*p) {
        unsigned cp;
        int n = utf8_next(p, &cp);
        if (bytes + (size_t)n > max_bytes && bytes > 0) {
            if (last_sentence) return last_sentence;
            if (last_space) return last_space;
            return p;  // hard break on a code-point boundary
        }
        p += n;
        bytes += (size_t)n;

        if (cp == 0x3002 /* 。 */ || cp == 0xFF01 /* ！ */ || cp == 0xFF1F /* ？ */ ||
            cp == 0xFF1B /* ； */ || cp == '.' || cp == '!' || cp == '?' ||
            cp == ';' || cp == '\n') {
            last_sentence = p;
        } else if (cp == ' ' || cp == '\t' || cp == '\r') {
            last_space = p;
        }
    }
    return p;
}

// Translate a single chunk with the chosen engine; returns a malloc'd result
// (caller frees) or NULL on failure. *engine_used is set to the engine label.
static char* translate_one(const char* text, const char* source_lang,
                           const char* target_lang, const char* engine,
                           int verbose, const char* proxy, const char** engine_used) {
    char* result = NULL;
    *engine_used = "unknown";

    if (strcmp(engine, "mymemory") == 0) {
        *engine_used = "MyMemory";
        result = translate_mymemory(text, source_lang, target_lang, verbose ? 1 : 0, proxy);
    } else if (strcmp(engine, "bing") == 0) {
        *engine_used = "Bing";
        char* bing_result = malloc(XTRANS_RESULT_MAX);
        if (bing_result && translate_bing_long(text, source_lang, target_lang, bing_result, XTRANS_RESULT_MAX, verbose ? 1 : 0, proxy)) {
            result = bing_result;
        } else {
            if (bing_result) free(bing_result);
            result = NULL;
        }
    } else if (strcmp(engine, "google") == 0) {
        *engine_used = "Google";
        result = translate_google(text, source_lang, target_lang, verbose ? 1 : 0, proxy);
    } else if (strcmp(engine, "deepl") == 0) {
        result = NULL;  // reserved
    } else if (strcmp(engine, "yandex") == 0) {
        result = NULL;  // reserved
    } else {
        // Hybrid mode reports which engine was actually used.
        result = translate_hybrid_with_engine(text, source_lang, target_lang, verbose ? 1 : 0, engine_used, proxy);
    }
    return result;
}

static int xtrans(const char* text, const char* source_lang, const char* target_lang
        , const char* engine, int verbose, const char* proxy_val) {
    // Auto-detect source and target languages if target not specified
    if (!target_lang) {
        const char* detected = httpc_detect_language(text);
        if (strcmp(detected, "zh-cn") == 0) {
            target_lang = "en";
            source_lang = "zh";
        } else {
            target_lang = "zh-cn";
            source_lang = "en";
        }
        if (verbose) {
            printf("[DEBUG] Auto-detect: %s, using %s -> %s\n", detected, source_lang, target_lang);
        }
    } else if (!source_lang || (source_lang && strcmp(source_lang, "auto") == 0)) {
        // Auto-detect source if target is specified but source is not
        const char* detected = httpc_detect_language(text);
        if (strcmp(detected, target_lang) != 0) {
            source_lang = detected;
            if (verbose) {
                printf("Auto-detect source: %s\n", source_lang);
            }
        }
    }
    if(verbose)
        printf("[DEBUG] proxy: %s\n", proxy_val);

    if (!engine || !engine[0]) {
        engine = "hybrid";
    }

    // Split long input into engine-sized chunks at sentence/space boundaries,
    // translate each with the chosen engine, then stitch the pieces back so the
    // whole paste is rendered as one block (upstream APIs cap request length).
    size_t chunk_bytes = engine_chunk_bytes(engine);
    int cjk_target = is_cjk_lang(target_lang);

    char* combined = NULL;
    size_t comb_len = 0, comb_cap = 0;
    const char* engine_used = "unknown";
    const char* cur_engine = engine;  // may switch to mymemory if Bing is unreachable
    int chunks = 0, failed = 0, succeeded = 0;
    const char* prev_end = NULL;  // end of the previous chunk's content in `text`

    const char* p = text;
    while (*p) {
        const char* end = next_chunk_end(p, chunk_bytes);

        // Trim surrounding whitespace inside [p, end).
        const char* cs = p;
        while (cs < end && (*cs == ' ' || *cs == '\t' || *cs == '\r' || *cs == '\n')) cs++;
        size_t clen = (size_t)(end - cs);
        while (clen > 0 && (cs[clen - 1] == ' ' || cs[clen - 1] == '\t' ||
                            cs[clen - 1] == '\r' || cs[clen - 1] == '\n')) clen--;
        p = end;
        if (clen == 0) continue;

        chunks++;
        char* chunk = (char*)malloc(clen + 1);
        if (!chunk) { failed++; continue; }
        memcpy(chunk, cs, clen);
        chunk[clen] = '\0';

        const char* eu = "unknown";
        char* res = translate_one(chunk, source_lang, target_lang, cur_engine, verbose, proxy_val, &eu);
        free(chunk);
        if (!res) { failed++; continue; }

        engine_used = eu;
        // If hybrid had to fall through to MyMemory, Bing is unreachable here;
        // use MyMemory directly for the rest so we don't re-time-out per chunk.
        if (strcmp(cur_engine, "mymemory") != 0 && strcmp(eu, "MyMemory") == 0) {
            cur_engine = "mymemory";
        }
        // Rebuild the separator that chunk trimming removed between the previous
        // chunk and this one, so line and paragraph breaks survive the split.
        if (comb_len > 0) {
            int nl = 0;
            for (const char* q = prev_end; q < cs; q++) {
                if (*q == '\n' && ++nl == 2) break;
            }
            if (nl >= 2) {
                sb_append(&combined, &comb_len, &comb_cap, "\n\n", 2);
            } else if (nl == 1) {
                sb_append(&combined, &comb_len, &comb_cap, "\n", 1);
            } else if (!cjk_target) {
                sb_append(&combined, &comb_len, &comb_cap, " ", 1);
            }
        }
        sb_append(&combined, &comb_len, &comb_cap, res, strlen(res));
        prev_end = cs + clen;
        free(res);
        succeeded++;
    }

    int rc;
    if (succeeded > 0 && combined) {
        unescape_inplace(combined);
        // Add the trailing newline only when the text does not already end in one.
        size_t n = strlen(combined);
        printf("[%s] %s%s", engine_used, combined,
               (n > 0 && combined[n - 1] == '\n') ? "" : "\n");
        if (failed > 0) {
            fprintf(stderr, "[warning] %d/%d chunk(s) failed to translate\n", failed, chunks);
        }
        rc = (failed > 0) ? 1 : 0;
    } else {
        fprintf(stderr, "Translation failed\n");
        rc = 1;
    }
    free(combined);
    return rc;
}

static int interactive_trans(const char* source_lang,
                                 const char* target_lang,
                                 const char* engine,
                                 int verbose,
                                 const char* proxy) {
    char* acc = NULL;
    size_t acc_cap = 0;
    int is_console = stdin_is_console();

    printf("xtrans interactive mode:\n");
    printf("    Input text and press Enter to translate. Pasted multi-line text is\n");
    printf("    translated as one block, keeping its line breaks. Use :q / quit / exit\n");
    printf("    or Ctrl+D to quit.\n");

    for (;;) {
        size_t acc_len = 0;
        if (acc) acc[0] = '\0';

        printf("> ");
        fflush(stdout);

        if (!read_line_append(&acc, &acc_len, &acc_cap) && acc_len == 0) {
            printf("\n");
            break;  // EOF
        }

        // A paste delivers every line at once: while more input is already
        // queued, keep reading and join the lines into a single block.
        int merged = 0;
        while (is_console && input_pending(50)) {
            char* more = NULL;
            size_t more_len = 0, more_cap = 0;
            if (!read_line_append(&more, &more_len, &more_cap) && more_len == 0) {
                free(more);
                break;
            }
            // Keep the line break the reader stripped, so pasted structure
            // (headings, list items, paragraphs) survives. An empty line
            // contributes only its break, producing a blank line.
            sb_append(&acc, &acc_len, &acc_cap, "\n", 1);
            if (more_len > 0) {
                sb_append(&acc, &acc_len, &acc_cap, more, more_len);
            }
            merged = 1;
            free(more);
        }

        // Trim surrounding whitespace.
        char* text = acc;
        while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') text++;
        size_t tl = strlen(text);
        while (tl > 0 && (text[tl - 1] == ' ' || text[tl - 1] == '\t' ||
                          text[tl - 1] == '\r' || text[tl - 1] == '\n')) {
            text[--tl] = '\0';
        }

        if (text[0] == '\0') {
            continue;
        }

        // Quit commands only apply to a single typed line, never inside a paste.
        if (!merged &&
            (strcmp(text, ":q") == 0 ||
             strcmp(text, "q") == 0 ||
             strcmp(text, "quit") == 0 ||
             strcmp(text, "exit") == 0)) {
            break;
        }

        xtrans(text, source_lang, target_lang, engine, verbose, proxy);
        fflush(stdout);
    }

    free(acc);
    xargs_cleanup();

    return 0;
}

int main(int argc, char* argv[]) {
    // init console
    console_set_consolas_font();

    // Parse command line arguments using xargs
    xArgsCFG configs[] = {
        {'s', "source", NULL, 0},
        {'t', "target", NULL, 0},
        {'e', "engine", "hybrid", 0},
        {'l', "list", NULL, 1},
        {'v', "verbose", NULL, 1},
        {'h', "help", NULL, 1},
        {'x', "proxy", NULL, 0},
        {0, "no-proxy", NULL, 1},
        {0, "no-bing", NULL, 1}
    };
    xargs_init(configs, sizeof(configs)/sizeof(configs[0]), argc, argv);

    const char* source_lang = xargs_get("s");
    const char* target_lang = xargs_get("t");
    const char* engine      = xargs_get("e");
    const char* list_lang   = xargs_get("l");
    const char* verbose     = xargs_get("v");
    const char* help_val    = xargs_get("h");
    const char* no_proxy    = xargs_get("no-proxy");
    const char* proxy_val   = NULL;
    if(!no_proxy) {
        proxy_val = xargs_get("x");
        if(!proxy_val)
            proxy_val = xargs_get("HTTP_PROXY");
        if(!proxy_val)
            proxy_val = xargs_get("http_proxy");
        if(!proxy_val)
            proxy_val = xargs_get("HTTPS_PROXY");
        if(!proxy_val)
            proxy_val = xargs_get("https_proxy");
        if(!proxy_val)
            proxy_val = xargs_get("ALL_PROXY");
        if(!proxy_val)
            proxy_val = xargs_get("all_proxy");
    }

    if (help_val) {
        print_usage(argv[0]);
        fflush(stdout);
        xargs_cleanup();
        return 0;
    }

    if (list_lang) {
        list_languages();
        xargs_cleanup();
        return 0;
    }

    // Get text to translate
    const char* text = xargs_get_other();
    if (!text || !text[0]) {
        print_usage(argv[0]);
        return interactive_trans(source_lang, target_lang, engine, verbose ? 1 : 0, proxy_val);
    } else {
        return xtrans(text, source_lang, target_lang, engine, verbose ? 1 : 0, proxy_val);
    }
}
