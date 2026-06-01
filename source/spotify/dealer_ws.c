#include "dealer_ws.h"

#include <curl/curl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <zlib.h>

#include <switch.h>

#include "log.h"
#include "cJSON.h"
#include "connect_state.h"
#include "proto/connect.pb-c.h"

#define DEALER_HOST "dealer.spotify.com"
#define DEALER_PORT 443

#define DEALER_TLS_URL "https://dealer.spotify.com:443/"
#define DEALER_WS_KEY "dGhlIHNhbXBsZSBub25jZQ=="

#define DEALER_HANDSHAKE_RESPONSE_MAX 8192

#define DEALER_RECV_RETRY_COUNT 250
#define DEALER_RECV_RETRY_SLEEP_NS 20000000ULL /* 20 ms */

#define DEALER_MAX_FRAME_PAYLOAD (1024 * 1024)
#define DEALER_CONNECTION_FRAME_ATTEMPTS 50

#define DEALER_RUNTIME_READ_CHUNK 4096
#define DEALER_RUNTIME_MAX_FRAMES_PER_UPDATE 16
#define DEALER_RUNTIME_RECV_BUFFER_INITIAL 8192
#define DEALER_MAX_DECOMPRESSED_REQUEST (4 * 1024 * 1024)

/* Mirrors librespot's Dealer heartbeat cadence: ping every 30s,
 * require a pong within 3s. */
#define DEALER_PING_INTERVAL_NS 30000000000ULL
#define DEALER_PONG_TIMEOUT_NS 3000000000ULL

struct dealer_ws_ctx {
    char* access_token;
    char* connection_id;
    CURL* curl;
    int connected;

    /* Dealer websocket heartbeat state. */
    uint64_t next_ping_due_tick;
    uint64_t pong_deadline_tick;
    int awaiting_pong;

    /*
     * When the phone selects this device, Spotify sends a Dealer
     * player/command request with endpoint=transfer. We keep the reply key
     * and request metadata here so the application can first publish the
     * matching Connect State PUT, then ACK Dealer.
     */
    int has_pending_transfer;
    char* pending_transfer_reply_key;
    char* pending_transfer_sent_by_device_id;
    uint32_t pending_transfer_message_id;
    uint8_t* pending_transfer_data;
    size_t pending_transfer_data_len;

    /*
     * Remote resume commands should not be ACKed until the app publishes the
     * corresponding "now playing" Connect State update. This mirrors the
     * transfer ordering and keeps the controller UI in sync with the state we
     * advertise back to Spotify.
     */
    int has_pending_resume;
    char* pending_resume_reply_key;
    char* pending_resume_sent_by_device_id;
    uint32_t pending_resume_message_id;

    /*
     * Remote pause commands need the same ordering as resume: publish a
     * paused Connect State update first, then ACK Dealer.
     */
    int has_pending_pause;
    char* pending_pause_reply_key;
    char* pending_pause_sent_by_device_id;
    uint32_t pending_pause_message_id;

    /*
     * F11: Dealer volume updates are fire-and-forget messages, so there is no
     * Dealer ACK to send. We still retain the latest one so spotifymgr can
     * apply it and publish a delayed Connect State VOLUME_CHANGED update.
     */
    int has_pending_volume;
    int32_t pending_volume_value;
    uint32_t pending_volume_message_id;

    /*
     * F14: seek/options player commands should be ACKed only after the
     * corresponding Connect State update has been published, just like
     * transfer/resume/pause.
     */
    int has_pending_seek;
    char* pending_seek_reply_key;
    char* pending_seek_sent_by_device_id;
    uint32_t pending_seek_message_id;
    int64_t pending_seek_position_ms;

    int has_pending_player_options;
    char* pending_player_options_reply_key;
    char* pending_player_options_sent_by_device_id;
    uint32_t pending_player_options_message_id;
    int pending_player_options_has_shuffle;
    int pending_player_options_shuffle;
    int pending_player_options_has_repeat_context;
    int pending_player_options_repeat_context;
    int pending_player_options_has_repeat_track;
    int pending_player_options_repeat_track;

    /*
     * F15: skip_next/skip_prev are endpoint-only player commands. Defer ACK
     * until Connect State advances the cached context index and publishes the
     * updated player state.
     */
    int has_pending_skip;
    char* pending_skip_reply_key;
    char* pending_skip_sent_by_device_id;
    uint32_t pending_skip_message_id;
    int pending_skip_direction;
    int pending_skip_has_allow_seeking;
    int pending_skip_allow_seeking;

    /*
     * F21: Web Player uses endpoint=play with command.options.skip_to when the
     * user clicks a different song in the current context. Defer ACK until
     * Connect State moves to that explicit target and local audio is queued.
     */
    int has_pending_play_track;
    char* pending_play_track_reply_key;
    char* pending_play_track_sent_by_device_id;
    uint32_t pending_play_track_message_id;
    char* pending_play_track_uri;
    int pending_play_track_has_index;
    int pending_play_track_index;

    /*
     * F16: add_to_queue carries a command.track.uri JSON object. Defer ACK
     * until the Connect player state advertises the updated queue.
     */
    int has_pending_add_to_queue;
    char* pending_add_to_queue_reply_key;
    char* pending_add_to_queue_sent_by_device_id;
    uint32_t pending_add_to_queue_message_id;
    char* pending_add_to_queue_track_uri;

    /*
     * Runtime receive buffer used by dealer_ws_update().
     * Startup still uses the simpler blocking frame reader while waiting
     * for the initial Spotify-Connection-Id message.
     */
    uint8_t* runtime_rx_buf;
    size_t runtime_rx_len;
    size_t runtime_rx_cap;
};

typedef struct {
    int fin;
    uint8_t opcode;
    uint8_t* payload;
    size_t payload_len;
} dealer_ws_frame;

static char* dealer_ws_strdup(const char* source)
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

static int dealer_ws_base64_char_value(char c)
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

static int dealer_ws_base64_decode(
    const char* input,
    uint8_t** out,
    size_t* out_len
)
{
    if (input == NULL || out == NULL || out_len == NULL)
        return -1;

    *out = NULL;
    *out_len = 0;

    size_t input_len = strlen(input);
    size_t max_output_len = ((input_len + 3) / 4) * 3;
    uint8_t* decoded = malloc(max_output_len == 0 ? 1 : max_output_len);

    if (decoded == NULL)
        return -1;

    int quartet[4];
    int quartet_len = 0;
    int saw_padding = 0;
    size_t decoded_len = 0;

    for (size_t i = 0; i < input_len; i++)
    {
        int value = dealer_ws_base64_char_value(input[i]);

        if (value == -3)
            continue;

        if (value == -1)
        {
            free(decoded);
            return -1;
        }

        if (saw_padding)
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

            decoded[decoded_len++] =
                (uint8_t)((quartet[0] << 2) | (quartet[1] >> 4));

            if (quartet[2] == -2)
            {
                if (quartet[3] != -2)
                {
                    free(decoded);
                    return -1;
                }

                saw_padding = 1;
            }
            else
            {
                if (quartet[2] < 0)
                {
                    free(decoded);
                    return -1;
                }

                decoded[decoded_len++] =
                    (uint8_t)(((quartet[1] & 0x0F) << 4) | (quartet[2] >> 2));

                if (quartet[3] == -2)
                {
                    saw_padding = 1;
                }
                else
                {
                    if (quartet[3] < 0)
                    {
                        free(decoded);
                        return -1;
                    }

                    decoded[decoded_len++] =
                        (uint8_t)(((quartet[2] & 0x03) << 6) | quartet[3]);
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

static int dealer_ws_copy_bytes_as_text(
    const uint8_t* input,
    size_t input_len,
    char** out_text,
    size_t* out_len
)
{
    if (input == NULL || out_text == NULL)
        return -1;

    char* text = malloc(input_len + 1);

    if (text == NULL)
        return -1;

    if (input_len > 0)
        memcpy(text, input, input_len);

    text[input_len] = '\0';

    *out_text = text;

    if (out_len != NULL)
        *out_len = input_len;

    return 0;
}

static int dealer_ws_gzip_decode(
    const uint8_t* input,
    size_t input_len,
    char** out_text,
    size_t* out_len
)
{
    if (input == NULL || out_text == NULL)
        return -1;

    *out_text = NULL;

    if (out_len != NULL)
        *out_len = 0;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));

    stream.next_in = (Bytef*)input;
    stream.avail_in = (uInt)input_len;

    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
    {
        log_error("[DEALER WS] gzip inflateInit2 failed.\n");
        return -1;
    }

    size_t capacity = input_len > 0 ? input_len * 4 : 4096;

    if (capacity < 4096)
        capacity = 4096;

    if (capacity > DEALER_MAX_DECOMPRESSED_REQUEST)
        capacity = DEALER_MAX_DECOMPRESSED_REQUEST;

    char* output = malloc(capacity + 1);

    if (output == NULL)
    {
        inflateEnd(&stream);
        return -1;
    }

    size_t produced_total = 0;
    int inflate_result = Z_OK;

    while (inflate_result == Z_OK)
    {
        if (produced_total >= capacity)
        {
            if (capacity >= DEALER_MAX_DECOMPRESSED_REQUEST)
            {
                log_error("[DEALER WS] Refusing oversized decompressed Dealer request.\n");
                free(output);
                inflateEnd(&stream);
                return -1;
            }

            size_t new_capacity = capacity * 2;

            if (new_capacity > DEALER_MAX_DECOMPRESSED_REQUEST)
                new_capacity = DEALER_MAX_DECOMPRESSED_REQUEST;

            char* grown = realloc(output, new_capacity + 1);

            if (grown == NULL)
            {
                free(output);
                inflateEnd(&stream);
                return -1;
            }

            output = grown;
            capacity = new_capacity;
        }

        stream.next_out = (Bytef*)(output + produced_total);
        stream.avail_out = (uInt)(capacity - produced_total);

        inflate_result = inflate(&stream, Z_NO_FLUSH);

        size_t produced_now =
            (capacity - produced_total) - (size_t)stream.avail_out;

        produced_total += produced_now;
    }

    if (inflate_result != Z_STREAM_END)
    {
        log_error("[DEALER WS] gzip inflate failed with zlib status %d.\n", inflate_result);
        free(output);
        inflateEnd(&stream);
        return -1;
    }

    inflateEnd(&stream);

    output[produced_total] = '\0';

    *out_text = output;

    if (out_len != NULL)
        *out_len = produced_total;

    return 0;
}

dealer_ws_ctx* dealer_ws_init(const char* access_token)
{
    if (access_token == NULL || access_token[0] == '\0')
    {
        log_error("[DEALER WS] Missing Login5 access token.\n");
        return NULL;
    }

    dealer_ws_ctx* ctx = calloc(1, sizeof(dealer_ws_ctx));

    if (ctx == NULL)
    {
        log_error("[DEALER WS] Failed to allocate Dealer context.\n");
        return NULL;
    }

    ctx->access_token = dealer_ws_strdup(access_token);

    if (ctx->access_token == NULL)
    {
        log_error("[DEALER WS] Failed to copy access token.\n");
        dealer_ws_destroy(ctx);
        return NULL;
    }

    ctx->connection_id = NULL;
    ctx->curl = NULL;
    ctx->connected = 0;
    ctx->next_ping_due_tick = 0;
    ctx->pong_deadline_tick = 0;
    ctx->awaiting_pong = 0;
    ctx->runtime_rx_buf = NULL;
    ctx->runtime_rx_len = 0;
    ctx->runtime_rx_cap = 0;

    log_info("[DEALER WS] Initialized Dealer WebSocket context.\n");

    return ctx;
}

static int dealer_ws_send_all(CURL* curl, const uint8_t* data, size_t len)
{
    size_t total_sent = 0;

    while (total_sent < len)
    {
        size_t sent_now = 0;

        CURLcode res = curl_easy_send(
            curl,
            data + total_sent,
            len - total_sent,
            &sent_now
        );

        if (res == CURLE_AGAIN)
        {
            svcSleepThread(DEALER_RECV_RETRY_SLEEP_NS);
            continue;
        }

        if (res != CURLE_OK)
        {
            log_error(
                "[DEALER WS] curl_easy_send failed: %s\n",
                curl_easy_strerror(res)
            );
            return -1;
        }

        if (sent_now == 0)
        {
            log_error("[DEALER WS] curl_easy_send sent 0 bytes unexpectedly.\n");
            return -1;
        }

        total_sent += sent_now;
    }

    return 0;
}

static int dealer_ws_runtime_buffer_reserve(
    dealer_ws_ctx* ctx,
    size_t additional_bytes
)
{
    if (ctx == NULL)
        return -1;

    if (additional_bytes > DEALER_MAX_FRAME_PAYLOAD)
    {
        log_error("[DEALER WS] Runtime receive request is unexpectedly large.\n");
        return -1;
    }

    if (ctx->runtime_rx_len + additional_bytes <= ctx->runtime_rx_cap)
        return 0;

    size_t required = ctx->runtime_rx_len + additional_bytes;
    size_t new_capacity =
        ctx->runtime_rx_cap > 0
            ? ctx->runtime_rx_cap
            : DEALER_RUNTIME_RECV_BUFFER_INITIAL;

    while (new_capacity < required)
    {
        if (new_capacity >= DEALER_MAX_FRAME_PAYLOAD + 32)
        {
            log_error("[DEALER WS] Runtime receive buffer exceeded safety limit.\n");
            return -1;
        }

        new_capacity *= 2;
    }

    uint8_t* grown = realloc(ctx->runtime_rx_buf, new_capacity);

    if (grown == NULL)
    {
        log_error("[DEALER WS] Failed to grow runtime receive buffer.\n");
        return -1;
    }

    ctx->runtime_rx_buf = grown;
    ctx->runtime_rx_cap = new_capacity;
    return 0;
}

static void dealer_ws_runtime_buffer_consume(
    dealer_ws_ctx* ctx,
    size_t consumed
)
{
    if (ctx == NULL || consumed == 0)
        return;

    if (consumed >= ctx->runtime_rx_len)
    {
        ctx->runtime_rx_len = 0;
        return;
    }

    memmove(
        ctx->runtime_rx_buf,
        ctx->runtime_rx_buf + consumed,
        ctx->runtime_rx_len - consumed
    );

    ctx->runtime_rx_len -= consumed;
}

static int dealer_ws_runtime_read_available(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || ctx->curl == NULL || !ctx->connected)
        return -1;

    for (;;)
    {
        uint8_t chunk[DEALER_RUNTIME_READ_CHUNK];
        size_t received_now = 0;

        CURLcode res = curl_easy_recv(
            ctx->curl,
            chunk,
            sizeof(chunk),
            &received_now
        );

        if (res == CURLE_AGAIN)
            return 0;

        if (res != CURLE_OK)
        {
            log_error(
                "[DEALER WS] Runtime curl_easy_recv failed: %s\n",
                curl_easy_strerror(res)
            );
            return -1;
        }

        if (received_now == 0)
            return 0;

        if (dealer_ws_runtime_buffer_reserve(ctx, received_now) != 0)
            return -1;

        memcpy(
            ctx->runtime_rx_buf + ctx->runtime_rx_len,
            chunk,
            received_now
        );

        ctx->runtime_rx_len += received_now;

        /*
         * If libcurl gave us less than our scratch buffer, drain no further
         * this pass. This keeps spotifymgr_update() responsive.
         */
        if (received_now < sizeof(chunk))
            return 0;
    }
}

static int dealer_ws_runtime_try_parse_frame(
    dealer_ws_ctx* ctx,
    dealer_ws_frame* out_frame
)
{
    if (ctx == NULL || out_frame == NULL)
        return -1;

    memset(out_frame, 0, sizeof(*out_frame));

    if (ctx->runtime_rx_len < 2)
        return 0;

    const uint8_t* buf = ctx->runtime_rx_buf;
    size_t offset = 0;

    uint8_t first = buf[offset++];
    uint8_t second = buf[offset++];

    int fin = (first & 0x80) != 0;
    uint8_t opcode = first & 0x0F;
    int masked = (second & 0x80) != 0;
    uint64_t payload_len = second & 0x7F;

    if (payload_len == 126)
    {
        if (ctx->runtime_rx_len < offset + 2)
            return 0;

        payload_len =
            ((uint64_t)buf[offset] << 8) |
            ((uint64_t)buf[offset + 1]);

        offset += 2;
    }
    else if (payload_len == 127)
    {
        if (ctx->runtime_rx_len < offset + 8)
            return 0;

        payload_len =
            ((uint64_t)buf[offset] << 56) |
            ((uint64_t)buf[offset + 1] << 48) |
            ((uint64_t)buf[offset + 2] << 40) |
            ((uint64_t)buf[offset + 3] << 32) |
            ((uint64_t)buf[offset + 4] << 24) |
            ((uint64_t)buf[offset + 5] << 16) |
            ((uint64_t)buf[offset + 6] << 8) |
            ((uint64_t)buf[offset + 7]);

        offset += 8;
    }

    if (payload_len > DEALER_MAX_FRAME_PAYLOAD)
    {
        log_error(
            "[DEALER WS] Refusing oversized runtime WebSocket frame: %llu bytes.\n",
            (unsigned long long)payload_len
        );
        return -1;
    }

    uint8_t masking_key[4] = { 0, 0, 0, 0 };

    if (masked)
    {
        if (ctx->runtime_rx_len < offset + sizeof(masking_key))
            return 0;

        memcpy(masking_key, buf + offset, sizeof(masking_key));
        offset += sizeof(masking_key);
    }

    if (ctx->runtime_rx_len < offset + (size_t)payload_len)
        return 0;

    out_frame->fin = fin;
    out_frame->opcode = opcode;
    out_frame->payload_len = (size_t)payload_len;
    out_frame->payload = malloc(out_frame->payload_len + 1);

    if (out_frame->payload == NULL)
    {
        log_error("[DEALER WS] Failed to allocate runtime frame payload.\n");
        return -1;
    }

    if (out_frame->payload_len > 0)
    {
        memcpy(
            out_frame->payload,
            buf + offset,
            out_frame->payload_len
        );
    }

    if (masked)
    {
        for (size_t i = 0; i < out_frame->payload_len; i++)
        {
            out_frame->payload[i] ^= masking_key[i % 4];
        }
    }

    out_frame->payload[out_frame->payload_len] = '\0';

    dealer_ws_runtime_buffer_consume(
        ctx,
        offset + out_frame->payload_len
    );

    return 1;
}

static void dealer_ws_make_mask(uint8_t mask[4])
{
    uint32_t tick = (uint32_t)armGetSystemTick();

    mask[0] = (uint8_t)((tick >> 24) & 0xFF);
    mask[1] = (uint8_t)((tick >> 16) & 0xFF);
    mask[2] = (uint8_t)((tick >> 8) & 0xFF);
    mask[3] = (uint8_t)(tick & 0xFF);
}

static int dealer_ws_send_masked_frame(
    dealer_ws_ctx* ctx,
    uint8_t opcode,
    const uint8_t* payload,
    size_t payload_len
)
{
    if (ctx == NULL || ctx->curl == NULL)
        return -1;

    size_t header_len = 2;

    if (payload_len <= 125)
        header_len = 2;
    else if (payload_len <= 0xFFFF)
        header_len = 4;
    else
        header_len = 10;

    size_t frame_len = header_len + 4 + payload_len;
    uint8_t* frame = malloc(frame_len);

    if (frame == NULL)
    {
        log_error("[DEALER WS] Failed to allocate outgoing WebSocket frame.\n");
        return -1;
    }

    size_t offset = 0;
    frame[offset++] = 0x80 | (opcode & 0x0F);

    if (payload_len <= 125)
    {
        frame[offset++] = 0x80 | (uint8_t)payload_len;
    }
    else if (payload_len <= 0xFFFF)
    {
        frame[offset++] = 0x80 | 126;
        frame[offset++] = (uint8_t)((payload_len >> 8) & 0xFF);
        frame[offset++] = (uint8_t)(payload_len & 0xFF);
    }
    else
    {
        frame[offset++] = 0x80 | 127;

        uint64_t len64 = (uint64_t)payload_len;

        frame[offset++] = (uint8_t)((len64 >> 56) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 48) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 40) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 32) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 24) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 16) & 0xFF);
        frame[offset++] = (uint8_t)((len64 >> 8) & 0xFF);
        frame[offset++] = (uint8_t)(len64 & 0xFF);
    }

    uint8_t mask[4];
    dealer_ws_make_mask(mask);

    memcpy(frame + offset, mask, sizeof(mask));
    offset += sizeof(mask);

    for (size_t i = 0; i < payload_len; i++)
    {
        frame[offset + i] = payload[i] ^ mask[i % 4];
    }

    int result = dealer_ws_send_all(ctx->curl, frame, frame_len);

    free(frame);
    return result;
}

