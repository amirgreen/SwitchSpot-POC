#include "login5.h"

#include <curl/curl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "proto/login5_minimal.pb-c.h"

#define SPOTIFY_KEYMASTER_CLIENT_ID "65b708073fc0480ea92a077233ca87bd"

// Opaque context struct definition.
struct login5_ctx {
    char* device_id;
    char* access_token;
    int expires_in;
};

typedef struct {
    uint8_t* data;
    size_t size;
} login5_memory_buffer;

// Helper function to duplicate strings, since strdup is not standard C.
static char* login5_strdup(const char* source)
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

// Callback function for libcurl to write received data into a memory buffer. This will be called multiple times as data is received, and the buffer will be dynamically resized to hold all the data. The userp parameter should be a pointer to a login5_memory_buffer struct that holds the current buffer and its size.
static size_t login5_write_callback(
    void* contents,
    size_t size,
    size_t nmemb,
    void* userp
)
{
    size_t total_size = size * nmemb;
    login5_memory_buffer* buffer = userp;

    uint8_t* grown = realloc(buffer->data, buffer->size + total_size);

    if (grown == NULL)
    {
        log_error("[LOGIN5] Failed to grow response buffer.\n");
        return 0;
    }

    buffer->data = grown;
    memcpy(buffer->data + buffer->size, contents, total_size);
    buffer->size += total_size;

    return total_size;
}

// Initializes the login5 context with device identity information.
login5_ctx* login5_init(const char* device_id)
{
    if (device_id == NULL)
    {
        log_error("[LOGIN5] Missing device_id.\n");
        return NULL;
    }

    login5_ctx* ctx = calloc(1, sizeof(login5_ctx));

    if (ctx == NULL)
    {
        log_error("[LOGIN5] Failed to allocate context.\n");
        return NULL;
    }

    ctx->device_id = login5_strdup(device_id);

    if (ctx->device_id == NULL)
    {
        log_error("[LOGIN5] Failed to copy device_id.\n");
        login5_destroy(ctx);
        return NULL;
    }

    log_info("[LOGIN5] Initialized.\n");

    return ctx;
}

// Cleans up the login5 context and frees associated resources.
void login5_destroy(login5_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->device_id != NULL)
        free(ctx->device_id);

    if (ctx->access_token != NULL)
        free(ctx->access_token);

    free(ctx);
}

// Returns the fetched access token, or NULL if no token has been fetched yet. The returned string is owned by the context and should not be freed by the caller.
const char* login5_get_access_token(login5_ctx* ctx)
{
    if (ctx == NULL)
        return NULL;

    return ctx->access_token;
}

// Returns the number of seconds until the fetched access token expires, or 0 if no token has been fetched yet. The returned value is owned by the context and should not be modified by the caller.
int login5_get_expires_in(login5_ctx* ctx)
{
    if (ctx == NULL)
        return 0;

    return ctx->expires_in;
}

