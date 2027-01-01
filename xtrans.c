#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "xargs.h"
#include "xhttpc.h"
#include "xtrans_bing.h"
#include "xtrans_google.h"
#include "xtrans_text.h"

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
    char* json_start = httpc_text_body(response_buffer);
    if (!json_start) {
        fprintf(stderr, "Invalid HTTP response format\n");
        return NULL;
    }

    char buff[1024*10];
    if (!httpc_extract_json_string(json_start, "translatedText", buff, sizeof(buff))) {
        fprintf(stderr, "Failed to extract translatedText from response\n");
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
    char* bing_result = utf8_len < 100 && !strchr(utf8_buf, '\n')
        ? malloc(XTRANS_RESULT_MAX) : NULL;
    if (bing_result) {
        int bing_status = translate_bing(utf8_buf, source_lang, target_lang, bing_result, XTRANS_RESULT_MAX, verbose, proxy);
        if (bing_status > 0) {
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
    printf("    Longer text uses Bing full-text translation with MyMemory fallback.\n");
    printf("\n");
}

// ---------------------------------------------------------------------------
// Interactive input + output formatting helpers
// ---------------------------------------------------------------------------

// Append n bytes to a growable string buffer; returns 1 on success.
static int sb_append(char** buf, size_t* len, size_t* cap, const char* src, size_t n) {
    if (n > SIZE_MAX - *len - 1) return 0;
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
// Returns 1 for a line, 0 for EOF, -1 if reading or appending failed.
static int read_line_append(char** buf, size_t* len, size_t* cap) {
    char chunk[4096];
    int got = 0;
    for (;;) {
        if (!fgets(chunk, sizeof(chunk), stdin)) {
            return ferror(stdin) ? -1 : got;
        }
        got = 1;
        size_t cl = strlen(chunk);
        int has_nl = (cl > 0 && chunk[cl - 1] == '\n');
        if (has_nl) {
            cl--;
            if (cl > 0 && chunk[cl - 1] == '\r') cl--;
        }
        if (!sb_append(buf, len, cap, chunk, cl)) return -1;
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
        source_lang = detected;
        if (verbose) printf("Auto-detect source: %s\n", source_lang);
    }
    if(verbose)
        printf("[DEBUG] proxy: %s\n", proxy_val ? "configured" : "disabled");

    if (!engine || !engine[0]) {
        engine = "hybrid";
    }
    if (strcmp(engine, "hybrid") && strcmp(engine, "bing") &&
        strcmp(engine, "google") && strcmp(engine, "mymemory")) {
        fprintf(stderr, "Unsupported translation engine: %s\n", engine);
        return 1;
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
    int chunks = 0, failed = 0;
    const char* prev_end = NULL;  // end of the previous chunk's content in `text`

    const char* p = text;
    while (*p) {
        const char* end = xtrans_next_chunk_end(p, chunk_bytes);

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
        if (!chunk) goto allocation_error;
        memcpy(chunk, cs, clen);
        chunk[clen] = '\0';

        char* protected_chunk = NULL;
        xtrans_protection_t* protection = NULL;
        if (!xtrans_protect_text(chunk, &protected_chunk, &protection)) {
            free(chunk);
            goto allocation_error;
        }

        const char* eu = "unknown";
        char* res = translate_one(chunk, source_lang, target_lang,
                                  cur_engine, verbose, proxy_val, &eu);
        if (res && !*res) { free(res); res = NULL; }

        // Prefer the untouched source text because it gives the translation
        // engine the best grammatical context. If it mutates a technical token,
        // retry only that chunk with placeholders and restore them byte-for-byte.
        if (res && !xtrans_validate_text(res, protection)) {
            free(res);
            const char* retry_engine = "unknown";
            res = strlen(protected_chunk) <= chunk_bytes ?
                translate_one(protected_chunk, source_lang, target_lang,
                              cur_engine, verbose, proxy_val, &retry_engine) : NULL;
            eu = retry_engine;
            if (res) {
                char* restored = NULL;
                if (xtrans_restore_text(res, protection, &restored)) {
                    free(res);
                    res = restored;
                } else {
                    free(res);
                    res = NULL;
                }
            }
        }

        if (res) {
            char* polished = NULL;
            if (xtrans_apply_zh_technical_glossary(chunk, target_lang, res, &polished)) {
                if (xtrans_validate_text(polished, protection)) {
                    free(res);
                    res = polished;
                } else {
                    free(polished);
                }
            } else if (verbose) {
                fprintf(stderr, "[warning] technical glossary post-processing failed\n");
            }
        }

        free(protected_chunk);
        xtrans_free_protection(protection);
        if (!res) {
            fprintf(stderr, "[warning] chunk %d failed, keeping original text\n", chunks);
            res = chunk;
            failed++;
        } else {
            free(chunk);
            engine_used = eu;
        }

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
            const char* sep = nl >= 2 ? "\n\n" : nl == 1 ? "\n" : cjk_target ? "" : " ";
            if (!sb_append(&combined, &comb_len, &comb_cap, sep, strlen(sep))) {
                free(res);
                goto allocation_error;
            }
        }
        int appended = sb_append(&combined, &comb_len, &comb_cap, res, strlen(res));
        prev_end = cs + clen;
        free(res);
        if (!appended) goto allocation_error;
    }

    int rc;
    if (combined) {
        // Add the trailing newline only when the text does not already end in one.
        size_t n = strlen(combined);
        printf("[%s] %s%s", chunks == failed ? "Original" : engine_used, combined,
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

allocation_error:
    free(combined);
    fprintf(stderr, "Not enough memory to translate the complete document\n");
    return 1;
}

static int interactive_trans(const char* source_lang,
                                 const char* target_lang,
                                 const char* engine,
                                 int verbose,
                                 const char* proxy) {
    char* acc = NULL;
    size_t acc_cap = 0;
    int is_console = stdin_is_console();

    if (is_console) {
        printf("xtrans interactive mode:\n");
        printf("    Input text and press Enter to translate. Pasted multi-line text is\n");
        printf("    translated as one block, keeping its line breaks. Use :q / quit / exit\n");
        printf("    or Ctrl+D to quit.\n");
    }

    int rc = 0;
    for (;;) {
        size_t acc_len = 0;
        if (acc) acc[0] = '\0';
        if (is_console) {
            printf("> ");
            fflush(stdout);
        }

        // Pipes form one document through EOF. In a console, merge queued lines only.
        int lines = 0;
        do {
            if (lines && !sb_append(&acc, &acc_len, &acc_cap, "\n", 1)) goto read_error;
            int got = read_line_append(&acc, &acc_len, &acc_cap);
            if (got < 0) goto read_error;
            if (!got) break;
            lines++;
        } while (!is_console || input_pending(50));
        if (!lines) {
            if (is_console) printf("\n");
            break;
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
        if (is_console && lines == 1 &&
            (strcmp(text, ":q") == 0 ||
             strcmp(text, "q") == 0 ||
             strcmp(text, "quit") == 0 ||
             strcmp(text, "exit") == 0)) {
            break;
        }

        rc = xtrans(text, source_lang, target_lang, engine, verbose, proxy);
        fflush(stdout);
        if (!is_console) break;
    }

    free(acc);
    return rc;

read_error:
    fprintf(stderr, "Unable to read the complete input\n");
    free(acc);
    return 1;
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
    if (xargs_get("no-bing") && (!strcmp(engine, "hybrid") || !strcmp(engine, "bing"))) {
        engine = "mymemory";
    }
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
    int rc;
    if (!text || !text[0]) {
        if (stdin_is_console()) print_usage(argv[0]);
        rc = interactive_trans(source_lang, target_lang, engine, verbose ? 1 : 0, proxy_val);
    } else {
        rc = xtrans(text, source_lang, target_lang, engine, verbose ? 1 : 0, proxy_val);
    }
    xargs_cleanup();
    return rc;
}
