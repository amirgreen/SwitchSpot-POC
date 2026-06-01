#include "connect_state.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <switch.h>

#include "log.h"
#include "cJSON.h"

#include "proto/connect.pb-c.h"
#include "proto/devices.pb-c.h"
#include "proto/media.pb-c.h"
#include "proto/player.pb-c.h"

typedef struct {
    char* uri;
    char* uid;
} connect_state_resolved_context_track;

struct connect_state_ctx {
    char* device_id;
    char* device_name;
    char* session_id;
    uint64_t active_since_ms;
    int has_active_since_ms;

    /* F11: current Connect volume in Spotify's 0..65535 scale. */
    uint32_t cached_device_volume;

    /*
     * Lightweight cache of the last successfully parsed transfer payload.
     * It lets us publish a coherent follow-up PlayerState update when Spotify
     * immediately sends remote commands such as "resume" after takeover.
     */
    int has_cached_transfer_player;
    int64_t cached_playback_timestamp;
    int64_t cached_position_as_of_timestamp;
    double cached_playback_speed;
    int cached_is_playing;
    int cached_is_buffering;
    int cached_shuffling_context;
    int cached_repeating_context;
    int cached_repeating_track;
    char* cached_context_uri;
    char* cached_context_url;
    char* cached_current_track_uri;
    char* cached_current_track_uid;
    char* cached_current_session_uid;

    /*
     * F5: real track duration learned from metadata for the current cached
     * transferred track. Android's live scrubber needs a non-zero duration in
     * player-state updates while playback is running.
     */
    int64_t cached_current_track_duration_ms;
    int has_cached_current_track_duration;

    uint8_t* cached_transfer_data;
    size_t cached_transfer_data_len;

    /*
     * F4: persist the richer post-transfer context window so ordinary runtime
     * player-state notifications can stay full-state shaped, instead of
     * collapsing back to a thin transfer_data echo on resume/pause.
     */
    size_t cached_n_resolved_context_tracks;
    connect_state_resolved_context_track* cached_resolved_context_tracks;
    size_t cached_resolved_current_track_index;
    int cached_has_resolved_current_track_index;

    /*
     * F42: when shuffle is enabled locally, keep a copy of the original
     * resolved context order so turning shuffle off can restore the normal
     * playlist order as far as the transfer payload exposed it.
     */
    size_t cached_n_unshuffled_context_tracks;
    connect_state_resolved_context_track* cached_unshuffled_context_tracks;

    /*
     * F16: explicit queued tracks added through Dealer add_to_queue. Keep them
     * in front of the context-next window so controllers see queued items as
     * the immediate next playback candidates.
     */
    size_t cached_n_queue_tracks;
    connect_state_resolved_context_track* cached_queue_tracks;

    /*
     * librespot keeps last-command metadata in its mutable Connect state.
     * Preserve the last command too so scheduled runtime progress PUTs do not
     * lose that envelope context.
     */
    char* cached_last_command_sent_by_device_id;
    uint32_t cached_last_command_message_id;
    int cached_has_last_command;

    /*
     * F4 lightweight runtime progress publisher. 0 means no follow-up runtime
     * progress PUT is currently scheduled.
     */
    uint64_t cached_next_runtime_progress_due_ms;
};

typedef struct {
    uint8_t* data;
    size_t size;
} connect_state_http_buffer;

static char* connect_state_strdup(const char* source)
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

static char* connect_state_build_runtime_session_id(const char* device_id)
{
    const char* safe_device_id =
        device_id != NULL && device_id[0] != '\0' ? device_id : "device";
    unsigned long long startup_tick = (unsigned long long)armGetSystemTick();

    int needed = snprintf(
        NULL,
        0,
        "switchspot-%s-%016llx",
        safe_device_id,
        startup_tick
    );

    if (needed < 0)
        return NULL;

    char* session_id = malloc((size_t)needed + 1);

    if (session_id == NULL)
        return NULL;

    snprintf(
        session_id,
        (size_t)needed + 1,
        "switchspot-%s-%016llx",
        safe_device_id,
        startup_tick
    );

    return session_id;
}

static int64_t connect_state_project_cached_position_ms(
    const connect_state_ctx* ctx,
    uint64_t client_now_ms
);

static uint64_t connect_state_now_ms_with_delta(int32_t time_delta_seconds)
{
    int64_t corrected_seconds =
        (int64_t)time(NULL) + (int64_t)time_delta_seconds;

    if (corrected_seconds < 0)
        corrected_seconds = 0;

    return (uint64_t)corrected_seconds * 1000ULL;
}

static uint32_t connect_state_get_device_volume(connect_state_ctx* ctx)
{
    if (ctx == NULL || ctx->cached_device_volume > 65535U)
        return 32767U;

    return ctx->cached_device_volume;
}

static uint32_t connect_state_clamp_volume_i32(int32_t volume)
{
    if (volume < 0)
        return 0;

    if (volume > 65535)
        return 65535U;

    return (uint32_t)volume;
}


static void connect_state_clear_track_array(
    connect_state_resolved_context_track* tracks,
    size_t n_tracks
)
{
    if (tracks == NULL)
        return;

    for (size_t i = 0; i < n_tracks; ++i)
    {
        free(tracks[i].uri);
        free(tracks[i].uid);
    }

    free(tracks);
}

static connect_state_resolved_context_track* connect_state_clone_track_array(
    const connect_state_resolved_context_track* tracks,
    size_t n_tracks
)
{
    if (tracks == NULL || n_tracks == 0)
        return NULL;

    connect_state_resolved_context_track* copy = calloc(n_tracks, sizeof(*copy));

    if (copy == NULL)
        return NULL;

    for (size_t i = 0; i < n_tracks; ++i)
    {
        copy[i].uri = connect_state_strdup(tracks[i].uri);
        copy[i].uid = connect_state_strdup(tracks[i].uid);

        if (
            (tracks[i].uri != NULL && copy[i].uri == NULL) ||
            (tracks[i].uid != NULL && copy[i].uid == NULL)
        )
        {
            connect_state_clear_track_array(copy, n_tracks);
            return NULL;
        }
    }

    return copy;
}

static void connect_state_clear_cached_resolved_context_tracks(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return;

    connect_state_clear_track_array(
        ctx->cached_resolved_context_tracks,
        ctx->cached_n_resolved_context_tracks
    );

    ctx->cached_resolved_context_tracks = NULL;
    ctx->cached_n_resolved_context_tracks = 0;
    ctx->cached_resolved_current_track_index = 0;
    ctx->cached_has_resolved_current_track_index = 0;
}

static void connect_state_clear_cached_unshuffled_context_tracks(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return;

    connect_state_clear_track_array(
        ctx->cached_unshuffled_context_tracks,
        ctx->cached_n_unshuffled_context_tracks
    );

    ctx->cached_unshuffled_context_tracks = NULL;
    ctx->cached_n_unshuffled_context_tracks = 0;
}

static void connect_state_clear_cached_queue_tracks(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return;

    connect_state_clear_track_array(
        ctx->cached_queue_tracks,
        ctx->cached_n_queue_tracks
    );

    ctx->cached_queue_tracks = NULL;
    ctx->cached_n_queue_tracks = 0;
}

static void connect_state_swap_cached_context_tracks(
    connect_state_resolved_context_track* a,
    connect_state_resolved_context_track* b
)
{
    connect_state_resolved_context_track tmp = *a;
    *a = *b;
    *b = tmp;
}

static uint64_t connect_state_hash_u64(uint64_t hash, uint64_t value)
{
    for (size_t i = 0; i < sizeof(value); ++i)
    {
        hash ^= (uint8_t)(value & 0xffU);
        hash *= 1099511628211ULL;
        value >>= 8;
    }

    return hash;
}

static uint64_t connect_state_hash_string(uint64_t hash, const char* value)
{
    if (value == NULL)
        return hash;

    while (*value != '\0')
    {
        hash ^= (uint8_t)*value++;
        hash *= 1099511628211ULL;
    }

    return hash;
}

static uint64_t connect_state_shuffle_next_random(uint64_t* state)
{
    uint64_t x = *state;

    if (x == 0)
        x = 0x9e3779b97f4a7c15ULL;

    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;

    return x * 2685821657736338717ULL;
}

static int connect_state_snapshot_unshuffled_context_if_needed(
    connect_state_ctx* ctx
)
{
    if (ctx == NULL)
        return -1;

    if (ctx->cached_unshuffled_context_tracks != NULL)
        return 0;

    if (ctx->cached_resolved_context_tracks == NULL || ctx->cached_n_resolved_context_tracks == 0)
        return 0;

    connect_state_resolved_context_track* snapshot =
        connect_state_clone_track_array(
            ctx->cached_resolved_context_tracks,
            ctx->cached_n_resolved_context_tracks
        );

    if (snapshot == NULL)
        return -1;

    ctx->cached_unshuffled_context_tracks = snapshot;
    ctx->cached_n_unshuffled_context_tracks = ctx->cached_n_resolved_context_tracks;
    return 0;
}

static int connect_state_track_matches_cached_current(
    const connect_state_ctx* ctx,
    const connect_state_resolved_context_track* track
)
{
    if (ctx == NULL || track == NULL)
        return 0;

    if (
        ctx->cached_current_track_uid != NULL &&
        ctx->cached_current_track_uid[0] != '\0' &&
        track->uid != NULL &&
        strcmp(ctx->cached_current_track_uid, track->uid) == 0
    )
    {
        return 1;
    }

    return
        ctx->cached_current_track_uri != NULL &&
        track->uri != NULL &&
        strcmp(ctx->cached_current_track_uri, track->uri) == 0;
}

static int connect_state_find_cached_current_track_index(
    const connect_state_ctx* ctx,
    const connect_state_resolved_context_track* tracks,
    size_t n_tracks,
    size_t* out_index
)
{
    if (out_index != NULL)
        *out_index = 0;

    if (ctx == NULL || tracks == NULL || n_tracks == 0)
        return 0;

    for (size_t i = 0; i < n_tracks; ++i)
    {
        if (connect_state_track_matches_cached_current(ctx, &tracks[i]))
        {
            if (out_index != NULL)
                *out_index = i;
            return 1;
        }
    }

    return 0;
}

static int connect_state_shuffle_cached_context_after_current(
    connect_state_ctx* ctx,
    uint32_t message_id,
    uint64_t client_now_ms,
    const char* reason
)
{
    if (
        ctx == NULL ||
        !ctx->cached_has_resolved_current_track_index ||
        ctx->cached_resolved_context_tracks == NULL ||
        ctx->cached_n_resolved_context_tracks == 0 ||
        ctx->cached_resolved_current_track_index >= ctx->cached_n_resolved_context_tracks
    )
    {
        log_warn(
            "[CONNECT STATE] F42 cannot shuffle: no resolved context window cached.\n"
        );
        return 0;
    }

    size_t start = ctx->cached_resolved_current_track_index + 1;

    if (start + 1 >= ctx->cached_n_resolved_context_tracks)
    {
        log_info(
            "[CONNECT STATE] F42 shuffle skipped: not enough future context tracks. current_index=%zu total=%zu\n",
            ctx->cached_resolved_current_track_index,
            ctx->cached_n_resolved_context_tracks
        );
        return 0;
    }

    if (connect_state_snapshot_unshuffled_context_if_needed(ctx) != 0)
    {
        log_warn(
            "[CONNECT STATE] F42 could not snapshot context before shuffle; leaving order unchanged.\n"
        );
        return -1;
    }

    uint64_t seed = 14695981039346656037ULL;
    seed = connect_state_hash_string(seed, ctx->device_id);
    seed = connect_state_hash_string(seed, ctx->cached_context_uri);
    seed = connect_state_hash_string(seed, ctx->cached_current_track_uri);
    seed = connect_state_hash_u64(seed, client_now_ms);
    seed = connect_state_hash_u64(seed, message_id);

    if (seed == 0)
        seed = 0x9e3779b97f4a7c15ULL;

    size_t shuffled_count = ctx->cached_n_resolved_context_tracks - start;

    for (size_t i = ctx->cached_n_resolved_context_tracks - 1; i > start; --i)
    {
        size_t span = i - start + 1;
        size_t j = start + (size_t)(connect_state_shuffle_next_random(&seed) % span);

        if (j != i)
            connect_state_swap_cached_context_tracks(
                &ctx->cached_resolved_context_tracks[i],
                &ctx->cached_resolved_context_tracks[j]
            );
    }

    log_info(
        "[CONNECT STATE] F42 shuffled future context order: reason=%s current_index=%zu future_tracks=%zu total_tracks=%zu message_id=%u\n",
        reason != NULL ? reason : "<unknown>",
        ctx->cached_resolved_current_track_index,
        shuffled_count,
        ctx->cached_n_resolved_context_tracks,
        message_id
    );

    return 1;
}

static int connect_state_restore_unshuffled_context_order(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return -1;

    if (
        ctx->cached_unshuffled_context_tracks == NULL ||
        ctx->cached_n_unshuffled_context_tracks == 0
    )
    {
        log_info(
            "[CONNECT STATE] F42 shuffle disabled but no original context snapshot is available; keeping current order.\n"
        );
        return 0;
    }

    connect_state_resolved_context_track* restored_tracks =
        ctx->cached_unshuffled_context_tracks;
    size_t restored_count = ctx->cached_n_unshuffled_context_tracks;

    ctx->cached_unshuffled_context_tracks = NULL;
    ctx->cached_n_unshuffled_context_tracks = 0;

    connect_state_clear_cached_resolved_context_tracks(ctx);

    ctx->cached_resolved_context_tracks = restored_tracks;
    ctx->cached_n_resolved_context_tracks = restored_count;

    size_t current_index = 0;
    if (
        connect_state_find_cached_current_track_index(
            ctx,
            ctx->cached_resolved_context_tracks,
            ctx->cached_n_resolved_context_tracks,
            &current_index
        )
    )
    {
        ctx->cached_resolved_current_track_index = current_index;
        ctx->cached_has_resolved_current_track_index = 1;
    }
    else
    {
        ctx->cached_resolved_current_track_index = 0;
        ctx->cached_has_resolved_current_track_index = 0;
        log_warn(
            "[CONNECT STATE] F42 restored context order but could not locate current track; publishing without context index.\n"
        );
    }

    log_info(
        "[CONNECT STATE] F42 restored unshuffled context order: current_index=%zu total_tracks=%zu.\n",
        ctx->cached_resolved_current_track_index,
        ctx->cached_n_resolved_context_tracks
    );

    return 1;
}

static void connect_state_clear_cached_transfer_player(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return;

    free(ctx->cached_context_uri);
    free(ctx->cached_context_url);
    free(ctx->cached_current_track_uri);
    free(ctx->cached_current_track_uid);
    free(ctx->cached_current_session_uid);
    free(ctx->cached_transfer_data);
    free(ctx->cached_last_command_sent_by_device_id);
    connect_state_clear_cached_resolved_context_tracks(ctx);
    connect_state_clear_cached_unshuffled_context_tracks(ctx);
    connect_state_clear_cached_queue_tracks(ctx);

    ctx->cached_context_uri = NULL;
    ctx->cached_context_url = NULL;
    ctx->cached_current_track_uri = NULL;
    ctx->cached_current_track_uid = NULL;
    ctx->cached_current_session_uid = NULL;
    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;
    ctx->cached_transfer_data = NULL;
    ctx->cached_transfer_data_len = 0;
    ctx->cached_last_command_sent_by_device_id = NULL;
    ctx->cached_last_command_message_id = 0;
    ctx->cached_has_last_command = 0;
    ctx->cached_next_runtime_progress_due_ms = 0;
    ctx->has_cached_transfer_player = 0;
    ctx->cached_playback_timestamp = 0;
    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_playback_speed = 0.0;
    ctx->cached_is_playing = 0;
    ctx->cached_is_buffering = 0;
    ctx->cached_shuffling_context = 0;
    ctx->cached_repeating_context = 0;
    ctx->cached_repeating_track = 0;
}

static size_t connect_state_http_write_callback(
    void* contents,
    size_t size,
    size_t nmemb,
    void* userp
)
{
    size_t total_size = size * nmemb;
    connect_state_http_buffer* buffer = userp;

    uint8_t* grown = realloc(buffer->data, buffer->size + total_size + 1);

    if (grown == NULL)
    {
        log_error("[CONNECT STATE] Failed to grow HTTP response buffer.\n");
        return 0;
    }

    buffer->data = grown;
    memcpy(buffer->data + buffer->size, contents, total_size);
    buffer->size += total_size;
    buffer->data[buffer->size] = '\0';

    return total_size;
}

connect_state_ctx* connect_state_init(
    const char* device_id,
    const char* device_name
)
{
    if (device_id == NULL || device_name == NULL)
    {
        log_error("[CONNECT STATE] Missing device_id or device_name.\n");
        return NULL;
    }

    connect_state_ctx* ctx = calloc(1, sizeof(connect_state_ctx));

    if (ctx == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate context.\n");
        return NULL;
    }

    ctx->device_id = connect_state_strdup(device_id);
    ctx->device_name = connect_state_strdup(device_name);

    if (ctx->device_id == NULL || ctx->device_name == NULL)
    {
        log_error("[CONNECT STATE] Failed to copy device identity strings.\n");
        connect_state_destroy(ctx);
        return NULL;
    }

    ctx->session_id = connect_state_build_runtime_session_id(ctx->device_id);
    ctx->cached_device_volume = 32767;

    if (ctx->session_id == NULL)
    {
        log_error("[CONNECT STATE] Failed to create runtime player session_id.\n");
        connect_state_destroy(ctx);
        return NULL;
    }

    log_info("[CONNECT STATE] Initialized.\n");

    return ctx;
}

void connect_state_destroy(connect_state_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->device_id != NULL)
        free(ctx->device_id);

    if (ctx->device_name != NULL)
        free(ctx->device_name);

    if (ctx->session_id != NULL)
        free(ctx->session_id);

    connect_state_clear_cached_transfer_player(ctx);
    free(ctx);
}

const char* connect_state_get_cached_current_track_uri(connect_state_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_cached_transfer_player ||
        ctx->cached_current_track_uri == NULL ||
        ctx->cached_current_track_uri[0] == '\0'
    )
    {
        return NULL;
    }

    return ctx->cached_current_track_uri;
}

int connect_state_get_cached_is_playing(connect_state_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    return ctx->cached_is_playing ? 1 : 0;
}

int connect_state_get_cached_is_buffering(connect_state_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    return ctx->cached_is_buffering ? 1 : 0;
}

int connect_state_get_cached_shuffling_context(connect_state_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    return ctx->cached_shuffling_context ? 1 : 0;
}

int connect_state_get_cached_repeating_context(connect_state_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    return ctx->cached_repeating_context ? 1 : 0;
}

int connect_state_get_cached_repeating_track(connect_state_ctx* ctx)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    return ctx->cached_repeating_track ? 1 : 0;
}

int64_t connect_state_get_cached_current_track_duration_ms(connect_state_ctx* ctx)
{
    if (
        ctx == NULL ||
        !ctx->has_cached_current_track_duration ||
        ctx->cached_current_track_duration_ms <= 0
    )
    {
        return 0;
    }

    return ctx->cached_current_track_duration_ms;
}

static void connect_state_copy_preview_uri(char* dst, const char* src)
{
    if (dst == NULL)
        return;

    dst[0] = '\0';

    if (src == NULL || src[0] == '\0')
        return;

    strncpy(dst, src, CONNECT_STATE_QUEUE_PREVIEW_URI_MAX - 1);
    dst[CONNECT_STATE_QUEUE_PREVIEW_URI_MAX - 1] = '\0';
}

size_t connect_state_copy_up_next_preview(
    connect_state_ctx* ctx,
    char out_uris[][CONNECT_STATE_QUEUE_PREVIEW_URI_MAX],
    int out_from_queue[],
    size_t max_tracks
)
{
    if (out_uris == NULL || max_tracks == 0)
        return 0;

    for (size_t i = 0; i < max_tracks; ++i)
    {
        out_uris[i][0] = '\0';
        if (out_from_queue != NULL)
            out_from_queue[i] = 0;
    }

    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    size_t count = 0;

    for (size_t i = 0; i < ctx->cached_n_queue_tracks && count < max_tracks; ++i)
    {
        const char* uri = ctx->cached_queue_tracks != NULL
            ? ctx->cached_queue_tracks[i].uri
            : NULL;

        if (uri == NULL || uri[0] == '\0')
            continue;

        connect_state_copy_preview_uri(out_uris[count], uri);
        if (out_from_queue != NULL)
            out_from_queue[count] = 1;
        count++;
    }

    if (
        ctx->cached_has_resolved_current_track_index &&
        ctx->cached_resolved_context_tracks != NULL &&
        ctx->cached_n_resolved_context_tracks > 0
    )
    {
        size_t start = ctx->cached_resolved_current_track_index + 1;
        for (size_t i = start; i < ctx->cached_n_resolved_context_tracks && count < max_tracks; ++i)
        {
            const char* uri = ctx->cached_resolved_context_tracks[i].uri;

            if (uri == NULL || uri[0] == '\0')
                continue;

            connect_state_copy_preview_uri(out_uris[count], uri);
            if (out_from_queue != NULL)
                out_from_queue[count] = 0;
            count++;
        }
    }

    return count;
}

int64_t connect_state_get_cached_playback_position_ms(connect_state_ctx* ctx, int32_t time_delta_seconds)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    int64_t position_ms = connect_state_project_cached_position_ms(
        ctx,
        connect_state_now_ms_with_delta(time_delta_seconds)
    );

    if (position_ms < 0)
        position_ms = 0;

    if (
        ctx->has_cached_current_track_duration &&
        ctx->cached_current_track_duration_ms > 0 &&
        position_ms > ctx->cached_current_track_duration_ms
    )
    {
        position_ms = ctx->cached_current_track_duration_ms;
    }

    return position_ms;
}

int connect_state_cache_current_track_duration(
    connect_state_ctx* ctx,
    const char* track_uri,
    int64_t duration_ms
)
{
    if (
        ctx == NULL ||
        track_uri == NULL ||
        track_uri[0] == '\0' ||
        duration_ms <= 0 ||
        !ctx->has_cached_transfer_player ||
        ctx->cached_current_track_uri == NULL ||
        ctx->cached_current_track_uri[0] == '\0'
    )
    {
        log_warn(
            "[CONNECT STATE] F5 rejected metadata duration cache attempt: track_uri=%s duration_ms=%lld has_cached_player=%d\n",
            track_uri != NULL && track_uri[0] != '\0' ? track_uri : "<missing>",
            (long long)duration_ms,
            ctx != NULL && ctx->has_cached_transfer_player ? 1 : 0
        );
        return -1;
    }

    if (strcmp(track_uri, ctx->cached_current_track_uri) != 0)
    {
        /*
         * F22: rapid seek/skip/previous commands can leave older Mercury
         * duration lookups in flight. A stale duration reply is expected and
         * must not bubble up as a Mercury handler failure, otherwise the app
         * panics before the newer skip target metadata/audio request can finish.
         */
        log_warn(
            "[CONNECT STATE] F22 ignoring stale metadata duration as non-fatal. metadata_uri=%s active_uri=%s duration_ms=%lld\n",
            track_uri,
            ctx->cached_current_track_uri,
            (long long)duration_ms
        );
        return 0;
    }

    ctx->cached_current_track_duration_ms = duration_ms;
    ctx->has_cached_current_track_duration = 1;

    if (ctx->cached_is_playing)
    {
        /*
         * Metadata may resolve after a resume PUT already went out. Force the
         * next update loop to publish a fresh runtime player state that carries
         * the newly learned duration.
         */
        ctx->cached_next_runtime_progress_due_ms = 1;
    }

    log_info(
        "[CONNECT STATE] F5 cached current track duration: uri=%s duration_ms=%lld playing=%d runtime_refresh_armed=%d\n",
        ctx->cached_current_track_uri,
        (long long)ctx->cached_current_track_duration_ms,
        ctx->cached_is_playing ? 1 : 0,
        ctx->cached_is_playing ? 1 : 0
    );

    return 0;
}

