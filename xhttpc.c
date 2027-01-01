#include "xhttpc.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/base64.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#ifdef _WIN32
#define header_ncasecmp _strnicmp
#else
#include <strings.h>
#define header_ncasecmp strncasecmp
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <iconv.h>
#endif

#include "xhttpc_cacert.h"
#define strndup(str) str?strcpy((char*)malloc(strlen(str) + 1), str):NULL

/**
 * @brief 客户端上下文具体实现（对外隐藏）
 */
struct httpc_client_s {
    httpc_config_t config;                // 配置拷贝
    mbedtls_net_context net_fd;           // 网络套接字
    mbedtls_ssl_context ssl;              // SSL 上下文（HTTPS 用）
    mbedtls_ssl_config ssl_conf;          // SSL 配置（HTTPS 用）
    mbedtls_x509_crt cacert;              // CA 证书（HTTPS 用）
    mbedtls_ctr_drbg_context ctr_drbg;    // 随机数生成器（HTTPS 用）
    mbedtls_entropy_context entropy;      // 熵源（HTTPS 用）
    int is_init;                          // 初始化标记
};

static int is_empty_string(const char* str) {
    return (str == NULL || strlen(str) == 0);
}

/**
 * @brief 代理类型（内部使用）
 */
typedef enum {
    PROXY_NONE = 0,       // 无代理
    PROXY_HTTP_CONNECT,    // HTTP CONNECT
    PROXY_SOCKS5          // SOCKS5
} proxy_type_t;

static void httpc_debug(void* ctx, int level, const char* file, int line, const char* str) {
    (void)level;
    fprintf((FILE*)ctx, u8"%s:%04d: %s", file, line, str);
    fflush((FILE*)ctx);
}

/**
 * @brief 内部代理配置结构（解析后的）
 */
typedef struct {
    proxy_type_t type;       // 代理类型
    char* host;              // 代理服务器地址
    char* port;              // 代理服务器端口
    char* username;          // 代理用户名（可选）
    char* password;          // 代理密码（可选）
    int enabled;             // 是否启用代理（1=启用，0=禁用）
} parsed_proxy_config_t;

/**
 * @brief 解析代理字符串
 */
static parsed_proxy_config_t parse_proxy_string(const char* proxy_str) {
    parsed_proxy_config_t proxy = {
        .type = PROXY_NONE,
        .host = NULL,
        .port = NULL,
        .username = NULL,
        .password = NULL,
        .enabled = 0
    };

    if (!proxy_str || strlen(proxy_str) == 0) {
        return proxy;
    }

    char* proxy_copy = strndup(proxy_str);
    if (!proxy_copy)
        return proxy;

    // 解析代理类型
    if (strstr(proxy_copy, "socks5://") == proxy_copy || strstr(proxy_copy, "socks5h://") == proxy_copy) {
        proxy.type = PROXY_SOCKS5;
        proxy.enabled = 1;
        char* host_part = NULL;
        if (strstr(proxy_copy, "socks5://") == proxy_copy) {
            host_part = proxy_copy + strlen("socks5://");
        } else {
            host_part = proxy_copy + strlen("socks5h://");
        }

        // 解析主机名和端口
        char* colon = strchr(host_part, ':');
        char* at = strchr(host_part, '@');

        if (at && colon && at < colon) {
            // 有认证信息
            char* user_part = host_part;
            *at = '\0';

            char* pass_part = strchr(user_part, ':');
            if (pass_part) {
                *pass_part = '\0';
                proxy.username = strndup(user_part);
                proxy.password = strndup(pass_part + 1);
            } else {
                proxy.username = strndup(user_part);
            }

            host_part = at + 1;
            colon = strchr(host_part, ':');
        }

        if (colon) {
            *colon = '\0';
            proxy.host = strndup(host_part);
            proxy.port = strndup(colon + 1);

            // 去除路径部分
            char* path = strchr(proxy.port, '/');
            if (path) {
                *path = '\0';
            }
        } else {
            proxy.host = strndup(host_part);
            proxy.port = strndup("1080");  // 默认SOCKS5端口
        }
    } else if (strstr(proxy_copy, "http://") == proxy_copy || strstr(proxy_copy, "https://") == proxy_copy) {
        proxy.type = PROXY_HTTP_CONNECT;
        proxy.enabled = 1;

        char* scheme_end = strstr(proxy_copy, "://");
        char* host_part = scheme_end + 3;

        // 解析主机名和端口
        char* colon = strchr(host_part, ':');
        char* at = strchr(host_part, '@');

        if (at && colon && at < colon) {
            // 有认证信息
            char* user_part = host_part;
            *at = '\0';

            char* pass_part = strchr(user_part, ':');
            if (pass_part) {
                *pass_part = '\0';
                proxy.username = strndup(user_part);
                proxy.password = strndup(pass_part + 1);
            } else {
                proxy.username = strndup(user_part);
            }

            host_part = at + 1;
            colon = strchr(host_part, ':');
        }

        if (colon) {
            *colon = '\0';
            proxy.host = strndup(host_part);
            proxy.port = strndup(colon + 1);

            // 去除路径部分
            char* path = strchr(proxy.port, '/');
            if (path) {
                *path = '\0';
            }
        } else {
            proxy.host = strndup(host_part);
            proxy.port = strndup("8080");  // 默认HTTP代理端口
        }
    } else {
        // 直接指定的主机:端口格式
        char* colon = strchr(proxy_copy, ':');
        if (colon) {
            *colon = '\0';
            proxy.host = strndup(proxy_copy);
            proxy.port = strndup(colon + 1);
            proxy.type = PROXY_HTTP_CONNECT;  // 默认HTTP CONNECT
            proxy.enabled = 1;
        }
    }

    free(proxy_copy);
    return proxy;
}

/**
 * @brief 释放解析后的代理配置
 */
