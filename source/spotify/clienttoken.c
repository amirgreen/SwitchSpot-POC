#include "clienttoken.h"

#include <curl/curl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"

#include "proto/clienttoken_minimal.pb-c.h"
#include "proto/connectivity_minimal.pb-c.h"

// Opaque context struct definition.
#define SPOTIFY_KEYMASTER_CLIENT_ID "65b708073fc0480ea92a077233ca87bd"
#define SPOTIFY_CLIENT_SEMANTIC_VERSION "1.2.52.442"

// The client token context holds information about the device and the fetched token, and provides functions to initialize, fetch, and clean up the client token.
struct clienttoken_ctx {
    char* device_id;
    char* token;
};

typedef struct {
    uint8_t* data;
    size_t size;
} clienttoken_memory_buffer;

// Helper function to duplicate strings, since strdup is not standard C.
static char* clienttoken_strdup(const char* source)
{
    if (source == NULL)
        return NULL;

    size_t len = strlen(source);
    char* copy = malloc(len + 1);

    if (copy == NULL)
        return NULL;

    memcpy(copy, source, len + 1);
    return copy;
}

// Callback function for libcurl to write received data into a memory buffer. This will be called multiple times as data is received, and the buffer will be dynamically resized to hold all the data. The userp parameter should be a pointer to a clienttoken_memory_buffer struct that holds the current buffer and its size.
static size_t clienttoken_write_callback(
    void* contents,
    size_t size,
    size_t nmemb,
    void* userp
)
{
    size_t total_size = size * nmemb;
    clienttoken_memory_buffer* buffer = userp;

    uint8_t* grown = realloc(buffer->data, buffer->size + total_size);

    if (grown == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to grow response buffer.\n");
        return 0;
    }

    buffer->data = grown;
    memcpy(buffer->data + buffer->size, contents, total_size);
    buffer->size += total_size;

    return total_size;
}

// Initializes the client token context with device identity information.
clienttoken_ctx* clienttoken_init(const char* device_id)
{
    if (device_id == NULL)
    {
        log_error("[CLIENT TOKEN] Missing device_id.\n");
        return NULL;
    }

    clienttoken_ctx* ctx = calloc(1, sizeof(clienttoken_ctx));

    if (ctx == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to allocate context.\n");
        return NULL;
    }

    ctx->device_id = clienttoken_strdup(device_id);

    if (ctx->device_id == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to copy device_id.\n");
        clienttoken_destroy(ctx);
        return NULL;
    }

    log_info("[CLIENT TOKEN] Initialized.\n");

    return ctx;
}

// Cleans up the client token context and frees associated resources.
void clienttoken_destroy(clienttoken_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->device_id != NULL)
        free(ctx->device_id);

    if (ctx->token != NULL)
        free(ctx->token);

    free(ctx);
}

// Returns the fetched client token, or NULL if no token has been fetched yet. The returned string is owned by the context and should not be freed by the caller.
const char* clienttoken_get_token(clienttoken_ctx* ctx)
{
    if (ctx == NULL)
        return NULL;

    return ctx->token;
}