static int dealer_ws_send_text_frame(
    dealer_ws_ctx* ctx,
    const char* text
)
{
    if (text == NULL)
        return -1;

    return dealer_ws_send_masked_frame(
        ctx,
        0x1,
        (const uint8_t*)text,
        strlen(text)
    );
}

static uint64_t dealer_ws_now_tick(void)
{
    return armGetSystemTick();
}

static int dealer_ws_tick_reached(uint64_t now, uint64_t deadline)
{
    return deadline != 0 && now >= deadline;
}

static void dealer_ws_schedule_next_ping(dealer_ws_ctx* ctx, uint64_t now)
{
    if (ctx == NULL)
        return;

    ctx->next_ping_due_tick = now + armNsToTicks(DEALER_PING_INTERVAL_NS);
}

static void dealer_ws_mark_pong_received(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->awaiting_pong)
    {
        log_info("[DEALER WS] Received Dealer heartbeat pong.\n");
    }
    else
    {
        log_info("[DEALER WS] Received unsolicited WebSocket pong.\n");
    }

    ctx->awaiting_pong = 0;
    ctx->pong_deadline_tick = 0;
}

static int dealer_ws_send_ping(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || ctx->curl == NULL || !ctx->connected)
        return -1;

    if (dealer_ws_send_masked_frame(ctx, 0x9, NULL, 0) != 0)
    {
        log_error("[DEALER WS] Failed to send Dealer heartbeat ping.\n");
        return -1;
    }

    uint64_t now = dealer_ws_now_tick();
    ctx->awaiting_pong = 1;
    ctx->pong_deadline_tick = now + armNsToTicks(DEALER_PONG_TIMEOUT_NS);
    dealer_ws_schedule_next_ping(ctx, now);

    log_info("[DEALER WS] Sent Dealer heartbeat ping.\n");
    return 0;
}

static int dealer_ws_update_heartbeat(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->connected || ctx->curl == NULL)
        return 0;

    uint64_t now = dealer_ws_now_tick();

    if (ctx->awaiting_pong)
    {
        if (dealer_ws_tick_reached(now, ctx->pong_deadline_tick))
        {
            log_warn("[DEALER WS] Dealer heartbeat pong timed out after 3 seconds.\n");
            ctx->connected = 0;
            return -1;
        }

        return 0;
    }

    if (
        ctx->next_ping_due_tick == 0 ||
        dealer_ws_tick_reached(now, ctx->next_ping_due_tick)
    )
    {
        return dealer_ws_send_ping(ctx);
    }

    return 0;
}

static int dealer_ws_recv_exact(CURL* curl, uint8_t* out, size_t len)
{
    size_t total_received = 0;

    for (int attempt = 0; attempt < DEALER_RECV_RETRY_COUNT; attempt++)
    {
        if (total_received >= len)
            return 0;

        size_t received_now = 0;

        CURLcode res = curl_easy_recv(
            curl,
            out + total_received,
            len - total_received,
            &received_now
        );

        if (res == CURLE_AGAIN)
        {
            svcSleepThread(DEALER_RECV_RETRY_SLEEP_NS);
            continue;
        }

        if (res != CURLE_OK)
        {
            log_error(
                "[DEALER WS] curl_easy_recv failed: %s\n",
                curl_easy_strerror(res)
            );
            return -1;
        }

        if (received_now == 0)
        {
            svcSleepThread(DEALER_RECV_RETRY_SLEEP_NS);
            continue;
        }

        total_received += received_now;
    }

    log_error("[DEALER WS] Timed out waiting for %zu bytes.\n", len);
    return -1;
}

static int dealer_ws_receive_handshake_response(
    CURL* curl,
    char* out_response,
    size_t out_capacity,
    size_t* out_len
)
{
    size_t total_received = 0;

    if (out_len != NULL)
        *out_len = 0;

    memset(out_response, 0, out_capacity);

    for (int attempt = 0; attempt < DEALER_RECV_RETRY_COUNT; attempt++)
    {
        if (total_received + 1 >= out_capacity)
        {
            log_error("[DEALER WS] Handshake response exceeded buffer size.\n");
            return -1;
        }

        size_t received_now = 0;

        CURLcode res = curl_easy_recv(
            curl,
            out_response + total_received,
            out_capacity - total_received - 1,
            &received_now
        );

        if (res == CURLE_AGAIN)
        {
            svcSleepThread(DEALER_RECV_RETRY_SLEEP_NS);
            continue;
        }

        if (res != CURLE_OK)
        {
            log_error(
                "[DEALER WS] curl_easy_recv failed: %s\n",
                curl_easy_strerror(res)
            );
            return -1;
        }

        if (received_now == 0)
        {
            svcSleepThread(DEALER_RECV_RETRY_SLEEP_NS);
            continue;
        }

        total_received += received_now;
        out_response[total_received] = '\0';

        if (strstr(out_response, "\r\n\r\n") != NULL)
        {
            if (out_len != NULL)
                *out_len = total_received;

            return 0;
        }
    }

    log_error("[DEALER WS] Timed out waiting for WebSocket handshake response.\n");
    return -1;
}

static void dealer_ws_log_status_line(const char* response)
{
    if (response == NULL)
        return;

    const char* line_end = strstr(response, "\r\n");

    if (line_end == NULL)
    {
        log_info("[DEALER WS] Handshake response: %s\n", response);
        return;
    }

    size_t len = (size_t)(line_end - response);

    if (len > 255)
        len = 255;

    char status_line[256];
    memcpy(status_line, response, len);
    status_line[len] = '\0';

    log_info("[DEALER WS] Handshake status line: %s\n", status_line);
}