static void free_parsed_proxy(parsed_proxy_config_t* proxy) {
    if (proxy) {
        if (proxy->host) free(proxy->host);
        if (proxy->port) free(proxy->port);
        if (proxy->username) free(proxy->username);
        if (proxy->password) free(proxy->password);
        proxy->type = PROXY_NONE;
        proxy->host = NULL;
        proxy->port = NULL;
        proxy->username = NULL;
        proxy->password = NULL;
        proxy->enabled = 0;
    }
}

/**
 * @brief 初始化 HTTPS 相关上下文（双证书策略，适配 mbedtls 2.16.11）
 */
static httpc_err_t httpc_https_init(httpc_client_t* client) {
    int ret;
    const char* pers = "httpc_client";

    // 初始化随机数生成器
    mbedtls_ctr_drbg_init(&client->ctr_drbg);
    mbedtls_entropy_init(&client->entropy);
    ret = mbedtls_ctr_drbg_seed(&client->ctr_drbg, mbedtls_entropy_func, &client->entropy,
        (const unsigned char*)pers, strlen(pers));
    if (ret != 0) {
        fprintf(stderr, u8"随机数生成器初始化失败: %d\n", ret);
        return HTTPC_ERR_INIT;
    }

    // ===================== 核心：双证书分支加载逻辑 =====================
    mbedtls_x509_crt_init(&client->cacert);
    int cert_ret = 0;

    // 1. 优先使用指定的证书文件（若路径有效）
    if (!is_empty_string(client->config.ca_cert_path)) {
        cert_ret = mbedtls_x509_crt_parse_file(&client->cacert, client->config.ca_cert_path);
        if (cert_ret < 0) {
            fprintf(stderr, u8"证书文件 [%s] 加载失败: -0x%04x\n", client->config.ca_cert_path, (unsigned int)-cert_ret);
            return HTTPC_ERR_SSL_CERT;
        }
        //fprintf(stdout, u8"✅ 证书文件 [%s] 加载成功（跳过 %d 个无效证书）\n", client->config.ca_cert_path, cert_ret);
    }
    // 2. 回退使用内置内存证书（路径无效时）
    else {
        const unsigned char* cacert_data = httpc_cacert_get_data();
        size_t cacert_len = httpc_cacert_get_len();
        cert_ret = mbedtls_x509_crt_parse(&client->cacert, cacert_data, cacert_len);
        if (cert_ret < 0) {
            fprintf(stderr, u8"❌ 内置证书解析失败: -0x%04x\n", (unsigned int)-cert_ret);
            return HTTPC_ERR_SSL_CERT;
        }
        //fprintf(stdout, u8"✅ 内置证书解析成功（跳过 %d 个无效证书）\n", cert_ret);
    }

    // 初始化 SSL 配置
    mbedtls_ssl_config_init(&client->ssl_conf);
    ret = mbedtls_ssl_config_defaults(&client->ssl_conf, MBEDTLS_SSL_IS_CLIENT,
        MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        fprintf(stderr, u8"SSL 配置初始化失败: %d\n", ret);
        return HTTPC_ERR_INIT;
    }

    // 设置 SSL 验证模式和 CA 证书链
    mbedtls_ssl_conf_authmode(&client->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&client->ssl_conf, &client->cacert, NULL);
    mbedtls_ssl_conf_rng(&client->ssl_conf, mbedtls_ctr_drbg_random, &client->ctr_drbg);

    // 启用调试（如果配置开启）
    if (client->config.debug_level > 0) {
        mbedtls_ssl_conf_dbg(&client->ssl_conf, httpc_debug, stdout);
    }

    // 初始化 SSL 上下文
    mbedtls_ssl_init(&client->ssl);
    ret = mbedtls_ssl_setup(&client->ssl, &client->ssl_conf);
    if (ret != 0) {
        fprintf(stderr, u8"SSL 上下文初始化失败: %d\n", ret);
        return HTTPC_ERR_INIT;
    }

    // 设置服务器主机名（SNI 扩展，mbedtls 2.16.11 支持）
    ret = mbedtls_ssl_set_hostname(&client->ssl, client->config.server_host);
    if (ret != 0) {
        fprintf(stderr, u8"设置 SNI 失败: %d\n", ret);
        return HTTPC_ERR_INIT;
    }

    return HTTPC_SUCCESS;
}

/**
 * @brief SOCKS5代理连接握手
 */