int connect_state_apply_social_session_update(
    connect_state_ctx* ctx,
    const char* reason,
    const char* session_id,
    const char* host_active_device_id
)
{
    if (ctx == NULL)
    {
        log_warn(
            "[CONNECT STATE] F8 social session update ignored: missing Connect state context.\n"
        );
        return -1;
    }

    log_info(
        "[CONNECT STATE] F8 social session update: reason=%s host_active_device_id=%s local_device_id=%s current_session_id=%s incoming_session_id=%s\n",
        reason != NULL && reason[0] != '\0' ? reason : "<missing>",
        host_active_device_id != NULL && host_active_device_id[0] != '\0'
            ? "<present>"
            : "<missing>",
        ctx->device_id != NULL && ctx->device_id[0] != '\0'
            ? "<present>"
            : "<missing>",
        ctx->session_id != NULL && ctx->session_id[0] != '\0'
            ? "<present>"
            : "<missing>",
        session_id != NULL && session_id[0] != '\0'
            ? "<present>"
            : "<missing>"
    );

    if (
        session_id == NULL ||
        session_id[0] == '\0' ||
        host_active_device_id == NULL ||
        host_active_device_id[0] == '\0' ||
        ctx->device_id == NULL ||
        ctx->device_id[0] == '\0'
    )
    {
        return 0;
    }

    if (strcmp(host_active_device_id, ctx->device_id) != 0)
    {
        log_info(
            "[CONNECT STATE] F8 social session update belongs to another active host; keeping local session_id unchanged.\n"
        );
        return 0;
    }

    if (
        ctx->session_id != NULL &&
        strcmp(ctx->session_id, session_id) == 0
    )
    {
        log_info(
            "[CONNECT STATE] F8 social session_id already synchronized for active self.\n"
        );
        return 0;
    }

    char* copied_session_id = connect_state_strdup(session_id);

    if (copied_session_id == NULL)
    {
        log_error(
            "[CONNECT STATE] F8 failed to copy incoming social session_id.\n"
        );
        return -1;
    }

    free(ctx->session_id);
    ctx->session_id = copied_session_id;

    log_info(
        "[CONNECT STATE] F8 adopted social session_id for active self: %s\n",
        ctx->session_id
    );

    return 1;
}


static void connect_state_apply_cached_current_track_duration(
    connect_state_ctx* ctx,
    Spotify__Connectstate__PlayerState* player_state
)
{
    if (
        ctx == NULL ||
        player_state == NULL ||
        !ctx->has_cached_current_track_duration ||
        ctx->cached_current_track_duration_ms <= 0
    )
    {
        return;
    }

    player_state->duration = ctx->cached_current_track_duration_ms;
}

int connect_state_build_initial_put_state(
    connect_state_ctx* ctx,
    uint8_t** out_buf,
    size_t* out_len
)
{
    if (ctx == NULL || out_buf == NULL || out_len == NULL)
    {
        log_error("[CONNECT STATE] Invalid arguments while building PutStateRequest.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;

    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;

    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;

    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;

    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    player_state.session_id = ctx->session_id;
    player_state.is_system_initiated = 1;
    player_state.playback_speed = 1.0;

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 0;
    request.put_state_reason =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__NEW_DEVICE;
    request.message_id = 0;
    request.last_command_sent_by_device_id = "";
    request.last_command_message_id = 0;
    request.started_playing_at = 0;
    request.has_been_playing_for_ms = 0;
    request.client_side_timestamp = 0;
    request.only_write_player_state = 0;

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] Packed PutStateRequest size was zero.\n");
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate packed PutStateRequest.\n");
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] Packed size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );

        free(packed);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built initial PutStateRequest: %zu bytes\n",
        actual_size
    );

    return 0;
}

int connect_state_put_initial(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id
)
{
    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for initial PUT.\n");
        return -1;
    }

    if (country == NULL || country[0] == '\0')
    {
        country = "IL";
    }

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_initial_put_state(
            ctx,
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build initial PutStateRequest.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);

    log_info(
        "[CONNECT STATE] Sending initial Connect State PUT: %zu protobuf bytes\n",
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] PUT request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (response.data != NULL && response.size > 0)
        {
            log_info(
                "[CONNECT STATE] Response body: %s\n",
                (char*)response.data
            );
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected initial Connect State PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    log_info("[CONNECT STATE] Initial Connect State PUT accepted by Spotify.\n");

    return 0;
}


typedef struct {
    int has_playback_timestamp;
    int64_t playback_timestamp;
    int has_position_as_of_timestamp;
    int64_t position_as_of_timestamp;
    int has_playback_speed;
    double playback_speed;
    int has_is_paused;
    int is_paused;

    int has_shuffling_context;
    int shuffling_context;
    int has_repeating_context;
    int repeating_context;
    int has_repeating_track;
    int repeating_track;
    int has_options_playback_speed;
    float options_playback_speed;

    char* context_uri;
    char* context_url;
    char* current_track_uri;
    char* current_track_uid;
    char* current_session_uid;
    char* original_session_id;

    /* F2: librespot-shaped initial transfer semantics copied into PlayerState. */
    Spotify__Connectstate__ContextPlayerOptions* options_message;
    Spotify__Connectstate__PlayOrigin* play_origin;
    Spotify__Connectstate__Suppressions* suppressions;
    size_t n_context_metadata;
    Spotify__Connectstate__PlayerState__ContextMetadataEntry** context_metadata;

    /*
     * F3: keep the resolved context track window so we can publish a genuine
     * post-transfer finalized PlayerState, not just replay transfer_data.
     */
    size_t n_resolved_context_tracks;
    connect_state_resolved_context_track* resolved_context_tracks;
    size_t resolved_current_track_index;
    int has_resolved_current_track_index;

    size_t context_page_count;
    size_t context_track_count;
    size_t queue_payload_count;
    size_t queue_payload_total_bytes;
    int resolved_current_track_uri_from_context;
} connect_state_transfer_summary;

static void connect_state_transfer_summary_clear_resolved_context_tracks(
    connect_state_transfer_summary* summary
)
{
    if (summary == NULL)
        return;

    for (size_t i = 0; i < summary->n_resolved_context_tracks; ++i)
    {
        free(summary->resolved_context_tracks[i].uri);
        free(summary->resolved_context_tracks[i].uid);
    }

    free(summary->resolved_context_tracks);
    summary->resolved_context_tracks = NULL;
    summary->n_resolved_context_tracks = 0;
    summary->resolved_current_track_index = 0;
    summary->has_resolved_current_track_index = 0;
}

static void connect_state_transfer_summary_destroy(
    connect_state_transfer_summary* summary
)
{
    if (summary == NULL)
        return;

    free(summary->context_uri);
    free(summary->context_url);
    free(summary->current_track_uri);
    free(summary->current_track_uid);
    free(summary->current_session_uid);
    free(summary->original_session_id);
    connect_state_transfer_summary_clear_resolved_context_tracks(summary);

    if (summary->options_message != NULL)
        spotify__connectstate__context_player_options__free_unpacked(
            summary->options_message,
            NULL
        );

    if (summary->play_origin != NULL)
        spotify__connectstate__play_origin__free_unpacked(
            summary->play_origin,
            NULL
        );

    if (summary->suppressions != NULL)
        spotify__connectstate__suppressions__free_unpacked(
            summary->suppressions,
            NULL
        );

    for (size_t i = 0; i < summary->n_context_metadata; ++i)
    {
        Spotify__Connectstate__PlayerState__ContextMetadataEntry* entry =
            summary->context_metadata[i];

        if (entry != NULL)
        {
            free(entry->key);
            free(entry->value);
            free(entry);
        }
    }

    free(summary->context_metadata);
    memset(summary, 0, sizeof(*summary));
}

static void connect_state_normalize_transfer_timing(
    const connect_state_transfer_summary* summary,
    uint64_t client_now_ms,
    int64_t* out_timestamp_ms,
    int64_t* out_position_ms
)
{
    int64_t timestamp_ms =
        client_now_ms > (uint64_t)INT64_MAX
            ? INT64_MAX
            : (int64_t)client_now_ms;
    int64_t position_ms = 0;

    if (summary != NULL && summary->has_position_as_of_timestamp)
        position_ms = summary->position_as_of_timestamp;

    if (position_ms < 0)
        position_ms = 0;

    /*
     * TransferState timestamps from remote controllers can be stale or be in a
     * clock domain that does not line up with the corrected local "now". SwitchSpot
     * does not yet own a real playback clock, so advancing the transferred
     * position by (now - remote_timestamp) can push the progress bar to the end
     * of the track immediately. Rebase the timing marker to our corrected now,
     * but preserve the transferred position itself.
     */

    if (out_timestamp_ms != NULL)
        *out_timestamp_ms = timestamp_ms;

    if (out_position_ms != NULL)
        *out_position_ms = position_ms;
}

static int64_t connect_state_project_cached_position_ms(
    const connect_state_ctx* ctx,
    uint64_t client_now_ms
)
{
    if (ctx == NULL)
        return 0;

    int64_t position_ms = ctx->cached_position_as_of_timestamp;

    if (position_ms < 0)
        position_ms = 0;

    if (
        ctx->cached_is_playing &&
        !ctx->cached_is_buffering &&
        ctx->cached_playback_timestamp > 0 &&
        client_now_ms <= (uint64_t)INT64_MAX &&
        (int64_t)client_now_ms > ctx->cached_playback_timestamp
    )
    {
        int64_t elapsed_ms =
            (int64_t)client_now_ms - ctx->cached_playback_timestamp;

        if (position_ms > INT64_MAX - elapsed_ms)
            position_ms = INT64_MAX;
        else
            position_ms += elapsed_ms;
    }

    return position_ms;
}

static int connect_state_cache_transfer_summary(
    connect_state_ctx* ctx,
    const connect_state_transfer_summary* summary,
    uint64_t client_now_ms,
    const uint8_t* transfer_state_data,
    size_t transfer_state_data_len
)
{
    if (ctx == NULL || summary == NULL)
        return -1;

    char* context_uri = connect_state_strdup(summary->context_uri);
    char* context_url = connect_state_strdup(summary->context_url);
    char* track_uri = connect_state_strdup(summary->current_track_uri);
    char* track_uid = connect_state_strdup(summary->current_track_uid);
    char* session_uid = connect_state_strdup(summary->current_session_uid);
    uint8_t* transfer_data_copy = NULL;
    connect_state_resolved_context_track* resolved_tracks_copy = NULL;

    if (summary->n_resolved_context_tracks > 0)
    {
        resolved_tracks_copy = calloc(
            summary->n_resolved_context_tracks,
            sizeof(connect_state_resolved_context_track)
        );

        if (resolved_tracks_copy == NULL)
        {
            free(context_uri);
            free(context_url);
            free(track_uri);
            free(track_uid);
            free(session_uid);
            return -1;
        }

        for (size_t i = 0; i < summary->n_resolved_context_tracks; ++i)
        {
            resolved_tracks_copy[i].uri =
                connect_state_strdup(summary->resolved_context_tracks[i].uri);
            resolved_tracks_copy[i].uid =
                connect_state_strdup(summary->resolved_context_tracks[i].uid);

            if (
                (summary->resolved_context_tracks[i].uri != NULL &&
                    resolved_tracks_copy[i].uri == NULL) ||
                (summary->resolved_context_tracks[i].uid != NULL &&
                    resolved_tracks_copy[i].uid == NULL)
            )
            {
                for (size_t j = 0; j <= i; ++j)
                {
                    free(resolved_tracks_copy[j].uri);
                    free(resolved_tracks_copy[j].uid);
                }

                free(resolved_tracks_copy);
                free(context_uri);
                free(context_url);
                free(track_uri);
                free(track_uid);
                free(session_uid);
                return -1;
            }
        }
    }

    if (transfer_state_data != NULL && transfer_state_data_len > 0)
    {
        transfer_data_copy = malloc(transfer_state_data_len);

        if (transfer_data_copy != NULL)
            memcpy(transfer_data_copy, transfer_state_data, transfer_state_data_len);
    }

    if (
        (summary->context_uri != NULL && context_uri == NULL) ||
        (summary->context_url != NULL && context_url == NULL) ||
        (summary->current_track_uri != NULL && track_uri == NULL) ||
        (summary->current_track_uid != NULL && track_uid == NULL) ||
        (summary->current_session_uid != NULL && session_uid == NULL) ||
        (transfer_state_data != NULL && transfer_state_data_len > 0 && transfer_data_copy == NULL)
    )
    {
        free(context_uri);
        free(context_url);
        free(track_uri);
        free(track_uid);
        free(session_uid);
        free(transfer_data_copy);
        if (resolved_tracks_copy != NULL)
        {
            for (size_t i = 0; i < summary->n_resolved_context_tracks; ++i)
            {
                free(resolved_tracks_copy[i].uri);
                free(resolved_tracks_copy[i].uid);
            }
            free(resolved_tracks_copy);
        }
        return -1;
    }

    connect_state_clear_cached_transfer_player(ctx);

    ctx->cached_context_uri = context_uri;
    ctx->cached_context_url = context_url;
    ctx->cached_current_track_uri = track_uri;
    ctx->cached_current_track_uid = track_uid;
    ctx->cached_current_session_uid = session_uid;
    ctx->cached_transfer_data = transfer_data_copy;
    ctx->cached_transfer_data_len = transfer_state_data_len;
    ctx->cached_resolved_context_tracks = resolved_tracks_copy;
    ctx->cached_n_resolved_context_tracks = summary->n_resolved_context_tracks;
    ctx->cached_resolved_current_track_index = summary->resolved_current_track_index;
    ctx->cached_has_resolved_current_track_index =
        summary->has_resolved_current_track_index &&
        summary->resolved_current_track_index < summary->n_resolved_context_tracks;
    connect_state_normalize_transfer_timing(
        summary,
        client_now_ms,
        &ctx->cached_playback_timestamp,
        &ctx->cached_position_as_of_timestamp
    );
    ctx->cached_playback_speed =
        summary->has_playback_speed && summary->playback_speed != 0.0
            ? summary->playback_speed
            : 1.0;
    ctx->cached_is_playing =
        summary->has_is_paused ? !summary->is_paused : 0;
    ctx->cached_is_buffering =
        ctx->cached_is_playing && ctx->cached_position_as_of_timestamp > 1500
            ? 1
            : 0;
    if (ctx->cached_is_buffering)
    {
        log_info(
            "[CONNECT STATE] F32 cached transferred mid-track playback as buffering until local decoder catches up: position_ms=%lld.\n",
            (long long)ctx->cached_position_as_of_timestamp
        );
    }
    ctx->cached_shuffling_context =
        summary->has_shuffling_context ? summary->shuffling_context : 0;
    ctx->cached_repeating_context =
        summary->has_repeating_context ? summary->repeating_context : 0;
    ctx->cached_repeating_track =
        summary->has_repeating_track ? summary->repeating_track : 0;
    ctx->has_cached_transfer_player =
        ctx->cached_current_track_uri != NULL &&
        ctx->cached_current_track_uri[0] != '\0';

    if (ctx->cached_shuffling_context)
    {
        if (
            connect_state_shuffle_cached_context_after_current(
                ctx,
                0,
                client_now_ms,
                "F42 transfer shuffle"
            ) < 0
        )
        {
            log_warn(
                "[CONNECT STATE] F42 transfer shuffle requested but context order was not changed.\n"
            );
        }
    }

    log_info(
        "[CONNECT STATE] Cached transfer player for remote commands: track_uri=%s context_uri=%s timestamp_ms=%lld position_ms=%lld speed=%.3f is_playing=%d transfer_data_bytes=%zu resolved_tracks=%zu current_index=%zu has_current_index=%d\n",
        ctx->cached_current_track_uri != NULL ? ctx->cached_current_track_uri : "<missing>",
        ctx->cached_context_uri != NULL ? ctx->cached_context_uri : "<missing>",
        (long long)ctx->cached_playback_timestamp,
        (long long)ctx->cached_position_as_of_timestamp,
        ctx->cached_playback_speed,
        ctx->cached_is_playing ? 1 : 0,
        ctx->cached_transfer_data_len,
        ctx->cached_n_resolved_context_tracks,
        ctx->cached_resolved_current_track_index,
        ctx->cached_has_resolved_current_track_index ? 1 : 0
    );

    return ctx->has_cached_transfer_player ? 0 : -1;
}

static int connect_state_read_varint(
    const uint8_t* data,
    size_t data_len,
    size_t* offset,
    uint64_t* value
)
{
    if (data == NULL || offset == NULL || value == NULL)
        return -1;

    uint64_t result = 0;
    unsigned int shift = 0;

    while (*offset < data_len && shift <= 63)
    {
        uint8_t byte = data[(*offset)++];
        result |= ((uint64_t)(byte & 0x7F)) << shift;

        if ((byte & 0x80) == 0)
        {
            *value = result;
            return 0;
        }

        shift += 7;
    }

    return -1;
}

static int connect_state_skip_wire_value(
    const uint8_t* data,
    size_t data_len,
    size_t* offset,
    uint64_t wire_type
)
{
    uint64_t payload_len = 0;

    switch (wire_type)
    {
        case 0:
        {
            uint64_t ignored = 0;
            return connect_state_read_varint(data, data_len, offset, &ignored);
        }

        case 1:
            if (*offset + 8 > data_len)
                return -1;
            *offset += 8;
            return 0;

        case 2:
            if (connect_state_read_varint(data, data_len, offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - *offset)
                return -1;
            *offset += (size_t)payload_len;
            return 0;

        case 5:
            if (*offset + 4 > data_len)
                return -1;
            *offset += 4;
            return 0;

        default:
            return -1;
    }
}


typedef struct {
    uint8_t* data;
    size_t len;
    size_t cap;
} connect_state_wire_buffer;

static void connect_state_wire_buffer_destroy(connect_state_wire_buffer* buffer)
{
    if (buffer == NULL)
        return;

    free(buffer->data);
    memset(buffer, 0, sizeof(*buffer));
}

static int connect_state_wire_buffer_reserve(
    connect_state_wire_buffer* buffer,
    size_t additional_len
)
{
    if (buffer == NULL)
        return -1;

    if (additional_len > SIZE_MAX - buffer->len)
        return -1;

    size_t required_len = buffer->len + additional_len;

    if (required_len <= buffer->cap)
        return 0;

    size_t new_cap = buffer->cap != 0 ? buffer->cap : 64;

    while (new_cap < required_len)
    {
        if (new_cap > SIZE_MAX / 2)
        {
            new_cap = required_len;
            break;
        }

        new_cap *= 2;
    }

    uint8_t* grown = realloc(buffer->data, new_cap);

    if (grown == NULL)
        return -1;

    buffer->data = grown;
    buffer->cap = new_cap;
    return 0;
}

static int connect_state_wire_buffer_append(
    connect_state_wire_buffer* buffer,
    const void* data,
    size_t data_len
)
{
    if (buffer == NULL || (data == NULL && data_len > 0))
        return -1;

    if (connect_state_wire_buffer_reserve(buffer, data_len) != 0)
        return -1;

    if (data_len > 0)
        memcpy(buffer->data + buffer->len, data, data_len);

    buffer->len += data_len;
    return 0;
}

static int connect_state_wire_buffer_append_u8(
    connect_state_wire_buffer* buffer,
    uint8_t value
)
{
    return connect_state_wire_buffer_append(buffer, &value, sizeof(value));
}

static int connect_state_wire_buffer_append_varint(
    connect_state_wire_buffer* buffer,
    uint64_t value
)
{
    do
    {
        uint8_t byte = (uint8_t)(value & 0x7F);
        value >>= 7;

        if (value != 0)
            byte |= 0x80;

        if (connect_state_wire_buffer_append_u8(buffer, byte) != 0)
            return -1;
    }
    while (value != 0);

    return 0;
}

static int connect_state_wire_buffer_append_key(
    connect_state_wire_buffer* buffer,
    uint64_t field_number,
    uint64_t wire_type
)
{
    return connect_state_wire_buffer_append_varint(
        buffer,
        (field_number << 3) | wire_type
    );
}

static int connect_state_wire_buffer_append_fixed64_double(
    connect_state_wire_buffer* buffer,
    double value
)
{
    return connect_state_wire_buffer_append(buffer, &value, sizeof(value));
}

static int connect_state_rewrite_transfer_playback_payload(
    const uint8_t* playback_data,
    size_t playback_data_len,
    int64_t timestamp_ms,
    int64_t position_ms,
    double playback_speed,
    int is_paused,
    uint8_t** out_data,
    size_t* out_len
)
{
    if (
        playback_data == NULL ||
        out_data == NULL ||
        out_len == NULL
    )
    {
        return -1;
    }

    *out_data = NULL;
    *out_len = 0;

    if (timestamp_ms < 0)
        timestamp_ms = 0;

    if (position_ms < 0)
        position_ms = 0;

    connect_state_wire_buffer rebuilt = {0};

    if (
        connect_state_wire_buffer_append_key(&rebuilt, 1, 0) != 0 ||
        connect_state_wire_buffer_append_varint(&rebuilt, (uint64_t)timestamp_ms) != 0 ||
        connect_state_wire_buffer_append_key(&rebuilt, 2, 0) != 0 ||
        connect_state_wire_buffer_append_varint(&rebuilt, (uint64_t)position_ms) != 0 ||
        connect_state_wire_buffer_append_key(&rebuilt, 3, 1) != 0 ||
        connect_state_wire_buffer_append_fixed64_double(&rebuilt, playback_speed) != 0 ||
        connect_state_wire_buffer_append_key(&rebuilt, 4, 0) != 0 ||
        connect_state_wire_buffer_append_varint(&rebuilt, is_paused ? 1 : 0) != 0
    )
    {
        connect_state_wire_buffer_destroy(&rebuilt);
        return -1;
    }

    size_t offset = 0;

    while (offset < playback_data_len)
    {
        size_t field_start = offset;
        uint64_t key = 0;

        if (connect_state_read_varint(playback_data, playback_data_len, &offset, &key) != 0)
        {
            connect_state_wire_buffer_destroy(&rebuilt);
            return -1;
        }

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (connect_state_skip_wire_value(playback_data, playback_data_len, &offset, wire_type) != 0)
        {
            connect_state_wire_buffer_destroy(&rebuilt);
            return -1;
        }

        int replaces_known_playback_value =
            (field_number == 1 && wire_type == 0) ||
            (field_number == 2 && wire_type == 0) ||
            (field_number == 3 && wire_type == 1) ||
            (field_number == 4 && wire_type == 0);

        if (!replaces_known_playback_value)
        {
            if (
                connect_state_wire_buffer_append(
                    &rebuilt,
                    playback_data + field_start,
                    offset - field_start
                ) != 0
            )
            {
                connect_state_wire_buffer_destroy(&rebuilt);
                return -1;
            }
        }
    }

    *out_data = rebuilt.data;
    *out_len = rebuilt.len;
    return 0;
}

static int connect_state_rewrite_cached_transfer_data_playback(
    connect_state_ctx* ctx,
    int64_t timestamp_ms,
    int64_t position_ms,
    double playback_speed,
    int is_paused
)
{
    if (ctx == NULL)
        return -1;

    if (ctx->cached_transfer_data == NULL || ctx->cached_transfer_data_len == 0)
        return 0;

    connect_state_wire_buffer rebuilt = {0};
    size_t offset = 0;
    size_t playback_rewrites = 0;

    while (offset < ctx->cached_transfer_data_len)
    {
        size_t field_start = offset;
        uint64_t key = 0;

        if (
            connect_state_read_varint(
                ctx->cached_transfer_data,
                ctx->cached_transfer_data_len,
                &offset,
                &key
            ) != 0
        )
        {
            connect_state_wire_buffer_destroy(&rebuilt);
            return -1;
        }

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 2 && wire_type == 2)
        {
            uint64_t playback_payload_len = 0;

            if (
                connect_state_read_varint(
                    ctx->cached_transfer_data,
                    ctx->cached_transfer_data_len,
                    &offset,
                    &playback_payload_len
                ) != 0 ||
                playback_payload_len > ctx->cached_transfer_data_len - offset
            )
            {
                connect_state_wire_buffer_destroy(&rebuilt);
                return -1;
            }

            uint8_t* rewritten_playback = NULL;
            size_t rewritten_playback_len = 0;

            if (
                connect_state_rewrite_transfer_playback_payload(
                    ctx->cached_transfer_data + offset,
                    (size_t)playback_payload_len,
                    timestamp_ms,
                    position_ms,
                    playback_speed,
                    is_paused,
                    &rewritten_playback,
                    &rewritten_playback_len
                ) != 0 ||
                connect_state_wire_buffer_append_key(&rebuilt, 2, 2) != 0 ||
                connect_state_wire_buffer_append_varint(
                    &rebuilt,
                    rewritten_playback_len
                ) != 0 ||
                connect_state_wire_buffer_append(
                    &rebuilt,
                    rewritten_playback,
                    rewritten_playback_len
                ) != 0
            )
            {
                free(rewritten_playback);
                connect_state_wire_buffer_destroy(&rebuilt);
                return -1;
            }

            free(rewritten_playback);
            offset += (size_t)playback_payload_len;
            playback_rewrites++;
        }
        else
        {
            if (
                connect_state_skip_wire_value(
                    ctx->cached_transfer_data,
                    ctx->cached_transfer_data_len,
                    &offset,
                    wire_type
                ) != 0 ||
                connect_state_wire_buffer_append(
                    &rebuilt,
                    ctx->cached_transfer_data + field_start,
                    offset - field_start
                ) != 0
            )
            {
                connect_state_wire_buffer_destroy(&rebuilt);
                return -1;
            }
        }
    }

    if (playback_rewrites == 0)
    {
        connect_state_wire_buffer_destroy(&rebuilt);
        return -1;
    }

    free(ctx->cached_transfer_data);
    ctx->cached_transfer_data = rebuilt.data;
    ctx->cached_transfer_data_len = rebuilt.len;

    log_info(
        "[CONNECT STATE] Rewrote cached transfer_data playback: timestamp_ms=%lld position_ms=%lld speed=%.3f paused=%d transfer_data_bytes=%zu\n",
        (long long)timestamp_ms,
        (long long)position_ms,
        playback_speed,
        is_paused ? 1 : 0,
        ctx->cached_transfer_data_len
    );

    return 0;
}

