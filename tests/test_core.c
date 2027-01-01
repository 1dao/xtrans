#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xhttpc.h"
#include "xargs.h"
#include "xtrans_google.h"
#include "xtrans_text.h"

static int failures = 0;

#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", message, __LINE__); \
            failures++; \
        } \
    } while (0)

static void check_string(const char* actual, const char* expected, const char* message) {
    if (!actual || strcmp(actual, expected) != 0) {
        fprintf(stderr, "FAIL: %s\n  expected: [%s]\n  actual:   [%s]\n",
                message, expected, actual ? actual : "(null)");
        failures++;
    }
}

static void test_url_encoding(void) {
    char* encoded = httpc_url_encode(" +%\"");
    check_string(encoded, "+%2B%25%22", "form encoding preserves literal plus and percent");
    free(encoded);
}

static void test_long_command_line_text(void) {
    const size_t text_len = 6000;
    char* text = (char*)malloc(text_len + 1);
    CHECK(text != NULL, "allocate long command-line text");
    if (!text) return;

    memset(text, 'a', text_len);
    memcpy(text + 3000, "`we\"ird`", strlen("`we\"ird`"));
    text[text_len] = '\0';

    xArgsCFG configs[] = {{'e', "engine", "bing", 0}};
    char* argv[] = {"xtrans", "-e", "bing", text};
    xargs_init(configs, 1, 4, argv);
    check_string(xargs_get_other(), text,
                 "command-line text longer than 2048 bytes remains byte-identical");
    xargs_cleanup();
    free(text);

    xArgsCFG flags[] = {{'v', "verbose", NULL, 1}, {0, "no-proxy", NULL, 1}};
    char* args[] = {"xtrans", "--verbose", "first", "--", "--no-proxy", "-v"};
    xargs_init(flags, 2, 6, args);
    check_string(xargs_get_other(), "first --no-proxy -v", "flags leave the text intact");
    CHECK(xargs_get("v") && !xargs_get("no-proxy"), "body never changes options");
    xargs_cleanup();
}

static void test_http_request(void) {
    char long_text[6001];
    memset(long_text, 'x', sizeof(long_text) - 1);
    long_text[6000] = '\0';
    long_text[0] = '/';
    httpc_config_t config = {.server_host = "example.test", .method = "GET",
                             .url_path = long_text};
    char* request = httpc_build_request(&config);
    CHECK(request && strstr(request, long_text) && strstr(request, " HTTP/1.1\r\nHost: example.test\r\n"),
          "HTTP request preserves long encoded paths and headers");
    free(request);
    config.method = "POST";
    config.url_path = "/";
    config.data = long_text;
    request = httpc_build_request(&config);
    const char* body = request ? strstr(request, "\r\n\r\n") : NULL;
    CHECK(body && strstr(request, "Content-Length: 6000\r\n") && !strcmp(body + 4, long_text),
          "automatic HTTP body length includes all bytes");
    free(request);
}

