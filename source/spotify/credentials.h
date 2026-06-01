#ifndef _spotify_credentials_H
#define _spotify_credentials_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char* username;
    uint8_t* auth_data;
    size_t auth_data_len;
} spotify_stored_credentials;

bool spotify_stored_credentials_file_exists(const char* path);
int spotify_stored_credentials_load(const char* path, spotify_stored_credentials* out);
void spotify_stored_credentials_free(spotify_stored_credentials* creds);

#endif