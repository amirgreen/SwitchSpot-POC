#ifndef _spotify_login5_H
#define _spotify_login5_H

#include <stddef.h>
#include <stdint.h>

typedef struct login5_ctx login5_ctx;

login5_ctx* login5_init(const char* device_id);
void login5_destroy(login5_ctx* ctx);

int login5_fetch_stored_credential_token(
    login5_ctx* ctx,
    const char* client_token,
    const char* username,
    const uint8_t* auth_data,
    size_t auth_data_len
);

const char* login5_get_access_token(login5_ctx* ctx);
int login5_get_expires_in(login5_ctx* ctx);

#endif