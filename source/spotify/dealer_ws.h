#ifndef _spotify_dealer_ws_H
#define _spotify_dealer_ws_H

#include <stddef.h>
#include <stdint.h>

typedef struct dealer_ws_ctx dealer_ws_ctx;

dealer_ws_ctx* dealer_ws_init(const char* access_token);

int dealer_ws_connect(dealer_ws_ctx* ctx);

/*
 * Waits for the Dealer "connection ID" message:
 *   hm://pusher/v1/connections/...
 *
 * On success, the connection ID can be retrieved with:
 *   dealer_ws_get_connection_id(...)
 */
int dealer_ws_wait_for_connection_id(dealer_ws_ctx* ctx);

const char* dealer_ws_get_connection_id(dealer_ws_ctx* ctx);

/*
 * Non-blocking runtime pump for the already-connected Dealer WebSocket.
 *
 * Reads any bytes currently available, handles complete WebSocket frames,
 * logs Dealer messages/requests, responds to pings, and ACKs
 * hm://connect-state/v1/player/command requests.
 *
 * Returns:
 *   0  on success / no data available
 *  -1  on fatal WebSocket or parsing error
 */
int dealer_ws_update(dealer_ws_ctx* ctx);

/*
 * Transfer requests are deferred until the caller publishes a corresponding
 * Connect State PUT. This mirrors the control-plane ordering used by modern
 * Spotify Connect receivers: update state first, then reply Success to Dealer.
 */
int dealer_ws_has_pending_transfer(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_transfer_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_transfer_sent_by_device_id(dealer_ws_ctx* ctx);
const uint8_t* dealer_ws_get_pending_transfer_data(dealer_ws_ctx* ctx);
size_t dealer_ws_get_pending_transfer_data_len(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_transfer_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_transfer(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_resume(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_resume_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_resume_sent_by_device_id(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_resume_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_resume(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_pause(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_pause_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_pause_sent_by_device_id(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_pause_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_pause(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_volume(dealer_ws_ctx* ctx);
int32_t dealer_ws_get_pending_volume_value(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_volume_message_id(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_volume(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_seek(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_seek_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_seek_sent_by_device_id(dealer_ws_ctx* ctx);
int64_t dealer_ws_get_pending_seek_position_ms(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_seek_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_seek(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_player_options(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_player_options_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_player_options_sent_by_device_id(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_has_shuffle(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_shuffle(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_has_repeat_context(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_repeat_context(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_has_repeat_track(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_player_options_repeat_track(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_player_options_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_player_options(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_skip(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_skip_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_skip_sent_by_device_id(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_skip_direction(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_skip_allow_seeking(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_skip_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_skip(dealer_ws_ctx* ctx);


int dealer_ws_has_pending_play_track(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_play_track_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_play_track_sent_by_device_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_play_track_uri(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_play_track_has_index(dealer_ws_ctx* ctx);
int dealer_ws_get_pending_play_track_index(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_play_track_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_play_track(dealer_ws_ctx* ctx);

int dealer_ws_has_pending_add_to_queue(dealer_ws_ctx* ctx);
uint32_t dealer_ws_get_pending_add_to_queue_message_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_add_to_queue_sent_by_device_id(dealer_ws_ctx* ctx);
const char* dealer_ws_get_pending_add_to_queue_track_uri(dealer_ws_ctx* ctx);
int dealer_ws_complete_pending_add_to_queue_success(dealer_ws_ctx* ctx);
void dealer_ws_clear_pending_add_to_queue(dealer_ws_ctx* ctx);

void dealer_ws_destroy(dealer_ws_ctx* ctx);

#endif