static int connect_state_copy_wire_string(
    const uint8_t* data,
    size_t data_len,
    char** out_text
)
{
    if (data == NULL || out_text == NULL)
        return -1;

    char* copy = malloc(data_len + 1);

    if (copy == NULL)
        return -1;

    if (data_len > 0)
        memcpy(copy, data, data_len);

    copy[data_len] = '\0';
    free(*out_text);
    *out_text = copy;
    return 0;
}

static int connect_state_parse_transfer_context_metadata_entry(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    if (data == NULL || summary == NULL)
        return -1;

    char* key_text = NULL;
    char* value_text = NULL;
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            goto fail;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                goto fail;
            if (payload_len > data_len - offset)
                goto fail;

            char** out_text = field_number == 1 ? &key_text : &value_text;
            if (
                connect_state_copy_wire_string(
                    data + offset,
                    (size_t)payload_len,
                    out_text
                ) != 0
            )
            {
                goto fail;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            goto fail;
        }
    }

    if (key_text == NULL)
        key_text = connect_state_strdup("");

    if (value_text == NULL)
        value_text = connect_state_strdup("");

    if (key_text == NULL || value_text == NULL)
        goto fail;

    Spotify__Connectstate__PlayerState__ContextMetadataEntry* entry =
        malloc(sizeof(*entry));

    if (entry == NULL)
        goto fail;

    spotify__connectstate__player_state__context_metadata_entry__init(entry);
    entry->key = key_text;
    entry->value = value_text;

    Spotify__Connectstate__PlayerState__ContextMetadataEntry** grown =
        realloc(
            summary->context_metadata,
            sizeof(*grown) * (summary->n_context_metadata + 1)
        );

    if (grown == NULL)
    {
        free(entry);
        goto fail;
    }

    summary->context_metadata = grown;
    summary->context_metadata[summary->n_context_metadata++] = entry;
    return 0;

fail:
    free(key_text);
    free(value_text);
    return -1;
}

