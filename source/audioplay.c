#include "audioplay.h"

#include <string.h>
#include <stdint.h>
#include <malloc.h>
#include <switch/arm/cache.h>
#include "log.h"

static const AudioRendererConfig ar_config =
{
    .output_rate     = AudioRendererOutputRate_48kHz,
    .num_voices      = 24, // TODO: overkill
    .num_effects     = 0,
    .num_sinks       = 1,
    .num_mix_objs    = 1,
    .num_mix_buffers = 2,
};

/*
 * For some odd reason, if we initialize audren
 * from within audioplay_init (which doesn't
 * directly run in main()), it simply doesn't
 * work. So, this is an ugly bodge. Oh well!
 */
bool audioplay_svc_init()
{
    Result res;
    if (R_FAILED((res = audrenInitialize(&ar_config))))
    {
        log_error("[AUDIOPLAY] failed to initialize audren: %04X\n", res);
        return false;
    }

    return true;
}

audioplay_ctx* audioplay_init(audiofetch_ctx* audiofetch)
{
    audioplay_ctx* ctx = malloc(sizeof(audioplay_ctx));
    ctx->audiofetch = audiofetch;
    ctx->playback_generation = 1;
    ctx->finished_tracks_pending = 0;
    ctx->seek_ready_events_pending = 0;
    ctx->is_paused = false;
    ctx->spotify_volume = 32767U;
    ctx->volume_scalar = (float)ctx->spotify_volume / 65535.0f;
    ctx->tracks = NULL;

    ctx->mempool_size = (AUDIOPLAY_WAVEBUF_DEF_RATE * AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_COUNT * AUDIOPLAY_WAVEBUF_DEF_CHANNELS * sizeof(uint16_t) + 0xFFF) &~ 0xFFF;
    ctx->mempool_ptr = memalign(0x1000, ctx->mempool_size);
    memset(ctx->mempool_ptr, 0, ctx->mempool_size);

    // audren is already initialized by audioplay_svc_init
    Result res;

    if (R_FAILED((res = audrvCreate(&ctx->audrv, &ar_config, 2))))
    {
        log_error("[AUDIOPLAY] failed to create AudioDriver: %04X\n", res);
        return NULL;
    }

    ctx->mempool_id = audrvMemPoolAdd(&ctx->audrv, ctx->mempool_ptr, ctx->mempool_size);
    if (ctx->mempool_id < 0)
    {
        log_error("[AUDIOPLAY] failed to add mempool to AudioDriver\n");
        audrvClose(&ctx->audrv);
        audrenExit();
        return NULL;
    }

    if (!audrvMemPoolAttach(&ctx->audrv, ctx->mempool_id))
    {
        log_error("[AUDIOPLAY] failed to attach mempool to AudioDriver\n");
        audrvMemPoolRemove(&ctx->audrv, ctx->mempool_id);
        audrvClose(&ctx->audrv);
        audrenExit();
        return NULL;
    }

    static const uint8_t sink_channels[] = { 0, 1 };
    int sink = audrvDeviceSinkAdd(&ctx->audrv, AUDREN_DEFAULT_DEVICE_NAME, 2, sink_channels);
    if (sink < 0)
    {
        log_error("[AUDIOPLAY] failed to add sink to AudioDriver\n");
        audrvMemPoolDetach(&ctx->audrv, ctx->mempool_id);
        audrvMemPoolRemove(&ctx->audrv, ctx->mempool_id);
        audrvClose(&ctx->audrv);
        audrenExit();
        return NULL;
    }

    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
    {
        log_error("[AUDIOPLAY] failed to update AudioDriver: %04X\n", res);
        audrvMemPoolDetach(&ctx->audrv, ctx->mempool_id);
        audrvMemPoolRemove(&ctx->audrv, ctx->mempool_id);
        audrvClose(&ctx->audrv);
        audrenExit();
        return NULL;
    }

    if (R_FAILED((res = audrenStartAudioRenderer())))
    {
        log_error("[AUDIOPLAY] failed to start AudioRenderer: %04X\n", res);
        audrvMemPoolDetach(&ctx->audrv, ctx->mempool_id);
        audrvMemPoolRemove(&ctx->audrv, ctx->mempool_id);
        audrvClose(&ctx->audrv);
        audrenExit();
        return NULL;
    }

    AudioDriverWaveBuf wavebuf = {0};
    for (int i = 0; i < AUDIOPLAY_WAVEBUF_COUNT; i++) {
        ctx->wavebufs[i] = wavebuf;
        ctx->wavebufs[i].data_raw = ctx->mempool_ptr;
        ctx->wavebufs[i].size = AUDIOPLAY_WAVEBUF_COUNT * AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_DEF_RATE * AUDIOPLAY_WAVEBUF_DEF_CHANNELS * sizeof(uint16_t);
        ctx->wavebufs[i].start_sample_offset = i * (AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_DEF_RATE);
        ctx->wavebufs[i].end_sample_offset = ctx->wavebufs[i].start_sample_offset;
    }

    return ctx;
}

