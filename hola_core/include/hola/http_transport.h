/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * HTTP transport facade.
 *
 * Unix-like builds use libcurl directly. Windows builds expose the tiny
 * libcurl-compatible surface Hola actually uses, implemented by WinHTTP in
 * src/http_transport.c. This keeps provider/auth/MCP call sites identical
 * while making TLS certificate validation use the native Windows Schannel
 * trust store instead of an external cacert.pem.
 */
#ifndef HOLA_HTTP_TRANSPORT_H
#define HOLA_HTTP_TRANSPORT_H

#include <stddef.h>

#if defined(_WIN32) || defined(__CYGWIN__) || defined(__MSYS__)
#define HOLA_HTTP_WINHTTP 1

#ifdef __cplusplus
extern "C" {
#endif

typedef long long curl_off_t;

typedef enum {
    CURLE_OK = 0,
    CURLE_UNSUPPORTED_PROTOCOL = 1,
    CURLE_FAILED_INIT = 2,
    CURLE_URL_MALFORMAT = 3,
    CURLE_COULDNT_RESOLVE_HOST = 6,
    CURLE_COULDNT_CONNECT = 7,
    CURLE_WRITE_ERROR = 23,
    CURLE_OPERATION_TIMEDOUT = 28,
    CURLE_SEND_ERROR = 55,
    CURLE_RECV_ERROR = 56,
    CURLE_SSL_CONNECT_ERROR = 35,
    CURLE_PEER_FAILED_VERIFICATION = 60,
    CURLE_ABORTED_BY_CALLBACK = 42,
    CURLE_OUT_OF_MEMORY = 27
} CURLcode;

typedef enum {
    CURLOPT_URL = 10000,
    CURLOPT_POSTFIELDS,
    CURLOPT_HTTPHEADER,
    CURLOPT_WRITEFUNCTION,
    CURLOPT_WRITEDATA,
    CURLOPT_TIMEOUT,
    CURLOPT_TIMEOUT_MS,
    CURLOPT_CONNECTTIMEOUT,
    CURLOPT_CONNECTTIMEOUT_MS,
    CURLOPT_SSL_VERIFYPEER,
    CURLOPT_NOBODY,
    CURLOPT_NOPROGRESS,
    CURLOPT_XFERINFOFUNCTION,
    CURLOPT_XFERINFODATA,
    CURLOPT_LOW_SPEED_TIME,
    CURLOPT_LOW_SPEED_LIMIT,
    CURLOPT_CAINFO
} CURLoption;

typedef enum {
    CURLINFO_RESPONSE_CODE = 0x200002
} CURLINFO;

struct curl_slist {
    char *data;
    struct curl_slist *next;
};

typedef size_t (*hola_curl_write_cb)(void *contents, size_t size,
                                     size_t nmemb, void *userdata);
typedef int (*hola_curl_xferinfo_cb)(void *clientp,
                                     curl_off_t dltotal, curl_off_t dlnow,
                                     curl_off_t ultotal, curl_off_t ulnow);

typedef struct hola_winhttp_curl CURL;

CURL *curl_easy_init(void);
void curl_easy_cleanup(CURL *curl);
CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...);
CURLcode curl_easy_perform(CURL *curl);
CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...);
const char *curl_easy_strerror(CURLcode code);
struct curl_slist *curl_slist_append(struct curl_slist *list, const char *value);
void curl_slist_free_all(struct curl_slist *list);

#ifdef __cplusplus
}
#endif

#else
#include <curl/curl.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Returns "winhttp" on Windows and "libcurl" elsewhere. */
const char *hola_http_backend_name(void);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HTTP_TRANSPORT_H */
