#include "spotifymgr.h"
#include "log.h"
#include "glob.h"
#include "cJSON.h"
#include "spotify/credentials.h"
#include <string.h>
#include <curl/curl.h>
#include <stdint.h>
#include <stdio.h>
#include <ctype.h>
#include <switch.h>
#include "spotify/connect_state.h"
#include "spotify/clienttoken.h"
#include "spotify/login5.h"
#include "spotify/dealer_ws.h"
#include "spotify/proto/connect.pb-c.h"
#include "spotify/proto/playlist4changes.pb-c.h"
static dealer_ws_ctx* spotify_dealer = NULL;
static connect_state_ctx* spotify_connect_state = NULL;
static char* spotify_connect_bearer_token = NULL;
static char* spotify_connect_client_token = NULL;
static char* spotify_connect_connection_id = NULL;


/* F42 internal spclient playlist rootlist cache. Rootlist access was proven in
 * F41b. Keep a small parsed cache of playlist URIs/IDs so the next UI patch
 * can render a playlist browser without hitting the network from touch code.
 * Playlist display names/art are not always present in the rootlist response;
 * F43 can resolve each playlist URI for richer metadata. */
#define SPOTIFYMGR_PLAYLIST_ROOTLIST_MAX 64
#ifndef SPOTIFYMGR_PLAYLIST_URI_MAX
#define SPOTIFYMGR_PLAYLIST_URI_MAX 160
#endif
#ifndef SPOTIFYMGR_PLAYLIST_ID_MAX
#define SPOTIFYMGR_PLAYLIST_ID_MAX 64
#endif
#ifndef SPOTIFYMGR_PLAYLIST_NAME_MAX
#define SPOTIFYMGR_PLAYLIST_NAME_MAX 128
#endif

typedef struct {
    int available;
    char uri[SPOTIFYMGR_PLAYLIST_URI_MAX];
    char id[SPOTIFYMGR_PLAYLIST_ID_MAX];
    char name[SPOTIFYMGR_PLAYLIST_NAME_MAX];
    int source_protobuf;
    int preflight_status;
    long preflight_http_status;

    /* F50 playlist browser hydration. The F49 preflight already touches
     * context-resolve for visible rows, so use that response to fill the
     * browser row before the user taps it. */
    uint8_t* cover_data;
    size_t cover_size;
    uint32_t cover_revision;

    /* F55 playlist browser fallback art.  If the playlist/context response
     * has no playlist-level cover, resolve the first track through the same
     * Mercury metadata path that already works for queue thumbnails. */
    int cover_metadata_pending;
    int cover_metadata_failed;
    char cover_metadata_track_uri[SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX];
} spotifymgr_playlist_rootlist_entry;

static spotifymgr_playlist_rootlist_entry spotify_playlist_rootlist[SPOTIFYMGR_PLAYLIST_ROOTLIST_MAX];
static size_t spotify_playlist_rootlist_count = 0;
static uint32_t spotify_playlist_rootlist_revision = 0;
static size_t spotify_playlist_preflight_hint_first = 0;
static size_t spotify_playlist_preflight_hint_count = 0;
static int spotify_playlist_preflight_hint_active = 0;
static uint64_t spotify_playlist_preflight_next_due_tick = 0;
#define SPOTIFYMGR_PLAYLIST_PREFLIGHT_DELAY_NS 350000000ULL

/* F44 selected playlist content cache. Keep this separate from the queue
 * preview cache: playlist browsing is UI state and does not mutate playback
 * until the user taps a track row. */
typedef struct {
    int available;
    char uri[SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX];
    char title[SPOTIFYMGR_PLAYLIST_TRACK_TITLE_MAX];
    char artist[SPOTIFYMGR_PLAYLIST_TRACK_ARTIST_MAX];
    uint8_t* cover_data;
    size_t cover_size;
    uint32_t cover_revision;

    /* F46 playlist drawer metadata hydration. context-resolve often gives
     * only track URIs, so fill title/artist/art progressively through
     * Mercury track metadata like the queue drawer does. */
    int metadata_pending;
    int metadata_ready;
    int metadata_failed;
} spotifymgr_playlist_track_entry;

static spotifymgr_playlist_track_entry spotify_playlist_tracks[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX];
static size_t spotify_playlist_track_count = 0;
static uint32_t spotify_playlist_content_revision = 0;
static int spotify_playlist_content_available = 0;
static int spotify_playlist_content_loading = 0;
static int spotify_playlist_content_error = 0;
static char spotify_playlist_content_error_message[128] = {0};
static char spotify_playlist_content_uri[SPOTIFYMGR_PLAYLIST_URI_MAX] = {0};
static char spotify_playlist_content_name[SPOTIFYMGR_PLAYLIST_NAME_MAX] = {0};
static uint32_t spotify_playlist_cover_revision_counter = 1;

/* F11 mirrors librespot's delayed volume-notify behavior so rapid slider
 * movement from Android/web coalesces into one Connect State volume update. */
#define SPOTIFYMGR_VOLUME_UPDATE_DELAY_NS 500000000ULL
static int spotify_pending_volume_state_update = 0;
static uint64_t spotify_pending_volume_state_due_tick = 0;
static uint32_t spotify_pending_volume_state_message_id = 0;

/* F27 HOME/background pause. The applet hook only marks this flag; the
 * Spotify manager publishes a normal Connect paused state from the main loop. */
static int spotify_pending_background_pause = 0;
static int spotify_background_pause_in_progress = 0;

/* F35 local UI transport command queue. The UI should not issue network
 * commands directly from touch handlers; it queues one command and the
 * normal update loop applies it through the same Connect State/local audio
 * paths as Dealer commands. */
typedef enum {
    SPOTIFYMGR_UI_CMD_NONE = 0,
    SPOTIFYMGR_UI_CMD_PLAY_PAUSE,
    SPOTIFYMGR_UI_CMD_PREV,
    SPOTIFYMGR_UI_CMD_NEXT,
    SPOTIFYMGR_UI_CMD_SHUFFLE,
    SPOTIFYMGR_UI_CMD_REPEAT,
    SPOTIFYMGR_UI_CMD_QUEUE_SELECT
} spotifymgr_ui_command;

static spotifymgr_ui_command spotify_pending_ui_command = SPOTIFYMGR_UI_CMD_NONE;
static uint32_t spotify_pending_ui_message_id = 0;
static size_t spotify_pending_ui_queue_index = 0;

#define SPOTIFYMGR_LOCAL_DEVICE_ID "SwitchSpot-Test-Device"

// Global contexts for Spotify session and related managers. These are initialized in spotifymgr_init and destroyed in spotifymgr_destroy.
session_ctx* session = NULL;
mercury_ctx* mercury = NULL;
audiokey_ctx* audiokey = NULL;
channelmgr_ctx* channelmgr = NULL;
fetch_ctx* fetch = NULL;
audiofetch_ctx* audiofetch = NULL;
audioplay_ctx* audioplay = NULL;


static spotifymgr_now_playing_info now_playing = {
    .title = NULL,
    .artist = NULL,
    .album = NULL,

    .cover_data = NULL,
    .cover_size = 0,
    .cover_revision = 0,

    .available = false,
    .cover_available = false,

    .playback_available = false,
    .is_playing = false,
    .is_buffering = false,
    .shuffling_context = false,
    .repeating_context = false,
    .repeating_track = false,
    .position_ms = 0,
    .duration_ms = 0,
    .queue_preview_available = false,
    .queue_preview_count = 0,
    .queue_preview_from_queue = {0},
    .queue_preview_uri = {{0}},
    .queue_preview_metadata_available = {0},
    .queue_preview_title = {{0}},
    .queue_preview_artist = {{0}},
    .queue_preview_cover_data = {0},
    .queue_preview_cover_size = {0},
    .queue_preview_cover_revision = {0},
    .playlist_browser_available = false,
    .playlist_browser_count = 0,
    .playlist_browser_revision = 0,
    .playlist_browser_uri = {{0}},
    .playlist_browser_id = {{0}},
    .playlist_browser_name = {{0}},
    .playlist_content_available = false,
    .playlist_content_loading = false,
    .playlist_content_count = 0,
    .playlist_content_revision = 0,
    .playlist_content_uri = {0},
    .playlist_content_name = {0},
    .playlist_track_uri = {{0}},
    .playlist_track_title = {{0}},
    .playlist_track_artist = {{0}},
    .playlist_track_cover_data = {0},
    .playlist_track_cover_size = {0},
    .playlist_track_cover_revision = {0}
};

static void spotifymgr_download_cover_from_track(Track* track);

/*
 * F5 duration metadata bridge. Connect TransferState does not give us a stable
 * track duration, but Spotify's track metadata does. Keep the request context
 * alive until Mercury answers so the duration can be applied only to the same
 * transferred URI that triggered the lookup.
 */
typedef struct {
    char* track_uri;
} spotifymgr_connect_duration_lookup;

static int spotifymgr_request_connect_duration_for_current_track(void);
static int spotifymgr_play_track_uri(const char* track_uri, const char* reason);
static void spotifymgr_queue_meta_clear_entry(size_t index);
static void spotifymgr_queue_meta_clear_all(void);
static void spotifymgr_queue_meta_ensure(size_t index, const char* track_uri);
static void spotifymgr_queue_meta_copy_to_now_playing(size_t index);
static void spotifymgr_playlist_track_meta_ensure(size_t index);
static void spotifymgr_playlist_browser_cover_meta_ensure(size_t index, const char* playlist_uri, const char* track_uri);
static int spotifymgr_build_track_metadata_uri(const char* track_uri, char** out_uri);

typedef struct {
    char* track_uri;
    uint32_t generation;
} spotifymgr_audio_track_request;

static char* spotify_audio_current_track_uri = NULL;
static char* spotify_audio_pending_track_uri = NULL;
static uint32_t spotify_audio_request_generation = 0;

/* F40 queue drawer metadata cache. The Connect State queue preview stores
 * URIs only. The UI needs title/artist/thumbnail, so keep a small cache
 * aligned with the 24 preview rows and fill it asynchronously through
 * Mercury track metadata. */
typedef struct {
    char uri[CONNECT_STATE_QUEUE_PREVIEW_URI_MAX];
    int pending;
    int ready;
    int failed;
    char title[SPOTIFYMGR_QUEUE_PREVIEW_TITLE_MAX];
    char artist[SPOTIFYMGR_QUEUE_PREVIEW_ARTIST_MAX];
    uint8_t* cover_data;
    size_t cover_size;
    uint32_t cover_revision;
} spotifymgr_queue_meta_entry;

typedef struct {
    size_t index;
    char* track_uri;
} spotifymgr_queue_meta_lookup;

typedef struct {
    size_t index;
    char* track_uri;
} spotifymgr_playlist_track_meta_lookup;

typedef struct {
    char* playlist_uri;
    char* track_uri;
} spotifymgr_playlist_browser_cover_lookup;

static spotifymgr_queue_meta_entry spotify_queue_meta[CONNECT_STATE_QUEUE_PREVIEW_MAX];
static uint32_t spotify_queue_meta_revision_counter = 1;

#define SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX 384

/*
 * F7 protocol coverage probes.
 *
 * F6 restored clean request/reply bookkeeping. The next live traffic that is
 * still visible but not semantically consumed is the social-connect push
 * family, especially session_update. librespot listens for session_update and
 * uses it as session/session-id coordination input. Before we mirror that
 * behavior field-for-field, keep these pushes subscribed and log a bounded
 * payload summary so new test logs tell us exactly which shape Spotify sends
 * in SwitchSpot sessions.
 */
static int spotifymgr_protocol_payload_looks_textual(
    const uint8_t* buf,
    size_t len
)
{
    if (buf == NULL || len == 0)
        return 0;

    size_t inspected = len;
    if (inspected > SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX)
        inspected = SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX;

    size_t textual = 0;
    for (size_t i = 0; i < inspected; i++)
    {
        uint8_t ch = buf[i];

        if (
            ch == '\n' ||
            ch == '\r' ||
            ch == '\t' ||
            (ch >= 0x20 && ch <= 0x7E)
        )
        {
            textual++;
        }
    }

    return inspected > 0 && textual * 100 >= inspected * 85;
}

static void spotifymgr_log_protocol_push_event(
    const char* label,
    Header* header,
    mercury_message_part* parts
)
{
    size_t part_count = 0;
    size_t total_bytes = 0;

    for (mercury_message_part* part = parts; part != NULL; part = part->next)
    {
        part_count++;
        total_bytes += part->len;
    }

    log_info(
        "[PROTO COVERAGE] F7 %s push: uri=%s status=%d parts=%zu bytes=%zu\n",
        label != NULL ? label : "<unknown>",
        header != NULL && header->uri != NULL ? header->uri : "<missing>",
        header != NULL ? header->status_code : -1,
        part_count,
        total_bytes
    );

    if (
        parts == NULL ||
        parts->buf == NULL ||
        parts->len == 0
    )
    {
        return;
    }

    if (!spotifymgr_protocol_payload_looks_textual(parts->buf, parts->len))
    {
        log_info(
            "[PROTO COVERAGE] F7 %s payload[0]: binary_or_non_text bytes=%u\n",
            label != NULL ? label : "<unknown>",
            (unsigned)parts->len
        );
        return;
    }

    size_t preview_len = parts->len;
    if (preview_len > SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX)
        preview_len = SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX;

    char preview[SPOTIFYMGR_PROTOCOL_PUSH_PREVIEW_MAX + 1];
    for (size_t i = 0; i < preview_len; i++)
    {
        uint8_t ch = parts->buf[i];

        if (
            ch == '\n' ||
            ch == '\r' ||
            ch == '\t' ||
            (ch >= 0x20 && ch <= 0x7E)
        )
        {
            preview[i] = (char)ch;
        }
        else
        {
            preview[i] = '.';
        }
    }
    preview[preview_len] = '\0';

    log_info(
        "[PROTO COVERAGE] F7 %s payload[0] preview=%s%s\n",
        label != NULL ? label : "<unknown>",
        preview,
        parts->len > preview_len ? "..." : ""
    );
}

static const char* spotifymgr_json_string_or_missing(
    cJSON* object,
    const char* key
)
{
    cJSON* item =
        object != NULL && key != NULL
            ? cJSON_GetObjectItemCaseSensitive(object, key)
            : NULL;

    return cJSON_IsString(item) && item->valuestring != NULL
        ? item->valuestring
        : "<missing>";
}

static const char* spotifymgr_social_reason_text(
    cJSON* root,
    char* buffer,
    size_t buffer_len
)
{
    cJSON* reason =
        root != NULL
            ? cJSON_GetObjectItemCaseSensitive(root, "reason")
            : NULL;

    if (cJSON_IsString(reason) && reason->valuestring != NULL)
        return reason->valuestring;

    if (cJSON_IsNumber(reason) && buffer != NULL && buffer_len > 0)
    {
        snprintf(buffer, buffer_len, "%d", reason->valueint);
        return buffer;
    }

    return "<missing>";
}

static void spotifymgr_apply_social_session_update(
    mercury_message_part* parts
)
{
    if (
        parts == NULL ||
        parts->buf == NULL ||
        parts->len == 0
    )
    {
        log_warn(
            "[PROTO COVERAGE] F8 social_session_update parse skipped: empty payload.\n"
        );
        return;
    }

    char* json_text = malloc((size_t)parts->len + 1);

    if (json_text == NULL)
    {
        log_error(
            "[PROTO COVERAGE] F8 failed to allocate social_session_update JSON buffer.\n"
        );
        return;
    }

    memcpy(json_text, parts->buf, parts->len);
    json_text[parts->len] = '\0';

    cJSON* root = cJSON_Parse(json_text);
    free(json_text);

    if (root == NULL || !cJSON_IsObject(root))
    {
        log_warn(
            "[PROTO COVERAGE] F8 failed to parse social_session_update JSON payload.\n"
        );
        cJSON_Delete(root);
        return;
    }

    cJSON* session_obj =
        cJSON_GetObjectItemCaseSensitive(root, "session");
    cJSON* members =
        cJSON_IsObject(session_obj)
            ? cJSON_GetObjectItemCaseSensitive(session_obj, "session_members")
            : NULL;

    char reason_buffer[32];
    const char* reason =
        spotifymgr_social_reason_text(
            root,
            reason_buffer,
            sizeof(reason_buffer)
        );
    const char* session_id =
        spotifymgr_json_string_or_missing(session_obj, "session_id");
    const char* host_active_device_id =
        spotifymgr_json_string_or_missing(
            session_obj,
            "host_active_device_id"
        );
    const char* session_owner_id =
        spotifymgr_json_string_or_missing(session_obj, "session_owner_id");
    int member_count = cJSON_IsArray(members)
        ? cJSON_GetArraySize(members)
        : -1;

    log_info(
        "[PROTO COVERAGE] F8 social_session_update parsed: reason=%s session_id=%s host_active_device_id=%s session_owner_id=%s members=%d\n",
        reason,
        session_id,
        host_active_device_id,
        session_owner_id,
        member_count
    );

    if (
        spotify_connect_state != NULL &&
        strcmp(session_id, "<missing>") != 0 &&
        strcmp(host_active_device_id, "<missing>") != 0
    )
    {
        int applied = connect_state_apply_social_session_update(
            spotify_connect_state,
            reason,
            session_id,
            host_active_device_id
        );

        if (applied < 0)
        {
            log_warn(
                "[CONNECT STATE] F8 failed while applying social session update.\n"
            );
        }
    }

    cJSON_Delete(root);
}

static int spotifymgr_social_session_update_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;
    (void)state;

    spotifymgr_log_protocol_push_event(
        "social_session_update",
        header,
        parts
    );
    spotifymgr_apply_social_session_update(parts);

    return 0;
}

static int spotifymgr_social_broadcast_status_update_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;
    (void)state;

    spotifymgr_log_protocol_push_event(
        "social_broadcast_status_update",
        header,
        parts
    );

    return 0;
}


// Helper function to copy a string. Returns a newly allocated copy of the string, or NULL if source is NULL or allocation fails. Caller is responsible for freeing the returned string.
static char* spotifymgr_copy_string(const char* source)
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

static int spotifymgr_replace_string(char** target, const char* source)
{
    if (target == NULL)
        return -1;

    char* copy = NULL;
    if (source != NULL)
    {
        copy = spotifymgr_copy_string(source);
        if (copy == NULL)
            return -1;
    }

    free(*target);
    *target = copy;
    return 0;
}


static void spotifymgr_playlist_rootlist_clear(void)
{
    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        free(spotify_playlist_rootlist[i].cover_data);
        spotify_playlist_rootlist[i].cover_data = NULL;
        spotify_playlist_rootlist[i].cover_size = 0;
        spotify_playlist_rootlist[i].cover_revision = 0;
    }

    memset(spotify_playlist_rootlist, 0, sizeof(spotify_playlist_rootlist));
    spotify_playlist_rootlist_count = 0;
    spotify_playlist_rootlist_revision++;
}

static int spotifymgr_playlist_uri_to_id(
    const char* uri,
    char* out_id,
    size_t out_id_size
)
{
    static const char* prefix = "spotify:playlist:";

    if (out_id == NULL || out_id_size == 0)
        return -1;

    out_id[0] = '\0';

    if (uri == NULL || strncmp(uri, prefix, strlen(prefix)) != 0)
        return -1;

    const char* id = uri + strlen(prefix);
    size_t len = 0;
    while (id[len] != '\0' && len + 1 < out_id_size)
    {
        unsigned char ch = (unsigned char)id[len];
        if (!isalnum(ch))
            break;
        out_id[len] = (char)ch;
        len++;
    }
    out_id[len] = '\0';

    return len > 0 ? 0 : -1;
}

static int spotifymgr_playlist_rootlist_add_uri(
    const char* uri,
    const char* name,
    int source_protobuf
)
{
    if (uri == NULL || strncmp(uri, "spotify:playlist:", 17) != 0)
        return 0;

    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        if (strcmp(spotify_playlist_rootlist[i].uri, uri) == 0)
            return 0;
    }

    if (spotify_playlist_rootlist_count >= SPOTIFYMGR_PLAYLIST_ROOTLIST_MAX)
        return 0;

    spotifymgr_playlist_rootlist_entry* entry =
        &spotify_playlist_rootlist[spotify_playlist_rootlist_count];
    memset(entry, 0, sizeof(*entry));

    snprintf(entry->uri, sizeof(entry->uri), "%s", uri);
    if (name != NULL && name[0] != '\0')
        snprintf(entry->name, sizeof(entry->name), "%s", name);
    if (spotifymgr_playlist_uri_to_id(uri, entry->id, sizeof(entry->id)) != 0)
        entry->id[0] = '\0';
    entry->source_protobuf = source_protobuf ? 1 : 0;
    entry->available = 1;

    spotify_playlist_rootlist_count++;
    return 1;
}

static size_t spotifymgr_playlist_rootlist_scan_ascii(
    const uint8_t* data,
    size_t size
)
{
    static const char* prefix = "spotify:playlist:";
    const size_t prefix_len = 17;
    size_t added = 0;

    if (data == NULL || size < prefix_len)
        return 0;

    for (size_t i = 0; i + prefix_len < size; ++i)
    {
        if (memcmp(data + i, prefix, prefix_len) != 0)
            continue;

        char uri[SPOTIFYMGR_PLAYLIST_URI_MAX];
        size_t out = 0;
        size_t j = i;
        while (j < size && out + 1 < sizeof(uri))
        {
            unsigned char ch = data[j];
            if (!(isalnum(ch) || ch == ':' || ch == '_' || ch == '-'))
                break;
            uri[out++] = (char)ch;
            j++;
        }
        uri[out] = '\0';

        if (out > prefix_len)
            added += (size_t)spotifymgr_playlist_rootlist_add_uri(uri, NULL, 0);

        i = j;
    }

    return added;
}