// Fetches a client token from Spotify using the information in the context. This involves building a ClientDataRequest protobuf message with device information, sending it to the Spotify client token endpoint, and parsing the response to extract the token. The fetched token is stored in the context for later retrieval. Returns 0 on success or -1 on failure.
int clienttoken_fetch(clienttoken_ctx* ctx)
{
    if (ctx == NULL)
    {
        log_error("[CLIENT TOKEN] Cannot fetch token with NULL ctx.\n");
        return -1;
    }

    Spotify__Clienttoken__Data__V0__NativeDesktopLinuxData linux_data =
        SPOTIFY__CLIENTTOKEN__DATA__V0__NATIVE_DESKTOP_LINUX_DATA__INIT;

    Spotify__Clienttoken__Data__V0__PlatformSpecificData platform_data =
        SPOTIFY__CLIENTTOKEN__DATA__V0__PLATFORM_SPECIFIC_DATA__INIT;

    Spotify__Clienttoken__Data__V0__ConnectivitySdkData connectivity_data =
        SPOTIFY__CLIENTTOKEN__DATA__V0__CONNECTIVITY_SDK_DATA__INIT;

    Spotify__Clienttoken__Http__V0__ClientDataRequest client_data =
        SPOTIFY__CLIENTTOKEN__HTTP__V0__CLIENT_DATA_REQUEST__INIT;

    Spotify__Clienttoken__Http__V0__ClientTokenRequest request =
        SPOTIFY__CLIENTTOKEN__HTTP__V0__CLIENT_TOKEN_REQUEST__INIT;

    linux_data.system_name = "Nintendo Switch";
    linux_data.system_release = "Horizon";
    linux_data.system_version = "0";
    linux_data.hardware = "aarch64";

    platform_data.desktop_linux = &linux_data;

    connectivity_data.platform_specific_data = &platform_data;
    connectivity_data.device_id = ctx->device_id;

    client_data.client_version = SPOTIFY_CLIENT_SEMANTIC_VERSION;
    client_data.client_id = SPOTIFY_KEYMASTER_CLIENT_ID;
    client_data.connectivity_sdk_data = &connectivity_data;

    request.request_type =
        SPOTIFY__CLIENTTOKEN__HTTP__V0__CLIENT_TOKEN_REQUEST_TYPE__REQUEST_CLIENT_DATA_REQUEST;
    request.client_data = &client_data;

    size_t request_len =
        spotify__clienttoken__http__v0__client_token_request__get_packed_size(&request);

    if (request_len == 0)
    {
        log_error("[CLIENT TOKEN] Packed request size was zero.\n");
        return -1;
    }

    uint8_t* request_buf = malloc(request_len);

    if (request_buf == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to allocate packed request buffer.\n");
        return -1;
    }

    size_t packed =
        spotify__clienttoken__http__v0__client_token_request__pack(
            &request,
            request_buf
        );

    if (packed != request_len)
    {
        log_error(
            "[CLIENT TOKEN] Packed size mismatch. expected=%zu actual=%zu\n",
            request_len,
            packed
        );

        free(request_buf);
        return -1;
    }

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CLIENT TOKEN] curl_easy_init failed.\n");
        free(request_buf);
        return -1;
    }

    clienttoken_memory_buffer response = {
        .data = NULL,
        .size = 0
    };

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");

    curl_easy_setopt(curl, CURLOPT_URL, "https://clienttoken.spotify.com/v1/clienttoken");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_buf);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)request_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, clienttoken_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CLIENT TOKEN] Requesting Spotify client token...\n");

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(request_buf);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CLIENT TOKEN] Request failed: %s\n",
            curl_easy_strerror(curl_res)
        );

        free(response.data);
        return -1;
    }

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CLIENT TOKEN] HTTP status %ld from client-token endpoint.\n",
            http_status
        );

        free(response.data);
        return -1;
    }

    if (response.data == NULL || response.size == 0)
    {
        log_error("[CLIENT TOKEN] Empty response body.\n");
        free(response.data);
        return -1;
    }

    Spotify__Clienttoken__Http__V0__ClientTokenResponse* token_response =
        spotify__clienttoken__http__v0__client_token_response__unpack(
            NULL,
            response.size,
            response.data
        );

    free(response.data);

    if (token_response == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to unpack ClientTokenResponse.\n");
        return -1;
    }

    if (
        token_response->response_type ==
        SPOTIFY__CLIENTTOKEN__HTTP__V0__CLIENT_TOKEN_RESPONSE_TYPE__RESPONSE_CHALLENGES_RESPONSE
    )
    {
        log_error(
            "[CLIENT TOKEN] Spotify returned a challenge response. Hashcash support is not implemented yet.\n"
        );

        spotify__clienttoken__http__v0__client_token_response__free_unpacked(
            token_response,
            NULL
        );

        return -1;
    }

    if (
        token_response->response_type !=
        SPOTIFY__CLIENTTOKEN__HTTP__V0__CLIENT_TOKEN_RESPONSE_TYPE__RESPONSE_GRANTED_TOKEN_RESPONSE ||
        token_response->granted_token == NULL ||
        token_response->granted_token->token == NULL
    )
    {
        log_error(
            "[CLIENT TOKEN] Response did not contain a granted token. response_type=%d\n",
            token_response->response_type
        );

        spotify__clienttoken__http__v0__client_token_response__free_unpacked(
            token_response,
            NULL
        );

        return -1;
    }

    if (ctx->token != NULL)
    {
        free(ctx->token);
        ctx->token = NULL;
    }

    ctx->token = clienttoken_strdup(token_response->granted_token->token);

    if (ctx->token == NULL)
    {
        log_error("[CLIENT TOKEN] Failed to copy granted token.\n");

        spotify__clienttoken__http__v0__client_token_response__free_unpacked(
            token_response,
            NULL
        );

        return -1;
    }

    log_info(
        "[CLIENT TOKEN] Received granted token. refresh_after=%d, expires_after=%d\n",
        token_response->granted_token->refresh_after_seconds,
        token_response->granted_token->expires_after_seconds
    );

    spotify__clienttoken__http__v0__client_token_response__free_unpacked(
        token_response,
        NULL
    );

    return 0;
}