static int connect_state_parse_transfer_context_track(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            char** out_text =
                field_number == 1
                    ? &summary->current_track_uri
                    : &summary->current_track_uid;

            if (
                connect_state_copy_wire_string(
                    data + offset,
                    (size_t)payload_len,
                    out_text
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_context_track_candidate(
    const uint8_t* data,
    size_t data_len,
    char** out_uri,
    char** out_uid
)
{
    if (data == NULL || out_uri == NULL || out_uid == NULL)
        return -1;

    *out_uri = NULL;
    *out_uid = NULL;

    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            goto fail;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                goto fail;
            if (payload_len > data_len - offset)
                goto fail;

            char** out_text = field_number == 1 ? out_uri : out_uid;
            if (
                connect_state_copy_wire_string(
                    data + offset,
                    (size_t)payload_len,
                    out_text
                ) != 0
            )
            {
                goto fail;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            goto fail;
        }
    }

    return 0;

fail:
    free(*out_uri);
    free(*out_uid);
    *out_uri = NULL;
    *out_uid = NULL;
    return -1;
}

static void connect_state_try_resolve_current_track_uri_from_context(
    connect_state_transfer_summary* summary,
    const char* candidate_uri,
    const char* candidate_uid
)
{
    if (
        summary == NULL ||
        candidate_uri == NULL ||
        candidate_uri[0] == '\0' ||
        candidate_uid == NULL ||
        candidate_uid[0] == '\0'
    )
    {
        return;
    }

    const char* expected_uid = NULL;

    if (summary->current_track_uid != NULL && summary->current_track_uid[0] != '\0')
        expected_uid = summary->current_track_uid;
    else if (summary->current_session_uid != NULL && summary->current_session_uid[0] != '\0')
        expected_uid = summary->current_session_uid;

    if (expected_uid == NULL || strcmp(candidate_uid, expected_uid) != 0)
        return;

    if (summary->current_track_uri == NULL || summary->current_track_uri[0] == '\0')
    {
        if (connect_state_copy_wire_string(
                (const uint8_t*)candidate_uri,
                strlen(candidate_uri),
                &summary->current_track_uri
            ) == 0)
        {
            summary->resolved_current_track_uri_from_context = 1;
        }
    }
}


static int connect_state_resolved_context_track_is_current(
    const connect_state_transfer_summary* summary,
    const char* candidate_uri,
    const char* candidate_uid
)
{
    if (summary == NULL)
        return 0;

    const char* expected_uid = NULL;

    if (summary->current_track_uid != NULL && summary->current_track_uid[0] != '\0')
        expected_uid = summary->current_track_uid;
    else if (summary->current_session_uid != NULL && summary->current_session_uid[0] != '\0')
        expected_uid = summary->current_session_uid;

    if (
        expected_uid != NULL &&
        candidate_uid != NULL &&
        candidate_uid[0] != '\0' &&
        strcmp(candidate_uid, expected_uid) == 0
    )
    {
        return 1;
    }

    if (
        summary->current_track_uri != NULL &&
        summary->current_track_uri[0] != '\0' &&
        candidate_uri != NULL &&
        candidate_uri[0] != '\0' &&
        strcmp(candidate_uri, summary->current_track_uri) == 0
    )
    {
        return 1;
    }

    return 0;
}

static int connect_state_append_resolved_context_track(
    connect_state_transfer_summary* summary,
    const char* uri,
    const char* uid
)
{
    if (
        summary == NULL ||
        uri == NULL ||
        uri[0] == '\0' ||
        uid == NULL ||
        uid[0] == '\0'
    )
    {
        return -1;
    }

    char* uri_copy = connect_state_strdup(uri);
    char* uid_copy = connect_state_strdup(uid);

    if (uri_copy == NULL || uid_copy == NULL)
    {
        free(uri_copy);
        free(uid_copy);
        return -1;
    }

    connect_state_resolved_context_track* grown =
        realloc(
            summary->resolved_context_tracks,
            sizeof(*grown) * (summary->n_resolved_context_tracks + 1)
        );

    if (grown == NULL)
    {
        free(uri_copy);
        free(uid_copy);
        return -1;
    }

    summary->resolved_context_tracks = grown;

    size_t new_index = summary->n_resolved_context_tracks;
    summary->resolved_context_tracks[new_index].uri = uri_copy;
    summary->resolved_context_tracks[new_index].uid = uid_copy;
    summary->n_resolved_context_tracks += 1;

    if (
        !summary->has_resolved_current_track_index &&
        connect_state_resolved_context_track_is_current(summary, uri, uid)
    )
    {
        summary->resolved_current_track_index = new_index;
        summary->has_resolved_current_track_index = 1;
    }

    return 0;
}

static int connect_state_parse_transfer_context_page(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    if (data == NULL || summary == NULL)
        return -1;

    summary->context_page_count += 1;

    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 4 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            char* candidate_uri = NULL;
            char* candidate_uid = NULL;

            if (
                connect_state_parse_transfer_context_track_candidate(
                    data + offset,
                    (size_t)payload_len,
                    &candidate_uri,
                    &candidate_uid
                ) != 0
            )
            {
                free(candidate_uri);
                free(candidate_uid);
                return -1;
            }

            summary->context_track_count += 1;
            connect_state_try_resolve_current_track_uri_from_context(
                summary,
                candidate_uri,
                candidate_uid
            );

            if (
                connect_state_append_resolved_context_track(
                    summary,
                    candidate_uri,
                    candidate_uid
                ) != 0
            )
            {
                free(candidate_uri);
                free(candidate_uid);
                return -1;
            }

            free(candidate_uri);
            free(candidate_uid);
            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_context(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            char** out_text =
                field_number == 1
                    ? &summary->context_uri
                    : &summary->context_url;

            if (
                connect_state_copy_wire_string(
                    data + offset,
                    (size_t)payload_len,
                    out_text
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (field_number == 3 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            if (
                connect_state_parse_transfer_context_metadata_entry(
                    data + offset,
                    (size_t)payload_len,
                    summary
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (field_number == 5 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            if (
                connect_state_parse_transfer_context_page(
                    data + offset,
                    (size_t)payload_len,
                    summary
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_session(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 5) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            if (field_number == 1)
            {
                Spotify__Connectstate__PlayOrigin* play_origin =
                    spotify__connectstate__play_origin__unpack(
                        NULL,
                        (size_t)payload_len,
                        data + offset
                    );

                if (play_origin == NULL)
                    return -1;

                if (summary->play_origin != NULL)
                    spotify__connectstate__play_origin__free_unpacked(
                        summary->play_origin,
                        NULL
                    );

                summary->play_origin = play_origin;
            }
            else
            {
                Spotify__Connectstate__Suppressions* suppressions =
                    spotify__connectstate__suppressions__unpack(
                        NULL,
                        (size_t)payload_len,
                        data + offset
                    );

                if (suppressions == NULL)
                    return -1;

                if (summary->suppressions != NULL)
                    spotify__connectstate__suppressions__free_unpacked(
                        summary->suppressions,
                        NULL
                    );

                summary->suppressions = suppressions;
            }

            offset += (size_t)payload_len;
        }
        else if (field_number == 2 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            if (
                connect_state_parse_transfer_context(
                    data + offset,
                    (size_t)payload_len,
                    summary
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if ((field_number == 3 || field_number == 9) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            char** out_text =
                field_number == 3
                    ? &summary->current_session_uid
                    : &summary->original_session_id;

            if (
                connect_state_copy_wire_string(
                    data + offset,
                    (size_t)payload_len,
                    out_text
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_options(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2 || field_number == 3) && wire_type == 0)
        {
            uint64_t value = 0;
            if (connect_state_read_varint(data, data_len, &offset, &value) != 0)
                return -1;

            if (field_number == 1)
            {
                summary->shuffling_context = value ? 1 : 0;
                summary->has_shuffling_context = 1;
            }
            else if (field_number == 2)
            {
                summary->repeating_context = value ? 1 : 0;
                summary->has_repeating_context = 1;
            }
            else
            {
                summary->repeating_track = value ? 1 : 0;
                summary->has_repeating_track = 1;
            }
        }
        else if (field_number == 4 && wire_type == 5)
        {
            if (offset + sizeof(float) > data_len)
                return -1;

            float playback_speed = 0.0f;
            memcpy(&playback_speed, data + offset, sizeof(playback_speed));
            offset += sizeof(playback_speed);
            summary->options_playback_speed = playback_speed;
            summary->has_options_playback_speed = 1;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_playback(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            return -1;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if (field_number == 1 && wire_type == 0)
        {
            uint64_t value = 0;
            if (connect_state_read_varint(data, data_len, &offset, &value) != 0)
                return -1;
            summary->playback_timestamp = (int64_t)value;
            summary->has_playback_timestamp = 1;
        }
        else if (field_number == 2 && wire_type == 0)
        {
            uint64_t value = 0;
            if (connect_state_read_varint(data, data_len, &offset, &value) != 0)
                return -1;
            summary->position_as_of_timestamp = (int64_t)value;
            summary->has_position_as_of_timestamp = 1;
        }
        else if (field_number == 3 && wire_type == 1)
        {
            if (offset + 8 > data_len)
                return -1;

            double playback_speed = 0.0;
            memcpy(&playback_speed, data + offset, sizeof(playback_speed));
            offset += 8;
            summary->playback_speed = playback_speed;
            summary->has_playback_speed = 1;
        }
        else if (field_number == 4 && wire_type == 0)
        {
            uint64_t value = 0;
            if (connect_state_read_varint(data, data_len, &offset, &value) != 0)
                return -1;
            summary->is_paused = value ? 1 : 0;
            summary->has_is_paused = 1;
        }
        else if (field_number == 5 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                return -1;
            if (payload_len > data_len - offset)
                return -1;

            if (
                connect_state_parse_transfer_context_track(
                    data + offset,
                    (size_t)payload_len,
                    summary
                ) != 0
            )
            {
                return -1;
            }

            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static int connect_state_parse_transfer_state_summary(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary
)
{
    if (data == NULL || data_len == 0 || summary == NULL)
        return -1;

    memset(summary, 0, sizeof(*summary));

    size_t offset = 0;

    while (offset < data_len)
    {
        uint64_t key = 0;
        if (connect_state_read_varint(data, data_len, &offset, &key) != 0)
            goto fail;

        uint64_t field_number = key >> 3;
        uint64_t wire_type = key & 0x07;

        if ((field_number == 1 || field_number == 2 || field_number == 3) && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                goto fail;
            if (payload_len > data_len - offset)
                goto fail;

            int parse_result = 0;
            if (field_number == 1)
            {
                parse_result = connect_state_parse_transfer_options(
                    data + offset,
                    (size_t)payload_len,
                    summary
                );

                if (parse_result == 0)
                {
                    Spotify__Connectstate__ContextPlayerOptions* options_message =
                        spotify__connectstate__context_player_options__unpack(
                            NULL,
                            (size_t)payload_len,
                            data + offset
                        );

                    if (options_message == NULL)
                    {
                        parse_result = -1;
                    }
                    else
                    {
                        if (summary->options_message != NULL)
                            spotify__connectstate__context_player_options__free_unpacked(
                                summary->options_message,
                                NULL
                            );

                        summary->options_message = options_message;
                    }
                }
            }
            else if (field_number == 2)
            {
                parse_result = connect_state_parse_transfer_playback(
                    data + offset,
                    (size_t)payload_len,
                    summary
                );
            }
            else
            {
                parse_result = connect_state_parse_transfer_session(
                    data + offset,
                    (size_t)payload_len,
                    summary
                );
            }

            if (parse_result != 0)
                goto fail;

            offset += (size_t)payload_len;
        }
        else if (field_number == 4 && wire_type == 2)
        {
            uint64_t payload_len = 0;
            if (connect_state_read_varint(data, data_len, &offset, &payload_len) != 0)
                goto fail;
            if (payload_len > data_len - offset)
                goto fail;

            summary->queue_payload_count += 1;
            summary->queue_payload_total_bytes += (size_t)payload_len;
            offset += (size_t)payload_len;
        }
        else if (connect_state_skip_wire_value(data, data_len, &offset, wire_type) != 0)
        {
            goto fail;
        }
    }

    log_info(
        "[CONNECT TRANSFER] parsed transfer state: context_uri=%s context_url=%s track_uri=%s track_uid=%s session_uid=%s original_session_id=%s\n",
        summary->context_uri != NULL ? summary->context_uri : "<missing>",
        summary->context_url != NULL ? summary->context_url : "<missing>",
        summary->current_track_uri != NULL ? summary->current_track_uri : "<missing>",
        summary->current_track_uid != NULL ? summary->current_track_uid : "<missing>",
        summary->current_session_uid != NULL ? summary->current_session_uid : "<missing>",
        summary->original_session_id != NULL ? summary->original_session_id : "<missing>"
    );
    log_info(
        "[CONNECT TRANSFER] playback: timestamp=%lld position_ms=%lld speed=%.3f paused=%d options_shuffle=%d options_repeat_context=%d options_repeat_track=%d options_speed=%.3f\n",
        (long long)(summary->has_playback_timestamp ? summary->playback_timestamp : 0),
        (long long)(summary->has_position_as_of_timestamp ? summary->position_as_of_timestamp : 0),
        summary->has_playback_speed ? summary->playback_speed : 0.0,
        summary->has_is_paused ? summary->is_paused : -1,
        summary->has_shuffling_context ? summary->shuffling_context : -1,
        summary->has_repeating_context ? summary->repeating_context : -1,
        summary->has_repeating_track ? summary->repeating_track : -1,
        summary->has_options_playback_speed ? summary->options_playback_speed : 0.0f
    );
    log_info(
        "[CONNECT TRANSFER] context scan: pages=%zu tracks=%zu resolved_track_uri_from_context=%d resolved_track_uri=%s\n",
        summary->context_page_count,
        summary->context_track_count,
        summary->resolved_current_track_uri_from_context ? 1 : 0,
        summary->current_track_uri != NULL && summary->current_track_uri[0] != '\0'
            ? summary->current_track_uri
            : "<missing>"
    );
    log_info(
        "[CONNECT TRANSFER] queue scan: payloads=%zu payload_bytes=%zu\n",
        summary->queue_payload_count,
        summary->queue_payload_total_bytes
    );

    return 0;

fail:
    connect_state_transfer_summary_destroy(summary);
    log_warn("[CONNECT TRANSFER] Failed to parse transfer state summary; falling back to placeholder PlayerState.\n");
    return -1;
}


int connect_state_log_transfer_state_summary(
    const char* source_label,
    const uint8_t* transfer_state_data,
    size_t transfer_state_data_len
)
{
    if (transfer_state_data == NULL || transfer_state_data_len == 0)
    {
        log_warn(
            "[CONNECT TRANSFER] Cannot log semantic transfer summary for %s: empty payload.\n",
            source_label != NULL && source_label[0] != '\0' ? source_label : "<unknown-source>"
        );
        return -1;
    }

    log_info(
        "[CONNECT TRANSFER] Semantic summary source=%s bytes=%zu\n",
        source_label != NULL && source_label[0] != '\0' ? source_label : "<unknown-source>",
        transfer_state_data_len
    );

    connect_state_transfer_summary summary;
    if (
        connect_state_parse_transfer_state_summary(
            transfer_state_data,
            transfer_state_data_len,
            &summary
        ) != 0
    )
    {
        return -1;
    }

    connect_state_transfer_summary_destroy(&summary);
    return 0;
}


static const char* connect_state_json_string_field(
    cJSON* object,
    const char* key
)
{
    if (object == NULL || key == NULL)
        return NULL;

    cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);

    return cJSON_IsString(value) && value->valuestring != NULL
        ? value->valuestring
        : NULL;
}

static const char* connect_state_resolved_track_json_uri(cJSON* track)
{
    if (track == NULL)
        return NULL;

    const char* uri = connect_state_json_string_field(track, "uri");
    if (uri != NULL && uri[0] != '\0')
        return uri;

    uri = connect_state_json_string_field(track, "track_uri");
    if (uri != NULL && uri[0] != '\0')
        return uri;

    cJSON* nested_track = cJSON_GetObjectItemCaseSensitive(track, "track");
    if (cJSON_IsString(nested_track) && nested_track->valuestring != NULL)
        return nested_track->valuestring;

    if (cJSON_IsObject(nested_track))
    {
        uri = connect_state_json_string_field(nested_track, "uri");
        if (uri != NULL && uri[0] != '\0')
            return uri;

        uri = connect_state_json_string_field(nested_track, "track_uri");
        if (uri != NULL && uri[0] != '\0')
            return uri;
    }

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(track, "metadata");
    if (cJSON_IsObject(metadata))
    {
        uri = connect_state_json_string_field(metadata, "uri");
        if (uri != NULL && uri[0] != '\0')
            return uri;

        uri = connect_state_json_string_field(metadata, "track_uri");
        if (uri != NULL && uri[0] != '\0')
            return uri;
    }

    return NULL;
}

static const char* connect_state_resolved_track_json_uid(cJSON* track)
{
    if (track == NULL)
        return NULL;

    const char* uid = connect_state_json_string_field(track, "uid");
    if (uid != NULL && uid[0] != '\0')
        return uid;

    uid = connect_state_json_string_field(track, "track_uid");
    if (uid != NULL && uid[0] != '\0')
        return uid;

    cJSON* nested_track = cJSON_GetObjectItemCaseSensitive(track, "track");
    if (cJSON_IsObject(nested_track))
    {
        uid = connect_state_json_string_field(nested_track, "uid");
        if (uid != NULL && uid[0] != '\0')
            return uid;

        uid = connect_state_json_string_field(nested_track, "track_uid");
        if (uid != NULL && uid[0] != '\0')
            return uid;
    }

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(track, "metadata");
    if (cJSON_IsObject(metadata))
    {
        uid = connect_state_json_string_field(metadata, "uid");
        if (uid != NULL && uid[0] != '\0')
            return uid;

        uid = connect_state_json_string_field(metadata, "track_uid");
        if (uid != NULL && uid[0] != '\0')
            return uid;
    }

    return NULL;
}

static void connect_state_select_first_resolved_track_fallback(
    connect_state_transfer_summary* summary,
    const char* reason
)
{
    if (
        summary == NULL ||
        summary->has_resolved_current_track_index ||
        summary->n_resolved_context_tracks == 0 ||
        summary->resolved_context_tracks == NULL
    )
    {
        return;
    }

    const connect_state_resolved_context_track* first =
        &summary->resolved_context_tracks[0];

    if (first->uri == NULL || first->uri[0] == '\0')
        return;

    if (summary->current_track_uri == NULL || summary->current_track_uri[0] == '\0')
    {
        char* uri_copy = connect_state_strdup(first->uri);
        if (uri_copy == NULL)
        {
            log_warn(
                "[CONNECT CONTEXT] F17 fallback could not copy first resolved track URI.\n"
            );
            return;
        }

        free(summary->current_track_uri);
        summary->current_track_uri = uri_copy;
        summary->resolved_current_track_uri_from_context = 1;
    }

    if (
        first->uid != NULL &&
        first->uid[0] != '\0' &&
        (summary->current_track_uid == NULL || summary->current_track_uid[0] == '\0')
    )
    {
        char* uid_copy = connect_state_strdup(first->uid);
        if (uid_copy != NULL)
        {
            free(summary->current_track_uid);
            summary->current_track_uid = uid_copy;
        }
    }

    summary->resolved_current_track_index = 0;
    summary->has_resolved_current_track_index = 1;

    log_warn(
        "[CONNECT CONTEXT] F17 selected first resolved track as current fallback: reason=%s uri=%s uid=%s tracks=%zu\n",
        reason != NULL && reason[0] != '\0' ? reason : "unmatched-transfer-current-track",
        first->uri,
        first->uid != NULL ? first->uid : "<missing>",
        summary->n_resolved_context_tracks
    );
}


static int connect_state_parse_resolved_context_response_json(
    const uint8_t* data,
    size_t data_len,
    connect_state_transfer_summary* summary,
    size_t* out_pages,
    size_t* out_tracks
)
{
    if (data == NULL || data_len == 0 || summary == NULL)
        return -1;

    cJSON* root = cJSON_Parse((const char*)data);
    if (root == NULL || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return -1;
    }

    cJSON* pages = cJSON_GetObjectItemCaseSensitive(root, "pages");
    if (!cJSON_IsArray(pages))
    {
        cJSON_Delete(root);
        return -1;
    }

    size_t pages_before = summary->context_page_count;
    size_t tracks_before = summary->context_track_count;

    /*
     * A context-resolve response is the freshest ordered view of the context.
     * Replace any looser track candidates extracted from raw TransferState.
     */
    connect_state_transfer_summary_clear_resolved_context_tracks(summary);

    cJSON* page = NULL;
    cJSON_ArrayForEach(page, pages)
    {
        if (!cJSON_IsObject(page))
            continue;

        summary->context_page_count += 1;

        cJSON* tracks = cJSON_GetObjectItemCaseSensitive(page, "tracks");
        if (!cJSON_IsArray(tracks))
            tracks = cJSON_GetObjectItemCaseSensitive(page, "items");
        if (!cJSON_IsArray(tracks))
            continue;

        cJSON* track = NULL;
        cJSON_ArrayForEach(track, tracks)
        {
            if (!cJSON_IsObject(track))
                continue;

            const char* uri_text = connect_state_resolved_track_json_uri(track);
            const char* uid_text = connect_state_resolved_track_json_uid(track);
            char synthesized_uid[64];

            synthesized_uid[0] = '\0';
            if (uid_text == NULL || uid_text[0] == '\0')
            {
                snprintf(
                    synthesized_uid,
                    sizeof(synthesized_uid),
                    "resolved-context-%zu",
                    summary->context_track_count
                );
                uid_text = synthesized_uid;
            }

            if (uri_text == NULL || uri_text[0] == '\0')
                continue;

            summary->context_track_count += 1;
            connect_state_try_resolve_current_track_uri_from_context(
                summary,
                uri_text,
                uid_text
            );

            if (
                connect_state_append_resolved_context_track(
                    summary,
                    uri_text,
                    uid_text
                ) != 0
            )
            {
                connect_state_transfer_summary_clear_resolved_context_tracks(summary);
                cJSON_Delete(root);
                return -1;
            }
        }
    }

    if (!summary->has_resolved_current_track_index && summary->n_resolved_context_tracks > 0)
    {
        connect_state_select_first_resolved_track_fallback(
            summary,
            "context-resolve-current-track-unmatched"
        );
    }

    if (out_pages != NULL)
        *out_pages = summary->context_page_count - pages_before;

    if (out_tracks != NULL)
        *out_tracks = summary->context_track_count - tracks_before;

    cJSON_Delete(root);
    return 0;
}

static void connect_state_try_resolve_current_track_uri_via_context_resolve(
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    connect_state_transfer_summary* summary
)
{
    if (
        bearer_token == NULL || bearer_token[0] == '\0' ||
        client_token == NULL || client_token[0] == '\0' ||
        summary == NULL ||
        summary->context_uri == NULL || summary->context_uri[0] == '\0'
    )
    {
        return;
    }

    const char* expected_uid = NULL;
    if (summary->current_track_uid != NULL && summary->current_track_uid[0] != '\0')
        expected_uid = summary->current_track_uid;
    else if (summary->current_session_uid != NULL && summary->current_session_uid[0] != '\0')
        expected_uid = summary->current_session_uid;

    const char* expected_uri =
        summary->current_track_uri != NULL && summary->current_track_uri[0] != '\0'
            ? summary->current_track_uri
            : NULL;

    if (expected_uid == NULL && expected_uri == NULL)
    {
        log_warn(
            "[CONNECT CONTEXT] Skipping context resolve: transfer had no current track URI or UID to match.\n"
        );
        return;
    }

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/context-resolve/v1/%s",
        summary->context_uri
    );

    char* url = malloc(url_len + 1);
    if (url == NULL)
    {
        log_error("[CONNECT CONTEXT] Failed to allocate context-resolve URL.\n");
        return;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/context-resolve/v1/%s",
        summary->context_uri
    );

    CURL* curl = curl_easy_init();
    if (curl == NULL)
    {
        log_error("[CONNECT CONTEXT] curl_easy_init failed for context resolve.\n");
        free(url);
        return;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    connection_id_header[0] = '\0';
    if (connection_id != NULL && connection_id[0] != '\0')
    {
        snprintf(
            connection_id_header,
            sizeof(connection_id_header),
            "X-Spotify-Connection-Id: %s",
            connection_id
        );
    }

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    if (connection_id_header[0] != '\0')
        headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    log_info(
        "[CONNECT CONTEXT] Resolving transferred context via context-resolve/v1. context_uri=%s expected_uid=%s expected_uri=%s\n",
        summary->context_uri,
        expected_uid != NULL ? expected_uid : "<missing>",
        expected_uri != NULL ? expected_uri : "<missing>"
    );
    log_info("[CONNECT CONTEXT] GET %s\n", url);

    CURLcode curl_res = curl_easy_perform(curl);
    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_warn(
            "[CONNECT CONTEXT] Context resolve request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT CONTEXT] Context resolve completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (http_status >= 200 && http_status < 300 && response.data != NULL && response.size > 0)
        {
            size_t resolved_pages = 0;
            size_t resolved_tracks = 0;
            if (
                connect_state_parse_resolved_context_response_json(
                    response.data,
                    response.size,
                    summary,
                    &resolved_pages,
                    &resolved_tracks
                ) == 0
            )
            {
                log_info(
                    "[CONNECT CONTEXT] Parsed resolved context: pages=%zu tracks=%zu matched_track_uri=%s has_resolved_index=%d resolved_index=%zu\n",
                    resolved_pages,
                    resolved_tracks,
                    summary->current_track_uri != NULL && summary->current_track_uri[0] != '\0'
                        ? summary->current_track_uri
                        : "<missing>",
                    summary->has_resolved_current_track_index ? 1 : 0,
                    summary->resolved_current_track_index
                );
            }
            else
            {
                log_warn(
                    "[CONNECT CONTEXT] Failed to parse context-resolve response as Context JSON.\n"
                );
            }
        }
        else if (http_status < 200 || http_status >= 300)
        {
            log_warn(
                "[CONNECT CONTEXT] Spotify rejected context resolve with HTTP %ld.\n",
                http_status
            );
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
}


static const char* connect_state_log_string(const char* value)
{
    return value != NULL && value[0] != '\0' ? value : "<empty>";
}

static void connect_state_log_transfer_activation_request_summary(
    const Spotify__Connectstate__PutStateRequest* request
)
{
    if (request == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation request=<null>\n");
        return;
    }

    const Spotify__Connectstate__Device* device = request->device;
    const Spotify__Connectstate__DeviceInfo* info =
        device != NULL ? device->device_info : NULL;
    const Spotify__Connectstate__Capabilities* capabilities =
        info != NULL ? info->capabilities : NULL;
    const Spotify__Connectstate__PlayerState* state =
        device != NULL ? device->player_state : NULL;
    const Spotify__Connectstate__ProvidedTrack* track =
        state != NULL ? state->track : NULL;
    const Spotify__Connectstate__ContextPlayerOptions* options =
        state != NULL ? state->options : NULL;

    log_info(
        "[CONNECT PUT] transfer_activation envelope: member_type=%d is_active=%d reason=%d message_id=%u last_command_device=%s last_command_message_id=%u only_write_player_state=%d client_side_timestamp=%llu started_playing_at=%llu has_been_playing_for_ms=%llu callback_url=%s\n",
        (int)request->member_type,
        request->is_active ? 1 : 0,
        (int)request->put_state_reason,
        request->message_id,
        connect_state_log_string(request->last_command_sent_by_device_id),
        request->last_command_message_id,
        request->only_write_player_state ? 1 : 0,
        (unsigned long long)request->client_side_timestamp,
        (unsigned long long)request->started_playing_at,
        (unsigned long long)request->has_been_playing_for_ms,
        connect_state_log_string(request->callback_url)
    );

    if (device == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation device=<null>\n");
    }
    else
    {
        log_info(
            "[CONNECT PUT] transfer_activation device.transfer_data_passthrough_bytes=%zu\n",
            device->transfer_data.len
        );
    }

    if (info == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation device_info=<null>\n");
    }
    else
    {
        log_info(
            "[CONNECT PUT] transfer_activation device: id=%s name=%s can_play=%d volume=%u type=%d offline=%d private_session=%d social_connect=%d group=%d dynamic=%d software=%s spirc=%s client_id=%s brand=%s model=%s product_id=%s license=%s metadata=%zu aliases=%zu disallow_playback=%zu disallow_transfer=%zu\n",
            connect_state_log_string(info->device_id),
            connect_state_log_string(info->name),
            info->can_play ? 1 : 0,
            info->volume,
            (int)info->device_type,
            info->is_offline ? 1 : 0,
            info->is_private_session ? 1 : 0,
            info->is_social_connect ? 1 : 0,
            info->is_group ? 1 : 0,
            info->is_dynamic_device ? 1 : 0,
            connect_state_log_string(info->device_software_version),
            connect_state_log_string(info->spirc_version),
            connect_state_log_string(info->client_id),
            connect_state_log_string(info->brand),
            connect_state_log_string(info->model),
            connect_state_log_string(info->product_id),
            connect_state_log_string(info->license),
            info->n_metadata_map,
            info->n_device_aliases,
            info->n_disallow_playback_reasons,
            info->n_disallow_transfer_reasons
        );
    }

    if (capabilities == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation capabilities=<null>\n");
    }
    else
    {
        log_info(
            "[CONNECT PUT] transfer_activation capabilities: can_be_player=%d observable=%d controllable=%d transfer_cmd=%d command_request=%d command_acks=%d gzip=%d needs_full_state=%d volume_steps=%d supported_types=%zu playlist_v2=%d external_episodes=%d set_backend_metadata=%d set_options=%d logout=%d rename=%d hidden=%d disable_volume=%d connect_disabled=%d rooms=%d dj=%d audio_quality=%d capabilities_blob=%s\n",
            capabilities->can_be_player ? 1 : 0,
            capabilities->is_observable ? 1 : 0,
            capabilities->is_controllable ? 1 : 0,
            capabilities->supports_transfer_command ? 1 : 0,
            capabilities->supports_command_request ? 1 : 0,
            capabilities->command_acks ? 1 : 0,
            capabilities->supports_gzip_pushes ? 1 : 0,
            capabilities->needs_full_player_state ? 1 : 0,
            capabilities->volume_steps,
            capabilities->n_supported_types,
            capabilities->supports_playlist_v2 ? 1 : 0,
            capabilities->supports_external_episodes ? 1 : 0,
            capabilities->supports_set_backend_metadata ? 1 : 0,
            capabilities->supports_set_options_command ? 1 : 0,
            capabilities->supports_logout ? 1 : 0,
            capabilities->supports_rename ? 1 : 0,
            capabilities->hidden ? 1 : 0,
            capabilities->disable_volume ? 1 : 0,
            capabilities->connect_disabled ? 1 : 0,
            capabilities->supports_rooms ? 1 : 0,
            capabilities->supports_dj ? 1 : 0,
            (int)capabilities->supported_audio_quality,
            connect_state_log_string(capabilities->connect_capabilities)
        );

        for (size_t i = 0; i < capabilities->n_supported_types; i++)
        {
            const char* type = capabilities->supported_types != NULL
                ? capabilities->supported_types[i]
                : NULL;
            log_info(
                "[CONNECT PUT] transfer_activation capabilities.supported_type[%zu]=%s\n",
                i,
                connect_state_log_string(type)
            );
        }
    }

    if (state == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation player_state=<null>\n");
        return;
    }

    log_info(
        "[CONNECT PUT] transfer_activation player: timestamp=%lld position_as_of_timestamp=%lld position=%lld duration=%lld playback_speed=%.3f is_playing=%d is_paused=%d is_buffering=%d is_system_initiated=%d context_uri=%s context_url=%s playback_id=%s session_id=%s queue_revision=%s session_command_id=%s prev_tracks=%zu next_tracks=%zu context_metadata=%zu page_metadata=%zu signals=%zu play_origin=%d index=%d options=%d context_restrictions=%d restrictions=%d suppressions=%d playback_quality=%d\n",
        (long long)state->timestamp,
        (long long)state->position_as_of_timestamp,
        (long long)state->position,
        (long long)state->duration,
        state->playback_speed,
        state->is_playing ? 1 : 0,
        state->is_paused ? 1 : 0,
        state->is_buffering ? 1 : 0,
        state->is_system_initiated ? 1 : 0,
        connect_state_log_string(state->context_uri),
        connect_state_log_string(state->context_url),
        connect_state_log_string(state->playback_id),
        connect_state_log_string(state->session_id),
        connect_state_log_string(state->queue_revision),
        connect_state_log_string(state->session_command_id),
        state->n_prev_tracks,
        state->n_next_tracks,
        state->n_context_metadata,
        state->n_page_metadata,
        state->n_signals,
        state->play_origin != NULL ? 1 : 0,
        state->index != NULL ? 1 : 0,
        state->options != NULL ? 1 : 0,
        state->context_restrictions != NULL ? 1 : 0,
        state->restrictions != NULL ? 1 : 0,
        state->suppressions != NULL ? 1 : 0,
        state->playback_quality != NULL ? 1 : 0
    );

    if (state->index != NULL)
    {
        log_info(
            "[CONNECT PUT] transfer_activation player.index: page=%u track=%u\n",
            state->index->page,
            state->index->track
        );
    }

    if (options != NULL)
    {
        log_info(
            "[CONNECT PUT] transfer_activation player.options: shuffle=%d repeat_context=%d repeat_track=%d playback_speed=%.3f modes=%zu\n",
            options->shuffling_context ? 1 : 0,
            options->repeating_context ? 1 : 0,
            options->repeating_track ? 1 : 0,
            options->playback_speed,
            options->n_modes
        );
    }

    if (track == NULL)
    {
        log_warn("[CONNECT PUT] transfer_activation player.track=<null>\n");
    }
    else
    {
        log_info(
            "[CONNECT PUT] transfer_activation player.track: uri=%s uid=%s provider=%s album_uri=%s artist_uri=%s metadata=%zu removed=%zu blocked=%zu disallow_reasons=%zu restrictions=%d\n",
            connect_state_log_string(track->uri),
            connect_state_log_string(track->uid),
            connect_state_log_string(track->provider),
            connect_state_log_string(track->album_uri),
            connect_state_log_string(track->artist_uri),
            track->n_metadata,
            track->n_removed,
            track->n_blocked,
            track->n_disallow_reasons,
            track->restrictions != NULL ? 1 : 0
        );
    }
}

static int connect_state_cache_last_command(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id
);

static int connect_state_build_transfer_activation_put_state(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    uint64_t client_now_ms,
    const uint8_t* transfer_state_data,
    size_t transfer_state_data_len,
    const connect_state_transfer_summary* pre_parsed_transfer_summary,
    uint8_t** out_buf,
    size_t* out_len
)
{
    if (
        ctx == NULL ||
        out_buf == NULL ||
        out_len == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        transfer_state_data == NULL ||
        transfer_state_data_len == 0
    )
    {
        log_error("[CONNECT STATE] Invalid transfer-activation PutState arguments.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache transfer last-command metadata.\n");
        return -1;
    }

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;
    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;
    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;
    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;
    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;
    Spotify__Connectstate__ProvidedTrack provided_track =
        SPOTIFY__CONNECTSTATE__PROVIDED_TRACK__INIT;
    Spotify__Connectstate__ContextPlayerOptions player_options =
        SPOTIFY__CONNECTSTATE__CONTEXT_PLAYER_OPTIONS__INIT;
    Spotify__Connectstate__PlayOrigin empty_play_origin =
        SPOTIFY__CONNECTSTATE__PLAY_ORIGIN__INIT;
    Spotify__Connectstate__Suppressions empty_suppressions =
        SPOTIFY__CONNECTSTATE__SUPPRESSIONS__INIT;
    connect_state_transfer_summary owned_transfer_summary;
    const connect_state_transfer_summary* transfer_summary = pre_parsed_transfer_summary;
    int owns_transfer_summary = 0;
    int have_transfer_summary = transfer_summary != NULL;

    if (!have_transfer_summary)
    {
        have_transfer_summary =
            connect_state_parse_transfer_state_summary(
                transfer_state_data,
                transfer_state_data_len,
                &owned_transfer_summary
            ) == 0;

        if (have_transfer_summary)
        {
            transfer_summary = &owned_transfer_summary;
            owns_transfer_summary = 1;
        }
    }

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    /*
     * Spotify just handed us a TransferState. Mirror the playback/session
     * values that are cheap to extract before ACKing Dealer, so the server sees
     * a credible active-player state instead of the older synthetic placeholder.
     *
     * The paused->Play fallback we observed is likely caused by a state mismatch,
     * so this activation payload now carries a richer subset of the transferred
     * state: context URL, track UID, current session UID fallback, and player
     * options in addition to the already-copied URI/timing fields.
     */
    int transfer_is_paused =
        have_transfer_summary && transfer_summary->has_is_paused
            ? transfer_summary->is_paused
            : 1;
    double transfer_playback_speed =
        have_transfer_summary &&
        transfer_summary->has_playback_speed &&
        transfer_summary->playback_speed != 0.0
            ? transfer_summary->playback_speed
            : 1.0;

    player_state.session_id = ctx->session_id;

    /*
     * Match current librespot transfer setup more closely:
     * - a paused transfer is sent as is_playing=0, is_paused=1
     * - the player is not advertised as buffering during activation
     * - playback_speed stays 1.0 when Spotify transferred a paused speed of 0
     */
    player_state.playback_speed = transfer_playback_speed;
    player_state.is_playing = transfer_is_paused ? 0 : 1;
    player_state.is_paused = transfer_is_paused;
    player_state.is_buffering = 0;

    log_info(
        "[CONNECT STATE] Transfer activation player flags: is_playing=%d is_paused=%d is_buffering=%d playback_speed=%.3f\n",
        player_state.is_playing ? 1 : 0,
        player_state.is_paused ? 1 : 0,
        player_state.is_buffering ? 1 : 0,
        player_state.playback_speed
    );
    player_state.is_system_initiated = 1;

    connect_state_normalize_transfer_timing(
        have_transfer_summary ? transfer_summary : NULL,
        client_now_ms,
        &player_state.timestamp,
        &player_state.position_as_of_timestamp
    );
    player_state.position = player_state.position_as_of_timestamp;
    if (
        player_state.is_playing &&
        player_state.position_as_of_timestamp > 1500
    )
    {
        player_state.is_buffering = 1;
        player_state.playback_speed = 0.0;
        ctx->cached_is_buffering = 1;
        ctx->cached_next_runtime_progress_due_ms = 0;
        log_info(
            "[CONNECT STATE] F32 transfer starts mid-track; publishing buffering until local audio reaches position_ms=%lld.\n",
            (long long)player_state.position_as_of_timestamp
        );
    }
    connect_state_apply_cached_current_track_duration(ctx, &player_state);

    log_info(
        "[CONNECT STATE] Transfer activation timing rebased: source_timestamp=%lld source_position_ms=%lld rebased_timestamp=%lld rebased_position_ms=%lld\n",
        (long long)(
            have_transfer_summary && transfer_summary->has_playback_timestamp
                ? transfer_summary->playback_timestamp
                : 0
        ),
        (long long)(
            have_transfer_summary && transfer_summary->has_position_as_of_timestamp
                ? transfer_summary->position_as_of_timestamp
                : 0
        ),
        (long long)player_state.timestamp,
        (long long)player_state.position_as_of_timestamp
    );

    const char* selected_context_uri =
        have_transfer_summary &&
        transfer_summary->context_uri != NULL &&
        transfer_summary->context_uri[0] != '\0'
            ? transfer_summary->context_uri
            : "spotify:unknown";
    char selected_context_url[2048];

    snprintf(
        selected_context_url,
        sizeof(selected_context_url),
        "context://%s",
        selected_context_uri
    );

    player_state.context_uri = (char*)selected_context_uri;
    player_state.context_url = selected_context_url;

    if (have_transfer_summary && transfer_summary->options_message != NULL)
    {
        player_state.options = transfer_summary->options_message;
    }
    else if (have_transfer_summary)
    {
        player_options.shuffling_context =
            transfer_summary->has_shuffling_context
                ? transfer_summary->shuffling_context
                : 0;
        player_options.repeating_context =
            transfer_summary->has_repeating_context
                ? transfer_summary->repeating_context
                : 0;
        player_options.repeating_track =
            transfer_summary->has_repeating_track
                ? transfer_summary->repeating_track
                : 0;
        player_options.playback_speed =
            transfer_summary->has_options_playback_speed
                ? transfer_summary->options_playback_speed
                : 1.0f;
        player_state.options = &player_options;
    }

    player_state.play_origin =
        have_transfer_summary && transfer_summary->play_origin != NULL
            ? transfer_summary->play_origin
            : &empty_play_origin;
    player_state.suppressions =
        have_transfer_summary && transfer_summary->suppressions != NULL
            ? transfer_summary->suppressions
            : &empty_suppressions;

    if (have_transfer_summary && transfer_summary->n_context_metadata > 0)
    {
        player_state.n_context_metadata = transfer_summary->n_context_metadata;
        player_state.context_metadata = transfer_summary->context_metadata;
    }

    if (have_transfer_summary && transfer_summary->current_track_uri != NULL)
    {
        provided_track.uri = transfer_summary->current_track_uri;
        provided_track.provider = "context";

        if (transfer_summary->current_track_uid != NULL)
            provided_track.uid = transfer_summary->current_track_uid;
        else if (transfer_summary->current_session_uid != NULL)
            provided_track.uid = transfer_summary->current_session_uid;

        player_state.track = &provided_track;
    }

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;
    device.transfer_data.data = (uint8_t*)transfer_state_data;
    device.transfer_data.len = transfer_state_data_len;

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 1;
    request.put_state_reason =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED;
    request.message_id = 0;
    request.last_command_sent_by_device_id =
        (char*)last_command_sent_by_device_id;
    request.last_command_message_id = last_command_message_id;
    request.started_playing_at = client_now_ms;
    request.has_been_playing_for_ms = 0;
    request.client_side_timestamp = client_now_ms;
    request.only_write_player_state = 0;

    connect_state_log_transfer_activation_request_summary(&request);

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] Transfer-activation PutState packed size was zero.\n");
        if (owns_transfer_summary)
            connect_state_transfer_summary_destroy(&owned_transfer_summary);
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate transfer-activation PutStateRequest.\n");
        if (owns_transfer_summary)
            connect_state_transfer_summary_destroy(&owned_transfer_summary);
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] Transfer-activation packed size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );
        free(packed);
        if (owns_transfer_summary)
            connect_state_transfer_summary_destroy(&owned_transfer_summary);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built transfer-activation PutStateRequest: %zu bytes, last_command_message_id=%u\n",
        actual_size,
        last_command_message_id
    );

    if (owns_transfer_summary)
        connect_state_transfer_summary_destroy(&owned_transfer_summary);

    return 0;
}



static uint64_t connect_state_update_queue_revision_hash(
    uint64_t hash,
    const char* text
)
{
    const uint64_t fnv_prime = 1099511628211ULL;

    if (text != NULL)
    {
        for (const unsigned char* cursor = (const unsigned char*)text; *cursor != '\0'; ++cursor)
        {
            hash ^= (uint64_t)(*cursor);
            hash *= fnv_prime;
        }
    }

    /*
     * Keep entries separated so ["ab", "c"] cannot collide with ["a", "bc"]
     * in this lightweight queue-revision token.
     */
    hash ^= 0xFFu;
    hash *= fnv_prime;
    return hash;
}


enum {
    kConnectStateMaxPrevTracks = 10,
    kConnectStateMaxNextTracks = 80,
    kConnectStateRuntimeProgressInitialDelayMs = 250,
    kConnectStateRuntimeProgressIntervalMs = 5000,
    /*
     * Spotify clients treat "previous" as "restart current track" when
     * playback is already a few seconds into the current track. If we always
     * decrement the context index, Android/Web can believe the current song
     * restarted while SwitchSpot actually moves to the previous song.
     */
    kConnectStateSkipPrevRestartThresholdMs = 3000
};

typedef struct {
    Spotify__Connectstate__ContextIndex index;
    Spotify__Connectstate__ProvidedTrack prev_track_values[kConnectStateMaxPrevTracks];
    Spotify__Connectstate__ProvidedTrack* prev_track_ptrs[kConnectStateMaxPrevTracks];
    Spotify__Connectstate__ProvidedTrack next_track_values[kConnectStateMaxNextTracks];
    Spotify__Connectstate__ProvidedTrack* next_track_ptrs[kConnectStateMaxNextTracks];
    char queue_revision[32];
} connect_state_cached_runtime_window;

static int connect_state_cache_last_command(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id
)
{
    if (ctx == NULL)
        return -1;

    char* sender_copy = NULL;

    if (
        last_command_sent_by_device_id != NULL &&
        last_command_sent_by_device_id[0] != '\0'
    )
    {
        sender_copy = connect_state_strdup(last_command_sent_by_device_id);

        if (sender_copy == NULL)
            return -1;
    }

    free(ctx->cached_last_command_sent_by_device_id);
    ctx->cached_last_command_sent_by_device_id = sender_copy;
    ctx->cached_last_command_message_id = last_command_message_id;
    ctx->cached_has_last_command = sender_copy != NULL;
    return 0;
}

static int connect_state_attach_cached_runtime_context_window(
    const connect_state_ctx* ctx,
    Spotify__Connectstate__PlayerState* player_state,
    connect_state_cached_runtime_window* window,
    size_t* out_prev_count,
    size_t* out_next_count
)
{
    if (out_prev_count != NULL)
        *out_prev_count = 0;
    if (out_next_count != NULL)
        *out_next_count = 0;

    if (ctx == NULL || player_state == NULL || window == NULL)
        return -1;

    if (
        !ctx->cached_has_resolved_current_track_index ||
        ctx->cached_resolved_context_tracks == NULL ||
        ctx->cached_n_resolved_context_tracks == 0 ||
        ctx->cached_resolved_current_track_index >= ctx->cached_n_resolved_context_tracks
    )
    {
        log_warn(
            "[CONNECT STATE] F4 runtime player state has no cached resolved context window; publishing without prev/next/index queue window.\n"
        );
        return 0;
    }

    const size_t current_index = ctx->cached_resolved_current_track_index;
    size_t prev_count = 0;
    size_t next_count = 0;

    spotify__connectstate__context_index__init(&window->index);
    window->index.page = 0;
    window->index.track =
        current_index > UINT32_MAX ? UINT32_MAX : (uint32_t)current_index;
    player_state->index = &window->index;

    size_t first_prev_index =
        current_index > (size_t)kConnectStateMaxPrevTracks
            ? current_index - (size_t)kConnectStateMaxPrevTracks
            : 0;

    for (
        size_t track_index = first_prev_index;
        track_index < current_index && prev_count < (size_t)kConnectStateMaxPrevTracks;
        ++track_index
    )
    {
        const connect_state_resolved_context_track* resolved_track =
            &ctx->cached_resolved_context_tracks[track_index];

        spotify__connectstate__provided_track__init(&window->prev_track_values[prev_count]);
        window->prev_track_values[prev_count].uri = resolved_track->uri;
        window->prev_track_values[prev_count].provider = "context";
        if (resolved_track->uid != NULL && resolved_track->uid[0] != '\0')
            window->prev_track_values[prev_count].uid = resolved_track->uid;
        window->prev_track_ptrs[prev_count] = &window->prev_track_values[prev_count];
        prev_count += 1;
    }

    for (
        size_t queue_index = 0;
        queue_index < ctx->cached_n_queue_tracks &&
        next_count < (size_t)kConnectStateMaxNextTracks;
        ++queue_index
    )
    {
        const connect_state_resolved_context_track* queued_track =
            &ctx->cached_queue_tracks[queue_index];

        if (queued_track->uri == NULL || queued_track->uri[0] == '\0')
            continue;

        spotify__connectstate__provided_track__init(&window->next_track_values[next_count]);
        window->next_track_values[next_count].uri = queued_track->uri;
        window->next_track_values[next_count].provider = "queue";
        if (queued_track->uid != NULL && queued_track->uid[0] != '\0')
            window->next_track_values[next_count].uid = queued_track->uid;
        window->next_track_ptrs[next_count] = &window->next_track_values[next_count];
        next_count += 1;
    }

    for (
        size_t track_index = current_index + 1;
        track_index < ctx->cached_n_resolved_context_tracks &&
        next_count < (size_t)kConnectStateMaxNextTracks;
        ++track_index
    )
    {
        const connect_state_resolved_context_track* resolved_track =
            &ctx->cached_resolved_context_tracks[track_index];

        spotify__connectstate__provided_track__init(&window->next_track_values[next_count]);
        window->next_track_values[next_count].uri = resolved_track->uri;
        window->next_track_values[next_count].provider = "context";
        if (resolved_track->uid != NULL && resolved_track->uid[0] != '\0')
            window->next_track_values[next_count].uid = resolved_track->uid;
        window->next_track_ptrs[next_count] = &window->next_track_values[next_count];
        next_count += 1;
    }

    player_state->n_prev_tracks = prev_count;
    player_state->prev_tracks = prev_count > 0 ? window->prev_track_ptrs : NULL;
    player_state->n_next_tracks = next_count;
    player_state->next_tracks = next_count > 0 ? window->next_track_ptrs : NULL;

    uint64_t queue_revision_hash = 14695981039346656037ULL;
    for (size_t i = 0; i < next_count; ++i)
        queue_revision_hash = connect_state_update_queue_revision_hash(
            queue_revision_hash,
            window->next_track_values[i].uri
        );

    snprintf(
        window->queue_revision,
        sizeof(window->queue_revision),
        "%llu",
        (unsigned long long)queue_revision_hash
    );
    player_state->queue_revision = window->queue_revision;

    if (out_prev_count != NULL)
        *out_prev_count = prev_count;
    if (out_next_count != NULL)
        *out_next_count = next_count;

    return 0;
}

static int connect_state_build_post_transfer_finalized_put_state(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    uint64_t client_now_ms,
    const connect_state_transfer_summary* transfer_summary,
    uint8_t** out_buf,
    size_t* out_len
)
{
    enum {
        kSpotifyMaxPrevTracks = 10,
        kSpotifyMaxNextTracks = 80
    };

    if (
        ctx == NULL ||
        out_buf == NULL ||
        out_len == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        transfer_summary == NULL ||
        !transfer_summary->has_resolved_current_track_index ||
        transfer_summary->resolved_current_track_index >= transfer_summary->n_resolved_context_tracks ||
        transfer_summary->n_resolved_context_tracks == 0
    )
    {
        log_error("[CONNECT STATE] Invalid F3 post-transfer finalized PutState arguments.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    const size_t current_index = transfer_summary->resolved_current_track_index;
    const connect_state_resolved_context_track* current_context_track =
        &transfer_summary->resolved_context_tracks[current_index];

    const char* selected_track_uri =
        transfer_summary->current_track_uri != NULL &&
        transfer_summary->current_track_uri[0] != '\0'
            ? transfer_summary->current_track_uri
            : current_context_track->uri;

    const char* selected_track_uid = NULL;
    if (
        transfer_summary->current_track_uid != NULL &&
        transfer_summary->current_track_uid[0] != '\0'
    )
    {
        selected_track_uid = transfer_summary->current_track_uid;
    }
    else if (
        transfer_summary->current_session_uid != NULL &&
        transfer_summary->current_session_uid[0] != '\0'
    )
    {
        selected_track_uid = transfer_summary->current_session_uid;
    }
    else if (
        current_context_track->uid != NULL &&
        current_context_track->uid[0] != '\0'
    )
    {
        selected_track_uid = current_context_track->uid;
    }

    if (selected_track_uri == NULL || selected_track_uri[0] == '\0')
    {
        log_error("[CONNECT STATE] F3 finalized state had no current track URI.\n");
        return -1;
    }

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;
    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;
    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;
    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;
    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;
    Spotify__Connectstate__ProvidedTrack provided_track =
        SPOTIFY__CONNECTSTATE__PROVIDED_TRACK__INIT;
    Spotify__Connectstate__ContextIndex context_index =
        SPOTIFY__CONNECTSTATE__CONTEXT_INDEX__INIT;
    Spotify__Connectstate__ContextPlayerOptions player_options =
        SPOTIFY__CONNECTSTATE__CONTEXT_PLAYER_OPTIONS__INIT;
    Spotify__Connectstate__PlayOrigin empty_play_origin =
        SPOTIFY__CONNECTSTATE__PLAY_ORIGIN__INIT;
    Spotify__Connectstate__Suppressions empty_suppressions =
        SPOTIFY__CONNECTSTATE__SUPPRESSIONS__INIT;

    Spotify__Connectstate__ProvidedTrack prev_track_values[kSpotifyMaxPrevTracks];
    Spotify__Connectstate__ProvidedTrack* prev_track_ptrs[kSpotifyMaxPrevTracks];
    Spotify__Connectstate__ProvidedTrack next_track_values[kSpotifyMaxNextTracks];
    Spotify__Connectstate__ProvidedTrack* next_track_ptrs[kSpotifyMaxNextTracks];

    size_t prev_count = 0;
    size_t next_count = 0;

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    int transfer_is_paused =
        transfer_summary->has_is_paused
            ? transfer_summary->is_paused
            : 1;
    double transfer_playback_speed =
        transfer_summary->has_playback_speed &&
        transfer_summary->playback_speed != 0.0
            ? transfer_summary->playback_speed
            : 1.0;

    player_state.session_id = ctx->session_id;
    player_state.playback_speed = transfer_playback_speed;
    player_state.is_playing = transfer_is_paused ? 0 : 1;
    player_state.is_paused = transfer_is_paused;
    player_state.is_buffering = 0;
    player_state.is_system_initiated = 1;

    connect_state_normalize_transfer_timing(
        transfer_summary,
        client_now_ms,
        &player_state.timestamp,
        &player_state.position_as_of_timestamp
    );
    player_state.position = player_state.position_as_of_timestamp;
    connect_state_apply_cached_current_track_duration(ctx, &player_state);

    const char* selected_context_uri =
        transfer_summary->context_uri != NULL &&
        transfer_summary->context_uri[0] != '\0'
            ? transfer_summary->context_uri
            : "spotify:unknown";

    char generated_context_url[2048];
    snprintf(
        generated_context_url,
        sizeof(generated_context_url),
        "context://%s",
        selected_context_uri
    );

    player_state.context_uri = (char*)selected_context_uri;
    player_state.context_url =
        transfer_summary->context_url != NULL &&
        transfer_summary->context_url[0] != '\0'
            ? transfer_summary->context_url
            : generated_context_url;

    if (transfer_summary->options_message != NULL)
    {
        player_state.options = transfer_summary->options_message;
    }
    else
    {
        player_options.shuffling_context =
            transfer_summary->has_shuffling_context
                ? transfer_summary->shuffling_context
                : 0;
        player_options.repeating_context =
            transfer_summary->has_repeating_context
                ? transfer_summary->repeating_context
                : 0;
        player_options.repeating_track =
            transfer_summary->has_repeating_track
                ? transfer_summary->repeating_track
                : 0;
        player_options.playback_speed =
            transfer_summary->has_options_playback_speed
                ? transfer_summary->options_playback_speed
                : 1.0f;
        player_state.options = &player_options;
    }

    player_state.play_origin =
        transfer_summary->play_origin != NULL
            ? transfer_summary->play_origin
            : &empty_play_origin;
    player_state.suppressions =
        transfer_summary->suppressions != NULL
            ? transfer_summary->suppressions
            : &empty_suppressions;

    if (transfer_summary->n_context_metadata > 0)
    {
        player_state.n_context_metadata = transfer_summary->n_context_metadata;
        player_state.context_metadata = transfer_summary->context_metadata;
    }

    provided_track.uri = (char*)selected_track_uri;
    provided_track.provider = "context";
    if (selected_track_uid != NULL)
        provided_track.uid = (char*)selected_track_uid;
    player_state.track = &provided_track;

    context_index.page = 0;
    context_index.track =
        current_index > UINT32_MAX ? UINT32_MAX : (uint32_t)current_index;
    player_state.index = &context_index;

    size_t first_prev_index =
        current_index > (size_t)kSpotifyMaxPrevTracks
            ? current_index - (size_t)kSpotifyMaxPrevTracks
            : 0;

    for (
        size_t track_index = first_prev_index;
        track_index < current_index && prev_count < (size_t)kSpotifyMaxPrevTracks;
        ++track_index
    )
    {
        const connect_state_resolved_context_track* resolved_track =
            &transfer_summary->resolved_context_tracks[track_index];

        spotify__connectstate__provided_track__init(&prev_track_values[prev_count]);
        prev_track_values[prev_count].uri = resolved_track->uri;
        prev_track_values[prev_count].provider = "context";
        if (resolved_track->uid != NULL && resolved_track->uid[0] != '\0')
            prev_track_values[prev_count].uid = resolved_track->uid;
        prev_track_ptrs[prev_count] = &prev_track_values[prev_count];
        prev_count += 1;
    }

    for (
        size_t track_index = current_index + 1;
        track_index < transfer_summary->n_resolved_context_tracks &&
        next_count < (size_t)kSpotifyMaxNextTracks;
        ++track_index
    )
    {
        const connect_state_resolved_context_track* resolved_track =
            &transfer_summary->resolved_context_tracks[track_index];

        spotify__connectstate__provided_track__init(&next_track_values[next_count]);
        next_track_values[next_count].uri = resolved_track->uri;
        next_track_values[next_count].provider = "context";
        if (resolved_track->uid != NULL && resolved_track->uid[0] != '\0')
            next_track_values[next_count].uid = resolved_track->uid;
        next_track_ptrs[next_count] = &next_track_values[next_count];
        next_count += 1;
    }

    player_state.n_prev_tracks = prev_count;
    player_state.prev_tracks = prev_count > 0 ? prev_track_ptrs : NULL;
    player_state.n_next_tracks = next_count;
    player_state.next_tracks = next_count > 0 ? next_track_ptrs : NULL;

    uint64_t queue_revision_hash = 14695981039346656037ULL;
    for (size_t i = 0; i < next_count; ++i)
        queue_revision_hash = connect_state_update_queue_revision_hash(
            queue_revision_hash,
            next_track_values[i].uri
        );

    char queue_revision[32];
    snprintf(
        queue_revision,
        sizeof(queue_revision),
        "%llu",
        (unsigned long long)queue_revision_hash
    );
    player_state.queue_revision = queue_revision;

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;
    device.transfer_data.data = NULL;
    device.transfer_data.len = 0;

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 1;
    request.put_state_reason =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED;
    request.message_id = 0;
    request.last_command_sent_by_device_id =
        (char*)last_command_sent_by_device_id;
    request.last_command_message_id = last_command_message_id;
    request.client_side_timestamp = client_now_ms;
    request.started_playing_at =
        ctx->has_active_since_ms ? ctx->active_since_ms : client_now_ms;
    request.has_been_playing_for_ms =
        client_now_ms >= request.started_playing_at
            ? client_now_ms - request.started_playing_at
            : 0;
    request.only_write_player_state = 0;

    log_info(
        "[CONNECT STATE] F3 finalized post-transfer state: context_tracks=%zu current_index=%zu prev_tracks=%zu next_tracks=%zu queue_revision=%s duration_ms=%lld transfer_data_bytes=0\n",
        transfer_summary->n_resolved_context_tracks,
        current_index,
        prev_count,
        next_count,
        queue_revision,
        (long long)player_state.duration
    );

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] F3 finalized PutStateRequest packed size was zero.\n");
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate F3 finalized PutStateRequest.\n");
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] F3 finalized PutStateRequest pack size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );
        free(packed);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built F3 finalized post-transfer PutStateRequest: %zu bytes, last_command_message_id=%u\n",
        actual_size,
        last_command_message_id
    );

    return 0;
}

static void connect_state_log_cluster_device_summary(
    const Spotify__Connectstate__Cluster* cluster
)
{
    if (cluster == NULL)
        return;

    log_info(
        "[CONNECT STATE] Transfer response cluster devices=%zu transfer_data_bytes=%zu\n",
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
            "[CONNECT STATE] Transfer response device[%zu]: key=%s device_id=%s name=%s can_play=%d offline=%d can_be_player=%d observable=%d controllable=%d transfer_cmd=%d command_acks=%d needs_full_state=%d disallow_playback=%zu disallow_transfer=%zu\n",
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
                    "[CONNECT STATE] Transfer response device[%zu] disallow_playback[%zu]=%s\n",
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
                    "[CONNECT STATE] Transfer response device[%zu] disallow_transfer[%zu]=%s\n",
                    i,
                    reason_i,
                    reason
                );
            }
        }
    }
}

int connect_state_put_transfer_activation(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int32_t time_delta_seconds,
    const uint8_t* transfer_state_data,
    size_t transfer_state_data_len
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);
    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0' ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        transfer_state_data == NULL ||
        transfer_state_data_len == 0
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for transfer-activation PUT.\n");
        return -1;
    }

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;
    uint8_t* post_transfer_body = NULL;
    size_t post_transfer_body_len = 0;
    connect_state_transfer_summary transfer_summary;
    int have_transfer_summary =
        connect_state_parse_transfer_state_summary(
            transfer_state_data,
            transfer_state_data_len,
            &transfer_summary
        ) == 0;

    if (have_transfer_summary)
    {
        connect_state_try_resolve_current_track_uri_via_context_resolve(
            bearer_token,
            client_token,
            connection_id,
            &transfer_summary
        );

        if (
            connect_state_cache_transfer_summary(
                ctx,
                &transfer_summary,
                client_now_ms,
                transfer_state_data,
                transfer_state_data_len
            ) != 0
        )
        {
            log_warn(
                "[CONNECT STATE] Could not cache transferred player state for follow-up remote commands.\n"
            );
        }
    }

    if (
        connect_state_build_transfer_activation_put_state(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id,
            client_now_ms,
            transfer_state_data,
            transfer_state_data_len,
            have_transfer_summary ? &transfer_summary : NULL,
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build transfer-activation PutStateRequest.\n");
        if (have_transfer_summary)
            connect_state_transfer_summary_destroy(&transfer_summary);
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate transfer-activation PUT URL.\n");
        if (have_transfer_summary)
            connect_state_transfer_summary_destroy(&transfer_summary);
        free(post_transfer_body);
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for transfer-activation PUT.\n");
        if (have_transfer_summary)
            connect_state_transfer_summary_destroy(&transfer_summary);
        free(post_transfer_body);
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };
    int should_send_post_transfer_state_put = 0;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);
    log_info(
        "[CONNECT STATE] Sending transfer-activation Connect State PUT: %zu protobuf bytes\n",
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] Transfer-activation PUT request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] Transfer-activation PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (response.data != NULL && response.size > 0)
        {
            log_info(
                "[CONNECT STATE] Transfer-activation response body: %s\n",
                (char*)response.data
            );

            Spotify__Connectstate__Cluster* cluster =
                spotify__connectstate__cluster__unpack(
                    NULL,
                    response.size,
                    response.data
                );

            if (cluster != NULL)
            {
                int active_device_is_self =
                    cluster->active_device_id != NULL &&
                    strcmp(cluster->active_device_id, ctx->device_id) == 0;

                if (active_device_is_self)
                {
                    ctx->active_since_ms = client_now_ms;
                    ctx->has_active_since_ms = 1;
                    log_info(
                        "[CONNECT STATE] Recorded active_since_ms=%llu from accepted transfer.\n",
                        (unsigned long long)ctx->active_since_ms
                    );
                }

                should_send_post_transfer_state_put =
                    active_device_is_self &&
                    (cluster->need_full_player_state || cluster->needs_state_updates);

                log_info(
                    "[CONNECT STATE] Transfer response cluster: active_device_id=%s need_full_player_state=%d needs_state_updates=%d\n",
                    cluster->active_device_id != NULL ? cluster->active_device_id : "<empty>",
                    cluster->need_full_player_state ? 1 : 0,
                    cluster->needs_state_updates ? 1 : 0
                );

                if (should_send_post_transfer_state_put)
                {
                    log_info(
                        "[CONNECT STATE] Transfer response accepted this device but still requests state updates; scheduling post-transfer full-state PUT.\n"
                    );
                }

                connect_state_log_cluster_device_summary(cluster);
                spotify__connectstate__cluster__free_unpacked(cluster, NULL);
            }
            else
            {
                log_warn("[CONNECT STATE] Could not unpack transfer response cluster for active-device logging.\n");
            }
        }
    }

    if (
        curl_res == CURLE_OK &&
        http_status >= 200 &&
        http_status < 300 &&
        should_send_post_transfer_state_put
    )
    {
        if (!have_transfer_summary)
        {
            log_warn(
                "[CONNECT STATE] Skipping F3 post-transfer finalized PUT: transfer summary was unavailable.\n"
            );
        }
        else if (
            connect_state_build_post_transfer_finalized_put_state(
                ctx,
                last_command_sent_by_device_id,
                last_command_message_id,
                client_now_ms,
                &transfer_summary,
                &post_transfer_body,
                &post_transfer_body_len
            ) != 0
        )
        {
            log_warn(
                "[CONNECT STATE] Skipping F3 post-transfer finalized PUT: could not build finalized player state.\n"
            );
        }
        else
        {
            uint32_t followup_salt = (uint32_t)armGetSystemTick() + 1u;

            size_t followup_url_len = snprintf(
                NULL,
                0,
                "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
                ctx->device_id,
                country,
                followup_salt
            );

            char* followup_url = malloc(followup_url_len + 1);

            if (followup_url == NULL)
            {
                log_error("[CONNECT STATE] Failed to allocate F3 post-transfer finalized PUT URL.\n");
            }
            else
            {
                snprintf(
                    followup_url,
                    followup_url_len + 1,
                    "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
                    ctx->device_id,
                    country,
                    followup_salt
                );

                connect_state_http_buffer followup_response = {
                    .data = NULL,
                    .size = 0
                };

                curl_easy_setopt(curl, CURLOPT_URL, followup_url);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_transfer_body);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)post_transfer_body_len);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &followup_response);

                log_info("[CONNECT STATE] PUT %s\n", followup_url);
                log_info(
                    "[CONNECT STATE] Sending F3 post-transfer finalized Connect State PUT: %zu protobuf bytes\n",
                    post_transfer_body_len
                );

                CURLcode followup_curl_res = curl_easy_perform(curl);

                long followup_http_status = 0;
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &followup_http_status);

                if (followup_curl_res != CURLE_OK)
                {
                    log_error(
                        "[CONNECT STATE] F3 post-transfer finalized PUT request failed: %s\n",
                        curl_easy_strerror(followup_curl_res)
                    );
                }
                else
                {
                    log_info(
                        "[CONNECT STATE] F3 post-transfer finalized PUT completed. HTTP status=%ld, response_bytes=%zu\n",
                        followup_http_status,
                        followup_response.size
                    );

                    if (followup_response.data != NULL && followup_response.size > 0)
                    {
                        Spotify__Connectstate__Cluster* followup_cluster =
                            spotify__connectstate__cluster__unpack(
                                NULL,
                                followup_response.size,
                                followup_response.data
                            );

                        if (followup_cluster != NULL)
                        {
                            log_info(
                                "[CONNECT STATE] F3 post-transfer response cluster: active_device_id=%s need_full_player_state=%d needs_state_updates=%d\n",
                                followup_cluster->active_device_id != NULL ? followup_cluster->active_device_id : "<empty>",
                                followup_cluster->need_full_player_state ? 1 : 0,
                                followup_cluster->needs_state_updates ? 1 : 0
                            );
                            spotify__connectstate__cluster__free_unpacked(followup_cluster, NULL);
                        }
                        else
                        {
                            log_warn("[CONNECT STATE] Could not unpack F3 post-transfer finalized response cluster.\n");
                        }
                    }
                }

                free(followup_response.data);
                free(followup_url);
            }
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (have_transfer_summary)
        connect_state_transfer_summary_destroy(&transfer_summary);
    free(post_transfer_body);
    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected transfer-activation Connect State PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    log_info("[CONNECT STATE] Transfer-activation Connect State PUT accepted by Spotify.\n");
    return 0;
}


static int connect_state_build_remote_resume_put_state(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    uint64_t client_now_ms,
    uint8_t** out_buf,
    size_t* out_len
)
{
    if (
        ctx == NULL ||
        out_buf == NULL ||
        out_len == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        !ctx->has_cached_transfer_player ||
        ctx->cached_current_track_uri == NULL ||
        ctx->cached_current_track_uri[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid remote-resume PutState arguments.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache remote-resume last-command metadata.\n");
        return -1;
    }

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;
    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;
    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;
    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;
    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;
    Spotify__Connectstate__ProvidedTrack provided_track =
        SPOTIFY__CONNECTSTATE__PROVIDED_TRACK__INIT;
    Spotify__Connectstate__ContextPlayerOptions player_options =
        SPOTIFY__CONNECTSTATE__CONTEXT_PLAYER_OPTIONS__INIT;
    connect_state_cached_runtime_window runtime_window;
    memset(&runtime_window, 0, sizeof(runtime_window));
    size_t runtime_prev_count = 0;
    size_t runtime_next_count = 0;

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    player_state.session_id = ctx->session_id;
    player_state.timestamp =
        client_now_ms > (uint64_t)INT64_MAX
            ? INT64_MAX
            : (int64_t)client_now_ms;

    /* F11b: a remote-resume command must always publish a playing state.
     * F11 accidentally reused the paused runtime-state branch here when the
     * transfer cache still said "paused", so controllers kept resending resume
     * but playback never transitioned to playing. */
    player_state.position_as_of_timestamp =
        connect_state_project_cached_position_ms(ctx, client_now_ms);
    player_state.position = player_state.position_as_of_timestamp;
    connect_state_apply_cached_current_track_duration(ctx, &player_state);
    player_state.playback_speed =
        ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0;
    player_state.is_playing = 1;
    player_state.is_paused = 0;
    player_state.is_buffering = 0;
    player_state.is_system_initiated = 0;

    ctx->cached_playback_timestamp = player_state.timestamp;
    ctx->cached_position_as_of_timestamp = player_state.position_as_of_timestamp;
    ctx->cached_is_playing = 1;
    ctx->cached_is_buffering = 0;

    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressInitialDelayMs;

    if (ctx->cached_context_uri != NULL)
        player_state.context_uri = ctx->cached_context_uri;

    if (ctx->cached_context_url != NULL)
        player_state.context_url = ctx->cached_context_url;

    player_options.shuffling_context = ctx->cached_shuffling_context;
    player_options.repeating_context = ctx->cached_repeating_context;
    player_options.repeating_track = ctx->cached_repeating_track;
    player_options.playback_speed =
        (float)(ctx->cached_playback_speed != 0.0
            ? ctx->cached_playback_speed
            : 1.0);
    player_state.options = &player_options;

    provided_track.uri = ctx->cached_current_track_uri;
    provided_track.provider = "context";
    if (ctx->cached_current_track_uid != NULL)
        provided_track.uid = ctx->cached_current_track_uid;
    else if (ctx->cached_current_session_uid != NULL)
        provided_track.uid = ctx->cached_current_session_uid;
    player_state.track = &provided_track;

    if (
        connect_state_attach_cached_runtime_context_window(
            ctx,
            &player_state,
            &runtime_window,
            &runtime_prev_count,
            &runtime_next_count
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to attach F4 runtime context window.\n");
        return -1;
    }

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;
    device.transfer_data.data = NULL;
    device.transfer_data.len = 0;

    log_info(
        "[CONNECT PUT] remote_resume F4 full runtime player-state: prev_tracks=%zu next_tracks=%zu transfer_data_bytes=0\n",
        runtime_prev_count,
        runtime_next_count
    );

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 1;
    request.put_state_reason =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED;
    request.message_id = 0;
    request.last_command_sent_by_device_id =
        (char*)last_command_sent_by_device_id;
    request.last_command_message_id = last_command_message_id;
    request.only_write_player_state = 0;
    request.client_side_timestamp = client_now_ms;
    request.started_playing_at =
        ctx->has_active_since_ms ? ctx->active_since_ms : client_now_ms;
    request.has_been_playing_for_ms =
        client_now_ms >= request.started_playing_at
            ? client_now_ms - request.started_playing_at
            : 0;

    log_info(
        "[CONNECT STATE] Remote resume request timing: client_side_timestamp=%llu started_playing_at=%llu has_been_playing_for_ms=%llu\n",
        (unsigned long long)request.client_side_timestamp,
        (unsigned long long)request.started_playing_at,
        (unsigned long long)request.has_been_playing_for_ms
    );

    log_info(
        "[CONNECT STATE] Remote resume player flags: is_playing=%d is_paused=%d is_buffering=%d playback_speed=%.3f track_uri=%s timestamp_ms=%lld position_ms=%lld duration_ms=%lld prev_tracks=%zu next_tracks=%zu queue_revision=%s\n",
        player_state.is_playing ? 1 : 0,
        player_state.is_paused ? 1 : 0,
        player_state.is_buffering ? 1 : 0,
        player_state.playback_speed,
        provided_track.uri,
        (long long)player_state.timestamp,
        (long long)player_state.position_as_of_timestamp,
        (long long)player_state.duration,
        runtime_prev_count,
        runtime_next_count,
        player_state.queue_revision != NULL ? player_state.queue_revision : "<empty>"
    );

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] Remote-resume PutStateRequest packed size was zero.\n");
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate remote-resume PutStateRequest.\n");
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] Remote-resume PutStateRequest pack size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );
        free(packed);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built remote-resume PutStateRequest: %zu bytes, last_command_message_id=%u\n",
        actual_size,
        last_command_message_id
    );

    return 0;
}

int connect_state_put_remote_resume(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int32_t time_delta_seconds
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);
    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0' ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for remote-resume PUT.\n");
        return -1;
    }

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_remote_resume_put_state(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id,
            client_now_ms,
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build remote-resume PutStateRequest.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate remote-resume PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for remote-resume PUT.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);
    log_info(
        "[CONNECT STATE] Sending remote-resume Connect State PUT: %zu protobuf bytes\n",
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] Remote-resume PUT request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] Remote-resume PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (response.data != NULL && response.size > 0)
        {
            Spotify__Connectstate__Cluster* cluster =
                spotify__connectstate__cluster__unpack(
                    NULL,
                    response.size,
                    response.data
                );

            if (cluster != NULL)
            {
                log_info(
                    "[CONNECT STATE] Remote-resume response cluster: active_device_id=%s need_full_player_state=%d needs_state_updates=%d\n",
                    cluster->active_device_id != NULL ? cluster->active_device_id : "<empty>",
                    cluster->need_full_player_state ? 1 : 0,
                    cluster->needs_state_updates ? 1 : 0
                );
                connect_state_log_cluster_device_summary(cluster);
                spotify__connectstate__cluster__free_unpacked(cluster, NULL);
            }
            else
            {
                log_warn("[CONNECT STATE] Could not unpack remote-resume response cluster.\n");
            }
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected remote-resume Connect State PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    log_info("[CONNECT STATE] Remote-resume Connect State PUT accepted by Spotify.\n");
    return 0;
}