static size_t spotifymgr_playlist_rootlist_parse_selected_content(
    const uint8_t* data,
    size_t size
)
{
    size_t added = 0;

    if (data == NULL || size == 0)
        return 0;

    SelectedListContent* root = selected_list_content__unpack(NULL, size, data);
    if (root == NULL)
    {
        log_warn("[PLAYLIST] F42 rootlist protobuf parse as SelectedListContent failed; falling back to ASCII URI scan.\n");
        return 0;
    }

    log_info(
        "[PLAYLIST] F42 parsed rootlist protobuf: has_length=%d length=%d has_contents=%d items=%zu owner=%s\n",
        root->has_length ? 1 : 0,
        root->has_length ? root->length : -1,
        root->contents != NULL ? 1 : 0,
        root->contents != NULL ? root->contents->n_items : 0,
        root->owner_username != NULL ? root->owner_username : "<missing>"
    );

    if (root->contents != NULL && root->contents->items != NULL)
    {
        for (size_t i = 0; i < root->contents->n_items; ++i)
        {
            Item* item = root->contents->items[i];
            if (item == NULL || item->uri == NULL)
                continue;

            const char* item_name = NULL;
            if (item->attributes != NULL && item->attributes->message != NULL && item->attributes->message[0] != '\0')
                item_name = item->attributes->message;

            added += (size_t)spotifymgr_playlist_rootlist_add_uri(item->uri, item_name, 1);
        }
    }

    selected_list_content__free_unpacked(root, NULL);
    return added;
}

static void spotifymgr_playlist_rootlist_update_name(const char* uri, const char* name)
{
    if (uri == NULL || uri[0] == '\0' || name == NULL || name[0] == '\0')
        return;

    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        if (strcmp(spotify_playlist_rootlist[i].uri, uri) == 0)
        {
            if (strcmp(spotify_playlist_rootlist[i].name, name) != 0)
            {
                snprintf(spotify_playlist_rootlist[i].name, sizeof(spotify_playlist_rootlist[i].name), "%s", name);
                spotify_playlist_rootlist_revision++;
                log_info("[PLAYLIST] F46 updated playlist browser name: uri=%s name=\"%s\".", uri, name);
            }
            return;
        }
    }
}



static void spotifymgr_playlist_rootlist_remove_index(size_t index, long http_status)
{
    if (index >= spotify_playlist_rootlist_count)
        return;

    char removed_uri[SPOTIFYMGR_PLAYLIST_URI_MAX];
    snprintf(removed_uri, sizeof(removed_uri), "%s", spotify_playlist_rootlist[index].uri);

    free(spotify_playlist_rootlist[index].cover_data);
    spotify_playlist_rootlist[index].cover_data = NULL;
    spotify_playlist_rootlist[index].cover_size = 0;
    spotify_playlist_rootlist[index].cover_revision = 0;

    if (index + 1 < spotify_playlist_rootlist_count)
    {
        memmove(
            &spotify_playlist_rootlist[index],
            &spotify_playlist_rootlist[index + 1],
            (spotify_playlist_rootlist_count - index - 1) * sizeof(spotify_playlist_rootlist[0])
        );
    }

    spotify_playlist_rootlist_count--;
    if (spotify_playlist_rootlist_count < SPOTIFYMGR_PLAYLIST_ROOTLIST_MAX)
        memset(&spotify_playlist_rootlist[spotify_playlist_rootlist_count], 0, sizeof(spotify_playlist_rootlist[0]));

    if (spotify_playlist_preflight_hint_first > index)
        spotify_playlist_preflight_hint_first--;
    else if (spotify_playlist_preflight_hint_first >= spotify_playlist_rootlist_count)
        spotify_playlist_preflight_hint_first = spotify_playlist_rootlist_count > 0 ? spotify_playlist_rootlist_count - 1 : 0;

    spotify_playlist_rootlist_revision++;
    log_info(
        "[PLAYLIST] F49 hiding unavailable playlist: index=%zu uri=%s status=%ld remaining=%zu.\n",
        index,
        removed_uri[0] != '\0' ? removed_uri : "<missing>",
        http_status,
        spotify_playlist_rootlist_count
    );
}

static void spotifymgr_playlist_rootlist_mark_failed_uri(const char* uri, long http_status)
{
    if (uri == NULL || uri[0] == '\0')
        return;

    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        if (strcmp(spotify_playlist_rootlist[i].uri, uri) == 0)
        {
            spotify_playlist_rootlist[i].preflight_status = SPOTIFYMGR_PLAYLIST_PREFLIGHT_FAILED;
            spotify_playlist_rootlist[i].preflight_http_status = http_status;
            spotifymgr_playlist_rootlist_remove_index(i, http_status);
            return;
        }
    }
}

static void spotifymgr_playlist_rootlist_log_cache(void)
{
    log_info(
        "[PLAYLIST] F42 rootlist cache entries=%zu revision=%u\n",
        spotify_playlist_rootlist_count,
        spotify_playlist_rootlist_revision
    );

    size_t log_count = spotify_playlist_rootlist_count < 20 ?
        spotify_playlist_rootlist_count : 20;

    for (size_t i = 0; i < log_count; ++i)
    {
        const spotifymgr_playlist_rootlist_entry* entry =
            &spotify_playlist_rootlist[i];
        log_info(
            "[PLAYLIST] F42 playlist[%zu]: uri=%s id=%s name=%s source=%s\n",
            i,
            entry->uri[0] != '\0' ? entry->uri : "<missing>",
            entry->id[0] != '\0' ? entry->id : "<missing>",
            entry->name[0] != '\0' ? entry->name : "<pending>",
            entry->source_protobuf ? "protobuf" : "scan"
        );
    }

    if (spotify_playlist_rootlist_count > log_count)
    {
        log_info(
            "[PLAYLIST] F42 rootlist log truncated: %zu more entries not printed.\n",
            spotify_playlist_rootlist_count - log_count
        );
    }
}

static void spotifymgr_audio_track_request_destroy(
    spotifymgr_audio_track_request* request
)
{
    if (request == NULL)
        return;

    free(request->track_uri);
    free(request);
}

static void spotifymgr_connect_duration_lookup_destroy(
    spotifymgr_connect_duration_lookup* lookup
)
{
    if (lookup == NULL)
        return;

    free(lookup->track_uri);
    free(lookup);
}

static int spotifymgr_connect_duration_request_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;

    spotifymgr_connect_duration_lookup* lookup = state;
    int result = 0;

    if (lookup == NULL || lookup->track_uri == NULL || lookup->track_uri[0] == '\0')
    {
        log_warn("[CONNECT STATE] F5 duration metadata reply had no lookup URI.\n");
        result = -1;
        goto cleanup;
    }

    if (header == NULL || header->status_code >= 300)
    {
        log_warn(
            "[CONNECT STATE] F5 duration metadata request failed for %s. status=%d\n",
            lookup->track_uri,
            header != NULL ? header->status_code : -1
        );
        result = -1;
        goto cleanup;
    }

    if (parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        log_warn(
            "[CONNECT STATE] F5 duration metadata reply for %s had no Track payload.\n",
            lookup->track_uri
        );
        result = -1;
        goto cleanup;
    }

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        log_warn(
            "[CONNECT STATE] F5 failed to unpack Track metadata for duration lookup: %s\n",
            lookup->track_uri
        );
        result = -1;
        goto cleanup;
    }

    if (!track->has_duration || track->duration <= 0)
    {
        log_warn(
            "[CONNECT STATE] F5 track metadata had no positive duration: uri=%s has_duration=%d duration_ms=%d\n",
            lookup->track_uri,
            track->has_duration ? 1 : 0,
            track->duration
        );
        track__free_unpacked(track, NULL);
        result = -1;
        goto cleanup;
    }

    log_info(
        "[CONNECT STATE] F5 metadata duration resolved: uri=%s duration_ms=%d\n",
        lookup->track_uri,
        track->duration
    );

    if (
        spotify_connect_state == NULL ||
        connect_state_cache_current_track_duration(
            spotify_connect_state,
            lookup->track_uri,
            (int64_t)track->duration
        ) != 0
    )
    {
        log_warn(
            "[CONNECT STATE] F5 could not apply metadata duration to active Connect state: uri=%s duration_ms=%d\n",
            lookup->track_uri,
            track->duration
        );
        result = -1;
    }

    track__free_unpacked(track, NULL);

cleanup:
    spotifymgr_connect_duration_lookup_destroy(lookup);
    return result;
}

static int spotifymgr_request_connect_duration_for_current_track(void)
{
    static const char* track_uri_prefix = "spotify:track:";
    static const char* metadata_track_uri_prefix = "hm://metadata/3/track/";

    if (mercury == NULL || spotify_connect_state == NULL)
        return -1;

    const char* track_uri =
        connect_state_get_cached_current_track_uri(spotify_connect_state);
    if (track_uri == NULL || track_uri[0] == '\0')
    {
        log_warn("[CONNECT STATE] F5 skipped duration metadata lookup: no cached current track URI.\n");
        return -1;
    }

    const size_t track_uri_prefix_len = strlen(track_uri_prefix);
    if (
        strncmp(track_uri, track_uri_prefix, track_uri_prefix_len) != 0 ||
        strlen(track_uri + track_uri_prefix_len) != SPOTIFY_ID_B62_LENGTH
    )
    {
        log_warn(
            "[CONNECT STATE] F5 skipped duration metadata lookup for unsupported URI: %s\n",
            track_uri
        );
        return 0;
    }

    char track_id_b62[SPOTIFY_ID_B62_LENGTH + 1];
    memcpy(track_id_b62, track_uri + track_uri_prefix_len, SPOTIFY_ID_B62_LENGTH);
    track_id_b62[SPOTIFY_ID_B62_LENGTH] = '\0';

    spotify_id track_id = spotify_id_from_b62(track_id_b62, SAT_Track);
    char track_id_b16[SPOTIFY_ID_B16_LENGTH + 1];
    spotify_id_to_b16(track_id_b16, track_id);

    size_t mercury_url_len =
        strlen(metadata_track_uri_prefix) + SPOTIFY_ID_B16_LENGTH;
    char* mercury_url = malloc(mercury_url_len + 1);
    if (mercury_url == NULL)
    {
        log_error("[CONNECT STATE] F5 failed to allocate duration metadata URI.\n");
        return -1;
    }

    snprintf(
        mercury_url,
        mercury_url_len + 1,
        "%s%s",
        metadata_track_uri_prefix,
        track_id_b16
    );

    spotifymgr_connect_duration_lookup* lookup =
        calloc(1, sizeof(spotifymgr_connect_duration_lookup));
    if (lookup == NULL)
    {
        free(mercury_url);
        log_error("[CONNECT STATE] F5 failed to allocate duration lookup state.\n");
        return -1;
    }

    lookup->track_uri = spotifymgr_copy_string(track_uri);
    if (lookup->track_uri == NULL)
    {
        free(mercury_url);
        spotifymgr_connect_duration_lookup_destroy(lookup);
        log_error("[CONNECT STATE] F5 failed to copy duration lookup track URI.\n");
        return -1;
    }

    log_info(
        "[CONNECT STATE] F5 requesting track metadata duration: uri=%s mercury_uri=%s\n",
        track_uri,
        mercury_url
    );

    if (
        mercury_get_request(
            mercury,
            mercury_url,
            spotifymgr_connect_duration_request_handler,
            lookup
        ) < 0
    )
    {
        free(mercury_url);
        spotifymgr_connect_duration_lookup_destroy(lookup);
        log_warn("[CONNECT STATE] F5 failed to enqueue duration metadata request.\n");
        return -1;
    }

    free(mercury_url);
    return 0;
}

// Clears the now playing info, freeing any allocated strings and setting fields to NULL/false.
static void spotifymgr_clear_now_playing(void)
{
    if (now_playing.title != NULL)
        free((void*)now_playing.title);

    if (now_playing.artist != NULL)
        free((void*)now_playing.artist);

    if (now_playing.album != NULL)
        free((void*)now_playing.album);

    if (now_playing.cover_data != NULL)
        free((void*)now_playing.cover_data);


    now_playing.title = NULL;
    now_playing.artist = NULL;
    now_playing.album = NULL;

    now_playing.cover_data = NULL;
    now_playing.cover_size = 0;

    now_playing.available = false;
    now_playing.cover_available = false;

    now_playing.playback_available = false;
    now_playing.is_playing = false;
    now_playing.is_buffering = false;
    now_playing.shuffling_context = false;
    now_playing.repeating_context = false;
    now_playing.repeating_track = false;
    now_playing.position_ms = 0;
    now_playing.duration_ms = 0;
    now_playing.queue_preview_available = false;
    now_playing.queue_preview_count = 0;
    for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
    {
        now_playing.queue_preview_from_queue[i] = 0;
        now_playing.queue_preview_uri[i][0] = '\0';
        now_playing.queue_preview_metadata_available[i] = 0;
        now_playing.queue_preview_title[i][0] = '\0';
        now_playing.queue_preview_artist[i][0] = '\0';
        now_playing.queue_preview_cover_data[i] = NULL;
        now_playing.queue_preview_cover_size[i] = 0;
        now_playing.queue_preview_cover_revision[i] = 0;
    }
    now_playing.playlist_content_available = false;
    now_playing.playlist_content_loading = false;
    now_playing.playlist_content_count = 0;
    now_playing.playlist_content_uri[0] = '\0';
    now_playing.playlist_content_name[0] = '\0';
    for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX; ++i)
    {
        now_playing.playlist_track_uri[i][0] = '\0';
        now_playing.playlist_track_title[i][0] = '\0';
        now_playing.playlist_track_artist[i][0] = '\0';
        now_playing.playlist_track_cover_data[i] = NULL;
        now_playing.playlist_track_cover_size[i] = 0;
        now_playing.playlist_track_cover_revision[i] = 0;
    }
}

// Sets the now playing info based on a protobuf Track message. Existing now playing info is cleared and any dynamically allocated strings are freed. The track's name, first artist's name, and album name are copied into the now playing info if available. The available field is set to true if at least one of title/artist/album is available.
static void spotifymgr_set_now_playing_from_track(Track* track)
{
    spotifymgr_clear_now_playing();

    if (track == NULL)
        return;

    if (track->name != NULL)
        now_playing.title = spotifymgr_copy_string(track->name);

    if (
        track->n_artist > 0 &&
        track->artist != NULL &&
        track->artist[0] != NULL &&
        track->artist[0]->name != NULL
    )
    {
        now_playing.artist = spotifymgr_copy_string(track->artist[0]->name);
    }

    if (
        track->album != NULL &&
        track->album->name != NULL
    )
    {
        now_playing.album = spotifymgr_copy_string(track->album->name);
    }

    now_playing.available =
        now_playing.title != NULL ||
        now_playing.artist != NULL ||
        now_playing.album != NULL;

    log_info(
        "[NOW PLAYING] title=\"%s\", artist=\"%s\", album=\"%s\"\n",
        now_playing.title != NULL ? now_playing.title : "",
        now_playing.artist != NULL ? now_playing.artist : "",
        now_playing.album != NULL ? now_playing.album : ""
    );

    spotifymgr_download_cover_from_track(track);
}