static void audioplay_free_sampiles(audioplay_track* track)
{
    if (track == NULL)
        return;

    audioplay_sampile* pile = track->sampiles;
    while (pile != NULL)
    {
        audioplay_sampile* next = pile->next;
        free(pile->buf);
        free(pile);
        pile = next;
    }
    track->sampiles = NULL;
}

static void audioplay_free_track_shell(audioplay_track* track)
{
    if (track == NULL)
        return;

    audioplay_free_sampiles(track);
    free(track);
}

static void audioplay_reset_wavebufs(audioplay_ctx* ctx)
{
    if (ctx == NULL)
        return;

    AudioDriverWaveBuf wavebuf = {0};
    for (int i = 0; i < AUDIOPLAY_WAVEBUF_COUNT; i++)
    {
        ctx->wavebufs[i] = wavebuf;
        ctx->wavebufs[i].data_raw = ctx->mempool_ptr;
        ctx->wavebufs[i].size = AUDIOPLAY_WAVEBUF_COUNT * AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_DEF_RATE * AUDIOPLAY_WAVEBUF_DEF_CHANNELS * sizeof(uint16_t);
        ctx->wavebufs[i].start_sample_offset = i * (AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_DEF_RATE);
        ctx->wavebufs[i].end_sample_offset = ctx->wavebufs[i].start_sample_offset;
    }
}


void audioplay_pause(audioplay_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->is_paused)
    {
        log_info("[AUDIOPLAY] F23 local audio already paused.\n");
        return;
    }

    ctx->is_paused = true;

    /* F23: remote pause/resume should affect the actual Switch voice, not only
     * Spotify Connect state. Keep decoded/queued samples and fetch state alive
     * so resume can continue without rebuilding the track from metadata. */
    audrvVoiceStop(&ctx->audrv, 0);

    Result res;
    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
    {
        log_error("[AUDIOPLAY] F23 failed to update AudioDriver after pause: %04X\n", res);
    }
    else
    {
        log_info("[AUDIOPLAY] F23 paused local Switch audio voice.\n");
    }
}

void audioplay_resume(audioplay_ctx* ctx)
{
    if (ctx == NULL)
        return;

    if (!ctx->is_paused)
    {
        log_info("[AUDIOPLAY] F23 local audio already unpaused.\n");
        return;
    }

    ctx->is_paused = false;

    audioplay_track* track = ctx->tracks;
    if (track != NULL && track->is_playing && !track->is_ending)
        audrvVoiceStart(&ctx->audrv, 0);

    Result res;
    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
    {
        log_error("[AUDIOPLAY] F23 failed to update AudioDriver after resume: %04X\n", res);
    }
    else
    {
        log_info("[AUDIOPLAY] F23 resumed local Switch audio voice.\n");
    }
}

bool audioplay_is_paused(audioplay_ctx* ctx)
{
    return ctx != NULL && ctx->is_paused;
}

static uint32_t audioplay_clamp_spotify_volume_i32(int32_t volume)
{
    if (volume < 0)
        return 0U;
    if (volume > 65535)
        return 65535U;
    return (uint32_t)volume;
}

static float audioplay_spotify_volume_to_scalar(uint32_t volume)
{
    if (volume > 65535U)
        volume = 65535U;

    return (float)volume / 65535.0f;
}