static int connect_state_build_remote_pause_put_state(
    connect_state_ctx* ctx,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    uint64_t client_now_ms,
    uint8_t** out_buf,
    size_t* out_len
)
{
    if (
        ctx == NULL ||
        out_buf == NULL ||
        out_len == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        !ctx->has_cached_transfer_player ||
        ctx->cached_current_track_uri == NULL ||
        ctx->cached_current_track_uri[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid remote-pause PutState arguments.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache remote-pause last-command metadata.\n");
        return -1;
    }

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;
    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;
    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;
    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;
    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;
    Spotify__Connectstate__ProvidedTrack provided_track =
        SPOTIFY__CONNECTSTATE__PROVIDED_TRACK__INIT;
    Spotify__Connectstate__ContextPlayerOptions player_options =
        SPOTIFY__CONNECTSTATE__CONTEXT_PLAYER_OPTIONS__INIT;
    connect_state_cached_runtime_window runtime_window;
    memset(&runtime_window, 0, sizeof(runtime_window));
    size_t runtime_prev_count = 0;
    size_t runtime_next_count = 0;

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    player_state.session_id = ctx->session_id;
    player_state.timestamp =
        client_now_ms > (uint64_t)INT64_MAX
            ? INT64_MAX
            : (int64_t)client_now_ms;
    player_state.position_as_of_timestamp =
        connect_state_project_cached_position_ms(ctx, client_now_ms);
    player_state.position = player_state.position_as_of_timestamp;
    connect_state_apply_cached_current_track_duration(ctx, &player_state);
    /* Match librespot's runtime paused status shape.
     * Desktop/mobile clients expect paused devices to keep these three
     * state booleans asserted together, with playback_speed=0.0.
     */
    player_state.playback_speed = 0.0;
    player_state.is_playing = 1;
    player_state.is_paused = 1;
    player_state.is_buffering = 1;
    player_state.is_system_initiated = 0;

    ctx->cached_playback_timestamp = player_state.timestamp;
    ctx->cached_position_as_of_timestamp = player_state.position_as_of_timestamp;
    ctx->cached_is_playing = 0;

    ctx->cached_next_runtime_progress_due_ms = 0;

    if (ctx->cached_context_uri != NULL)
        player_state.context_uri = ctx->cached_context_uri;

    if (ctx->cached_context_url != NULL)
        player_state.context_url = ctx->cached_context_url;

    player_options.shuffling_context = ctx->cached_shuffling_context;
    player_options.repeating_context = ctx->cached_repeating_context;
    player_options.repeating_track = ctx->cached_repeating_track;
    player_options.playback_speed =
        (float)(ctx->cached_playback_speed != 0.0
            ? ctx->cached_playback_speed
            : 1.0);
    player_state.options = &player_options;

    provided_track.uri = ctx->cached_current_track_uri;
    provided_track.provider = "context";
    if (ctx->cached_current_track_uid != NULL)
        provided_track.uid = ctx->cached_current_track_uid;
    else if (ctx->cached_current_session_uid != NULL)
        provided_track.uid = ctx->cached_current_session_uid;
    player_state.track = &provided_track;

    if (
        connect_state_attach_cached_runtime_context_window(
            ctx,
            &player_state,
            &runtime_window,
            &runtime_prev_count,
            &runtime_next_count
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to attach F4 runtime context window.\n");
        return -1;
    }

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;
    device.transfer_data.data = NULL;
    device.transfer_data.len = 0;

    log_info(
        "[CONNECT PUT] remote_pause F4 full runtime player-state: prev_tracks=%zu next_tracks=%zu transfer_data_bytes=0\n",
        runtime_prev_count,
        runtime_next_count
    );

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 1;
    request.put_state_reason =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED;
    request.message_id = 0;
    request.last_command_sent_by_device_id =
        (char*)last_command_sent_by_device_id;
    request.last_command_message_id = last_command_message_id;
    request.only_write_player_state = 0;
    request.client_side_timestamp = client_now_ms;
    request.started_playing_at =
        ctx->has_active_since_ms ? ctx->active_since_ms : client_now_ms;
    request.has_been_playing_for_ms =
        client_now_ms >= request.started_playing_at
            ? client_now_ms - request.started_playing_at
            : 0;

    log_info(
        "[CONNECT STATE] Remote pause request timing: client_side_timestamp=%llu started_playing_at=%llu has_been_playing_for_ms=%llu\n",
        (unsigned long long)request.client_side_timestamp,
        (unsigned long long)request.started_playing_at,
        (unsigned long long)request.has_been_playing_for_ms
    );

    log_info(
        "[CONNECT STATE] Remote pause player flags: is_playing=%d is_paused=%d is_buffering=%d playback_speed=%.3f track_uri=%s timestamp_ms=%lld position_ms=%lld duration_ms=%lld prev_tracks=%zu next_tracks=%zu queue_revision=%s\n",
        player_state.is_playing ? 1 : 0,
        player_state.is_paused ? 1 : 0,
        player_state.is_buffering ? 1 : 0,
        player_state.playback_speed,
        provided_track.uri,
        (long long)player_state.timestamp,
        (long long)player_state.position_as_of_timestamp,
        (long long)player_state.duration,
        runtime_prev_count,
        runtime_next_count,
        player_state.queue_revision != NULL ? player_state.queue_revision : "<empty>"
    );

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] Remote-pause PutStateRequest packed size was zero.\n");
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate remote-pause PutStateRequest.\n");
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] Remote-pause PutStateRequest pack size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );
        free(packed);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built remote-pause PutStateRequest: %zu bytes, last_command_message_id=%u\n",
        actual_size,
        last_command_message_id
    );

    return 0;
}