int dealer_ws_connect(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || ctx->access_token == NULL)
    {
        log_error("[DEALER WS] Invalid Dealer context.\n");
        return -1;
    }

    if (ctx->curl != NULL)
    {
        curl_easy_cleanup(ctx->curl);
        ctx->curl = NULL;
    }

    ctx->runtime_rx_len = 0;

    ctx->curl = curl_easy_init();

    if (ctx->curl == NULL)
    {
        log_error("[DEALER WS] curl_easy_init failed.\n");
        return -1;
    }

    curl_easy_setopt(ctx->curl, CURLOPT_URL, DEALER_TLS_URL);
    curl_easy_setopt(ctx->curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(ctx->curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(ctx->curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(ctx->curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(ctx->curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[DEALER WS] Opening TLS connection to %s:%d...\n", DEALER_HOST, DEALER_PORT);

    CURLcode connect_res = curl_easy_perform(ctx->curl);

    if (connect_res != CURLE_OK)
    {
        log_error(
            "[DEALER WS] TLS connect failed: %s\n",
            curl_easy_strerror(connect_res)
        );
        return -1;
    }

    log_info("[DEALER WS] TLS connection established. Sending WebSocket upgrade request...\n");

    size_t request_len = snprintf(
        NULL,
        0,
        "GET /?access_token=%s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: Spotify/124200290 Linux/0 (SwitchSpot)\r\n"
        "\r\n",
        ctx->access_token,
        DEALER_HOST,
        DEALER_PORT,
        DEALER_WS_KEY
    );

    char* request = malloc(request_len + 1);

    if (request == NULL)
    {
        log_error("[DEALER WS] Failed to allocate handshake request.\n");
        return -1;
    }

    snprintf(
        request,
        request_len + 1,
        "GET /?access_token=%s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: Spotify/124200290 Linux/0 (SwitchSpot)\r\n"
        "\r\n",
        ctx->access_token,
        DEALER_HOST,
        DEALER_PORT,
        DEALER_WS_KEY
    );

    if (
        dealer_ws_send_all(
            ctx->curl,
            (const uint8_t*)request,
            request_len
        ) != 0
    )
    {
        free(request);
        return -1;
    }

    free(request);

    char response[DEALER_HANDSHAKE_RESPONSE_MAX];
    size_t response_len = 0;

    if (
        dealer_ws_receive_handshake_response(
            ctx->curl,
            response,
            sizeof(response),
            &response_len
        ) != 0
    )
    {
        return -1;
    }

    dealer_ws_log_status_line(response);

    if (strstr(response, " 101 ") == NULL)
    {
        log_error("[DEALER WS] Spotify did not accept the WebSocket upgrade.\n");
        return -1;
    }

    ctx->connected = 1;
    ctx->next_ping_due_tick = 0;
    ctx->pong_deadline_tick = 0;
    ctx->awaiting_pong = 0;

    log_info(
        "[DEALER WS] WebSocket handshake succeeded. Response length=%zu bytes.\n",
        response_len
    );

    /* Librespot starts Dealer liveness checks immediately after opening the
     * websocket. Match that behavior so idle Dealer sessions remain healthy. */
    if (dealer_ws_send_ping(ctx) != 0)
        return -1;

    return 0;
}

static void dealer_ws_frame_destroy(dealer_ws_frame* frame)
{
    if (frame == NULL)
        return;

    if (frame->payload != NULL)
    {
        free(frame->payload);
        frame->payload = NULL;
    }

    frame->payload_len = 0;
}

static int dealer_ws_read_frame(dealer_ws_ctx* ctx, dealer_ws_frame* out_frame)
{
    if (
        ctx == NULL ||
        ctx->curl == NULL ||
        out_frame == NULL ||
        !ctx->connected
    )
    {
        log_error("[DEALER WS] Cannot read frame from invalid/disconnected context.\n");
        return -1;
    }

    memset(out_frame, 0, sizeof(dealer_ws_frame));

    uint8_t header[2];

    if (dealer_ws_recv_exact(ctx->curl, header, sizeof(header)) != 0)
        return -1;

    out_frame->fin = (header[0] & 0x80) != 0;
    out_frame->opcode = header[0] & 0x0F;

    int masked = (header[1] & 0x80) != 0;
    uint64_t payload_len = header[1] & 0x7F;

    if (payload_len == 126)
    {
        uint8_t ext[2];

        if (dealer_ws_recv_exact(ctx->curl, ext, sizeof(ext)) != 0)
            return -1;

        payload_len =
            ((uint64_t)ext[0] << 8) |
            ((uint64_t)ext[1]);
    }
    else if (payload_len == 127)
    {
        uint8_t ext[8];

        if (dealer_ws_recv_exact(ctx->curl, ext, sizeof(ext)) != 0)
            return -1;

        payload_len =
            ((uint64_t)ext[0] << 56) |
            ((uint64_t)ext[1] << 48) |
            ((uint64_t)ext[2] << 40) |
            ((uint64_t)ext[3] << 32) |
            ((uint64_t)ext[4] << 24) |
            ((uint64_t)ext[5] << 16) |
            ((uint64_t)ext[6] << 8) |
            ((uint64_t)ext[7]);
    }

    if (payload_len > DEALER_MAX_FRAME_PAYLOAD)
    {
        log_error("[DEALER WS] Refusing oversized WebSocket frame: %llu bytes.\n", (unsigned long long)payload_len);
        return -1;
    }

    uint8_t masking_key[4] = { 0, 0, 0, 0 };

    if (masked)
    {
        if (dealer_ws_recv_exact(ctx->curl, masking_key, sizeof(masking_key)) != 0)
            return -1;
    }

    out_frame->payload_len = (size_t)payload_len;
    out_frame->payload = malloc(out_frame->payload_len + 1);

    if (out_frame->payload == NULL)
    {
        log_error("[DEALER WS] Failed to allocate WebSocket frame payload.\n");
        return -1;
    }

    if (out_frame->payload_len > 0)
    {
        if (
            dealer_ws_recv_exact(
                ctx->curl,
                out_frame->payload,
                out_frame->payload_len
            ) != 0
        )
        {
            dealer_ws_frame_destroy(out_frame);
            return -1;
        }
    }

    if (masked)
    {
        for (size_t i = 0; i < out_frame->payload_len; i++)
        {
            out_frame->payload[i] ^= masking_key[i % 4];
        }
    }

    out_frame->payload[out_frame->payload_len] = '\0';

    return 0;
}

static int dealer_ws_send_pong(
    dealer_ws_ctx* ctx,
    const uint8_t* payload,
    size_t payload_len
)
{
    if (payload_len > 125)
    {
        log_error("[DEALER WS] Ping payload too large for pong echo.\n");
        return -1;
    }

    int result = dealer_ws_send_masked_frame(
        ctx,
        0xA,
        payload,
        payload_len
    );

    if (result == 0)
        log_info("[DEALER WS] Replied to WebSocket ping with pong.\n");

    return result;
}

static int dealer_ws_extract_connection_id_from_json(
    dealer_ws_ctx* ctx,
    const char* json_text
)
{
    if (ctx == NULL || json_text == NULL)
        return -1;

    cJSON* root = cJSON_Parse(json_text);

    if (root == NULL)
    {
        log_error("[DEALER WS] Failed to parse Dealer JSON message.\n");
        return -1;
    }

    cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON* uri = cJSON_GetObjectItemCaseSensitive(root, "uri");
    cJSON* headers = cJSON_GetObjectItemCaseSensitive(root, "headers");

    if (
        !cJSON_IsString(type) ||
        strcmp(type->valuestring, "message") != 0 ||
        !cJSON_IsString(uri) ||
        !cJSON_IsObject(headers)
    )
    {
        cJSON_Delete(root);
        return 0;
    }

    const char* connection_uri_prefix = "hm://pusher/v1/connections/";

    if (strncmp(uri->valuestring, connection_uri_prefix, strlen(connection_uri_prefix)) != 0)
    {
        log_info("[DEALER WS] Ignoring Dealer message uri=%s\n", uri->valuestring);
        cJSON_Delete(root);
        return 0;
    }

    cJSON* connection_id =
        cJSON_GetObjectItemCaseSensitive(headers, "Spotify-Connection-Id");

    if (!cJSON_IsString(connection_id))
    {
        log_error("[DEALER WS] Connection update message had no Spotify-Connection-Id header.\n");
        cJSON_Delete(root);
        return -1;
    }

    if (ctx->connection_id != NULL)
    {
        free(ctx->connection_id);
        ctx->connection_id = NULL;
    }

    ctx->connection_id = dealer_ws_strdup(connection_id->valuestring);

    if (ctx->connection_id == NULL)
    {
        log_error("[DEALER WS] Failed to copy Spotify Connection ID.\n");
        cJSON_Delete(root);
        return -1;
    }

    size_t id_len = strlen(ctx->connection_id);

    log_info(
        "[DEALER WS] Received Spotify Connection ID. prefix=%.12s..., length=%zu\n",
        ctx->connection_id,
        id_len
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_decode_request_payload_json(
    cJSON* root,
    char** out_json,
    size_t* out_len
)
{
    if (root == NULL || out_json == NULL)
        return -1;

    *out_json = NULL;

    if (out_len != NULL)
        *out_len = 0;

    cJSON* payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    cJSON* compressed =
        cJSON_IsObject(payload)
            ? cJSON_GetObjectItemCaseSensitive(payload, "compressed")
            : NULL;

    if (!cJSON_IsString(compressed) || compressed->valuestring == NULL)
        return -1;

    uint8_t* encoded_payload = NULL;
    size_t encoded_payload_len = 0;

    if (
        dealer_ws_base64_decode(
            compressed->valuestring,
            &encoded_payload,
            &encoded_payload_len
        ) != 0
    )
    {
        log_error("[DEALER WS] Failed to base64-decode Dealer request payload.\n");
        return -1;
    }

    cJSON* headers = cJSON_GetObjectItemCaseSensitive(root, "headers");
    cJSON* transfer_encoding =
        cJSON_IsObject(headers)
            ? cJSON_GetObjectItemCaseSensitive(headers, "Transfer-Encoding")
            : NULL;

    int result = -1;

    if (
        cJSON_IsString(transfer_encoding) &&
        transfer_encoding->valuestring != NULL &&
        strcmp(transfer_encoding->valuestring, "gzip") == 0
    )
    {
        result = dealer_ws_gzip_decode(
            encoded_payload,
            encoded_payload_len,
            out_json,
            out_len
        );
    }
    else
    {
        result = dealer_ws_copy_bytes_as_text(
            encoded_payload,
            encoded_payload_len,
            out_json,
            out_len
        );
    }

    free(encoded_payload);
    return result;
}

static int dealer_ws_gzip_decode_bytes(
    const uint8_t* input,
    size_t input_len,
    uint8_t** out_bytes,
    size_t* out_len
)
{
    if (input == NULL || out_bytes == NULL || out_len == NULL)
        return -1;

    *out_bytes = NULL;
    *out_len = 0;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));

    stream.next_in = (Bytef*)input;
    stream.avail_in = (uInt)input_len;

    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
    {
        log_error("[DEALER WS] gzip inflateInit2 failed for binary payload.\n");
        return -1;
    }

    size_t capacity = input_len > 0 ? input_len * 4 : 4096;

    if (capacity < 4096)
        capacity = 4096;

    if (capacity > DEALER_MAX_DECOMPRESSED_REQUEST)
        capacity = DEALER_MAX_DECOMPRESSED_REQUEST;

    uint8_t* output = malloc(capacity == 0 ? 1 : capacity);

    if (output == NULL)
    {
        inflateEnd(&stream);
        return -1;
    }

    size_t produced_total = 0;
    int inflate_result = Z_OK;

    while (inflate_result == Z_OK)
    {
        if (produced_total >= capacity)
        {
            if (capacity >= DEALER_MAX_DECOMPRESSED_REQUEST)
            {
                log_error("[DEALER WS] Refusing oversized decompressed Dealer binary payload.\n");
                free(output);
                inflateEnd(&stream);
                return -1;
            }

            size_t new_capacity = capacity * 2;

            if (new_capacity > DEALER_MAX_DECOMPRESSED_REQUEST)
                new_capacity = DEALER_MAX_DECOMPRESSED_REQUEST;

            uint8_t* grown = realloc(output, new_capacity == 0 ? 1 : new_capacity);

            if (grown == NULL)
            {
                free(output);
                inflateEnd(&stream);
                return -1;
            }

            output = grown;
            capacity = new_capacity;
        }

        stream.next_out = (Bytef*)(output + produced_total);
        stream.avail_out = (uInt)(capacity - produced_total);

        inflate_result = inflate(&stream, Z_NO_FLUSH);

        size_t produced_now =
            (capacity - produced_total) - (size_t)stream.avail_out;

        produced_total += produced_now;
    }

    if (inflate_result != Z_STREAM_END)
    {
        log_error(
            "[DEALER WS] gzip inflate failed for binary payload with zlib status %d.\n",
            inflate_result
        );
        free(output);
        inflateEnd(&stream);
        return -1;
    }

    inflateEnd(&stream);

    *out_bytes = output;
    *out_len = produced_total;
    return 0;
}

static int dealer_ws_decode_message_payload_bytes(
    cJSON* root,
    uint8_t** out_bytes,
    size_t* out_len
)
{
    if (root == NULL || out_bytes == NULL || out_len == NULL)
        return -1;

    *out_bytes = NULL;
    *out_len = 0;

    /*
     * Dealer "message" frames do not use the same envelope as Dealer
     * "request" frames. Requests carry payload.compressed, while messages
     * carry payloads[0], matching librespot's Dealer protocol parser.
     */
    cJSON* payloads = cJSON_GetObjectItemCaseSensitive(root, "payloads");

    if (!cJSON_IsArray(payloads))
        return -1;

    int payload_count = cJSON_GetArraySize(payloads);

    if (payload_count != 1)
    {
        log_warn(
            "[DEALER WS] Dealer message had %d payload entries; expected exactly 1.\n",
            payload_count
        );
        return -1;
    }

    cJSON* payload_value = cJSON_GetArrayItem(payloads, 0);
    uint8_t* encoded_payload = NULL;
    size_t encoded_payload_len = 0;

    if (cJSON_IsString(payload_value) && payload_value->valuestring != NULL)
    {
        if (
            dealer_ws_base64_decode(
                payload_value->valuestring,
                &encoded_payload,
                &encoded_payload_len
            ) != 0
        )
        {
            log_error("[DEALER WS] Failed to base64-decode Dealer message payload.\n");
            return -1;
        }
    }
    else if (cJSON_IsArray(payload_value))
    {
        int byte_count = cJSON_GetArraySize(payload_value);

        encoded_payload = malloc(byte_count == 0 ? 1 : (size_t)byte_count);

        if (encoded_payload == NULL)
            return -1;

        for (int i = 0; i < byte_count; i++)
        {
            cJSON* byte_value = cJSON_GetArrayItem(payload_value, i);

            if (
                !cJSON_IsNumber(byte_value) ||
                byte_value->valuedouble < 0.0 ||
                byte_value->valuedouble > 255.0 ||
                byte_value->valuedouble != (double)(uint8_t)byte_value->valuedouble
            )
            {
                log_warn(
                    "[DEALER WS] Dealer message byte-array payload contained a non-byte value at index=%d.\n",
                    i
                );
                free(encoded_payload);
                return -1;
            }

            encoded_payload[i] = (uint8_t)byte_value->valuedouble;
        }

        encoded_payload_len = (size_t)byte_count;
    }
    else
    {
        log_warn("[DEALER WS] Dealer message payload had unsupported JSON shape.\n");
        return -1;
    }

    cJSON* headers = cJSON_GetObjectItemCaseSensitive(root, "headers");
    cJSON* transfer_encoding =
        cJSON_IsObject(headers)
            ? cJSON_GetObjectItemCaseSensitive(headers, "Transfer-Encoding")
            : NULL;

    int result = -1;

    if (
        cJSON_IsString(transfer_encoding) &&
        transfer_encoding->valuestring != NULL &&
        strcmp(transfer_encoding->valuestring, "gzip") == 0
    )
    {
        result = dealer_ws_gzip_decode_bytes(
            encoded_payload,
            encoded_payload_len,
            out_bytes,
            out_len
        );
    }
    else
    {
        uint8_t* copy = malloc(encoded_payload_len == 0 ? 1 : encoded_payload_len);

        if (copy != NULL)
        {
            if (encoded_payload_len > 0)
                memcpy(copy, encoded_payload, encoded_payload_len);

            *out_bytes = copy;
            *out_len = encoded_payload_len;
            result = 0;
        }
    }

    free(encoded_payload);
    return result;
}


static void dealer_ws_log_transfer_state_wire_summary(
    const char* source_label,
    const uint8_t* data,
    size_t data_len
);

static void dealer_ws_log_cluster_device_summary(
    const Spotify__Connectstate__Cluster* cluster
)
{
    if (cluster == NULL)
        return;

    log_info(
        "[DEALER CLUSTER] cluster devices=%zu transfer_data_bytes=%zu\n",
        cluster->n_device,
        cluster->transfer_data.len
    );

    for (size_t i = 0; i < cluster->n_device; i++)
    {
        Spotify__Connectstate__Cluster__DeviceEntry* entry =
            cluster->device != NULL ? cluster->device[i] : NULL;
        Spotify__Connectstate__DeviceInfo* info =
            entry != NULL ? entry->value : NULL;
        Spotify__Connectstate__Capabilities* capabilities =
            info != NULL ? info->capabilities : NULL;

        const char* map_key =
            entry != NULL && entry->key != NULL && entry->key[0] != '\0'
                ? entry->key
                : "<missing-key>";
        const char* device_id =
            info != NULL && info->device_id != NULL && info->device_id[0] != '\0'
                ? info->device_id
                : "<missing-device-id>";
        const char* name =
            info != NULL && info->name != NULL && info->name[0] != '\0'
                ? info->name
                : "<missing-name>";

        log_info(
            "[DEALER CLUSTER] device[%zu]: key=%s device_id=%s name=%s can_play=%d offline=%d can_be_player=%d observable=%d controllable=%d transfer_cmd=%d command_acks=%d needs_full_state=%d disallow_playback=%zu disallow_transfer=%zu\n",
            i,
            map_key,
            device_id,
            name,
            info != NULL && info->can_play ? 1 : 0,
            info != NULL && info->is_offline ? 1 : 0,
            capabilities != NULL && capabilities->can_be_player ? 1 : 0,
            capabilities != NULL && capabilities->is_observable ? 1 : 0,
            capabilities != NULL && capabilities->is_controllable ? 1 : 0,
            capabilities != NULL && capabilities->supports_transfer_command ? 1 : 0,
            capabilities != NULL && capabilities->command_acks ? 1 : 0,
            capabilities != NULL && capabilities->needs_full_player_state ? 1 : 0,
            info != NULL ? info->n_disallow_playback_reasons : 0,
            info != NULL ? info->n_disallow_transfer_reasons : 0
        );

        if (info != NULL)
        {
            for (size_t reason_i = 0; reason_i < info->n_disallow_playback_reasons; reason_i++)
            {
                const char* reason =
                    info->disallow_playback_reasons != NULL &&
                    info->disallow_playback_reasons[reason_i] != NULL
                        ? info->disallow_playback_reasons[reason_i]
                        : "<missing-reason>";

                log_info(
                    "[DEALER CLUSTER] device[%zu] disallow_playback[%zu]=%s\n",
                    i,
                    reason_i,
                    reason
                );
            }

            for (size_t reason_i = 0; reason_i < info->n_disallow_transfer_reasons; reason_i++)
            {
                const char* reason =
                    info->disallow_transfer_reasons != NULL &&
                    info->disallow_transfer_reasons[reason_i] != NULL
                        ? info->disallow_transfer_reasons[reason_i]
                        : "<missing-reason>";

                log_info(
                    "[DEALER CLUSTER] device[%zu] disallow_transfer[%zu]=%s\n",
                    i,
                    reason_i,
                    reason
                );
            }
        }
    }

    if (cluster->transfer_data.data != NULL && cluster->transfer_data.len > 0)
    {
        log_info(
            "[DEALER CLUSTER] Inspecting embedded transfer_data as TransferState candidate. bytes=%zu\n",
            cluster->transfer_data.len
        );
        dealer_ws_log_transfer_state_wire_summary(
            "cluster.transfer_data",
            cluster->transfer_data.data,
            cluster->transfer_data.len
        );

        if (
            connect_state_log_transfer_state_summary(
                "cluster.transfer_data",
                cluster->transfer_data.data,
                cluster->transfer_data.len
            ) != 0
        )
        {
            log_warn(
                "[DEALER CLUSTER] Failed to decode semantic summary for embedded transfer_data.\n"
            );
        }
    }
}

static void dealer_ws_log_connect_cluster_update(cJSON* root)
{
    uint8_t* payload_bytes = NULL;
    size_t payload_len = 0;

    if (
        dealer_ws_decode_message_payload_bytes(
            root,
            &payload_bytes,
            &payload_len
        ) != 0 ||
        payload_bytes == NULL ||
        payload_len == 0
    )
    {
        free(payload_bytes);
        log_warn("[DEALER CLUSTER] Failed to decode cluster message payload.\n");
        return;
    }

    Spotify__Connectstate__ClusterUpdate* update =
        spotify__connectstate__cluster_update__unpack(
            NULL,
            payload_len,
            payload_bytes
        );

    if (update == NULL)
    {
        free(payload_bytes);
        log_warn(
            "[DEALER CLUSTER] Failed to unpack ClusterUpdate payload: %zu bytes.\n",
            payload_len
        );
        return;
    }

    Spotify__Connectstate__Cluster* cluster = update->cluster;

    if (cluster != NULL)
    {
        log_info(
            "[DEALER CLUSTER] update_reason=%d active_device_id=%s need_full_player_state=%d needs_state_updates=%d devices_that_changed=%zu\n",
            (int)update->update_reason,
            cluster->active_device_id != NULL ? cluster->active_device_id : "<empty>",
            cluster->need_full_player_state ? 1 : 0,
            cluster->needs_state_updates ? 1 : 0,
            update->n_devices_that_changed
        );

        if (cluster->player_state != NULL)
        {
            const char* track_uri =
                cluster->player_state->track != NULL &&
                cluster->player_state->track->uri != NULL
                    ? cluster->player_state->track->uri
                    : "<missing>";

            log_info(
                "[DEALER CLUSTER] player_state: is_playing=%d is_paused=%d is_buffering=%d playback_speed=%.3f track_uri=%s\n",
                cluster->player_state->is_playing ? 1 : 0,
                cluster->player_state->is_paused ? 1 : 0,
                cluster->player_state->is_buffering ? 1 : 0,
                cluster->player_state->playback_speed,
                track_uri
            );
        }

        dealer_ws_log_cluster_device_summary(cluster);
    }
    else
    {
        log_info(
            "[DEALER CLUSTER] ClusterUpdate had no cluster body. update_reason=%d devices_that_changed=%zu\n",
            (int)update->update_reason,
            update->n_devices_that_changed
        );
    }

    spotify__connectstate__cluster_update__free_unpacked(update, NULL);
    free(payload_bytes);
}

/*
 * F10: Decode auxiliary Connect Dealer "message" pushes. These are the same
 * fire-and-forget Dealer families librespot listens to for remote volume
 * changes and logout requests.
 */
static void dealer_ws_handle_connect_volume_update(dealer_ws_ctx* ctx, cJSON* root)
{
    uint8_t* payload_bytes = NULL;
    size_t payload_len = 0;

    if (
        dealer_ws_decode_message_payload_bytes(
            root,
            &payload_bytes,
            &payload_len
        ) != 0 ||
        payload_bytes == NULL ||
        payload_len == 0
    )
    {
        free(payload_bytes);
        log_warn("[DEALER VOLUME] Failed to decode SetVolumeCommand payload.\n");
        return;
    }

    Spotify__Connectstate__SetVolumeCommand* command =
        spotify__connectstate__set_volume_command__unpack(
            NULL,
            payload_len,
            payload_bytes
        );

    if (command == NULL)
    {
        free(payload_bytes);
        log_warn(
            "[DEALER VOLUME] Failed to unpack SetVolumeCommand payload: %zu bytes.\n",
            payload_len
        );
        return;
    }

    int has_options = command->command_options != NULL;
    int32_t message_id =
        has_options ? command->command_options->message_id : 0;
    uint32_t target_alias_id =
        has_options ? command->command_options->target_alias_id : 0;

    log_info(
        "[DEALER VOLUME] F10 parsed SetVolumeCommand: volume=%d connection_type=%s message_id=%d target_alias_id=%u logging_params=%d payload_bytes=%zu\n",
        command->volume,
        command->connection_type != NULL && command->connection_type[0] != '\0'
            ? command->connection_type
            : "<missing>",
        message_id,
        target_alias_id,
        command->logging_params != NULL ? 1 : 0,
        payload_len
    );

    if (ctx != NULL)
    {
        ctx->has_pending_volume = 1;
        ctx->pending_volume_value = command->volume;
        ctx->pending_volume_message_id =
            message_id > 0 ? (uint32_t)message_id : 0;
        log_info(
            "[DEALER VOLUME] F11 queued remote volume apply: volume=%d message_id=%u\n",
            ctx->pending_volume_value,
            ctx->pending_volume_message_id
        );
    }

    spotify__connectstate__set_volume_command__free_unpacked(command, NULL);
    free(payload_bytes);
}

static void dealer_ws_log_connect_logout_request(cJSON* root)
{
    uint8_t* payload_bytes = NULL;
    size_t payload_len = 0;

    if (
        dealer_ws_decode_message_payload_bytes(
            root,
            &payload_bytes,
            &payload_len
        ) != 0 ||
        payload_bytes == NULL ||
        payload_len == 0
    )
    {
        free(payload_bytes);
        log_warn("[DEALER LOGOUT] Failed to decode LogoutCommand payload.\n");
        return;
    }

    Spotify__Connectstate__LogoutCommand* command =
        spotify__connectstate__logout_command__unpack(
            NULL,
            payload_len,
            payload_bytes
        );

    if (command == NULL)
    {
        free(payload_bytes);
        log_warn(
            "[DEALER LOGOUT] Failed to unpack LogoutCommand payload: %zu bytes.\n",
            payload_len
        );
        return;
    }

    int has_options = command->command_options != NULL;
    int32_t message_id =
        has_options ? command->command_options->message_id : 0;
    uint32_t target_alias_id =
        has_options ? command->command_options->target_alias_id : 0;

    log_info(
        "[DEALER LOGOUT] F10 parsed LogoutCommand: message_id=%d target_alias_id=%u payload_bytes=%zu\n",
        message_id,
        target_alias_id,
        payload_len
    );

    spotify__connectstate__logout_command__free_unpacked(command, NULL);
    free(payload_bytes);
}



static int dealer_ws_read_proto_varint(
    const uint8_t* data,
    size_t data_len,
    size_t* offset,
    uint64_t* out_value
)
{
    if (data == NULL || offset == NULL || out_value == NULL)
        return -1;

    uint64_t value = 0;
    unsigned int shift = 0;

    while (*offset < data_len && shift < 64)
    {
        uint8_t byte = data[*offset];
        (*offset)++;

        value |= ((uint64_t)(byte & 0x7F)) << shift;

        if ((byte & 0x80) == 0)
        {
            *out_value = value;
            return 0;
        }

        shift += 7;
    }

    return -1;
}

static const char* dealer_ws_transfer_state_field_name(uint64_t field_number)
{
    switch (field_number)
    {
        case 1:
            return "options";
        case 2:
            return "playback";
        case 3:
            return "current_session";
        case 4:
            return "queue";
        case 5:
            return "play_history";
        default:
            return "unknown";
    }
}

static void dealer_ws_log_transfer_nested_wire_summary(
    const char* source_label,
    const char* container_label,
    const uint8_t* data,
    size_t data_len
)
{
    if (data == NULL)
        return;

    const char* safe_source_label =
        source_label != NULL && source_label[0] != '\0'
            ? source_label
            : "unknown payload";
    const char* safe_container_label =
        container_label != NULL && container_label[0] != '\0'
            ? container_label
            : "unknown_container";

    log_info(
        "[DEALER TRANSFER NESTED] Inspecting %s.%s wire fields: bytes=%zu\n",
        safe_source_label,
        safe_container_label,
        data_len
    );

    size_t offset = 0;
    unsigned int parsed_fields = 0;

    while (offset < data_len)
    {
        size_t field_start = offset;
        uint64_t key = 0;

        if (dealer_ws_read_proto_varint(data, data_len, &offset, &key) != 0)
        {
            log_warn(
                "[DEALER TRANSFER NESTED] %s.%s failed to read protobuf field key at offset=%zu.\n",
                safe_source_label,
                safe_container_label,
                field_start
            );
            break;
        }

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 0)
        {
            log_warn(
                "[DEALER TRANSFER NESTED] %s.%s invalid protobuf field number 0 at offset=%zu.\n",
                safe_source_label,
                safe_container_label,
                field_start
            );
            break;
        }

        if (wire_type == 0)
        {
            uint64_t value = 0;
            if (dealer_ws_read_proto_varint(data, data_len, &offset, &value) != 0)
            {
                log_warn(
                    "[DEALER TRANSFER NESTED] %s.%s field=%llu varint payload truncated.\n",
                    safe_source_label,
                    safe_container_label,
                    (unsigned long long)field_number
                );
                break;
            }

            log_info(
                "[DEALER TRANSFER NESTED] %s.%s field=%llu, wire=varint, value=%llu\n",
                safe_source_label,
                safe_container_label,
                (unsigned long long)field_number,
                (unsigned long long)value
            );
        }
        else if (wire_type == 1)
        {
            if (offset + 8 > data_len)
            {
                log_warn(
                    "[DEALER TRANSFER NESTED] %s.%s field=%llu fixed64 payload truncated.\n",
                    safe_source_label,
                    safe_container_label,
                    (unsigned long long)field_number
                );
                break;
            }

            offset += 8;
            log_info(
                "[DEALER TRANSFER NESTED] %s.%s field=%llu, wire=fixed64, bytes=8\n",
                safe_source_label,
                safe_container_label,
                (unsigned long long)field_number
            );
        }
        else if (wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (
                dealer_ws_read_proto_varint(
                    data,
                    data_len,
                    &offset,
                    &payload_len
                ) != 0
            )
            {
                log_warn(
                    "[DEALER TRANSFER NESTED] %s.%s field=%llu length prefix truncated.\n",
                    safe_source_label,
                    safe_container_label,
                    (unsigned long long)field_number
                );
                break;
            }

            if (payload_len > (uint64_t)(data_len - offset))
            {
                log_warn(
                    "[DEALER TRANSFER NESTED] %s.%s field=%llu claims bytes=%llu, only %zu remain.\n",
                    safe_source_label,
                    safe_container_label,
                    (unsigned long long)field_number,
                    (unsigned long long)payload_len,
                    data_len - offset
                );
                break;
            }

            log_info(
                "[DEALER TRANSFER NESTED] %s.%s field=%llu, wire=length-delimited, bytes=%llu\n",
                safe_source_label,
                safe_container_label,
                (unsigned long long)field_number,
                (unsigned long long)payload_len
            );

            offset += (size_t)payload_len;
        }
        else if (wire_type == 5)
        {
            if (offset + 4 > data_len)
            {
                log_warn(
                    "[DEALER TRANSFER NESTED] %s.%s field=%llu fixed32 payload truncated.\n",
                    safe_source_label,
                    safe_container_label,
                    (unsigned long long)field_number
                );
                break;
            }

            offset += 4;
            log_info(
                "[DEALER TRANSFER NESTED] %s.%s field=%llu, wire=fixed32, bytes=4\n",
                safe_source_label,
                safe_container_label,
                (unsigned long long)field_number
            );
        }
        else
        {
            log_warn(
                "[DEALER TRANSFER NESTED] %s.%s unsupported protobuf wire type=%llu for field=%llu.\n",
                safe_source_label,
                safe_container_label,
                (unsigned long long)wire_type,
                (unsigned long long)field_number
            );
            break;
        }

        parsed_fields++;
    }

    log_info(
        "[DEALER TRANSFER NESTED] Wire summary complete for %s.%s: parsed_fields=%u, bytes_consumed=%zu/%zu\n",
        safe_source_label,
        safe_container_label,
        parsed_fields,
        offset,
        data_len
    );
}


static const char* dealer_ws_player_command_endpoint_family(const char* endpoint)
{
    if (endpoint == NULL || endpoint[0] == '\0')
        return "unknown";

    if (strcmp(endpoint, "seek_to") == 0)
        return "seek";
    if (strcmp(endpoint, "skip_next") == 0 || strcmp(endpoint, "skip_prev") == 0)
        return "skip";
    if (
        strcmp(endpoint, "set_options") == 0 ||
        strcmp(endpoint, "set_shuffling_context") == 0 ||
        strcmp(endpoint, "set_repeating_context") == 0 ||
        strcmp(endpoint, "set_repeating_track") == 0
    )
    {
        return "options";
    }
    if (strcmp(endpoint, "add_to_queue") == 0 || strcmp(endpoint, "set_queue") == 0)
        return "queue";
    if (strcmp(endpoint, "play") == 0 || strcmp(endpoint, "update_context") == 0)
        return "context";
    if (strcmp(endpoint, "resume") == 0 || strcmp(endpoint, "pause") == 0)
        return "transport";
    if (strcmp(endpoint, "transfer") == 0)
        return "transfer";

    return "other";
}

static void dealer_ws_log_command_data_wire_summary(
    const char* endpoint,
    const uint8_t* data,
    size_t data_len
)
{
    if (data == NULL)
        return;

    const char* safe_endpoint =
        endpoint != NULL && endpoint[0] != '\0'
            ? endpoint
            : "<missing>";
    const char* family = dealer_ws_player_command_endpoint_family(endpoint);

    log_info(
        "[PLAYER CMD COVERAGE] F12 endpoint=%s family=%s decoded command.data wire fields: bytes=%zu\n",
        safe_endpoint,
        family,
        data_len
    );

    size_t offset = 0;
    unsigned int parsed_fields = 0;

    while (offset < data_len)
    {
        size_t field_start = offset;
        uint64_t key = 0;

        if (dealer_ws_read_proto_varint(data, data_len, &offset, &key) != 0)
        {
            log_warn(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s failed to read field key at offset=%zu.\n",
                safe_endpoint,
                field_start
            );
            break;
        }

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 0)
        {
            log_warn(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s invalid field number 0 at offset=%zu.\n",
                safe_endpoint,
                field_start
            );
            break;
        }

        if (wire_type == 0)
        {
            uint64_t value = 0;

            if (dealer_ws_read_proto_varint(data, data_len, &offset, &value) != 0)
            {
                log_warn(
                    "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu varint truncated.\n",
                    safe_endpoint,
                    (unsigned long long)field_number
                );
                break;
            }

            log_info(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu wire=varint value=%llu\n",
                safe_endpoint,
                (unsigned long long)field_number,
                (unsigned long long)value
            );
        }
        else if (wire_type == 1)
        {
            if (offset + 8 > data_len)
            {
                log_warn(
                    "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu fixed64 truncated.\n",
                    safe_endpoint,
                    (unsigned long long)field_number
                );
                break;
            }

            offset += 8;
            log_info(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu wire=fixed64 bytes=8\n",
                safe_endpoint,
                (unsigned long long)field_number
            );
        }
        else if (wire_type == 2)
        {
            uint64_t payload_len = 0;

            if (dealer_ws_read_proto_varint(data, data_len, &offset, &payload_len) != 0)
            {
                log_warn(
                    "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu length prefix truncated.\n",
                    safe_endpoint,
                    (unsigned long long)field_number
                );
                break;
            }

            if (payload_len > (uint64_t)(data_len - offset))
            {
                log_warn(
                    "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu claims bytes=%llu, only %zu remain.\n",
                    safe_endpoint,
                    (unsigned long long)field_number,
                    (unsigned long long)payload_len,
                    data_len - offset
                );
                break;
            }

            log_info(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu wire=length-delimited bytes=%llu\n",
                safe_endpoint,
                (unsigned long long)field_number,
                (unsigned long long)payload_len
            );

            if (payload_len > 0 && payload_len <= 256)
            {
                /* Many command payloads are tiny protobufs. Try one nested pass so
                 * seek/set-options/queue commands expose their inner fields in the
                 * next test log without requiring a generated protobuf yet. */
                dealer_ws_log_transfer_nested_wire_summary(
                    "F12 command.data",
                    safe_endpoint,
                    data + offset,
                    (size_t)payload_len
                );
            }

            offset += (size_t)payload_len;
        }
        else if (wire_type == 5)
        {
            if (offset + 4 > data_len)
            {
                log_warn(
                    "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu fixed32 truncated.\n",
                    safe_endpoint,
                    (unsigned long long)field_number
                );
                break;
            }

            offset += 4;
            log_info(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s field=%llu wire=fixed32 bytes=4\n",
                safe_endpoint,
                (unsigned long long)field_number
            );
        }
        else
        {
            log_warn(
                "[PLAYER CMD COVERAGE] F12 endpoint=%s unsupported wire type=%llu for field=%llu.\n",
                safe_endpoint,
                (unsigned long long)wire_type,
                (unsigned long long)field_number
            );
            break;
        }

        parsed_fields++;
    }

    log_info(
        "[PLAYER CMD COVERAGE] F12 endpoint=%s wire summary complete: parsed_fields=%u, bytes_consumed=%zu/%zu\n",
        safe_endpoint,
        parsed_fields,
        offset,
        data_len
    );
}

static void dealer_ws_log_transfer_state_wire_summary(
    const char* source_label,
    const uint8_t* data,
    size_t data_len
)
{
    if (data == NULL)
        return;

    const char* safe_source_label =
        source_label != NULL && source_label[0] != '\0'
            ? source_label
            : "unknown payload";

    log_info(
        "[DEALER TRANSFER] Inspecting %s as TransferState candidate: bytes=%zu\n",
        safe_source_label,
        data_len
    );

    size_t offset = 0;
    unsigned int parsed_fields = 0;
    unsigned int top_level_known_fields = 0;

    while (offset < data_len)
    {
        size_t field_start = offset;
        uint64_t key = 0;

        if (dealer_ws_read_proto_varint(data, data_len, &offset, &key) != 0)
        {
            log_warn(
                "[DEALER TRANSFER] Failed to read protobuf field key at offset=%zu.\n",
                field_start
            );
            break;
        }

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 0)
        {
            log_warn(
                "[DEALER TRANSFER] Invalid protobuf field number 0 at offset=%zu.\n",
                field_start
            );
            break;
        }

        const char* field_name = dealer_ws_transfer_state_field_name(field_number);

        if (field_number >= 1 && field_number <= 5)
            top_level_known_fields++;

        if (wire_type == 0)
        {
            uint64_t value = 0;

            if (dealer_ws_read_proto_varint(data, data_len, &offset, &value) != 0)
            {
                log_warn(
                    "[DEALER TRANSFER] field=%llu (%s) varint payload truncated.\n",
                    (unsigned long long)field_number,
                    field_name
                );
                break;
            }

            log_info(
                "[DEALER TRANSFER] top-level field=%llu (%s), wire=varint, value=%llu\n",
                (unsigned long long)field_number,
                field_name,
                (unsigned long long)value
            );
        }
        else if (wire_type == 1)
        {
            if (offset + 8 > data_len)
            {
                log_warn(
                    "[DEALER TRANSFER] field=%llu (%s) fixed64 payload truncated.\n",
                    (unsigned long long)field_number,
                    field_name
                );
                break;
            }

            offset += 8;

            log_info(
                "[DEALER TRANSFER] top-level field=%llu (%s), wire=fixed64, bytes=8\n",
                (unsigned long long)field_number,
                field_name
            );
        }
        else if (wire_type == 2)
        {
            uint64_t payload_len = 0;

            if (
                dealer_ws_read_proto_varint(
                    data,
                    data_len,
                    &offset,
                    &payload_len
                ) != 0
            )
            {
                log_warn(
                    "[DEALER TRANSFER] field=%llu (%s) length prefix truncated.\n",
                    (unsigned long long)field_number,
                    field_name
                );
                break;
            }

            if (payload_len > (uint64_t)(data_len - offset))
            {
                log_warn(
                    "[DEALER TRANSFER] field=%llu (%s) claims bytes=%llu, only %zu remain.\n",
                    (unsigned long long)field_number,
                    field_name,
                    (unsigned long long)payload_len,
                    data_len - offset
                );
                break;
            }

            log_info(
                "[DEALER TRANSFER] top-level field=%llu (%s), wire=length-delimited, bytes=%llu\n",
                (unsigned long long)field_number,
                field_name,
                (unsigned long long)payload_len
            );

            if (field_number >= 1 && field_number <= 3)
            {
                dealer_ws_log_transfer_nested_wire_summary(
                    safe_source_label,
                    field_name,
                    data + offset,
                    (size_t)payload_len
                );
            }

            offset += (size_t)payload_len;
        }
        else if (wire_type == 5)
        {
            if (offset + 4 > data_len)
            {
                log_warn(
                    "[DEALER TRANSFER] field=%llu (%s) fixed32 payload truncated.\n",
                    (unsigned long long)field_number,
                    field_name
                );
                break;
            }

            offset += 4;

            log_info(
                "[DEALER TRANSFER] top-level field=%llu (%s), wire=fixed32, bytes=4\n",
                (unsigned long long)field_number,
                field_name
            );
        }
        else
        {
            log_warn(
                "[DEALER TRANSFER] Unsupported protobuf wire type=%llu for field=%llu (%s).\n",
                (unsigned long long)wire_type,
                (unsigned long long)field_number,
                field_name
            );
            break;
        }

        parsed_fields++;
    }

    log_info(
        "[DEALER TRANSFER] Wire summary complete: parsed_fields=%u, known_transfer_fields=%u, bytes_consumed=%zu/%zu\n",
        parsed_fields,
        top_level_known_fields,
        offset,
        data_len
    );
}


static const char* dealer_ws_json_type_name(const cJSON* item)
{
    if (item == NULL)
        return "missing";
    if (cJSON_IsString(item))
        return "string";
    if (cJSON_IsNumber(item))
        return "number";
    if (cJSON_IsBool(item))
        return "bool";
    if (cJSON_IsNull(item))
        return "null";
    if (cJSON_IsArray(item))
        return "array";
    if (cJSON_IsObject(item))
        return "object";
    return "unknown";
}

static void dealer_ws_log_player_command_json_field(
    const char* scope,
    const char* endpoint,
    const cJSON* item
)
{
    const char* safe_scope = scope != NULL ? scope : "json";
    const char* safe_endpoint =
        endpoint != NULL && endpoint[0] != '\0' ? endpoint : "<missing>";
    const char* key =
        item != NULL && item->string != NULL ? item->string : "<unnamed>";

    if (item == NULL)
        return;

    if (cJSON_IsString(item))
    {
        const char* value = item->valuestring != NULL ? item->valuestring : "";
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=string len=%zu preview=%.240s\n",
            safe_endpoint,
            safe_scope,
            key,
            strlen(value),
            value
        );
        return;
    }

    if (cJSON_IsNumber(item))
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=number value=%.3f valueint=%d\n",
            safe_endpoint,
            safe_scope,
            key,
            item->valuedouble,
            item->valueint
        );
        return;
    }

    if (cJSON_IsBool(item))
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=bool value=%s\n",
            safe_endpoint,
            safe_scope,
            key,
            cJSON_IsTrue(item) ? "true" : "false"
        );
        return;
    }

    if (cJSON_IsNull(item))
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=null\n",
            safe_endpoint,
            safe_scope,
            key
        );
        return;
    }

    char* rendered = cJSON_PrintUnformatted((cJSON*)item);
    if (rendered != NULL)
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=%s json_len=%zu preview=%.360s\n",
            safe_endpoint,
            safe_scope,
            key,
            dealer_ws_json_type_name(item),
            strlen(rendered),
            rendered
        );
        free(rendered);
    }
    else
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s %s.%s type=%s json_print_failed\n",
            safe_endpoint,
            safe_scope,
            key,
            dealer_ws_json_type_name(item)
        );
    }
}

