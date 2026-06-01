#ifndef _spotify_connect_state_H
#define _spotify_connect_state_H

#include <stddef.h>
#include <stdint.h>

#define CONNECT_STATE_QUEUE_PREVIEW_MAX 24
#define CONNECT_STATE_QUEUE_PREVIEW_URI_MAX 128

typedef struct connect_state_ctx connect_state_ctx;

connect_state_ctx* connect_state_init(
    const char* device_id,
    const char* device_name
);

void connect_state_destroy(connect_state_ctx* ctx);

/*
 * Builds a serialized Spotify Connect PutStateRequest.
 *
 * The caller owns *out_buf and must free it.
 */
int connect_state_build_initial_put_state(
    connect_state_ctx* ctx,
    uint8_t** out_buf,
    size_t* out_len
);

int connect_state_put_initial(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id
);


/*
 * Publishes the Connect-state handoff after a Dealer transfer command.
 *
 * The raw TransferState payload is parsed just far enough to carry a richer
 * subset of the handed-off state into the outgoing PlayerState: context URI and
 * URL, current track URI/UID, timing, paused/speed information, and the basic
 * shuffle/repeat options. This is more faithful than the earlier synthetic
 * placeholder activation state.
 */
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
);

/*
 * Publishes a follow-up active PlayerState after Spotify sends a remote
 * "resume" command to the newly transferred device. The state is reconstructed
 * from the last cached transfer summary, with play/pause flags flipped to
 * "playing" and the Dealer command metadata carried through.
 */
int connect_state_put_remote_resume(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int32_t time_delta_seconds
);

/*
 * Publishes a follow-up paused PlayerState after Spotify sends a remote
 * "pause" command to the active device, before Dealer ACK is sent.
 */
int connect_state_put_remote_pause(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    const char* last_command_sent_by_device_id,
    uint32_t last_command_message_id,
    int32_t time_delta_seconds
);

/*
 * Publishes a throttled follow-up active player-state update while playback is
 * running. F4 uses this to keep the remote-visible timestamp/position moving
 * after a resume command, instead of only speaking at command boundaries.
 * Returning 0 may mean that no update was due yet.
 */
int connect_state_put_runtime_progress(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
);

/*
 * F5 duration bridge. The Spotify manager requests track metadata for the
 * current transferred track, then caches the metadata duration back into
 * Connect state so later full player-state PUTs can advertise a usable total
 * duration to remote controllers.
 */
const char* connect_state_get_cached_current_track_uri(connect_state_ctx* ctx);
int connect_state_get_cached_is_playing(connect_state_ctx* ctx);
int connect_state_get_cached_is_buffering(connect_state_ctx* ctx);
int connect_state_get_cached_shuffling_context(connect_state_ctx* ctx);
int connect_state_get_cached_repeating_context(connect_state_ctx* ctx);
int connect_state_get_cached_repeating_track(connect_state_ctx* ctx);
int64_t connect_state_get_cached_current_track_duration_ms(connect_state_ctx* ctx);
int64_t connect_state_get_cached_playback_position_ms(connect_state_ctx* ctx, int32_t time_delta_seconds);
size_t connect_state_copy_up_next_preview(
    connect_state_ctx* ctx,
    char out_uris[][CONNECT_STATE_QUEUE_PREVIEW_URI_MAX],
    int out_from_queue[],
    size_t max_tracks
);

/* F38 queue drawer selection. The UI preview lists explicit add_to_queue
 * tracks first, then normal context next tracks. When the user selects an
 * item, remove anything between the current song and the chosen one while
 * keeping the remaining queue/context after it. */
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
);
int connect_state_put_local_seek_ready(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
);
int connect_state_cache_current_track_duration(
    connect_state_ctx* ctx,
    const char* track_uri,
    int64_t duration_ms
);

/*
 * F8 social-connect session parity. Spotify may push a server-side session ID
 * for the currently active host via social-connect/v2/session_update. Mirror
 * librespot's behavior: when the push says this device is the active host,
 * adopt that session ID so future Connect PlayerState updates stay aligned.
 *
 * Returns 1 when the session ID changed, 0 when the update was ignored/already
 * synchronized, and -1 on an allocation or argument failure.
 */
int connect_state_apply_social_session_update(
    connect_state_ctx* ctx,
    const char* reason,
    const char* session_id,
    const char* host_active_device_id
);

/*
 * F11 remote volume parity. Dealer delivers volume updates as fire-and-forget
 * connect/volume messages, not player-command requests. Cache the new volume
 * in DeviceInfo, then publish a VOLUME_CHANGED Connect State update.
 */
int connect_state_apply_remote_volume(
    connect_state_ctx* ctx,
    int32_t volume,
    uint32_t message_id
);

int connect_state_put_volume_changed(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds
);

/*
 * F19 seek/rebuffer support. Seek arrives as a JSON Dealer request. Rebase the
 * cached playback position, refresh cached transfer_data timing, then publish a
 * pause/resume-shaped Connect State update before ACKing Dealer.
 */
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
);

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
);

/*
 * F15 skip command parity. Skip-next/prev arrive as endpoint-only Dealer
 * commands. Advance the cached resolved context index and publish the new
 * Connect player state before ACKing Dealer. This currently updates Connect
 * state; actual audio-track switching is handled by a later playback patch.
 */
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
);


/*
 * F21 play/skip_to support. Web Player sends endpoint=play with
 * command.options.skip_to.track_uri when the user clicks another song in the
 * same context. Move the cached Connect player to that track before ACKing.
 */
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
);


/*
 * F45 local playlist-browser activation. The playlist UI can select a track
 * before any remote transfer has populated the active player cache. Seed the
 * cached context window from the selected playlist contents, publish it as the
 * active Connect state, and let spotifymgr start local audio afterwards.
 */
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
);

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
);

/*
 * F25 local end-of-track auto-advance. When the local decoder finishes the
 * active track, advance cached Connect state to the explicit queue first
 * (tracks added by add_to_queue), then to the next resolved context track.
 * Returns 1 when a new track was selected, 0 when there is no next track and
 * playback was stopped/paused, and -1 on error. out_track_uri points into the
 * Connect state cache and remains valid until the next state mutation.
 */
int connect_state_put_auto_advance_next(
    connect_state_ctx* ctx,
    const char* country,
    const char* bearer_token,
    const char* client_token,
    const char* connection_id,
    int32_t time_delta_seconds,
    const char** out_track_uri
);

/*
 * Emits the same high-level semantic TransferState summary used by the
 * takeover path, without mutating any Connect state. This is useful for
 * inspecting transfer_data snapshots embedded inside Cluster updates.
 */
int connect_state_log_transfer_state_summary(
    const char* source_label,
    const uint8_t* transfer_state_data,
    size_t transfer_state_data_len
);

#endif