int connect_state_put_remote_pause(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int32_t time_delta_seconds
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);
    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0' ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for remote-pause PUT.\n");
        return -1;
    }

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_remote_pause_put_state(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id,
            client_now_ms,
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build remote-pause PutStateRequest.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate remote-pause PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for remote-pause PUT.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);
    log_info(
        "[CONNECT STATE] Sending remote-pause Connect State PUT: %zu protobuf bytes\n",
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] Remote-pause PUT request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] Remote-pause PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (response.data != NULL && response.size > 0)
        {
            Spotify__Connectstate__Cluster* cluster =
                spotify__connectstate__cluster__unpack(
                    NULL,
                    response.size,
                    response.data
                );

            if (cluster != NULL)
            {
                log_info(
                    "[CONNECT STATE] Remote-pause response cluster: active_device_id=%s need_full_player_state=%d needs_state_updates=%d\n",
                    cluster->active_device_id != NULL ? cluster->active_device_id : "<empty>",
                    cluster->need_full_player_state ? 1 : 0,
                    cluster->needs_state_updates ? 1 : 0
                );
                connect_state_log_cluster_device_summary(cluster);
                spotify__connectstate__cluster__free_unpacked(cluster, NULL);
            }
            else
            {
                log_warn("[CONNECT STATE] Could not unpack remote-pause response cluster.\n");
            }
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected remote-pause Connect State PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    log_info("[CONNECT STATE] Remote-pause Connect State PUT accepted by Spotify.\n");
    return 0;
}