// Returns a pointer to the current now playing info. The returned pointer is valid until the next time the now playing info is updated, which can happen when a new Track message is received from Spotify. The caller should not modify or free the returned pointer or any of its fields.
const spotifymgr_now_playing_info* spotifymgr_get_now_playing(void)
{
    now_playing.playback_available = false;
    now_playing.is_playing = false;
    now_playing.is_buffering = false;
    now_playing.position_ms = 0;
    now_playing.duration_ms = 0;
    now_playing.queue_preview_available = false;
    now_playing.queue_preview_count = 0;
    for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
    {
        now_playing.queue_preview_from_queue[i] = 0;
        now_playing.queue_preview_uri[i][0] = '\0';
        now_playing.queue_preview_metadata_available[i] = 0;
        now_playing.queue_preview_title[i][0] = '\0';
        now_playing.queue_preview_artist[i][0] = '\0';
        now_playing.queue_preview_cover_data[i] = NULL;
        now_playing.queue_preview_cover_size[i] = 0;
        now_playing.queue_preview_cover_revision[i] = 0;
    }

    now_playing.playlist_browser_available = false;
    now_playing.playlist_browser_count = 0;
    now_playing.playlist_browser_revision = spotify_playlist_rootlist_revision;
    for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_BROWSER_MAX; ++i)
    {
        now_playing.playlist_browser_uri[i][0] = '\0';
        now_playing.playlist_browser_id[i][0] = '\0';
        now_playing.playlist_browser_name[i][0] = '\0';
        now_playing.playlist_browser_preflight_status[i] = SPOTIFYMGR_PLAYLIST_PREFLIGHT_UNKNOWN;
        now_playing.playlist_browser_http_status[i] = 0;
        now_playing.playlist_browser_cover_data[i] = NULL;
        now_playing.playlist_browser_cover_size[i] = 0;
        now_playing.playlist_browser_cover_revision[i] = 0;
    }

    now_playing.playlist_content_available = false;
    now_playing.playlist_content_loading = spotify_playlist_content_loading != 0;
    now_playing.playlist_content_error = spotify_playlist_content_error != 0;
    now_playing.playlist_content_error_message[0] = '\0';
    if (spotify_playlist_content_error_message[0] != '\0')
        snprintf(now_playing.playlist_content_error_message, sizeof(now_playing.playlist_content_error_message), "%s", spotify_playlist_content_error_message);
    now_playing.playlist_content_count = 0;
    now_playing.playlist_content_revision = spotify_playlist_content_revision;
    now_playing.playlist_content_uri[0] = '\0';
    now_playing.playlist_content_name[0] = '\0';
    for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX; ++i)
    {
        now_playing.playlist_track_uri[i][0] = '\0';
        now_playing.playlist_track_title[i][0] = '\0';
        now_playing.playlist_track_artist[i][0] = '\0';
        now_playing.playlist_track_cover_data[i] = NULL;
        now_playing.playlist_track_cover_size[i] = 0;
        now_playing.playlist_track_cover_revision[i] = 0;
    }

    if (spotify_playlist_content_available || spotify_playlist_content_loading || spotify_playlist_content_error)
    {
        size_t count = spotify_playlist_track_count;
        if (count > SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
            count = SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX;

        now_playing.playlist_content_available = spotify_playlist_content_available != 0;
        now_playing.playlist_content_count = count;
        snprintf(now_playing.playlist_content_uri, sizeof(now_playing.playlist_content_uri), "%s", spotify_playlist_content_uri);
        snprintf(now_playing.playlist_content_name, sizeof(now_playing.playlist_content_name), "%s", spotify_playlist_content_name);

        for (size_t i = 0; i < count; ++i)
        {
            snprintf(now_playing.playlist_track_uri[i], sizeof(now_playing.playlist_track_uri[i]), "%s", spotify_playlist_tracks[i].uri);
            snprintf(now_playing.playlist_track_title[i], sizeof(now_playing.playlist_track_title[i]), "%s", spotify_playlist_tracks[i].title);
            snprintf(now_playing.playlist_track_artist[i], sizeof(now_playing.playlist_track_artist[i]), "%s", spotify_playlist_tracks[i].artist);
            now_playing.playlist_track_cover_data[i] = spotify_playlist_tracks[i].cover_data;
            now_playing.playlist_track_cover_size[i] = spotify_playlist_tracks[i].cover_size;
            now_playing.playlist_track_cover_revision[i] = spotify_playlist_tracks[i].cover_revision;
        }
    }

    if (spotify_playlist_rootlist_count > 0)
    {
        size_t count = spotify_playlist_rootlist_count;
        if (count > SPOTIFYMGR_PLAYLIST_BROWSER_MAX)
            count = SPOTIFYMGR_PLAYLIST_BROWSER_MAX;

        now_playing.playlist_browser_available = true;
        now_playing.playlist_browser_count = count;
        for (size_t i = 0; i < count; ++i)
        {
            snprintf(now_playing.playlist_browser_uri[i], sizeof(now_playing.playlist_browser_uri[i]), "%s", spotify_playlist_rootlist[i].uri);
            snprintf(now_playing.playlist_browser_id[i], sizeof(now_playing.playlist_browser_id[i]), "%s", spotify_playlist_rootlist[i].id);
            snprintf(now_playing.playlist_browser_name[i], sizeof(now_playing.playlist_browser_name[i]), "%s", spotify_playlist_rootlist[i].name);
            now_playing.playlist_browser_preflight_status[i] = spotify_playlist_rootlist[i].preflight_status;
            now_playing.playlist_browser_http_status[i] = spotify_playlist_rootlist[i].preflight_http_status;
            now_playing.playlist_browser_cover_data[i] = spotify_playlist_rootlist[i].cover_data;
            now_playing.playlist_browser_cover_size[i] = spotify_playlist_rootlist[i].cover_size;
            now_playing.playlist_browser_cover_revision[i] = spotify_playlist_rootlist[i].cover_revision;
        }
    }

    if (spotify_connect_state != NULL)
    {
        const char* cached_track_uri =
            connect_state_get_cached_current_track_uri(spotify_connect_state);

        if (cached_track_uri != NULL && cached_track_uri[0] != '\0')
        {
            int64_t position_ms = connect_state_get_cached_playback_position_ms(
                spotify_connect_state,
                session != NULL ? session->time_delta : 0
            );
            int64_t duration_ms =
                connect_state_get_cached_current_track_duration_ms(spotify_connect_state);

            if (position_ms < 0)
                position_ms = 0;

            if (duration_ms > 0 && position_ms > duration_ms)
                position_ms = duration_ms;

            now_playing.playback_available = true;
            now_playing.is_playing =
                connect_state_get_cached_is_playing(spotify_connect_state) != 0;
            now_playing.is_buffering =
                connect_state_get_cached_is_buffering(spotify_connect_state) != 0;
            now_playing.shuffling_context =
                connect_state_get_cached_shuffling_context(spotify_connect_state) != 0;
            now_playing.repeating_context =
                connect_state_get_cached_repeating_context(spotify_connect_state) != 0;
            now_playing.repeating_track =
                connect_state_get_cached_repeating_track(spotify_connect_state) != 0;
            now_playing.position_ms = position_ms;
            now_playing.duration_ms = duration_ms;

            now_playing.queue_preview_count = connect_state_copy_up_next_preview(
                spotify_connect_state,
                now_playing.queue_preview_uri,
                now_playing.queue_preview_from_queue,
                CONNECT_STATE_QUEUE_PREVIEW_MAX
            );
            now_playing.queue_preview_available =
                now_playing.queue_preview_count > 0;

            for (size_t i = 0; i < now_playing.queue_preview_count; ++i)
            {
                spotifymgr_queue_meta_ensure(i, now_playing.queue_preview_uri[i]);
                spotifymgr_queue_meta_copy_to_now_playing(i);
            }

            for (size_t i = now_playing.queue_preview_count; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
                spotifymgr_queue_meta_clear_entry(i);
        }
    }

    return &now_playing;
}

// Callback function for libcurl to write received cover image data into a memory buffer. This will be called multiple times as data is received, and the buffer will be dynamically resized to hold all the data. The userp parameter should be a pointer to a spotifymgr_memory_buffer struct that holds the current buffer and its size.
typedef struct {
    uint8_t* data;
    size_t size;
} spotifymgr_memory_buffer;

static size_t spotifymgr_cover_write_callback(
    void* contents,
    size_t size,
    size_t nmemb,
    void* userp
)
{
    size_t total_size = size * nmemb;
    spotifymgr_memory_buffer* buffer = userp;

    uint8_t* new_data = realloc(buffer->data, buffer->size + total_size + 1);
    if (new_data == NULL)
    {
        log_error("[COVER] Failed to grow image buffer.\n");
        return 0;
    }

    buffer->data = new_data;
    memcpy(buffer->data + buffer->size, contents, total_size);
    buffer->size += total_size;
    buffer->data[buffer->size] = 0;

    return total_size;
}



static size_t spotifymgr_discard_write_callback(
    void* contents,
    size_t size,
    size_t nmemb,
    void* userp
)
{
    (void)contents;
    (void)userp;
    return size * nmemb;
}

static const char* spotifymgr_json_string_field(cJSON* object, const char* key)
{
    if (object == NULL || key == NULL)
        return NULL;

    cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != NULL ? item->valuestring : NULL;
}

static const char* spotifymgr_json_nested_string_field(cJSON* object, const char* object_key, const char* string_key)
{
    if (object == NULL || object_key == NULL || string_key == NULL)
        return NULL;

    cJSON* nested = cJSON_GetObjectItemCaseSensitive(object, object_key);
    if (!cJSON_IsObject(nested))
        return NULL;

    return spotifymgr_json_string_field(nested, string_key);
}


static const char* spotifymgr_json_first_image_url(cJSON* object)
{
    if (object == NULL)
        return NULL;

    cJSON* images = cJSON_GetObjectItemCaseSensitive(object, "images");
    cJSON* first = cJSON_IsArray(images) ? cJSON_GetArrayItem(images, 0) : NULL;
    if (cJSON_IsString(first) && first->valuestring != NULL && first->valuestring[0] != '\0')
        return first->valuestring;

    if (!cJSON_IsObject(first))
        return NULL;

    const char* keys[] = {
        "url", "uri", "id", "file_id", "image_id", "image_uri", "source"
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
    {
        const char* value = spotifymgr_json_string_field(first, keys[i]);
        if (value != NULL && value[0] != '\0')
            return value;
    }

    return NULL;
}

static int spotifymgr_is_probably_spotify_image_id(const char* value)
{
    if (value == NULL || value[0] == '\0')
        return 0;

    size_t len = strlen(value);
    if (len < 24 || len > 128)
        return 0;

    for (size_t i = 0; i < len; ++i)
    {
        if (!isalnum((unsigned char)value[i]))
            return 0;
    }

    return 1;
}

static void spotifymgr_copy_image_id_segment(const char* value, char* out, size_t out_size)
{
    if (out == NULL || out_size == 0)
        return;

    out[0] = '\0';
    if (value == NULL)
        return;

    while (*value == ' ' || *value == '\t' || *value == '\n' || *value == '\r')
        ++value;

    size_t len = 0;
    while (value[len] != '\0' && value[len] != '?' && value[len] != '&' &&
           value[len] != ';' && value[len] != ',' && value[len] != ' ' &&
           value[len] != '\t' && value[len] != '\n' && value[len] != '\r' &&
           len + 1 < out_size)
    {
        out[len] = value[len];
        ++len;
    }
    out[len] = '\0';
}

static int spotifymgr_normalize_image_url(const char* input, char* out, size_t out_size)
{
    if (out == NULL || out_size == 0)
        return -1;

    out[0] = '\0';
    if (input == NULL || input[0] == '\0')
        return -1;

    while (*input == ' ' || *input == '\t' || *input == '\n' || *input == '\r')
        ++input;

    const char* id = NULL;

    /*
     * F53 playlist browser images: context-resolve sometimes exposes
     * playlist covers as https://u.scdn.co/images/pl/default/<file_id>.
     * On Switch this host has been unreliable for us (CURLE_COULDNT_RESOLVE_HOST),
     * while the normal Spotify CDN image host used by track metadata works:
     * https://i.scdn.co/image/<file_id>.  Treat the trailing file id the same
     * way the queue drawer treats protobuf Image.file_id values.
     */
    if (strncmp(input, "https://u.scdn.co/images/pl/default/", 36) == 0)
    {
        id = input + 36;
    }
    else if (strncmp(input, "http://u.scdn.co/images/pl/default/", 35) == 0)
    {
        id = input + 35;
    }
    else if (strncmp(input, "https://u.scdn.co/image/", 24) == 0)
    {
        id = input + 24;
    }
    else if (strncmp(input, "http://u.scdn.co/image/", 23) == 0)
    {
        id = input + 23;
    }

    if (id == NULL)
    {
        const char* u_host = strstr(input, "://u.scdn.co/");
        if (u_host != NULL)
        {
            const char* last_slash = strrchr(input, '/');
            if (last_slash != NULL && last_slash[1] != '\0')
                id = last_slash + 1;
        }
    }

    if (id != NULL)
    {
        char image_id[160];
        spotifymgr_copy_image_id_segment(id, image_id, sizeof(image_id));
        if (spotifymgr_is_probably_spotify_image_id(image_id))
        {
            snprintf(out, out_size, "https://i.scdn.co/image/%s", image_id);
            log_info("[PLAYLIST] F54 normalized playlist image URL to Spotify image CDN: %s -> %s\n", input, out);
            return 0;
        }

        id = NULL;
    }

    if (strncmp(input, "https://", 8) == 0 || strncmp(input, "http://", 7) == 0)
    {
        snprintf(out, out_size, "%s", input);
        return 0;
    }

    if (strncmp(input, "spotify:image:", 14) == 0)
        id = input + 14;
    else if (strncmp(input, "spotify:image/", 14) == 0)
        id = input + 14;
    else if (strncmp(input, "image://", 8) == 0)
        id = input + 8;
    else if (strncmp(input, "image:", 6) == 0)
        id = input + 6;
    else if (strncmp(input, "spotify:mosaic:", 15) == 0)
        id = input + 15;
    else if (spotifymgr_is_probably_spotify_image_id(input))
        id = input;

    if (id != NULL)
    {
        char image_id[160];
        spotifymgr_copy_image_id_segment(id, image_id, sizeof(image_id));
        if (spotifymgr_is_probably_spotify_image_id(image_id))
        {
            snprintf(out, out_size, "https://i.scdn.co/image/%s", image_id);
            return 0;
        }
    }

    snprintf(out, out_size, "%s", input);
    return 0;
}

static int spotifymgr_playlist_parse_browser_context_metadata(
    const uint8_t* data,
    size_t size,
    char* out_name,
    size_t out_name_size,
    char* out_image_url,
    size_t out_image_url_size
)
{
    if (out_name != NULL && out_name_size > 0)
        out_name[0] = '\0';
    if (out_image_url != NULL && out_image_url_size > 0)
        out_image_url[0] = '\0';

    if (data == NULL || size == 0)
        return -1;

    cJSON* root = cJSON_Parse((const char*)data);
    if (root == NULL || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return -1;
    }

    const char* playlist_name = spotifymgr_json_string_field(root, "name");
    if (playlist_name == NULL || playlist_name[0] == '\0')
        playlist_name = spotifymgr_json_string_field(root, "title");

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(root, "metadata");
    if ((playlist_name == NULL || playlist_name[0] == '\0') && cJSON_IsObject(metadata))
    {
        playlist_name = spotifymgr_json_string_field(metadata, "name");
        if (playlist_name == NULL || playlist_name[0] == '\0')
            playlist_name = spotifymgr_json_string_field(metadata, "title");
        if (playlist_name == NULL || playlist_name[0] == '\0')
            playlist_name = spotifymgr_json_string_field(metadata, "context_description");
        if (playlist_name == NULL || playlist_name[0] == '\0')
            playlist_name = spotifymgr_json_string_field(metadata, "display_name");
    }

    const char* image_url = NULL;
    if (cJSON_IsObject(metadata))
    {
        const char* keys[] = {
            "image_url", "image_xlarge_url", "image_large_url", "image_small_url",
            "cover_image_url", "cover_art_url", "picture", "image"
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        {
            image_url = spotifymgr_json_string_field(metadata, keys[i]);
            if (image_url != NULL && image_url[0] != '\0')
                break;
        }

        if (image_url == NULL || image_url[0] == '\0')
            image_url = spotifymgr_json_first_image_url(metadata);
    }
    if (image_url == NULL || image_url[0] == '\0')
        image_url = spotifymgr_json_first_image_url(root);

    /*
     * F51 playlist browser fallback art: many context-resolve playlist
     * responses do not expose a playlist-level image, but the first track
     * often has album art. Use that as the playlist thumbnail fallback so
     * the playlist browser does not stay full of empty placeholders.
     */
    if (image_url == NULL || image_url[0] == '\0')
    {
        cJSON* pages = cJSON_GetObjectItemCaseSensitive(root, "pages");
        cJSON* page = NULL;
        cJSON_ArrayForEach(page, pages)
        {
            if (!cJSON_IsObject(page))
                continue;

            cJSON* tracks = cJSON_GetObjectItemCaseSensitive(page, "tracks");
            if (!cJSON_IsArray(tracks))
                tracks = cJSON_GetObjectItemCaseSensitive(page, "items");
            if (!cJSON_IsArray(tracks))
                continue;

            cJSON* item = NULL;
            cJSON_ArrayForEach(item, tracks)
            {
                if (!cJSON_IsObject(item))
                    continue;

                cJSON* item_metadata = cJSON_GetObjectItemCaseSensitive(item, "metadata");
                if (cJSON_IsObject(item_metadata))
                {
                    const char* keys[] = {
                        "image_url", "image_xlarge_url", "image_large_url",
                        "image_small_url", "album_image_url",
                        "cover_image_url", "cover_art_url"
                    };
                    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
                    {
                        image_url = spotifymgr_json_string_field(item_metadata, keys[i]);
                        if (image_url != NULL && image_url[0] != '\0')
                            break;
                    }
                    if (image_url != NULL && image_url[0] != '\0')
                        break;
                }

                cJSON* track = cJSON_GetObjectItemCaseSensitive(item, "track");
                cJSON* album = cJSON_IsObject(track) ? cJSON_GetObjectItemCaseSensitive(track, "album") : NULL;
                cJSON* images = cJSON_IsObject(album) ? cJSON_GetObjectItemCaseSensitive(album, "images") : NULL;
                cJSON* first = cJSON_IsArray(images) ? cJSON_GetArrayItem(images, 0) : NULL;
                image_url = cJSON_IsObject(first) ? spotifymgr_json_string_field(first, "url") : NULL;
                if (image_url != NULL && image_url[0] != '\0')
                    break;
            }

            if (image_url != NULL && image_url[0] != '\0')
                break;
        }
    }

    if (playlist_name != NULL && playlist_name[0] != '\0' && out_name != NULL && out_name_size > 0)
        snprintf(out_name, out_name_size, "%s", playlist_name);
    if (image_url != NULL && image_url[0] != '\0' && out_image_url != NULL && out_image_url_size > 0)
        snprintf(out_image_url, out_image_url_size, "%s", image_url);

    cJSON_Delete(root);
    return 0;
}

static int spotifymgr_download_image_url(const char* url, uint8_t** out_data, size_t* out_size, const char* log_prefix)
{
    if (out_data == NULL || out_size == NULL)
        return -1;

    *out_data = NULL;
    *out_size = 0;

    if (url == NULL || url[0] == '\0')
        return -1;

    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return -1;

    spotifymgr_memory_buffer buffer = {
        .data = NULL,
        .size = 0
    };

    char normalized_url[1024];
    if (spotifymgr_normalize_image_url(url, normalized_url, sizeof(normalized_url)) != 0 || normalized_url[0] == '\0')
    {
        curl_easy_cleanup(curl);
        return -1;
    }

    curl_easy_setopt(curl, CURLOPT_URL, normalized_url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION " SwitchSpot-F44");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

    CURLcode result = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK || response_code < 200 || response_code >= 300 || buffer.data == NULL || buffer.size == 0)
    {
        log_warn(
            "%s image URL download failed. curl=%s status=%ld bytes=%zu url=%s normalized=%s\n",
            log_prefix != NULL ? log_prefix : "[PLAYLIST]",
            curl_easy_strerror(result),
            response_code,
            buffer.size,
            url != NULL ? url : "<null>",
            normalized_url
        );
        free(buffer.data);
        return -1;
    }

    *out_data = buffer.data;
    *out_size = buffer.size;
    return 0;
}

static void spotifymgr_playlist_content_clear(void)
{
    for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX; ++i)
    {
        free(spotify_playlist_tracks[i].cover_data);
        memset(&spotify_playlist_tracks[i], 0, sizeof(spotify_playlist_tracks[i]));
    }

    spotify_playlist_track_count = 0;
    spotify_playlist_content_available = 0;
    spotify_playlist_content_loading = 0;
    spotify_playlist_content_error = 0;
    spotify_playlist_content_error_message[0] = '\0';
    spotify_playlist_content_uri[0] = '\0';
    spotify_playlist_content_name[0] = '\0';
    spotify_playlist_content_revision++;
}

static const char* spotifymgr_playlist_json_track_uri(cJSON* item)
{
    const char* value = spotifymgr_json_string_field(item, "uri");
    if (value != NULL && value[0] != '\0')
        return value;

    value = spotifymgr_json_string_field(item, "track_uri");
    if (value != NULL && value[0] != '\0')
        return value;

    cJSON* track = cJSON_GetObjectItemCaseSensitive(item, "track");
    if (cJSON_IsObject(track))
    {
        value = spotifymgr_json_string_field(track, "uri");
        if (value != NULL && value[0] != '\0')
            return value;
        value = spotifymgr_json_string_field(track, "track_uri");
        if (value != NULL && value[0] != '\0')
            return value;
    }

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(item, "metadata");
    if (cJSON_IsObject(metadata))
    {
        value = spotifymgr_json_string_field(metadata, "uri");
        if (value != NULL && value[0] != '\0')
            return value;
        value = spotifymgr_json_string_field(metadata, "track_uri");
        if (value != NULL && value[0] != '\0')
            return value;
    }

    return NULL;
}


static int spotifymgr_playlist_context_first_track_uri(
    const uint8_t* data,
    size_t size,
    char* out_uri,
    size_t out_uri_size
)
{
    if (out_uri != NULL && out_uri_size > 0)
        out_uri[0] = '\0';

    if (data == NULL || size == 0 || out_uri == NULL || out_uri_size == 0)
        return -1;

    cJSON* root = cJSON_Parse((const char*)data);
    if (root == NULL || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return -1;
    }

    int found = 0;
    cJSON* pages = cJSON_GetObjectItemCaseSensitive(root, "pages");
    cJSON* page = NULL;
    cJSON_ArrayForEach(page, pages)
    {
        if (!cJSON_IsObject(page))
            continue;

        cJSON* tracks = cJSON_GetObjectItemCaseSensitive(page, "tracks");
        if (!cJSON_IsArray(tracks))
            tracks = cJSON_GetObjectItemCaseSensitive(page, "items");
        if (!cJSON_IsArray(tracks))
            continue;

        cJSON* item = NULL;
        cJSON_ArrayForEach(item, tracks)
        {
            if (!cJSON_IsObject(item))
                continue;

            const char* uri = spotifymgr_playlist_json_track_uri(item);
            if (uri != NULL && uri[0] != '\0')
            {
                snprintf(out_uri, out_uri_size, "%s", uri);
                found = 1;
                break;
            }
        }

        if (found)
            break;
    }

    cJSON_Delete(root);
    return found ? 0 : -1;
}

static const char* spotifymgr_playlist_json_track_title(cJSON* item)
{
    const char* value = spotifymgr_json_string_field(item, "name");
    if (value != NULL && value[0] != '\0')
        return value;
    value = spotifymgr_json_string_field(item, "title");
    if (value != NULL && value[0] != '\0')
        return value;

    cJSON* track = cJSON_GetObjectItemCaseSensitive(item, "track");
    if (cJSON_IsObject(track))
    {
        value = spotifymgr_json_string_field(track, "name");
        if (value != NULL && value[0] != '\0')
            return value;
        value = spotifymgr_json_string_field(track, "title");
        if (value != NULL && value[0] != '\0')
            return value;
    }

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(item, "metadata");
    if (cJSON_IsObject(metadata))
    {
        const char* keys[] = { "title", "name", "track_name", "track_title" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        {
            value = spotifymgr_json_string_field(metadata, keys[i]);
            if (value != NULL && value[0] != '\0')
                return value;
        }
    }

    return NULL;
}

static const char* spotifymgr_playlist_json_track_artist(cJSON* item)
{
    const char* value = spotifymgr_json_string_field(item, "artist");
    if (value != NULL && value[0] != '\0')
        return value;
    value = spotifymgr_json_string_field(item, "artist_name");
    if (value != NULL && value[0] != '\0')
        return value;

    cJSON* track = cJSON_GetObjectItemCaseSensitive(item, "track");
    if (cJSON_IsObject(track))
    {
        cJSON* artists = cJSON_GetObjectItemCaseSensitive(track, "artists");
        cJSON* first = cJSON_IsArray(artists) ? cJSON_GetArrayItem(artists, 0) : NULL;
        if (cJSON_IsObject(first))
        {
            value = spotifymgr_json_string_field(first, "name");
            if (value != NULL && value[0] != '\0')
                return value;
        }
        value = spotifymgr_json_string_field(track, "artist_name");
        if (value != NULL && value[0] != '\0')
            return value;
    }

    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(item, "metadata");
    if (cJSON_IsObject(metadata))
    {
        const char* keys[] = { "artist_name", "artist", "artist_names", "artists" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        {
            value = spotifymgr_json_string_field(metadata, keys[i]);
            if (value != NULL && value[0] != '\0')
                return value;
        }
    }

    return NULL;
}

static const char* spotifymgr_playlist_json_track_image_url(cJSON* item)
{
    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(item, "metadata");
    if (cJSON_IsObject(metadata))
    {
        const char* keys[] = {
            "image_url", "image_xlarge_url", "image_large_url", "image_small_url",
            "album_image_url", "cover_image_url", "cover_art_url"
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        {
            const char* value = spotifymgr_json_string_field(metadata, keys[i]);
            if (value != NULL && value[0] != '\0')
                return value;
        }
    }

    cJSON* track = cJSON_GetObjectItemCaseSensitive(item, "track");
    cJSON* album = cJSON_IsObject(track) ? cJSON_GetObjectItemCaseSensitive(track, "album") : NULL;
    cJSON* images = cJSON_IsObject(album) ? cJSON_GetObjectItemCaseSensitive(album, "images") : NULL;
    cJSON* first = cJSON_IsArray(images) ? cJSON_GetArrayItem(images, 0) : NULL;
    const char* value = cJSON_IsObject(first) ? spotifymgr_json_string_field(first, "url") : NULL;
    if (value != NULL && value[0] != '\0')
        return value;

    return NULL;
}

static int spotifymgr_playlist_content_add_track(
    const char* uri,
    const char* title,
    const char* artist,
    const char* image_url
)
{
    if (uri == NULL || uri[0] == '\0' || spotify_playlist_track_count >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
        return 0;

    spotifymgr_playlist_track_entry* entry = &spotify_playlist_tracks[spotify_playlist_track_count];
    memset(entry, 0, sizeof(*entry));
    snprintf(entry->uri, sizeof(entry->uri), "%s", uri);
    snprintf(entry->title, sizeof(entry->title), "%s", title != NULL && title[0] != '\0' ? title : "");
    snprintf(entry->artist, sizeof(entry->artist), "%s", artist != NULL && artist[0] != '\0' ? artist : "");
    entry->metadata_ready = (title != NULL && title[0] != '\0') ? 1 : 0;

    if (image_url != NULL && image_url[0] != '\0')
    {
        if (spotifymgr_download_image_url(image_url, &entry->cover_data, &entry->cover_size, "[PLAYLIST]") == 0)
            entry->cover_revision = ++spotify_playlist_cover_revision_counter;
    }

    entry->available = 1;
    spotify_playlist_track_count++;
    return 1;
}

static size_t spotifymgr_playlist_content_parse_context_json(const uint8_t* data, size_t size)
{
    if (data == NULL || size == 0)
        return 0;

    cJSON* root = cJSON_Parse((const char*)data);
    if (root == NULL || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return 0;
    }

    const char* playlist_name = spotifymgr_json_string_field(root, "name");
    if (playlist_name == NULL || playlist_name[0] == '\0')
        playlist_name = spotifymgr_json_string_field(root, "title");
    cJSON* metadata = cJSON_GetObjectItemCaseSensitive(root, "metadata");
    if ((playlist_name == NULL || playlist_name[0] == '\0') && cJSON_IsObject(metadata))
    {
        playlist_name = spotifymgr_json_string_field(metadata, "name");
        if (playlist_name == NULL || playlist_name[0] == '\0')
            playlist_name = spotifymgr_json_string_field(metadata, "title");
        if (playlist_name == NULL || playlist_name[0] == '\0')
            playlist_name = spotifymgr_json_string_field(metadata, "context_description");
    }
    if (playlist_name != NULL && playlist_name[0] != '\0')
    {
        snprintf(spotify_playlist_content_name, sizeof(spotify_playlist_content_name), "%s", playlist_name);
        log_info("[PLAYLIST] F46 selected playlist name=\"%s\".", spotify_playlist_content_name);
    }

    size_t added = 0;
    cJSON* pages = cJSON_GetObjectItemCaseSensitive(root, "pages");
    cJSON* page = NULL;
    cJSON_ArrayForEach(page, pages)
    {
        if (!cJSON_IsObject(page))
            continue;

        cJSON* tracks = cJSON_GetObjectItemCaseSensitive(page, "tracks");
        if (!cJSON_IsArray(tracks))
            tracks = cJSON_GetObjectItemCaseSensitive(page, "items");
        if (!cJSON_IsArray(tracks))
            continue;

        cJSON* item = NULL;
        cJSON_ArrayForEach(item, tracks)
        {
            if (!cJSON_IsObject(item))
                continue;

            const char* uri = spotifymgr_playlist_json_track_uri(item);
            if (uri == NULL || uri[0] == '\0')
                continue;

            added += (size_t)spotifymgr_playlist_content_add_track(
                uri,
                spotifymgr_playlist_json_track_title(item),
                spotifymgr_playlist_json_track_artist(item),
                spotifymgr_playlist_json_track_image_url(item)
            );

            if (spotify_playlist_track_count >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
                break;
        }

        if (spotify_playlist_track_count >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
            break;
    }

    cJSON_Delete(root);
    return added;
}

static int spotifymgr_fetch_playlist_contents(const spotifymgr_playlist_rootlist_entry* playlist)
{
    if (
        playlist == NULL || playlist->uri[0] == '\0' ||
        spotify_connect_bearer_token == NULL || spotify_connect_bearer_token[0] == '\0' ||
        spotify_connect_client_token == NULL || spotify_connect_client_token[0] == '\0'
    )
    {
        log_warn("[PLAYLIST] F44 cannot fetch playlist contents: missing playlist or tokens.\n");
        return -1;
    }

    char playlist_uri_copy[SPOTIFYMGR_PLAYLIST_URI_MAX];
    snprintf(playlist_uri_copy, sizeof(playlist_uri_copy), "%s", playlist->uri);

    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return -1;

    spotifymgr_playlist_content_clear();
    spotify_playlist_content_loading = 1;
    snprintf(spotify_playlist_content_uri, sizeof(spotify_playlist_content_uri), "%s", playlist->uri);
    snprintf(
        spotify_playlist_content_name,
        sizeof(spotify_playlist_content_name),
        "%s",
        playlist->name[0] != '\0' ? playlist->name : (playlist->id[0] != '\0' ? playlist->id : "Playlist")
    );

    char url[1024];
    snprintf(
        url,
        sizeof(url),
        "https://spclient.wg.spotify.com:443/context-resolve/v1/%s",
        playlist->uri
    );

    char authorization_header[4096];
    snprintf(authorization_header, sizeof(authorization_header), "Authorization: Bearer %s", spotify_connect_bearer_token);

    char client_token_header[4096];
    snprintf(client_token_header, sizeof(client_token_header), "client-token: %s", spotify_connect_client_token);

    char connection_id_header[4096];
    connection_id_header[0] = '\0';
    if (spotify_connect_connection_id != NULL && spotify_connect_connection_id[0] != '\0')
        snprintf(connection_id_header, sizeof(connection_id_header), "X-Spotify-Connection-Id: %s", spotify_connect_connection_id);

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    if (connection_id_header[0] != '\0')
        headers = curl_slist_append(headers, connection_id_header);

    spotifymgr_memory_buffer response = { .data = NULL, .size = 0 };
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION " SwitchSpot-F44");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    log_info("[PLAYLIST] F44 GET %s\n", url);

    CURLcode result = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    log_info(
        "[PLAYLIST] F44 playlist contents HTTP status=%ld response_bytes=%zu playlist=%s\n",
        response_code,
        response.size,
        playlist->uri
    );

    spotify_playlist_content_loading = 0;

    if (result != CURLE_OK || response_code < 200 || response_code >= 300 || response.data == NULL || response.size == 0)
    {
        log_warn(
            "[PLAYLIST] F44 playlist contents fetch failed: curl=%s status=%ld bytes=%zu\n",
            curl_easy_strerror(result),
            response_code,
            response.size
        );
        spotify_playlist_content_error = 1;
        snprintf(
            spotify_playlist_content_error_message,
            sizeof(spotify_playlist_content_error_message),
            "Could not load this playlist (HTTP %ld)",
            response_code
        );
        spotify_playlist_content_available = 0;
        spotify_playlist_track_count = 0;
        if (response_code == 403 || response_code == 404)
            spotifymgr_playlist_rootlist_mark_failed_uri(playlist_uri_copy, response_code);
        free(response.data);
        spotify_playlist_content_revision++;
        return -1;
    }

    size_t added = spotifymgr_playlist_content_parse_context_json(response.data, response.size);
    if (spotify_playlist_content_name[0] != '\0')
        spotifymgr_playlist_rootlist_update_name(playlist->uri, spotify_playlist_content_name);
    spotify_playlist_content_available = added > 0 ? 1 : 0;
    spotify_playlist_content_revision++;

    log_info(
        "[PLAYLIST] F44 parsed selected playlist contents: playlist=%s tracks=%zu revision=%u\n",
        playlist->uri,
        spotify_playlist_track_count,
        spotify_playlist_content_revision
    );

    size_t log_count = spotify_playlist_track_count < 10 ? spotify_playlist_track_count : 10;
    for (size_t i = 0; i < log_count; ++i)
    {
        log_info(
            "[PLAYLIST] F44 track[%zu]: title=\"%s\" artist=\"%s\" uri=%s cover_bytes=%zu\n",
            i,
            spotify_playlist_tracks[i].title[0] != '\0' ? spotify_playlist_tracks[i].title : "<missing>",
            spotify_playlist_tracks[i].artist[0] != '\0' ? spotify_playlist_tracks[i].artist : "<missing>",
            spotify_playlist_tracks[i].uri[0] != '\0' ? spotify_playlist_tracks[i].uri : "<missing>",
            spotify_playlist_tracks[i].cover_size
        );
    }

    free(response.data);
    return added > 0 ? 0 : -1;
}


static int spotifymgr_playlist_preflight_index(size_t index)
{
    if (index >= spotify_playlist_rootlist_count)
        return 0;

    spotifymgr_playlist_rootlist_entry* entry = &spotify_playlist_rootlist[index];
    if (entry->uri[0] == '\0')
        return 0;

    if (
        entry->preflight_status == SPOTIFYMGR_PLAYLIST_PREFLIGHT_OK ||
        entry->preflight_status == SPOTIFYMGR_PLAYLIST_PREFLIGHT_FAILED
    )
    {
        return 0;
    }

    if (
        spotify_connect_bearer_token == NULL || spotify_connect_bearer_token[0] == '\0' ||
        spotify_connect_client_token == NULL || spotify_connect_client_token[0] == '\0'
    )
    {
        return 0;
    }

    char playlist_uri[SPOTIFYMGR_PLAYLIST_URI_MAX];
    snprintf(playlist_uri, sizeof(playlist_uri), "%s", entry->uri);

    char url[1024];
    snprintf(
        url,
        sizeof(url),
        "https://spclient.wg.spotify.com:443/context-resolve/v1/%s",
        playlist_uri
    );

    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return -1;

    char authorization_header[4096];
    snprintf(authorization_header, sizeof(authorization_header), "Authorization: Bearer %s", spotify_connect_bearer_token);

    char client_token_header[4096];
    snprintf(client_token_header, sizeof(client_token_header), "client-token: %s", spotify_connect_client_token);

    char connection_id_header[4096];
    connection_id_header[0] = '\0';
    if (spotify_connect_connection_id != NULL && spotify_connect_connection_id[0] != '\0')
        snprintf(connection_id_header, sizeof(connection_id_header), "X-Spotify-Connection-Id: %s", spotify_connect_connection_id);

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    if (connection_id_header[0] != '\0')
        headers = curl_slist_append(headers, connection_id_header);

    entry->preflight_status = SPOTIFYMGR_PLAYLIST_PREFLIGHT_PENDING;
    entry->preflight_http_status = 0;
    spotify_playlist_rootlist_revision++;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    spotifymgr_memory_buffer response = { .data = NULL, .size = 0 };
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION " SwitchSpot-F50");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    log_info("[PLAYLIST] F49 preflighting playlist row: index=%zu uri=%s.\n", index, playlist_uri);

    CURLcode result = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        if (strcmp(spotify_playlist_rootlist[i].uri, playlist_uri) == 0)
        {
            spotify_playlist_rootlist[i].preflight_http_status = response_code;
            if (result == CURLE_OK && response_code >= 200 && response_code < 300)
            {
                char hydrated_name[SPOTIFYMGR_PLAYLIST_NAME_MAX];
                char image_url[1024];
                hydrated_name[0] = '\0';
                image_url[0] = '\0';

                if (spotifymgr_playlist_parse_browser_context_metadata(
                        response.data,
                        response.size,
                        hydrated_name,
                        sizeof(hydrated_name),
                        image_url,
                        sizeof(image_url)
                    ) == 0)
                {
                    if (hydrated_name[0] != '\0' && strcmp(spotify_playlist_rootlist[i].name, hydrated_name) != 0)
                    {
                        snprintf(spotify_playlist_rootlist[i].name, sizeof(spotify_playlist_rootlist[i].name), "%s", hydrated_name);
                        log_info(
                            "[PLAYLIST] F50 hydrated playlist browser name: index=%zu uri=%s name=\"%s\".\n",
                            i,
                            playlist_uri,
                            hydrated_name
                        );
                    }

                    if (image_url[0] != '\0' && spotify_playlist_rootlist[i].cover_data == NULL)
                    {
                        uint8_t* cover_data = NULL;
                        size_t cover_size = 0;
                        if (spotifymgr_download_image_url(image_url, &cover_data, &cover_size, "[PLAYLIST]") == 0)
                        {
                            spotify_playlist_rootlist[i].cover_data = cover_data;
                            spotify_playlist_rootlist[i].cover_size = cover_size;
                            spotify_playlist_rootlist[i].cover_revision = ++spotify_playlist_cover_revision_counter;
                            log_info(
                                "[PLAYLIST] F50 hydrated playlist browser cover: index=%zu uri=%s bytes=%zu.\n",
                                i,
                                playlist_uri,
                                cover_size
                            );
                        }
                    }


                    if (spotify_playlist_rootlist[i].cover_data == NULL)
                    {
                        char first_track_uri[SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX];
                        first_track_uri[0] = '\0';
                        if (spotifymgr_playlist_context_first_track_uri(
                                response.data,
                                response.size,
                                first_track_uri,
                                sizeof(first_track_uri)
                            ) == 0)
                        {
                            spotifymgr_playlist_browser_cover_meta_ensure(i, playlist_uri, first_track_uri);
                        }
                        else
                        {
                            log_info(
                                "[PLAYLIST] F55 no first-track cover fallback candidate for playlist index=%zu uri=%s.\n",
                                i,
                                playlist_uri
                            );
                        }
                    }
                }

                spotify_playlist_rootlist[i].preflight_status = SPOTIFYMGR_PLAYLIST_PREFLIGHT_OK;
                spotify_playlist_rootlist_revision++;
                log_info(
                    "[PLAYLIST] F50 playlist preflight/hydration OK: index=%zu uri=%s status=%ld bytes=%zu.\n",
                    i,
                    playlist_uri,
                    response_code,
                    response.size
                );
            }
            else if (result == CURLE_OK && (response_code == 400 || response_code == 403 || response_code == 404))
            {
                spotify_playlist_rootlist[i].preflight_status = SPOTIFYMGR_PLAYLIST_PREFLIGHT_FAILED;
                spotify_playlist_rootlist[i].preflight_http_status = response_code;
                spotifymgr_playlist_rootlist_remove_index(i, response_code);
            }
            else
            {
                spotify_playlist_rootlist[i].preflight_status = SPOTIFYMGR_PLAYLIST_PREFLIGHT_UNKNOWN;
                spotify_playlist_rootlist_revision++;
                log_warn(
                    "[PLAYLIST] F51 playlist preflight inconclusive: uri=%s curl=%s status=%ld. Keeping row visible.\n",
                    playlist_uri,
                    curl_easy_strerror(result),
                    response_code
                );
            }
            free(response.data);
            return 1;
        }
    }

    free(response.data);
    return 0;
}

static void spotifymgr_playlist_preflight_pump(void)
{
    if (!spotify_playlist_preflight_hint_active || spotify_playlist_rootlist_count == 0)
        return;

    uint64_t now = armGetSystemTick();
    if (spotify_playlist_preflight_next_due_tick != 0 && now < spotify_playlist_preflight_next_due_tick)
        return;

    size_t first = spotify_playlist_preflight_hint_first;
    if (first >= spotify_playlist_rootlist_count)
        first = 0;

    size_t end = first + spotify_playlist_preflight_hint_count + 2;
    if (end > spotify_playlist_rootlist_count)
        end = spotify_playlist_rootlist_count;

    for (size_t i = first; i < end; ++i)
    {
        if (spotify_playlist_rootlist[i].preflight_status == SPOTIFYMGR_PLAYLIST_PREFLIGHT_UNKNOWN)
        {
            spotifymgr_playlist_preflight_index(i);
            spotify_playlist_preflight_next_due_tick = armGetSystemTick() + armNsToTicks(SPOTIFYMGR_PLAYLIST_PREFLIGHT_DELAY_NS);
            return;
        }
    }
}


/* F41 diagnostic only: check whether the Login5 bearer token can call
 * Spotify's public Web API playlist endpoint. This intentionally does not
 * feed any UI state yet; it only logs status/body shape so we can decide
 * whether the playlist browser should use api.spotify.com or an internal
 * spclient endpoint. */
static void spotifymgr_debug_test_webapi_playlists(const char* bearer)
{
    if (bearer == NULL || bearer[0] == '\0')
    {
        log_warn("[PLAYLIST TEST] F41 skipped Web API playlist test: missing bearer token.\n");
        return;
    }

    CURL* curl = curl_easy_init();
    if (curl == NULL)
    {
        log_error("[PLAYLIST TEST] F41 curl_easy_init failed.\n");
        return;
    }

    char auth_header[4096];
    snprintf(
        auth_header,
        sizeof(auth_header),
        "Authorization: Bearer %s",
        bearer
    );

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, auth_header);
    headers = curl_slist_append(headers, "Accept: application/json");

    spotifymgr_memory_buffer response = {
        .data = NULL,
        .size = 0
    };

    const char* url = "https://api.spotify.com/v1/me/playlists?limit=5&offset=0";

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION " SwitchSpot-F41");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    log_info("[PLAYLIST TEST] F41 GET %s\n", url);

    CURLcode result = curl_easy_perform(curl);

    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK)
    {
        log_error(
            "[PLAYLIST TEST] F41 Web API request failed: %s\n",
            curl_easy_strerror(result)
        );
        free(response.data);
        return;
    }

    log_info(
        "[PLAYLIST TEST] F41 Web API playlists HTTP status=%ld response_bytes=%zu\n",
        response_code,
        response.size
    );

    if (response.data == NULL || response.size == 0)
    {
        log_warn("[PLAYLIST TEST] F41 Web API returned an empty body.\n");
        free(response.data);
        return;
    }

    if (response_code < 200 || response_code >= 300)
    {
        size_t preview_len = response.size;
        if (preview_len > 512)
            preview_len = 512;

        char preview[513];
        for (size_t i = 0; i < preview_len; ++i)
        {
            uint8_t ch = response.data[i];
            preview[i] = (ch >= 0x20 && ch <= 0x7e) ? (char)ch : '.';
        }
        preview[preview_len] = '\0';

        log_warn(
            "[PLAYLIST TEST] F41 Web API playlist access failed. body_preview=%s\n",
            preview
        );
        free(response.data);
        return;
    }

    cJSON* root = cJSON_ParseWithLength((const char*)response.data, response.size);
    if (root == NULL)
    {
        log_error("[PLAYLIST TEST] F41 failed to parse playlist JSON response.\n");
        free(response.data);
        return;
    }

    const cJSON* total = cJSON_GetObjectItemCaseSensitive(root, "total");
    const cJSON* limit = cJSON_GetObjectItemCaseSensitive(root, "limit");
    const cJSON* items = cJSON_GetObjectItemCaseSensitive(root, "items");

    int item_count = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    log_info(
        "[PLAYLIST TEST] F41 playlist API works: total=%d limit=%d returned_items=%d\n",
        cJSON_IsNumber(total) ? total->valueint : -1,
        cJSON_IsNumber(limit) ? limit->valueint : -1,
        item_count
    );

    for (int i = 0; i < item_count && i < 5; ++i)
    {
        const cJSON* item = cJSON_GetArrayItem(items, i);
        const cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
        const cJSON* uri = cJSON_GetObjectItemCaseSensitive(item, "uri");
        const cJSON* owner = cJSON_GetObjectItemCaseSensitive(item, "owner");
        const cJSON* owner_name = owner != NULL ? cJSON_GetObjectItemCaseSensitive(owner, "display_name") : NULL;
        const cJSON* tracks = cJSON_GetObjectItemCaseSensitive(item, "tracks");
        const cJSON* tracks_total = tracks != NULL ? cJSON_GetObjectItemCaseSensitive(tracks, "total") : NULL;
        const cJSON* images = cJSON_GetObjectItemCaseSensitive(item, "images");
        const cJSON* first_image = cJSON_IsArray(images) ? cJSON_GetArrayItem(images, 0) : NULL;
        const cJSON* image_url = first_image != NULL ? cJSON_GetObjectItemCaseSensitive(first_image, "url") : NULL;

        log_info(
            "[PLAYLIST TEST] F41 playlist[%d]: name=\"%s\" owner=\"%s\" tracks=%d uri=%s image=%s\n",
            i,
            cJSON_IsString(name) && name->valuestring != NULL ? name->valuestring : "<missing>",
            cJSON_IsString(owner_name) && owner_name->valuestring != NULL ? owner_name->valuestring : "<missing>",
            cJSON_IsNumber(tracks_total) ? tracks_total->valueint : -1,
            cJSON_IsString(uri) && uri->valuestring != NULL ? uri->valuestring : "<missing>",
            cJSON_IsString(image_url) && image_url->valuestring != NULL ? image_url->valuestring : "<missing>"
        );
    }

    cJSON_Delete(root);
    free(response.data);
}


/* F42 internal spclient rootlist fetch/cache. F41b proved that the
 * librespot-style /playlist/v2/user/<user>/rootlist endpoint is accessible.
 * This step parses/cache playlist URIs cleanly and leaves richer playlist
 * metadata resolution for the next patch. */
static void spotifymgr_debug_test_spclient_rootlist(
    const char* bearer,
    const char* client_token,
    const char* connection_id,
    const char* username
)
{
    if (
        bearer == NULL || bearer[0] == '\0' ||
        client_token == NULL || client_token[0] == '\0' ||
        username == NULL || username[0] == '\0'
    )
    {
        log_warn("[PLAYLIST] F42 skipped spclient rootlist fetch: missing bearer/client-token/username.\n");
        return;
    }

    CURL* curl = curl_easy_init();
    if (curl == NULL)
    {
        log_error("[PLAYLIST] F42 curl_easy_init failed for spclient rootlist.\n");
        return;
    }

    char* escaped_username = curl_easy_escape(curl, username, 0);
    if (escaped_username == NULL)
    {
        log_error("[PLAYLIST] F42 failed to URL-escape username for rootlist fetch.\n");
        curl_easy_cleanup(curl);
        return;
    }

    char url[1024];
    snprintf(
        url,
        sizeof(url),
        "https://spclient.wg.spotify.com:443/playlist/v2/user/%s/rootlist?decorate=revision,attributes,length,owner,capabilities,status_code&from=0&length=20",
        escaped_username
    );

    char authorization_header[4096];
    snprintf(
        authorization_header,
        sizeof(authorization_header),
        "Authorization: Bearer %s",
        bearer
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
    headers = curl_slist_append(headers, "Accept: application/x-protobuf");
    headers = curl_slist_append(headers, authorization_header);
    headers = curl_slist_append(headers, client_token_header);
    if (connection_id_header[0] != '\0')
        headers = curl_slist_append(headers, connection_id_header);

    spotifymgr_memory_buffer response = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION " SwitchSpot-F42");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    log_info("[PLAYLIST] F42 GET %s\n", url);

    CURLcode result = curl_easy_perform(curl);

    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_slist_free_all(headers);
    curl_free(escaped_username);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK)
    {
        log_error(
            "[PLAYLIST] F42 spclient rootlist request failed: %s\n",
            curl_easy_strerror(result)
        );
        free(response.data);
        return;
    }

    log_info(
        "[PLAYLIST] F42 spclient rootlist HTTP status=%ld response_bytes=%zu\n",
        response_code,
        response.size
    );

    if (response_code != 200)
    {
        if (response.data != NULL && response.size > 0)
        {
            char text_preview[161];
            size_t text_len = response.size < 160 ? response.size : 160;
            for (size_t i = 0; i < text_len; ++i)
            {
                unsigned char ch = response.data[i];
                text_preview[i] = (ch >= 32 && ch <= 126) ? (char)ch : '.';
            }
            text_preview[text_len] = '\0';
            log_warn(
                "[PLAYLIST] F42 spclient rootlist failed. body_preview=%s\n",
                text_preview
            );
        }
        else
        {
            log_warn("[PLAYLIST] F42 spclient rootlist failed with empty body.\n");
        }
        free(response.data);
        return;
    }

    if (response.data == NULL || response.size == 0)
    {
        log_warn("[PLAYLIST] F42 spclient rootlist returned HTTP 200 but empty body.\n");
        free(response.data);
        return;
    }

    spotifymgr_playlist_rootlist_clear();
    size_t protobuf_added = spotifymgr_playlist_rootlist_parse_selected_content(
        response.data,
        response.size
    );
    size_t scan_added = spotifymgr_playlist_rootlist_scan_ascii(
        response.data,
        response.size
    );

    log_info(
        "[PLAYLIST] F42 spclient rootlist parsed: protobuf_added=%zu scan_added=%zu total=%zu\n",
        protobuf_added,
        scan_added,
        spotify_playlist_rootlist_count
    );
    spotifymgr_playlist_rootlist_log_cache();

    free(response.data);
}

