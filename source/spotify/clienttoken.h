#ifndef _spotify_clienttoken_H
#define _spotify_clienttoken_H

typedef struct clienttoken_ctx clienttoken_ctx;

clienttoken_ctx* clienttoken_init(const char* device_id);
void clienttoken_destroy(clienttoken_ctx* ctx);

int clienttoken_fetch(clienttoken_ctx* ctx);
const char* clienttoken_get_token(clienttoken_ctx* ctx);

#endif