static httpc_err_t socks5_handshake(httpc_client_t* client, const char* target_host, const char* target_port) {
    if (!client || !target_host || !target_port) {
        return HTTPC_ERR_PARAM;
    }

    // SOCKS5 版本标识和认证方法选择
    unsigned char req1[] = {0x05, 0x01, 0x00};  // 版本5，1种认证方法，无认证
    int ret = mbedtls_net_send(&client->net_fd, req1, sizeof(req1));
    if (ret <= 0) {
        fprintf(stderr, u8"SOCKS5代理握手失败: 发送认证方法选择失败\n");
        return HTTPC_ERR_PROXY_CONNECT;
    }

    unsigned char resp1[2];
    ret = mbedtls_net_recv(&client->net_fd, resp1, sizeof(resp1));
    if (ret <= 0) {
        fprintf(stderr, u8"SOCKS5代理握手失败: 接收认证方法响应失败\n");
        return HTTPC_ERR_PROXY_CONNECT;
    }

    if (resp1[0] != 0x05) {
        fprintf(stderr, u8"SOCKS5代理不支持的版本: 0x%02X\n", resp1[0]);
        return HTTPC_ERR_PROXY_CONNECT;
    }

    if (resp1[1] != 0x00) {  // 只支持无认证
        if (resp1[1] == 0xFF) {
            fprintf(stderr, u8"SOCKS5代理需要认证，当前版本不支持\n");
            return HTTPC_ERR_PROXY_AUTH;
        } else {
            fprintf(stderr, u8"SOCKS5代理不支持的认证方法: 0x%02X\n", resp1[1]);
            return HTTPC_ERR_PROXY_CONNECT;
        }
    }

    // SOCKS5 请求
    int port = atoi(target_port);
    if (port <= 0 || port > 65535) {
        return HTTPC_ERR_PARAM;
    }

    unsigned char req2[1024];
    int req2_len = 0;
    req2[req2_len++] = 0x05;  // 版本5
    req2[req2_len++] = 0x01;  // 命令：CONNECT
    req2[req2_len++] = 0x00;  // 保留字段

    // 目标地址类型
    struct in_addr addr4;
    struct in6_addr addr6;

    if (inet_pton(AF_INET, target_host, &addr4) == 1) {  // IPv4
        req2[req2_len++] = 0x01;  // IPv4地址类型
        memcpy(req2 + req2_len, &addr4, 4);
        req2_len += 4;
    } else if (inet_pton(AF_INET6, target_host, &addr6) == 1) {  // IPv6
        req2[req2_len++] = 0x04;  // IPv6地址类型
        memcpy(req2 + req2_len, &addr6, 16);
        req2_len += 16;
    } else {  // 域名
        req2[req2_len++] = 0x03;  // 域名地址类型
        int host_len = (int)strlen(target_host);
        if (host_len > 255) {
            return HTTPC_ERR_PARAM;
        }
        req2[req2_len++] = (unsigned char)host_len;
        memcpy(req2 + req2_len, target_host, host_len);
        req2_len += host_len;
    }

    // 目标端口（网络字节序）
    req2[req2_len++] = (unsigned char)((port >> 8) & 0xFF);
    req2[req2_len++] = (unsigned char)(port & 0xFF);

    ret = mbedtls_net_send(&client->net_fd, req2, req2_len);
    if (ret <= 0) {
        fprintf(stderr, u8"SOCKS5代理握手失败: 发送连接请求失败\n");
        return HTTPC_ERR_PROXY_CONNECT;
    }

    // SOCKS5 响应
    unsigned char resp2[1024];
    ret = mbedtls_net_recv(&client->net_fd, resp2, 4);
    if (ret < 4) {
        fprintf(stderr, u8"SOCKS5代理响应不完整: 只收到 %d 字节\n", ret);
        return HTTPC_ERR_PROXY_CONNECT;
    }

    if (resp2[0] != 0x05) {
        fprintf(stderr, u8"SOCKS5代理响应版本错误: 0x%02X\n", resp2[0]);
        return HTTPC_ERR_PROXY_CONNECT;
    }

    int reply_code = resp2[1];
    if (reply_code != 0x00) {  // 0x00表示成功
        const char* error_msg[] = {
            "成功", "通用失败", "被禁止", "网络不可达",
            "主机不可达", "连接被拒绝", "TTL过期", "命令不支持",
            "地址类型不支持"
        };
        if (reply_code <= 8) {
            fprintf(stderr, u8"SOCKS5代理连接失败: %s\n", error_msg[reply_code]);
        } else {
            fprintf(stderr, u8"SOCKS5代理连接失败: 未知错误 (0x%02X)\n", reply_code);
        }
        return HTTPC_ERR_PROXY_CONNECT;
    }

    // 解析响应地址
    int addr_type = resp2[3];
    int addr_len = 0;
    if (addr_type == 0x01) {
        addr_len = 4;  // IPv4
    } else if (addr_type == 0x04) {
        addr_len = 16;  // IPv6
    } else if (addr_type == 0x03) {
        unsigned char domain_len;
        ret = mbedtls_net_recv(&client->net_fd, &domain_len, 1);
        if (ret != 1) {
            return HTTPC_ERR_PROXY_CONNECT;
        }
        addr_len = domain_len;
    } else {
        fprintf(stderr, u8"SOCKS5代理响应地址类型不支持: 0x%02X\n", addr_type);
        return HTTPC_ERR_PROXY_CONNECT;
    }

    if (addr_len > 0) {
        unsigned char addr_buf[256];
        int need_read = addr_len;
        while (need_read > 0) {
            ret = mbedtls_net_recv(&client->net_fd, addr_buf, (size_t)need_read);
            if (ret <= 0) {
                return HTTPC_ERR_PROXY_CONNECT;
            }
            need_read -= ret;
        }
    }

    // 解析响应端口
    unsigned char port_buf[2];
    ret = mbedtls_net_recv(&client->net_fd, port_buf, 2);
    if (ret != 2) {
        return HTTPC_ERR_PROXY_CONNECT;
    }

    return HTTPC_SUCCESS;
}

/**
 * @brief HTTP CONNECT代理连接
 */