static void spotifymgr_queue_meta_clear_entry(size_t index)
{
    if (index >= CONNECT_STATE_QUEUE_PREVIEW_MAX)
        return;

    spotifymgr_queue_meta_entry* entry = &spotify_queue_meta[index];
    free(entry->cover_data);
    memset(entry, 0, sizeof(*entry));
}

static void spotifymgr_queue_meta_clear_all(void)
{
    for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
        spotifymgr_queue_meta_clear_entry(i);
}

static int spotifymgr_build_track_metadata_uri(const char* track_uri, char** out_uri)
{
    static const char* track_uri_prefix = "spotify:track:";
    static const char* metadata_track_uri_prefix = "hm://metadata/3/track/";

    if (out_uri == NULL)
        return -1;
    *out_uri = NULL;

    if (track_uri == NULL || track_uri[0] == '\0')
        return -1;

    const size_t track_uri_prefix_len = strlen(track_uri_prefix);
    if (
        strncmp(track_uri, track_uri_prefix, track_uri_prefix_len) != 0 ||
        strlen(track_uri + track_uri_prefix_len) != SPOTIFY_ID_B62_LENGTH
    )
    {
        return -1;
    }

    char track_id_b62[SPOTIFY_ID_B62_LENGTH + 1];
    memcpy(track_id_b62, track_uri + track_uri_prefix_len, SPOTIFY_ID_B62_LENGTH);
    track_id_b62[SPOTIFY_ID_B62_LENGTH] = '\0';

    spotify_id track_id = spotify_id_from_b62(track_id_b62, SAT_Track);
    char track_id_b16[SPOTIFY_ID_B16_LENGTH + 1];
    spotify_id_to_b16(track_id_b16, track_id);

    size_t mercury_url_len = strlen(metadata_track_uri_prefix) + SPOTIFY_ID_B16_LENGTH;
    char* mercury_url = malloc(mercury_url_len + 1);
    if (mercury_url == NULL)
        return -1;

    snprintf(mercury_url, mercury_url_len + 1, "%s%s", metadata_track_uri_prefix, track_id_b16);
    *out_uri = mercury_url;
    return 0;
}