static void test_json_strings(void) {
    char chunks[] = "HTTP/1.1 200 OK\r\ntransfer-encoding: Chunked\r\n\r\n"
                    "a;ext=1\r\n0123456789\r\n3\r\nabc\r\n0\r\n\r\n";
    check_string(httpc_text_body(chunks), "0123456789abc", "join hexadecimal HTTP chunks");
    char cut[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n";
    CHECK(!httpc_text_body(cut), "reject missing final HTTP chunk");
    char short_body[] = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nabc";
    CHECK(!httpc_text_body(short_body), "reject incomplete Content-Length body");
    char plain[] = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc";
    check_string(httpc_text_body(plain), "abc", "leave complete plain text alone");
    char result[512];
    const char* json =
        "{\"ignored\":\"text field\", \"text\" : "
        "\"a file called we\\\"ird, path C:\\\\tmp, line\\nnext, "
        "plus +, percent %2e%2e, emoji \\uD83D\\uDE03\"}";
    const char* expected =
        "a file called we\"ird, path C:\\tmp, line\nnext, "
        "plus +, percent %2e%2e, emoji "
        "\xF0\x9F\x98\x83";

    CHECK(httpc_extract_json_string(json, "text", result, sizeof(result)),
          "extract escaped JSON string");
    check_string(result, expected, "decode quotes, slashes, controls, and surrogate pairs");

    const char* quoted = "\"one \\\\\" trailing";
    const char* end = NULL;
    CHECK(httpc_parse_json_string(quoted, &end, result, sizeof(result)),
          "parse quote after an escaped backslash");
    check_string(result, "one \\", "escaped backslash does not escape the closing quote");
    CHECK(end && strcmp(end, " trailing") == 0, "JSON parser returns the byte after closing quote");

    CHECK(!httpc_extract_json_string("{\"text\":\"bad \\uD800\"}", "text",
                                     result, sizeof(result)),
          "reject lone high surrogate");
    CHECK(!httpc_extract_json_string("{\"text\":\"bad \\q\"}", "text",
                                     result, sizeof(result)),
          "reject unknown JSON escape");

    char tiny[4];
    CHECK(!httpc_extract_json_string("{\"text\":\"too long\"}", "text",
                                     tiny, sizeof(tiny)),
          "reject output truncation");

    CHECK(httpc_extract_pattern("prefix text:\"we\\\"ird\" suffix",
                                "text:\"", "\"", result, sizeof(result)),
          "generic httpc quote extraction skips escaped quotes");
    check_string(result, "we\"ird", "generic httpc extraction decodes JSON escapes");
}

static void test_google_segments(void) {
    const char* json = "[ [ [\"第一句。\",\"First ]\",null,[[\"meta\"]]],"
                       "[\"第二句。\\n\",\"Second\"],[\"we\\\"ird\",\"Third\"],"
                       "[null,null,\"phonetics\"] ], [\"dictionary\"] ]";
    char* result = google_extract_translation(json);
    check_string(result, "第一句。第二句。\nwe\"ird", "join Google rows, ignoring metadata");
    free(result);
    result = google_extract_translation("[[[\"partial\",\"source\"],[\"cut");
    CHECK(!result, "a truncated Google row must not return just the first sentence");
    free(result);
}

static void test_chunk_boundaries(void) {
    const char* dotted =
        "First complete sentence. Not codec.uri_decode, which also turns a value "
        "into a space and must remain one sentence.";
    const char* end = xtrans_next_chunk_end(dotted, 43);
    size_t len = (size_t)(end - dotted);
    CHECK(len == strlen("First complete sentence."),
          "dotted identifier is not treated as a sentence boundary");

    const char* code =
        "Start. Use " "\x60" "codec.uri_decode" "\x60"
        " without modification and keep translating the surrounding prose.";
    end = xtrans_next_chunk_end(code, 35);
    len = (size_t)(end - code);
    CHECK(len == strlen("Start."), "period inside Markdown code is not a boundary");

    const char* browse =
        "A ref is resolved to an object id ONCE,\n"
        "  by rev-parse, and only the object id travels any further -- a hex id "
        "cannot be an option, cannot be a path, and cannot be ambiguous, so nothing "
        "downstream ever sees caller-supplied ref text. Every command that takes a\n"
        "path gets -- before it, and the path is validated first anyway.\n"
        "- Paths are percent-decoded first and validated second. That order is the "
        "only one that works: '%2e%2e' is '..', and a check before decoding waves it "
        "through. Refused: absolute, leading '-', NUL, backslash, '.', '..', or "
        "'.git', anything over 4096 bytes.\n"
        "- Not codec.uri_decode, which also turns '+' into a space. That is "
        "form-encoding and wrong here; c++.md is valid.";

    const char* p = browse;
    while (*p) {
        end = xtrans_next_chunk_end(p, 400);
        CHECK(end > p, "chunking always advances");
        len = (size_t)(end - p);
        char* chunk = (char*)malloc(len + 1);
        CHECK(chunk != NULL, "allocate chunk fixture");
        if (!chunk) break;
        memcpy(chunk, p, len);
        chunk[len] = '\0';
        CHECK(strstr(chunk, "takes a\n") == NULL ||
              strstr(chunk, "path gets") != NULL,
              "takes a path stays in one chunk");
        CHECK(strcmp(chunk + (len >= 6 ? len - 6 : 0), "codec.") != 0,
              "chunk never ends after codec dot");
        free(chunk);
        p = end;
    }
}

static void test_technical_protection(void) {
    const char* input =
        "Use codec.uri_decode with " "\x60" "c++.md" "\x60"
        ", '%2e%2e', '+', app/browse.lua, readable_repo(), and --root.";
    char* protected_text = NULL;
    xtrans_protection_t* protection = NULL;

    CHECK(xtrans_protect_text(input, &protected_text, &protection),
          "protect technical text");
    CHECK(protected_text && strstr(protected_text, "codec.uri_decode") == NULL,
          "dotted identifier is protected");
    CHECK(protected_text && strstr(protected_text, "c++.md") == NULL,
          "Markdown code is protected");
    CHECK(protected_text && strstr(protected_text, "%2e%2e") == NULL,
          "percent escape is protected");
    CHECK(protected_text && strstr(protected_text, "--root") == NULL,
          "command option is protected");
    CHECK(xtrans_validate_text(input, protection),
          "unchanged technical tokens pass validation");
    CHECK(!xtrans_validate_text("Use codec.uri_decode with changed tokens", protection),
          "missing technical tokens fail validation");

    size_t translated_len = strlen(protected_text) + 16;
    char* translated = (char*)malloc(translated_len);
    CHECK(translated != NULL, "allocate simulated translation");
    if (translated) {
        snprintf(translated, translated_len, "translated: %s", protected_text);
        char* restored = NULL;
        CHECK(xtrans_restore_text(translated, protection, &restored),
              "restore protected text");

        size_t expected_len = strlen(input) + 16;
        char* expected = (char*)malloc(expected_len);
        CHECK(expected != NULL, "allocate expected restoration");
        if (expected) {
            snprintf(expected, expected_len, "translated: %s", input);
            check_string(restored, expected, "technical text is restored byte-for-byte");
            free(expected);
        }
        free(restored);

        char* placeholder = strstr(protected_text, "XQZ");
        if (placeholder) placeholder[0] = 'Y';
        CHECK(!xtrans_restore_text(protected_text, protection, &restored),
              "detect an altered placeholder");
        free(translated);
    }

    free(protected_text);
    xtrans_free_protection(protection);

    const char* quoted_name = "A file named " "\x60" "we\"ird" "\x60" " is valid.";
    protected_text = NULL;
    protection = NULL;
    CHECK(xtrans_protect_text(quoted_name, &protected_text, &protection),
          "protect code span containing a quote");
    CHECK(xtrans_validate_text(quoted_name, protection),
          "exact quoted filename passes validation");
    CHECK(!xtrans_validate_text("A file named " "\x60" "we\\\"ird" "\x60" " is valid.",
                                protection),
          "engine-inserted backslash fails validation");
    free(protected_text);
    xtrans_free_protection(protection);

    const char* hyphenated =
        "Use -z with (ls-tree, diff-tree) and receive-pack in human-readable, 40-character text.";
    protected_text = NULL;
    protection = NULL;
    CHECK(xtrans_protect_text(hyphenated, &protected_text, &protection),
          "protect Git commands without protecting adjective suffixes");
    CHECK(protected_text && strstr(protected_text, "human-readable") != NULL,
          "hyphenated prose remains available to the translation engine");
    CHECK(protected_text && strstr(protected_text, "40-character") != NULL,
          "numbered adjective is not split at its hyphen");
    CHECK(protected_text && strstr(protected_text, "humanXQZ") == NULL,
          "option detection does not begin in the middle of a word");
    CHECK(protected_text && !strstr(protected_text, "diff-tree") && strchr(protected_text, ')'),
          "protect the command, excluding parentheses");
    free(protected_text);
    xtrans_free_protection(protection);

    const char* repeated = "Use --root in `git diff-tree --root`.";
    CHECK(xtrans_protect_text(repeated, &protected_text, &protection), "protect repeated flag");
    CHECK(xtrans_validate_text(repeated, protection), "count flags inside Markdown examples");
    CHECK(!xtrans_validate_text("Use in `git diff-tree --root`.", protection),
          "a flag in a code example cannot substitute for a missing flag in prose");
    free(protected_text);
    xtrans_free_protection(protection);
}

static void test_technical_glossary(void) {
    const char* source = "Paths are percent-decoded. Check content-type\n  headers at install time.";
    const char* translated = "在安装时检查内容类型头。路径先百分比解码。保留 `甲 乙` 和 é à。";
    char* polished = NULL;
    CHECK(xtrans_apply_zh_technical_glossary(source, "zh-cn", translated, &polished),
          "apply generic terminology across soft line breaks");
    check_string(polished, "在安装时检查Content-Type 响应头。路径先百分号解码。保留 `甲 乙` 和 é à。",
                 "keep unrelated prose and spacing intact");
    free(polished);
    CHECK(xtrans_apply_zh_technical_glossary("Unrelated text", "zh-cn", translated, &polished),
          "no matching source term");
    check_string(polished, translated, "require a matching source term");
    free(polished);
    CHECK(xtrans_apply_zh_technical_glossary(source, "en", translated, &polished),
          "non-Chinese target bypasses glossary");
    check_string(polished, translated, "non-Chinese translation remains unchanged");
    free(polished);
}

int main(void) {
    test_url_encoding();
    test_long_command_line_text();
    test_http_request();
    test_json_strings();
    test_google_segments();
    test_chunk_boundaries();
    test_technical_protection();
    test_technical_glossary();

    if (failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    printf("All core regression tests passed.\n");
    return 0;
}