static httpc_err_t http_connect_proxy(httpc_client_t* client, const char* target_host, const char* target_port, const parsed_proxy_config_t* proxy) {
    if (!client || !target_host || !target_port) {
        return HTTPC_ERR_PARAM;
    }

    // 构建HTTP CONNECT请求
    char connect_req[1024];
    int req_len = snprintf(connect_req, sizeof(connect_req),
                          "CONNECT %s:%s HTTP/1.1\r\n"
                          "Host: %s:%s\r\n"
                          "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n"
                          "Proxy-Connection: Keep-Alive\r\n",
                          target_host, target_port,
                          target_host, target_port);

    // 添加代理认证（如果有）
    if (proxy && proxy->username && proxy->password) {
        // 使用Base64编码用户名:密码
        char creds[256];
        int creds_len = snprintf(creds, sizeof(creds), "%s:%s",
                                 proxy->username, proxy->password);
        if (creds_len < 0 || (size_t)creds_len >= sizeof(creds)) {
            return HTTPC_ERR_PROXY_AUTH;
        }

        char b64_creds[512];
        size_t b64_len = 0;
        if (mbedtls_base64_encode((unsigned char*)b64_creds, sizeof(b64_creds) - 1,
                                  &b64_len, (const unsigned char*)creds,
                                  (size_t)creds_len) != 0) {
            return HTTPC_ERR_PROXY_AUTH;
        }
        b64_creds[b64_len] = '\0';

        req_len += snprintf(connect_req + req_len, sizeof(connect_req) - req_len,
                          "Proxy-Authorization: Basic %s\r\n", b64_creds);
    }

    req_len += snprintf(connect_req + req_len, sizeof(connect_req) - req_len,
                      "\r\n");

    int ret = mbedtls_net_send(&client->net_fd, (const unsigned char*)connect_req, req_len);
    if (ret <= 0) {
        fprintf(stderr, u8"HTTP代理连接请求失败: 发送失败\n");
        return HTTPC_ERR_PROXY_CONNECT;
    }

    // 读取代理响应
    char resp_buffer[1024];
    memset(resp_buffer, 0, sizeof(resp_buffer));
    ret = mbedtls_net_recv(&client->net_fd, (unsigned char*)resp_buffer, sizeof(resp_buffer) - 1);
    if (ret <= 0) {
        fprintf(stderr, u8"HTTP代理响应失败: 接收失败\n");
        return HTTPC_ERR_PROXY_CONNECT;
    }

    // 解析状态码
    int status_code = 0;
    sscanf(resp_buffer, "HTTP/1.%*d %d", &status_code);

    if (status_code != 200) {
        fprintf(stderr, u8"HTTP代理连接失败: 状态码 %d\n", status_code);
        if (status_code == 407) {
            return HTTPC_ERR_PROXY_AUTH;
        }
        return HTTPC_ERR_PROXY_CONNECT;
    }

    return HTTPC_SUCCESS;
}

/**
 * @brief 初始化客户端上下文
 */
httpc_client_t* httpc_client_init(const httpc_config_t* config) {
    if (config == NULL || config->server_host == NULL || config->server_port == NULL) {
        fprintf(stderr, u8"参数非法（服务器地址/端口不能为空）\n");
        return NULL;
    }

    // 检查HTTP请求配置
    if (!config->request && (!config->method || !config->url_path)) {
        fprintf(stderr, u8"参数非法（必须提供完整request字符串或method+url_path组件）\n");
        return NULL;
    }

    // 分配客户端上下文
    httpc_client_t* client = (httpc_client_t*)calloc(1, sizeof(httpc_client_t));
    if (client == NULL) {
        fprintf(stderr, u8"内存分配失败\n");
        return NULL;
    }

    // 拷贝配置
    memcpy(&client->config, config, sizeof(httpc_config_t));
    client->is_init = 0;

    // 初始化网络套接字
    mbedtls_net_init(&client->net_fd);

    // 处理代理连接
    if (config->proxy && strlen(config->proxy) > 0) {
        parsed_proxy_config_t parsed_proxy = parse_proxy_string(config->proxy);
        if (parsed_proxy.enabled) {
            // 连接代理服务器
            int ret = mbedtls_net_connect(&client->net_fd, parsed_proxy.host, parsed_proxy.port, MBEDTLS_NET_PROTO_TCP);
            if (ret != 0) {
                fprintf(stderr, u8"连接代理服务器 %s:%s 失败: %d\n", parsed_proxy.host, parsed_proxy.port, ret);
                free_parsed_proxy(&parsed_proxy);
                free(client);
                return NULL;
            }

            // 根据代理类型进行握手
            if (parsed_proxy.type == PROXY_SOCKS5) {
                httpc_err_t proxy_err = socks5_handshake(client, config->server_host, config->server_port);
                if (proxy_err != HTTPC_SUCCESS) {
                    fprintf(stderr, u8"SOCKS5代理连接失败: %d\n", proxy_err);
                    mbedtls_net_free(&client->net_fd);
                    free_parsed_proxy(&parsed_proxy);
                    free(client);
                    return NULL;
                }
            } else if (parsed_proxy.type == PROXY_HTTP_CONNECT) {
                httpc_err_t proxy_err = http_connect_proxy(client, config->server_host, config->server_port, &parsed_proxy);
                if (proxy_err != HTTPC_SUCCESS) {
                    fprintf(stderr, u8"HTTP代理连接失败: %d\n", proxy_err);
                    mbedtls_net_free(&client->net_fd);
                    free_parsed_proxy(&parsed_proxy);
                    free(client);
                    return NULL;
                }
            }

            free_parsed_proxy(&parsed_proxy);
        } else {
            free_parsed_proxy(&parsed_proxy);
            // 直接连接服务器（TCP）
            int ret = mbedtls_net_connect(&client->net_fd, config->server_host, config->server_port, MBEDTLS_NET_PROTO_TCP);
            if (ret != 0) {
                fprintf(stderr, u8"连接服务器 %s:%s 失败: %d\n", config->server_host, config->server_port, ret);
                free(client);
                return NULL;
            }
        }
    } else {
        // 直接连接服务器（TCP）
        int ret = mbedtls_net_connect(&client->net_fd, config->server_host, config->server_port, MBEDTLS_NET_PROTO_TCP);
        if (ret != 0) {
            fprintf(stderr, u8"连接服务器 %s:%s 失败: %d\n", config->server_host, config->server_port, ret);
            free(client);
            return NULL;
        }
    }

    // 如果是 HTTPS，初始化 SSL 相关逻辑
    if (config->is_https) {
        int ret = httpc_https_init(client);
        if (ret != HTTPC_SUCCESS) {
            mbedtls_net_free(&client->net_fd);
            free(client);
            return NULL;
        }

        // 绑定 SSL BIO
        mbedtls_ssl_set_bio(&client->ssl, &client->net_fd, mbedtls_net_send, mbedtls_net_recv, NULL);

        // SSL 握手
        ret = 0;
        while ((ret = mbedtls_ssl_handshake(&client->ssl)) != 0) {
            if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                fprintf(stderr, u8"SSL 握手失败: -0x%04x\n", (unsigned int)-ret);
                mbedtls_net_free(&client->net_fd);
                free(client);
                return NULL;
            }
        }

        // 验证服务器证书
        uint32_t verify_flags = mbedtls_ssl_get_verify_result(&client->ssl);
        if (verify_flags != 0) {
            char vrfy_buf[512];
            mbedtls_x509_crt_verify_info(vrfy_buf, sizeof(vrfy_buf), "  ! ", verify_flags);
            fprintf(stderr, u8"服务器证书验证失败: %s\n", vrfy_buf);
            mbedtls_net_free(&client->net_fd);
            free(client);
            return NULL;
        }
    }

    client->is_init = 1;
    return client;
}