static Image* spotifymgr_find_queue_thumbnail_image(Track* track)
{
    if (
        track == NULL ||
        track->album == NULL ||
        track->album->cover_group == NULL ||
        track->album->cover_group->n_image == 0
    )
    {
        return NULL;
    }

    ImageGroup* covers = track->album->cover_group;
    Image* fallback = NULL;
    Image* default_image = NULL;

    for (size_t i = 0; i < covers->n_image; i++)
    {
        Image* image = covers->image[i];
        if (
            image == NULL ||
            !image->has_file_id ||
            image->file_id.data == NULL ||
            image->file_id.len != SPOTIFY_FILE_ID_RAW_LENGTH
        )
        {
            continue;
        }

        if (fallback == NULL)
            fallback = image;

        if (image->has_size && image->size == IMAGE__SIZE__SMALL)
            return image;

        if (image->has_size && image->size == IMAGE__SIZE__DEFAULT)
            default_image = image;
    }

    return default_image != NULL ? default_image : fallback;
}

static int spotifymgr_download_cover_image(Image* image, uint8_t** out_data, size_t* out_size, const char* log_prefix)
{
    if (out_data == NULL || out_size == NULL)
        return -1;

    *out_data = NULL;
    *out_size = 0;

    if (
        image == NULL ||
        !image->has_file_id ||
        image->file_id.data == NULL ||
        image->file_id.len != SPOTIFY_FILE_ID_RAW_LENGTH
    )
    {
        return -1;
    }

    spotify_file_id image_id = spotify_file_id_from_raw(image->file_id.data);
    char image_id_b16[SPOTIFY_FILE_ID_B16_LENGTH + 1];
    spotify_file_id_to_b16(image_id_b16, image_id);

    char url[256];
    snprintf(url, sizeof(url), "https://i.scdn.co/image/%s", image_id_b16);

    CURL* curl = curl_easy_init();
    if (curl == NULL)
        return -1;

    spotifymgr_memory_buffer buffer = {
        .data = NULL,
        .size = 0
    };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

    CURLcode result = curl_easy_perform(curl);
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK || response_code < 200 || response_code >= 300 || buffer.data == NULL || buffer.size == 0)
    {
        log_warn(
            "%s cover download failed. curl=%s status=%ld bytes=%zu\n",
            log_prefix != NULL ? log_prefix : "[COVER]",
            curl_easy_strerror(result),
            response_code,
            buffer.size
        );
        free(buffer.data);
        return -1;
    }

    *out_data = buffer.data;
    *out_size = buffer.size;
    return 0;
}

static int spotifymgr_queue_meta_request_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;

    spotifymgr_queue_meta_lookup* lookup = state;
    if (lookup == NULL || lookup->index >= CONNECT_STATE_QUEUE_PREVIEW_MAX)
        goto cleanup;

    spotifymgr_queue_meta_entry* entry = &spotify_queue_meta[lookup->index];
    if (
        lookup->track_uri == NULL ||
        strcmp(entry->uri, lookup->track_uri) != 0
    )
    {
        log_info(
            "[QUEUE META] F40 ignoring stale queue metadata reply for %s at index=%zu.\n",
            lookup->track_uri != NULL ? lookup->track_uri : "<missing>",
            lookup->index
        );
        goto cleanup;
    }

    entry->pending = 0;

    if (header == NULL || header->status_code >= 300 || parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        entry->failed = 1;
        log_warn(
            "[QUEUE META] F40 metadata request failed for %s. status=%d\n",
            entry->uri,
            header != NULL ? header->status_code : -1
        );
        goto cleanup;
    }

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        entry->failed = 1;
        log_warn("[QUEUE META] F40 failed to unpack metadata for %s.\n", entry->uri);
        goto cleanup;
    }

    entry->title[0] = '\0';
    entry->artist[0] = '\0';

    if (track->name != NULL)
    {
        snprintf(entry->title, sizeof(entry->title), "%s", track->name);
    }

    if (
        track->n_artist > 0 &&
        track->artist != NULL &&
        track->artist[0] != NULL &&
        track->artist[0]->name != NULL
    )
    {
        snprintf(entry->artist, sizeof(entry->artist), "%s", track->artist[0]->name);
    }

    free(entry->cover_data);
    entry->cover_data = NULL;
    entry->cover_size = 0;

    Image* thumb = spotifymgr_find_queue_thumbnail_image(track);
    if (thumb != NULL)
    {
        if (spotifymgr_download_cover_image(thumb, &entry->cover_data, &entry->cover_size, "[QUEUE META]") == 0)
            entry->cover_revision = ++spotify_queue_meta_revision_counter;
        else
            entry->cover_revision = ++spotify_queue_meta_revision_counter;
    }
    else
    {
        entry->cover_revision = ++spotify_queue_meta_revision_counter;
    }

    entry->ready = 1;
    entry->failed = 0;

    log_info(
        "[QUEUE META] F40 loaded queue metadata index=%zu title=\"%s\" artist=\"%s\" cover_bytes=%zu\n",
        lookup->index,
        entry->title,
        entry->artist,
        entry->cover_size
    );

    track__free_unpacked(track, NULL);

cleanup:
    if (lookup != NULL)
    {
        free(lookup->track_uri);
        free(lookup);
    }
    return 0;
}

static void spotifymgr_queue_meta_ensure(size_t index, const char* track_uri)
{
    if (index >= CONNECT_STATE_QUEUE_PREVIEW_MAX)
        return;

    if (track_uri == NULL || track_uri[0] == '\0')
    {
        spotifymgr_queue_meta_clear_entry(index);
        return;
    }

    spotifymgr_queue_meta_entry* entry = &spotify_queue_meta[index];
    if (strcmp(entry->uri, track_uri) != 0)
    {
        spotifymgr_queue_meta_clear_entry(index);
        snprintf(entry->uri, sizeof(entry->uri), "%s", track_uri);
    }

    if (entry->ready || entry->pending || entry->failed || mercury == NULL)
        return;

    char* mercury_url = NULL;
    if (spotifymgr_build_track_metadata_uri(track_uri, &mercury_url) != 0 || mercury_url == NULL)
    {
        entry->failed = 1;
        return;
    }

    spotifymgr_queue_meta_lookup* lookup = calloc(1, sizeof(*lookup));
    if (lookup == NULL)
    {
        free(mercury_url);
        entry->failed = 1;
        return;
    }

    lookup->index = index;
    lookup->track_uri = spotifymgr_copy_string(track_uri);
    if (lookup->track_uri == NULL)
    {
        free(mercury_url);
        free(lookup);
        entry->failed = 1;
        return;
    }

    entry->pending = 1;
    if (mercury_get_request(mercury, mercury_url, spotifymgr_queue_meta_request_handler, lookup) < 0)
    {
        entry->pending = 0;
        entry->failed = 1;
        free(lookup->track_uri);
        free(lookup);
        log_warn("[QUEUE META] F40 failed to enqueue metadata request for %s.\n", track_uri);
    }
    else
    {
        log_info("[QUEUE META] F40 requested metadata for queue index=%zu uri=%s.\n", index, track_uri);
    }

    free(mercury_url);
}

static void spotifymgr_queue_meta_copy_to_now_playing(size_t index)
{
    if (index >= CONNECT_STATE_QUEUE_PREVIEW_MAX)
        return;

    spotifymgr_queue_meta_entry* entry = &spotify_queue_meta[index];
    if (
        !entry->ready ||
        entry->uri[0] == '\0' ||
        strcmp(entry->uri, now_playing.queue_preview_uri[index]) != 0
    )
    {
        return;
    }

    now_playing.queue_preview_metadata_available[index] = 1;
    snprintf(
        now_playing.queue_preview_title[index],
        sizeof(now_playing.queue_preview_title[index]),
        "%s",
        entry->title[0] != '\0' ? entry->title : entry->uri
    );
    snprintf(
        now_playing.queue_preview_artist[index],
        sizeof(now_playing.queue_preview_artist[index]),
        "%s",
        entry->artist[0] != '\0' ? entry->artist : "Unknown artist"
    );
    now_playing.queue_preview_cover_data[index] = entry->cover_data;
    now_playing.queue_preview_cover_size[index] = entry->cover_size;
    now_playing.queue_preview_cover_revision[index] = entry->cover_revision;
}


static int spotifymgr_playlist_browser_cover_meta_request_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;

    spotifymgr_playlist_browser_cover_lookup* lookup = state;
    if (lookup == NULL || lookup->playlist_uri == NULL || lookup->track_uri == NULL)
        goto cleanup;

    spotifymgr_playlist_rootlist_entry* entry = NULL;
    size_t entry_index = 0;
    for (size_t i = 0; i < spotify_playlist_rootlist_count; ++i)
    {
        if (strcmp(spotify_playlist_rootlist[i].uri, lookup->playlist_uri) == 0)
        {
            entry = &spotify_playlist_rootlist[i];
            entry_index = i;
            break;
        }
    }

    if (entry == NULL)
    {
        log_info(
            "[PLAYLIST] F55 ignoring stale playlist cover metadata for removed playlist uri=%s.\n",
            lookup->playlist_uri
        );
        goto cleanup;
    }

    entry->cover_metadata_pending = 0;

    if (
        entry->cover_metadata_track_uri[0] != '\0' &&
        strcmp(entry->cover_metadata_track_uri, lookup->track_uri) != 0
    )
    {
        log_info(
            "[PLAYLIST] F55 ignoring stale first-track cover metadata playlist=%s track=%s active_track=%s.\n",
            lookup->playlist_uri,
            lookup->track_uri,
            entry->cover_metadata_track_uri
        );
        goto cleanup;
    }

    if (entry->cover_data != NULL)
        goto cleanup;

    if (header == NULL || header->status_code >= 300 || parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        entry->cover_metadata_failed = 1;
        log_warn(
            "[PLAYLIST] F55 first-track cover metadata failed playlist=%s track=%s status=%d.\n",
            lookup->playlist_uri,
            lookup->track_uri,
            header != NULL ? header->status_code : -1
        );
        spotify_playlist_rootlist_revision++;
        goto cleanup;
    }

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        entry->cover_metadata_failed = 1;
        log_warn(
            "[PLAYLIST] F55 failed to unpack first-track cover metadata playlist=%s track=%s.\n",
            lookup->playlist_uri,
            lookup->track_uri
        );
        spotify_playlist_rootlist_revision++;
        goto cleanup;
    }

    Image* thumb = spotifymgr_find_queue_thumbnail_image(track);
    if (thumb != NULL)
    {
        uint8_t* cover_data = NULL;
        size_t cover_size = 0;
        if (spotifymgr_download_cover_image(thumb, &cover_data, &cover_size, "[PLAYLIST]") == 0)
        {
            free(entry->cover_data);
            entry->cover_data = cover_data;
            entry->cover_size = cover_size;
            entry->cover_revision = ++spotify_playlist_cover_revision_counter;
            entry->cover_metadata_failed = 0;
            spotify_playlist_rootlist_revision++;
            log_info(
                "[PLAYLIST] F55 hydrated playlist browser cover from first track: index=%zu uri=%s track=%s bytes=%zu.\n",
                entry_index,
                lookup->playlist_uri,
                lookup->track_uri,
                cover_size
            );
        }
        else
        {
            entry->cover_metadata_failed = 1;
            spotify_playlist_rootlist_revision++;
        }
    }
    else
    {
        entry->cover_metadata_failed = 1;
        spotify_playlist_rootlist_revision++;
        log_info(
            "[PLAYLIST] F55 first-track metadata had no usable cover playlist=%s track=%s.\n",
            lookup->playlist_uri,
            lookup->track_uri
        );
    }

    track__free_unpacked(track, NULL);

cleanup:
    if (lookup != NULL)
    {
        free(lookup->playlist_uri);
        free(lookup->track_uri);
        free(lookup);
    }
    return 0;
}

static void spotifymgr_playlist_browser_cover_meta_ensure(size_t index, const char* playlist_uri, const char* track_uri)
{
    if (index >= spotify_playlist_rootlist_count || playlist_uri == NULL || track_uri == NULL || track_uri[0] == '\0')
        return;

    spotifymgr_playlist_rootlist_entry* entry = &spotify_playlist_rootlist[index];
    if (strcmp(entry->uri, playlist_uri) != 0)
        return;

    if (entry->cover_data != NULL || entry->cover_metadata_pending || entry->cover_metadata_failed || mercury == NULL)
        return;

    char* mercury_url = NULL;
    if (spotifymgr_build_track_metadata_uri(track_uri, &mercury_url) != 0 || mercury_url == NULL)
    {
        entry->cover_metadata_failed = 1;
        spotify_playlist_rootlist_revision++;
        return;
    }

    spotifymgr_playlist_browser_cover_lookup* lookup = calloc(1, sizeof(*lookup));
    if (lookup == NULL)
    {
        free(mercury_url);
        entry->cover_metadata_failed = 1;
        spotify_playlist_rootlist_revision++;
        return;
    }

    lookup->playlist_uri = spotifymgr_copy_string(playlist_uri);
    lookup->track_uri = spotifymgr_copy_string(track_uri);
    if (lookup->playlist_uri == NULL || lookup->track_uri == NULL)
    {
        free(lookup->playlist_uri);
        free(lookup->track_uri);
        free(lookup);
        free(mercury_url);
        entry->cover_metadata_failed = 1;
        spotify_playlist_rootlist_revision++;
        return;
    }

    snprintf(entry->cover_metadata_track_uri, sizeof(entry->cover_metadata_track_uri), "%s", track_uri);
    entry->cover_metadata_pending = 1;
    if (mercury_get_request(mercury, mercury_url, spotifymgr_playlist_browser_cover_meta_request_handler, lookup) < 0)
    {
        entry->cover_metadata_pending = 0;
        entry->cover_metadata_failed = 1;
        free(lookup->playlist_uri);
        free(lookup->track_uri);
        free(lookup);
        log_warn(
            "[PLAYLIST] F55 failed to enqueue first-track cover metadata request playlist=%s track=%s.\n",
            playlist_uri,
            track_uri
        );
        spotify_playlist_rootlist_revision++;
    }
    else
    {
        log_info(
            "[PLAYLIST] F55 requested first-track cover metadata: index=%zu playlist=%s track=%s.\n",
            index,
            playlist_uri,
            track_uri
        );
    }

    free(mercury_url);
}

static int spotifymgr_playlist_track_meta_request_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;

    spotifymgr_playlist_track_meta_lookup* lookup = state;
    if (lookup == NULL || lookup->index >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
        goto cleanup;

    spotifymgr_playlist_track_entry* entry = &spotify_playlist_tracks[lookup->index];
    if (
        lookup->track_uri == NULL ||
        entry->uri[0] == '\0' ||
        strcmp(entry->uri, lookup->track_uri) != 0
    )
    {
        log_info(
            "[PLAYLIST META] F46 ignoring stale playlist metadata reply for %s at index=%zu.\n",
            lookup->track_uri != NULL ? lookup->track_uri : "<missing>",
            lookup->index
        );
        goto cleanup;
    }

    entry->metadata_pending = 0;

    if (header == NULL || header->status_code >= 300 || parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        entry->metadata_failed = 1;
        log_warn(
            "[PLAYLIST META] F46 metadata request failed for %s. status=%d\n",
            entry->uri,
            header != NULL ? header->status_code : -1
        );
        goto cleanup;
    }

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        entry->metadata_failed = 1;
        log_warn("[PLAYLIST META] F46 failed to unpack metadata for %s.\n", entry->uri);
        goto cleanup;
    }

    if (track->name != NULL && track->name[0] != '\0')
        snprintf(entry->title, sizeof(entry->title), "%s", track->name);

    if (
        track->n_artist > 0 &&
        track->artist != NULL &&
        track->artist[0] != NULL &&
        track->artist[0]->name != NULL &&
        track->artist[0]->name[0] != '\0'
    )
    {
        snprintf(entry->artist, sizeof(entry->artist), "%s", track->artist[0]->name);
    }

    free(entry->cover_data);
    entry->cover_data = NULL;
    entry->cover_size = 0;

    Image* thumb = spotifymgr_find_queue_thumbnail_image(track);
    if (thumb != NULL)
    {
        if (spotifymgr_download_cover_image(thumb, &entry->cover_data, &entry->cover_size, "[PLAYLIST META]") == 0)
            entry->cover_revision = ++spotify_playlist_cover_revision_counter;
        else
            entry->cover_revision = ++spotify_playlist_cover_revision_counter;
    }
    else
    {
        entry->cover_revision = ++spotify_playlist_cover_revision_counter;
    }

    entry->metadata_ready = 1;
    entry->metadata_failed = 0;
    spotify_playlist_content_revision++;

    log_info(
        "[PLAYLIST META] F46 loaded playlist track metadata index=%zu title=\"%s\" artist=\"%s\" cover_bytes=%zu\n",
        lookup->index,
        entry->title[0] != '\0' ? entry->title : "<missing>",
        entry->artist[0] != '\0' ? entry->artist : "<missing>",
        entry->cover_size
    );

    track__free_unpacked(track, NULL);

cleanup:
    if (lookup != NULL)
    {
        free(lookup->track_uri);
        free(lookup);
    }
    return 0;
}