static void dealer_ws_log_player_command_json_summary(
    const char* endpoint,
    const cJSON* root,
    const cJSON* command
)
{
    const char* safe_endpoint =
        endpoint != NULL && endpoint[0] != '\0' ? endpoint : "<missing>";

    log_info(
        "[PLAYER CMD COVERAGE] F13 endpoint=%s expanded JSON command coverage begins.\n",
        safe_endpoint
    );

    if (root != NULL && cJSON_IsObject(root))
    {
        const cJSON* child = root->child;
        while (child != NULL)
        {
            if (child->string == NULL || strcmp(child->string, "command") != 0)
                dealer_ws_log_player_command_json_field("root", safe_endpoint, child);
            child = child->next;
        }
    }

    if (command != NULL && cJSON_IsObject(command))
    {
        char* rendered = cJSON_PrintUnformatted((cJSON*)command);
        if (rendered != NULL)
        {
            log_info(
                "[PLAYER CMD COVERAGE] F13 endpoint=%s command_object json_len=%zu preview=%.720s\n",
                safe_endpoint,
                strlen(rendered),
                rendered
            );
            free(rendered);
        }

        const cJSON* child = command->child;
        while (child != NULL)
        {
            dealer_ws_log_player_command_json_field("command", safe_endpoint, child);
            child = child->next;
        }
    }
    else
    {
        log_info(
            "[PLAYER CMD COVERAGE] F13 endpoint=%s command object missing or not JSON object.\n",
            safe_endpoint
        );
    }

    log_info(
        "[PLAYER CMD COVERAGE] F13 endpoint=%s expanded JSON command coverage ends.\n",
        safe_endpoint
    );
}

