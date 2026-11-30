/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Native Windows HTTP transport for Hola.
 *
 * The public facade intentionally mirrors only the small libcurl surface
 * used by this repository. On Windows requests are executed through WinHTTP,
 * which delegates HTTPS certificate validation to Schannel and the Windows
 * certificate stores. Unix-like platforms continue to use libcurl directly.
 */
#include "hola/http_transport.h"

#include <stdlib.h>
#include <string.h>

const char *hola_http_backend_name(void) {
#ifdef HOLA_HTTP_WINHTTP
    return "winhttp";
#else
    return "libcurl";
#endif
}

#ifdef HOLA_HTTP_WINHTTP

#include <stdarg.h>
#include <stdint.h>
#include <windows.h>
#include <winhttp.h>

struct hola_winhttp_curl {
    char *url;
    const char *post_fields;          /* borrowed until perform(), like CURLOPT_POSTFIELDS */
    struct curl_slist *headers;       /* borrowed until perform() */
    hola_curl_write_cb write_cb;
    void *write_data;
    hola_curl_xferinfo_cb xfer_cb;
    void *xfer_data;
    long timeout_ms;
    long connect_timeout_ms;
    long low_speed_time_s;
    long low_speed_limit;
    long verify_peer;
    long no_body;
    long no_progress;
    long response_code;
    DWORD win_error;
};

static char *dup_string(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *out = (char *)malloc(n);
    if (out) memcpy(out, s, n);
    return out;
}

static wchar_t *utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0)
        n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *out = (wchar_t *)calloc((size_t)n, sizeof(wchar_t));
    if (!out) return NULL;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, out, n) &&
        !MultiByteToWideChar(CP_ACP, 0, s, -1, out, n)) {
        free(out);
        return NULL;
    }
    return out;
}

static wchar_t *wide_slice(const wchar_t *s, DWORD len) {
    wchar_t *out = (wchar_t *)calloc((size_t)len + 1, sizeof(wchar_t));
    if (!out) return NULL;
    if (len) memcpy(out, s, (size_t)len * sizeof(wchar_t));
    out[len] = L'\0';
    return out;
}

static CURLcode map_winhttp_error(DWORD err) {
    switch (err) {
        case ERROR_WINHTTP_TIMEOUT:
            return CURLE_OPERATION_TIMEDOUT;
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
            return CURLE_COULDNT_RESOLVE_HOST;
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return CURLE_COULDNT_CONNECT;
        case ERROR_WINHTTP_INVALID_URL:
        case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:
            return CURLE_URL_MALFORMAT;
        case ERROR_WINHTTP_SECURE_FAILURE:
            return CURLE_PEER_FAILED_VERIFICATION;
        default:
            return CURLE_RECV_ERROR;
    }
}

static int request_aborted(const CURL *curl,
                           curl_off_t dltotal, curl_off_t dlnow,
                           curl_off_t ultotal, curl_off_t ulnow) {
    if (!curl || curl->no_progress || !curl->xfer_cb) return 0;
    return curl->xfer_cb(curl->xfer_data, dltotal, dlnow, ultotal, ulnow) != 0;
}

CURL *curl_easy_init(void) {
    CURL *curl = (CURL *)calloc(1, sizeof(*curl));
    if (!curl) return NULL;
    curl->verify_peer = 1;
    curl->no_progress = 1;
    return curl;
}

void curl_easy_cleanup(CURL *curl) {
    if (!curl) return;
    free(curl->url);
    free(curl);
}

CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...) {
    if (!curl) return CURLE_FAILED_INIT;
    va_list ap;
    va_start(ap, option);
    CURLcode rc = CURLE_OK;

    switch (option) {
        case CURLOPT_URL: {
            const char *v = va_arg(ap, const char *);
            char *copy = dup_string(v);
            if (v && !copy) rc = CURLE_OUT_OF_MEMORY;
            else {
                free(curl->url);
                curl->url = copy;
            }
            break;
        }
        case CURLOPT_POSTFIELDS:
            curl->post_fields = va_arg(ap, const char *);
            break;
        case CURLOPT_HTTPHEADER:
            curl->headers = va_arg(ap, struct curl_slist *);
            break;
        case CURLOPT_WRITEFUNCTION:
            curl->write_cb = va_arg(ap, hola_curl_write_cb);
            break;
        case CURLOPT_WRITEDATA:
            curl->write_data = va_arg(ap, void *);
            break;
        case CURLOPT_XFERINFOFUNCTION:
            curl->xfer_cb = va_arg(ap, hola_curl_xferinfo_cb);
            break;
        case CURLOPT_XFERINFODATA:
            curl->xfer_data = va_arg(ap, void *);
            break;
        case CURLOPT_CAINFO:
            (void)va_arg(ap, const char *);
            /* WinHTTP/Schannel uses the Windows trust stores natively. */
            break;
        case CURLOPT_TIMEOUT:
            curl->timeout_ms = va_arg(ap, long) * 1000L;
            break;
        case CURLOPT_TIMEOUT_MS:
            curl->timeout_ms = va_arg(ap, long);
            break;
        case CURLOPT_CONNECTTIMEOUT:
            curl->connect_timeout_ms = va_arg(ap, long) * 1000L;
            break;
        case CURLOPT_CONNECTTIMEOUT_MS:
            curl->connect_timeout_ms = va_arg(ap, long);
            break;
        case CURLOPT_LOW_SPEED_TIME:
            curl->low_speed_time_s = va_arg(ap, long);
            break;
        case CURLOPT_LOW_SPEED_LIMIT:
            curl->low_speed_limit = va_arg(ap, long);
            break;
        case CURLOPT_SSL_VERIFYPEER:
            curl->verify_peer = va_arg(ap, long);
            break;
        case CURLOPT_NOBODY:
            curl->no_body = va_arg(ap, long);
            break;
        case CURLOPT_NOPROGRESS:
            curl->no_progress = va_arg(ap, long);
            break;
        default:
            rc = CURLE_UNSUPPORTED_PROTOCOL;
            break;
    }

    va_end(ap);
    return rc;
}

CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...) {
    if (!curl) return CURLE_FAILED_INIT;
    va_list ap;
    va_start(ap, info);
    CURLcode rc = CURLE_OK;
    if (info == CURLINFO_RESPONSE_CODE) {
        long *out = va_arg(ap, long *);
        if (out) *out = curl->response_code;
    } else {
        rc = CURLE_UNSUPPORTED_PROTOCOL;
    }
    va_end(ap);
    return rc;
}

struct curl_slist *curl_slist_append(struct curl_slist *list, const char *value) {
    if (!value) return list;
    struct curl_slist *node = (struct curl_slist *)calloc(1, sizeof(*node));
    if (!node) return NULL;
    node->data = dup_string(value);
    if (!node->data) {
        free(node);
        return NULL;
    }
    if (!list) return node;
    struct curl_slist *tail = list;
    while (tail->next) tail = tail->next;
    tail->next = node;
    return list;
}

void curl_slist_free_all(struct curl_slist *list) {
    while (list) {
        struct curl_slist *next = list->next;
        free(list->data);
        free(list);
        list = next;
    }
}

const char *curl_easy_strerror(CURLcode code) {
    switch (code) {
        case CURLE_OK: return "No error";
        case CURLE_UNSUPPORTED_PROTOCOL: return "Unsupported HTTP option or protocol";
        case CURLE_FAILED_INIT: return "HTTP transport initialization failed";
        case CURLE_URL_MALFORMAT: return "Malformed URL";
        case CURLE_COULDNT_RESOLVE_HOST: return "Could not resolve host";
        case CURLE_COULDNT_CONNECT: return "Could not connect";
        case CURLE_WRITE_ERROR: return "Response write callback failed";
        case CURLE_OPERATION_TIMEDOUT: return "HTTP operation timed out";
        case CURLE_SEND_ERROR: return "HTTP send failed";
        case CURLE_RECV_ERROR: return "HTTP receive failed";
        case CURLE_SSL_CONNECT_ERROR: return "TLS connection failed";
        case CURLE_PEER_FAILED_VERIFICATION: return "TLS certificate verification failed";
        case CURLE_ABORTED_BY_CALLBACK: return "Operation aborted by callback";
        case CURLE_OUT_OF_MEMORY: return "Out of memory";
        default: return "HTTP transport error";
    }
}