static void spotifymgr_playlist_track_meta_ensure(size_t index)
{
    if (index >= spotify_playlist_track_count || index >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
        return;

    spotifymgr_playlist_track_entry* entry = &spotify_playlist_tracks[index];
    if (!entry->available || entry->uri[0] == '\0')
        return;

    if (entry->metadata_ready || entry->metadata_pending || entry->metadata_failed || mercury == NULL)
        return;

    char* mercury_url = NULL;
    if (spotifymgr_build_track_metadata_uri(entry->uri, &mercury_url) != 0 || mercury_url == NULL)
    {
        entry->metadata_failed = 1;
        return;
    }

    spotifymgr_playlist_track_meta_lookup* lookup = calloc(1, sizeof(*lookup));
    if (lookup == NULL)
    {
        free(mercury_url);
        entry->metadata_failed = 1;
        return;
    }

    lookup->index = index;
    lookup->track_uri = spotifymgr_copy_string(entry->uri);
    if (lookup->track_uri == NULL)
    {
        free(mercury_url);
        free(lookup);
        entry->metadata_failed = 1;
        return;
    }

    entry->metadata_pending = 1;
    if (mercury_get_request(mercury, mercury_url, spotifymgr_playlist_track_meta_request_handler, lookup) < 0)
    {
        entry->metadata_pending = 0;
        entry->metadata_failed = 1;
        free(lookup->track_uri);
        free(lookup);
        log_warn("[PLAYLIST META] F46 failed to enqueue metadata request for %s.\n", entry->uri);
    }
    else
    {
        log_info("[PLAYLIST META] F46 requested metadata for playlist track index=%zu uri=%s.\n", index, entry->uri);
    }

    free(mercury_url);
}


void spotifymgr_ui_playlist_hint_visible(size_t first_index, size_t visible_count)
{
    if (visible_count == 0 || first_index >= spotify_playlist_rootlist_count)
        return;

    spotify_playlist_preflight_hint_first = first_index;
    spotify_playlist_preflight_hint_count = visible_count;
    spotify_playlist_preflight_hint_active = 1;
}

void spotifymgr_ui_playlist_track_hint_visible(size_t first_index, size_t visible_count)
{
    if (visible_count == 0 || first_index >= spotify_playlist_track_count)
        return;

    /* F47: keep playlist drawer responsive by only hydrating the visible
     * rows, plus a tiny look-ahead. F46 requested metadata for every track
     * in the opened playlist at once, which could queue dozens of Mercury
     * requests and make the drawer feel frozen. */
    size_t end = first_index + visible_count + 3;
    if (end > spotify_playlist_track_count)
        end = spotify_playlist_track_count;
    if (end > SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
        end = SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX;

    for (size_t i = first_index; i < end; ++i)
        spotifymgr_playlist_track_meta_ensure(i);
}


// Helper function to find the best cover image for a track. It looks for the first image with size LARGE, and if none are found, it returns the first available image. If no images are available, it returns NULL.
static Image* spotifymgr_find_best_cover_image(Track* track)
{
    if (
        track == NULL ||
        track->album == NULL ||
        track->album->cover_group == NULL ||
        track->album->cover_group->n_image == 0
    )
    {
        return NULL;
    }

    ImageGroup* covers = track->album->cover_group;
    Image* fallback = NULL;

    for (size_t i = 0; i < covers->n_image; i++)
    {
        Image* image = covers->image[i];

        if (
            image == NULL ||
            !image->has_file_id ||
            image->file_id.data == NULL ||
            image->file_id.len != SPOTIFY_FILE_ID_RAW_LENGTH
        )
        {
            continue;
        }

        if (fallback == NULL)
            fallback = image;

        if (image->has_size && image->size == IMAGE__SIZE__LARGE)
            return image;
    }

    return fallback;
}

// Downloads the album cover for a track and stores it in the now playing info. The track's album cover images are checked for the best available image, and if found, it is downloaded using libcurl. The downloaded image data is stored in the now playing info, and the cover_available flag is set to true. If any step fails (no images, download error, etc.), the cover_available flag is set to false and any allocated buffer is freed.
static void spotifymgr_download_cover_from_track(Track* track)
{
    now_playing.cover_available = false;
    now_playing.cover_data = NULL;
    now_playing.cover_size = 0;

    Image* image = spotifymgr_find_best_cover_image(track);
    if (image == NULL)
    {
        log_warn("[COVER] No album cover image found in metadata.\n");
        now_playing.cover_revision++;
        return;
    }

    // Extract the file ID from the image's protobuf field and convert it to a Spotify file ID struct
    spotify_file_id image_id = spotify_file_id_from_raw(image->file_id.data);

    // Convert the image ID to base16 for constructing the URL
    char image_id_b16[SPOTIFY_FILE_ID_B16_LENGTH + 1];
    spotify_file_id_to_b16(image_id_b16, image_id);

    // Construct the URL for the cover image using Spotify's CDN URL format
    char url[256];
    snprintf(
        url,
        sizeof(url),
        "https://i.scdn.co/image/%s",
        image_id_b16
    );

    log_info("[COVER] Downloading album cover: %s\n", url);

    // Initialize a libcurl easy session for downloading the image
    CURL* curl = curl_easy_init();
    if (curl == NULL)
    {
        log_error("[COVER] curl_easy_init failed.\n");
        now_playing.cover_revision++;
        return;
    }

    // Set up a memory buffer to receive the downloaded image data
    spotifymgr_memory_buffer buffer = {
        .data = NULL,
        .size = 0
    };

    // Configure libcurl options for the download
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, spotifymgr_cover_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "90spot/" _90SPOT_VERSION);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);

    // Perform the download synchronously. The write callback will be called as data is received, and the buffer will be filled with the image data.
    CURLcode result = curl_easy_perform(curl);

    //  Check the result of the download and the HTTP response code to determine if the download was successful. If successful, store the image data in the now playing info; otherwise, log an error and clean up.
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    curl_easy_cleanup(curl);

    // Check for errors and valid response
    if (result != CURLE_OK)
    {
        log_error("[COVER] Download failed: %s\n", curl_easy_strerror(result));
        free(buffer.data);
        now_playing.cover_revision++;
        return;
    }

    // Check for valid HTTP response code (2xx)
    if (response_code < 200 || response_code >= 300)
    {
        log_error("[COVER] HTTP status %ld while downloading album cover.\n", response_code);
        free(buffer.data);
        now_playing.cover_revision++;
        return;
    }

    // Check that we received data
    if (buffer.data == NULL || buffer.size == 0)
    {
        log_error("[COVER] Download returned an empty image.\n");
        free(buffer.data);
        now_playing.cover_revision++;
        return;
    }

    now_playing.cover_data = buffer.data;
    now_playing.cover_size = buffer.size;
    now_playing.cover_available = true;
    now_playing.cover_revision++;

    log_info("[COVER] Downloaded %zu bytes of album art.\n", buffer.size);
}

#define SPOTIFY_STORED_CREDENTIALS_PATH "/90spot_credentials.json"

#pragma region Init/Destroy
int spotifymgr_init()
{
    log_debug("[PROTOBUF] Version: %s\n", protobuf_c_version());

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
{
    log_error("[CURL] curl_global_init failed.\n");
    return -1;
}

    if (!audioplay_svc_init())
        return -1;
    
    dh_init();
    dh_keys keys = dh_keygen();

    // Resolve a Spotify Access Point
    struct sockaddr_in* ap = apresolve();
    if (ap == NULL)
        return -1;

    // Handshake with AP
    hs_res* handshake = spotify_handshake(ap, keys);
    if (handshake == NULL)
        return -1;

    // Initialize session from handshake data & socket
    session = session_init(handshake);
    if (session == NULL)
        return -1;
    
    return 0;
}

// Destroys the Spotify manager and all related contexts, freeing any allocated resources. After calling this function, the Spotify manager should not be used unless spotifymgr_init is called again to reinitialize it.
void spotifymgr_destroy()
{
    spotifymgr_clear_now_playing();
    spotifymgr_queue_meta_clear_all();
    spotifymgr_playlist_content_clear();

    if (audioplay != NULL)
        audioplay_destroy(audioplay);
    
    if (audiofetch != NULL)
        audiofetch_destroy(audiofetch);

    if (fetch != NULL)
        fetch_destroy(fetch);

    if (channelmgr != NULL)
        channelmgr_destroy(channelmgr);
    
    if (audiokey != NULL)
        audiokey_destroy(audiokey);

    if (mercury != NULL)
        mercury_destroy(mercury);

    if (session != NULL)
        session_destroy(session);

    if (spotify_dealer != NULL)
    {
        dealer_ws_destroy(spotify_dealer);
        spotify_dealer = NULL;
    }

    if (spotify_connect_state != NULL)
    {
        connect_state_destroy(spotify_connect_state);
        spotify_connect_state = NULL;
    }

    free(spotify_connect_bearer_token);
    free(spotify_connect_client_token);
    free(spotify_connect_connection_id);
    spotify_connect_bearer_token = NULL;
    spotify_connect_client_token = NULL;
    spotify_connect_connection_id = NULL;

    free(spotify_audio_current_track_uri);
    free(spotify_audio_pending_track_uri);
    spotify_audio_current_track_uri = NULL;
    spotify_audio_pending_track_uri = NULL;
    spotify_audio_request_generation = 0;

    spotify_pending_volume_state_update = 0;
    spotify_pending_volume_state_due_tick = 0;
    spotify_pending_volume_state_message_id = 0;

    spotify_pending_ui_command = SPOTIFYMGR_UI_CMD_NONE;
    spotify_pending_ui_message_id = 0;
    spotify_pending_ui_queue_index = 0;

    audioplay_svc_cleanup();
    curl_global_cleanup();
}
#pragma endregion Init/Destroy

static uint32_t spotifymgr_make_local_message_id()
{
    uint32_t message_id = (uint32_t)armGetSystemTick();
    if (message_id == 0)
        message_id = 1;
    return message_id;
}

static const char* spotifymgr_ui_command_name(spotifymgr_ui_command command)
{
    switch (command)
    {
        case SPOTIFYMGR_UI_CMD_PLAY_PAUSE:
            return "play_pause";
        case SPOTIFYMGR_UI_CMD_PREV:
            return "prev";
        case SPOTIFYMGR_UI_CMD_NEXT:
            return "next";
        case SPOTIFYMGR_UI_CMD_SHUFFLE:
            return "shuffle";
        case SPOTIFYMGR_UI_CMD_REPEAT:
            return "repeat";
        case SPOTIFYMGR_UI_CMD_QUEUE_SELECT:
            return "queue_select";
        default:
            return "none";
    }
}

static int spotifymgr_queue_ui_transport_command(spotifymgr_ui_command command)
{
    if (command == SPOTIFYMGR_UI_CMD_NONE)
        return -1;

    if (spotify_pending_ui_command != SPOTIFYMGR_UI_CMD_NONE)
    {
        log_warn(
            "[UI] F35 ignoring %s button press because %s command is still pending.\n",
            spotifymgr_ui_command_name(command),
            spotifymgr_ui_command_name(spotify_pending_ui_command)
        );
        return 0;
    }

    spotify_pending_ui_command = command;
    spotify_pending_ui_message_id = spotifymgr_make_local_message_id();

    log_info(
        "[UI] F35 queued local %s command. message_id=%u\n",
        spotifymgr_ui_command_name(command),
        spotify_pending_ui_message_id
    );

    return 0;
}

int spotifymgr_ui_transport_play_pause()
{
    return spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_PLAY_PAUSE);
}

int spotifymgr_ui_transport_prev()
{
    return spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_PREV);
}

int spotifymgr_ui_transport_next()
{
    return spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_NEXT);
}

int spotifymgr_ui_transport_shuffle()
{
    return spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_SHUFFLE);
}

int spotifymgr_ui_transport_repeat()
{
    return spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_REPEAT);
}

int spotifymgr_ui_queue_select(size_t preview_index)
{
    if (spotifymgr_queue_ui_transport_command(SPOTIFYMGR_UI_CMD_QUEUE_SELECT) != 0)
        return -1;

    spotify_pending_ui_queue_index = preview_index;
    return 0;
}

int spotifymgr_ui_playlist_select(size_t playlist_index)
{
    if (playlist_index >= spotify_playlist_rootlist_count)
    {
        log_warn(
            "[UI] F44 playlist selection ignored: index=%zu count=%zu\n",
            playlist_index,
            spotify_playlist_rootlist_count
        );
        return 1;
    }

    const spotifymgr_playlist_rootlist_entry* entry = &spotify_playlist_rootlist[playlist_index];
    log_info(
        "[UI] F44 playlist selected. index=%zu uri=%s id=%s name=%s. Fetching contents.\n",
        playlist_index,
        entry->uri[0] != '\0' ? entry->uri : "<missing>",
        entry->id[0] != '\0' ? entry->id : "<missing>",
        entry->name[0] != '\0' ? entry->name : "<pending>"
    );

    if (spotifymgr_fetch_playlist_contents(entry) != 0)
        log_warn("[UI] F44 selected playlist contents could not be loaded.\n");

    return 1;
}

int spotifymgr_ui_playlist_back()
{
    if (!spotify_playlist_content_available && !spotify_playlist_content_loading && !spotify_playlist_content_error)
        return 1;

    log_info("[UI] F48a playlist drawer back to playlist list / cleared playlist detail state.\n");
    spotifymgr_playlist_content_clear();
    return 1;
}

int spotifymgr_ui_playlist_track_select(size_t track_index)
{
    if (track_index >= spotify_playlist_track_count || !spotify_playlist_tracks[track_index].available)
    {
        log_warn(
            "[UI] F44 playlist track selection ignored: index=%zu count=%zu\n",
            track_index,
            spotify_playlist_track_count
        );
        return 1;
    }

    if (spotify_connect_state == NULL)
    {
        log_warn("[UI] F44 cannot play playlist track yet: Connect State is not ready.\n");
        return 1;
    }

    const spotifymgr_playlist_track_entry* entry = &spotify_playlist_tracks[track_index];
    uint32_t message_id = (uint32_t)(armGetSystemTick() & 0x7fffffffU);

    log_info(
        "[UI] F44 playlist track selected. index=%zu uri=%s title=\"%s\" artist=\"%s\"\n",
        track_index,
        entry->uri,
        entry->title,
        entry->artist
    );

    const char* playlist_track_uris[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX];
    size_t n_playlist_track_uris = 0;

    for (size_t i = 0; i < spotify_playlist_track_count; ++i)
    {
        if (spotify_playlist_tracks[i].available && spotify_playlist_tracks[i].uri[0] != '\0')
            playlist_track_uris[n_playlist_track_uris++] = spotify_playlist_tracks[i].uri;
    }

    if (track_index >= n_playlist_track_uris)
    {
        log_warn(
            "[UI] F45 playlist track selection ignored after URI compaction: index=%zu uri_count=%zu\n",
            track_index,
            n_playlist_track_uris
        );
        return 1;
    }

    if (connect_state_put_local_playlist_track(
            spotify_connect_state,
            session != NULL ? session->country : NULL,
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            SPOTIFYMGR_LOCAL_DEVICE_ID,
            message_id,
            spotify_playlist_content_uri[0] != '\0' ? spotify_playlist_content_uri : "spotify:playlist:unknown",
            playlist_track_uris,
            n_playlist_track_uris,
            track_index,
            session != NULL ? session->time_delta : 0
        ) != 0)
    {
        log_warn("[UI] F45 failed to publish playlist track selection. uri=%s\n", entry->uri);
        return 1;
    }

    spotifymgr_request_connect_duration_for_current_track();
    spotifymgr_play_track_uri(entry->uri, "F45 playlist drawer track select");
    return 1;
}

static int spotifymgr_handle_ui_transport_command()
{
    if (spotify_pending_ui_command == SPOTIFYMGR_UI_CMD_NONE)
        return 0;

    spotifymgr_ui_command command = spotify_pending_ui_command;
    uint32_t message_id = spotify_pending_ui_message_id;

    if (
        spotify_connect_state == NULL ||
        spotify_connect_bearer_token == NULL ||
        spotify_connect_client_token == NULL ||
        spotify_connect_connection_id == NULL
    )
    {
        log_warn(
            "[UI] F35 cannot apply local %s command yet: Connect State is not ready.\n",
            spotifymgr_ui_command_name(command)
        );
        spotify_pending_ui_command = SPOTIFYMGR_UI_CMD_NONE;
        spotify_pending_ui_message_id = 0;
        return 0;
    }

    int result = -1;

    if (command == SPOTIFYMGR_UI_CMD_PLAY_PAUSE)
    {
        int currently_playing = connect_state_get_cached_is_playing(spotify_connect_state);

        if (currently_playing)
        {
            log_info(
                "[UI] F35 applying local pause command. message_id=%u\n",
                message_id
            );

            result = connect_state_put_remote_pause(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                SPOTIFYMGR_LOCAL_DEVICE_ID,
                message_id,
                session != NULL ? session->time_delta : 0
            );

            if (result == 0 && audioplay != NULL)
                audioplay_pause(audioplay);
        }
        else
        {
            log_info(
                "[UI] F35 applying local resume command. message_id=%u\n",
                message_id
            );

            result = connect_state_put_remote_resume(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                SPOTIFYMGR_LOCAL_DEVICE_ID,
                message_id,
                session != NULL ? session->time_delta : 0
            );

            if (result == 0)
            {
                if (audioplay != NULL)
                    audioplay_resume(audioplay);

                const char* resume_track_uri =
                    connect_state_get_cached_current_track_uri(spotify_connect_state);
                if (resume_track_uri != NULL && resume_track_uri[0] != '\0')
                {
                    if (spotifymgr_play_track_uri(resume_track_uri, "F35 UI resume") != 0)
                    {
                        log_warn(
                            "[AUDIOPLAY] F35 could not queue UI-resumed track %s.\n",
                            resume_track_uri
                        );
                    }
                }
            }
        }
    }
    else if (command == SPOTIFYMGR_UI_CMD_PREV || command == SPOTIFYMGR_UI_CMD_NEXT)
    {
        int direction = command == SPOTIFYMGR_UI_CMD_NEXT ? 1 : -1;
        int skip_prev_allow_seeking = direction < 0 ? 1 : 0;

        log_info(
            "[UI] F35 applying local %s command. message_id=%u allow_seeking=%d\n",
            direction > 0 ? "skip_next" : "skip_prev",
            message_id,
            skip_prev_allow_seeking
        );

        result = connect_state_put_remote_skip(
            spotify_connect_state,
            "IL",
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            SPOTIFYMGR_LOCAL_DEVICE_ID,
            message_id,
            direction,
            skip_prev_allow_seeking,
            session != NULL ? session->time_delta : 0
        );

        if (result == 0)
        {
            if (audioplay != NULL)
                audioplay_resume(audioplay);

            int ui_prev_restarted_current = 0;
            if (direction < 0 && skip_prev_allow_seeking)
            {
                int64_t restart_position_ms =
                    connect_state_get_cached_playback_position_ms(
                        spotify_connect_state,
                        session != NULL ? session->time_delta : 0
                    );
                const char* active_track_after_prev =
                    connect_state_get_cached_current_track_uri(spotify_connect_state);

                /* F36: F32 may implement button-style Previous as "restart current"
                 * rather than changing tracks. In that case Connect State is already
                 * at position 0, but the local audio engine must be forced to restart
                 * the same URI instead of treating it as "already playing". */
                if (
                    restart_position_ms <= 1500 &&
                    active_track_after_prev != NULL &&
                    spotify_audio_current_track_uri != NULL &&
                    strcmp(active_track_after_prev, spotify_audio_current_track_uri) == 0
                )
                {
                    ui_prev_restarted_current = 1;
                    log_info(
                        "[AUDIOPLAY] F36 UI prev restarted current track in Connect State; forcing local audio restart. track=%s\n",
                        active_track_after_prev
                    );
                }
            }

            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F35 could not request UI-skip track duration metadata; continuing audio start.\n"
                );
            }

            const char* skipped_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            if (skipped_track_uri != NULL && skipped_track_uri[0] != '\0')
            {
                const char* skip_reason =
                    direction > 0
                        ? "F35 UI skip_next"
                        : (ui_prev_restarted_current
                            ? "F36 UI skip_prev restart"
                            : "F35 UI skip_prev");

                if (spotifymgr_play_track_uri(skipped_track_uri, skip_reason) != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F35 could not queue UI-skipped audio track %s.\n",
                        skipped_track_uri
                    );
                }
            }
            else
            {
                log_warn(
                    "[AUDIOPLAY] F35 UI skip audio start skipped: no cached current track URI.\n"
                );
            }
        }
    }
    else if (command == SPOTIFYMGR_UI_CMD_SHUFFLE)
    {
        int new_shuffle =
            connect_state_get_cached_shuffling_context(spotify_connect_state) ? 0 : 1;

        log_info(
            "[UI] F36 applying local shuffle toggle. message_id=%u shuffle=%d\n",
            message_id,
            new_shuffle
        );

        result = connect_state_put_remote_player_options(
            spotify_connect_state,
            "IL",
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            SPOTIFYMGR_LOCAL_DEVICE_ID,
            message_id,
            1,
            new_shuffle,
            0,
            0,
            0,
            0,
            session != NULL ? session->time_delta : 0
        );
    }
    else if (command == SPOTIFYMGR_UI_CMD_REPEAT)
    {
        int repeat_context = connect_state_get_cached_repeating_context(spotify_connect_state);
        int repeat_track = connect_state_get_cached_repeating_track(spotify_connect_state);
        int new_repeat_context = 0;
        int new_repeat_track = 0;

        if (!repeat_context && !repeat_track)
        {
            new_repeat_context = 1;
            new_repeat_track = 0;
        }
        else if (repeat_context && !repeat_track)
        {
            new_repeat_context = 0;
            new_repeat_track = 1;
        }
        else
        {
            new_repeat_context = 0;
            new_repeat_track = 0;
        }

        log_info(
            "[UI] F36 applying local repeat toggle. message_id=%u repeat_context=%d repeat_track=%d\n",
            message_id,
            new_repeat_context,
            new_repeat_track
        );

        result = connect_state_put_remote_player_options(
            spotify_connect_state,
            "IL",
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            SPOTIFYMGR_LOCAL_DEVICE_ID,
            message_id,
            0,
            0,
            1,
            new_repeat_context,
            1,
            new_repeat_track,
            session != NULL ? session->time_delta : 0
        );
    }
    else if (command == SPOTIFYMGR_UI_CMD_QUEUE_SELECT)
    {
        const size_t selected_index = spotify_pending_ui_queue_index;
        const char* selected_track_uri = NULL;

        log_info(
            "[UI] F38 applying queue drawer selection. message_id=%u preview_index=%zu\n",
            message_id,
            selected_index
        );

        result = connect_state_put_queue_preview_selection(
            spotify_connect_state,
            "IL",
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            SPOTIFYMGR_LOCAL_DEVICE_ID,
            message_id,
            selected_index,
            session != NULL ? session->time_delta : 0,
            &selected_track_uri
        );

        if (result == 0)
        {
            if (audioplay != NULL)
                audioplay_resume(audioplay);

            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F38 could not request queue-selected track duration metadata; continuing audio start.\n"
                );
            }

            if (selected_track_uri != NULL && selected_track_uri[0] != '\0')
            {
                if (spotifymgr_play_track_uri(selected_track_uri, "F38 queue drawer selection") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F38 could not queue selected audio track %s.\n",
                        selected_track_uri
                    );
                }
            }
            else
            {
                log_warn("[AUDIOPLAY] F38 queue selection had no selected track URI.\n");
            }
        }
    }

    if (result != 0)
    {
        log_warn(
            "[UI] F35 local %s command failed; clearing pending command.\n",
            spotifymgr_ui_command_name(command)
        );
    }

    spotify_pending_ui_command = SPOTIFYMGR_UI_CMD_NONE;
    spotify_pending_ui_message_id = 0;
    spotify_pending_ui_queue_index = 0;
    return 0;
}