static int connect_state_build_runtime_progress_put_state(
    connect_state_ctx* ctx,
    uint64_t client_now_ms,
    Spotify__Connectstate__PutStateReason put_state_reason,
    const char* log_label,
    uint8_t** out_buf,
    size_t* out_len
)
{
    if (
        ctx == NULL ||
        out_buf == NULL ||
        out_len == NULL ||
        !ctx->has_cached_transfer_player ||
        ctx->cached_current_track_uri == NULL ||
        ctx->cached_current_track_uri[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid F4 runtime-progress PutState arguments.\n");
        return -1;
    }

    *out_buf = NULL;
    *out_len = 0;

    Spotify__Connectstate__Capabilities capabilities =
        SPOTIFY__CONNECTSTATE__CAPABILITIES__INIT;
    Spotify__Connectstate__DeviceInfo device_info =
        SPOTIFY__CONNECTSTATE__DEVICE_INFO__INIT;
    Spotify__Connectstate__PlayerState player_state =
        SPOTIFY__CONNECTSTATE__PLAYER_STATE__INIT;
    Spotify__Connectstate__Device device =
        SPOTIFY__CONNECTSTATE__DEVICE__INIT;
    Spotify__Connectstate__PutStateRequest request =
        SPOTIFY__CONNECTSTATE__PUT_STATE_REQUEST__INIT;
    Spotify__Connectstate__ProvidedTrack provided_track =
        SPOTIFY__CONNECTSTATE__PROVIDED_TRACK__INIT;
    Spotify__Connectstate__ContextPlayerOptions player_options =
        SPOTIFY__CONNECTSTATE__CONTEXT_PLAYER_OPTIONS__INIT;
    connect_state_cached_runtime_window runtime_window;
    memset(&runtime_window, 0, sizeof(runtime_window));
    size_t runtime_prev_count = 0;
    size_t runtime_next_count = 0;

    capabilities.can_be_player = 1;
    capabilities.is_observable = 1;
    capabilities.is_controllable = 1;
    capabilities.supports_transfer_command = 1;
    capabilities.supports_command_request = 1;
    capabilities.command_acks = 1;
    capabilities.supports_gzip_pushes = 1;
    capabilities.needs_full_player_state = 1;
    capabilities.volume_steps = 64;

    static char* supported_types[] = {
        "audio/track",
        "audio/episode"
    };

    capabilities.n_supported_types = 2;
    capabilities.supported_types = supported_types;

    device_info.can_play = 1;
    device_info.volume = connect_state_get_device_volume(ctx);
    device_info.name = ctx->device_name;
    device_info.capabilities = &capabilities;
    device_info.device_software_version = "SwitchSpot/0.0.1";
    device_info.device_type =
        SPOTIFY__CONNECTSTATE__DEVICES__DEVICE_TYPE__GAME_CONSOLE;
    device_info.spirc_version = "3.2.6";
    device_info.device_id = ctx->device_id;
    device_info.is_private_session = 0;
    device_info.is_social_connect = 0;
    device_info.client_id = "";
    device_info.brand = "SwitchSpot";
    device_info.model = "Nintendo Switch";
    device_info.product_id = "SwitchSpot";
    device_info.is_offline = 0;
    device_info.license = "premium";
    device_info.is_group = 0;
    device_info.is_dynamic_device = 0;

    player_state.session_id = ctx->session_id;
    player_state.timestamp =
        client_now_ms > (uint64_t)INT64_MAX
            ? INT64_MAX
            : (int64_t)client_now_ms;

    if (ctx->cached_is_playing)
    {
        player_state.position_as_of_timestamp =
            connect_state_project_cached_position_ms(ctx, client_now_ms);
        player_state.playback_speed =
            ctx->cached_is_buffering
                ? 0.0
                : (ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0);
        player_state.is_playing = 1;
        player_state.is_paused = 0;
        player_state.is_buffering = ctx->cached_is_buffering ? 1 : 0;
    }
    else
    {
        /* F11b: VOLUME_CHANGED can be emitted while paused, but a paused state
         * should not be advertised as playing+buffering. Keep the previous
         * fixed position and report a clean paused player state. */
        player_state.position_as_of_timestamp =
            ctx->cached_position_as_of_timestamp;
        player_state.playback_speed = 0.0;
        player_state.is_playing = 0;
        player_state.is_paused = 1;
        player_state.is_buffering = 0;
    }

    player_state.position = player_state.position_as_of_timestamp;
    connect_state_apply_cached_current_track_duration(ctx, &player_state);
    player_state.is_system_initiated = 0;

    ctx->cached_playback_timestamp = player_state.timestamp;
    ctx->cached_position_as_of_timestamp = player_state.position_as_of_timestamp;

    if (ctx->cached_context_uri != NULL)
        player_state.context_uri = ctx->cached_context_uri;

    if (ctx->cached_context_url != NULL)
        player_state.context_url = ctx->cached_context_url;

    player_options.shuffling_context = ctx->cached_shuffling_context;
    player_options.repeating_context = ctx->cached_repeating_context;
    player_options.repeating_track = ctx->cached_repeating_track;
    player_options.playback_speed =
        (float)(ctx->cached_playback_speed != 0.0
            ? ctx->cached_playback_speed
            : 1.0);
    player_state.options = &player_options;

    provided_track.uri = ctx->cached_current_track_uri;
    provided_track.provider = "context";
    if (ctx->cached_current_track_uid != NULL)
        provided_track.uid = ctx->cached_current_track_uid;
    else if (ctx->cached_current_session_uid != NULL)
        provided_track.uid = ctx->cached_current_session_uid;
    player_state.track = &provided_track;

    if (
        connect_state_attach_cached_runtime_context_window(
            ctx,
            &player_state,
            &runtime_window,
            &runtime_prev_count,
            &runtime_next_count
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to attach F4 runtime progress context window.\n");
        return -1;
    }

    device.device_info = &device_info;
    device.player_state = &player_state;
    device.private_device_info = NULL;
    device.transfer_data.data = NULL;
    device.transfer_data.len = 0;

    request.callback_url = "";
    request.device = &device;
    request.member_type =
        SPOTIFY__CONNECTSTATE__MEMBER_TYPE__CONNECT_STATE;
    request.is_active = 1;
    request.put_state_reason = put_state_reason;
    request.message_id = 0;
    if (
        ctx->cached_has_last_command &&
        ctx->cached_last_command_sent_by_device_id != NULL
    )
    {
        request.last_command_sent_by_device_id =
            ctx->cached_last_command_sent_by_device_id;
        request.last_command_message_id = ctx->cached_last_command_message_id;
    }
    request.only_write_player_state = 0;
    request.client_side_timestamp = client_now_ms;
    request.started_playing_at =
        ctx->has_active_since_ms ? ctx->active_since_ms : client_now_ms;
    request.has_been_playing_for_ms =
        client_now_ms >= request.started_playing_at
            ? client_now_ms - request.started_playing_at
            : 0;

    log_info(
        "[CONNECT STATE] %s state: reason=%d volume=%u timestamp_ms=%lld position_ms=%lld duration_ms=%lld is_paused=%d prev_tracks=%zu next_tracks=%zu queue_revision=%s last_command_message_id=%u transfer_data_bytes=0\n",
        log_label != NULL ? log_label : "runtime player",
        (int)request.put_state_reason,
        device_info.volume,
        (long long)player_state.timestamp,
        (long long)player_state.position_as_of_timestamp,
        (long long)player_state.duration,
        player_state.is_paused ? 1 : 0,
        runtime_prev_count,
        runtime_next_count,
        player_state.queue_revision != NULL ? player_state.queue_revision : "<empty>",
        request.last_command_message_id
    );

    size_t packed_size =
        spotify__connectstate__put_state_request__get_packed_size(&request);

    if (packed_size == 0)
    {
        log_error("[CONNECT STATE] F4 runtime-progress PutStateRequest packed size was zero.\n");
        return -1;
    }

    uint8_t* packed = malloc(packed_size);

    if (packed == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate F4 runtime-progress PutStateRequest.\n");
        return -1;
    }

    size_t actual_size =
        spotify__connectstate__put_state_request__pack(&request, packed);

    if (actual_size != packed_size)
    {
        log_error(
            "[CONNECT STATE] F4 runtime-progress PutStateRequest pack size mismatch. expected=%zu actual=%zu\n",
            packed_size,
            actual_size
        );
        free(packed);
        return -1;
    }

    *out_buf = packed;
    *out_len = actual_size;

    log_info(
        "[CONNECT STATE] Built F4 runtime-progress PutStateRequest: %zu bytes\n",
        actual_size
    );

    return 0;
}



static int connect_state_put_cached_runtime_state_reason(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds,
    Spotify__Connectstate__PutStateReason reason,
    const char* log_label
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for cached runtime state PUT.\n");
        return -1;
    }

    if (!ctx->has_cached_transfer_player)
    {
        log_warn(
            "[CONNECT STATE] Cannot publish %s before active player cache exists.\n",
            log_label != NULL ? log_label : "runtime state"
        );
        return -1;
    }

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_runtime_progress_put_state(
            ctx,
            client_now_ms,
            reason,
            log_label,
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build cached runtime state PUT.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate cached runtime state PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for cached runtime state PUT.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");

    connect_state_http_buffer response;
    response.data = NULL;
    response.size = 0;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    /*
     * This helper publishes the same /connect-state/v1/devices/{id}
     * PutStateRequest shape as the normal runtime-progress path.  It must be
     * an actual HTTP PUT; using libcurl's CURLOPT_POST here turns it into a
     * POST and Spotify rejects that endpoint with HTTP 405.
     */
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SwitchSpot/0.0.1");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    log_info(
        "[CONNECT STATE] PUT cached runtime update: label=%s reason=%d bytes=%zu\n",
        log_label != NULL ? log_label : "runtime state",
        (int)reason,
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);
    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] Cached runtime state PUT failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] Cached runtime state PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected cached runtime state PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    return 0;
}


int connect_state_put_local_seek_ready(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
)
{
    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return 0;

    if (!ctx->cached_is_buffering)
        return 0;

    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    int64_t position_ms = connect_state_project_cached_position_ms(ctx, client_now_ms);
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    ctx->cached_position_as_of_timestamp = position_ms;
    ctx->cached_is_buffering = 0;
    ctx->cached_is_playing = 1;
    ctx->cached_playback_speed =
        ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0;
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressInitialDelayMs;

    log_info(
        "[CONNECT STATE] F29 local seek drain reached target; clearing buffering at position_ms=%lld.\n",
        (long long)position_ms
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        "F29 local seek ready"
    );
}

int connect_state_put_remote_seek(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int64_t position_ms,
    int32_t time_delta_seconds
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0' ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F19 remote seek.\n");
        return -1;
    }

    if (position_ms < 0)
        position_ms = 0;

    if (
        ctx->has_cached_current_track_duration &&
        ctx->cached_current_track_duration_ms > 0 &&
        position_ms > ctx->cached_current_track_duration_ms
    )
    {
        position_ms = ctx->cached_current_track_duration_ms;
    }

    int was_playing = ctx->cached_is_playing ? 1 : 0;
    int64_t rebased_timestamp_ms =
        client_now_ms > (uint64_t)INT64_MAX
            ? INT64_MAX
            : (int64_t)client_now_ms;
    double speed =
        was_playing
            ? (ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0)
            : 0.0;

    ctx->cached_playback_timestamp = rebased_timestamp_ms;
    ctx->cached_position_as_of_timestamp = position_ms;
    ctx->cached_is_playing = was_playing;

    if (was_playing)
    {
        ctx->cached_next_runtime_progress_due_ms = 0;
        ctx->cached_is_buffering = 1;
    }
    else
    {
        ctx->cached_is_buffering = 0;
    }

    if (
        connect_state_rewrite_cached_transfer_data_playback(
            ctx,
            ctx->cached_playback_timestamp,
            ctx->cached_position_as_of_timestamp,
            speed,
            was_playing ? 0 : 1
        ) != 0
    )
    {
        log_error("[CONNECT STATE] F19 failed to refresh cached transfer_data playback for remote seek.\n");
        return -1;
    }

    log_info(
        "[CONNECT STATE] F19 applied remote seek/rebuffer: position_ms=%lld duration_ms=%lld playing=%d message_id=%u\n",
        (long long)position_ms,
        (long long)(ctx->has_cached_current_track_duration ? ctx->cached_current_track_duration_ms : 0),
        was_playing,
        last_command_message_id
    );

    if (was_playing)
    {
        if (
            connect_state_cache_last_command(
                ctx,
                last_command_sent_by_device_id,
                last_command_message_id
            ) != 0
        )
        {
            log_error("[CONNECT STATE] F29 failed to cache remote-seek last-command metadata.\n");
            return -1;
        }

        log_info(
            "[CONNECT STATE] F29 publishing seek buffering state: position_ms=%lld message_id=%u\n",
            (long long)position_ms,
            last_command_message_id
        );

        return connect_state_put_cached_runtime_state_reason(
            ctx,
            country,
            bearer_token,
            client_token,
            connection_id,
            time_delta_seconds,
            SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
            "F29 remote seek buffering"
        );
    }

    return connect_state_put_remote_pause(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        last_command_sent_by_device_id,
        last_command_message_id,
        time_delta_seconds
    );
}

static int connect_state_apply_cached_skip(
    connect_state_ctx* ctx,
    int direction,
    int skip_prev_allow_seeking,
    uint64_t client_now_ms,
    size_t* out_old_index,
    size_t* out_new_index,
    const char** out_new_track_uri
)
{
    if (out_old_index != NULL)
        *out_old_index = 0;
    if (out_new_index != NULL)
        *out_new_index = 0;
    if (out_new_track_uri != NULL)
        *out_new_track_uri = NULL;

    if (
        ctx == NULL ||
        !ctx->cached_has_resolved_current_track_index ||
        ctx->cached_resolved_context_tracks == NULL ||
        ctx->cached_n_resolved_context_tracks == 0 ||
        ctx->cached_resolved_current_track_index >= ctx->cached_n_resolved_context_tracks
    )
    {
        log_warn(
            "[CONNECT STATE] F15 cannot apply skip: no resolved context window cached.\n"
        );
        return -1;
    }

    size_t old_index = ctx->cached_resolved_current_track_index;
    size_t new_index = old_index;

    if (direction > 0)
    {
        if (old_index + 1 < ctx->cached_n_resolved_context_tracks)
            new_index = old_index + 1;
        else
            log_warn(
                "[CONNECT STATE] F15 skip_next requested at end of cached context; staying on current track.\n"
            );
    }
    else if (direction < 0)
    {
        int64_t current_position_ms =
            connect_state_project_cached_position_ms(ctx, client_now_ms);

        if (current_position_ms < 0)
            current_position_ms = 0;

        if (
            skip_prev_allow_seeking &&
            current_position_ms >
            (int64_t)kConnectStateSkipPrevRestartThresholdMs
        )
        {
            new_index = old_index;
            log_info(
                "[CONNECT STATE] F32 skip_prev allow_seeking=true; restarting current track instead of moving previous: index=%zu position_ms=%lld threshold_ms=%d.\n",
                old_index,
                (long long)current_position_ms,
                kConnectStateSkipPrevRestartThresholdMs
            );
        }
        else if (old_index > 0)
        {
            new_index = old_index - 1;
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F15 skip_prev requested at start of cached context; restarting current track state.\n"
            );
        }
    }
    else
    {
        log_error("[CONNECT STATE] F15 invalid skip direction %d.\n", direction);
        return -1;
    }

    const connect_state_resolved_context_track* target =
        &ctx->cached_resolved_context_tracks[new_index];

    if (target->uri == NULL || target->uri[0] == '\0')
    {
        log_error(
            "[CONNECT STATE] F15 skip target at index %zu has no URI.\n",
            new_index
        );
        return -1;
    }

    char* uri_copy = connect_state_strdup(target->uri);
    char* uid_copy = connect_state_strdup(target->uid);

    if (uri_copy == NULL || (target->uid != NULL && uid_copy == NULL))
    {
        free(uri_copy);
        free(uid_copy);
        log_error("[CONNECT STATE] F15 failed to copy skip target URI/UID.\n");
        return -1;
    }

    free(ctx->cached_current_track_uri);
    free(ctx->cached_current_track_uid);
    ctx->cached_current_track_uri = uri_copy;
    ctx->cached_current_track_uid = uid_copy;
    ctx->cached_resolved_current_track_index = new_index;
    ctx->cached_has_resolved_current_track_index = 1;

    /* Track changed, so the old duration is no longer valid. F5 will refill it
     * from metadata once spotifymgr requests the new current track duration. */
    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;

    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    if (ctx->cached_is_playing)
    {
        ctx->cached_playback_speed =
            ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0;
        ctx->cached_next_runtime_progress_due_ms =
            client_now_ms + (uint64_t)kConnectStateRuntimeProgressIntervalMs;
    }

    if (out_old_index != NULL)
        *out_old_index = old_index;
    if (out_new_index != NULL)
        *out_new_index = new_index;
    if (out_new_track_uri != NULL)
        *out_new_track_uri = ctx->cached_current_track_uri;

    return 0;
}

static int connect_state_append_cached_queue_track(
    connect_state_ctx* ctx,
    const char* track_uri
)
{
    if (ctx == NULL || track_uri == NULL || track_uri[0] == '\0')
        return -1;

    connect_state_resolved_context_track* grown =
        realloc(
            ctx->cached_queue_tracks,
            sizeof(*grown) * (ctx->cached_n_queue_tracks + 1)
        );

    if (grown == NULL)
        return -1;

    ctx->cached_queue_tracks = grown;
    size_t index = ctx->cached_n_queue_tracks;
    ctx->cached_queue_tracks[index].uri = connect_state_strdup(track_uri);
    ctx->cached_queue_tracks[index].uid = NULL;

    if (ctx->cached_queue_tracks[index].uri == NULL)
        return -1;

    ctx->cached_n_queue_tracks += 1;
    return 0;
}

int connect_state_put_remote_add_to_queue(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    const char* track_uri,
    int32_t time_delta_seconds
)
{
    if (
        ctx == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        track_uri == NULL ||
        track_uri[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F16 add_to_queue.\n");
        return -1;
    }

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache F16 add_to_queue last-command metadata.\n");
        return -1;
    }

    if (connect_state_append_cached_queue_track(ctx, track_uri) != 0)
    {
        log_error("[CONNECT STATE] F16 failed to append queued track: %s\n", track_uri);
        return -1;
    }

    log_info(
        "[CONNECT STATE] F16 applied remote add_to_queue: track_uri=%s queue_tracks=%zu message_id=%u\n",
        track_uri,
        ctx->cached_n_queue_tracks,
        last_command_message_id
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        "F16 remote add_to_queue"
    );
}

static int connect_state_pop_cached_queue_track(
    connect_state_ctx* ctx,
    char** out_uri,
    char** out_uid
)
{
    if (out_uri != NULL)
        *out_uri = NULL;
    if (out_uid != NULL)
        *out_uid = NULL;

    if (
        ctx == NULL ||
        ctx->cached_queue_tracks == NULL ||
        ctx->cached_n_queue_tracks == 0
    )
    {
        return 0;
    }

    char* uri = ctx->cached_queue_tracks[0].uri;
    char* uid = ctx->cached_queue_tracks[0].uid;

    if (ctx->cached_n_queue_tracks > 1)
    {
        memmove(
            &ctx->cached_queue_tracks[0],
            &ctx->cached_queue_tracks[1],
            sizeof(*ctx->cached_queue_tracks) * (ctx->cached_n_queue_tracks - 1)
        );
        ctx->cached_n_queue_tracks -= 1;
    }
    else
    {
        free(ctx->cached_queue_tracks);
        ctx->cached_queue_tracks = NULL;
        ctx->cached_n_queue_tracks = 0;
    }

    if (out_uri != NULL)
        *out_uri = uri;
    else
        free(uri);

    if (out_uid != NULL)
        *out_uid = uid;
    else
        free(uid);

    return 1;
}

static int connect_state_apply_auto_advance_next(
    connect_state_ctx* ctx,
    uint64_t client_now_ms,
    const char** out_track_uri,
    int* out_selected_from_queue
)
{
    if (out_track_uri != NULL)
        *out_track_uri = NULL;
    if (out_selected_from_queue != NULL)
        *out_selected_from_queue = 0;

    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return -1;

    char* next_uri = NULL;
    char* next_uid = NULL;
    int selected_from_queue = 0;
    size_t old_index = ctx->cached_resolved_current_track_index;
    size_t new_index = old_index;

    if (connect_state_pop_cached_queue_track(ctx, &next_uri, &next_uid) > 0)
    {
        selected_from_queue = 1;
    }
    else if (
        ctx->cached_has_resolved_current_track_index &&
        ctx->cached_resolved_context_tracks != NULL &&
        ctx->cached_n_resolved_context_tracks > 0 &&
        ctx->cached_resolved_current_track_index + 1 < ctx->cached_n_resolved_context_tracks
    )
    {
        new_index = ctx->cached_resolved_current_track_index + 1;
        const connect_state_resolved_context_track* target =
            &ctx->cached_resolved_context_tracks[new_index];

        if (target->uri == NULL || target->uri[0] == '\0')
            return -1;

        next_uri = connect_state_strdup(target->uri);
        next_uid = target->uid != NULL ? connect_state_strdup(target->uid) : NULL;

        if (next_uri == NULL || (target->uid != NULL && next_uid == NULL))
        {
            free(next_uri);
            free(next_uid);
            return -1;
        }

        ctx->cached_resolved_current_track_index = new_index;
        ctx->cached_has_resolved_current_track_index = 1;
    }
    else
    {
        int64_t final_position_ms = connect_state_project_cached_position_ms(ctx, client_now_ms);
        if (ctx->has_cached_current_track_duration && ctx->cached_current_track_duration_ms > 0)
            final_position_ms = ctx->cached_current_track_duration_ms;

        ctx->cached_position_as_of_timestamp = final_position_ms;
        ctx->cached_playback_timestamp =
            client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
        ctx->cached_playback_speed = 0.0;
        ctx->cached_is_playing = 0;
        ctx->cached_next_runtime_progress_due_ms = 0;

        log_info(
            "[CONNECT STATE] F25 end-of-track has no next queue/context track; publishing paused end state. position_ms=%lld\n",
            (long long)ctx->cached_position_as_of_timestamp
        );
        return 0;
    }

    if (next_uri == NULL || next_uri[0] == '\0')
    {
        free(next_uri);
        free(next_uid);
        return -1;
    }

    free(ctx->cached_current_track_uri);
    free(ctx->cached_current_track_uid);
    ctx->cached_current_track_uri = next_uri;
    ctx->cached_current_track_uid = next_uid;

    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;
    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    ctx->cached_playback_speed = 1.0;
    ctx->cached_is_playing = 1;
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressInitialDelayMs;

    log_info(
        "[CONNECT STATE] F25 auto-advance selected %s track: old_index=%zu new_index=%zu remaining_queue=%zu track_uri=%s\n",
        selected_from_queue ? "queued" : "context",
        old_index,
        new_index,
        ctx->cached_n_queue_tracks,
        ctx->cached_current_track_uri
    );

    if (out_track_uri != NULL)
        *out_track_uri = ctx->cached_current_track_uri;
    if (out_selected_from_queue != NULL)
        *out_selected_from_queue = selected_from_queue;

    return 1;
}

int connect_state_put_auto_advance_next(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds,
    const char** out_track_uri
)
{
    if (out_track_uri != NULL)
        *out_track_uri = NULL;

    if (ctx == NULL)
    {
        log_error("[CONNECT STATE] Invalid arguments for F25 auto-advance.\n");
        return -1;
    }

    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    const char* next_track_uri = NULL;
    int selected_from_queue = 0;
    int advance_result = connect_state_apply_auto_advance_next(
        ctx,
        client_now_ms,
        &next_track_uri,
        &selected_from_queue
    );

    if (advance_result < 0)
    {
        log_error("[CONNECT STATE] F25 failed to choose auto-advance target.\n");
        return -1;
    }

    if (
        connect_state_put_cached_runtime_state_reason(
            ctx,
            country,
            bearer_token,
            client_token,
            connection_id,
            time_delta_seconds,
            SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
            advance_result > 0
                ? (selected_from_queue
                    ? "F25 auto-advance queued track"
                    : "F25 auto-advance context track")
                : "F25 auto-advance stopped at context end"
        ) != 0
    )
    {
        return -1;
    }

    if (advance_result > 0 && out_track_uri != NULL)
        *out_track_uri = next_track_uri;

    return advance_result;
}

static void connect_state_free_queue_track_fields(connect_state_resolved_context_track* track)
{
    if (track == NULL)
        return;

    free(track->uri);
    free(track->uid);
    track->uri = NULL;
    track->uid = NULL;
}

static int connect_state_drop_cached_queue_prefix(connect_state_ctx* ctx, size_t count)
{
    if (ctx == NULL || ctx->cached_queue_tracks == NULL || ctx->cached_n_queue_tracks == 0 || count == 0)
        return 0;

    if (count > ctx->cached_n_queue_tracks)
        count = ctx->cached_n_queue_tracks;

    for (size_t i = 0; i < count; ++i)
        connect_state_free_queue_track_fields(&ctx->cached_queue_tracks[i]);

    if (count < ctx->cached_n_queue_tracks)
    {
        memmove(
            &ctx->cached_queue_tracks[0],
            &ctx->cached_queue_tracks[count],
            sizeof(*ctx->cached_queue_tracks) * (ctx->cached_n_queue_tracks - count)
        );
        ctx->cached_n_queue_tracks -= count;
    }
    else
    {
        free(ctx->cached_queue_tracks);
        ctx->cached_queue_tracks = NULL;
        ctx->cached_n_queue_tracks = 0;
    }

    return 0;
}

