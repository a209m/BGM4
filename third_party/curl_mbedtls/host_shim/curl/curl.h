#ifndef BGM4_CURL_HOST_SHIM_H
#define BGM4_CURL_HOST_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void CURL;
typedef void CURLM;

typedef int CURLcode;
typedef int CURLMcode;
typedef int64_t curl_off_t;

#define LIBCURL_VERSION_NUM 0x080701

#define CURLE_OK 0
#define CURLE_UNSUPPORTED_PROTOCOL 1
#define CURLE_COULDNT_CONNECT 7
#define CURLE_PARTIAL_FILE 18
#define CURLE_HTTP_RETURNED_ERROR 22
#define CURLE_WRITE_ERROR 23
#define CURLE_OPERATION_TIMEDOUT 28
#define CURLE_ABORTED_BY_CALLBACK 42
#define CURLE_SSL_CONNECT_ERROR 35
#define CURLE_GOT_NOTHING 52
#define CURLE_RECV_ERROR 56

#define CURLM_OK 0
#define CURLM_BAD_HANDLE 1
#define CURLM_OUT_OF_MEMORY 3
#define CURLM_INTERNAL_ERROR 4
#define CURLM_CALL_MULTI_PERFORM -1

#define CURL_GLOBAL_DEFAULT 3L
#define CURL_BLOB_COPY 1U
#define CURL_BLOB_NOCOPY 0U

#define CURL_WRITEFUNC_PAUSE 0x10000001U
#define CURLPAUSE_RECV 1
#define CURLPAUSE_SEND 4
#define CURLPAUSE_ALL (CURLPAUSE_RECV | CURLPAUSE_SEND)
#define CURLPAUSE_CONT 0

#define CURLPROTO_HTTP  (1L << 0)
#define CURLPROTO_HTTPS (1L << 1)

#define CURLINFO_EFFECTIVE_URL 0x100001
#define CURLINFO_CONTENT_TYPE  0x100012
#define CURLINFO_RESPONSE_CODE 0x200002
#define CURLINFO_CONTENT_LENGTH_DOWNLOAD_T 0x60000f

#define CURLMSG_DONE 1

#define CURL_ERROR_SIZE 256
#define CURL_MAX_WRITE_SIZE 16384

struct curl_blob {
    void *data;
    size_t len;
    unsigned int flags;
};

struct curl_slist {
    char *data;
    struct curl_slist *next;
};

typedef struct CURLMsg {
    int msg;
    CURL *easy_handle;
    union {
        void *whatever;
        CURLcode result;
    } data;
} CURLMsg;

typedef enum {
    CURLOPT_WRITEDATA = 10001,
    CURLOPT_URL = 10002,
    CURLOPT_ERRORBUFFER = 10010,
    CURLOPT_WRITEFUNCTION = 20011,
    CURLOPT_HTTPHEADER = 10023,
    CURLOPT_HEADERDATA = 10029,
    CURLOPT_FOLLOWLOCATION = 52,
    CURLOPT_USERAGENT = 10018,
    CURLOPT_HEADERFUNCTION = 20079,
    CURLOPT_NOSIGNAL = 99,
    CURLOPT_TIMEOUT = 13,
    CURLOPT_TIMEOUT_MS = 155,
    CURLOPT_CONNECTTIMEOUT_MS = 156,
    CURLOPT_LOW_SPEED_LIMIT = 19,
    CURLOPT_LOW_SPEED_TIME = 20,
    CURLOPT_HTTP200ALIASES = 10104,
    CURLOPT_PRIVATE = 10103,
    CURLOPT_SSL_VERIFYPEER = 64,
    CURLOPT_SSL_VERIFYHOST = 81,
    CURLOPT_CAINFO_BLOB = 40309,
    CURLOPT_REDIR_PROTOCOLS_STR = 10319,
    CURLOPT_PROTOCOLS_STR = 10318,
    CURLOPT_MAXREDIRS = 68,
    CURLOPT_RANGE = 10007,
    CURLOPT_XFERINFOFUNCTION = 20219,
    CURLOPT_XFERINFODATA = 10057,
    CURLOPT_NOPROGRESS = 43,
    CURLOPT_FRESH_CONNECT = 74,
    CURLOPT_CAINFO = 10065,
    CURLOPT_PROTOCOLS = 181,
    CURLOPT_REDIR_PROTOCOLS = 182
} CURLoption;

typedef size_t (*curl_write_callback)(char *ptr, size_t size, size_t nmemb, void *userdata);
typedef int (*curl_xferinfo_callback)(void *clientp, int64_t dltotal, int64_t dlnow,
                                      int64_t ultotal, int64_t ulnow);

CURLcode curl_global_init(long flags);
void curl_global_cleanup(void);

CURL *curl_easy_init(void);
void curl_easy_cleanup(CURL *curl);
CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...);
CURLcode curl_easy_perform(CURL *curl);
CURLcode curl_easy_getinfo(CURL *curl, int info, ...);
CURLcode curl_easy_pause(CURL *handle, int bitmask);
const char *curl_easy_strerror(CURLcode code);

CURLM *curl_multi_init(void);
CURLMcode curl_multi_cleanup(CURLM *multi_handle);
CURLMcode curl_multi_add_handle(CURLM *multi_handle, CURL *curl_handle);
CURLMcode curl_multi_remove_handle(CURLM *multi_handle, CURL *curl_handle);
CURLMcode curl_multi_perform(CURLM *multi_handle, int *running_handles);
CURLMcode curl_multi_poll(CURLM *multi_handle, void *extra_fds, unsigned int extra_nfds,
                          int timeout_ms, int *numfds);
CURLMcode curl_multi_wakeup(CURLM *multi_handle);
CURLMsg *curl_multi_info_read(CURLM *multi_handle, int *msgs_in_queue);
const char *curl_multi_strerror(CURLMcode code);

struct curl_slist *curl_slist_append(struct curl_slist *list, const char *string);
void curl_slist_free_all(struct curl_slist *list);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_CURL_HOST_SHIM_H */