/**
 * @brief 解析HTTP响应头
 */
httpc_err_t httpc_parse_response(const char* response_data, httpc_response_t* response) {
    if (!response_data || !response) {
        return HTTPC_ERR_PARAM;
    }

    // 初始化响应结构
    memset(response, 0, sizeof(httpc_response_t));

    // 查找状态行 "HTTP/1.1 200 OK"
    const char* status_line = response_data;
    while (*status_line && *status_line != '\n') {
        status_line++;
    }

    // 解析状态码 - 查找 "HTTP/1.x XXX" 格式
    const char* status_start = response_data;
    // 跳过 "HTTP/"
    while (*status_start && *status_start != ' ') {
        status_start++;
    }
    // 跳过空格
    while (*status_start && *status_start == ' ') {
        status_start++;
    }

    if (isdigit(*status_start)) {
        response->status_code = atoi(status_start);
    }

    // 查找Location头
    const char* location_pos = strstr(response_data, "\nLocation:");
    if (location_pos) {
        location_pos += 10; // 跳过 "\nLocation:"
        while (*location_pos && isspace(*location_pos)) {
            location_pos++;
        }

        const char* location_end = location_pos;
        while (*location_end && *location_end != '\r' && *location_end != '\n') {
            location_end++;
        }

        size_t location_len = location_end - location_pos;
        if (location_len > 0 && location_len < sizeof(response->location) - 1) {
            strncpy(response->location, location_pos, location_len);
            response->location[location_len] = '\0';
        }
    }

    // 查找头部和内容的分界 "\r\n\r\n"
    const char* header_end = strstr(response_data, "\r\n\r\n");
    if (header_end) {
        response->header_length = header_end - response_data + 4;
        response->content_start = (char*)header_end + 4;
        response->content_length = strlen(response->content_start);
    } else {
        // 没有找到头部，假设整个都是内容
        response->content_start = (char*)response_data;
        response->content_length = strlen(response_data);
    }

    return HTTPC_SUCCESS;
}

char* httpc_text_body(char* response) {
    char* headers_end = response ? strstr(response, "\r\n\r\n") : NULL;
    if (!headers_end) return NULL;
    char* body = headers_end + 4;
    char* end = body + strlen(body);
    int chunked = 0;
    for (char* line = response; line < headers_end; ) {
        char* next = strstr(line, "\r\n");
        char* header = line;
        line = next + 2;
        if (header_ncasecmp(header, "Transfer-Encoding:", 18) == 0) {
            char* value = header + 18;
            value += strspn(value, " \t");
            if (header_ncasecmp(value, "chunked", 7) ||
                value + 7 + strspn(value + 7, " \t") != next) return NULL;
            chunked = 1;
        } else if (header_ncasecmp(header, "Content-Length:", 15) == 0) {
            char* value = header + 15;
            value += strspn(value, " \t");
            char* tail;
            if (!isdigit((unsigned char)*value) ||
                strtoull(value, &tail, 10) != (size_t)(end - body) ||
                tail + strspn(tail, " \t") != next) return NULL;
        }
    }
    if (!chunked) return body;

    char* out = body;
    char* p = body;
    for (;;) {
        if (!isxdigit((unsigned char)*p)) return NULL;
        char* tail;
        errno = 0;
        unsigned long long len = strtoull(p, &tail, 16);
        if (errno || (*tail != ';' && *tail != '\r')) return NULL;
        char* line_end = strstr(tail, "\r\n");
        if (!line_end) return NULL;
        p = line_end + 2;
        if (!len) {
            if (strncmp(p, "\r\n", 2) && !strstr(p, "\r\n\r\n")) return NULL;
            *out = '\0';
            return body;
        }
        if (len > (size_t)(end - p) || strncmp(p + len, "\r\n", 2)) return NULL;
        memmove(out, p, (size_t)len);
        out += len;
        p += len + 2;
    }
}

/**
 * @brief 从URL解析主机和路径
 */
static httpc_err_t parse_url(const char* url, char* host, size_t host_len, char* path, size_t path_len, int* is_https) {
    if (!url || !host || !path || !is_https) {
        return HTTPC_ERR_PARAM;
    }

    // 默认值
    *is_https = 0;
    host[0] = '\0';
    path[0] = '\0';

    // 跳过协议
    const char* url_start = url;
    if (strncmp(url_start, "https://", 8) == 0) {
        *is_https = 1;
        url_start += 8;
    } else if (strncmp(url_start, "http://", 7) == 0) {
        url_start += 7;
    }

    // 提取主机名
    const char* host_start = url_start;
    const char* host_end = strchr(host_start, '/');

    size_t host_len_actual;
    if (host_end) {
        host_len_actual = host_end - host_start;
        // 提取路径
        strncpy(path, host_end, path_len - 1);
        path[path_len - 1] = '\0';
    } else {
        host_len_actual = strlen(host_start);
        strncpy(path, "/", path_len - 1);
        path[path_len - 1] = '\0';
    }

    if (host_len_actual >= host_len) {
        return HTTPC_ERR_PARAM;
    }

    strncpy(host, host_start, host_len_actual);
    host[host_len_actual] = '\0';

    return HTTPC_SUCCESS;
}

/**
 * @brief 动态拼接HTTP请求字符串
 */