static void dealer_ws_log_player_command_payload(const char* json_text)
{
    if (json_text == NULL)
        return;

    cJSON* root = cJSON_Parse(json_text);

    if (root == NULL)
    {
        log_warn("[DEALER CMD] Player command payload was not valid JSON.\n");
        return;
    }

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* from_device_identifier =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "from_device_identifier")
            : NULL;
    cJSON* command_data =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "data")
            : NULL;

    const char* endpoint_text_for_f13 =
        cJSON_IsString(endpoint) && endpoint->valuestring != NULL
            ? endpoint->valuestring
            : "<missing>";
    const char* endpoint_family_for_f13 =
        dealer_ws_player_command_endpoint_family(endpoint_text_for_f13);
    if (
        strcmp(endpoint_family_for_f13, "seek") == 0 ||
        strcmp(endpoint_family_for_f13, "skip") == 0 ||
        strcmp(endpoint_family_for_f13, "options") == 0 ||
        strcmp(endpoint_family_for_f13, "queue") == 0 ||
        strcmp(endpoint_family_for_f13, "context") == 0
    )
    {
        dealer_ws_log_player_command_json_summary(
            endpoint_text_for_f13,
            root,
            command
        );
    }

    if (cJSON_IsString(endpoint) && endpoint->valuestring != NULL)
    {
        if (cJSON_IsNumber(message_id))
        {
            log_info(
                "[DEALER CMD] endpoint=%s, message_id=%d\n",
                endpoint->valuestring,
                message_id->valueint
            );
        }
        else
        {
            log_info(
                "[DEALER CMD] endpoint=%s\n",
                endpoint->valuestring
            );
        }
    }
    else
    {
        log_info("[DEALER CMD] Received player command with no endpoint field.\n");
    }

    if (cJSON_IsString(sent_by_device_id) && sent_by_device_id->valuestring != NULL)
    {
        log_info(
            "[DEALER CMD] sent_by_device_id=%s\n",
            sent_by_device_id->valuestring
        );
    }
    else
    {
        log_info("[DEALER CMD] sent_by_device_id=<missing>\n");
    }

    if (
        cJSON_IsString(from_device_identifier) &&
        from_device_identifier->valuestring != NULL
    )
    {
        log_info(
            "[DEALER CMD] command.from_device_identifier=%s\n",
            from_device_identifier->valuestring
        );
    }
    else
    {
        log_info("[DEALER CMD] command.from_device_identifier=<missing>\n");
    }

    if (cJSON_IsString(command_data) && command_data->valuestring != NULL)
    {
        size_t encoded_chars = strlen(command_data->valuestring);
        uint8_t* decoded_data = NULL;
        size_t decoded_data_len = 0;

        if (
            dealer_ws_base64_decode(
                command_data->valuestring,
                &decoded_data,
                &decoded_data_len
            ) == 0
        )
        {
            log_info(
                "[DEALER CMD] command.data present: base64_chars=%zu, decoded_bytes=%zu\n",
                encoded_chars,
                decoded_data_len
            );

            const char* endpoint_text =
                cJSON_IsString(endpoint) && endpoint->valuestring != NULL
                    ? endpoint->valuestring
                    : "";

            if (strcmp(endpoint_text, "transfer") == 0)
            {
                dealer_ws_log_transfer_state_wire_summary(
                    "decoded command.data",
                    decoded_data,
                    decoded_data_len
                );
            }
            else
            {
                dealer_ws_log_command_data_wire_summary(
                    endpoint_text,
                    decoded_data,
                    decoded_data_len
                );
            }

            free(decoded_data);
        }
        else
        {
            log_warn(
                "[DEALER CMD] command.data present: base64_chars=%zu, but base64 decode failed.\n",
                encoded_chars
            );
        }
    }
    else
    {
        const char* endpoint_text =
            cJSON_IsString(endpoint) && endpoint->valuestring != NULL
                ? endpoint->valuestring
                : "<missing>";

        log_info("[DEALER CMD] command.data=<missing>\n");
        log_info(
            "[PLAYER CMD COVERAGE] F12 endpoint=%s family=%s has no command.data payload.\n",
            endpoint_text,
            dealer_ws_player_command_endpoint_family(endpoint_text)
        );
    }

    cJSON_Delete(root);
}