int audioplay_set_spotify_volume(audioplay_ctx* ctx, int32_t spotify_volume)
{
    if (ctx == NULL)
        return -1;

    uint32_t clamped = audioplay_clamp_spotify_volume_i32(spotify_volume);
    float scalar = audioplay_spotify_volume_to_scalar(clamped);

    ctx->spotify_volume = clamped;
    ctx->volume_scalar = scalar;

    /* F24: Spotify Connect volume is 0..65535. AudioRenderer voices use a
     * float gain, so keep this app-local instead of changing the Switch global
     * master volume. The current voice and future voices both use this gain. */
    audrvVoiceSetVolume(&ctx->audrv, 0, scalar);

    Result res;
    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
    {
        log_error(
            "[AUDIOPLAY] F24 failed to apply local volume: spotify=%u scalar=%.3f res=%04X\n",
            clamped,
            (double)scalar,
            res
        );
        return -1;
    }

    log_info(
        "[AUDIOPLAY] F24 applied local Switch volume: spotify=%u scalar=%.3f\n",
        clamped,
        (double)scalar
    );

    return 0;
}

uint32_t audioplay_get_spotify_volume(audioplay_ctx* ctx)
{
    return ctx != NULL ? ctx->spotify_volume : 0U;
}

float audioplay_get_volume_scalar(audioplay_ctx* ctx)
{
    return ctx != NULL ? ctx->volume_scalar : 0.0f;
}

static int audioplay_estimate_seek_prefetch_blocks_for_ms(int64_t target_ms)
{
    if (target_ms <= 15000)
        return AUDIOFETCH_DEFAULT_FETCH_BLOCKS;

    /* F30: Still not true Ogg/Vorbis byte seeking. The improvement is to make
     * the existing decode/discard seek path receive a much larger contiguous
     * AP range before it starts draining PCM. This avoids the worst
     * fetch/decode/fetch/decode stalls while keeping AES-CTR and Ogg parsing
     * exactly on the existing from-byte-zero path.
     *
     * 30 bytes/ms is intentionally a bit generous for Vorbis-in-Ogg at common
     * Spotify bitrates, and the 1MiB tail gives the decoder room for container
     * overhead and the first audible packets after the target. */
    int64_t estimated_bytes = target_ms * 30 + (1024 * 1024);
    int64_t min_bytes = AUDIOFETCH_DEFAULT_FETCH_BYTES;
    int64_t max_bytes = AUDIOFETCH_SEEK_PREFETCH_MAX_BYTES;

    if (estimated_bytes < min_bytes)
        estimated_bytes = min_bytes;
    if (estimated_bytes > max_bytes)
        estimated_bytes = max_bytes;

    int blocks = (int)((estimated_bytes + FETCH_BLOCK_SIZE - 1) / FETCH_BLOCK_SIZE);
    if (blocks < AUDIOFETCH_DEFAULT_FETCH_BLOCKS)
        blocks = AUDIOFETCH_DEFAULT_FETCH_BLOCKS;
    if (blocks > AUDIOFETCH_SEEK_PREFETCH_MAX_BLOCKS)
        blocks = AUDIOFETCH_SEEK_PREFETCH_MAX_BLOCKS;

    return blocks;
}

static int audioplay_estimate_seek_prefetch_blocks(int64_t start_position_ms)
{
    return audioplay_estimate_seek_prefetch_blocks_for_ms(start_position_ms);
}

static int audioplay_refill_blocks_for_track(audioplay_track* track)
{
    if (
        track != NULL &&
        !track->reached_requested_start_position &&
        track->requested_start_position_ms > 15000
    )
    {
        int64_t remaining_ms = track->requested_start_position_ms - track->decoded_position_ms;
        if (remaining_ms < 15000)
            remaining_ms = 15000;
        return audioplay_estimate_seek_prefetch_blocks_for_ms(remaining_ms);
    }

    return AUDIOFETCH_DEFAULT_FETCH_BLOCKS;
}