static char* build_request(const httpc_config_t* config, size_t* request_len) {
    if (!config) {
        return NULL;
    }

    // 模式2：如果提供了完整请求字符串，直接复制
    if (config->request) {
        char* request = malloc(strlen(config->request) + 1);
        if (!request) {
            return NULL;
        }
        strcpy(request, config->request);
        *request_len = strlen(config->request);
        return request;
    }

    // 模式1：动态构建请求
    if (!config->method || !config->url_path || !config->server_host) return NULL;

    size_t data_len = config->data ? (config->data_length ? config->data_length :
                                     strlen(config->data)) : 0;
    const char* agent = config->user_agent ? config->user_agent :
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0.0) Safari/537.36";
    const char* type = config->content_type ? config->content_type :
        "application/x-www-form-urlencoded";
    const char* extra = config->extra_headers ? config->extra_headers : "";
    char length_header[64] = "";
    if (data_len) snprintf(length_header, sizeof(length_header), "\r\nContent-Length: %zu\r\n", data_len);

    const char* format = "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                         "User-Agent: %s\r\n%s%s%s%s%s\r\n";
    int size = snprintf(NULL, 0, format, config->method, config->url_path, config->server_host,
                        agent, data_len ? "Content-Type: " : "", data_len ? type : "",
                        length_header, extra, *extra ? "\r\n" : "");
    if (size < 0 || data_len > SIZE_MAX - (size_t)size - 1) return NULL;
    *request_len = (size_t)size + data_len;
    char* request = malloc(*request_len + 1);
    if (!request) return NULL;
    snprintf(request, (size_t)size + 1, format, config->method, config->url_path, config->server_host,
             agent, data_len ? "Content-Type: " : "", data_len ? type : "",
             length_header, extra, *extra ? "\r\n" : "");
    if (data_len) memcpy(request + size, config->data, data_len);
    request[*request_len] = '\0';
    return request;
}

char* httpc_build_request(const httpc_config_t* config) {
    size_t length;
    return build_request(config, &length);
}

/**
 * @brief 发送单个HTTP请求（不处理重定向）
 */
static httpc_err_t httpc_single_request(httpc_client_t* client, char* resp_buf, size_t resp_buf_len, size_t* actual_read) {
    if (client == NULL || !client->is_init || resp_buf == NULL || resp_buf_len == 0) {
        return HTTPC_ERR_PARAM;
    }

    int ret;
    size_t total_read = 0;

    // 动态构建请求
    size_t req_len;
    char* req = build_request(&client->config, &req_len);
    if (!req) {
        fprintf(stderr, "Failed to build HTTP request\n");
        return HTTPC_ERR_PARAM;
    }

    if (client->config.debug_level > 0)
        printf("[DEBUG] sending %zu bytes to %s\n", req_len, client->config.server_host);

    // A successful write may consume only part of the request. Never send its C terminator.
    size_t sent = 0;
    while (sent < req_len) {
        const unsigned char* data = (const unsigned char*)req + sent;
        ret = client->config.is_https
            ? mbedtls_ssl_write(&client->ssl, data, req_len - sent)
            : mbedtls_net_send(&client->net_fd, data, req_len - sent);
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (ret <= 0) {
            free(req);
            return HTTPC_ERR_WRITE;
        }
        sent += (size_t)ret;
    }
    free(req);

    // 接收响应
    memset(resp_buf, 0, resp_buf_len);
    while (1) {
        size_t read_len = resp_buf_len - total_read - 1; // 留空终止符
        if (read_len == 0) break;

        if (client->config.is_https) {
            ret = mbedtls_ssl_read(&client->ssl, (unsigned char*)(resp_buf + total_read), read_len);
        }
        else {
            ret = mbedtls_net_recv(&client->net_fd, (unsigned char*)(resp_buf + total_read), read_len);
        }

        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == 0) {
            break; // 连接关闭
        }
        if (ret < 0) {
            fprintf(stderr, u8"接收响应失败: %d\n", ret);
            return HTTPC_ERR_READ;
        }

        total_read += ret;
        if (total_read >= resp_buf_len - 1) break; // 缓冲区满
    }

    if (actual_read != NULL) {
        *actual_read = total_read;
    }
    if (client->config.debug_level > 0)
        printf("[DEBUG] Receive response, len=%d.\n", (int)total_read);
    return HTTPC_SUCCESS;
}

void httpc_client_free(httpc_client_t* client) {
    if (client == NULL) return;

    if (client->config.is_https) {
        mbedtls_ssl_close_notify(&client->ssl);
        mbedtls_x509_crt_free(&client->cacert);
        mbedtls_ssl_free(&client->ssl);
        mbedtls_ssl_config_free(&client->ssl_conf);
        mbedtls_ctr_drbg_free(&client->ctr_drbg);
        mbedtls_entropy_free(&client->entropy);
    }

    mbedtls_net_free(&client->net_fd);
    free(client);
}

/**
 * @brief 发送 HTTP/HTTPS 请求并接收响应（带响应信息）
 */
