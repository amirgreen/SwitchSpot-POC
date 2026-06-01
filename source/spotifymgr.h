#pragma once
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "protobuf-c.h"
#include "dh.h"
#include "spotify/apresolve.h"
#include "spotify/handshake.h"
#include "spotify/session.h"
#include "spotify/mercury.h"
#include "spotify/idtool.h"
#include "spotify/audiokey.h"
#include "spotify/channelmgr.h"
#include "spotify/fetch.h"
#include "spotify/audiofetch.h"
#include "audioplay.h"
#include "spotify/connect_state.h"

#include "spotify/proto/metadata.pb-c.h"

int spotifymgr_init();
int spotifymgr_update();
int spotifymgr_authenticate(char* username, char* password, int (*callback)(void*), void* state);
bool spotifymgr_has_stored_credentials();
int spotifymgr_authenticate_stored(int (*callback)(void*), void* state);
int spotifymgr_demo();
void spotifymgr_request_background_pause();

/* F35 local UI transport controls. These are intentionally queued and
 * processed from spotifymgr_update(), so touch/UI callbacks do not perform
 * network Connect State PUTs directly. */
int spotifymgr_ui_transport_play_pause();
int spotifymgr_ui_transport_prev();
int spotifymgr_ui_transport_next();
int spotifymgr_ui_transport_shuffle();
int spotifymgr_ui_transport_repeat();
int spotifymgr_ui_queue_select(size_t preview_index);
int spotifymgr_ui_playlist_select(size_t playlist_index);
int spotifymgr_ui_playlist_track_select(size_t track_index);
void spotifymgr_ui_playlist_hint_visible(size_t first_index, size_t visible_count);
void spotifymgr_ui_playlist_track_hint_visible(size_t first_index, size_t visible_count);
int spotifymgr_ui_playlist_back();

void spotifymgr_destroy();

/* F40a queue drawer metadata string limits. These must be visible from
 * both C and C++ translation units before spotifymgr_now_playing_info is
 * declared. */
#ifndef SPOTIFYMGR_QUEUE_PREVIEW_TITLE_MAX
#define SPOTIFYMGR_QUEUE_PREVIEW_TITLE_MAX 128
#endif
#ifndef SPOTIFYMGR_QUEUE_PREVIEW_ARTIST_MAX
#define SPOTIFYMGR_QUEUE_PREVIEW_ARTIST_MAX 128
#endif

/* F43 playlist browser UI cache limits. These mirror the small rootlist cache
 * exposed by spotifymgr_get_now_playing() so the C++ UI can render playlists
 * without touching network code from touch handlers. */
#ifndef SPOTIFYMGR_PLAYLIST_BROWSER_MAX
#define SPOTIFYMGR_PLAYLIST_BROWSER_MAX 32
#endif
#ifndef SPOTIFYMGR_PLAYLIST_URI_MAX
#define SPOTIFYMGR_PLAYLIST_URI_MAX 160
#endif
#ifndef SPOTIFYMGR_PLAYLIST_ID_MAX
#define SPOTIFYMGR_PLAYLIST_ID_MAX 64
#endif
#ifndef SPOTIFYMGR_PLAYLIST_NAME_MAX
#define SPOTIFYMGR_PLAYLIST_NAME_MAX 128
#endif

#ifndef SPOTIFYMGR_PLAYLIST_PREFLIGHT_UNKNOWN
#define SPOTIFYMGR_PLAYLIST_PREFLIGHT_UNKNOWN 0
#endif
#ifndef SPOTIFYMGR_PLAYLIST_PREFLIGHT_PENDING
#define SPOTIFYMGR_PLAYLIST_PREFLIGHT_PENDING 1
#endif
#ifndef SPOTIFYMGR_PLAYLIST_PREFLIGHT_OK
#define SPOTIFYMGR_PLAYLIST_PREFLIGHT_OK 2
#endif
#ifndef SPOTIFYMGR_PLAYLIST_PREFLIGHT_FAILED
#define SPOTIFYMGR_PLAYLIST_PREFLIGHT_FAILED 3
#endif

/* F44 selected playlist contents browser. */
#ifndef SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX
#define SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX 48
#endif
#ifndef SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX
#define SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX 160
#endif
#ifndef SPOTIFYMGR_PLAYLIST_TRACK_TITLE_MAX
#define SPOTIFYMGR_PLAYLIST_TRACK_TITLE_MAX 128
#endif
#ifndef SPOTIFYMGR_PLAYLIST_TRACK_ARTIST_MAX
#define SPOTIFYMGR_PLAYLIST_TRACK_ARTIST_MAX 128
#endif