static int dealer_ws_capture_pending_transfer(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* command_data =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "data")
            : NULL;

    int is_transfer =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "transfer") == 0;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';
    int transfer_data_ok =
        cJSON_IsString(command_data) &&
        command_data->valuestring != NULL &&
        command_data->valuestring[0] != '\0';

    if (!is_transfer || !metadata_ok || !transfer_data_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    uint8_t* decoded_transfer_data = NULL;
    size_t decoded_transfer_data_len = 0;

    if (
        dealer_ws_base64_decode(
            command_data->valuestring,
            &decoded_transfer_data,
            &decoded_transfer_data_len
        ) != 0 ||
        decoded_transfer_data == NULL ||
        decoded_transfer_data_len == 0
    )
    {
        free(decoded_transfer_data);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain decoded transfer data for deferred ACK.\n");
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        free(decoded_transfer_data);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain transfer metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_transfer(ctx);

    ctx->pending_transfer_reply_key = reply_key_copy;
    ctx->pending_transfer_sent_by_device_id = sent_by_copy;
    ctx->pending_transfer_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_transfer_data = decoded_transfer_data;
    ctx->pending_transfer_data_len = decoded_transfer_data_len;
    ctx->has_pending_transfer = 1;

    log_info(
        "[DEALER WS] Deferred transfer ACK until Connect State update. message_id=%u transfer_bytes=%zu\n",
        ctx->pending_transfer_message_id,
        ctx->pending_transfer_data_len
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_capture_pending_resume(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;

    int is_resume =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "resume") == 0;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    if (!is_resume || !metadata_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain resume metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_resume(ctx);

    ctx->pending_resume_reply_key = reply_key_copy;
    ctx->pending_resume_sent_by_device_id = sent_by_copy;
    ctx->pending_resume_message_id = (uint32_t)message_id->valuedouble;
    ctx->has_pending_resume = 1;

    log_info(
        "[DEALER WS] Deferred resume ACK until Connect State update. message_id=%u\n",
        ctx->pending_resume_message_id
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_capture_pending_pause(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;

    int is_pause =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "pause") == 0;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    if (!is_pause || !metadata_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain pause metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_pause(ctx);

    ctx->pending_pause_reply_key = reply_key_copy;
    ctx->pending_pause_sent_by_device_id = sent_by_copy;
    ctx->pending_pause_message_id = (uint32_t)message_id->valuedouble;
    ctx->has_pending_pause = 1;

    log_info(
        "[DEALER WS] Deferred pause ACK until Connect State update. message_id=%u\n",
        ctx->pending_pause_message_id
    );

    cJSON_Delete(root);
    return 1;
}


static int dealer_ws_capture_pending_seek(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* value =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "value")
            : NULL;

    int is_seek =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "seek_to") == 0;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    int value_ok = cJSON_IsNumber(value);

    if (!is_seek || !metadata_ok || !value_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain seek metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_seek(ctx);

    int64_t position_ms = (int64_t)value->valuedouble;
    if (position_ms < 0)
        position_ms = 0;

    ctx->pending_seek_reply_key = reply_key_copy;
    ctx->pending_seek_sent_by_device_id = sent_by_copy;
    ctx->pending_seek_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_seek_position_ms = position_ms;
    ctx->has_pending_seek = 1;

    log_info(
        "[DEALER WS] F14 deferred seek ACK until Connect State update. message_id=%u position_ms=%lld\n",
        ctx->pending_seek_message_id,
        (long long)ctx->pending_seek_position_ms
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_capture_pending_player_options(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* value =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "value")
            : NULL;

    const char* endpoint_text =
        cJSON_IsString(endpoint) && endpoint->valuestring != NULL
            ? endpoint->valuestring
            : "";

    int is_shuffle = strcmp(endpoint_text, "set_shuffling_context") == 0;
    int is_repeat_context = strcmp(endpoint_text, "set_repeating_context") == 0;
    int is_repeat_track = strcmp(endpoint_text, "set_repeating_track") == 0;
    int is_option = is_shuffle || is_repeat_context || is_repeat_track;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    int value_ok = cJSON_IsBool(value);

    if (!is_option || !metadata_ok || !value_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain player-options metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_player_options(ctx);

    int bool_value = cJSON_IsTrue(value) ? 1 : 0;

    ctx->pending_player_options_reply_key = reply_key_copy;
    ctx->pending_player_options_sent_by_device_id = sent_by_copy;
    ctx->pending_player_options_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_player_options_has_shuffle = is_shuffle ? 1 : 0;
    ctx->pending_player_options_shuffle = bool_value;
    ctx->pending_player_options_has_repeat_context = is_repeat_context ? 1 : 0;
    ctx->pending_player_options_repeat_context = bool_value;
    ctx->pending_player_options_has_repeat_track = is_repeat_track ? 1 : 0;
    ctx->pending_player_options_repeat_track = bool_value;
    ctx->has_pending_player_options = 1;

    log_info(
        "[DEALER WS] F14 deferred options ACK until Connect State update. message_id=%u shuffle=%d:%d repeat_context=%d:%d repeat_track=%d:%d\n",
        ctx->pending_player_options_message_id,
        ctx->pending_player_options_has_shuffle,
        ctx->pending_player_options_shuffle,
        ctx->pending_player_options_has_repeat_context,
        ctx->pending_player_options_repeat_context,
        ctx->pending_player_options_has_repeat_track,
        ctx->pending_player_options_repeat_track
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_capture_pending_skip(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;

    const char* endpoint_text =
        cJSON_IsString(endpoint) && endpoint->valuestring != NULL
            ? endpoint->valuestring
            : "";

    int direction = 0;
    if (strcmp(endpoint_text, "skip_next") == 0)
        direction = 1;
    else if (strcmp(endpoint_text, "skip_prev") == 0)
        direction = -1;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    if (direction == 0 || !metadata_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    int has_allow_seeking = 0;
    int allow_seeking = 1;
    cJSON* options =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "options")
            : NULL;
    cJSON* allow_seeking_item =
        cJSON_IsObject(options)
            ? cJSON_GetObjectItemCaseSensitive(options, "allow_seeking")
            : NULL;

    if (cJSON_IsBool(allow_seeking_item))
    {
        has_allow_seeking = 1;
        allow_seeking = cJSON_IsTrue(allow_seeking_item) ? 1 : 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain skip metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_skip(ctx);

    ctx->pending_skip_reply_key = reply_key_copy;
    ctx->pending_skip_sent_by_device_id = sent_by_copy;
    ctx->pending_skip_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_skip_direction = direction;
    ctx->pending_skip_has_allow_seeking = has_allow_seeking;
    ctx->pending_skip_allow_seeking = allow_seeking;
    ctx->has_pending_skip = 1;

    log_info(
        "[DEALER WS] F15 deferred %s ACK until Connect State update. message_id=%u allow_seeking=%s\n",
        direction > 0 ? "skip_next" : "skip_prev",
        ctx->pending_skip_message_id,
        has_allow_seeking ? (allow_seeking ? "true" : "false") : "<missing>"
    );

    cJSON_Delete(root);
    return 1;
}


static int dealer_ws_should_hold_unsupported_context_ack(
    const char* payload_json
)
{
    if (payload_json == NULL)
        return 0;

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;

    const char* endpoint_text =
        cJSON_IsString(endpoint) && endpoint->valuestring != NULL
            ? endpoint->valuestring
            : "";

    int should_hold =
        strcmp(endpoint_text, "play") == 0 ||
        strcmp(endpoint_text, "update_context") == 0 ||
        strcmp(endpoint_text, "set_queue") == 0;

    if (should_hold)
    {
        log_warn(
            "[DEALER WS] F17 holding ACK for unsupported context/queue command endpoint=%s so we do not advertise a successful state we did not apply yet.\n",
            endpoint_text
        );
    }

    cJSON_Delete(root);
    return should_hold;
}

static int dealer_ws_capture_pending_play_track(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);
    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* options =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "options")
            : NULL;
    cJSON* skip_to =
        cJSON_IsObject(options)
            ? cJSON_GetObjectItemCaseSensitive(options, "skip_to")
            : NULL;
    cJSON* track_uri =
        cJSON_IsObject(skip_to)
            ? cJSON_GetObjectItemCaseSensitive(skip_to, "track_uri")
            : NULL;
    cJSON* track_index_json =
        cJSON_IsObject(skip_to)
            ? cJSON_GetObjectItemCaseSensitive(skip_to, "track_index")
            : NULL;

    int is_play_skip_to =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "play") == 0 &&
        cJSON_IsString(track_uri) &&
        track_uri->valuestring != NULL &&
        track_uri->valuestring[0] != '\0';

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0';

    if (!is_play_skip_to || !metadata_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    int has_track_index = 0;
    int track_index = 0;
    if (
        cJSON_IsNumber(track_index_json) &&
        track_index_json->valuedouble >= 0 &&
        track_index_json->valuedouble <= 2147483647.0
    )
    {
        has_track_index = 1;
        track_index = (int)track_index_json->valuedouble;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);
    char* track_uri_copy = dealer_ws_strdup(track_uri->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL || track_uri_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        free(track_uri_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain play/skip_to metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_play_track(ctx);

    ctx->pending_play_track_reply_key = reply_key_copy;
    ctx->pending_play_track_sent_by_device_id = sent_by_copy;
    ctx->pending_play_track_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_play_track_uri = track_uri_copy;
    ctx->pending_play_track_has_index = has_track_index;
    ctx->pending_play_track_index = track_index;
    ctx->has_pending_play_track = 1;

    log_info(
        "[DEALER WS] F21 deferred play/skip_to ACK until Connect State update. message_id=%u track_uri=%s has_index=%d index=%d\n",
        ctx->pending_play_track_message_id,
        ctx->pending_play_track_uri,
        ctx->pending_play_track_has_index,
        ctx->pending_play_track_index
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_capture_pending_add_to_queue(
    dealer_ws_ctx* ctx,
    const char* payload_json,
    const char* reply_key
)
{
    if (
        ctx == NULL ||
        payload_json == NULL ||
        reply_key == NULL ||
        reply_key[0] == '\0'
    )
    {
        return 0;
    }

    cJSON* root = cJSON_Parse(payload_json);

    if (root == NULL)
        return 0;

    cJSON* message_id = cJSON_GetObjectItemCaseSensitive(root, "message_id");
    cJSON* sent_by_device_id =
        cJSON_GetObjectItemCaseSensitive(root, "sent_by_device_id");
    cJSON* command = cJSON_GetObjectItemCaseSensitive(root, "command");
    cJSON* endpoint =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "endpoint")
            : NULL;
    cJSON* track =
        cJSON_IsObject(command)
            ? cJSON_GetObjectItemCaseSensitive(command, "track")
            : NULL;
    cJSON* track_uri =
        cJSON_IsObject(track)
            ? cJSON_GetObjectItemCaseSensitive(track, "uri")
            : NULL;

    int is_add_to_queue =
        cJSON_IsString(endpoint) &&
        endpoint->valuestring != NULL &&
        strcmp(endpoint->valuestring, "add_to_queue") == 0;

    int metadata_ok =
        cJSON_IsNumber(message_id) &&
        message_id->valuedouble >= 0 &&
        message_id->valuedouble <= 4294967295.0 &&
        cJSON_IsString(sent_by_device_id) &&
        sent_by_device_id->valuestring != NULL &&
        sent_by_device_id->valuestring[0] != '\0' &&
        cJSON_IsString(track_uri) &&
        track_uri->valuestring != NULL &&
        track_uri->valuestring[0] != '\0';

    if (!is_add_to_queue || !metadata_ok)
    {
        cJSON_Delete(root);
        return 0;
    }

    char* reply_key_copy = dealer_ws_strdup(reply_key);
    char* sent_by_copy = dealer_ws_strdup(sent_by_device_id->valuestring);
    char* track_uri_copy = dealer_ws_strdup(track_uri->valuestring);

    if (reply_key_copy == NULL || sent_by_copy == NULL || track_uri_copy == NULL)
    {
        free(reply_key_copy);
        free(sent_by_copy);
        free(track_uri_copy);
        cJSON_Delete(root);
        log_warn("[DEALER WS] Failed to retain add_to_queue metadata for deferred ACK.\n");
        return 0;
    }

    dealer_ws_clear_pending_add_to_queue(ctx);

    ctx->pending_add_to_queue_reply_key = reply_key_copy;
    ctx->pending_add_to_queue_sent_by_device_id = sent_by_copy;
    ctx->pending_add_to_queue_message_id = (uint32_t)message_id->valuedouble;
    ctx->pending_add_to_queue_track_uri = track_uri_copy;
    ctx->has_pending_add_to_queue = 1;

    log_info(
        "[DEALER WS] F16 deferred add_to_queue ACK until Connect State update. message_id=%u track_uri=%s\n",
        ctx->pending_add_to_queue_message_id,
        ctx->pending_add_to_queue_track_uri
    );

    cJSON_Delete(root);
    return 1;
}

static int dealer_ws_send_success_reply(
    dealer_ws_ctx* ctx,
    const char* key
)
{
    if (ctx == NULL || key == NULL || key[0] == '\0')
        return -1;

    cJSON* root = cJSON_CreateObject();
    cJSON* payload = cJSON_CreateObject();

    if (root == NULL || payload == NULL)
    {
        if (root != NULL)
            cJSON_Delete(root);

        if (payload != NULL)
            cJSON_Delete(payload);

        return -1;
    }

    cJSON_AddStringToObject(root, "type", "reply");
    cJSON_AddStringToObject(root, "key", key);
    cJSON_AddItemToObject(root, "payload", payload);
    cJSON_AddBoolToObject(payload, "success", 1);

    char* json = cJSON_PrintUnformatted(root);

    cJSON_Delete(root);

    if (json == NULL)
        return -1;

    int result = dealer_ws_send_text_frame(ctx, json);
    free(json);

    if (result == 0)
        log_info("[DEALER WS] ACKed player command request with success=true.\n");

    return result;
}

static int dealer_ws_handle_runtime_text_frame(
    dealer_ws_ctx* ctx,
    const char* json_text,
    size_t json_len
)
{
    (void)json_len;

    if (ctx == NULL || json_text == NULL)
        return -1;

    cJSON* root = cJSON_Parse(json_text);

    if (root == NULL)
    {
        log_warn("[DEALER WS] Runtime text frame was not valid JSON.\n");
        return 0;
    }

    cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");

    if (!cJSON_IsString(type) || type->valuestring == NULL)
    {
        cJSON_Delete(root);
        return 0;
    }

    if (strcmp(type->valuestring, "request") == 0)
    {
        cJSON* message_ident =
            cJSON_GetObjectItemCaseSensitive(root, "message_ident");
        cJSON* key =
            cJSON_GetObjectItemCaseSensitive(root, "key");

        const char* message_ident_text =
            cJSON_IsString(message_ident) && message_ident->valuestring != NULL
                ? message_ident->valuestring
                : "";

        log_info(
            "[DEALER WS] Received Dealer request: message_ident=%s\n",
            message_ident_text
        );

        if (
            strcmp(
                message_ident_text,
                "hm://connect-state/v1/player/command"
            ) == 0
        )
        {
            char* payload_json = NULL;
            size_t payload_json_len = 0;

            int deferred_transfer_ack = 0;
            int deferred_resume_ack = 0;
            int deferred_pause_ack = 0;
            int deferred_seek_ack = 0;
            int deferred_player_options_ack = 0;
            int deferred_skip_ack = 0;
            int deferred_play_track_ack = 0;
            int deferred_add_to_queue_ack = 0;
            int held_unsupported_context_ack = 0;

            if (
                dealer_ws_decode_request_payload_json(
                    root,
                    &payload_json,
                    &payload_json_len
                ) == 0
            )
            {
                dealer_ws_log_player_command_payload(payload_json);

                if (cJSON_IsString(key) && key->valuestring != NULL)
                {
                    deferred_transfer_ack = dealer_ws_capture_pending_transfer(
                        ctx,
                        payload_json,
                        key->valuestring
                    );

                    if (!deferred_transfer_ack)
                    {
                        deferred_resume_ack = dealer_ws_capture_pending_resume(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack
                    )
                    {
                        deferred_pause_ack = dealer_ws_capture_pending_pause(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack
                    )
                    {
                        deferred_seek_ack = dealer_ws_capture_pending_seek(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack &&
                        !deferred_player_options_ack
                    )
                    {
                        deferred_player_options_ack = dealer_ws_capture_pending_player_options(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack &&
                        !deferred_player_options_ack &&
                        !deferred_skip_ack
                    )
                    {
                        deferred_skip_ack = dealer_ws_capture_pending_skip(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack &&
                        !deferred_player_options_ack &&
                        !deferred_skip_ack &&
                        !deferred_play_track_ack
                    )
                    {
                        deferred_play_track_ack = dealer_ws_capture_pending_play_track(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack &&
                        !deferred_player_options_ack &&
                        !deferred_skip_ack &&
                        !deferred_play_track_ack &&
                        !deferred_add_to_queue_ack
                    )
                    {
                        deferred_add_to_queue_ack = dealer_ws_capture_pending_add_to_queue(
                            ctx,
                            payload_json,
                            key->valuestring
                        );
                    }

                    if (
                        !deferred_transfer_ack &&
                        !deferred_resume_ack &&
                        !deferred_pause_ack &&
                        !deferred_seek_ack &&
                        !deferred_player_options_ack &&
                        !deferred_skip_ack &&
                        !deferred_play_track_ack &&
                        !deferred_add_to_queue_ack
                    )
                    {
                        held_unsupported_context_ack =
                            dealer_ws_should_hold_unsupported_context_ack(payload_json);
                    }
                }

                free(payload_json);
            }
            else
            {
                log_warn("[DEALER CMD] Failed to decode player command payload.\n");
            }

            if (cJSON_IsString(key) && key->valuestring != NULL)
            {
                if (
                    !deferred_transfer_ack &&
                    !deferred_resume_ack &&
                    !deferred_pause_ack &&
                    !deferred_seek_ack &&
                    !deferred_player_options_ack &&
                    !deferred_skip_ack &&
                    !deferred_play_track_ack &&
                    !deferred_add_to_queue_ack &&
                    !held_unsupported_context_ack
                )
                {
                    if (dealer_ws_send_success_reply(ctx, key->valuestring) != 0)
                    {
                        cJSON_Delete(root);
                        return -1;
                    }
                }
            }
            else
            {
                log_warn("[DEALER WS] Player command request had no reply key.\n");
            }
        }
    }
    else if (strcmp(type->valuestring, "message") == 0)
    {
        cJSON* uri = cJSON_GetObjectItemCaseSensitive(root, "uri");

        if (cJSON_IsString(uri) && uri->valuestring != NULL)
        {
            log_info("[DEALER WS] Received Dealer message: uri=%s\n", uri->valuestring);

            if (strcmp(uri->valuestring, "hm://connect-state/v1/cluster") == 0)
            {
                dealer_ws_log_connect_cluster_update(root);
            }
            else if (strcmp(uri->valuestring, "hm://connect-state/v1/connect/volume") == 0)
            {
                dealer_ws_handle_connect_volume_update(ctx, root);
            }
            else if (strcmp(uri->valuestring, "hm://connect-state/v1/connect/logout") == 0)
            {
                dealer_ws_log_connect_logout_request(root);
            }
        }
    }

    cJSON_Delete(root);
    return 0;
}

int dealer_ws_update(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return 0;

    if (!ctx->connected || ctx->curl == NULL)
        return 0;

    if (dealer_ws_runtime_read_available(ctx) != 0)
        return -1;

    for (int i = 0; i < DEALER_RUNTIME_MAX_FRAMES_PER_UPDATE; i++)
    {
        dealer_ws_frame frame;
        int parse_result = dealer_ws_runtime_try_parse_frame(ctx, &frame);

        if (parse_result == 0)
            break;

        if (parse_result < 0)
            return -1;

        switch (frame.opcode)
        {
            case 0x1: /* Text */
            {
                log_info(
                    "[DEALER WS] Runtime text frame: %zu bytes\n",
                    frame.payload_len
                );

                if (!frame.fin)
                {
                    log_warn("[DEALER WS] Fragmented text frames are not handled yet.\n");
                }
                else if (
                    dealer_ws_handle_runtime_text_frame(
                        ctx,
                        (const char*)frame.payload,
                        frame.payload_len
                    ) != 0
                )
                {
                    dealer_ws_frame_destroy(&frame);
                    return -1;
                }

                dealer_ws_frame_destroy(&frame);
                break;
            }

            case 0x8: /* Close */
            {
                log_error("[DEALER WS] Dealer WebSocket closed during runtime.\n");
                ctx->connected = 0;
                ctx->awaiting_pong = 0;
                ctx->pong_deadline_tick = 0;
                dealer_ws_frame_destroy(&frame);
                return -1;
            }

            case 0x9: /* Ping */
            {
                log_info("[DEALER WS] Runtime WebSocket ping.\n");

                if (
                    dealer_ws_send_pong(
                        ctx,
                        frame.payload,
                        frame.payload_len
                    ) != 0
                )
                {
                    dealer_ws_frame_destroy(&frame);
                    return -1;
                }

                dealer_ws_frame_destroy(&frame);
                break;
            }

            case 0xA: /* Pong */
            {
                dealer_ws_mark_pong_received(ctx);
                dealer_ws_frame_destroy(&frame);
                break;
            }

            default:
            {
                log_info(
                    "[DEALER WS] Runtime ignoring WebSocket frame opcode=0x%02X, len=%zu\n",
                    frame.opcode,
                    frame.payload_len
                );

                dealer_ws_frame_destroy(&frame);
                break;
            }
        }
    }

    if (dealer_ws_update_heartbeat(ctx) != 0)
        return -1;

    return 0;
}

int dealer_ws_wait_for_connection_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->connected)
    {
        log_error("[DEALER WS] Cannot wait for connection ID before WebSocket is connected.\n");
        return -1;
    }

    log_info("[DEALER WS] Waiting for Spotify Connection ID message...\n");

    for (int i = 0; i < DEALER_CONNECTION_FRAME_ATTEMPTS; i++)
    {
        dealer_ws_frame frame;

        if (dealer_ws_read_frame(ctx, &frame) != 0)
            return -1;

        switch (frame.opcode)
        {
            case 0x1: /* Text */
            {
                log_info(
                    "[DEALER WS] Received text frame: %zu bytes\n",
                    frame.payload_len
                );

                int extract_result =
                    dealer_ws_extract_connection_id_from_json(
                        ctx,
                        (const char*)frame.payload
                    );

                dealer_ws_frame_destroy(&frame);

                if (extract_result == 1)
                    return 0;

                if (extract_result < 0)
                    return -1;

                break;
            }

            case 0x8: /* Close */
            {
                log_error("[DEALER WS] Dealer WebSocket closed before connection ID arrived.\n");
                ctx->connected = 0;
                ctx->awaiting_pong = 0;
                ctx->pong_deadline_tick = 0;
                dealer_ws_frame_destroy(&frame);
                return -1;
            }

            case 0x9: /* Ping */
            {
                log_info("[DEALER WS] Received WebSocket ping.\n");

                if (
                    dealer_ws_send_pong(
                        ctx,
                        frame.payload,
                        frame.payload_len
                    ) != 0
                )
                {
                    dealer_ws_frame_destroy(&frame);
                    return -1;
                }

                dealer_ws_frame_destroy(&frame);
                break;
            }

            case 0xA: /* Pong */
            {
                dealer_ws_mark_pong_received(ctx);
                dealer_ws_frame_destroy(&frame);
                break;
            }

            default:
            {
                log_info(
                    "[DEALER WS] Ignoring WebSocket frame opcode=0x%02X, len=%zu\n",
                    frame.opcode,
                    frame.payload_len
                );

                dealer_ws_frame_destroy(&frame);
                break;
            }
        }
    }

    log_error("[DEALER WS] Did not receive Spotify Connection ID within frame limit.\n");
    return -1;
}

const char* dealer_ws_get_connection_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return NULL;

    return ctx->connection_id;
}

int dealer_ws_has_pending_transfer(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_transfer;
}

uint32_t dealer_ws_get_pending_transfer_message_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_transfer)
        return 0;

    return ctx->pending_transfer_message_id;
}

const char* dealer_ws_get_pending_transfer_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_transfer)
        return NULL;

    return ctx->pending_transfer_sent_by_device_id;
}

const uint8_t* dealer_ws_get_pending_transfer_data(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_transfer)
        return NULL;

    return ctx->pending_transfer_data;
}

size_t dealer_ws_get_pending_transfer_data_len(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_transfer)
        return 0;

    return ctx->pending_transfer_data_len;
}

int dealer_ws_complete_pending_transfer_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_transfer ||
        ctx->pending_transfer_reply_key == NULL ||
        ctx->pending_transfer_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_transfer_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] Transfer ACK sent after Connect State update. message_id=%u\n",
        ctx->pending_transfer_message_id
    );

    dealer_ws_clear_pending_transfer(ctx);
    return 0;
}

void dealer_ws_clear_pending_transfer(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_transfer_reply_key);
    free(ctx->pending_transfer_sent_by_device_id);
    free(ctx->pending_transfer_data);

    ctx->pending_transfer_reply_key = NULL;
    ctx->pending_transfer_sent_by_device_id = NULL;
    ctx->pending_transfer_message_id = 0;
    ctx->pending_transfer_data = NULL;
    ctx->pending_transfer_data_len = 0;
    ctx->has_pending_transfer = 0;
}

int dealer_ws_has_pending_resume(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_resume;
}

uint32_t dealer_ws_get_pending_resume_message_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_resume)
        return 0;

    return ctx->pending_resume_message_id;
}

const char* dealer_ws_get_pending_resume_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_resume)
        return NULL;

    return ctx->pending_resume_sent_by_device_id;
}