// Fetches a bearer token from Spotify using stored credentials. This involves building a LoginRequest protobuf message with the provided client token, username, and authentication data, sending it to the Spotify Login5 endpoint, and parsing the response to extract the access token and its expiration time. The fetched token and expiration time are stored in the context for later retrieval. Returns 0 on success or -1 on failure.
int login5_fetch_stored_credential_token(
    login5_ctx* ctx,
    const char* client_token,
    const char* username,
    const uint8_t* auth_data,
    size_t auth_data_len
)
{
    if (
        ctx == NULL ||
        client_token == NULL ||
        username == NULL ||
        auth_data == NULL ||
        auth_data_len == 0
    )
    {
        log_error("[LOGIN5] Invalid arguments for stored-credential login.\n");
        return -1;
    }

    Spotify__Login5__V3__ClientInfo client_info =
        SPOTIFY__LOGIN5__V3__CLIENT_INFO__INIT;

    Spotify__Login5__V3__StoredCredential stored_credential =
        SPOTIFY__LOGIN5__V3__STORED_CREDENTIAL__INIT;

    Spotify__Login5__V3__LoginRequest request =
        SPOTIFY__LOGIN5__V3__LOGIN_REQUEST__INIT;

    client_info.client_id = SPOTIFY_KEYMASTER_CLIENT_ID;
    client_info.device_id = ctx->device_id;

    stored_credential.username = (char*)username;
    stored_credential.data.len = auth_data_len;
    stored_credential.data.data = (uint8_t*)auth_data;

    request.client_info = &client_info;
    request.login_method_case =
        SPOTIFY__LOGIN5__V3__LOGIN_REQUEST__LOGIN_METHOD_STORED_CREDENTIAL;
    request.stored_credential = &stored_credential;

    size_t request_len =
        spotify__login5__v3__login_request__get_packed_size(&request);

    if (request_len == 0)
    {
        log_error("[LOGIN5] Packed LoginRequest size was zero.\n");
        return -1;
    }

    uint8_t* request_buf = malloc(request_len);

    if (request_buf == NULL)
    {
        log_error("[LOGIN5] Failed to allocate request buffer.\n");
        return -1;
    }

    size_t packed =
        spotify__login5__v3__login_request__pack(&request, request_buf);

    if (packed != request_len)
    {
        log_error(
            "[LOGIN5] Packed request size mismatch. expected=%zu actual=%zu\n",
            request_len,
            packed
        );

        free(request_buf);
        return -1;
    }

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[LOGIN5] curl_easy_init failed.\n");
        free(request_buf);
        return -1;
    }

    login5_memory_buffer response = {
        .data = NULL,
        .size = 0
    };

    char client_token_header[2048];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, client_token_header);

    curl_easy_setopt(curl, CURLOPT_URL, "https://login5.spotify.com/v3/login");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_buf);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)request_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, login5_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[LOGIN5] Requesting bearer token using stored credentials...\n");

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(request_buf);

    if (curl_res != CURLE_OK)
    {
        log_error("[LOGIN5] Request failed: %s\n", curl_easy_strerror(curl_res));
        free(response.data);
        return -1;
    }

    if (http_status < 200 || http_status >= 300)
    {
        log_error("[LOGIN5] HTTP status %ld from Login5 endpoint.\n", http_status);
        free(response.data);
        return -1;
    }

    if (response.data == NULL || response.size == 0)
    {
        log_error("[LOGIN5] Empty response body.\n");
        free(response.data);
        return -1;
    }

    Spotify__Login5__V3__LoginResponse* login_response =
        spotify__login5__v3__login_response__unpack(
            NULL,
            response.size,
            response.data
        );

    free(response.data);

    if (login_response == NULL)
    {
        log_error("[LOGIN5] Failed to unpack LoginResponse.\n");
        return -1;
    }

    if (
        login_response->response_case ==
        SPOTIFY__LOGIN5__V3__LOGIN_RESPONSE__RESPONSE_ERROR
    )
    {
        log_error(
            "[LOGIN5] Spotify returned Login5 error code %d.\n",
            login_response->error
        );

        spotify__login5__v3__login_response__free_unpacked(
            login_response,
            NULL
        );

        return -1;
    }

    if (
        login_response->response_case ==
        SPOTIFY__LOGIN5__V3__LOGIN_RESPONSE__RESPONSE_CHALLENGES
    )
    {
        log_error(
            "[LOGIN5] Spotify returned a Login5 challenge. Challenge solving is not implemented yet.\n"
        );

        spotify__login5__v3__login_response__free_unpacked(
            login_response,
            NULL
        );

        return -1;
    }

    if (
        login_response->response_case !=
        SPOTIFY__LOGIN5__V3__LOGIN_RESPONSE__RESPONSE_OK ||
        login_response->ok == NULL ||
        login_response->ok->access_token == NULL
    )
    {
        log_error(
            "[LOGIN5] Login5 response did not contain a usable access token. response_case=%d\n",
            login_response->response_case
        );

        spotify__login5__v3__login_response__free_unpacked(
            login_response,
            NULL
        );

        return -1;
    }

    if (ctx->access_token != NULL)
    {
        free(ctx->access_token);
        ctx->access_token = NULL;
    }

    ctx->access_token = login5_strdup(login_response->ok->access_token);
    ctx->expires_in = login_response->ok->access_token_expires_in;

    if (ctx->access_token == NULL)
    {
        log_error("[LOGIN5] Failed to copy access token.\n");

        spotify__login5__v3__login_response__free_unpacked(
            login_response,
            NULL
        );

        return -1;
    }

    log_info(
        "[LOGIN5] Received bearer token. username=%s expires_in=%d\n",
        login_response->ok->username != NULL ? login_response->ok->username : "",
        ctx->expires_in
    );

    spotify__login5__v3__login_response__free_unpacked(
        login_response,
        NULL
    );

    return 0;
}