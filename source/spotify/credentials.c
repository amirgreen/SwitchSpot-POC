#include "credentials.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "log.h"

#define STORED_SPOTIFY_AUTH_TYPE 1

static int base64_char_value(char c) // returns the value of a base64 character, or -1 if it's invalid, or -2 if it's padding, or -3 if it's whitespace
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    if (c == '=')
        return -2;
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
        return -3;

    return -1;
}

static int base64_decode(const char* input, uint8_t** out, size_t* out_len) // decodes a base64 string. returns 0 on success, -1 on failure. the output buffer is allocated by this function and must be freed by the caller. the output length is written to out_len.
{
    if (input == NULL || out == NULL || out_len == NULL)
        return -1;

    size_t input_len = strlen(input);
    size_t max_output_len = ((input_len + 3) / 4) * 3;
    uint8_t* decoded = malloc(max_output_len == 0 ? 1 : max_output_len);
    if (decoded == NULL)
        return -1;

    int quartet[4];
    int quartet_len = 0;
    bool saw_padding = false;
    size_t decoded_len = 0;

    for (size_t i = 0; i < input_len; i++)
    {
        int value = base64_char_value(input[i]);

        if (value == -3)
            continue;

        if (value == -1)
        {
            free(decoded);
            return -1;
        }

        if (saw_padding && value != -3)
        {
            free(decoded);
            return -1;
        }

        quartet[quartet_len++] = value;

        if (quartet_len == 4)
        {
            if (quartet[0] < 0 || quartet[1] < 0)
            {
                free(decoded);
                return -1;
            }

            decoded[decoded_len++] = (uint8_t)((quartet[0] << 2) | (quartet[1] >> 4));

            if (quartet[2] == -2)
            {
                if (quartet[3] != -2)
                {
                    free(decoded);
                    return -1;
                }
                saw_padding = true;
            }
            else
            {
                if (quartet[2] < 0)
                {
                    free(decoded);
                    return -1;
                }

                decoded[decoded_len++] = (uint8_t)(((quartet[1] & 0x0F) << 4) | (quartet[2] >> 2));

                if (quartet[3] == -2)
                {
                    saw_padding = true;
                }
                else
                {
                    if (quartet[3] < 0)
                    {
                        free(decoded);
                        return -1;
                    }

                    decoded[decoded_len++] = (uint8_t)(((quartet[2] & 0x03) << 6) | quartet[3]);
                }
            }

            quartet_len = 0;
        }
    }

    if (quartet_len != 0)
    {
        free(decoded);
        return -1;
    }

    *out = decoded;
    *out_len = decoded_len;
    return 0;
}

bool spotify_stored_credentials_file_exists(const char* path) // checks if the stored credentials file exists at the given path. returns true if it exists, false otherwise.
{
    if (path == NULL)
        return false;

    FILE* f = fopen(path, "rb");
    if (f == NULL)
        return false;

    fclose(f);
    return true;
}

int spotify_stored_credentials_load(const char* path, spotify_stored_credentials* out) // loads stored credentials from a file. returns 0 on success, -1 on failure.
{
    if (path == NULL || out == NULL)
        return -1;

    memset(out, 0, sizeof(*out)); // initialize output to all-zeroes in case of failure, so that the caller can safely call spotify_stored_credentials_free on it without worrying about uninitialized fields

    FILE* f = fopen(path, "rb");
    if (f == NULL)
    {
        log_error("[CREDS] Failed to open stored credentials file '%s'.\n", path);
        return -1;
    }

    if (fseek(f, 0, SEEK_END) != 0)
    {
        log_error("[CREDS] Failed to seek stored credentials file.\n");
        fclose(f);
        return -1;
    }

    long file_size = ftell(f);
    if (file_size < 0)
    {
        log_error("[CREDS] Failed to determine stored credentials file size.\n");
        fclose(f);
        return -1;
    }

    if (fseek(f, 0, SEEK_SET) != 0)
    {
        log_error("[CREDS] Failed to rewind stored credentials file.\n");
        fclose(f);
        return -1;
    }

    char* json_buf = malloc((size_t)file_size + 1);
    if (json_buf == NULL)
    {
        log_error("[CREDS] Failed to allocate memory for stored credentials JSON.\n");
        fclose(f);
        return -1;
    }

    size_t bytes_read = fread(json_buf, 1, (size_t)file_size, f);
    fclose(f);

    if (bytes_read != (size_t)file_size)
    {
        log_error("[CREDS] Failed to read full stored credentials file.\n");
        free(json_buf);
        return -1;
    }

    json_buf[file_size] = '\0';

    cJSON* root = cJSON_Parse(json_buf);
    free(json_buf);

    if (root == NULL)
    {
        log_error("[CREDS] Stored credentials file is not valid JSON.\n");
        return -1;
    }

    cJSON* username = cJSON_GetObjectItemCaseSensitive(root, "username");
    cJSON* auth_type = cJSON_GetObjectItemCaseSensitive(root, "auth_type");
    cJSON* auth_data = cJSON_GetObjectItemCaseSensitive(root, "auth_data");

    if (auth_data == NULL)
        auth_data = cJSON_GetObjectItemCaseSensitive(root, "encoded_auth_blob");

    if (!cJSON_IsString(username) || username->valuestring == NULL || strlen(username->valuestring) == 0)
    {
        log_error("[CREDS] Stored credentials JSON must contain a non-empty string 'username'.\n");
        cJSON_Delete(root);
        return -1;
    }

    if (!cJSON_IsNumber(auth_type) || auth_type->valueint != STORED_SPOTIFY_AUTH_TYPE)
    {
        log_error("[CREDS] Stored credentials JSON must contain auth_type = %d.\n", STORED_SPOTIFY_AUTH_TYPE);
        cJSON_Delete(root);
        return -1;
    }

    if (!cJSON_IsString(auth_data) || auth_data->valuestring == NULL || strlen(auth_data->valuestring) == 0)
    {
        log_error("[CREDS] Stored credentials JSON must contain a non-empty base64 string 'auth_data'.\n");
        cJSON_Delete(root);
        return -1;
    }

    out->username = malloc(strlen(username->valuestring) + 1);
    if (out->username == NULL)
    {
        log_error("[CREDS] Failed to allocate username buffer.\n");
        cJSON_Delete(root);
        return -1;
    }
    memcpy(out->username, username->valuestring, strlen(username->valuestring) + 1);

    if (base64_decode(auth_data->valuestring, &out->auth_data, &out->auth_data_len) < 0)
    {
        log_error("[CREDS] Failed to base64-decode auth_data.\n");
        spotify_stored_credentials_free(out);
        cJSON_Delete(root);
        return -1;
    }

    cJSON_Delete(root);

    log_info("[CREDS] Loaded stored credentials.\n");
    return 0;
}

void spotify_stored_credentials_free(spotify_stored_credentials* creds) // frees the memory used by stored credentials. the creds pointer itself is not freed, so that the caller can choose to reuse it if they want.
{
    if (creds == NULL)
        return;

    if (creds->username != NULL)
        free(creds->username);

    if (creds->auth_data != NULL)
        free(creds->auth_data);

    memset(creds, 0, sizeof(*creds));
}