int dealer_ws_complete_pending_resume_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_resume ||
        ctx->pending_resume_reply_key == NULL ||
        ctx->pending_resume_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_resume_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] Resume ACK sent after Connect State update. message_id=%u\n",
        ctx->pending_resume_message_id
    );

    dealer_ws_clear_pending_resume(ctx);
    return 0;
}

void dealer_ws_clear_pending_resume(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_resume_reply_key);
    free(ctx->pending_resume_sent_by_device_id);

    ctx->pending_resume_reply_key = NULL;
    ctx->pending_resume_sent_by_device_id = NULL;
    ctx->pending_resume_message_id = 0;
    ctx->has_pending_resume = 0;
}

int dealer_ws_has_pending_pause(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_pause;
}

uint32_t dealer_ws_get_pending_pause_message_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_pause)
        return 0;

    return ctx->pending_pause_message_id;
}

const char* dealer_ws_get_pending_pause_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_pause)
        return NULL;

    return ctx->pending_pause_sent_by_device_id;
}

int dealer_ws_complete_pending_pause_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_pause ||
        ctx->pending_pause_reply_key == NULL ||
        ctx->pending_pause_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_pause_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] Pause ACK sent after Connect State update. message_id=%u\n",
        ctx->pending_pause_message_id
    );

    dealer_ws_clear_pending_pause(ctx);
    return 0;
}