void spotifymgr_request_background_pause()
{
    if (!spotify_pending_background_pause)
    {
        log_info("[APPLET] F27 queued HOME/background pause request.\n");
    }

    spotify_pending_background_pause = 1;

    /* Pause local audio immediately. The Connect State PUT may need one main-loop
     * turn, but the Switch speaker should stop as soon as HOME/background is seen. */
    if (audioplay != NULL)
        audioplay_pause(audioplay);
}

static int spotifymgr_handle_background_pause_request(void)
{
    if (!spotify_pending_background_pause)
        return 0;

    if (spotify_background_pause_in_progress)
        return 0;

    if (audioplay != NULL)
        audioplay_pause(audioplay);

    if (
        spotify_connect_state == NULL ||
        spotify_connect_bearer_token == NULL ||
        spotify_connect_client_token == NULL ||
        spotify_connect_connection_id == NULL
    )
    {
        log_warn(
            "[APPLET] F27 background pause requested before Connect State was ready; local audio paused only.\n"
        );
        spotify_pending_background_pause = 0;
        return 0;
    }

    uint32_t message_id = (uint32_t)armGetSystemTick();
    if (message_id == 0)
        message_id = 1;

    log_info(
        "[APPLET] F27 publishing local HOME/background pause. message_id=%u\n",
        message_id
    );

    spotify_background_pause_in_progress = 1;
    int res = connect_state_put_remote_pause(
        spotify_connect_state,
        "IL",
        spotify_connect_bearer_token,
        spotify_connect_client_token,
        spotify_connect_connection_id,
        SPOTIFYMGR_LOCAL_DEVICE_ID,
        message_id,
        session != NULL ? session->time_delta : 0
    );
    spotify_background_pause_in_progress = 0;

    spotify_pending_background_pause = 0;

    if (res != 0)
    {
        log_warn(
            "[APPLET] F27 failed to publish HOME/background pause; local audio remains paused.\n"
        );
        return 0;
    }

    log_info("[APPLET] F27 HOME/background pause published successfully.\n");
    return 0;
}

int spotifymgr_update()
{
    if (session_update(session) < 0)
        return -1;

    if (audioplay != NULL && audioplay_update(audioplay) < 0)
        return -1;

    if (
        audioplay != NULL &&
        audioplay_consume_seek_ready_event(audioplay) &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL
    )
    {
        if (
            connect_state_put_local_seek_ready(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                session != NULL ? session->time_delta : 0
            ) != 0
        )
        {
            log_warn("[CONNECT STATE] F29 failed to publish local seek-ready state; continuing playback.\n");
        }
    }

    if (
        audioplay != NULL &&
        audioplay_consume_finished_track_event(audioplay) &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL
    )
    {
        int64_t finish_position_ms = connect_state_get_cached_playback_position_ms(
            spotify_connect_state,
            session != NULL ? session->time_delta : 0
        );
        int64_t finish_duration_ms =
            connect_state_get_cached_current_track_duration_ms(spotify_connect_state);

        if (
            finish_duration_ms > 0 &&
            finish_position_ms + 5000 < finish_duration_ms
        )
        {
            const char* current_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            log_warn(
                "[AUDIOPLAY] F28 ignored premature local finish before track duration: position_ms=%lld duration_ms=%lld track=%s. Restarting current track instead of auto-advance.\n",
                (long long)finish_position_ms,
                (long long)finish_duration_ms,
                current_track_uri != NULL ? current_track_uri : "<missing>"
            );

            if (
                current_track_uri != NULL &&
                connect_state_get_cached_is_playing(spotify_connect_state)
            )
            {
                if (spotifymgr_play_track_uri(current_track_uri, "F28 seek premature finish recovery") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F28 could not restart current track after premature finish: %s\n",
                        current_track_uri
                    );
                }
            }

            goto after_f25_auto_advance;
        }

        const char* auto_next_track_uri = NULL;

        log_info("[AUDIOPLAY] F25 local track finished; requesting queue/context auto-advance.\n");

        int auto_advance_result = connect_state_put_auto_advance_next(
            spotify_connect_state,
            "IL",
            spotify_connect_bearer_token,
            spotify_connect_client_token,
            spotify_connect_connection_id,
            session != NULL ? session->time_delta : 0,
            &auto_next_track_uri
        );

        if (auto_advance_result < 0)
        {
            log_warn(
                "[CONNECT STATE] F25 auto-advance failed; leaving playback stopped until the controller sends another command.\n"
            );
        }
        else if (auto_advance_result > 0 && auto_next_track_uri != NULL)
        {
            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F25 could not request auto-next track duration metadata; audio start will still continue.\n"
                );
            }

            if (spotifymgr_play_track_uri(auto_next_track_uri, "F25 auto-advance") != 0)
            {
                log_warn(
                    "[AUDIOPLAY] F25 could not queue auto-advanced audio track %s.\n",
                    auto_next_track_uri
                );
            }
        }
        else
        {
            log_info("[CONNECT STATE] F25 auto-advance found no next track; playback is now paused/stopped at context end.\n");
        }
    }

after_f25_auto_advance:

    if (spotify_dealer != NULL && dealer_ws_update(spotify_dealer) < 0)
    {
        log_error("[DEALER WS] Runtime Dealer update failed.\n");
        return -1;
    }

    if (spotifymgr_handle_background_pause_request() != 0)
        return -1;

    if (spotifymgr_handle_ui_transport_command() != 0)
        return -1;

    spotifymgr_playlist_preflight_pump();

    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_transfer(spotify_dealer)
    )
    {
        uint32_t transfer_message_id =
            dealer_ws_get_pending_transfer_message_id(spotify_dealer);
        const char* transfer_sender =
            dealer_ws_get_pending_transfer_sent_by_device_id(spotify_dealer);
        const uint8_t* transfer_data =
            dealer_ws_get_pending_transfer_data(spotify_dealer);
        size_t transfer_data_len =
            dealer_ws_get_pending_transfer_data_len(spotify_dealer);

        log_info(
            "[CONNECT STATE] Handling deferred Dealer transfer. message_id=%u\n",
            transfer_message_id
        );

        if (
            transfer_sender != NULL &&
            connect_state_put_transfer_activation(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                transfer_sender,
                transfer_message_id,
                session != NULL ? session->time_delta : 0,
                transfer_data,
                transfer_data_len
            ) == 0
        )
        {
            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F5 could not start transferred-track duration metadata lookup; continuing transfer ACK flow.\n"
                );
            }

            const char* transfer_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            int transfer_is_playing =
                connect_state_get_cached_is_playing(spotify_connect_state);
            if (transfer_track_uri != NULL && transfer_is_playing)
            {
                if (spotifymgr_play_track_uri(transfer_track_uri, "F18 transfer") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F18 could not queue transferred audio track %s; Connect ACK flow continues.\n",
                        transfer_track_uri
                    );
                }
            }
            else if (transfer_track_uri != NULL)
            {
                log_info(
                    "[AUDIOPLAY] F28 transfer is paused in Connect State; not starting local audio for %s.\n",
                    transfer_track_uri
                );
                if (audioplay != NULL)
                    audioplay_pause(audioplay);
            }
            else
            {
                log_warn(
                    "[AUDIOPLAY] F18 transfer audio start skipped: no cached current track URI.\n"
                );
            }

            if (dealer_ws_complete_pending_transfer_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred transfer after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] Transfer-activation PUT failed; leaving the Dealer transfer unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_transfer(spotify_dealer);
        }
    }

    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_resume(spotify_dealer)
    )
    {
        uint32_t resume_message_id =
            dealer_ws_get_pending_resume_message_id(spotify_dealer);
        const char* resume_sender =
            dealer_ws_get_pending_resume_sent_by_device_id(spotify_dealer);

        log_info(
            "[CONNECT STATE] Handling deferred Dealer resume. message_id=%u\n",
            resume_message_id
        );

        if (
            resume_sender != NULL &&
            connect_state_put_remote_resume(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                resume_sender,
                resume_message_id,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (audioplay != NULL)
                audioplay_resume(audioplay);

            const char* resume_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            if (resume_track_uri != NULL)
            {
                if (spotifymgr_play_track_uri(resume_track_uri, "F28 resume local audio sync") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F28 could not queue resumed Connect track %s.\n",
                        resume_track_uri
                    );
                }
            }

            if (dealer_ws_complete_pending_resume_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred resume after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] Remote-resume PUT failed; leaving the Dealer resume unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_resume(spotify_dealer);
        }
    }

    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_pause(spotify_dealer)
    )
    {
        uint32_t pause_message_id =
            dealer_ws_get_pending_pause_message_id(spotify_dealer);
        const char* pause_sender =
            dealer_ws_get_pending_pause_sent_by_device_id(spotify_dealer);

        log_info(
            "[CONNECT STATE] Handling deferred Dealer pause. message_id=%u\n",
            pause_message_id
        );

        if (
            pause_sender != NULL &&
            connect_state_put_remote_pause(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                pause_sender,
                pause_message_id,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (audioplay != NULL)
                audioplay_pause(audioplay);

            if (dealer_ws_complete_pending_pause_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred pause after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] Remote-pause PUT failed; leaving the Dealer pause unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_pause(spotify_dealer);
        }
    }


    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_seek(spotify_dealer)
    )
    {
        uint32_t seek_message_id =
            dealer_ws_get_pending_seek_message_id(spotify_dealer);
        const char* seek_sender =
            dealer_ws_get_pending_seek_sent_by_device_id(spotify_dealer);
        int64_t seek_position_ms =
            dealer_ws_get_pending_seek_position_ms(spotify_dealer);

        log_info(
            "[CONNECT STATE] F14 handling deferred Dealer seek. message_id=%u position_ms=%lld\n",
            seek_message_id,
            (long long)seek_position_ms
        );

        if (
            seek_sender != NULL &&
            connect_state_put_remote_seek(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                seek_sender,
                seek_message_id,
                seek_position_ms,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            const char* seek_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            if (seek_track_uri != NULL && seek_track_uri[0] != '\0')
            {
                if (spotifymgr_play_track_uri(seek_track_uri, "F20 remote seek/rebuffer") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F20 could not restart local audio for seeked track %s; continuing ACK flow.\n",
                        seek_track_uri
                    );
                }
            }
            else
            {
                log_warn(
                    "[AUDIOPLAY] F20 remote seek has no cached current track URI for local rebuffer.\n"
                );
            }

            if (dealer_ws_complete_pending_seek_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred seek after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F14 remote-seek PUT failed; leaving the Dealer seek unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_seek(spotify_dealer);
        }
    }

    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_player_options(spotify_dealer)
    )
    {
        uint32_t options_message_id =
            dealer_ws_get_pending_player_options_message_id(spotify_dealer);
        const char* options_sender =
            dealer_ws_get_pending_player_options_sent_by_device_id(spotify_dealer);

        log_info(
            "[CONNECT STATE] F14 handling deferred Dealer player-options. message_id=%u\n",
            options_message_id
        );

        if (
            options_sender != NULL &&
            connect_state_put_remote_player_options(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                options_sender,
                options_message_id,
                dealer_ws_get_pending_player_options_has_shuffle(spotify_dealer),
                dealer_ws_get_pending_player_options_shuffle(spotify_dealer),
                dealer_ws_get_pending_player_options_has_repeat_context(spotify_dealer),
                dealer_ws_get_pending_player_options_repeat_context(spotify_dealer),
                dealer_ws_get_pending_player_options_has_repeat_track(spotify_dealer),
                dealer_ws_get_pending_player_options_repeat_track(spotify_dealer),
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (dealer_ws_complete_pending_player_options_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred player-options after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F14 remote-player-options PUT failed; leaving the Dealer options unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_player_options(spotify_dealer);
        }
    }



    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_play_track(spotify_dealer)
    )
    {
        uint32_t play_message_id =
            dealer_ws_get_pending_play_track_message_id(spotify_dealer);
        const char* play_sender =
            dealer_ws_get_pending_play_track_sent_by_device_id(spotify_dealer);
        const char* play_track_uri =
            dealer_ws_get_pending_play_track_uri(spotify_dealer);
        int has_track_index =
            dealer_ws_get_pending_play_track_has_index(spotify_dealer);
        int track_index =
            dealer_ws_get_pending_play_track_index(spotify_dealer);

        log_info(
            "[CONNECT STATE] F21 handling deferred Dealer play/skip_to. message_id=%u track_uri=%s has_index=%d index=%d\n",
            play_message_id,
            play_track_uri != NULL ? play_track_uri : "<missing>",
            has_track_index ? 1 : 0,
            track_index
        );

        if (
            play_sender != NULL &&
            play_track_uri != NULL &&
            connect_state_put_remote_play_track(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                play_sender,
                play_message_id,
                play_track_uri,
                has_track_index,
                track_index,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (audioplay != NULL)
                audioplay_resume(audioplay);

            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F21 could not start play/skip_to duration metadata lookup; continuing ACK flow.\n"
                );
            }

            const char* selected_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            if (selected_track_uri != NULL)
            {
                if (spotifymgr_play_track_uri(selected_track_uri, "F21 play skip_to") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F21 could not queue selected audio track %s; Connect ACK flow continues.\n",
                        selected_track_uri
                    );
                }
            }
            else
            {
                log_warn(
                    "[AUDIOPLAY] F21 play/skip_to audio start skipped: no cached current track URI.\n"
                );
            }

            if (dealer_ws_complete_pending_play_track_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred play/skip_to after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F21 remote play/skip_to PUT failed; leaving the Dealer play unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_play_track(spotify_dealer);
        }
    }

    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_skip(spotify_dealer)
    )
    {
        uint32_t skip_message_id =
            dealer_ws_get_pending_skip_message_id(spotify_dealer);
        const char* skip_sender =
            dealer_ws_get_pending_skip_sent_by_device_id(spotify_dealer);
        int skip_direction =
            dealer_ws_get_pending_skip_direction(spotify_dealer);
        int skip_prev_allow_seeking =
            dealer_ws_get_pending_skip_allow_seeking(spotify_dealer);

        log_info(
            "[CONNECT STATE] F15 handling deferred Dealer %s. message_id=%u\n",
            skip_direction > 0 ? "skip_next" : "skip_prev",
            skip_message_id
        );

        if (
            skip_sender != NULL &&
            connect_state_put_remote_skip(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                skip_sender,
                skip_message_id,
                skip_direction,
                skip_prev_allow_seeking,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (spotifymgr_request_connect_duration_for_current_track() != 0)
            {
                log_warn(
                    "[CONNECT STATE] F15 could not start skipped-track duration metadata lookup; continuing skip ACK flow.\n"
                );
            }

            const char* skipped_track_uri =
                connect_state_get_cached_current_track_uri(spotify_connect_state);
            if (skipped_track_uri != NULL)
            {
                if (spotifymgr_play_track_uri(skipped_track_uri, skip_direction > 0 ? "F18 skip_next" : "F18 skip_prev") != 0)
                {
                    log_warn(
                        "[AUDIOPLAY] F18 could not queue skipped audio track %s; Connect ACK flow continues.\n",
                        skipped_track_uri
                    );
                }
            }
            else
            {
                log_warn(
                    "[AUDIOPLAY] F18 skip audio start skipped: no cached current track URI.\n"
                );
            }

            if (dealer_ws_complete_pending_skip_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred skip after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F15 remote-skip PUT failed; leaving the Dealer skip unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_skip(spotify_dealer);
        }
    }


    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        dealer_ws_has_pending_add_to_queue(spotify_dealer)
    )
    {
        uint32_t queue_message_id =
            dealer_ws_get_pending_add_to_queue_message_id(spotify_dealer);
        const char* queue_sender =
            dealer_ws_get_pending_add_to_queue_sent_by_device_id(spotify_dealer);
        const char* queue_track_uri =
            dealer_ws_get_pending_add_to_queue_track_uri(spotify_dealer);

        log_info(
            "[CONNECT STATE] F16 handling deferred Dealer add_to_queue. message_id=%u track_uri=%s\n",
            queue_message_id,
            queue_track_uri != NULL ? queue_track_uri : "<missing>"
        );

        if (
            queue_sender != NULL &&
            queue_track_uri != NULL &&
            connect_state_put_remote_add_to_queue(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                queue_sender,
                queue_message_id,
                queue_track_uri,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            if (dealer_ws_complete_pending_add_to_queue_success(spotify_dealer) != 0)
            {
                log_error("[DEALER WS] Failed to ACK deferred add_to_queue after Connect State update.\n");
                return -1;
            }
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F16 remote-add-to-queue PUT failed; leaving the Dealer add_to_queue unanswered so Spotify can retry.\n"
            );
            dealer_ws_clear_pending_add_to_queue(spotify_dealer);
        }
    }


    if (
        spotify_dealer != NULL &&
        spotify_connect_state != NULL &&
        dealer_ws_has_pending_volume(spotify_dealer)
    )
    {
        int32_t volume_value =
            dealer_ws_get_pending_volume_value(spotify_dealer);
        uint32_t volume_message_id =
            dealer_ws_get_pending_volume_message_id(spotify_dealer);

        int volume_result =
            connect_state_apply_remote_volume(
                spotify_connect_state,
                volume_value,
                volume_message_id
            );

        if (volume_result >= 0 && audioplay != NULL)
        {
            if (audioplay_set_spotify_volume(audioplay, volume_value) != 0)
            {
                log_warn(
                    "[AUDIOPLAY] F24 failed to apply remote volume locally. volume=%d message_id=%u\n",
                    volume_value,
                    volume_message_id
                );
            }
        }

        dealer_ws_clear_pending_volume(spotify_dealer);

        if (volume_result >= 0)
        {
            spotify_pending_volume_state_update = 1;
            spotify_pending_volume_state_due_tick =
                armGetSystemTick() +
                armNsToTicks(SPOTIFYMGR_VOLUME_UPDATE_DELAY_NS);
            spotify_pending_volume_state_message_id = volume_message_id;

            log_info(
                "[CONNECT STATE] F11 scheduled delayed VOLUME_CHANGED publish. volume=%d message_id=%u\n",
                volume_value,
                volume_message_id
            );
        }
    }

    if (
        spotify_pending_volume_state_update &&
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL &&
        armGetSystemTick() >= spotify_pending_volume_state_due_tick
    )
    {
        log_info(
            "[CONNECT STATE] F11 publishing delayed VOLUME_CHANGED update. message_id=%u\n",
            spotify_pending_volume_state_message_id
        );

        if (
            connect_state_put_volume_changed(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                session != NULL ? session->time_delta : 0
            ) == 0
        )
        {
            spotify_pending_volume_state_update = 0;
            spotify_pending_volume_state_due_tick = 0;
            spotify_pending_volume_state_message_id = 0;
        }
        else
        {
            log_warn(
                "[CONNECT STATE] F11 VOLUME_CHANGED PUT failed; will retry on next update tick.\n"
            );
        }
    }

    if (
        spotify_connect_state != NULL &&
        spotify_connect_bearer_token != NULL &&
        spotify_connect_client_token != NULL &&
        spotify_connect_connection_id != NULL
    )
    {
        if (audioplay != NULL && audioplay_is_seek_drain_pending(audioplay))
        {
            log_info("[CONNECT STATE] F29 suppressing runtime progress while local seek drain is pending.\n");
            return 0;
        }

        if (
            connect_state_put_runtime_progress(
                spotify_connect_state,
                "IL",
                spotify_connect_bearer_token,
                spotify_connect_client_token,
                spotify_connect_connection_id,
                session != NULL ? session->time_delta : 0
            ) != 0
        )
        {
            log_warn(
                "[CONNECT STATE] F4 runtime-progress PUT failed; keeping Dealer/session loops alive.\n"
            );
        }
    }

    return 0;
}

#pragma region Authentication

int (*authentication_callback)(void*);
void* authentication_callback_state = NULL;