typedef struct {
    const char* title;
    const char* artist;
    const char* album;

    const uint8_t* cover_data;
    size_t cover_size;
    uint32_t cover_revision;

    bool available;
    bool cover_available;

    /* F33 UI playback snapshot. These fields are refreshed when
     * spotifymgr_get_now_playing() is called. They are display-only for now;
     * the F33 UI buttons intentionally do not send real commands yet. */
    bool playback_available;
    bool is_playing;
    bool is_buffering;
    bool shuffling_context;
    bool repeating_context;
    bool repeating_track;
    int64_t position_ms;
    int64_t duration_ms;

    /* F37 queue overlay preview. Explicit add_to_queue items are listed
     * first, followed by the cached context's upcoming tracks. The UI shows
     * short track IDs for now; metadata-name prefetch can be added later. */
    bool queue_preview_available;
    size_t queue_preview_count;
    int queue_preview_from_queue[CONNECT_STATE_QUEUE_PREVIEW_MAX];
    char queue_preview_uri[CONNECT_STATE_QUEUE_PREVIEW_MAX][CONNECT_STATE_QUEUE_PREVIEW_URI_MAX];

    /* F40 queue drawer metadata cache. These fields are progressively filled
     * by asynchronous Mercury metadata requests for the preview URIs. */
    int queue_preview_metadata_available[CONNECT_STATE_QUEUE_PREVIEW_MAX];
    char queue_preview_title[CONNECT_STATE_QUEUE_PREVIEW_MAX][SPOTIFYMGR_QUEUE_PREVIEW_TITLE_MAX];
    char queue_preview_artist[CONNECT_STATE_QUEUE_PREVIEW_MAX][SPOTIFYMGR_QUEUE_PREVIEW_ARTIST_MAX];
    const uint8_t* queue_preview_cover_data[CONNECT_STATE_QUEUE_PREVIEW_MAX];
    size_t queue_preview_cover_size[CONNECT_STATE_QUEUE_PREVIEW_MAX];
    uint32_t queue_preview_cover_revision[CONNECT_STATE_QUEUE_PREVIEW_MAX];

    /* F43 playlist browser preview. This is the internal spclient rootlist
     * cache exposed to the UI; playlist contents/track selection are deferred
     * to the next patch. */
    bool playlist_browser_available;
    size_t playlist_browser_count;
    uint32_t playlist_browser_revision;
    char playlist_browser_uri[SPOTIFYMGR_PLAYLIST_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_URI_MAX];
    char playlist_browser_id[SPOTIFYMGR_PLAYLIST_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_ID_MAX];
    char playlist_browser_name[SPOTIFYMGR_PLAYLIST_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_NAME_MAX];
    int playlist_browser_preflight_status[SPOTIFYMGR_PLAYLIST_BROWSER_MAX];
    long playlist_browser_http_status[SPOTIFYMGR_PLAYLIST_BROWSER_MAX];

    /* F50 playlist browser hydration. Visible playlist rows can now carry
     * cover artwork loaded during preflight/context hydration. */
    const uint8_t* playlist_browser_cover_data[SPOTIFYMGR_PLAYLIST_BROWSER_MAX];
    size_t playlist_browser_cover_size[SPOTIFYMGR_PLAYLIST_BROWSER_MAX];
    uint32_t playlist_browser_cover_revision[SPOTIFYMGR_PLAYLIST_BROWSER_MAX];

    /* F44 selected playlist track browser. Filled after tapping a playlist in
     * the playlist drawer. Track artwork is optional and may be unavailable
     * when context-resolve does not expose image URLs. */
    bool playlist_content_available;
    bool playlist_content_loading;
    bool playlist_content_error;
    char playlist_content_error_message[128];
    size_t playlist_content_count;
    uint32_t playlist_content_revision;
    char playlist_content_uri[SPOTIFYMGR_PLAYLIST_URI_MAX];
    char playlist_content_name[SPOTIFYMGR_PLAYLIST_NAME_MAX];
    char playlist_track_uri[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX];
    char playlist_track_title[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_TRACK_TITLE_MAX];
    char playlist_track_artist[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_TRACK_ARTIST_MAX];
    const uint8_t* playlist_track_cover_data[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX];
    size_t playlist_track_cover_size[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX];
    uint32_t playlist_track_cover_revision[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX];
} spotifymgr_now_playing_info;

const spotifymgr_now_playing_info* spotifymgr_get_now_playing(void);