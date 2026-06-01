#include "audiofetch.h"
#include "log.h"

#include <string.h>

AUDIOFETCH_AUDIO_IV

audiofetch_ctx* audiofetch_init(fetch_ctx* fetch, audiokey_ctx* audiokey)
{
    audiofetch_ctx* res = malloc(sizeof(audiofetch_ctx));
    res->fetch = fetch;
    res->audiokey = audiokey;
    res->session = fetch->session;
    res->requests = NULL;

    return res;
}

int audiofetch_fetch_data_handler(fetch_ctx* fetch, fetch_pending_request* freq, uint8_t* buf, size_t len, void* _req)
{
    audiofetch_request* req = _req;

    uint8_t* ogg_buf = (uint8_t*)ogg_sync_buffer(&req->ogg_sync, len);
    if (ogg_buf == NULL)
    {
        log_error("[AUDIOFETCH] failed to allocate ogg_buf :(\n");
        return -1;
    }

    aes128CtrCrypt(&req->enc, ogg_buf, buf, len);
    if (ogg_sync_wrote(&req->ogg_sync, len) != 0)
    {
        log_error("[AUDIOFETCH] libogg sync failed to handle byte write :(\n");
        return -1;
    }

    int page_cnt = 0;
    ogg_page page;
    while (ogg_sync_pageout(&req->ogg_sync, &page) == 1)
    {
        page_cnt++;

        if (ogg_stream_pagein(&req->ogg_stream, &page) != 0)
        {
            log_error("[AUDIOFETCH] libogg stream failed to handle page :(\n");
            return -1;
        }

        ogg_packet packet;
        int packet_cnt = 0;
        while (ogg_stream_packetout(&req->ogg_stream, &packet) == 1)
        {
            if (!req->vorbis_started)
            {
                if (vorbis_synthesis_idheader(&packet) == 0)
                    continue;
                else
                    req->vorbis_started = true;
            }

            packet_cnt++;

            if (req->vorb_packet_cnt < 3)
            {
                if (vorbis_synthesis_headerin(&req->vorb_info, &req->vorb_comment, &packet) != 0)
                {
                    log_error("[AUDIOFETCH] failed to parse Vorbis packet :(\n");
                    return -1;
                }

                req->vorb_packet_cnt++;
                if (req->vorb_packet_cnt == 3)
                {
                    log_info("[AUDIOFETCH] Headers received! Initializing Vorbis DSP...\n");

                    if (req->header_handler && req->header_handler(req->ctx, req, req->vorb_info, req->handler_state) < 0)
                        return -1;

                    if (vorbis_synthesis_init(&req->vorb_dsp, &req->vorb_info) != 0)
                    {
                        log_error("[AUDIOFETCH] failed to initialize Vorbis DSP :(");
                        return -1;
                    }

                    if (vorbis_block_init(&req->vorb_dsp, &req->vorb_blok) != 0)
                    {
                        log_error("[AUDIOFETCH] failed to initialize vorbis block :(");
                        return -1;
                    }
                }
            }
            else
            {
                if (vorbis_synthesis(&req->vorb_blok, &packet) != 0)
                {
                    log_error("[AUDIOFETCH] failed to decode audio packet :(");
                    return -1;
                }

                int binres = vorbis_synthesis_blockin(&req->vorb_dsp, &req->vorb_blok);

                if (binres != 0)
                {
                    log_error("[AUDIOFETCH] vorbis rejected its block :( %d", binres);
                    return -1;
                }

                float** samples;
                int sample_cnt = vorbis_synthesis_pcmout(&req->vorb_dsp, &samples);

                int samples_used = req->frame_handler(req->ctx, req, samples, sample_cnt, req->vorb_info.channels, packet.e_o_s != 0, req->handler_state);
                if (samples_used < 0)
                    return -1;

                if (vorbis_synthesis_read(&req->vorb_dsp, samples_used) != 0)
                {
                    log_error("[AUDIOFETCH] failed to report no of read samples to vorbis :(\n");
                    return -1;
                }
            }
        }
        //log_info("[AUDIOFETCH] Page had %d packets.\n", packet_cnt);
    }

    //log_info("[AUDIOFETCH] Processed %d pages!\n", page_cnt);

    return 0;
}

int audiofetch_fetch_end_handler(fetch_ctx* fetch, fetch_pending_request* freq, void* _req)
{
    audiofetch_request* req = _req;

    if (req->end_handler && req->end_handler(req->ctx, req, req->handler_state) < 0)
        return -1;
    
    return 0;
}