void audioplay_stop_all(audioplay_ctx* ctx)
{
    if (ctx == NULL)
        return;

    log_info("[AUDIOPLAY] F18 stopping all active audio tracks before switching.\n");

    ctx->playback_generation++;
    if (ctx->playback_generation == 0)
        ctx->playback_generation = 1;

    audrvVoiceStop(&ctx->audrv, 0);

    audioplay_track* track = ctx->tracks;
    ctx->tracks = NULL;

    while (track != NULL)
    {
        audioplay_track* next = track->next;
        track->next = NULL;
        track->is_abandoned = true;
        track->is_playing = false;
        track->is_ending = true;
        audioplay_free_sampiles(track);

        if (!track->is_busy)
            audioplay_free_track_shell(track);
        /* If the fetch/audio-key request is still alive, keep the track shell
         * as the callback state. The handlers below ignore abandoned tracks and
         * free the shell when the request ends, avoiding a use-after-free while
         * still preventing old decoded samples from reaching the speaker. */

        track = next;
    }

    audioplay_reset_wavebufs(ctx);

    Result res;
    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
        log_error("[AUDIOPLAY] F18 failed to update AudioDriver after stop: %04X\n", res);
}

int audioplay_audiofetch_header_handler(audiofetch_ctx* audiofetch, audiofetch_request* req, vorbis_info info, void* _track)
{
    audioplay_track* track = _track;
    if (track == NULL || track->is_abandoned || track->generation != track->ctx->playback_generation)
    {
        log_info("[AUDIOPLAY] Ignoring headers for abandoned F18 audio track.\n");
        return 0;
    }

    track->has_info = true;
    track->info = info;

    log_info("[AUDIOPLAY] Received headers! ch: %d, sr: %ld\n", info.channels, info.rate);   
    return 0;
}

int audioplay_audiofetch_frame_handler(audiofetch_ctx* audiofetch, audiofetch_request* req, float** samples, int count, int channels, bool is_eos, void* _track)
{
    if (count == 0) // if PCM frame is empty, don't bother
        return count;

    audioplay_track* track = _track;

    if (track == NULL || track->is_abandoned || track->generation != track->ctx->playback_generation)
        return count;

    int skip_frames = 0;
    int commit_frames = count;

    if (
        !track->reached_requested_start_position &&
        track->requested_start_position_ms > 0 &&
        track->has_info &&
        track->info.rate > 0
    )
    {
        int64_t frame_start_ms = track->decoded_position_ms;
        int64_t frame_duration_ms = ((int64_t)count * 1000) / track->info.rate;
        if (frame_duration_ms <= 0)
            frame_duration_ms = 1;
        int64_t frame_end_ms = frame_start_ms + frame_duration_ms;

        if (track->requested_start_position_ms >= frame_end_ms)
        {
            track->decoded_position_ms = frame_end_ms;
            if (is_eos)
                track->is_ending = true;
            return count;
        }

        if (track->requested_start_position_ms > frame_start_ms)
        {
            int64_t delta_ms = track->requested_start_position_ms - frame_start_ms;
            skip_frames = (int)((delta_ms * track->info.rate + 999) / 1000);
            if (skip_frames < 0)
                skip_frames = 0;
            if (skip_frames > count)
                skip_frames = count;
        }

        commit_frames = count - skip_frames;
        track->reached_requested_start_position = true;
        track->ctx->seek_ready_events_pending += 1;
        log_info(
            "[AUDIOPLAY] F20 local decode reached requested start/seek position: requested_ms=%lld decoded_ms=%lld skip_frames=%d commit_frames=%d\n",
            (long long)track->requested_start_position_ms,
            (long long)frame_start_ms,
            skip_frames,
            commit_frames
        );
    }

    if (track->has_info && track->info.rate > 0)
    {
        int64_t frame_duration_ms = ((int64_t)count * 1000) / track->info.rate;
        if (frame_duration_ms <= 0)
            frame_duration_ms = 1;
        track->decoded_position_ms += frame_duration_ms;
    }

    if (commit_frames <= 0)
    {
        if (is_eos)
            track->is_ending = true;
        return count;
    }

    audioplay_sampile* pile = malloc(sizeof(audioplay_sampile));
    if (pile == NULL)
    {
        log_error("[AUDIOPLAY] Failed to allocate sampile struct!\n");
        return -1;
    }

    pile->buf = malloc(commit_frames * channels * sizeof(uint16_t));
    if (pile->buf == NULL)
    {
        log_error("[AUDIOPLAY] Failed to allocate sampile buffer!\n");
        free(pile);
        return -1;
    }

    pile->samples = commit_frames * channels;
    pile->next = NULL;

    for (int i = 0; i < commit_frames; i++)
    {
        int source_i = i + skip_frames;
        for (int c = 0; c < channels; c++)
        {
            float f = samples[c][source_i];
            f = f * 32768;
            if(f > 32767) f = 32767;
            if(f < -32768) f = -32768;
            pile->buf[i * channels + c] = (int16_t)f;
        }
    }

    if (track->sampiles == NULL)
        track->sampiles = pile;
    else
    {
        audioplay_sampile* last_pile = track->sampiles;
        while (last_pile->next != NULL)
            last_pile = last_pile->next;
        
        last_pile->next = pile;
    }

    if (is_eos)
        track->is_ending = true;

    return count;
}