static int connect_state_apply_queue_preview_selection(
    connect_state_ctx* ctx,
    size_t preview_index,
    uint64_t client_now_ms,
    const char** out_track_uri,
    int* out_from_queue,
    int* out_has_context_index,
    int* out_context_index
)
{
    if (out_track_uri != NULL)
        *out_track_uri = NULL;
    if (out_from_queue != NULL)
        *out_from_queue = 0;
    if (out_has_context_index != NULL)
        *out_has_context_index = 0;
    if (out_context_index != NULL)
        *out_context_index = 0;

    if (ctx == NULL || !ctx->has_cached_transfer_player)
        return -1;

    const size_t queue_count = ctx->cached_n_queue_tracks;
    char* selected_uri = NULL;
    char* selected_uid = NULL;
    int selected_from_queue = 0;
    int has_context_index = 0;
    size_t selected_context_index = 0;

    if (preview_index < queue_count)
    {
        connect_state_resolved_context_track* selected = &ctx->cached_queue_tracks[preview_index];
        if (selected->uri == NULL || selected->uri[0] == '\0')
            return -1;

        selected_uri = connect_state_strdup(selected->uri);
        selected_uid = selected->uid != NULL ? connect_state_strdup(selected->uid) : NULL;
        if (selected_uri == NULL || (selected->uid != NULL && selected_uid == NULL))
        {
            free(selected_uri);
            free(selected_uid);
            return -1;
        }

        /* Remove all explicit queue items up to and including the chosen one.
         * Remaining explicit queue items stay queued after the chosen track. */
        connect_state_drop_cached_queue_prefix(ctx, preview_index + 1);
        selected_from_queue = 1;
    }
    else
    {
        size_t context_offset = preview_index - queue_count;

        if (
            !ctx->cached_has_resolved_current_track_index ||
            ctx->cached_resolved_context_tracks == NULL ||
            ctx->cached_n_resolved_context_tracks == 0
        )
        {
            return -1;
        }

        selected_context_index =
            ctx->cached_resolved_current_track_index + 1 + context_offset;

        if (selected_context_index >= ctx->cached_n_resolved_context_tracks)
            return -1;

        connect_state_resolved_context_track* selected =
            &ctx->cached_resolved_context_tracks[selected_context_index];
        if (selected->uri == NULL || selected->uri[0] == '\0')
            return -1;

        selected_uri = connect_state_strdup(selected->uri);
        selected_uid = selected->uid != NULL ? connect_state_strdup(selected->uid) : NULL;
        if (selected_uri == NULL || (selected->uid != NULL && selected_uid == NULL))
        {
            free(selected_uri);
            free(selected_uid);
            return -1;
        }

        /* Choosing a context item skips over all explicit queued tracks before
         * it, matching Spotify's queue drawer behavior. */
        connect_state_drop_cached_queue_prefix(ctx, queue_count);
        ctx->cached_resolved_current_track_index = selected_context_index;
        ctx->cached_has_resolved_current_track_index = 1;
        has_context_index = 1;
    }

    free(ctx->cached_current_track_uri);
    free(ctx->cached_current_track_uid);
    ctx->cached_current_track_uri = selected_uri;
    ctx->cached_current_track_uid = selected_uid;

    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;
    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    ctx->cached_playback_speed = 1.0;
    ctx->cached_is_playing = 1;
    ctx->cached_is_buffering = 0;
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressInitialDelayMs;

    log_info(
        "[CONNECT STATE] F38 queue drawer selected %s item preview_index=%zu remaining_queue=%zu context_index=%zu track_uri=%s\n",
        selected_from_queue ? "explicit-queue" : "context",
        preview_index,
        ctx->cached_n_queue_tracks,
        has_context_index ? selected_context_index : 0,
        ctx->cached_current_track_uri
    );

    if (out_track_uri != NULL)
        *out_track_uri = ctx->cached_current_track_uri;
    if (out_from_queue != NULL)
        *out_from_queue = selected_from_queue;
    if (out_has_context_index != NULL)
        *out_has_context_index = has_context_index;
    if (out_context_index != NULL)
        *out_context_index = has_context_index ? (int)selected_context_index : 0;

    return 0;
}

int connect_state_put_queue_preview_selection(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    size_t preview_index,
    int32_t time_delta_seconds,
    const char** out_track_uri
)
{
    if (out_track_uri != NULL)
        *out_track_uri = NULL;

    if (ctx == NULL || last_command_sent_by_device_id == NULL)
        return -1;

    if (connect_state_cache_last_command(ctx, last_command_sent_by_device_id, last_command_message_id) != 0)
        return -1;

    uint64_t client_now_ms = connect_state_now_ms_with_delta(time_delta_seconds);
    const char* selected_track_uri = NULL;
    int selected_from_queue = 0;
    int has_context_index = 0;
    int context_index = 0;

    if (connect_state_apply_queue_preview_selection(
        ctx,
        preview_index,
        client_now_ms,
        &selected_track_uri,
        &selected_from_queue,
        &has_context_index,
        &context_index
    ) != 0)
    {
        log_error("[CONNECT STATE] F38 failed to apply queue drawer selection. preview_index=%zu\n", preview_index);
        return -1;
    }

    if (connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        selected_from_queue
            ? "F38 queue drawer selected explicit queue track"
            : "F38 queue drawer selected context track"
    ) != 0)
    {
        return -1;
    }

    if (out_track_uri != NULL)
        *out_track_uri = selected_track_uri;

    return 0;
}


static int connect_state_apply_cached_play_track_uri(
    connect_state_ctx* ctx,
    const char* track_uri,
    int has_track_index,
    int track_index,
    uint64_t client_now_ms,
    size_t* out_old_index,
    size_t* out_new_index,
    const char** out_new_track_uri
)
{
    if (ctx == NULL || track_uri == NULL || track_uri[0] == '\0')
        return -1;

    size_t old_index = 0;
    if (ctx->cached_has_resolved_current_track_index)
        old_index = ctx->cached_resolved_current_track_index;

    size_t new_index = 0;
    int found_index = 0;

    if (
        has_track_index &&
        track_index >= 0 &&
        ctx->cached_resolved_context_tracks != NULL &&
        (size_t)track_index < ctx->cached_n_resolved_context_tracks
    )
    {
        const connect_state_resolved_context_track* indexed =
            &ctx->cached_resolved_context_tracks[(size_t)track_index];
        if (
            indexed->uri != NULL &&
            indexed->uri[0] != '\0' &&
            strcmp(indexed->uri, track_uri) == 0
        )
        {
            new_index = (size_t)track_index;
            found_index = 1;
        }
    }

    if (!found_index && ctx->cached_resolved_context_tracks != NULL)
    {
        for (size_t i = 0; i < ctx->cached_n_resolved_context_tracks; ++i)
        {
            const connect_state_resolved_context_track* candidate =
                &ctx->cached_resolved_context_tracks[i];
            if (
                candidate->uri != NULL &&
                strcmp(candidate->uri, track_uri) == 0
            )
            {
                new_index = i;
                found_index = 1;
                break;
            }
        }
    }

    const char* uid_source = NULL;
    if (found_index)
    {
        uid_source = ctx->cached_resolved_context_tracks[new_index].uid;
    }

    char* uri_copy = connect_state_strdup(track_uri);
    char* uid_copy = uid_source != NULL ? connect_state_strdup(uid_source) : NULL;

    if (uri_copy == NULL || (uid_source != NULL && uid_copy == NULL))
    {
        free(uri_copy);
        free(uid_copy);
        log_error("[CONNECT STATE] F21 failed to copy play/skip_to target URI/UID.\n");
        return -1;
    }

    free(ctx->cached_current_track_uri);
    free(ctx->cached_current_track_uid);
    ctx->cached_current_track_uri = uri_copy;
    ctx->cached_current_track_uid = uid_copy;

    if (found_index)
    {
        ctx->cached_resolved_current_track_index = new_index;
        ctx->cached_has_resolved_current_track_index = 1;
    }
    else
    {
        ctx->cached_has_resolved_current_track_index = 0;
        log_warn(
            "[CONNECT STATE] F21 play/skip_to target %s was not found in cached context; publishing without a resolved index.\n",
            track_uri
        );
    }

    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;
    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    ctx->cached_is_playing = 1;
    ctx->cached_playback_speed =
        ctx->cached_playback_speed != 0.0 ? ctx->cached_playback_speed : 1.0;
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressIntervalMs;

    if (out_old_index != NULL)
        *out_old_index = old_index;
    if (out_new_index != NULL)
        *out_new_index = found_index ? new_index : 0;
    if (out_new_track_uri != NULL)
        *out_new_track_uri = ctx->cached_current_track_uri;

    return 0;
}

int connect_state_put_remote_play_track(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    const char* track_uri,
    int has_track_index,
    int track_index,
    int32_t time_delta_seconds
)
{
    if (
        ctx == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        track_uri == NULL ||
        track_uri[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F21 remote play/skip_to.\n");
        return -1;
    }

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache F21 play/skip_to last-command metadata.\n");
        return -1;
    }

    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    size_t old_index = 0;
    size_t new_index = 0;
    const char* new_track_uri = NULL;

    if (
        connect_state_apply_cached_play_track_uri(
            ctx,
            track_uri,
            has_track_index,
            track_index,
            client_now_ms,
            &old_index,
            &new_index,
            &new_track_uri
        ) != 0
    )
    {
        return -1;
    }

    log_info(
        "[CONNECT STATE] F21 applied remote play/skip_to: old_index=%zu new_index=%zu has_index=%d requested_index=%d track_uri=%s message_id=%u\n",
        old_index,
        new_index,
        has_track_index ? 1 : 0,
        track_index,
        new_track_uri != NULL ? new_track_uri : "<missing>",
        last_command_message_id
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        "F21 remote play skip_to"
    );
}


static char* connect_state_make_context_url_from_uri(const char* context_uri)
{
    if (context_uri == NULL || context_uri[0] == '\0')
        return NULL;

    const char prefix[] = "context://";
    size_t len = strlen(prefix) + strlen(context_uri) + 1;
    char* value = malloc(len);

    if (value == NULL)
        return NULL;

    snprintf(value, len, "%s%s", prefix, context_uri);
    return value;
}

int connect_state_put_local_playlist_track(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    const char* context_uri,
    const char* const* track_uris,
    size_t n_tracks,
    size_t selected_index,
    int32_t time_delta_seconds
)
{
    if (
        ctx == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0' ||
        context_uri == NULL ||
        context_uri[0] == '\0' ||
        track_uris == NULL ||
        n_tracks == 0 ||
        selected_index >= n_tracks ||
        track_uris[selected_index] == NULL ||
        track_uris[selected_index][0] == '\0'
    )
    {
        log_error("[CONNECT STATE] F45 invalid local playlist track activation arguments.\n");
        return -1;
    }

    connect_state_resolved_context_track* resolved_tracks = calloc(
        n_tracks,
        sizeof(connect_state_resolved_context_track)
    );
    char* context_uri_copy = connect_state_strdup(context_uri);
    char* context_url_copy = connect_state_make_context_url_from_uri(context_uri);
    char* current_track_uri_copy = connect_state_strdup(track_uris[selected_index]);

    if (
        resolved_tracks == NULL ||
        context_uri_copy == NULL ||
        context_url_copy == NULL ||
        current_track_uri_copy == NULL
    )
    {
        free(resolved_tracks);
        free(context_uri_copy);
        free(context_url_copy);
        free(current_track_uri_copy);
        log_error("[CONNECT STATE] F45 failed to allocate local playlist context cache.\n");
        return -1;
    }

    for (size_t i = 0; i < n_tracks; ++i)
    {
        if (track_uris[i] == NULL || track_uris[i][0] == '\0')
            continue;

        resolved_tracks[i].uri = connect_state_strdup(track_uris[i]);
        resolved_tracks[i].uid = NULL;

        if (resolved_tracks[i].uri == NULL)
        {
            for (size_t j = 0; j <= i; ++j)
                free(resolved_tracks[j].uri);
            free(resolved_tracks);
            free(context_uri_copy);
            free(context_url_copy);
            free(current_track_uri_copy);
            log_error("[CONNECT STATE] F45 failed to copy local playlist track URI.\n");
            return -1;
        }
    }

    int old_shuffle = ctx->cached_shuffling_context;
    int old_repeat_context = ctx->cached_repeating_context;
    int old_repeat_track = ctx->cached_repeating_track;
    uint32_t old_volume = ctx->cached_device_volume;

    connect_state_clear_cached_transfer_player(ctx);

    ctx->cached_context_uri = context_uri_copy;
    ctx->cached_context_url = context_url_copy;
    ctx->cached_current_track_uri = current_track_uri_copy;
    ctx->cached_current_track_uid = NULL;
    ctx->cached_current_session_uid = NULL;
    ctx->cached_transfer_data = NULL;
    ctx->cached_transfer_data_len = 0;
    ctx->cached_resolved_context_tracks = resolved_tracks;
    ctx->cached_n_resolved_context_tracks = n_tracks;
    ctx->cached_resolved_current_track_index = selected_index;
    ctx->cached_has_resolved_current_track_index = 1;
    ctx->cached_current_track_duration_ms = 0;
    ctx->has_cached_current_track_duration = 0;
    ctx->cached_is_playing = 1;
    ctx->cached_is_buffering = 0;
    ctx->cached_playback_speed = 1.0;
    ctx->cached_shuffling_context = old_shuffle;
    ctx->cached_repeating_context = old_repeat_context;
    ctx->cached_repeating_track = old_repeat_track;
    ctx->cached_device_volume = old_volume;

    uint64_t client_now_ms = connect_state_now_ms_with_delta(time_delta_seconds);
    ctx->cached_playback_timestamp =
        client_now_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)client_now_ms;
    ctx->cached_position_as_of_timestamp = 0;
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressIntervalMs;
    ctx->has_cached_transfer_player = 1;

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] F45 failed to cache local playlist command metadata.\n");
        return -1;
    }

    log_info(
        "[CONNECT STATE] F45 activated local playlist context: context_uri=%s selected_index=%zu tracks=%zu track_uri=%s message_id=%u\n",
        ctx->cached_context_uri != NULL ? ctx->cached_context_uri : "<missing>",
        selected_index,
        n_tracks,
        ctx->cached_current_track_uri != NULL ? ctx->cached_current_track_uri : "<missing>",
        last_command_message_id
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        "F45 local playlist track select"
    );
}

int connect_state_put_remote_skip(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int direction,
    int skip_prev_allow_seeking,
    int32_t time_delta_seconds
)
{
    if (
        ctx == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F15 remote skip.\n");
        return -1;
    }

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache F15 skip last-command metadata.\n");
        return -1;
    }

    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    size_t old_index = 0;
    size_t new_index = 0;
    const char* new_track_uri = NULL;

    if (
        connect_state_apply_cached_skip(
            ctx,
            direction,
            skip_prev_allow_seeking,
            client_now_ms,
            &old_index,
            &new_index,
            &new_track_uri
        ) != 0
    )
    {
        return -1;
    }

    log_info(
        "[CONNECT STATE] F15 applied remote %s: old_index=%zu new_index=%zu track_uri=%s playing=%d message_id=%u\n",
        direction > 0 ? "skip_next" : "skip_prev",
        old_index,
        new_index,
        new_track_uri != NULL ? new_track_uri : "<missing>",
        ctx->cached_is_playing ? 1 : 0,
        last_command_message_id
    );
    log_info(
        "[CONNECT STATE] F22 skip Connect state updated; spotifymgr will queue local audio for the selected track after the PUT.\n"
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        direction > 0 ? "F15 remote skip_next" : "F15 remote skip_prev"
    );
}

int connect_state_put_remote_player_options(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int has_shuffling_context,
    int shuffling_context,
    int has_repeating_context,
    int repeating_context,
    int has_repeating_track,
    int repeating_track,
    int32_t time_delta_seconds
)
{
    if (
        ctx == NULL ||
        last_command_sent_by_device_id == NULL ||
        last_command_sent_by_device_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F14 remote player options.\n");
        return -1;
    }

    if (
        connect_state_cache_last_command(
            ctx,
            last_command_sent_by_device_id,
            last_command_message_id
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to cache F14 options last-command metadata.\n");
        return -1;
    }

    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    if (has_shuffling_context)
    {
        int old_shuffle = ctx->cached_shuffling_context ? 1 : 0;
        int new_shuffle = shuffling_context ? 1 : 0;

        if (!old_shuffle && new_shuffle)
        {
            if (
                connect_state_shuffle_cached_context_after_current(
                    ctx,
                    last_command_message_id,
                    client_now_ms,
                    "F42 remote shuffle enabled"
                ) < 0
            )
            {
                log_warn(
                    "[CONNECT STATE] F42 shuffle enable requested but context order was not changed.\n"
                );
            }
        }
        else if (old_shuffle && !new_shuffle)
        {
            if (connect_state_restore_unshuffled_context_order(ctx) < 0)
            {
                log_warn(
                    "[CONNECT STATE] F42 shuffle disable requested but context order was not restored.\n"
                );
            }
        }

        ctx->cached_shuffling_context = new_shuffle;
    }
    if (has_repeating_context)
        ctx->cached_repeating_context = repeating_context ? 1 : 0;
    if (has_repeating_track)
        ctx->cached_repeating_track = repeating_track ? 1 : 0;

    log_info(
        "[CONNECT STATE] F14 applied remote player options: shuffle=%d:%d repeat_context=%d:%d repeat_track=%d:%d message_id=%u\n",
        has_shuffling_context ? 1 : 0,
        ctx->cached_shuffling_context,
        has_repeating_context ? 1 : 0,
        ctx->cached_repeating_context,
        has_repeating_track ? 1 : 0,
        ctx->cached_repeating_track,
        last_command_message_id
    );

    return connect_state_put_cached_runtime_state_reason(
        ctx,
        country,
        bearer_token,
        client_token,
        connection_id,
        time_delta_seconds,
        SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
        "F14 remote player options"
    );
}

int connect_state_apply_remote_volume(
    connect_state_ctx* ctx,
    int32_t volume,
    uint32_t message_id
)
{
    if (ctx == NULL)
        return -1;

    uint32_t clamped = connect_state_clamp_volume_i32(volume);
    uint32_t old_volume = connect_state_get_device_volume(ctx);

    ctx->cached_device_volume = clamped;

    if (old_volume == clamped)
    {
        log_info(
            "[CONNECT STATE] F11 remote volume unchanged: volume=%u message_id=%u\n",
            clamped,
            message_id
        );
        return 0;
    }

    log_info(
        "[CONNECT STATE] F11 applied remote volume: old=%u new=%u message_id=%u\n",
        old_volume,
        clamped,
        message_id
    );

    return 1;
}

int connect_state_put_volume_changed(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F11 volume-changed PUT.\n");
        return -1;
    }

    if (!ctx->has_cached_transfer_player)
    {
        log_info(
            "[CONNECT STATE] F11 volume changed before active player cache exists; skipping Connect State PUT for now. volume=%u\n",
            connect_state_get_device_volume(ctx)
        );
        return 0;
    }

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_runtime_progress_put_state(
            ctx,
            client_now_ms,
            SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__VOLUME_CHANGED,
            "F11 volume changed",
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build F11 volume-changed PutStateRequest.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate F11 volume-changed PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for F11 volume-changed PUT.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);
    log_info(
        "[CONNECT STATE] Sending F11 volume-changed PUT: %zu protobuf bytes volume=%u\n",
        protobuf_body_len,
        connect_state_get_device_volume(ctx)
    );

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    if (res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] F11 volume-changed PUT failed: %s\n",
            curl_easy_strerror(res)
        );
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        free(response.data);
        free(url);
        free(protobuf_body);
        return -1;
    }

    log_info(
        "[CONNECT STATE] F11 volume-changed PUT HTTP status=%ld response_bytes=%zu\n",
        status,
        response.size
    );

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
    free(protobuf_body);

    return (status >= 200 && status < 300) ? 0 : -1;
}

int connect_state_put_runtime_progress(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
)
{
    uint64_t client_now_ms =
        connect_state_now_ms_with_delta(time_delta_seconds);

    if (
        ctx == NULL ||
        ctx->device_id == NULL ||
        bearer_token == NULL ||
        bearer_token[0] == '\0' ||
        client_token == NULL ||
        client_token[0] == '\0' ||
        connection_id == NULL ||
        connection_id[0] == '\0'
    )
    {
        log_error("[CONNECT STATE] Invalid arguments for F4 runtime-progress PUT.\n");
        return -1;
    }

    if (
        !ctx->has_cached_transfer_player ||
        !ctx->cached_is_playing ||
        ctx->cached_next_runtime_progress_due_ms == 0 ||
        client_now_ms < ctx->cached_next_runtime_progress_due_ms
    )
    {
        return 0;
    }

    /*
     * Throttle before the network PUT so transient HTTP failures do not turn
     * spotifymgr_update() into a tight retry loop.
     */
    ctx->cached_next_runtime_progress_due_ms =
        client_now_ms + (uint64_t)kConnectStateRuntimeProgressIntervalMs;

    if (country == NULL || country[0] == '\0')
        country = "IL";

    uint8_t* protobuf_body = NULL;
    size_t protobuf_body_len = 0;

    if (
        connect_state_build_runtime_progress_put_state(
            ctx,
            client_now_ms,
            SPOTIFY__CONNECTSTATE__PUT_STATE_REASON__PLAYER_STATE_CHANGED,
            "F4 runtime progress",
            &protobuf_body,
            &protobuf_body_len
        ) != 0
    )
    {
        log_error("[CONNECT STATE] Failed to build F4 runtime-progress PutStateRequest.\n");
        return -1;
    }

    uint32_t salt = (uint32_t)armGetSystemTick();

    size_t url_len = snprintf(
        NULL,
        0,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    char* url = malloc(url_len + 1);

    if (url == NULL)
    {
        log_error("[CONNECT STATE] Failed to allocate F4 runtime-progress PUT URL.\n");
        free(protobuf_body);
        return -1;
    }

    snprintf(
        url,
        url_len + 1,
        "https://spclient.wg.spotify.com:443/connect-state/v1/devices/%s?product=0&country=%s&salt=%u",
        ctx->device_id,
        country,
        salt
    );

    CURL* curl = curl_easy_init();

    if (curl == NULL)
    {
        log_error("[CONNECT STATE] curl_easy_init failed for F4 runtime-progress PUT.\n");
        free(url);
        free(protobuf_body);
        return -1;
    }

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer_token
    );

    char client_token_header[4096];
    snprintf(
        client_token_header,
        sizeof(client_token_header),
        "client-token: %s",
        client_token
    );

    char connection_id_header[4096];
    snprintf(
        connection_id_header,
        sizeof(connection_id_header),
        "X-Spotify-Connection-Id: %s",
        connection_id
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, "Content-Type: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    headers = curl_slist_append(headers, connection_id_header);

    connect_state_http_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, protobuf_body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)protobuf_body_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, connect_state_http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Spotify/124200290 Linux/0 (SwitchSpot)");

    log_info("[CONNECT STATE] PUT %s\n", url);
    log_info(
        "[CONNECT STATE] Sending F4 runtime-progress Connect State PUT: %zu protobuf bytes\n",
        protobuf_body_len
    );

    CURLcode curl_res = curl_easy_perform(curl);

    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (curl_res != CURLE_OK)
    {
        log_error(
            "[CONNECT STATE] F4 runtime-progress PUT request failed: %s\n",
            curl_easy_strerror(curl_res)
        );
    }
    else
    {
        log_info(
            "[CONNECT STATE] F4 runtime-progress PUT completed. HTTP status=%ld, response_bytes=%zu\n",
            http_status,
            response.size
        );

        if (response.data != NULL && response.size > 0)
        {
            Spotify__Connectstate__Cluster* cluster =
                spotify__connectstate__cluster__unpack(
                    NULL,
                    response.size,
                    response.data
                );

            if (cluster != NULL)
            {
                log_info(
                    "[CONNECT STATE] F4 runtime-progress response cluster: active_device_id=%s need_full_player_state=%d needs_state_updates=%d\n",
                    cluster->active_device_id != NULL ? cluster->active_device_id : "<empty>",
                    cluster->need_full_player_state ? 1 : 0,
                    cluster->needs_state_updates ? 1 : 0
                );
                connect_state_log_cluster_device_summary(cluster);
                spotify__connectstate__cluster__free_unpacked(cluster, NULL);
            }
            else
            {
                log_warn("[CONNECT STATE] Could not unpack F4 runtime-progress response cluster.\n");
            }
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(response.data);
    free(url);
    free(protobuf_body);

    if (curl_res != CURLE_OK)
        return -1;

    if (http_status < 200 || http_status >= 300)
    {
        log_error(
            "[CONNECT STATE] Spotify rejected F4 runtime-progress Connect State PUT with HTTP %ld.\n",
            http_status
        );
        return -1;
    }

    log_info("[CONNECT STATE] F4 runtime-progress Connect State PUT accepted by Spotify.\n");
    return 0;
}
