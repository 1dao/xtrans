#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "xhttpc.h"
#include "xtrans_bing.h"

#define strndup(str) str?strcpy((char*)malloc(strlen(str) + 1), str):NULL

enum {
    BING_TRANSLATE_AUTH_REJECTED = -1,
    BING_TRANSLATE_FAILED = 0,
    BING_TRANSLATE_OK = 1
};

static int is_bing_translation_failed(const char* result);

// Bing dictionary lookup.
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
    if (!web_end) return 0;

    size_t web_len = web_end - meta_start;
    if (web_len >= result_len) return 0;
    memcpy(result, meta_start, web_len);
    result[web_len] = '\0';

    if (verbose) {
        printf("Extracted Bing result: %s\n", result);
    }

    return !is_bing_translation_failed(result);
}

// Helper function to check if Bing result indicates failed translation
static int is_bing_translation_failed(const char* result) {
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

// Case-insensitive string comparison helper
static inline int str_equals_ignore_case(const char* s1, const char* s2) {
    if (!s1 || !s2) return 0;
    while (*s1 && *s2) {
        if (tolower(*s1) != tolower(*s2)) return 0;
        s1++; s2++;
    }
    return *s1 == '\0' && *s2 == '\0';
}

// Language normalization - matching Python exactly
static void normalize_lang(const char* lang, char* result) {
    if (!lang || !result) return;

    if (str_equals_ignore_case(lang, "auto")) {
        strcpy(result, "auto-detect");
    } else if (str_equals_ignore_case(lang, "zh-cn") || str_equals_ignore_case(lang, "zh")) {
        strcpy(result, "zh-Hans");
    } else if (str_equals_ignore_case(lang, "zh-tw")) {
        strcpy(result, "zh-Hant");
    } else if (str_equals_ignore_case(lang, "no")) {
        strcpy(result, "nb");
    } else if (str_equals_ignore_case(lang, "pt-br")) {
        strcpy(result, "pt");
    } else if (str_equals_ignore_case(lang, "pt-pt")) {
        strcpy(result, "pt-pt");
    } else {
        strcpy(result, lang);
    }
}

// Step 1: Setup authentication - bing_setup() equivalent
static int bing_setup(const char* host, char* ig, char* iid, char* key, char* token, int verbose, const char* proxy) {
    if (verbose) {
        printf("[SETUP] Getting auth from %s\n", host);
    }

    char* content = malloc(1024*1024);  // 1MB buffer to handle full page
    if (!content) {
        if (verbose) printf("[ERROR] Failed to allocate memory\n");
        return 0;
    }

    // Configure HTTP client
    httpc_config_t config = {
        .server_host = host,
        .server_port = "443",
        .is_https = 1,
        .ca_cert_path = NULL,
        .debug_level = verbose ? 1 : 0,
        .request = NULL,

        // HTTP request components (not used when request is provided)
        .method = "GET",
        .url_path = "/translator",
        .content_type = NULL,
        .user_agent = NULL,
        .data = NULL,
        .data_length = 0,
        .extra_headers = NULL,
        .proxy = proxy
    };

    httpc_client_t* client = httpc_client_init(&config);
    if (!client) {
        free(content);
        if (verbose) printf("[ERROR] Failed to init HTTP client\n");
        return 0;
    }

    int ret = 0;
    size_t content_size = 0;
    httpc_err_t err = httpc_client_request(client, content, 1024*1024, &content_size);

    if (err == HTTPC_SUCCESS) {
        content[content_size] = '\0';
        if (verbose) printf("[DEBUG] Got %zu bytes from %s\n", content_size, host);

        // Extract IG - Instance GUID
        if (httpc_extract_pattern(content, "IG:\"", "\"", ig, 256)) {
            if (verbose) printf("[SETUP] IG: %s\n", ig);

            // Extract IID - Instance ID
            int iid_found = 0;

            // Try different IID patterns
            if (httpc_extract_pattern(content, "data-iid=\"", "\"", iid, 256)) {
                iid_found = 1;
                if (verbose) printf("[SETUP] IID: %s\n", iid);
            } else if (httpc_extract_pattern(content, "translator.", "\"", iid, 256)) {
                iid_found = 1;
                if (verbose) printf("[SETUP] IID: %s\n", iid);
            } else {
                // Fallback: use fixed value that Python found
                strcpy(iid, "translator.5023");
                iid_found = 1;
                if (verbose) printf("[SETUP] Using fallback IID: %s\n", iid);
            }

            if (iid_found) {
                // Do not print authentication material in verbose mode.
                char token_data[1024];
                if (httpc_extract_pattern(content, "params_AbusePreventionHelper = ", ";", token_data, sizeof(token_data))) {
                    // Parse JSON array manually: [key,"token",timeout]
                    char* key_start = strchr(token_data, '[');
                    if (key_start) {
                        key_start++;  // Skip opening bracket
                        char* key_end = strchr(key_start, ',');
                        if (key_end && key_end > key_start && key_end - key_start < 256) {
                            *key_end = '\0';
                            strcpy(key, key_start);

                            // Find token (skip comma and quote)
                            char* token_start = strchr(key_end + 1, '"');
                            if (token_start) {
                                token_start++;  // Skip opening quote
                                char* token_end = strchr(token_start, '"');
                                if (token_end) {
                                    *token_end = '\0';
                                    strcpy(token, token_start);
                                    if (verbose) {
                                        printf("[SETUP] Authentication parameters ready\n");
                                    }
                                    ret = 1;
                                }
                            }
                        }
                    }
                } else {
                    if (verbose) printf("[ERROR] Failed to find token pattern\n");
                }
            } else {
                if (verbose) printf("[ERROR] Failed to find IID pattern\n");
            }
        } else {
            if (verbose) printf("[ERROR] Failed to find IG pattern\n");
        }
    } else {
        if (verbose) printf("[ERROR] HTTP request failed: %d\n", err);
    }

    httpc_client_free(client);
    free(content);
    return ret;
}

// Step 2-4: Execute translation - bing_translate() equivalent
static int bing_translate(const char* host, const char* ig, const char* iid,
                         const char* key, const char* token,
                         const char* text, const char* from_lang, const char* to_lang,
                         char* result, size_t result_len, int verbose, const char* proxy) {

    char url[1024];
    snprintf(url, sizeof(url), "/ttranslatev3?IG=%s&IID=%s", ig, iid);

    // URL encode text and tokens using xhttpc function
    char* encoded_text = httpc_url_encode(text);
    char* encoded_token = httpc_url_encode(token);
    char* encoded_key = httpc_url_encode(key);

    if (!encoded_text || !encoded_token || !encoded_key) {
        if (verbose) printf("[ERROR] Failed to URL encode parameters\n");
        if (encoded_text) free(encoded_text);
        if (encoded_token) free(encoded_token);
        if (encoded_key) free(encoded_key);
        return 0;
    }

    // Callers chunk the input first, so the encoded body fits a fixed buffer.
    char post_data[4096];
    int body_len = snprintf(post_data, sizeof(post_data),
             "&text=%s&fromLang=%s&to=%s&token=%s&key=%s",
             encoded_text, from_lang, to_lang, encoded_token, encoded_key);

    free(encoded_text);
    free(encoded_token);
    free(encoded_key);
    if (body_len < 0 || (size_t)body_len >= sizeof(post_data)) return 0;

    // Response holds HTTP headers plus Bing's verbose JSON, which overflows the
    // old 4096 cap even for a single chunk.
    #define BING_CONTENT_CAP 32768
    char* content = malloc(BING_CONTENT_CAP);
    if (!content) {
        if (verbose) printf("[ERROR] Failed to allocate memory\n");
        return 0;
    }

    // Configure HTTP client
    httpc_config_t config = {
        .server_host = host,
        .server_port = "443",
        .is_https = 1,
        .ca_cert_path = NULL,
        .debug_level = verbose ? 1 : 0,
        .request = NULL,

        // HTTP request components (not used when request is provided)
        .method = "POST",
        .url_path = url,
        .content_type = "application/x-www-form-urlencoded",
        .user_agent = NULL,
        .data = post_data,
        .data_length = strlen(post_data),
        .extra_headers = NULL,
        .proxy = proxy
    };

    httpc_client_t* client = httpc_client_init(&config);
    if (!client) {
        free(content);
        if (verbose) printf("[ERROR] Failed to init HTTP client\n");
        return 0;
    }

    int ret = 0;
    size_t content_size = 0;
    httpc_err_t err = httpc_client_request(client, content, BING_CONTENT_CAP, &content_size);

    if (err == HTTPC_SUCCESS) {
        content[content_size] = '\0';
        if (verbose) {
            printf("[DEBUG] Response received: %zu bytes\n", content_size);
        }

        // Look for the JSON body after HTTP headers
        char* json_start = httpc_text_body(content);
        if (json_start) {

            // Check for error response first
            if (strstr(json_start, "\"statusCode\":205")) {
                if (verbose) printf("[WARN] Bing rejected the authentication parameters (status 205)\n");
                ret = BING_TRANSLATE_AUTH_REJECTED;
            } else {
                // Parse [0]["translations"][0]["text"] with JSON escape awareness.
                // A translated filename such as we\"ird must not terminate the
                // value at its escaped quote.
                if (httpc_extract_json_string(json_start, "text", result, result_len)) {
                    if (verbose) printf("[SUCCESS] Translation: %s\n", result);
                    ret = BING_TRANSLATE_OK;
                }

                if (!ret && verbose) {
                    printf("[WARN] Response extract data failed.\n");
                    printf("[DEBUG] Response data:\n%s\n", content);
                }
            }
        }
    } else {
        if (verbose) printf("[ERROR] POST request failed: %d\n", err);
    }

    httpc_client_free(client);
    free(content);
    return ret;
}

// Cached auth parameters. They depend only on the Bing host, not on the text or
// the language pair, so chunked input can reuse one setup for every chunk instead
// of refetching the (1MB) translator page each time. Valid for one process run;
// the proxy does not change within a run.
static char s_ig[256];
static char s_iid[256];
static char s_key[256];
static char s_token[1024];
static int s_auth_ready = 0;

// Ensure auth parameters are available. Pass force=1 to refetch an expired set.
static int bing_auth_ensure(int force, int verbose, const char* proxy) {
    if (s_auth_ready && !force) return 1;

    s_auth_ready = 0;
    // Try www.bing.com first (like Python), fall back to cn.bing.com.
    if (!bing_setup("www.bing.com", s_ig, s_iid, s_key, s_token, verbose, proxy)) {
        if (verbose) printf("[ERROR] Setup failed, trying cn.bing.com\n");
        if (!bing_setup("cn.bing.com", s_ig, s_iid, s_key, s_token, verbose, proxy)) {
            if (verbose) printf("[ERROR] Both hosts failed\n");
            return 0;
        }
    }
    s_auth_ready = 1;
    return 1;
}

// Main translation function - matching Python translator.translate()
int translate_bing_long(const char* text, const char* source_lang, const char* target_lang,
                       char* result, size_t result_len, int verbose, const char* proxy) {
    if (!text || !source_lang || !target_lang || !result ||
        strlen(source_lang) >= 32 || strlen(target_lang) >= 32) {
        return 0;
    }

    // Convert text to UTF-8. Callers chunk the input first, so a fixed buffer is
    // enough here (see engine_chunk_bytes in xtrans.c).
    char utf8_buf[2048] = { 0 };
    int utf8_len = httpc_any_to_utf8(text, utf8_buf, sizeof(utf8_buf));
    if (utf8_len < 0) {
        fprintf(stderr, "[ERROR] Encoding conversion failed\n");
        return 0;
    }

    if (verbose) {
        printf("[TRANSLATE] '%s' (%s → %s)\n", utf8_buf, source_lang, target_lang);
    }

    // Step 1: Get auth parameters, reusing the cached set when there is one.
    int used_cache = s_auth_ready;
    if (!bing_auth_ensure(0, verbose, proxy)) {
        return 0;
    }

    // Step 2: Normalize languages
    char from_lang[32], to_lang[32];
    normalize_lang(source_lang, from_lang);
    normalize_lang(target_lang, to_lang);

    // Step 3-4: Execute translation using www.bing.com first, maybe redirect to cn.bing.com in httpc_client_request
    int ret = bing_translate("www.bing.com", s_ig, s_iid, s_key, s_token,
                       utf8_buf, from_lang, to_lang, result, result_len, verbose, proxy);

    // Status 205 explicitly rejects the auth parameters, so refresh even when
    // they were just fetched. For other failures, only refresh a cached set.
    if (ret == BING_TRANSLATE_AUTH_REJECTED ||
        (ret == BING_TRANSLATE_FAILED && used_cache)) {
        if (verbose) {
            printf("[DEBUG] Refreshing Bing authentication after %s\n",
                   ret == BING_TRANSLATE_AUTH_REJECTED ? "status 205" : "cached-auth failure");
        }
        if (!bing_auth_ensure(1, verbose, proxy)) {
            return 0;
        }
        ret = bing_translate("www.bing.com", s_ig, s_iid, s_key, s_token,
                        utf8_buf, from_lang, to_lang, result, result_len, verbose, proxy);
    }

    // Keep the public API boolean: an auth rejection must never be accepted as
    // a successful translation by callers that test for a non-zero result.
    return ret == BING_TRANSLATE_OK;
}