httpc_err_t httpc_client_request(httpc_client_t* client,
    char* resp_buf,
    size_t resp_buf_len,
    size_t* actual_read) {

    if (!client || !resp_buf || resp_buf_len == 0) {
        return HTTPC_ERR_PARAM;
    }

    int redirect_count = 0;
    const int max_redirects = 5;  // 最大重定向次数

    // 保存原始配置
    httpc_err_t result = HTTPC_ERR_REDIRECT;
    httpc_client_t* new_client = NULL;

    while (redirect_count < max_redirects) {
        // 发送当前请求
        result = httpc_single_request(client, resp_buf, resp_buf_len, actual_read);

        if (result != HTTPC_SUCCESS) {
            break;
        }

        // 解析响应
        httpc_response_t current_response;
        result = httpc_parse_response(resp_buf, &current_response);

        if (result != HTTPC_SUCCESS) {
            break;
        }

        // 检查是否需要重定向
        if (current_response.status_code == 301 || current_response.status_code == 302) {
            if (strlen(current_response.location) == 0) {
                result = HTTPC_ERR_REDIRECT;
                break;
            }

            // 解析重定向URL
            char new_host[256] = {0};
            char new_path[1024] = {0};
            int new_is_https = 0;

            // 处理相对URL和绝对URL
            if (current_response.location[0] == '/') {
                // 相对路径，保持当前主机
                strcpy(new_host, client->config.server_host);
                strncpy(new_path, current_response.location, sizeof(new_path) - 1);
                new_is_https = client->config.is_https;
            } else {
                // 绝对路径，解析新主机
                result = parse_url(current_response.location, new_host, sizeof(new_host),
                                 new_path, sizeof(new_path), &new_is_https);

                if (result != HTTPC_SUCCESS) {
                    break;
                }
            }

            if (client->config.debug_level) {
                printf("[REDIRECT] %d: %s -> %s (Path: %s)\n",
                       current_response.status_code,
                       client->config.server_host,
                       new_host,
                       new_path);
            }

            // 更新客户端配置
            httpc_config_t new_config = client->config;
            new_config.server_host = new_host;
            new_config.url_path = new_path;
            new_config.is_https = new_is_https;
            new_config.request = NULL;

            // 重新连接到新主机
            if(new_client)
                httpc_client_free(new_client);
            new_client = httpc_client_init(&new_config);
            if (!new_client) {
                result = HTTPC_ERR_CONNECT;
                break;
            }

            // 释放旧客户端，使用新客户端
            client = new_client;

            redirect_count++;
        } else {
            // 不需要重定向，成功完成
            result = HTTPC_SUCCESS;
            break;
        }
    }

    if (redirect_count >= max_redirects) {
        result = HTTPC_ERR_TOO_MANY_REDIRECTS;
    }

    if(new_client)
        httpc_client_free(new_client);

    // 恢复原始配置（如果需要的话）
    // 注意：这里我们不恢复客户端状态，因为请求可能已经成功
    return result;
}

// URL编码函数
char* httpc_url_encode(const char* str) {
    if (!str) return NULL;

    size_t len = strlen(str);
    char* encoded = malloc(len * 3 + 1); // 最坏情况：所有字符都需要编码
    if (!encoded) return NULL;

    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        char c = str[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            encoded[j++] = c;
        } else if (c == ' ') {
            encoded[j++] = '+';
        } else {
            snprintf(encoded + j, 4, "%%%02X", (unsigned char)c);
            j += 3;
        }
    }
    encoded[j] = '\0';

    return encoded;
}

// 简单的语言检测
const char* httpc_detect_language(const char* text) {
    if (!text) return "en";

    int chinese = 0, english = 0, total = 0;

    for (const char* p = text; *p; p++) {
        if ((*p & 0x80) && (*(p+1) & 0x80)) {
            // 简单的中文字符检测（UTF-8）
            chinese++;
            p++; // 跳过下一个字节
        } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) {
            english++;
        }
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') total++;
    }

    if (total == 0) return "en";
    if ((double)chinese / total > 0.3) return "zh-cn";
    if ((double)english / total > 0.5) return "en";
    return "en";
}

static int json_hex_value(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_hex_quad(const char* s, unsigned* value) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int digit = json_hex_value((unsigned char)s[i]);
        if (digit < 0) return 0;
        v = (v << 4) | (unsigned)digit;
    }
    *value = v;
    return 1;
}