int audiofetch_audiokey_response_handler(audiokey_ctx* audiokey, uint8_t* key, size_t len, void* _req)
{
    audiofetch_request* req = _req;

    log_info(
        "[AUDIOFETCH] Audio-key callback entered. key=%p, len=%zu, req=%p\n",
        key,
        len,
        req
    );

    if (req == NULL)
    {
        log_error("[AUDIOFETCH] Audio-key callback got NULL request state.\n");
        return 0;
    }

    if (key == NULL || len == 0)
    {
        /*
         * F18b: an audio-key denial is a track/file playability failure, not a
         * fatal Connect/session failure. Returning -1 from here bubbles up
         * through session_update() and panics the whole app, which freezes the
         * controllers after a failed skip. Mark the request ended so the
         * audioplay layer can discard the empty pending track, then keep the
         * Dealer/Connect loops alive.
         */
        log_error("[AUDIOFETCH] Spotify returned an audio-key failure response; keeping Connect session alive.\n");
        if (req->end_handler != NULL)
            req->end_handler(req->ctx, req, req->handler_state);
        return 0;
    }

    if (len != 16)
    {
        log_error("[AUDIOFETCH] Unexpected audio key length: %zu bytes. Expected 16. Keeping Connect session alive.\n", len);
        if (req->end_handler != NULL)
            req->end_handler(req->ctx, req, req->handler_state);
        return 0;
    }


    req->key = key;
    aes128CtrContextCreate(&req->enc, key, audio_iv);

    char track_str[SPOTIFY_ID_B62_LENGTH + 1];
    spotify_id_to_b62(track_str, req->track);
    log_info("[AUDIOFETCH] Received key for track %s! Doing initial fetch...\n", track_str);

    int initial_blocks = req->initial_fetch_blocks;
    if (initial_blocks <= 0)
        initial_blocks = AUDIOFETCH_DEFAULT_FETCH_BLOCKS;
    if (initial_blocks > FETCH_MAX_BLOCKS)
        initial_blocks = FETCH_MAX_BLOCKS;

    req->last_fetch = initial_blocks;

    log_info(
        "[AUDIOFETCH] F30 initial audio fetch blocks=%d bytes=%d\n",
        initial_blocks,
        initial_blocks * FETCH_BLOCK_SIZE
    );

    req->fetch = fetch_stream(
        req->ctx->fetch,
        req->file,
        0, req->last_fetch,
        audiofetch_fetch_data_handler,
        audiofetch_fetch_end_handler,
        req
    );

    return 0;
}

audiofetch_request* audiofetch_create_with_initial_fetch_blocks(
    audiofetch_ctx* ctx,
    spotify_id track,
    spotify_file_id file,
    int initial_fetch_blocks,
    audiofetch_end_handler end_handler,
    audiofetch_header_handler header_handler,
    audiofetch_frame_handler frame_handler,
    void* state
)
{
    audiofetch_request* req = malloc(sizeof(audiofetch_request));
    req->ctx = ctx;

    req->track = track;
    req->file = file;

    req->key = NULL;

    req->fetch = NULL;
    req->last_fetch = 0;
    req->initial_fetch_blocks = initial_fetch_blocks;
    if (req->initial_fetch_blocks <= 0)
        req->initial_fetch_blocks = AUDIOFETCH_DEFAULT_FETCH_BLOCKS;
    if (req->initial_fetch_blocks > FETCH_MAX_BLOCKS)
        req->initial_fetch_blocks = FETCH_MAX_BLOCKS;

    ogg_sync_init(&req->ogg_sync);
    ogg_stream_init(&req->ogg_stream, 0);
    vorbis_comment_init(&req->vorb_comment);
    vorbis_info_init(&req->vorb_info);
    req->vorb_packet_cnt = 0;
    req->vorbis_started = false;

    req->end_handler = end_handler;
    req->header_handler = header_handler;
    req->frame_handler = frame_handler;
    req->handler_state = state;

    char track_str[SPOTIFY_ID_B62_LENGTH + 1];
    spotify_id_to_b62(track_str, track);

    //log_info("[AUDIOFETCH] Created request for track %s. Requesting audio key...\n", track_str);
    log_info("[AUDIOFETCH] Initializing request for track %s...\n", track_str);
    log_info(
        "[AUDIOFETCH] About to request audio key. ctx=%p, audiokey=%p, fetch=%p, req=%p\n",
        ctx,
        ctx != NULL ? ctx->audiokey : NULL,
        ctx != NULL ? ctx->fetch : NULL,
        req
    );

    // Request the audio key. The fetch will only be started once the key is received, in the audiokey response handler, since we need the key to initialize the AES context before we can process any fetched data.
    int audiokey_res = audiokey_request(
        ctx->audiokey,
        track,
        file,
        audiofetch_audiokey_response_handler,
        req
    );

    log_info("[AUDIOFETCH] audiokey_request returned %d\n", audiokey_res);

    //
    if (audiokey_res < 0)
    {
        log_error("[AUDIOFETCH] Failed to request audio key.\n");
        return NULL;
    }

    req->next = ctx->requests;
    ctx->requests = req;
    return req;
}

audiofetch_request* audiofetch_create(
    audiofetch_ctx* ctx,
    spotify_id track,
    spotify_file_id file,
    audiofetch_end_handler end_handler,
    audiofetch_header_handler header_handler,
    audiofetch_frame_handler frame_handler,
    void* state
)
{
    return audiofetch_create_with_initial_fetch_blocks(
        ctx,
        track,
        file,
        AUDIOFETCH_DEFAULT_FETCH_BLOCKS,
        end_handler,
        header_handler,
        frame_handler,
        state
    );
}

int audiofetch_fetch(audiofetch_request* req, int blocks)
{
    if (blocks > FETCH_MAX_BLOCKS)
    {
        log_warn("[AUDIOFETCH] Requested block count %d is bigger than the maximum blocks one fetch can return (%d). Limiting...\n", blocks, FETCH_MAX_BLOCKS);
        blocks = FETCH_MAX_BLOCKS;
    }

    req->fetch = fetch_stream(
        req->ctx->fetch,
        req->file,
        req->last_fetch, req->last_fetch + blocks,
        audiofetch_fetch_data_handler,
        audiofetch_fetch_end_handler,
        req
    );

    req->last_fetch += blocks;

    return 0;
}

void audiofetch_destroy(audiofetch_ctx* ctx)
{
    audiofetch_request* rptr = ctx->requests;
    while (rptr != NULL)
    {
        audiofetch_request* rnext = rptr->next;
        free(rptr);
        rptr = rnext;
    }

    free(ctx);
}