static void close_handle(HINTERNET *handle) {
    if (handle && *handle) {
        WinHttpCloseHandle(*handle);
        *handle = NULL;
    }
}

static CURLcode fail_with_last_error(CURL *curl, CURLcode fallback) {
    DWORD err = GetLastError();
    if (curl) curl->win_error = err;
    CURLcode mapped = map_winhttp_error(err);
    return mapped == CURLE_RECV_ERROR ? fallback : mapped;
}

CURLcode curl_easy_perform(CURL *curl) {
    if (!curl || !curl->url || !*curl->url) return CURLE_URL_MALFORMAT;

    curl->response_code = 0;
    curl->win_error = ERROR_SUCCESS;

    wchar_t *url = utf8_to_wide(curl->url);
    if (!url) return CURLE_URL_MALFORMAT;

    URL_COMPONENTS parts;
    memset(&parts, 0, sizeof(parts));
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = (DWORD)-1;
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url, 0, 0, &parts)) {
        free(url);
        return fail_with_last_error(curl, CURLE_URL_MALFORMAT);
    }

    if (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) {
        free(url);
        return CURLE_UNSUPPORTED_PROTOCOL;
    }

    wchar_t *host = wide_slice(parts.lpszHostName, parts.dwHostNameLength);
    if (!host) {
        free(url);
        return CURLE_OUT_OF_MEMORY;
    }

    size_t path_len = (size_t)parts.dwUrlPathLength + (size_t)parts.dwExtraInfoLength;
    wchar_t *path = (wchar_t *)calloc(path_len + 2, sizeof(wchar_t));
    if (!path) {
        free(host);
        free(url);
        return CURLE_OUT_OF_MEMORY;
    }
    size_t off = 0;
    if (parts.dwUrlPathLength) {
        memcpy(path, parts.lpszUrlPath, (size_t)parts.dwUrlPathLength * sizeof(wchar_t));
        off += parts.dwUrlPathLength;
    } else {
        path[off++] = L'/';
    }
    if (parts.dwExtraInfoLength) {
        memcpy(path + off, parts.lpszExtraInfo, (size_t)parts.dwExtraInfoLength * sizeof(wchar_t));
        off += parts.dwExtraInfoLength;
    }
    path[off] = L'\0';

    HINTERNET session = WinHttpOpen(L"Hola Agent/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        free(path); free(host); free(url);
        return fail_with_last_error(curl, CURLE_FAILED_INIT);
    }

    int connect_ms = curl->connect_timeout_ms > 0 ? (int)curl->connect_timeout_ms : 30000;
    int receive_ms = -1;
    if (curl->timeout_ms > 0)
        receive_ms = (int)curl->timeout_ms;
    else if (curl->low_speed_time_s > 0)
        receive_ms = (int)(curl->low_speed_time_s * 1000L);
    int send_ms = curl->timeout_ms > 0 ? (int)curl->timeout_ms : connect_ms;
    WinHttpSetTimeouts(session, connect_ms, connect_ms, send_ms, receive_ms);

    HINTERNET connection = WinHttpConnect(session, host, parts.nPort, 0);
    if (!connection) {
        CURLcode rc = fail_with_last_error(curl, CURLE_COULDNT_CONNECT);
        close_handle(&session);
        free(path); free(host); free(url);
        return rc;
    }

    const wchar_t *verb = curl->no_body ? L"HEAD" : (curl->post_fields ? L"POST" : L"GET");
    DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connection, verb, path, NULL,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        CURLcode rc = fail_with_last_error(curl, CURLE_FAILED_INIT);
        close_handle(&connection);
        close_handle(&session);
        free(path); free(host); free(url);
        return rc;
    }

    /* Match CURLOPT_SSL_VERIFYPEER=0 without disabling hostname/date checks. */
    if (parts.nScheme == INTERNET_SCHEME_HTTPS && !curl->verify_peer) {
        DWORD security_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
        WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS,
                         &security_flags, sizeof(security_flags));
    }

    for (struct curl_slist *h = curl->headers; h; h = h->next) {
        wchar_t *header = utf8_to_wide(h->data);
        if (!header) {
            close_handle(&request); close_handle(&connection); close_handle(&session);
            free(path); free(host); free(url);
            return CURLE_OUT_OF_MEMORY;
        }
        BOOL ok = WinHttpAddRequestHeaders(request, header, (DWORD)-1L,
                                           WINHTTP_ADDREQ_FLAG_ADD);
        free(header);
        if (!ok) {
            CURLcode rc = fail_with_last_error(curl, CURLE_SEND_ERROR);
            close_handle(&request); close_handle(&connection); close_handle(&session);
            free(path); free(host); free(url);
            return rc;
        }
    }

    DWORD body_len = 0;
    LPVOID body = WINHTTP_NO_REQUEST_DATA;
    if (curl->post_fields) {
        size_t n = strlen(curl->post_fields);
        if (n > UINT32_MAX) {
            close_handle(&request); close_handle(&connection); close_handle(&session);
            free(path); free(host); free(url);
            return CURLE_SEND_ERROR;
        }
        body_len = (DWORD)n;
        body = body_len ? (LPVOID)(uintptr_t)curl->post_fields : WINHTTP_NO_REQUEST_DATA;
    }

    if (request_aborted(curl, 0, 0, body_len, 0)) {
        close_handle(&request); close_handle(&connection); close_handle(&session);
        free(path); free(host); free(url);
        return CURLE_ABORTED_BY_CALLBACK;
    }

    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            body, body_len, body_len, 0)) {
        CURLcode rc = fail_with_last_error(curl, CURLE_SEND_ERROR);
        close_handle(&request); close_handle(&connection); close_handle(&session);
        free(path); free(host); free(url);
        return rc;
    }

    if (request_aborted(curl, 0, 0, body_len, body_len)) {
        close_handle(&request); close_handle(&connection); close_handle(&session);
        free(path); free(host); free(url);
        return CURLE_ABORTED_BY_CALLBACK;
    }

    if (!WinHttpReceiveResponse(request, NULL)) {
        CURLcode rc = fail_with_last_error(curl, CURLE_RECV_ERROR);
        close_handle(&request); close_handle(&connection); close_handle(&session);
        free(path); free(host); free(url);
        return rc;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (WinHttpQueryHeaders(request,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &status_size, WINHTTP_NO_HEADER_INDEX)) {
        curl->response_code = (long)status;
    }

    CURLcode result = CURLE_OK;
    curl_off_t downloaded = 0;
    if (!curl->no_body) {
        for (;;) {
            if (request_aborted(curl, 0, downloaded, body_len, body_len)) {
                result = CURLE_ABORTED_BY_CALLBACK;
                break;
            }

            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) {
                result = fail_with_last_error(curl, CURLE_RECV_ERROR);
                break;
            }
            if (available == 0) break;

            DWORD chunk = available > 65536u ? 65536u : available;
            unsigned char *buffer = (unsigned char *)malloc(chunk);
            if (!buffer) {
                result = CURLE_OUT_OF_MEMORY;
                break;
            }

            DWORD got = 0;
            if (!WinHttpReadData(request, buffer, chunk, &got)) {
                free(buffer);
                result = fail_with_last_error(curl, CURLE_RECV_ERROR);
                break;
            }
            if (got == 0) {
                free(buffer);
                break;
            }

            downloaded += got;
            if (curl->write_cb) {
                size_t consumed = curl->write_cb(buffer, 1, (size_t)got, curl->write_data);
                if (consumed != (size_t)got) {
                    free(buffer);
                    result = CURLE_WRITE_ERROR;
                    break;
                }
            }
            free(buffer);
        }
    }

    close_handle(&request);
    close_handle(&connection);
    close_handle(&session);
    free(path);
    free(host);
    free(url);
    return result;
}

#endif /* HOLA_HTTP_WINHTTP */