int audioplay_audiofetch_end_handler(audiofetch_ctx* audiofetch, audiofetch_request* req, void* _track)
{
    audioplay_track* track = _track;

    log_info("[AUDIOPLAY] Request ended.\n");

    if (track == NULL)
        return 0;

    track->is_busy = false;

    if (!track->has_info && !track->is_playing)
    {
        /* F18b: this usually means the audio-key request failed before any
         * Vorbis headers arrived. Keep the app alive; audioplay_update() will
         * unlink and free this silent track shell from the active list. */
        track->is_ending = true;
        log_warn("[AUDIOPLAY] F18b audio request ended before headers; dropping silent pending track.\n");
    }

    if (track->is_abandoned || track->generation != track->ctx->playback_generation)
    {
        log_info("[AUDIOPLAY] F18 freeing abandoned audio track shell after request end.\n");
        audioplay_free_track_shell(track);
    }

    return 0;
}

int audioplay_consume_finished_track_event(audioplay_ctx* ctx)
{
    if (ctx == NULL || ctx->finished_tracks_pending == 0)
        return 0;

    ctx->finished_tracks_pending -= 1;
    return 1;
}

int audioplay_consume_seek_ready_event(audioplay_ctx* ctx)
{
    if (ctx == NULL || ctx->seek_ready_events_pending == 0)
        return 0;

    ctx->seek_ready_events_pending -= 1;
    return 1;
}

bool audioplay_is_seek_drain_pending(audioplay_ctx* ctx)
{
    if (ctx == NULL)
        return false;

    for (audioplay_track* track = ctx->tracks; track != NULL; track = track->next)
    {
        if (
            !track->is_abandoned &&
            !track->reached_requested_start_position &&
            track->requested_start_position_ms > 0
        )
        {
            return true;
        }
    }

    return false;
}

int audioplay_track_create(audioplay_ctx* ctx, spotify_id track_id, spotify_file_id file_id, int64_t start_position_ms)
{
    audioplay_track* track = malloc(sizeof(audioplay_track));
    track->ctx = ctx;
    track->track_id = track_id;
    track->file_id = file_id;
    track->has_info = false;
    track->is_busy = true;
    track->is_playing = false;
    track->is_ending = false;
    track->is_abandoned = false;
    track->generation = ctx->playback_generation;
    if (start_position_ms < 0)
        start_position_ms = 0;
    track->requested_start_position_ms = start_position_ms;
    track->decoded_position_ms = 0;
    track->reached_requested_start_position = start_position_ms == 0;
    track->sampiles = NULL;
    track->next = NULL;

    log_info(
        "[AUDIOPLAY] F20 creating track with requested local start position: %lld ms\n",
        (long long)track->requested_start_position_ms
    );

    int initial_fetch_blocks = audioplay_estimate_seek_prefetch_blocks(start_position_ms);
    if (initial_fetch_blocks > AUDIOFETCH_DEFAULT_FETCH_BLOCKS)
    {
        log_info(
            "[AUDIOPLAY] F30 using larger seek prefetch: start_position_ms=%lld blocks=%d bytes=%d\n",
            (long long)start_position_ms,
            initial_fetch_blocks,
            initial_fetch_blocks * FETCH_BLOCK_SIZE
        );
    }

    audiofetch_request* req = audiofetch_create_with_initial_fetch_blocks(ctx->audiofetch, track_id, file_id, initial_fetch_blocks, audioplay_audiofetch_end_handler, audioplay_audiofetch_header_handler, audioplay_audiofetch_frame_handler, track);
    if (req == NULL)
    {
        log_error("[AUDIOPLAY] failed to create audiofetch request :(\n");
        free(track);
        return -1;
    }
    track->req = req;

    if (ctx->tracks == NULL)
        ctx->tracks = track;
    else
    {
        audioplay_track* last_track = ctx->tracks;
        while (last_track->next != NULL)
            last_track = last_track->next;
        
        last_track->next = track;
    }

    return 0;
}