void dealer_ws_clear_pending_pause(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_pause_reply_key);
    free(ctx->pending_pause_sent_by_device_id);

    ctx->pending_pause_reply_key = NULL;
    ctx->pending_pause_sent_by_device_id = NULL;
    ctx->pending_pause_message_id = 0;
    ctx->has_pending_pause = 0;
}


int dealer_ws_has_pending_volume(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_volume;
}

int32_t dealer_ws_get_pending_volume_value(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_volume_value : 0;
}

uint32_t dealer_ws_get_pending_volume_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_volume_message_id : 0;
}

void dealer_ws_clear_pending_volume(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    ctx->has_pending_volume = 0;
    ctx->pending_volume_value = 0;
    ctx->pending_volume_message_id = 0;
}


int dealer_ws_has_pending_seek(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_seek;
}

uint32_t dealer_ws_get_pending_seek_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_seek_message_id : 0;
}

const char* dealer_ws_get_pending_seek_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_seek)
        return NULL;

    return ctx->pending_seek_sent_by_device_id;
}

int64_t dealer_ws_get_pending_seek_position_ms(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_seek_position_ms : 0;
}

int dealer_ws_complete_pending_seek_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_seek ||
        ctx->pending_seek_reply_key == NULL ||
        ctx->pending_seek_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_seek_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] F14 seek ACK sent after Connect State update. message_id=%u position_ms=%lld\n",
        ctx->pending_seek_message_id,
        (long long)ctx->pending_seek_position_ms
    );

    dealer_ws_clear_pending_seek(ctx);
    return 0;
}

void dealer_ws_clear_pending_seek(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_seek_reply_key);
    free(ctx->pending_seek_sent_by_device_id);

    ctx->pending_seek_reply_key = NULL;
    ctx->pending_seek_sent_by_device_id = NULL;
    ctx->pending_seek_message_id = 0;
    ctx->pending_seek_position_ms = 0;
    ctx->has_pending_seek = 0;
}

int dealer_ws_has_pending_player_options(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_player_options;
}

uint32_t dealer_ws_get_pending_player_options_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_message_id : 0;
}

const char* dealer_ws_get_pending_player_options_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_player_options)
        return NULL;

    return ctx->pending_player_options_sent_by_device_id;
}

int dealer_ws_get_pending_player_options_has_shuffle(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_has_shuffle : 0;
}

int dealer_ws_get_pending_player_options_shuffle(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_shuffle : 0;
}

int dealer_ws_get_pending_player_options_has_repeat_context(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_has_repeat_context : 0;
}

int dealer_ws_get_pending_player_options_repeat_context(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_repeat_context : 0;
}

int dealer_ws_get_pending_player_options_has_repeat_track(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_has_repeat_track : 0;
}

int dealer_ws_get_pending_player_options_repeat_track(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_player_options_repeat_track : 0;
}

int dealer_ws_complete_pending_player_options_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_player_options ||
        ctx->pending_player_options_reply_key == NULL ||
        ctx->pending_player_options_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_player_options_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] F14 player-options ACK sent after Connect State update. message_id=%u\n",
        ctx->pending_player_options_message_id
    );

    dealer_ws_clear_pending_player_options(ctx);
    return 0;
}

void dealer_ws_clear_pending_player_options(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_player_options_reply_key);
    free(ctx->pending_player_options_sent_by_device_id);

    ctx->pending_player_options_reply_key = NULL;
    ctx->pending_player_options_sent_by_device_id = NULL;
    ctx->pending_player_options_message_id = 0;
    ctx->pending_player_options_has_shuffle = 0;
    ctx->pending_player_options_shuffle = 0;
    ctx->pending_player_options_has_repeat_context = 0;
    ctx->pending_player_options_repeat_context = 0;
    ctx->pending_player_options_has_repeat_track = 0;
    ctx->pending_player_options_repeat_track = 0;
    ctx->has_pending_player_options = 0;
}

int dealer_ws_has_pending_skip(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_skip;
}

uint32_t dealer_ws_get_pending_skip_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_skip_message_id : 0;
}

const char* dealer_ws_get_pending_skip_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_skip)
        return NULL;

    return ctx->pending_skip_sent_by_device_id;
}

int dealer_ws_get_pending_skip_direction(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_skip_direction : 0;
}

int dealer_ws_get_pending_skip_allow_seeking(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_skip)
        return 1;

    /*
     * F32: Android distinguishes previous-button restart from album-art
     * swipe/back navigation with command.options.allow_seeking. Missing means
     * older clients did not tell us, so keep the restart-capable behavior.
     * Explicit false means: do not convert skip_prev into a seek to 0; move to
     * the previous context item.
     */
    if (!ctx->pending_skip_has_allow_seeking)
        return 1;

    return ctx->pending_skip_allow_seeking ? 1 : 0;
}

int dealer_ws_complete_pending_skip_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_skip ||
        ctx->pending_skip_reply_key == NULL ||
        ctx->pending_skip_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_skip_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] F15 %s ACK sent after Connect State update. message_id=%u\n",
        ctx->pending_skip_direction > 0 ? "skip_next" : "skip_prev",
        ctx->pending_skip_message_id
    );

    dealer_ws_clear_pending_skip(ctx);
    return 0;
}

void dealer_ws_clear_pending_skip(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_skip_reply_key);
    free(ctx->pending_skip_sent_by_device_id);

    ctx->pending_skip_reply_key = NULL;
    ctx->pending_skip_sent_by_device_id = NULL;
    ctx->pending_skip_message_id = 0;
    ctx->pending_skip_direction = 0;
    ctx->pending_skip_has_allow_seeking = 0;
    ctx->pending_skip_allow_seeking = 1;
    ctx->has_pending_skip = 0;
}

int dealer_ws_has_pending_play_track(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_play_track;
}

uint32_t dealer_ws_get_pending_play_track_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_play_track_message_id : 0;
}

const char* dealer_ws_get_pending_play_track_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_play_track)
        return NULL;

    return ctx->pending_play_track_sent_by_device_id;
}

const char* dealer_ws_get_pending_play_track_uri(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_play_track)
        return NULL;

    return ctx->pending_play_track_uri;
}

int dealer_ws_get_pending_play_track_has_index(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_play_track_has_index : 0;
}

int dealer_ws_get_pending_play_track_index(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_play_track_index : 0;
}

int dealer_ws_complete_pending_play_track_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_play_track ||
        ctx->pending_play_track_reply_key == NULL ||
        ctx->pending_play_track_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_play_track_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] F21 play/skip_to ACK sent after Connect State update. message_id=%u track_uri=%s\n",
        ctx->pending_play_track_message_id,
        ctx->pending_play_track_uri != NULL ? ctx->pending_play_track_uri : "<missing>"
    );

    dealer_ws_clear_pending_play_track(ctx);
    return 0;
}

void dealer_ws_clear_pending_play_track(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_play_track_reply_key);
    free(ctx->pending_play_track_sent_by_device_id);
    free(ctx->pending_play_track_uri);

    ctx->pending_play_track_reply_key = NULL;
    ctx->pending_play_track_sent_by_device_id = NULL;
    ctx->pending_play_track_uri = NULL;
    ctx->pending_play_track_message_id = 0;
    ctx->pending_play_track_has_index = 0;
    ctx->pending_play_track_index = 0;
    ctx->has_pending_play_track = 0;
}

int dealer_ws_has_pending_add_to_queue(dealer_ws_ctx* ctx)
{
    return ctx != NULL && ctx->has_pending_add_to_queue;
}

uint32_t dealer_ws_get_pending_add_to_queue_message_id(dealer_ws_ctx* ctx)
{
    return ctx != NULL ? ctx->pending_add_to_queue_message_id : 0;
}

const char* dealer_ws_get_pending_add_to_queue_sent_by_device_id(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_add_to_queue)
        return NULL;

    return ctx->pending_add_to_queue_sent_by_device_id;
}

const char* dealer_ws_get_pending_add_to_queue_track_uri(dealer_ws_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_pending_add_to_queue)
        return NULL;

    return ctx->pending_add_to_queue_track_uri;
}

int dealer_ws_complete_pending_add_to_queue_success(dealer_ws_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_pending_add_to_queue ||
        ctx->pending_add_to_queue_reply_key == NULL ||
        ctx->pending_add_to_queue_reply_key[0] == '\0'
    )
    {
        return -1;
    }

    if (dealer_ws_send_success_reply(ctx, ctx->pending_add_to_queue_reply_key) != 0)
        return -1;

    log_info(
        "[DEALER WS] F16 add_to_queue ACK sent after Connect State update. message_id=%u track_uri=%s\n",
        ctx->pending_add_to_queue_message_id,
        ctx->pending_add_to_queue_track_uri != NULL
            ? ctx->pending_add_to_queue_track_uri
            : "<missing>"
    );

    dealer_ws_clear_pending_add_to_queue(ctx);
    return 0;
}

void dealer_ws_clear_pending_add_to_queue(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->pending_add_to_queue_reply_key);
    free(ctx->pending_add_to_queue_sent_by_device_id);
    free(ctx->pending_add_to_queue_track_uri);

    ctx->pending_add_to_queue_reply_key = NULL;
    ctx->pending_add_to_queue_sent_by_device_id = NULL;
    ctx->pending_add_to_queue_message_id = 0;
    ctx->pending_add_to_queue_track_uri = NULL;
    ctx->has_pending_add_to_queue = 0;
}

void dealer_ws_destroy(dealer_ws_ctx* ctx)
{
    if (ctx == NULL)
        return;

    dealer_ws_clear_pending_transfer(ctx);
    dealer_ws_clear_pending_resume(ctx);
    dealer_ws_clear_pending_pause(ctx);
    dealer_ws_clear_pending_seek(ctx);
    dealer_ws_clear_pending_player_options(ctx);
    dealer_ws_clear_pending_skip(ctx);
    dealer_ws_clear_pending_play_track(ctx);
    dealer_ws_clear_pending_add_to_queue(ctx);

    if (ctx->curl != NULL)
    {
        curl_easy_cleanup(ctx->curl);
        ctx->curl = NULL;
    }

    if (ctx->access_token != NULL)
    {
        free(ctx->access_token);
        ctx->access_token = NULL;
    }

    if (ctx->connection_id != NULL)
    {
        free(ctx->connection_id);
        ctx->connection_id = NULL;
    }

    if (ctx->runtime_rx_buf != NULL)
    {
        free(ctx->runtime_rx_buf);
        ctx->runtime_rx_buf = NULL;
        ctx->runtime_rx_len = 0;
        ctx->runtime_rx_cap = 0;
    }

    free(ctx);
}