void authentication_handler(session_ctx* session, bool success)
{
    if (!success)
    {
        panic();
    }

    // Initialize Mercury
    if ((mercury = mercury_init(session)) == NULL)
        panic();

    /*
     * F7: subscribe to the live social-connect pushed events that already show
     * up in our logs. Keeping these routed through Mercury's subscription
     * table avoids treating them as "unsubscribed" noise and gives us bounded
     * payload summaries for the next protocol-parity step.
     */
    mercury_listen_to(
        mercury,
        "social-connect/v2/session_update",
        spotifymgr_social_session_update_handler,
        NULL
    );
    mercury_listen_to(
        mercury,
        "social-connect/v2/broadcast_status_update",
        spotifymgr_social_broadcast_status_update_handler,
        NULL
    );
    log_info(
        "[PROTO COVERAGE] F7 registered social-connect Mercury push listeners.\n"
    );
    log_info(
        "[PROTO COVERAGE] F10 Connect auxiliary volume/logout coverage moved to Dealer message decoding.\n"
    );

    // Initialize AudioKey
    if ((audiokey = audiokey_init(session)) == NULL)
        panic();

    // Initialize ChannelMgr
    if ((channelmgr = channelmgr_init(session)) == NULL)
        panic();
    
    // Initialize Fetch
    if ((fetch = fetch_init(channelmgr)) == NULL)
        panic();
    
    // Initialize AudioFetch
    if ((audiofetch = audiofetch_init(fetch, audiokey)) == NULL)
        panic();
    
    // Initialize AudioPlay
    if ((audioplay = audioplay_init(audiofetch)) == NULL)
        panic();
    
    // Call the authentication callback to notify that authentication is complete and the Spotify manager is ready. This allows the caller to proceed with any post-authentication setup or actions, such as starting playback or advertising Connect state.
    if (authentication_callback != NULL && authentication_callback(authentication_callback_state) < 0)
        panic();

    // For testing: build an initial Connect state request and log its size. This is just to verify that the Connect state building code is working and can produce a valid serialized request. The actual sending of the Connect state to Spotify will be implemented later.
    connect_state_ctx* test_connect_state =
    connect_state_init(SPOTIFYMGR_LOCAL_DEVICE_ID, "SwitchSpot nx");

    if (test_connect_state != NULL)
    {
        uint8_t* packed_state = NULL;
        size_t packed_state_len = 0;

        if (
            connect_state_build_initial_put_state(
                test_connect_state,
                &packed_state,
                &packed_state_len
            ) == 0
        )
        {
            log_info(
                "[CONNECT STATE] Initial packed state is ready: %zu bytes\n",
                packed_state_len
            );

            free(packed_state);
        }

        connect_state_destroy(test_connect_state);
    }

    // For testing: fetch a client token and log the result. This is to verify that the client token fetching code is working correctly, which is important for Spotify authentication and API access. The fetched token is not used for anything in this test, but in a real implementation it would be stored and used for authenticated requests to Spotify's APIs.
    clienttoken_ctx* test_clienttoken =
    clienttoken_init(SPOTIFYMGR_LOCAL_DEVICE_ID);

    if (test_clienttoken != NULL)
    {
        if (clienttoken_fetch(test_clienttoken) == 0)
        {
            const char* client_token =
                clienttoken_get_token(test_clienttoken);

            log_info(
                "[CLIENT TOKEN] Test flow succeeded. token_prefix=%.12s...\n",
                client_token != NULL ? client_token : ""
            );

            spotify_stored_credentials credentials;

            if (
                spotify_stored_credentials_load(
                    SPOTIFY_STORED_CREDENTIALS_PATH,
                    &credentials
                ) == 0
            )
            {
                login5_ctx* test_login5 =
                    login5_init(SPOTIFYMGR_LOCAL_DEVICE_ID);

                if (test_login5 != NULL)
                {
                    if (
                        login5_fetch_stored_credential_token(
                            test_login5,
                            client_token,
                            credentials.username,
                            credentials.auth_data,
                            credentials.auth_data_len
                        ) == 0
                    )
                    {
                        const char* bearer =
                            login5_get_access_token(test_login5);

                        log_info(
                            "[LOGIN5] Test flow succeeded. bearer_prefix=%.12s...\n",
                            bearer != NULL ? bearer : ""
                        );

                        log_info("[PLAYLIST] F42 using internal spclient rootlist fetch/cache after Dealer connection.\n");

                        spotify_dealer = dealer_ws_init(bearer);

                        if (spotify_dealer != NULL)
                        {
                            if (dealer_ws_connect(spotify_dealer) == 0)
                            {
                                log_info("[DEALER WS] Dealer handshake test succeeded.\n");

                                if (dealer_ws_wait_for_connection_id(spotify_dealer) == 0)
                                {
                                    const char* connection_id =
                                        dealer_ws_get_connection_id(spotify_dealer);

                                    log_info(
                                        "[DEALER WS] Connection ID capture succeeded. prefix=%.12s...\n",
                                        connection_id != NULL ? connection_id : ""
                                    );

                                    free(spotify_connect_bearer_token);
                                    free(spotify_connect_client_token);
                                    free(spotify_connect_connection_id);
                                    spotify_connect_bearer_token = spotifymgr_copy_string(bearer);
                                    spotify_connect_client_token = spotifymgr_copy_string(client_token);
                                    spotify_connect_connection_id = spotifymgr_copy_string(connection_id);

                                    if (
                                        spotify_connect_bearer_token == NULL ||
                                        spotify_connect_client_token == NULL ||
                                        spotify_connect_connection_id == NULL
                                    )
                                    {
                                        log_error("[CONNECT STATE] Failed to retain token/connection state for transfer handling.\n");
                                    }
                                    else
                                    {
                                        spotifymgr_debug_test_spclient_rootlist(
                                            spotify_connect_bearer_token,
                                            spotify_connect_client_token,
                                            spotify_connect_connection_id,
                                            credentials.username
                                        );
                                    }

                                    spotify_connect_state =
                                        connect_state_init(SPOTIFYMGR_LOCAL_DEVICE_ID, "SwitchSpot nx");

                                    if (spotify_connect_state != NULL)
                                    {
                                        if (
                                            connect_state_put_initial(
                                                spotify_connect_state,
                                                "IL",
                                                bearer,
                                                client_token,
                                                connection_id
                                            ) == 0
                                        )
                                        {
                                            log_info("[CONNECT STATE] Registration PUT succeeded.\n");
                                            log_info("[CONNECT STATE] Dealer connection will remain open for visibility testing.\n");
                                        }
                                        else
                                        {
                                            log_error("[CONNECT STATE] Registration PUT failed.\n");
                                        }
                                    }
                                }
                                else
                                {
                                    log_error("[DEALER WS] Failed to capture Spotify Connection ID.\n");
                                }
                            }
                            else
                            {
                                log_error("[DEALER WS] Dealer handshake test failed.\n");
                            }
                        }
                    }

                    login5_destroy(test_login5);
                }

                spotify_stored_credentials_free(&credentials);
            }
            else
            {
                log_error("[LOGIN5] Failed to reload stored credentials for Login5 test.\n");
            }
        }

        clienttoken_destroy(test_clienttoken);
    }
}

int spotifymgr_authenticate(char* username, char* password, int (*callback)(void*), void* state)
{
    authentication_callback = callback;
    authentication_callback_state = state;
    
    // Authenticate session
    if (session_authenticate(session, username, password, authentication_handler) < 0)
        return -1;

    return 0;
}

bool spotifymgr_has_stored_credentials() // checks if stored credentials file exists. returns true if it exists, false otherwise.
{
    return spotify_stored_credentials_file_exists(SPOTIFY_STORED_CREDENTIALS_PATH);
}

int spotifymgr_authenticate_stored(int (*callback)(void*), void* state) //
{
    spotify_stored_credentials credentials;
    if (spotify_stored_credentials_load(SPOTIFY_STORED_CREDENTIALS_PATH, &credentials) < 0)
        return -1;

    // Set the authentication callback and state so that the callback will be called after authentication with the stored credentials completes, just like with normal authentication.
    authentication_callback = callback;
    authentication_callback_state = state;

    int res = session_authenticate_stored(
        session,
        credentials.username,
        credentials.auth_data,
        credentials.auth_data_len,
        authentication_handler
    );
    
    spotify_stored_credentials_free(&credentials);
    return res;
}

#pragma endregion Authentication

#pragma region Demo
static AudioFile* spotifymgr_find_best_supported_audio_file(Track* track)
{
    if (track == NULL || track->file == NULL || track->n_file == 0)
        return NULL;

    AudioFile* best_supported = NULL;

    for (size_t i = 0; i < track->n_file; i++)
    {
        AudioFile* file = track->file[i];

        if (
            file == NULL ||
            !file->has_file_id ||
            file->file_id.data == NULL ||
            file->file_id.len != SPOTIFY_FILE_ID_RAW_LENGTH ||
            !file->has_format
        )
        {
            continue;
        }

        if (file->format < 3)
        {
            if (best_supported == NULL || best_supported->format < file->format)
                best_supported = file;
        }
    }

    return best_supported;
}

static Track* spotifymgr_find_playback_track(
    Track* requested_track,
    spotify_id* out_playback_track_id,
    AudioFile** out_best_file
)
{
    if (
        requested_track == NULL ||
        out_playback_track_id == NULL ||
        out_best_file == NULL
    )
    {
        return NULL;
    }

    *out_best_file = NULL;

    for (size_t pass = 0; pass < 2; pass++)
    {
        /*
         * F18b: try the requested Connect track first, then Spotify-provided
         * alternatives. In the first F18 logs one skipped track selected an
         * alternative whose audio key was denied, which stopped audio and then
         * panicked the app. The controller state should remain tied to the
         * requested track URI, so prefer its own files when available.
         */
        size_t n_tracks = pass == 0 ? 1 : requested_track->n_alternative;

        for (size_t i = 0; i < n_tracks; i++)
        {
            Track* candidate =
                pass == 0
                    ? requested_track
                    : (
                        requested_track->alternative != NULL
                            ? requested_track->alternative[i]
                            : NULL
                    );

            if (
                candidate == NULL ||
                !candidate->has_gid ||
                candidate->gid.data == NULL ||
                candidate->gid.len != SPOTIFY_ID_RAW_LENGTH
            )
            {
                continue;
            }

            AudioFile* best_file = spotifymgr_find_best_supported_audio_file(candidate);
            if (best_file == NULL)
                continue;

            *out_playback_track_id = spotify_id_from_raw(candidate->gid.data, SAT_Track);
            *out_best_file = best_file;
            return candidate;
        }
    }

    return NULL;
}

static void spotifymgr_log_track_alternatives(Track* track)
{
    if (track == NULL)
        return;

    log_info(
        "[TRACK] n_file=%zu, n_alternative=%zu, n_restriction=%zu\n",
        track->n_file,
        track->n_alternative,
        track->n_restriction
    );

    for (size_t i = 0; i < track->n_alternative; i++)
    {
        Track* alt = track->alternative != NULL ? track->alternative[i] : NULL;
        char alt_id[SPOTIFY_ID_B62_LENGTH + 1] = "<no id>";

        if (
            alt != NULL &&
            alt->has_gid &&
            alt->gid.data != NULL &&
            alt->gid.len == SPOTIFY_ID_RAW_LENGTH
        )
        {
            spotify_id alt_spotify_id = spotify_id_from_raw(alt->gid.data, SAT_Track);
            spotify_id_to_b62(alt_id, alt_spotify_id);
        }

        log_info(
            "[TRACK] Alternative %zu: id=%s, n_file=%zu, n_alternative=%zu\n",
            i,
            alt_id,
            alt != NULL ? alt->n_file : 0,
            alt != NULL ? alt->n_alternative : 0
        );

        if (alt == NULL || alt->file == NULL)
            continue;

        for (size_t j = 0; j < alt->n_file; j++)
        {
            AudioFile* alt_file = alt->file[j];
            if (
                alt_file == NULL ||
                !alt_file->has_file_id ||
                alt_file->file_id.data == NULL ||
                alt_file->file_id.len != SPOTIFY_FILE_ID_RAW_LENGTH
            )
            {
                continue;
            }

            char alt_file_id[SPOTIFY_FILE_ID_B16_LENGTH + 1] = "<no id>";
            spotify_file_id alt_sfid = spotify_file_id_from_raw(alt_file->file_id.data);
            spotify_file_id_to_b16(alt_file_id, alt_sfid);

            log_info(
                "[TRACK]   alt file %zu: %s format=%d\n",
                j,
                alt_file_id,
                alt_file->format
            );
        }
    }
}

static int spotifymgr_start_audio_from_track_metadata(
    Track* track,
    const char* requested_track_uri,
    uint32_t generation,
    const char* reason
)
{
    if (track == NULL || requested_track_uri == NULL)
        return -1;

    if (generation != spotify_audio_request_generation)
    {
        log_info(
            "[AUDIOPLAY] F18 ignoring stale track metadata response for %s. generation=%u current_generation=%u\n",
            requested_track_uri,
            generation,
            spotify_audio_request_generation
        );
        return 0;
    }

    spotifymgr_set_now_playing_from_track(track);
    spotifymgr_log_track_alternatives(track);

    if (
        track->n_artist > 0 &&
        track->artist != NULL &&
        track->artist[0] != NULL &&
        track->artist[0]->name != NULL &&
        track->name != NULL
    )
    {
        log_info("%s - %s\n", track->artist[0]->name, track->name);
    }

    spotify_id playback_trackid;
    AudioFile* best_supported = NULL;
    Track* playback_track =
        spotifymgr_find_playback_track(track, &playback_trackid, &best_supported);

    if (playback_track == NULL || best_supported == NULL)
    {
        log_error(
            "[AUDIOPLAY] F18 no supported audio file found for requested track %s.\n",
            requested_track_uri
        );
        return -1;
    }

    if (playback_track != track)
    {
        char alternative_id[SPOTIFY_ID_B62_LENGTH + 1];
        spotify_id_to_b62(alternative_id, playback_trackid);
        log_info(
            "[TRACK] F18 using alternative playback track %s instead of requested URI %s.\n",
            alternative_id,
            requested_track_uri
        );
    }

    spotify_file_id sfid = spotify_file_id_from_raw(best_supported->file_id.data);

    char file_id[SPOTIFY_FILE_ID_B16_LENGTH + 1];
    spotify_file_id_to_b16(file_id, sfid);

    char playback_track_b62[SPOTIFY_ID_B62_LENGTH + 1];
    spotify_id_to_b62(playback_track_b62, playback_trackid);

    log_info(
        "[Best] F18 playback track %s, file %s: format=%d reason=%s\n",
        playback_track_b62,
        file_id,
        best_supported->format,
        reason != NULL ? reason : "<unknown>"
    );

    if (audioplay == NULL)
    {
        log_error("[AUDIOPLAY] F18 cannot start track; audioplay context is NULL.\n");
        return -1;
    }

    if (
        spotify_connect_state != NULL &&
        !connect_state_get_cached_is_playing(spotify_connect_state)
    )
    {
        log_info(
            "[AUDIOPLAY] F28 metadata for %s arrived while Connect state is paused; not starting local audio. reason=%s\n",
            requested_track_uri,
            reason != NULL ? reason : "<unknown>"
        );
        return 0;
    }

    audioplay_stop_all(audioplay);

    int64_t requested_start_position_ms = 0;
    if (spotify_connect_state != NULL)
    {
        requested_start_position_ms =
            connect_state_get_cached_playback_position_ms(
                spotify_connect_state,
                session != NULL ? session->time_delta : 0
            );
        if (requested_start_position_ms < 0)
            requested_start_position_ms = 0;
    }

    log_info(
        "[AUDIOPLAY] F20 starting cached Connect track %s at local position %lld ms. reason=%s\n",
        requested_track_uri,
        (long long)requested_start_position_ms,
        reason != NULL ? reason : "<unknown>"
    );

    if (audioplay_track_create(audioplay, playback_trackid, sfid, requested_start_position_ms) != 0)
    {
        log_error(
            "[AUDIOPLAY] F18 failed to create playback track for %s.\n",
            requested_track_uri
        );
        return -1;
    }

    if (spotifymgr_replace_string(&spotify_audio_current_track_uri, requested_track_uri) != 0)
    {
        log_warn(
            "[AUDIOPLAY] F18 started audio but failed to cache current URI %s.\n",
            requested_track_uri
        );
    }

    if (
        spotify_audio_pending_track_uri != NULL &&
        strcmp(spotify_audio_pending_track_uri, requested_track_uri) == 0
    )
    {
        free(spotify_audio_pending_track_uri);
        spotify_audio_pending_track_uri = NULL;
    }

    log_info(
        "[AUDIOPLAY] F18 started Switch audio for Connect track %s. reason=%s generation=%u\n",
        requested_track_uri,
        reason != NULL ? reason : "<unknown>",
        generation
    );

    return 0;
}

static int spotifymgr_connect_audio_metadata_handler(
    mercury_ctx* mercury_ctx,
    Header* header,
    mercury_message_part* parts,
    void* state
)
{
    (void)mercury_ctx;

    spotifymgr_audio_track_request* request = state;
    int result = 0;

    if (request == NULL || request->track_uri == NULL)
    {
        log_warn("[AUDIOPLAY] F18 metadata reply missing request state.\n");
        return -1;
    }

    if (header == NULL || header->status_code >= 300)
    {
        log_warn(
            "[AUDIOPLAY] F18 metadata request failed for %s. status=%d\n",
            request->track_uri,
            header != NULL ? header->status_code : -1
        );
        result = -1;
        goto cleanup;
    }

    if (parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        log_warn(
            "[AUDIOPLAY] F18 metadata reply had no Track payload for %s.\n",
            request->track_uri
        );
        result = -1;
        goto cleanup;
    }

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        log_warn(
            "[AUDIOPLAY] F18 failed to unpack Track metadata for %s.\n",
            request->track_uri
        );
        result = -1;
        goto cleanup;
    }

    result = spotifymgr_start_audio_from_track_metadata(
        track,
        request->track_uri,
        request->generation,
        "metadata_response"
    );

    track__free_unpacked(track, NULL);

cleanup:
    if (
        request != NULL &&
        request->generation == spotify_audio_request_generation &&
        request->track_uri != NULL &&
        spotify_audio_pending_track_uri != NULL &&
        strcmp(spotify_audio_pending_track_uri, request->track_uri) == 0
    )
    {
        free(spotify_audio_pending_track_uri);
        spotify_audio_pending_track_uri = NULL;
    }

    spotifymgr_audio_track_request_destroy(request);
    return result;
}

static int spotifymgr_play_track_uri(const char* track_uri, const char* reason)
{
    static const char* track_uri_prefix = "spotify:track:";
    static const char* metadata_track_uri_prefix = "hm://metadata/3/track/";

    if (mercury == NULL || track_uri == NULL || track_uri[0] == '\0')
        return -1;

    const size_t prefix_len = strlen(track_uri_prefix);
    if (
        strncmp(track_uri, track_uri_prefix, prefix_len) != 0 ||
        strlen(track_uri + prefix_len) != SPOTIFY_ID_B62_LENGTH
    )
    {
        log_warn(
            "[AUDIOPLAY] F18 refusing unsupported playback URI: %s\n",
            track_uri
        );
        return 0;
    }

    int force_restart =
        reason != NULL &&
        (
            strstr(reason, "seek") != NULL ||
            strstr(reason, "restart") != NULL
        );

    if (
        !force_restart &&
        spotify_audio_current_track_uri != NULL &&
        strcmp(spotify_audio_current_track_uri, track_uri) == 0 &&
        spotify_audio_pending_track_uri == NULL
    )
    {
        log_info(
            "[AUDIOPLAY] F18 playback already on requested track %s; not restarting. reason=%s\n",
            track_uri,
            reason != NULL ? reason : "<unknown>"
        );
        return 0;
    }

    if (force_restart)
    {
        log_info(
            "[AUDIOPLAY] F21 forcing local audio restart for %s. reason=%s\n",
            track_uri,
            reason
        );
    }

    if (
        spotify_audio_pending_track_uri != NULL &&
        strcmp(spotify_audio_pending_track_uri, track_uri) == 0
    )
    {
        log_info(
            "[AUDIOPLAY] F18 playback request already pending for %s; not duplicating. reason=%s\n",
            track_uri,
            reason != NULL ? reason : "<unknown>"
        );
        return 0;
    }

    char track_id_b62[SPOTIFY_ID_B62_LENGTH + 1];
    memcpy(track_id_b62, track_uri + prefix_len, SPOTIFY_ID_B62_LENGTH);
    track_id_b62[SPOTIFY_ID_B62_LENGTH] = '\0';

    spotify_id track_id = spotify_id_from_b62(track_id_b62, SAT_Track);
    char track_id_b16[SPOTIFY_ID_B16_LENGTH + 1];
    spotify_id_to_b16(track_id_b16, track_id);

    size_t mercury_url_len =
        strlen(metadata_track_uri_prefix) + SPOTIFY_ID_B16_LENGTH;
    char* mercury_url = malloc(mercury_url_len + 1);
    if (mercury_url == NULL)
        return -1;

    snprintf(
        mercury_url,
        mercury_url_len + 1,
        "%s%s",
        metadata_track_uri_prefix,
        track_id_b16
    );

    spotifymgr_audio_track_request* request =
        calloc(1, sizeof(spotifymgr_audio_track_request));
    if (request == NULL)
    {
        free(mercury_url);
        return -1;
    }

    request->track_uri = spotifymgr_copy_string(track_uri);
    if (request->track_uri == NULL)
    {
        free(mercury_url);
        spotifymgr_audio_track_request_destroy(request);
        return -1;
    }

    spotify_audio_request_generation++;
    if (spotify_audio_request_generation == 0)
        spotify_audio_request_generation = 1;
    request->generation = spotify_audio_request_generation;

    if (spotifymgr_replace_string(&spotify_audio_pending_track_uri, track_uri) != 0)
    {
        free(mercury_url);
        spotifymgr_audio_track_request_destroy(request);
        return -1;
    }

    log_info(
        "[AUDIOPLAY] F18 requesting metadata to start Switch audio: uri=%s mercury_uri=%s reason=%s generation=%u\n",
        track_uri,
        mercury_url,
        reason != NULL ? reason : "<unknown>",
        request->generation
    );

    if (
        mercury_get_request(
            mercury,
            mercury_url,
            spotifymgr_connect_audio_metadata_handler,
            request
        ) < 0
    )
    {
        free(mercury_url);
        if (
            spotify_audio_pending_track_uri != NULL &&
            strcmp(spotify_audio_pending_track_uri, track_uri) == 0
        )
        {
            free(spotify_audio_pending_track_uri);
            spotify_audio_pending_track_uri = NULL;
        }
        spotifymgr_audio_track_request_destroy(request);
        return -1;
    }

    free(mercury_url);
    return 0;
}

int demo_request_handler(mercury_ctx* mercury, Header* header, mercury_message_part* parts, void* _)
{
    (void)mercury;
    (void)_;

    log_info("Request handler called!\n");

    if (header == NULL || header->status_code >= 300)
    {
        log_error("Bad status code! Halting.");
        return -1;
    }

    if (parts == NULL || parts->buf == NULL || parts->len == 0)
    {
        log_error("Received no parts! Halting.");
        return -1;
    }

    log_info("1st part: #%p, len %d\n", parts->buf, parts->len);

    Track* track = track__unpack(NULL, parts->len, parts->buf);
    if (track == NULL)
    {
        log_error("Failed to unpack Track!\n");
        return -1;
    }

    log_info("Track unpacked!\n");

    int result = spotifymgr_start_audio_from_track_metadata(
        track,
        "spotify:track:5TFD2bmFKGhoCRbX61nXY5",
        ++spotify_audio_request_generation,
        "demo"
    );

    track__free_unpacked(track, NULL);
    return result;
}

int spotifymgr_demo()
{
    log_info("Sending mercury GET\n");

    return spotifymgr_play_track_uri(
        "spotify:track:5TFD2bmFKGhoCRbX61nXY5",
        "demo"
    );
}
#pragma endregion Demo