int audioplay_update(audioplay_ctx* ctx)
{
    audioplay_track* track = ctx->tracks;
    if (track == NULL)
        return 0;

    if (ctx->is_paused)
    {
        /* F23: do not start voices, add more wavebufs, or request more PCM
         * while Spotify has paused the device. Pending fetch callbacks may
         * still append decoded samples; they will be consumed after resume. */
        Result paused_res;
        if (R_FAILED((paused_res = audrvUpdate(&ctx->audrv))))
        {
            log_error("[AUDIOPLAY] F23 failed to update AudioDriver while paused: %04X\n", paused_res);
            return -1;
        }
        return 0;
    }

    if (!track->is_playing)
    {
        if (!track->has_info)
        {
            if (!track->is_busy && track->is_ending)
            {
                log_warn("[AUDIOPLAY] F18b removing failed pending track before voice start.\n");
                ctx->tracks = track->next;
                track->next = NULL;
                audioplay_free_track_shell(track);
                goto skip;
            }
            return 0;
        }

        if (!audrvVoiceInit(&ctx->audrv, 0, track->info.channels, PcmFormat_Int16, track->info.rate))
        {
            log_error("[AUDIOPLAY] failed to initialize voice\n");
            return -1;
        }

        audrvVoiceSetDestinationMix(&ctx->audrv, 0, AUDREN_FINAL_MIX_ID);
        audrvVoiceSetVolume(&ctx->audrv, 0, ctx->volume_scalar);

        if (track->info.channels == 1)
        {
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 1.0f, 0, 0);
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 1.0f, 0, 1);
        }
        else
        {
            if (track->info.channels > 2)
                log_warn("[AUDIOPLAY] Track has more than 2 channels, ignoring the rest.\n");
            
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 1.0f, 0, 0);
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 0.0f, 0, 1);
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 0.0f, 1, 0);
            audrvVoiceSetMixFactor(&ctx->audrv, 0, 1.0f, 1, 1);
        }

        audrvVoiceStart(&ctx->audrv, 0);
        log_info(
            "[AUDIOPLAY] Started voice! F24 volume spotify=%u scalar=%.3f\n",
            ctx->spotify_volume,
            (double)ctx->volume_scalar
        );

        track->is_playing = true;        
    }
    else
    {
        int curwb = -1;
        bool all_wavebufs_free = true;

        for (int i = 0; i < AUDIOPLAY_WAVEBUF_COUNT; i++)
        {
            if (ctx->wavebufs[i].state == AudioDriverWaveBufState_Free || ctx->wavebufs[i].state == AudioDriverWaveBufState_Done)
            {
                if (curwb == -1)
                    curwb = i;
            }
            else
            {
                all_wavebufs_free = false;
            }
        }


        if (track->is_ending && all_wavebufs_free && track->sampiles == NULL)
        {
            audrvVoiceStop(&ctx->audrv, 0);
            ctx->tracks = track->next;
            ctx->finished_tracks_pending += 1;
            log_info(
                "[AUDIOPLAY] F25 detected completed local track. pending_finished=%u\n",
                ctx->finished_tracks_pending
            );
            audioplay_free_track_shell(track);
            goto skip;
        }

        if (track->is_ending && all_wavebufs_free && track->sampiles != NULL)
        {
            log_info(
                "[AUDIOPLAY] F28 end marker reached but decoded samples remain queued; delaying auto-advance.\n"
            );
        }
        
        if (curwb == -1)
        {
            if (!audrvVoiceIsPlaying(&ctx->audrv, 0))
            {
                audrvVoiceStart(&ctx->audrv, 0);
                log_warn("[AUDIOPLAY] Voice wasn't playing! Restarted.\n");
            }
        }
        else if (!track->is_busy)
        {
            uint16_t* curbuf = (ctx->mempool_ptr + ctx->wavebufs[curwb].start_sample_offset * sizeof(uint16_t));
            int max_sample_count = AUDIOPLAY_WAVEBUF_DEF_LEN * AUDIOPLAY_WAVEBUF_DEF_RATE * AUDIOPLAY_WAVEBUF_DEF_CHANNELS;
            size_t curbuf_max_len = max_sample_count * sizeof(uint16_t);
            
            int sample_cnt = 0;
            audioplay_sampile* pile = track->sampiles;
            int piles_consumed = 0;

            if (pile == NULL)
                goto skip_but_check;
            
            memset(curbuf, 0, curbuf_max_len);
            
            while (pile != NULL && sample_cnt < max_sample_count)
            {
                audioplay_sampile* next = pile->next;

                if (pile->buf == NULL)
                {
                    pile = next;
                    continue;
                }

                int remaining_samples = max_sample_count - sample_cnt;
                int committing_samples = pile->samples;
                if (pile->samples > remaining_samples)
                    committing_samples = remaining_samples;
                
                for (int i = 0; i < committing_samples; i++)
                    curbuf[sample_cnt + i] = pile->buf[i];

                if (committing_samples < pile->samples) // if we weren't able to utilize the entirity of the pile
                {
                    // TODO: figure out why this is kinda busted (crunchy audio)
                    // copy remaining samples to the beginning of the pile buffer
                    memcpy(pile->buf, (pile->buf + (committing_samples * sizeof(uint16_t))), (pile->samples - committing_samples) * sizeof(uint16_t));
                    // remove used sample count
                    pile->samples -= committing_samples;
                }
                else
                {
                    free(pile->buf);
                    free(pile);
                    track->sampiles = next;
                }

                sample_cnt += committing_samples;
                pile = next;
                piles_consumed++;
            }

            log_info("[AUDIOPLAY] Consumed %d piles!\n", piles_consumed);

            ctx->wavebufs[curwb].end_sample_offset = ctx->wavebufs[curwb].start_sample_offset + (sample_cnt / AUDIOPLAY_WAVEBUF_DEF_CHANNELS);
            armDCacheFlush(curbuf, sample_cnt * sizeof(uint16_t));

            audrvVoiceAddWaveBuf(&ctx->audrv, 0, &ctx->wavebufs[curwb]);
        }

skip_but_check:
        if (!track->is_busy && !track->is_ending)
        {
            int total_samples = 0;
            audioplay_sampile* pile = track->sampiles;
            while (pile != NULL)
            {
                total_samples += pile->samples;
                pile = pile->next;
            }

            if (total_samples < AUDIOPLAY_LOW_SAMPLE_THRESHOLD)
            {
                log_warn("[AUDIOPLAY] Sampile too small, requesting more... (%d)\n", total_samples);
                track->is_busy = true;
                int refill_blocks = audioplay_refill_blocks_for_track(track);
                if (refill_blocks > AUDIOFETCH_DEFAULT_FETCH_BLOCKS)
                {
                    log_info(
                        "[AUDIOPLAY] F30 using larger seek refill: requested_ms=%lld decoded_ms=%lld blocks=%d bytes=%d\n",
                        (long long)track->requested_start_position_ms,
                        (long long)track->decoded_position_ms,
                        refill_blocks,
                        refill_blocks * FETCH_BLOCK_SIZE
                    );
                }
                audiofetch_fetch(track->req, refill_blocks);
            }
        }
    }

skip:
    Result res;
    if (R_FAILED((res = audrvUpdate(&ctx->audrv))))
    {
        log_error("[AUDIOPLAY] failed to update AudioDriver: %04X\n", res);
        return -1;
    }

    return 0;
}

void audioplay_destroy(audioplay_ctx* ctx)
{
    audioplay_stop_all(ctx);

    audrvMemPoolDetach(&ctx->audrv, ctx->mempool_id);
    audrvMemPoolRemove(&ctx->audrv, ctx->mempool_id);
    audrvClose(&ctx->audrv);
    free(ctx);
}

void audioplay_svc_cleanup()
{
    audrenExit();
}