static int append_utf8(unsigned cp, char* result, size_t result_len, size_t* used) {
    unsigned char bytes[4];
    size_t count;

    if (cp == 0 || cp > 0x10FFFF) return 0;  // C string output cannot contain NUL.
    if (cp <= 0x7F) {
        bytes[0] = (unsigned char)cp;
        count = 1;
    } else if (cp <= 0x7FF) {
        bytes[0] = (unsigned char)(0xC0 | (cp >> 6));
        bytes[1] = (unsigned char)(0x80 | (cp & 0x3F));
        count = 2;
    } else if (cp <= 0xFFFF) {
        bytes[0] = (unsigned char)(0xE0 | (cp >> 12));
        bytes[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        bytes[2] = (unsigned char)(0x80 | (cp & 0x3F));
        count = 3;
    } else {
        bytes[0] = (unsigned char)(0xF0 | (cp >> 18));
        bytes[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        bytes[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        bytes[3] = (unsigned char)(0x80 | (cp & 0x3F));
        count = 4;
    }

    if (*used + count >= result_len) return 0;
    memcpy(result + *used, bytes, count);
    *used += count;
    return 1;
}

// Return the unescaped closing quote for a JSON string whose opening quote has
// already been consumed. Escaped quotes and escaped backslashes are skipped as
// pairs, so an embedded \" can never terminate the value early.
static const char* json_string_end(const char* start) {
    const unsigned char* p = (const unsigned char*)start;
    while (*p) {
        if (*p == '"') return (const char*)p;
        if (*p < 0x20) return NULL;
        if (*p == '\\') {
            if (p[1] == '\0') return NULL;
            p += 2;
        } else {
            p++;
        }
    }
    return NULL;
}

int httpc_decode_unicode(const char* start, size_t len, char* result, size_t result_len) {
    if (!start || !result || result_len == 0) return 0;

    size_t i = 0;
    size_t used = 0;
    while (i < len) {
        unsigned char c = (unsigned char)start[i];
        if (c < 0x20) return 0;

        if (c != '\\') {
            if (used + 1 >= result_len) return 0;
            result[used++] = (char)c;
            i++;
            continue;
        }

        if (i + 1 >= len) return 0;
        switch (start[i + 1]) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                unsigned cp;
                if (i + 5 >= len || !json_hex_quad(start + i + 2, &cp)) return 0;
                size_t consumed = 6;

                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned low;
                    if (i + 11 >= len || start[i + 6] != '\\' || start[i + 7] != 'u' ||
                        !json_hex_quad(start + i + 8, &low) || low < 0xDC00 || low > 0xDFFF) {
                        return 0;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    consumed = 12;
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return 0;
                }

                if (!append_utf8(cp, result, result_len, &used)) return 0;
                i += consumed;
                continue;
            }
            default:
                return 0;
        }

        if (used + 1 >= result_len) return 0;
        result[used++] = (char)c;
        i += 2;
    }

    result[used] = '\0';
    return 1;
}

int httpc_parse_json_string(const char* opening_quote, const char** end_out,
                            char* result, size_t result_len) {
    if (!opening_quote || *opening_quote != '"' || !result || result_len == 0) return 0;

    const char* start = opening_quote + 1;
    const char* end = json_string_end(start);
    if (!end || !httpc_decode_unicode(start, (size_t)(end - start), result, result_len)) return 0;

    if (end_out) *end_out = end + 1;
    return 1;
}

int httpc_extract_json_string(const char* json, const char* field_name,
                              char* result, size_t result_len) {
    if (!json || !field_name || !result || result_len == 0) return 0;

    size_t field_len = strlen(field_name);
    const char* p = json;
    while (*p) {
        if (*p != '"') {
            p++;
            continue;
        }

        const char* key_start = p + 1;
        const char* key_end = json_string_end(key_start);
        if (!key_end) return 0;

        const char* after = key_end + 1;
        while (*after && isspace((unsigned char)*after)) after++;
        if ((size_t)(key_end - key_start) == field_len &&
            memcmp(key_start, field_name, field_len) == 0 && *after == ':') {
            after++;
            while (*after && isspace((unsigned char)*after)) after++;
            if (*after != '"') return 0;
            return httpc_parse_json_string(after, NULL, result, result_len);
        }

        p = key_end + 1;
    }
    return 0;
}

/**
 * @brief 从JSON响应中提取translatedText字段
 * @param json_response JSON响应字符串
 * @return 提取的翻译文本（需要调用者释放内存）
 */
char* httpc_extract_translation(const char* json_response) {
    if (!json_response) return NULL;

    size_t capacity = strlen(json_response) + 1;
    char* result = malloc(capacity);
    if (!result) return NULL;
    if (!httpc_extract_json_string(json_response, "translatedText", result, capacity)) {
        free(result);
        return NULL;
    }
    return result;
}

// Extract pattern using string search - similar to re.search in Python. A quote
// terminator skips escaped quotes instead of stopping at the first raw '"' byte.
int httpc_extract_pattern(const char* content, const char* start_pattern, const char* end_pattern, char* result, size_t result_len) {
    if (!content || !start_pattern || !end_pattern || !result || result_len == 0) return 0;

    const char* start = strstr(content, start_pattern);
    if (!start) return 0;

    start += strlen(start_pattern);
    const char* end = strcmp(end_pattern, "\"") == 0 ? json_string_end(start) : strstr(start, end_pattern);
    if (!end) return 0;

    return httpc_decode_unicode(start, (size_t)(end - start), result, result_len);
}

static int is_utf8(const char* str, size_t len) {
    if (str == NULL) return 0;
    if (len == 0) len = strlen(str);

    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)str[i];
        int need = 0;

        if (c < 0x80) { // 单字节 ASCII
            need = 1;
        } else if (c < 0xE0) { // 双字节 UTF-8
            need = 2;
        } else if (c < 0xF0) { // 三字节 UTF-8（中文核心）
            need = 3;
        } else if (c < 0xF8) { // 四字节 UTF-8
            need = 4;
        } else {
            return 0; // 非法 UTF-8 首字节
        }

        // 检查剩余长度是否足够
        if (i + need > len) return 0;
        // 检查后续字节是否符合 10xxxxxx 格式
        for (int j = 1; j < need; j++) {
            if (((unsigned char)str[i + j] & 0xC0) != 0x80) {
                return 0;
            }
        }
        i += need;
    }
    return 1;
}

static int gbk_to_utf8(const char* gbk_str, char* utf8_buf, size_t buf_len) {
    if (gbk_str == NULL || utf8_buf == NULL || buf_len == 0) return -1;

#ifdef _WIN32
    // Windows 平台：GBK(CP936) → 宽字符 → UTF-8
    int wlen = MultiByteToWideChar(936, 0, gbk_str, -1, NULL, 0);
    if (wlen <= 0) return -1;

    wchar_t* wbuf = (wchar_t*)malloc(wlen * sizeof(wchar_t));
    if (wbuf == NULL) return -1;
    MultiByteToWideChar(936, 0, gbk_str, -1, wbuf, wlen);

    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, utf8_buf, (int)buf_len, NULL, NULL);
    free(wbuf);
    return (utf8_len > 0) ? utf8_len - 1 : -1; // 减去终止符

#else
    // Linux/嵌入式：iconv 实现 GBK → UTF-8
    iconv_t cd = iconv_open("UTF-8", "GBK");
    if (cd == (iconv_t)-1) return -1;

    char* in_buf = (char*)gbk_str;
    size_t in_len = strlen(gbk_str);
    char* out_buf = utf8_buf;
    size_t out_len = buf_len - 1; // 留终止符

    size_t ret = iconv(cd, &in_buf, &in_len, &out_buf, &out_len);
    iconv_close(cd);

    if (ret == (size_t)-1) return -1;
    *out_buf = '\0'; // 加终止符
    return (buf_len - 1 - out_len); // 返回实际转换长度
#endif
}

// 转utf-8
int httpc_any_to_utf8(const char* input_str, char* output_buf, size_t buf_len) {
    if (input_str == NULL || output_buf == NULL || buf_len == 0) return -1;

    // 1. 先检测是否已经是 UTF-8
    if (is_utf8(input_str, 0)) {
        size_t len = strlen(input_str);
        if (len >= buf_len) return -1; // 缓冲区不足
        strcpy(output_buf, input_str);
        return (int)len;
    }

    // 2. 非 UTF-8 → 按 GBK 转 UTF-8
    return gbk_to_utf8(input_str, output_buf, buf_len);
}
