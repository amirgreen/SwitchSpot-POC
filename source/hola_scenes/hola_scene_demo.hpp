#pragma once

#include "../hola/hola.hpp"
#include "../hola/hola_text.hpp"
#include "../hola/hola_input.hpp"
#include "../hola/hola_button.hpp"
#include "../hola/hola_fonts.hpp"
#include "../hola/hola_util.hpp"

#include <SDL2/SDL_image.h>
#include <switch.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C"
{
    #include "../spotifymgr.h"
}

class HolaSceneDemo : public HolaStaticElement {
    public:
        int onInteract(HolaInteraction e)
        {
            if (isGamepadBackInteraction(e))
                return onBackPressed();

            if (queueOverlayVisible)
            {
                if (e.type == HOLA_INTERACTION_TOUCH)
                    return onQueueTouchDown(e.pos);

                if (e.type == HOLA_INTERACTION_TOUCH_MOVE)
                    return onQueueTouchMove(e.pos);

                if (e.type == HOLA_INTERACTION_TOUCH_UP)
                    return onQueueTouchUp(e.pos);

                if (hola_coords_inside_rect(e.pos, getQueueOverlayRect()))
                    return 1;
            }

            if (playlistOverlayVisible)
            {
                if (!playlistTrackMode)
                {
                    if (e.type == HOLA_INTERACTION_TOUCH)
                        return onPlaylistLibraryTouchDown(e.pos);

                    if (e.type == HOLA_INTERACTION_TOUCH_MOVE)
                        return onPlaylistLibraryTouchMove(e.pos);

                    if (e.type == HOLA_INTERACTION_TOUCH_UP)
                        return onPlaylistLibraryTouchUp(e.pos);

                    return 1;
                }

                if (e.type == HOLA_INTERACTION_TOUCH)
                    return onPlaylistTouchDown(e.pos);

                if (e.type == HOLA_INTERACTION_TOUCH_MOVE)
                    return onPlaylistTouchMove(e.pos);

                if (e.type == HOLA_INTERACTION_TOUCH_UP)
                    return onPlaylistTouchUp(e.pos);

                if (hola_coords_inside_rect(e.pos, getPlaylistOverlayRect()))
                    return 1;
            }

            if (e.type != HOLA_INTERACTION_TOUCH && e.type != HOLA_INTERACTION_BUTTON)
                return 0;

            if (hola_coords_inside_rect(e.pos, getPlaylistButtonRect()))
                return onPlaylistPressed();
            if (hola_coords_inside_rect(e.pos, getShuffleButtonRect()))
                return onShufflePressed();
            if (hola_coords_inside_rect(e.pos, getPrevButtonRect()))
                return onPrevPressed();
            if (hola_coords_inside_rect(e.pos, getPlayPauseButtonRect()))
                return onPlayPausePressed();
            if (hola_coords_inside_rect(e.pos, getNextButtonRect()))
                return onNextPressed();
            if (hola_coords_inside_rect(e.pos, getQueueButtonRect()))
                return onQueuePressed();
            if (hola_coords_inside_rect(e.pos, getRepeatButtonRect()))
                return onRepeatPressed();

            return 0;
        }

        int render(SDL_Renderer* renderer)
        {
            HOLA_RENDER_CLEAR(14, 14, 14);

            const spotifymgr_now_playing_info* info = spotifymgr_get_now_playing();

            refreshCoverTexture(renderer, info);

            if (playlistOverlayVisible)
            {
                updatePlaylistOverlayText(info);
                if (!playlistTrackMode)
                {
                    updateProgressLabels(info);
                    refreshControllerGradientColors();
                    return renderPlaylistLibraryView(renderer, info);
                }
            }

            if (info != NULL && info->available)
            {
                if (info->is_buffering)
                    nowPlayingLabel.setContent((char*)"Buffering...");
                else if (info->is_playing)
                    nowPlayingLabel.setContent((char*)"Playing");
                else
                    nowPlayingLabel.setContent((char*)"Paused");

                bool titleHebrew = prepareDisplayText(
                    info->title != NULL ? info->title : "",
                    titleDisplay,
                    sizeof(titleDisplay)
                );
                bool artistHebrew = prepareDisplayText(
                    info->artist != NULL ? info->artist : "",
                    artistDisplay,
                    sizeof(artistDisplay)
                );
                bool albumHebrew = prepareDisplayText(
                    info->album != NULL ? info->album : "",
                    albumDisplay,
                    sizeof(albumDisplay)
                );

                titleText.setFont(titleHebrew ? font_hebrew_title : font_title);
                artistText.setFont(artistHebrew ? font_hebrew_regular : font_regular);
                albumText.setFont(albumHebrew ? font_hebrew_regular : font_regular);

                titleText.setContent(titleDisplay);
                artistText.setContent(artistDisplay);
                albumText.setContent(albumDisplay);
            }
            else
            {
                nowPlayingLabel.setContent((char*)"No track selected yet");
                titleText.setFont(font_title);
                artistText.setFont(font_regular);
                albumText.setFont(font_regular);
                titleText.setContent((char*)"");
                artistText.setContent((char*)"");
                albumText.setContent((char*)"");
            }

            if (coverTexture != NULL)
            {
                SDL_Rect coverRect = {
                    750,
                    70,
                    420,
                    420
                };

                SDL_RenderCopy(renderer, coverTexture, NULL, &coverRect);
            }
            else
            {
                if (roundedBoxRGBA(
                    renderer,
                    750, 70,
                    1170, 490,
                    34,
                    32, 32, 32, 255
                ) < 0)
                    return -1;
            }

            updateProgressLabels(info);
            refreshControllerGradientColors();

            HOLA_RENDER_PT(nowPlayingLabel);
            HOLA_RENDER_PT(titleText);
            HOLA_RENDER_PT(artistText);
            HOLA_RENDER_PT(albumText);

            if (renderProgressBar(renderer, info) < 0)
                return -1;

            HOLA_RENDER_PT(currentTimeText);
            HOLA_RENDER_PT(durationTimeText);

            if (renderTransportControls(renderer, info) < 0)
                return -1;

            if (queueOverlayVisible)
            {
                if (renderQueueOverlay(renderer, info) < 0)
                    return -1;
            }

            if (playlistOverlayVisible)
            {
                if (renderPlaylistOverlay(renderer, info) < 0)
                    return -1;
            }

            return 0;
        }

        HolaSceneDemo(HolaRect rect) : HolaStaticElement(rect)
        {
            titleText.setMaxSize((HolaDimensions){ 1700, 80 });
            artistText.setMaxSize((HolaDimensions){ 1700, 55 });
            albumText.setMaxSize((HolaDimensions){ 1700, 55 });
        }

        ~HolaSceneDemo()
        {
            if (coverTexture != NULL)
            {
                SDL_DestroyTexture(coverTexture);
                coverTexture = NULL;
            }

            for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
            {
                if (queueCoverTexture[i] != NULL)
                {
                    SDL_DestroyTexture(queueCoverTexture[i]);
                    queueCoverTexture[i] = NULL;
                }
            }

            for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_BROWSER_MAX; ++i)
            {
                if (playlistBrowserCoverTexture[i] != NULL)
                {
                    SDL_DestroyTexture(playlistBrowserCoverTexture[i]);
                    playlistBrowserCoverTexture[i] = NULL;
                }
            }

            for (size_t i = 0; i < SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX; ++i)
            {
                if (playlistTrackCoverTexture[i] != NULL)
                {
                    SDL_DestroyTexture(playlistTrackCoverTexture[i]);
                    playlistTrackCoverTexture[i] = NULL;
                }
            }
        }

    protected:
        TTF_Font* font_title = hola_get_font_pile().sans_bold48;
        TTF_Font* font_regular = hola_get_font_pile().sans_regular36;
        TTF_Font* font_bold = hola_get_font_pile().sans_bold36;
        TTF_Font* font_hebrew_title = hola_get_font_pile().sans_hebrew_bold48;
        TTF_Font* font_hebrew_regular = hola_get_font_pile().sans_hebrew_regular36;

        char titleDisplay[512] = {0};
        char artistDisplay[512] = {0};
        char albumDisplay[512] = {0};
        char playlistLibraryTitleDisplay[SPOTIFYMGR_PLAYLIST_NAME_MAX + 32] = {0};
        char playlistLibraryMiniTitleDisplay[512] = {0};
        char playlistLibraryMiniArtistDisplay[512] = {0};

        SDL_Texture* coverTexture = NULL;
        uint32_t loadedCoverRevision = 0;

        SDL_Texture* queueCoverTexture[CONNECT_STATE_QUEUE_PREVIEW_MAX] = { NULL };
        uint32_t loadedQueueCoverRevision[CONNECT_STATE_QUEUE_PREVIEW_MAX] = { 0 };
        char loadedQueueCoverUri[CONNECT_STATE_QUEUE_PREVIEW_MAX][CONNECT_STATE_QUEUE_PREVIEW_URI_MAX] = {{0}};

        SDL_Texture* playlistBrowserCoverTexture[SPOTIFYMGR_PLAYLIST_BROWSER_MAX] = { NULL };
        uint32_t loadedPlaylistBrowserCoverRevision[SPOTIFYMGR_PLAYLIST_BROWSER_MAX] = { 0 };
        char loadedPlaylistBrowserCoverUri[SPOTIFYMGR_PLAYLIST_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_URI_MAX] = {{0}};

        SDL_Texture* playlistTrackCoverTexture[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX] = { NULL };
        uint32_t loadedPlaylistTrackCoverRevision[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX] = { 0 };
        char loadedPlaylistTrackCoverUri[SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX][SPOTIFYMGR_PLAYLIST_TRACK_URI_MAX] = {{0}};
        bool playlistTrackMode = false;


        static bool isHebrewCodepoint(uint32_t cp)
        {
            return (cp >= 0x0590 && cp <= 0x05FF) ||
                   (cp >= 0xFB1D && cp <= 0xFB4F);
        }

        static int utf8DecodeOne(const char* s, size_t len, size_t* offset, uint32_t* outCp)
        {
            if (s == NULL || offset == NULL || outCp == NULL || *offset >= len)
                return -1;

            const unsigned char c0 = (unsigned char)s[*offset];

            if (c0 < 0x80)
            {
                *outCp = c0;
                (*offset)++;
                return 0;
            }

            if ((c0 & 0xE0) == 0xC0 && *offset + 1 < len)
            {
                const unsigned char c1 = (unsigned char)s[*offset + 1];
                if ((c1 & 0xC0) == 0x80)
                {
                    *outCp = ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(c1 & 0x3F);
                    *offset += 2;
                    return 0;
                }
            }

            if ((c0 & 0xF0) == 0xE0 && *offset + 2 < len)
            {
                const unsigned char c1 = (unsigned char)s[*offset + 1];
                const unsigned char c2 = (unsigned char)s[*offset + 2];
                if (((c1 & 0xC0) == 0x80) && ((c2 & 0xC0) == 0x80))
                {
                    *outCp = ((uint32_t)(c0 & 0x0F) << 12) |
                             ((uint32_t)(c1 & 0x3F) << 6) |
                             (uint32_t)(c2 & 0x3F);
                    *offset += 3;
                    return 0;
                }
            }

            if ((c0 & 0xF8) == 0xF0 && *offset + 3 < len)
            {
                const unsigned char c1 = (unsigned char)s[*offset + 1];
                const unsigned char c2 = (unsigned char)s[*offset + 2];
                const unsigned char c3 = (unsigned char)s[*offset + 3];
                if (((c1 & 0xC0) == 0x80) && ((c2 & 0xC0) == 0x80) && ((c3 & 0xC0) == 0x80))
                {
                    *outCp = ((uint32_t)(c0 & 0x07) << 18) |
                             ((uint32_t)(c1 & 0x3F) << 12) |
                             ((uint32_t)(c2 & 0x3F) << 6) |
                             (uint32_t)(c3 & 0x3F);
                    *offset += 4;
                    return 0;
                }
            }

            *outCp = c0;
            (*offset)++;
            return -1;
        }

        static size_t utf8EncodeOne(uint32_t cp, char* out, size_t outCap)
        {
            if (out == NULL || outCap == 0)
                return 0;

            if (cp < 0x80)
            {
                if (outCap < 1)
                    return 0;
                out[0] = (char)cp;
                return 1;
            }

            if (cp < 0x800)
            {
                if (outCap < 2)
                    return 0;
                out[0] = (char)(0xC0 | ((cp >> 6) & 0x1F));
                out[1] = (char)(0x80 | (cp & 0x3F));
                return 2;
            }

            if (cp < 0x10000)
            {
                if (outCap < 3)
                    return 0;
                out[0] = (char)(0xE0 | ((cp >> 12) & 0x0F));
                out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[2] = (char)(0x80 | (cp & 0x3F));
                return 3;
            }

            if (cp <= 0x10FFFF)
            {
                if (outCap < 4)
                    return 0;
                out[0] = (char)(0xF0 | ((cp >> 18) & 0x07));
                out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[3] = (char)(0x80 | (cp & 0x3F));
                return 4;
            }

            return 0;
        }

        static bool prepareDisplayText(const char* src, char* dst, size_t dstCap)
        {
            if (dst == NULL || dstCap == 0)
                return false;

            dst[0] = '\0';

            if (src == NULL)
                return false;

            const size_t srcLen = strlen(src);
            uint32_t cps[256];
            size_t cpsCount = 0;
            bool hasHebrew = false;
            size_t offset = 0;

            while (offset < srcLen && cpsCount < (sizeof(cps) / sizeof(cps[0])))
            {
                uint32_t cp = 0;
                utf8DecodeOne(src, srcLen, &offset, &cp);
                if (isHebrewCodepoint(cp))
                    hasHebrew = true;
                cps[cpsCount++] = cp;
            }

            if (!hasHebrew)
            {
                strncpy(dst, src, dstCap - 1);
                dst[dstCap - 1] = '\0';
                return false;
            }

            size_t outOffset = 0;
            for (size_t i = cpsCount; i > 0; i--)
            {
                const size_t written = utf8EncodeOne(
                    cps[i - 1],
                    dst + outOffset,
                    dstCap - 1 - outOffset
                );
                if (written == 0)
                    break;
                outOffset += written;
            }

            dst[outOffset] = '\0';
            return true;
        }

        void refreshCoverTexture(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            if (info == NULL)
                return;

            if (loadedCoverRevision == info->cover_revision)
                return;

            loadedCoverRevision = info->cover_revision;

            if (coverTexture != NULL)
            {
                SDL_DestroyTexture(coverTexture);
                coverTexture = NULL;
            }

            if (
                !info->cover_available ||
                info->cover_data == NULL ||
                info->cover_size == 0
            )
            {
                return;
            }

            SDL_RWops* rw = SDL_RWFromConstMem(
                info->cover_data,
                (int)info->cover_size
            );

            if (rw == NULL)
            {
                log_error("[COVER] SDL_RWFromConstMem failed: %s\n", SDL_GetError());
                return;
            }

            SDL_Surface* surface = IMG_Load_RW(rw, 1);

            if (surface == NULL)
            {
                log_error("[COVER] IMG_Load_RW failed: %s\n", IMG_GetError());
                return;
            }

            coverTexture = SDL_CreateTextureFromSurface(renderer, surface);
            SDL_FreeSurface(surface);

            if (coverTexture == NULL)
            {
                log_error("[COVER] SDL_CreateTextureFromSurface failed: %s\n", SDL_GetError());
                return;
            }

            log_info("[COVER] Album art texture created successfully.\n");
        }

        void refreshQueueCoverTexture(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info,
            size_t index
        )
        {
            if (index >= CONNECT_STATE_QUEUE_PREVIEW_MAX)
                return;

            const char* uri = "";
            uint32_t revision = 0;
            const uint8_t* data = NULL;
            size_t size = 0;
            bool hasCover = false;

            if (
                info != NULL &&
                info->queue_preview_available &&
                index < info->queue_preview_count
            )
            {
                uri = info->queue_preview_uri[index];
                revision = info->queue_preview_cover_revision[index];
                data = info->queue_preview_cover_data[index];
                size = info->queue_preview_cover_size[index];
                hasCover =
                    info->queue_preview_metadata_available[index] &&
                    data != NULL &&
                    size > 0;
            }

            if (
                strcmp(loadedQueueCoverUri[index], uri) == 0 &&
                loadedQueueCoverRevision[index] == revision
            )
            {
                return;
            }

            snprintf(loadedQueueCoverUri[index], sizeof(loadedQueueCoverUri[index]), "%s", uri);
            loadedQueueCoverRevision[index] = revision;

            if (queueCoverTexture[index] != NULL)
            {
                SDL_DestroyTexture(queueCoverTexture[index]);
                queueCoverTexture[index] = NULL;
            }

            if (!hasCover)
                return;

            SDL_RWops* rw = SDL_RWFromConstMem(data, (int)size);
            if (rw == NULL)
            {
                log_error("[QUEUE UI] F40 SDL_RWFromConstMem failed: %s\n", SDL_GetError());
                return;
            }

            SDL_Surface* surface = IMG_Load_RW(rw, 1);
            if (surface == NULL)
            {
                log_error("[QUEUE UI] F40 IMG_Load_RW failed: %s\n", IMG_GetError());
                return;
            }

            queueCoverTexture[index] = SDL_CreateTextureFromSurface(renderer, surface);
            SDL_FreeSurface(surface);

            if (queueCoverTexture[index] == NULL)
                log_error("[QUEUE UI] F40 SDL_CreateTextureFromSurface failed: %s\n", SDL_GetError());
        }

        void refreshPlaylistBrowserCoverTexture(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info,
            size_t index
        )
        {
            if (index >= SPOTIFYMGR_PLAYLIST_BROWSER_MAX)
                return;

            const char* uri = "";
            uint32_t revision = 0;
            const uint8_t* data = NULL;
            size_t size = 0;
            bool hasCover = false;

            if (
                info != NULL &&
                info->playlist_browser_available &&
                index < info->playlist_browser_count
            )
            {
                uri = info->playlist_browser_uri[index];
                revision = info->playlist_browser_cover_revision[index];
                data = info->playlist_browser_cover_data[index];
                size = info->playlist_browser_cover_size[index];
                hasCover = data != NULL && size > 0;
            }

            if (
                strcmp(loadedPlaylistBrowserCoverUri[index], uri) == 0 &&
                loadedPlaylistBrowserCoverRevision[index] == revision
            )
            {
                return;
            }

            snprintf(loadedPlaylistBrowserCoverUri[index], sizeof(loadedPlaylistBrowserCoverUri[index]), "%s", uri);
            loadedPlaylistBrowserCoverRevision[index] = revision;

            if (playlistBrowserCoverTexture[index] != NULL)
            {
                SDL_DestroyTexture(playlistBrowserCoverTexture[index]);
                playlistBrowserCoverTexture[index] = NULL;
            }

            if (!hasCover)
                return;

            SDL_RWops* rw = SDL_RWFromConstMem(data, (int)size);
            if (rw == NULL)
            {
                log_error("[PLAYLIST UI] F50 browser SDL_RWFromConstMem failed: %s\n", SDL_GetError());
                return;
            }

            SDL_Surface* surface = IMG_Load_RW(rw, 1);
            if (surface == NULL)
            {
                log_error("[PLAYLIST UI] F50 browser IMG_Load_RW failed: %s\n", IMG_GetError());
                return;
            }

            playlistBrowserCoverTexture[index] = SDL_CreateTextureFromSurface(renderer, surface);
            SDL_FreeSurface(surface);

            if (playlistBrowserCoverTexture[index] == NULL)
            {
                log_error("[PLAYLIST UI] F50 browser SDL_CreateTextureFromSurface failed: %s\n", SDL_GetError());
            }
            else
            {
                log_info("[PLAYLIST UI] F54 browser cover texture created for index=%zu size=%zu revision=%u.\n", index, size, revision);
            }
        }

        void refreshPlaylistTrackCoverTexture(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info,
            size_t index
        )
        {
            if (index >= SPOTIFYMGR_PLAYLIST_TRACK_BROWSER_MAX)
                return;

            const char* uri = "";
            uint32_t revision = 0;
            const uint8_t* data = NULL;
            size_t size = 0;
            bool hasCover = false;

            if (
                info != NULL &&
                info->playlist_content_available &&
                index < info->playlist_content_count
            )
            {
                uri = info->playlist_track_uri[index];
                revision = info->playlist_track_cover_revision[index];
                data = info->playlist_track_cover_data[index];
                size = info->playlist_track_cover_size[index];
                hasCover = data != NULL && size > 0;
            }

            if (
                strcmp(loadedPlaylistTrackCoverUri[index], uri) == 0 &&
                loadedPlaylistTrackCoverRevision[index] == revision
            )
            {
                return;
            }

            snprintf(loadedPlaylistTrackCoverUri[index], sizeof(loadedPlaylistTrackCoverUri[index]), "%s", uri);
            loadedPlaylistTrackCoverRevision[index] = revision;

            if (playlistTrackCoverTexture[index] != NULL)
            {
                SDL_DestroyTexture(playlistTrackCoverTexture[index]);
                playlistTrackCoverTexture[index] = NULL;
            }

            if (!hasCover)
                return;

            SDL_RWops* rw = SDL_RWFromConstMem(data, (int)size);
            if (rw == NULL)
            {
                log_error("[PLAYLIST UI] F44 SDL_RWFromConstMem failed: %s\n", SDL_GetError());
                return;
            }

            SDL_Surface* surface = IMG_Load_RW(rw, 1);
            if (surface == NULL)
            {
                log_error("[PLAYLIST UI] F44 IMG_Load_RW failed: %s\n", IMG_GetError());
                return;
            }

            playlistTrackCoverTexture[index] = SDL_CreateTextureFromSurface(renderer, surface);
            SDL_FreeSurface(surface);

            if (playlistTrackCoverTexture[index] == NULL)
                log_error("[PLAYLIST UI] F44 SDL_CreateTextureFromSurface failed: %s\n", SDL_GetError());
        }


        static void formatTime(int64_t ms, char* out, size_t outCap)
        {
            if (out == NULL || outCap == 0)
                return;

            if (ms < 0)
                ms = 0;

            int64_t totalSeconds = ms / 1000;
            int64_t minutes = totalSeconds / 60;
            int64_t seconds = totalSeconds % 60;

            if (minutes > 999)
                minutes = 999;

            snprintf(out, outCap, "%lld:%02lld", (long long)minutes, (long long)seconds);
        }

        void updateProgressLabels(const spotifymgr_now_playing_info* info)
        {
            int64_t position_ms = 0;
            int64_t duration_ms = 0;

            if (info != NULL && info->playback_available)
            {
                position_ms = info->position_ms;
                duration_ms = info->duration_ms;
            }

            formatTime(position_ms, currentTimeDisplay, sizeof(currentTimeDisplay));
            formatTime(duration_ms, durationTimeDisplay, sizeof(durationTimeDisplay));

            currentTimeText.setContent(currentTimeDisplay);
            durationTimeText.setContent(durationTimeDisplay);
        }

        typedef struct UiColor {
            Uint8 r;
            Uint8 g;
            Uint8 b;
            Uint8 a;
        } UiColor;

        static UiColor colorFromNpadRgba(u32 rgba)
        {
            return (UiColor){
                (Uint8)((rgba >> 24) & 0xFF),
                (Uint8)((rgba >> 16) & 0xFF),
                (Uint8)((rgba >> 8) & 0xFF),
                255
            };
        }

        static bool isUsableControllerColor(const HidNpadControllerColor* color)
        {
            return color != NULL && color->main != 0;
        }

        static Uint8 lerpChannel(Uint8 a, Uint8 b, double t)
        {
            const double value = (double)a + ((double)b - (double)a) * t;
            if (value < 0.0)
                return 0;
            if (value > 255.0)
                return 255;
            return (Uint8)(value + 0.5);
        }

        static UiColor lerpColor(UiColor a, UiColor b, double t)
        {
            if (t < 0.0)
                t = 0.0;
            if (t > 1.0)
                t = 1.0;

            return (UiColor){
                lerpChannel(a.r, b.r, t),
                lerpChannel(a.g, b.g, t),
                lerpChannel(a.b, b.b, t),
                255
            };
        }

        static UiColor brightenColor(UiColor color)
        {
            return (UiColor){
                lerpChannel(color.r, 255, 0.35),
                lerpChannel(color.g, 255, 0.35),
                lerpChannel(color.b, 255, 0.35),
                255
            };
        }

        void refreshControllerGradientColors()
        {
            const Uint32 now = SDL_GetTicks();
            if (controllerGradientInitialized && now - lastControllerGradientRefreshMs < 3000)
                return;

            lastControllerGradientRefreshMs = now;

            HidNpadControllerColor left = {0};
            HidNpadControllerColor right = {0};

            Result rc = hidGetNpadControllerColorSplit(HidNpadIdType_No1, &left, &right);
            if (R_FAILED(rc) || !isUsableControllerColor(&left) || !isUsableControllerColor(&right))
                rc = hidGetNpadControllerColorSplit(HidNpadIdType_Handheld, &left, &right);

            if (R_SUCCEEDED(rc) && isUsableControllerColor(&left) && isUsableControllerColor(&right))
            {
                progressGradientLeft = colorFromNpadRgba(left.main);
                progressGradientRight = colorFromNpadRgba(right.main);
                controllerGradientInitialized = true;

                if (lastLoggedLeftColor != left.main || lastLoggedRightColor != right.main)
                {
                    lastLoggedLeftColor = left.main;
                    lastLoggedRightColor = right.main;
                    log_info(
                        "[UI] F34 controller progress gradient colors: left=#%06X right=#%06X\n",
                        (unsigned int)(left.main >> 8),
                        (unsigned int)(right.main >> 8)
                    );
                }
                return;
            }

            HidNpadControllerColor single = {0};
            rc = hidGetNpadControllerColorSingle(HidNpadIdType_No1, &single);
            if (R_FAILED(rc) || !isUsableControllerColor(&single))
                rc = hidGetNpadControllerColorSingle(HidNpadIdType_Handheld, &single);

            if (R_SUCCEEDED(rc) && isUsableControllerColor(&single))
            {
                progressGradientLeft = colorFromNpadRgba(single.main);
                progressGradientRight = brightenColor(progressGradientLeft);
                controllerGradientInitialized = true;

                if (lastLoggedLeftColor != single.main || lastLoggedRightColor != 0)
                {
                    lastLoggedLeftColor = single.main;
                    lastLoggedRightColor = 0;
                    log_info(
                        "[UI] F34 single-controller progress color: main=#%06X\n",
                        (unsigned int)(single.main >> 8)
                    );
                }
                return;
            }

            if (!controllerGradientInitialized)
            {
                controllerGradientInitialized = true;
                log_info("[UI] F34 controller colors unavailable; using Spotify-green progress fallback.\n");
            }
        }

        int renderGradientFill(
            SDL_Renderer* renderer,
            int x,
            int y,
            int w,
            int h
        )
        {
            if (w <= 0)
                return 0;

            const int radius = h / 2;
            if (filledCircleRGBA(
                renderer,
                x,
                y + radius,
                radius,
                progressGradientLeft.r, progressGradientLeft.g, progressGradientLeft.b, 255
            ) < 0)
                return -1;

            for (int i = 0; i < w; i++)
            {
                const double t = w <= 1 ? 0.0 : (double)i / (double)(w - 1);
                const UiColor color = lerpColor(progressGradientLeft, progressGradientRight, t);
                if (vlineRGBA(renderer, x + i, y, y + h, color.r, color.g, color.b, 255) < 0)
                    return -1;
            }

            const UiColor endColor = lerpColor(progressGradientLeft, progressGradientRight, 1.0);
            if (filledCircleRGBA(
                renderer,
                x + w,
                y + radius,
                radius,
                endColor.r, endColor.g, endColor.b, 255
            ) < 0)
                return -1;

            return 0;
        }

        int renderProgressBar(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            const int barX = 430;
            const int barY = 840;
            const int barW = 1060;
            const int barH = 8;
            const int knobR = 13;

            double ratio = 0.0;
            if (
                info != NULL &&
                info->playback_available &&
                info->duration_ms > 0
            )
            {
                ratio = (double)info->position_ms / (double)info->duration_ms;
                if (ratio < 0.0)
                    ratio = 0.0;
                if (ratio > 1.0)
                    ratio = 1.0;
            }

            const int filledW = (int)((double)barW * ratio);
            const int knobX = barX + filledW;
            const int knobY = barY + barH / 2;

            if (roundedBoxRGBA(
                renderer,
                barX, barY,
                barX + barW, barY + barH,
                4,
                74, 74, 74, 255
            ) < 0)
                return -1;

            if (filledW > 0)
            {
                if (renderGradientFill(renderer, barX, barY, filledW, barH) < 0)
                    return -1;
            }

            if (filledCircleRGBA(
                renderer,
                knobX,
                knobY,
                knobR,
                255, 255, 255, 255
            ) < 0)
                return -1;

            return 0;
        }

        HolaRect getControlButtonRect(int centerX, int centerY, int size)
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_CENTER, centerX, centerY },
                (HolaDimensions){ size, size }
            };
        }

        HolaRect getPrevButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 - 190, 940, 104);
        }

        HolaRect getPlayPauseButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2, 940, 118);
        }

        HolaRect getNextButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 + 190, 940, 104);
        }

        HolaRect getShuffleButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 - 355, 940, 78);
        }

        HolaRect getRepeatButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 + 355, 940, 78);
        }

        HolaRect getQueueButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 + 500, 940, 72);
        }

        HolaRect getPlaylistButtonRect()
        {
            return getControlButtonRect(getDimensions().w / 2 - 500, 940, 72);
        }

        HolaRect getPlaylistOverlayRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_RIGHT, getDimensions().w, 0 },
                (HolaDimensions){ 640, getDimensions().h }
            };
        }

        HolaRect getPlaylistLibraryRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 0, 0 },
                (HolaDimensions){ getDimensions().w, getDimensions().h }
            };
        }

        HolaRect getPlaylistLibraryGridRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 86, 118 },
                (HolaDimensions){ getDimensions().w - 172, 690 }
            };
        }

        HolaRect getPlaylistLibraryMiniPlayerRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_BOTTOM_LEFT, 0, getDimensions().h },
                (HolaDimensions){ getDimensions().w, 228 }
            };
        }

        HolaRect getPlaylistOverlayCloseRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_RIGHT, getDimensions().w - 28, 28 },
                (HolaDimensions){ 44, 44 }
            };
        }

        HolaRect getPlaylistOverlayBackRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, getDimensions().w - 640 + 22, 22 },
                (HolaDimensions){ 72, 72 }
            };
        }

        size_t getVisiblePlaylistRowCount()
        {
            return 8;
        }

        size_t getVisiblePlaylistGridCount()
        {
            return 8;
        }

        size_t getActiveVisiblePlaylistCount()
        {
            return playlistOverlayVisible && !playlistTrackMode ?
                getVisiblePlaylistGridCount() :
                getVisiblePlaylistRowCount();
        }

        HolaRect getPlaylistRowRect(size_t visibleIndex)
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_RIGHT, getDimensions().w - 26, 148 + (int)visibleIndex * 112 },
                (HolaDimensions){ 588, 102 }
            };
        }

        HolaRect getPlaylistGridCardRect(size_t visibleIndex)
        {
            const int columns = 4;
            const int cardW = 370;
            const int cardH = 306;
            const int gapX = 62;
            const int gapY = 52;
            const int startX = 96;
            const int startY = 154;
            const int col = (int)(visibleIndex % columns);
            const int row = (int)(visibleIndex / columns);
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, startX + col * (cardW + gapX), startY + row * (cardH + gapY) },
                (HolaDimensions){ cardW, cardH }
            };
        }

        HolaRect getQueueOverlayRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 0, 0 },
                (HolaDimensions){ 640, getDimensions().h }
            };
        }

        HolaRect getQueueOverlayCloseRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 568, 28 },
                (HolaDimensions){ 44, 44 }
            };
        }

        HolaRect getQueueScrollUpRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 444, 94 },
                (HolaDimensions){ 52, 44 }
            };
        }

        HolaRect getQueueScrollDownRect()
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_BOTTOM_LEFT, 444, 940 },
                (HolaDimensions){ 52, 44 }
            };
        }

        size_t getVisibleQueueRowCount()
        {
            return 7;
        }

        HolaRect getQueueRowRect(size_t visibleIndex)
        {
            return (HolaRect){
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 26, 150 + (int)visibleIndex * 132 },
                (HolaDimensions){ 588, 122 }
            };
        }

        int renderIconButtonBackground(SDL_Renderer* renderer, HolaRect rect, bool primary)
        {
            HolaNormalCoord npos = hola_get_normal_coord(rect);
            const int cx = npos.x + rect.dim.w / 2;
            const int cy = npos.y + rect.dim.h / 2;
            const int r = rect.dim.w / 2;

            if (filledCircleRGBA(
                renderer,
                cx, cy, r,
                primary ? 255 : 42,
                primary ? 255 : 42,
                primary ? 255 : 42,
                255
            ) < 0)
                return -1;

            if (circleRGBA(
                renderer,
                cx, cy, r,
                primary ? 255 : 80,
                primary ? 255 : 80,
                primary ? 255 : 80,
                primary ? 255 : 180
            ) < 0)
                return -1;

            return 0;
        }

        int renderOptionButtonBackground(SDL_Renderer* renderer, HolaRect rect, bool active)
        {
            HolaNormalCoord npos = hola_get_normal_coord(rect);
            const int cx = npos.x + rect.dim.w / 2;
            const int cy = npos.y + rect.dim.h / 2;
            const int r = rect.dim.w / 2;

            const Uint8 bgR = active ? 30 : 30;
            const Uint8 bgG = active ? 185 : 30;
            const Uint8 bgB = active ? 84 : 30;
            const Uint8 borderR = active ? 30 : 80;
            const Uint8 borderG = active ? 215 : 80;
            const Uint8 borderB = active ? 96 : 80;

            if (filledCircleRGBA(renderer, cx, cy, r, bgR, bgG, bgB, 255) < 0)
                return -1;

            if (circleRGBA(renderer, cx, cy, r, borderR, borderG, borderB, 210) < 0)
                return -1;

            return 0;
        }

        int renderPlayIcon(SDL_Renderer* renderer, int cx, int cy, bool dark)
        {
            const Uint8 c = dark ? 20 : 255;
            return filledTrigonRGBA(
                renderer,
                cx - 12, cy - 20,
                cx - 12, cy + 20,
                cx + 22, cy,
                c, c, c, 255
            );
        }

        int renderPauseIcon(SDL_Renderer* renderer, int cx, int cy, bool dark)
        {
            const Uint8 c = dark ? 20 : 255;
            if (roundedBoxRGBA(renderer, cx - 18, cy - 21, cx - 7, cy + 21, 4, c, c, c, 255) < 0)
                return -1;
            if (roundedBoxRGBA(renderer, cx + 7, cy - 21, cx + 18, cy + 21, 4, c, c, c, 255) < 0)
                return -1;
            return 0;
        }

        int renderPrevIcon(SDL_Renderer* renderer, int cx, int cy)
        {
            if (roundedBoxRGBA(renderer, cx - 30, cy - 19, cx - 23, cy + 19, 3, 255, 255, 255, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 18, cy - 21, cx + 18, cy + 21, cx - 3, cy, 255, 255, 255, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx - 2, cy - 21, cx - 2, cy + 21, cx - 23, cy, 255, 255, 255, 255) < 0)
                return -1;
            return 0;
        }

        int renderNextIcon(SDL_Renderer* renderer, int cx, int cy)
        {
            if (roundedBoxRGBA(renderer, cx + 23, cy - 19, cx + 30, cy + 19, 3, 255, 255, 255, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx - 18, cy - 21, cx - 18, cy + 21, cx + 3, cy, 255, 255, 255, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 2, cy - 21, cx + 2, cy + 21, cx + 23, cy, 255, 255, 255, 255) < 0)
                return -1;
            return 0;
        }

        int renderShuffleIcon(SDL_Renderer* renderer, int cx, int cy)
        {
            const Uint8 c = 255;
            if (thickLineRGBA(renderer, cx - 27, cy - 13, cx - 10, cy - 13, 4, c, c, c, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, cx - 10, cy - 13, cx + 18, cy + 15, 4, c, c, c, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 18, cy + 7, cx + 18, cy + 23, cx + 29, cy + 15, c, c, c, 255) < 0)
                return -1;

            if (thickLineRGBA(renderer, cx - 27, cy + 15, cx - 10, cy + 15, 4, c, c, c, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, cx - 10, cy + 15, cx + 18, cy - 13, 4, c, c, c, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 18, cy - 21, cx + 18, cy - 5, cx + 29, cy - 13, c, c, c, 255) < 0)
                return -1;

            return 0;
        }

        int renderQueueIcon(SDL_Renderer* renderer, int cx, int cy)
        {
            const Uint8 c = 255;

            for (int i = 0; i < 3; ++i)
            {
                const int y = cy - 18 + i * 18;
                if (filledCircleRGBA(renderer, cx - 25, y, 3, c, c, c, 255) < 0)
                    return -1;
                if (roundedBoxRGBA(renderer, cx - 15, y - 3, cx + 28, y + 3, 3, c, c, c, 255) < 0)
                    return -1;
            }

            return 0;
        }

        int renderPlaylistIcon(SDL_Renderer* renderer, int cx, int cy)
        {
            const Uint8 c = 255;
            if (roundedBoxRGBA(renderer, cx - 23, cy - 26, cx + 23, cy + 26, 7, c, c, c, 255) < 0)
                return -1;
            if (roundedBoxRGBA(renderer, cx - 16, cy - 17, cx + 16, cy - 12, 2, 30, 30, 30, 255) < 0)
                return -1;
            if (roundedBoxRGBA(renderer, cx - 16, cy - 4, cx + 16, cy + 1, 2, 30, 30, 30, 255) < 0)
                return -1;
            if (roundedBoxRGBA(renderer, cx - 16, cy + 9, cx + 5, cy + 14, 2, 30, 30, 30, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 7, cy + 5, cx + 7, cy + 19, cx + 18, cy + 12, 30, 30, 30, 255) < 0)
                return -1;
            return 0;
        }

        int renderRepeatIcon(SDL_Renderer* renderer, int cx, int cy, bool repeatTrack)
        {
            const Uint8 c = 255;
            if (thickLineRGBA(renderer, cx - 21, cy - 15, cx + 17, cy - 15, 4, c, c, c, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, cx + 17, cy - 15, cx + 17, cy - 2, 4, c, c, c, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx + 17, cy - 23, cx + 17, cy - 7, cx + 29, cy - 15, c, c, c, 255) < 0)
                return -1;

            if (thickLineRGBA(renderer, cx + 21, cy + 15, cx - 17, cy + 15, 4, c, c, c, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, cx - 17, cy + 15, cx - 17, cy + 2, 4, c, c, c, 255) < 0)
                return -1;
            if (filledTrigonRGBA(renderer, cx - 17, cy + 23, cx - 17, cy + 7, cx - 29, cy + 15, c, c, c, 255) < 0)
                return -1;

            if (repeatTrack)
            {
                if (thickLineRGBA(renderer, cx - 2, cy - 4, cx - 2, cy + 9, 3, c, c, c, 255) < 0)
                    return -1;
                if (thickLineRGBA(renderer, cx - 6, cy - 1, cx - 2, cy - 4, 3, c, c, c, 255) < 0)
                    return -1;
                if (thickLineRGBA(renderer, cx - 7, cy + 9, cx + 5, cy + 9, 3, c, c, c, 255) < 0)
                    return -1;
            }

            return 0;
        }

        static const char* shortTrackLabel(const char* uri)
        {
            static const char* prefix = "spotify:track:";
            const size_t prefixLen = strlen(prefix);

            if (uri == NULL || uri[0] == '\0')
                return "<missing>";

            if (strncmp(uri, prefix, prefixLen) == 0)
                return uri + prefixLen;

            return uri;
        }

        void updateQueueOverlayText(const spotifymgr_now_playing_info* info)
        {
            queueOverlayTitle.setContent((char*)"Up next");
            lastQueuePreviewCount = 0;

            if (
                info == NULL ||
                !info->playback_available ||
                !info->queue_preview_available ||
                info->queue_preview_count == 0
            )
            {
                queueOverlaySubtitle.setContent((char*)"Queue is empty");
                lastQueuePreviewCount = 0;

                for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
                {
                    queueItemDisplay[i][0] = '\0';
                    queueItemSubtitleDisplay[i][0] = '\0';
                    queueItemText[i].setContent(queueItemDisplay[i]);
                    queueItemSubtitleText[i].setContent(queueItemSubtitleDisplay[i]);
                }
                return;
            }

            queueOverlaySubtitle.setContent((char*)"Swipe to scroll, tap to play");
            lastQueuePreviewCount = info->queue_preview_count;
            if (queueScrollOffset >= lastQueuePreviewCount)
                queueScrollOffset = lastQueuePreviewCount > 0 ? lastQueuePreviewCount - 1 : 0;

            for (size_t i = 0; i < CONNECT_STATE_QUEUE_PREVIEW_MAX; ++i)
            {
                if (i < info->queue_preview_count)
                {
                    const char* source = info->queue_preview_from_queue[i] ? "Queue" : "Next";
                    snprintf(
                        queueItemDisplay[i],
                        sizeof(queueItemDisplay[i]),
                        "%zu. %s  %s",
                        i + 1,
                        source,
                        shortTrackLabel(info->queue_preview_uri[i])
                    );
                }
                else
                {
                    queueItemDisplay[i][0] = '\0';
                }

                queueItemText[i].setContent(queueItemDisplay[i]);
            }
        }

        int renderQueueDrawerControls(SDL_Renderer* renderer)
        {
            HolaNormalCoord closePos = hola_get_normal_coord(getQueueOverlayCloseRect());
            if (filledCircleRGBA(renderer, closePos.x + 22, closePos.y + 22, 20, 42, 42, 42, 210) < 0)
                return -1;
            if (thickLineRGBA(renderer, closePos.x + 14, closePos.y + 14, closePos.x + 30, closePos.y + 30, 4, 230, 230, 230, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, closePos.x + 30, closePos.y + 14, closePos.x + 14, closePos.y + 30, 4, 230, 230, 230, 255) < 0)
                return -1;

            return 0;
        }

        int renderQueueScrollIndicator(SDL_Renderer* renderer)
        {
            const size_t visibleRows = getVisibleQueueRowCount();
            if (lastQueuePreviewCount <= visibleRows || lastQueuePreviewCount == 0)
                return 0;

            const int trackX = getQueueOverlayRect().dim.w - 10;
            const int trackTop = 154;
            const int trackBottom = getDimensions().h - 36;
            const int trackHeight = trackBottom - trackTop;

            if (roundedBoxRGBA(renderer, trackX, trackTop, trackX + 4, trackBottom, 2, 58, 58, 58, 170) < 0)
                return -1;

            int thumbHeight = (int)((float)visibleRows / (float)lastQueuePreviewCount * (float)trackHeight);
            if (thumbHeight < 52)
                thumbHeight = 52;
            if (thumbHeight > trackHeight)
                thumbHeight = trackHeight;

            const size_t maxOffset = lastQueuePreviewCount - visibleRows;
            int thumbTop = trackTop;
            if (maxOffset > 0)
                thumbTop += (int)((float)queueScrollOffset / (float)maxOffset * (float)(trackHeight - thumbHeight));

            if (roundedBoxRGBA(renderer, trackX - 1, thumbTop, trackX + 5, thumbTop + thumbHeight, 3, 190, 190, 190, 220) < 0)
                return -1;

            return 0;
        }

        int renderQueueOverlay(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            updateQueueOverlayText(info);

            const HolaRect rect = getQueueOverlayRect();
            const HolaNormalCoord pos = hola_get_normal_coord(rect);
            const int x1 = pos.x;
            const int y1 = pos.y;
            const int x2 = pos.x + rect.dim.w;
            const int y2 = pos.y + rect.dim.h;

            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

            if (boxRGBA(renderer, x1, y1, x2, y2, 16, 16, 16, 226) < 0)
                return -1;

            if (vlineRGBA(renderer, x2, y1, y2, 70, 70, 70, 180) < 0)
                return -1;

            if (hlineRGBA(renderer, x1 + 26, x2 - 26, y1 + 124, 70, 70, 70, 210) < 0)
                return -1;

            HOLA_RENDER_PT(queueOverlayTitle);
            HOLA_RENDER_PT(queueOverlaySubtitle);

            if (renderQueueDrawerControls(renderer) < 0)
                return -1;

            if (renderQueueScrollIndicator(renderer) < 0)
                return -1;

            if (info == NULL || !info->queue_preview_available || info->queue_preview_count == 0)
                return 0;

            for (size_t visible = 0; visible < getVisibleQueueRowCount(); ++visible)
            {
                const size_t previewIndex = queueScrollOffset + visible;
                if (previewIndex >= info->queue_preview_count)
                    break;

                const HolaRect rowRect = getQueueRowRect(visible);
                const HolaNormalCoord rowPos = hola_get_normal_coord(rowRect);
                const int rx1 = rowPos.x;
                const int ry1 = rowPos.y;
                const int rx2 = rx1 + rowRect.dim.w;
                const int ry2 = ry1 + rowRect.dim.h;

                if (roundedBoxRGBA(renderer, rx1, ry1, rx2, ry2, 18, 30, 30, 30, 150) < 0)
                    return -1;

                refreshQueueCoverTexture(renderer, info, previewIndex);

                const int artSize = 96;
                const int artX = rx1 + 14;
                const int artY = ry1 + 13;
                SDL_Rect artRect = { artX, artY, artSize, artSize };

                if (queueCoverTexture[previewIndex] != NULL)
                {
                    if (roundedBoxRGBA(renderer, artX, artY, artX + artSize, artY + artSize, 14, 44, 44, 44, 255) < 0)
                        return -1;
                    SDL_RenderCopy(renderer, queueCoverTexture[previewIndex], NULL, &artRect);
                }
                else
                {
                    if (roundedBoxRGBA(renderer, artX, artY, artX + artSize, artY + artSize, 14, 64, 64, 64, 235) < 0)
                        return -1;
                    if (filledCircleRGBA(renderer, artX + artSize / 2, artY + artSize / 2, 22, 120, 120, 120, 240) < 0)
                        return -1;
                }

                const bool metadataReady = info->queue_preview_metadata_available[previewIndex] != 0;
                const char* rawTitle = metadataReady && info->queue_preview_title[previewIndex][0] != '\0'
                    ? info->queue_preview_title[previewIndex]
                    : shortTrackLabel(info->queue_preview_uri[previewIndex]);
                const char* rawArtist = metadataReady && info->queue_preview_artist[previewIndex][0] != '\0'
                    ? info->queue_preview_artist[previewIndex]
                    : (info->queue_preview_from_queue[previewIndex] ? "Loading from queue..." : "Loading from context...");

                const bool titleHebrew = prepareDisplayText(
                    rawTitle,
                    queueItemDisplay[previewIndex],
                    sizeof(queueItemDisplay[previewIndex])
                );
                const bool artistHebrew = prepareDisplayText(
                    rawArtist,
                    queueItemSubtitleDisplay[previewIndex],
                    sizeof(queueItemSubtitleDisplay[previewIndex])
                );

                queueItemText[previewIndex].setFont(titleHebrew ? font_hebrew_regular : font_bold);
                queueItemText[previewIndex].relocate((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, rx1 + 128, ry1 + 24 });
                queueItemText[previewIndex].setMaxSize((HolaDimensions){ 430, 42 });
                queueItemText[previewIndex].setContent(queueItemDisplay[previewIndex]);
                HOLA_RENDER_PT(queueItemText[previewIndex]);

                queueItemSubtitleText[previewIndex].setFont(artistHebrew ? font_hebrew_regular : font_regular);
                queueItemSubtitleText[previewIndex].relocate((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, rx1 + 128, ry1 + 70 });
                queueItemSubtitleText[previewIndex].setMaxSize((HolaDimensions){ 430, 34 });
                queueItemSubtitleText[previewIndex].setContent(queueItemSubtitleDisplay[previewIndex]);
                HOLA_RENDER_PT(queueItemSubtitleText[previewIndex]);
            }

            return 0;
        }

        void updatePlaylistOverlayText(const spotifymgr_now_playing_info* info)
        {
            playlistTrackMode =
                info != NULL &&
                (info->playlist_content_available || info->playlist_content_loading || info->playlist_content_error);

            lastPlaylistCount = 0;

            if (playlistTrackMode)
            {
                playlistOverlayTitle.setContent((char*)(
                    info->playlist_content_name[0] != '\0' ?
                        info->playlist_content_name :
                        "Playlist"
                ));

                if (info->playlist_content_loading)
                {
                    playlistOverlaySubtitle.setContent((char*)"Loading playlist tracks...");
                    lastPlaylistCount = 0;
                    return;
                }

                if (info->playlist_content_error)
                {
                    playlistOverlaySubtitle.setContent((char*)(
                        info->playlist_content_error_message[0] != '\0' ?
                            info->playlist_content_error_message :
                            "Could not load this playlist"
                    ));
                    lastPlaylistCount = 0;
                    return;
                }

                if (info->playlist_content_count == 0)
                {
                    playlistOverlaySubtitle.setContent((char*)"No tracks loaded");
                    return;
                }

                playlistOverlaySubtitle.setContent((char*)"Swipe to scroll, tap a song to play");
                lastPlaylistCount = info->playlist_content_count;
            }
            else
            {
                playlistOverlayTitle.setContent((char*)"Playlists");

                if (
                    info == NULL ||
                    !info->playlist_browser_available ||
                    info->playlist_browser_count == 0
                )
                {
                    playlistOverlaySubtitle.setContent((char*)"No playlists loaded yet");
                    return;
                }

                playlistOverlaySubtitle.setContent((char*)"Swipe to scroll, tap to open");
                lastPlaylistCount = info->playlist_browser_count;
            }

            if (playlistScrollOffset >= lastPlaylistCount)
                playlistScrollOffset = lastPlaylistCount > 0 ? lastPlaylistCount - 1 : 0;
        }

        int renderPlaylistScrollIndicator(SDL_Renderer* renderer)
        {
            const size_t visibleRows = getVisiblePlaylistRowCount();
            if (lastPlaylistCount <= visibleRows || lastPlaylistCount == 0)
                return 0;

            const HolaRect rect = getPlaylistOverlayRect();
            const HolaNormalCoord pos = hola_get_normal_coord(rect);
            const int trackX = pos.x + 10;
            const int trackTop = 154;
            const int trackBottom = getDimensions().h - 36;
            const int trackHeight = trackBottom - trackTop;

            if (roundedBoxRGBA(renderer, trackX, trackTop, trackX + 4, trackBottom, 2, 58, 58, 58, 170) < 0)
                return -1;

            int thumbHeight = (int)((float)visibleRows / (float)lastPlaylistCount * (float)trackHeight);
            if (thumbHeight < 52)
                thumbHeight = 52;
            if (thumbHeight > trackHeight)
                thumbHeight = trackHeight;

            const size_t maxOffset = lastPlaylistCount - visibleRows;
            int thumbTop = trackTop;
            if (maxOffset > 0)
                thumbTop += (int)((float)playlistScrollOffset / (float)maxOffset * (float)(trackHeight - thumbHeight));

            if (roundedBoxRGBA(renderer, trackX - 1, thumbTop, trackX + 5, thumbTop + thumbHeight, 3, 190, 190, 190, 220) < 0)
                return -1;

            return 0;
        }

        int renderPlaylistLibraryScrollIndicator(SDL_Renderer* renderer)
        {
            const size_t visibleItems = getVisiblePlaylistGridCount();
            if (lastPlaylistCount <= visibleItems || lastPlaylistCount == 0)
                return 0;

            const int trackX = getDimensions().w - 34;
            const int trackTop = 150;
            const int trackBottom = getDimensions().h - 260;
            const int trackHeight = trackBottom - trackTop;

            if (roundedBoxRGBA(renderer, trackX, trackTop, trackX + 6, trackBottom, 3, 60, 60, 60, 170) < 0)
                return -1;

            int thumbHeight = (int)((float)visibleItems / (float)lastPlaylistCount * (float)trackHeight);
            if (thumbHeight < 58)
                thumbHeight = 58;
            if (thumbHeight > trackHeight)
                thumbHeight = trackHeight;

            const size_t maxOffset = lastPlaylistCount - visibleItems;
            int thumbTop = trackTop;
            if (maxOffset > 0)
                thumbTop += (int)((float)playlistScrollOffset / (float)maxOffset * (float)(trackHeight - thumbHeight));

            if (roundedBoxRGBA(renderer, trackX - 1, thumbTop, trackX + 7, thumbTop + thumbHeight, 4, 210, 210, 210, 220) < 0)
                return -1;

            return 0;
        }

        int renderMiniProgressBar(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info,
            int barX,
            int barY,
            int barW,
            int barH
        )
        {
            double ratio = 0.0;
            if (info != NULL && info->playback_available && info->duration_ms > 0)
            {
                ratio = (double)info->position_ms / (double)info->duration_ms;
                if (ratio < 0.0)
                    ratio = 0.0;
                if (ratio > 1.0)
                    ratio = 1.0;
            }

            const int filledW = (int)((double)barW * ratio);
            if (roundedBoxRGBA(renderer, barX, barY, barX + barW, barY + barH, barH / 2, 76, 76, 76, 255) < 0)
                return -1;

            if (filledW > 0)
            {
                if (renderGradientFill(renderer, barX, barY, filledW, barH) < 0)
                    return -1;
            }

            if (filledCircleRGBA(renderer, barX + filledW, barY + barH / 2, 10, 255, 255, 255, 255) < 0)
                return -1;

            return 0;
        }

        int renderPlaylistLibraryMiniPlayer(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            const HolaRect miniRect = getPlaylistLibraryMiniPlayerRect();
            const HolaNormalCoord pos = hola_get_normal_coord(miniRect);
            const int x1 = pos.x;
            const int y1 = pos.y;
            const int x2 = x1 + miniRect.dim.w;
            const int y2 = y1 + miniRect.dim.h;

            if (boxRGBA(renderer, x1, y1, x2, y2, 12, 12, 12, 246) < 0)
                return -1;
            if (hlineRGBA(renderer, x1, x2, y1, 55, 55, 55, 220) < 0)
                return -1;

            const char* rawTitle = "No track selected";
            const char* rawArtist = "";
            if (info != NULL && info->available)
            {
                if (info->title != NULL && info->title[0] != '\0')
                    rawTitle = info->title;
                if (info->artist != NULL && info->artist[0] != '\0')
                    rawArtist = info->artist;
            }

            const bool titleHebrew = prepareDisplayText(rawTitle, playlistLibraryMiniTitleDisplay, sizeof(playlistLibraryMiniTitleDisplay));
            const bool artistHebrew = prepareDisplayText(rawArtist, playlistLibraryMiniArtistDisplay, sizeof(playlistLibraryMiniArtistDisplay));

            HolaTextElement miniTitle(
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 92, y1 + 36 },
                titleHebrew ? font_hebrew_regular : font_bold,
                playlistLibraryMiniTitleDisplay,
                (SDL_Color){ 245, 245, 245, 255 }
            );
            miniTitle.setMaxSize((HolaDimensions){ 540, 42 });
            HOLA_RENDER_PT(miniTitle);

            HolaTextElement miniArtist(
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 92, y1 + 84 },
                artistHebrew ? font_hebrew_regular : font_regular,
                playlistLibraryMiniArtistDisplay,
                (SDL_Color){ 180, 180, 180, 255 }
            );
            miniArtist.setMaxSize((HolaDimensions){ 540, 34 });
            HOLA_RENDER_PT(miniArtist);

            if (renderMiniProgressBar(renderer, info, 92, y2 - 56, getDimensions().w - 184, 8) < 0)
                return -1;

            const bool playing = info != NULL && info->playback_available && info->is_playing;
            const HolaRect playlistRect = getPlaylistButtonRect();
            const HolaRect prevRect = getPrevButtonRect();
            const HolaRect playRect = getPlayPauseButtonRect();
            const HolaRect nextRect = getNextButtonRect();

            if (renderOptionButtonBackground(renderer, playlistRect, true) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, prevRect, false) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, playRect, true) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, nextRect, false) < 0)
                return -1;

            HolaNormalCoord playlistPos = hola_get_normal_coord(playlistRect);
            HolaNormalCoord prevPos = hola_get_normal_coord(prevRect);
            HolaNormalCoord playPos = hola_get_normal_coord(playRect);
            HolaNormalCoord nextPos = hola_get_normal_coord(nextRect);

            if (renderPlaylistIcon(renderer, playlistPos.x + playlistRect.dim.w / 2, playlistPos.y + playlistRect.dim.h / 2) < 0)
                return -1;
            if (renderPrevIcon(renderer, prevPos.x + prevRect.dim.w / 2, prevPos.y + prevRect.dim.h / 2) < 0)
                return -1;
            if (playing)
            {
                if (renderPauseIcon(renderer, playPos.x + playRect.dim.w / 2, playPos.y + playRect.dim.h / 2, true) < 0)
                    return -1;
            }
            else
            {
                if (renderPlayIcon(renderer, playPos.x + playRect.dim.w / 2 + 3, playPos.y + playRect.dim.h / 2, true) < 0)
                    return -1;
            }
            if (renderNextIcon(renderer, nextPos.x + nextRect.dim.w / 2, nextPos.y + nextRect.dim.h / 2) < 0)
                return -1;

            return 0;
        }

        int renderPlaylistLibraryView(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

            if (boxRGBA(renderer, 0, 0, getDimensions().w, getDimensions().h, 14, 14, 14, 255) < 0)
                return -1;

            HolaTextElement heading(
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 96, 54 },
                font_title,
                (char*)"Your Library",
                (SDL_Color){ 255, 255, 255, 255 }
            );
            heading.setMaxSize((HolaDimensions){ 760, 64 });
            HOLA_RENDER_PT(heading);

            HolaTextElement subtitle(
                (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 96, 112 },
                font_regular,
                (char*)"Swipe playlists, tap to open",
                (SDL_Color){ 180, 180, 180, 255 }
            );
            subtitle.setMaxSize((HolaDimensions){ 760, 38 });
            HOLA_RENDER_PT(subtitle);

            const size_t itemCount = info != NULL && info->playlist_browser_available ? info->playlist_browser_count : 0;
            lastPlaylistCount = itemCount;
            if (playlistScrollOffset >= lastPlaylistCount)
                playlistScrollOffset = lastPlaylistCount > 0 ? lastPlaylistCount - 1 : 0;

            if (itemCount > 0)
                spotifymgr_ui_playlist_hint_visible(playlistScrollOffset, getVisiblePlaylistGridCount());

            if (itemCount == 0)
            {
                HolaTextElement empty(
                    (HolaCoords){ HOLA_ANCHOR_CENTER, getDimensions().w / 2, 430 },
                    font_bold,
                    (char*)"No playlists loaded yet",
                    (SDL_Color){ 220, 220, 220, 255 }
                );
                HOLA_RENDER_PT(empty);
            }

            const size_t visibleCount = getVisiblePlaylistGridCount();
            for (size_t visible = 0; visible < visibleCount; ++visible)
            {
                const size_t itemIndex = playlistScrollOffset + visible;
                if (itemIndex >= itemCount)
                    break;

                const HolaRect cardRect = getPlaylistGridCardRect(visible);
                const HolaNormalCoord cardPos = hola_get_normal_coord(cardRect);
                const int x1 = cardPos.x;
                const int y1 = cardPos.y;
                const int x2 = x1 + cardRect.dim.w;
                const int y2 = y1 + cardRect.dim.h;

                if (roundedBoxRGBA(renderer, x1, y1, x2, y2, 28, 28, 28, 28, 205) < 0)
                    return -1;

                const int artSize = 224;
                const int artX = x1 + (cardRect.dim.w - artSize) / 2;
                const int artY = y1 + 22;
                if (roundedBoxRGBA(renderer, artX, artY, artX + artSize, artY + artSize, 22, 44, 44, 44, 255) < 0)
                    return -1;

                refreshPlaylistBrowserCoverTexture(renderer, info, itemIndex);
                if (itemIndex < SPOTIFYMGR_PLAYLIST_BROWSER_MAX && playlistBrowserCoverTexture[itemIndex] != NULL)
                {
                    SDL_Rect artRect = { artX, artY, artSize, artSize };
                    SDL_RenderCopy(renderer, playlistBrowserCoverTexture[itemIndex], NULL, &artRect);
                }
                else if (renderPlaylistIcon(renderer, artX + artSize / 2, artY + artSize / 2) < 0)
                {
                    return -1;
                }

                const char* rawName = info->playlist_browser_name[itemIndex][0] != '\0'
                    ? info->playlist_browser_name[itemIndex]
                    : info->playlist_browser_id[itemIndex][0] != '\0'
                        ? info->playlist_browser_id[itemIndex]
                        : "Playlist";
                const bool nameHebrew = prepareDisplayText(rawName, playlistLibraryTitleDisplay, sizeof(playlistLibraryTitleDisplay));
                HolaTextElement name(
                    (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, x1 + 24, y1 + artSize + 42 },
                    nameHebrew ? font_hebrew_regular : font_bold,
                    playlistLibraryTitleDisplay,
                    (SDL_Color){ 240, 240, 240, 255 }
                );
                name.setMaxSize((HolaDimensions){ cardRect.dim.w - 48, 46 });
                HOLA_RENDER_PT(name);
            }

            if (renderPlaylistLibraryScrollIndicator(renderer) < 0)
                return -1;

            if (renderPlaylistLibraryMiniPlayer(renderer, info) < 0)
                return -1;

            return 0;
        }

        int renderPlaylistOverlay(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            updatePlaylistOverlayText(info);

            const HolaRect rect = getPlaylistOverlayRect();
            const HolaNormalCoord pos = hola_get_normal_coord(rect);
            const int x1 = pos.x;
            const int y1 = pos.y;
            const int x2 = pos.x + rect.dim.w;
            const int y2 = pos.y + rect.dim.h;

            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

            if (boxRGBA(renderer, x1, y1, x2, y2, 16, 16, 16, 232) < 0)
                return -1;

            if (vlineRGBA(renderer, x1, y1, y2, 70, 70, 70, 180) < 0)
                return -1;

            if (hlineRGBA(renderer, x1 + 26, x2 - 26, y1 + 124, 70, 70, 70, 210) < 0)
                return -1;

            playlistOverlayTitle.relocate((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, x1 + (playlistTrackMode ? 118 : 28), y1 + 38 });
            playlistOverlaySubtitle.relocate((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, x1 + 28, y1 + 88 });

            if (playlistTrackMode)
            {
                const HolaRect backRect = getPlaylistOverlayBackRect();
                HolaNormalCoord backPos = hola_get_normal_coord(backRect);
                const int backCx = backPos.x + backRect.dim.w / 2;
                const int backCy = backPos.y + backRect.dim.h / 2;

                if (filledCircleRGBA(renderer, backCx, backCy, 32, 42, 42, 42, 230) < 0)
                    return -1;
                if (circleRGBA(renderer, backCx, backCy, 32, 90, 90, 90, 210) < 0)
                    return -1;
                if (thickLineRGBA(renderer, backCx + 11, backCy - 15, backCx - 8, backCy, 5, 240, 240, 240, 255) < 0)
                    return -1;
                if (thickLineRGBA(renderer, backCx - 8, backCy, backCx + 11, backCy + 15, 5, 240, 240, 240, 255) < 0)
                    return -1;
                if (thickLineRGBA(renderer, backCx - 6, backCy, backCx + 18, backCy, 5, 240, 240, 240, 255) < 0)
                    return -1;
            }

            HOLA_RENDER_PT(playlistOverlayTitle);
            HOLA_RENDER_PT(playlistOverlaySubtitle);

            HolaNormalCoord closePos = hola_get_normal_coord(getPlaylistOverlayCloseRect());
            if (filledCircleRGBA(renderer, closePos.x + 22, closePos.y + 22, 20, 42, 42, 42, 210) < 0)
                return -1;
            if (thickLineRGBA(renderer, closePos.x + 14, closePos.y + 14, closePos.x + 30, closePos.y + 30, 4, 230, 230, 230, 255) < 0)
                return -1;
            if (thickLineRGBA(renderer, closePos.x + 30, closePos.y + 14, closePos.x + 14, closePos.y + 30, 4, 230, 230, 230, 255) < 0)
                return -1;

            if (renderPlaylistScrollIndicator(renderer) < 0)
                return -1;

            if (info == NULL)
                return 0;

            const size_t itemCount = playlistTrackMode
                ? info->playlist_content_count
                : info->playlist_browser_count;

            if (itemCount == 0)
                return 0;

            if (playlistTrackMode)
                spotifymgr_ui_playlist_track_hint_visible(playlistScrollOffset, getVisiblePlaylistRowCount());
            else
                spotifymgr_ui_playlist_hint_visible(playlistScrollOffset, getVisiblePlaylistRowCount());

            for (size_t visible = 0; visible < getVisiblePlaylistRowCount(); ++visible)
            {
                const size_t itemIndex = playlistScrollOffset + visible;
                if (itemIndex >= itemCount)
                    break;

                const HolaRect rowRect = getPlaylistRowRect(visible);
                const HolaNormalCoord rowPos = hola_get_normal_coord(rowRect);
                const int rx1 = rowPos.x;
                const int ry1 = rowPos.y;
                const int rx2 = rx1 + rowRect.dim.w;
                const int ry2 = ry1 + rowRect.dim.h;

                if (roundedBoxRGBA(renderer, rx1, ry1, rx2, ry2, 18, 30, 30, 30, 160) < 0)
                    return -1;

                const int iconSize = 74;
                const int iconX = rx1 + 18;
                const int iconY = ry1 + 14;
                if (roundedBoxRGBA(renderer, iconX, iconY, iconX + iconSize, iconY + iconSize, 14, 42, 42, 42, 245) < 0)
                    return -1;

                if (playlistTrackMode)
                {
                    refreshPlaylistTrackCoverTexture(renderer, info, itemIndex);
                    SDL_Rect artRect = { iconX, iconY, iconSize, iconSize };
                    if (playlistTrackCoverTexture[itemIndex] != NULL)
                    {
                        SDL_RenderCopy(renderer, playlistTrackCoverTexture[itemIndex], NULL, &artRect);
                    }
                    else if (renderPlaylistIcon(renderer, iconX + iconSize / 2, iconY + iconSize / 2) < 0)
                    {
                        return -1;
                    }
                }
                else
                {
                    refreshPlaylistBrowserCoverTexture(renderer, info, itemIndex);
                    SDL_Rect artRect = { iconX, iconY, iconSize, iconSize };
                    if (itemIndex < SPOTIFYMGR_PLAYLIST_BROWSER_MAX && playlistBrowserCoverTexture[itemIndex] != NULL)
                    {
                        SDL_RenderCopy(renderer, playlistBrowserCoverTexture[itemIndex], NULL, &artRect);
                    }
                    else if (renderPlaylistIcon(renderer, iconX + iconSize / 2, iconY + iconSize / 2) < 0)
                    {
                        return -1;
                    }
                }

                const char* rawName = playlistTrackMode
                    ? (info->playlist_track_title[itemIndex][0] != '\0'
                        ? info->playlist_track_title[itemIndex]
                        : shortTrackLabel(info->playlist_track_uri[itemIndex]))
                    : (info->playlist_browser_name[itemIndex][0] != '\0'
                        ? info->playlist_browser_name[itemIndex]
                        : info->playlist_browser_id[itemIndex][0] != '\0'
                            ? info->playlist_browser_id[itemIndex]
                            : "Playlist");

                const char* rawSubtitle = playlistTrackMode
                    ? (info->playlist_track_artist[itemIndex][0] != '\0'
                        ? info->playlist_track_artist[itemIndex]
                        : "Loading metadata...")
                    : (info->playlist_browser_preflight_status[itemIndex] == SPOTIFYMGR_PLAYLIST_PREFLIGHT_PENDING
                        ? "Checking playlist..."
                        : info->playlist_browser_preflight_status[itemIndex] == SPOTIFYMGR_PLAYLIST_PREFLIGHT_OK
                            ? "Tap to open"
                            : info->playlist_browser_http_status[itemIndex] == 404 || info->playlist_browser_http_status[itemIndex] == 403
                                ? "Unavailable"
                                : info->playlist_browser_uri[itemIndex][0] != '\0'
                                    ? info->playlist_browser_uri[itemIndex]
                                    : "Tap to open");

                bool titleHebrew = prepareDisplayText(
                    rawName,
                    playlistItemDisplay,
                    sizeof(playlistItemDisplay)
                );
                bool subtitleHebrew = prepareDisplayText(
                    rawSubtitle,
                    playlistItemSubtitleDisplay,
                    sizeof(playlistItemSubtitleDisplay)
                );

                HolaTextElement title(
                    (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, rx1 + 110, ry1 + 20 },
                    titleHebrew ? font_hebrew_regular : font_bold,
                    playlistItemDisplay,
                    (SDL_Color){ 235, 235, 235, 255 }
                );
                title.setMaxSize((HolaDimensions){ 450, 42 });
                HOLA_RENDER_PT(title);

                HolaTextElement subtitle(
                    (HolaCoords){ HOLA_ANCHOR_TOP_LEFT, rx1 + 110, ry1 + 60 },
                    subtitleHebrew ? font_hebrew_regular : font_regular,
                    playlistItemSubtitleDisplay,
                    (SDL_Color){ 170, 170, 170, 255 }
                );
                subtitle.setMaxSize((HolaDimensions){ 450, 34 });
                HOLA_RENDER_PT(subtitle);
            }

            return 0;
        }

        int renderTransportControls(
            SDL_Renderer* renderer,
            const spotifymgr_now_playing_info* info
        )
        {
            const bool playing =
                info != NULL &&
                info->playback_available &&
                info->is_playing;
            const bool shuffleActive =
                info != NULL &&
                info->playback_available &&
                info->shuffling_context;
            const bool repeatActive =
                info != NULL &&
                info->playback_available &&
                (info->repeating_context || info->repeating_track);
            const bool repeatTrack =
                info != NULL &&
                info->playback_available &&
                info->repeating_track;

            const HolaRect playlistRect = getPlaylistButtonRect();
            const HolaRect shuffleRect = getShuffleButtonRect();
            const HolaRect prevRect = getPrevButtonRect();
            const HolaRect playRect = getPlayPauseButtonRect();
            const HolaRect nextRect = getNextButtonRect();
            const HolaRect repeatRect = getRepeatButtonRect();
            const HolaRect queueRect = getQueueButtonRect();

            if (renderOptionButtonBackground(renderer, playlistRect, playlistOverlayVisible) < 0)
                return -1;
            if (renderOptionButtonBackground(renderer, shuffleRect, shuffleActive) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, prevRect, false) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, playRect, true) < 0)
                return -1;
            if (renderIconButtonBackground(renderer, nextRect, false) < 0)
                return -1;
            if (renderOptionButtonBackground(renderer, repeatRect, repeatActive) < 0)
                return -1;
            if (renderOptionButtonBackground(renderer, queueRect, queueOverlayVisible) < 0)
                return -1;

            HolaNormalCoord playlistPos = hola_get_normal_coord(playlistRect);
            HolaNormalCoord shufflePos = hola_get_normal_coord(shuffleRect);
            HolaNormalCoord prevPos = hola_get_normal_coord(prevRect);
            HolaNormalCoord playPos = hola_get_normal_coord(playRect);
            HolaNormalCoord nextPos = hola_get_normal_coord(nextRect);
            HolaNormalCoord repeatPos = hola_get_normal_coord(repeatRect);
            HolaNormalCoord queuePos = hola_get_normal_coord(queueRect);

            if (renderPlaylistIcon(renderer, playlistPos.x + playlistRect.dim.w / 2, playlistPos.y + playlistRect.dim.h / 2) < 0)
                return -1;

            if (renderShuffleIcon(renderer, shufflePos.x + shuffleRect.dim.w / 2, shufflePos.y + shuffleRect.dim.h / 2) < 0)
                return -1;

            if (renderPrevIcon(renderer, prevPos.x + prevRect.dim.w / 2, prevPos.y + prevRect.dim.h / 2) < 0)
                return -1;

            if (playing)
            {
                if (renderPauseIcon(renderer, playPos.x + playRect.dim.w / 2, playPos.y + playRect.dim.h / 2, true) < 0)
                    return -1;
            }
            else
            {
                if (renderPlayIcon(renderer, playPos.x + playRect.dim.w / 2 + 3, playPos.y + playRect.dim.h / 2, true) < 0)
                    return -1;
            }

            if (renderNextIcon(renderer, nextPos.x + nextRect.dim.w / 2, nextPos.y + nextRect.dim.h / 2) < 0)
                return -1;

            if (renderRepeatIcon(renderer, repeatPos.x + repeatRect.dim.w / 2, repeatPos.y + repeatRect.dim.h / 2, repeatTrack) < 0)
                return -1;

            if (renderQueueIcon(renderer, queuePos.x + queueRect.dim.w / 2, queuePos.y + queueRect.dim.h / 2) < 0)
                return -1;

            return 0;
        }

        int onQueuePressed()
        {
            queueOverlayVisible = !queueOverlayVisible;
            queueTouchActive = false;
            queueTouchMoved = false;
            queueTouchStartPreviewIndex = invalidQueuePreviewIndex();
            if (queueOverlayVisible)
            {
                playlistOverlayVisible = false;
                queueScrollOffset = 0;
            }
            log_info(
                "[UI] F37 queue overlay %s.\n",
                queueOverlayVisible ? "opened" : "closed"
            );
            return 1;
        }

        int onPlaylistPressed()
        {
            const bool openingPlaylistLibrary = !playlistOverlayVisible;
            playlistOverlayVisible = !playlistOverlayVisible;
            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();
            if (playlistOverlayVisible)
            {
                queueOverlayVisible = false;
                playlistScrollOffset = 0;
                playlistTrackMode = false;
                if (openingPlaylistLibrary)
                    spotifymgr_ui_playlist_back();
            }
            log_info(
                "[UI] F56 playlist library %s.\n",
                playlistOverlayVisible ? "opened" : "closed"
            );
            return 1;
        }

        static size_t invalidQueuePreviewIndex()
        {
            return (size_t)-1;
        }

        size_t getQueuePreviewIndexAt(HolaNormalCoord pos)
        {
            for (size_t i = 0; i < getVisibleQueueRowCount(); ++i)
            {
                const size_t previewIndex = queueScrollOffset + i;
                if (previewIndex >= lastQueuePreviewCount)
                    break;

                if (hola_coords_inside_rect(pos, getQueueRowRect(i)))
                    return previewIndex;
            }

            return invalidQueuePreviewIndex();
        }

        int onQueueScroll(int direction)
        {
            if (lastQueuePreviewCount <= getVisibleQueueRowCount())
                return 1;

            const size_t oldOffset = queueScrollOffset;
            const size_t maxOffset = lastQueuePreviewCount - getVisibleQueueRowCount();
            if (direction < 0)
            {
                if (queueScrollOffset > 0)
                    queueScrollOffset--;
            }
            else if (queueScrollOffset < maxOffset)
            {
                queueScrollOffset++;
            }

            if (oldOffset != queueScrollOffset)
                log_info("[UI] F39 queue drawer swipe scrolled to offset=%zu.\n", queueScrollOffset);

            return 1;
        }

        int onQueueTouchDown(HolaNormalCoord pos)
        {
            queueTouchActive = false;
            queueTouchMoved = false;
            queueTouchStartPreviewIndex = invalidQueuePreviewIndex();

            if (hola_coords_inside_rect(pos, getQueueOverlayCloseRect()))
                return onQueuePressed();

            if (!hola_coords_inside_rect(pos, getQueueOverlayRect()))
            {
                queueOverlayVisible = false;
                log_info("[UI] F39 queue drawer dismissed by outside touch.\n");
                return 1;
            }

            queueTouchActive = true;
            queueTouchStartY = pos.y;
            queueTouchLastY = pos.y;
            queueTouchAccumY = 0;
            queueTouchStartPreviewIndex = getQueuePreviewIndexAt(pos);
            return 1;
        }

        int onQueueTouchMove(HolaNormalCoord pos)
        {
            if (!queueTouchActive)
                return 1;

            const int dy = pos.y - queueTouchLastY;
            const int totalDy = pos.y - queueTouchStartY;
            if (totalDy > 18 || totalDy < -18)
                queueTouchMoved = true;

            queueTouchAccumY += dy;
            queueTouchLastY = pos.y;

            const int scrollThreshold = 66;
            while (queueTouchAccumY <= -scrollThreshold)
            {
                onQueueScroll(1);
                queueTouchAccumY += scrollThreshold;
                queueTouchMoved = true;
            }

            while (queueTouchAccumY >= scrollThreshold)
            {
                onQueueScroll(-1);
                queueTouchAccumY -= scrollThreshold;
                queueTouchMoved = true;
            }

            return 1;
        }

        int onQueueTouchUp(HolaNormalCoord pos)
        {
            if (!queueTouchActive)
                return 1;

            const bool moved = queueTouchMoved;
            const size_t startPreviewIndex = queueTouchStartPreviewIndex;

            queueTouchActive = false;
            queueTouchMoved = false;
            queueTouchStartPreviewIndex = invalidQueuePreviewIndex();

            if (!hola_coords_inside_rect(pos, getQueueOverlayRect()))
                return 1;

            if (!moved && startPreviewIndex != invalidQueuePreviewIndex())
            {
                const size_t releasedPreviewIndex = getQueuePreviewIndexAt(pos);
                if (releasedPreviewIndex == startPreviewIndex)
                    return onQueueItemPressed(startPreviewIndex);
            }

            return 1;
        }

        int onQueueItemPressed(size_t previewIndex)
        {
            queueOverlayVisible = false;
            log_info(
                "[UI] F38 queue overlay item pressed. preview_index=%zu\n",
                previewIndex
            );
            return spotifymgr_ui_queue_select(previewIndex);
        }

        static bool isGamepadBackInteraction(HolaInteraction e)
        {
            return e.type == HOLA_INTERACTION_BUTTON && e.pos.x == -1 && e.pos.y == -1;
        }

        int onBackPressed()
        {
            if (playlistOverlayVisible)
            {
                if (playlistTrackMode)
                {
                    log_info("[UI] F48 gamepad B pressed in playlist tracks; going back to playlist list.\n");
                    return onPlaylistBackPressed();
                }

                playlistOverlayVisible = false;
                playlistTouchActive = false;
                playlistTouchMoved = false;
                playlistTouchStartIndex = invalidQueuePreviewIndex();
                log_info("[UI] F48 gamepad B closed playlist drawer.\n");
                return 1;
            }

            if (queueOverlayVisible)
            {
                queueOverlayVisible = false;
                queueTouchActive = false;
                queueTouchMoved = false;
                queueTouchStartPreviewIndex = invalidQueuePreviewIndex();
                log_info("[UI] F48 gamepad B closed queue drawer.\n");
                return 1;
            }

            return 0;
        }

        size_t getPlaylistIndexAt(HolaNormalCoord pos)
        {
            const bool libraryMode = playlistOverlayVisible && !playlistTrackMode;
            const size_t visibleCount = libraryMode ? getVisiblePlaylistGridCount() : getVisiblePlaylistRowCount();

            for (size_t i = 0; i < visibleCount; ++i)
            {
                const size_t playlistIndex = playlistScrollOffset + i;
                if (playlistIndex >= lastPlaylistCount)
                    break;

                const HolaRect rect = libraryMode ? getPlaylistGridCardRect(i) : getPlaylistRowRect(i);
                if (hola_coords_inside_rect(pos, rect))
                    return playlistIndex;
            }

            return invalidQueuePreviewIndex();
        }

        int onPlaylistScroll(int direction)
        {
            const size_t visibleCount = getActiveVisiblePlaylistCount();
            if (lastPlaylistCount <= visibleCount)
                return 1;

            const size_t oldOffset = playlistScrollOffset;
            const size_t maxOffset = lastPlaylistCount - visibleCount;
            if (direction < 0)
            {
                if (playlistScrollOffset > 0)
                    playlistScrollOffset--;
            }
            else if (playlistScrollOffset < maxOffset)
            {
                playlistScrollOffset++;
            }

            if (oldOffset != playlistScrollOffset)
                log_info("[UI] F43 playlist drawer scrolled to offset=%zu.\n", playlistScrollOffset);

            return 1;
        }

        int onPlaylistBackPressed()
        {
            if (!playlistTrackMode)
                return 1;

            playlistScrollOffset = 0;
            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();
            log_info("[UI] F48a playlist drawer back button pressed.\n");
            return spotifymgr_ui_playlist_back();
        }

        int onPlaylistLibraryTouchDown(HolaNormalCoord pos)
        {
            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();

            if (hola_coords_inside_rect(pos, getPlaylistLibraryMiniPlayerRect()))
            {
                if (hola_coords_inside_rect(pos, getPlaylistButtonRect()))
                    return onPlaylistPressed();
                if (hola_coords_inside_rect(pos, getPrevButtonRect()))
                    return onPrevPressed();
                if (hola_coords_inside_rect(pos, getPlayPauseButtonRect()))
                    return onPlayPausePressed();
                if (hola_coords_inside_rect(pos, getNextButtonRect()))
                    return onNextPressed();

                playlistOverlayVisible = false;
                playlistTouchActive = false;
                playlistTouchMoved = false;
                playlistTouchStartIndex = invalidQueuePreviewIndex();
                log_info("[UI] F56 playlist library closed by mini-player tap.\n");
                return 1;
            }

            if (!hola_coords_inside_rect(pos, getPlaylistLibraryGridRect()))
                return 1;

            playlistTouchActive = true;
            playlistTouchStartY = pos.y;
            playlistTouchLastY = pos.y;
            playlistTouchAccumY = 0;
            playlistTouchStartIndex = getPlaylistIndexAt(pos);
            return 1;
        }

        int onPlaylistLibraryTouchMove(HolaNormalCoord pos)
        {
            return onPlaylistTouchMove(pos);
        }

        int onPlaylistLibraryTouchUp(HolaNormalCoord pos)
        {
            if (!playlistTouchActive)
                return 1;

            const bool moved = playlistTouchMoved;
            const size_t startIndex = playlistTouchStartIndex;

            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();

            if (!hola_coords_inside_rect(pos, getPlaylistLibraryGridRect()))
                return 1;

            if (!moved && startIndex != invalidQueuePreviewIndex())
            {
                const size_t releasedIndex = getPlaylistIndexAt(pos);
                if (releasedIndex == startIndex)
                    return onPlaylistItemPressed(startIndex);
            }

            return 1;
        }

        int onPlaylistTouchDown(HolaNormalCoord pos)
        {
            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();

            if (playlistTrackMode && hola_coords_inside_rect(pos, getPlaylistOverlayBackRect()))
                return onPlaylistBackPressed();

            if (hola_coords_inside_rect(pos, getPlaylistOverlayCloseRect()))
                return onPlaylistPressed();

            if (!hola_coords_inside_rect(pos, getPlaylistOverlayRect()))
            {
                playlistOverlayVisible = false;
                log_info("[UI] F43 playlist drawer dismissed by outside touch.\n");
                return 1;
            }

            playlistTouchActive = true;
            playlistTouchStartY = pos.y;
            playlistTouchLastY = pos.y;
            playlistTouchAccumY = 0;
            playlistTouchStartIndex = getPlaylistIndexAt(pos);
            return 1;
        }

        int onPlaylistTouchMove(HolaNormalCoord pos)
        {
            if (!playlistTouchActive)
                return 1;

            const int dy = pos.y - playlistTouchLastY;
            const int totalDy = pos.y - playlistTouchStartY;
            if (totalDy > 18 || totalDy < -18)
                playlistTouchMoved = true;

            playlistTouchAccumY += dy;
            playlistTouchLastY = pos.y;

            const int scrollThreshold = 58;
            while (playlistTouchAccumY <= -scrollThreshold)
            {
                onPlaylistScroll(1);
                playlistTouchAccumY += scrollThreshold;
                playlistTouchMoved = true;
            }

            while (playlistTouchAccumY >= scrollThreshold)
            {
                onPlaylistScroll(-1);
                playlistTouchAccumY -= scrollThreshold;
                playlistTouchMoved = true;
            }

            return 1;
        }

        int onPlaylistTouchUp(HolaNormalCoord pos)
        {
            if (!playlistTouchActive)
                return 1;

            const bool moved = playlistTouchMoved;
            const size_t startIndex = playlistTouchStartIndex;

            playlistTouchActive = false;
            playlistTouchMoved = false;
            playlistTouchStartIndex = invalidQueuePreviewIndex();

            if (!hola_coords_inside_rect(pos, getPlaylistOverlayRect()))
                return 1;

            if (!moved && startIndex != invalidQueuePreviewIndex())
            {
                const size_t releasedIndex = getPlaylistIndexAt(pos);
                if (releasedIndex == startIndex)
                    return onPlaylistItemPressed(startIndex);
            }

            return 1;
        }

        int onPlaylistItemPressed(size_t playlistIndex)
        {
            if (playlistTrackMode)
            {
                playlistOverlayVisible = false;
                log_info(
                    "[UI] F44 playlist track row pressed. track_index=%zu\n",
                    playlistIndex
                );
                return spotifymgr_ui_playlist_track_select(playlistIndex);
            }

            playlistScrollOffset = 0;
            log_info(
                "[UI] F44 playlist overlay item pressed. playlist_index=%zu\n",
                playlistIndex
            );
            return spotifymgr_ui_playlist_select(playlistIndex);
        }

        int onShufflePressed()
        {
            log_info("[UI] F36 shuffle button pressed; queueing real options command.\n");
            return spotifymgr_ui_transport_shuffle();
        }

        int onRepeatPressed()
        {
            log_info("[UI] F36 repeat button pressed; queueing real options command.\n");
            return spotifymgr_ui_transport_repeat();
        }

        int onPrevPressed()
        {
            log_info("[UI] F35 prev button pressed; queueing real transport command.\n");
            return spotifymgr_ui_transport_prev();
        }

        int onPlayPausePressed()
        {
            log_info("[UI] F35 play/pause button pressed; queueing real transport command.\n");
            return spotifymgr_ui_transport_play_pause();
        }

        int onNextPressed()
        {
            log_info("[UI] F35 next button pressed; queueing real transport command.\n");
            return spotifymgr_ui_transport_next();
        }

        static int onShufflePressed_forwarder(void* state)
        {
            return static_cast<HolaSceneDemo*>(state)->onShufflePressed();
        }

        static int onRepeatPressed_forwarder(void* state)
        {
            return static_cast<HolaSceneDemo*>(state)->onRepeatPressed();
        }

        static int onPrevPressed_forwarder(void* state)
        {
            return static_cast<HolaSceneDemo*>(state)->onPrevPressed();
        }

        static int onPlayPausePressed_forwarder(void* state)
        {
            return static_cast<HolaSceneDemo*>(state)->onPlayPausePressed();
        }

        static int onNextPressed_forwarder(void* state)
        {
            return static_cast<HolaSceneDemo*>(state)->onNextPressed();
        }

        bool queueOverlayVisible = false;
        size_t queueScrollOffset = 0;
        size_t lastQueuePreviewCount = 0;
        bool queueTouchActive = false;
        bool queueTouchMoved = false;
        int queueTouchStartY = 0;
        int queueTouchLastY = 0;
        int queueTouchAccumY = 0;
        size_t queueTouchStartPreviewIndex = (size_t)-1;

        bool playlistOverlayVisible = false;
        size_t playlistScrollOffset = 0;
        size_t lastPlaylistCount = 0;
        bool playlistTouchActive = false;
        bool playlistTouchMoved = false;
        int playlistTouchStartY = 0;
        int playlistTouchLastY = 0;
        int playlistTouchAccumY = 0;
        size_t playlistTouchStartIndex = (size_t)-1;

        char currentTimeDisplay[32] = "0:00";
        char durationTimeDisplay[32] = "0:00";
        char queueItemDisplay[CONNECT_STATE_QUEUE_PREVIEW_MAX][192] = {{0}};
        char queueItemSubtitleDisplay[CONNECT_STATE_QUEUE_PREVIEW_MAX][96] = {{0}};
        char playlistItemDisplay[SPOTIFYMGR_PLAYLIST_NAME_MAX + 32] = {0};
        char playlistItemSubtitleDisplay[SPOTIFYMGR_PLAYLIST_URI_MAX + 32] = {0};

        HolaTextElement playlistOverlayTitle = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_TOP_LEFT,
                668,
                38
            },
            font_bold,
            (char*)"Playlists",
            (SDL_Color){ 255, 255, 255, 255 }
        );

        HolaTextElement playlistOverlaySubtitle = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_TOP_LEFT,
                668,
                88
            },
            font_regular,
            (char*)"No playlists loaded yet",
            (SDL_Color){ 185, 185, 185, 255 }
        );

        HolaTextElement queueOverlayTitle = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_TOP_LEFT,
                28,
                38
            },
            font_bold,
            (char*)"Up next",
            (SDL_Color){ 255, 255, 255, 255 }
        );

        HolaTextElement queueOverlaySubtitle = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_TOP_LEFT,
                28,
                88
            },
            font_regular,
            (char*)"Queue is empty",
            (SDL_Color){ 185, 185, 185, 255 }
        );

        HolaTextElement queueItemText[CONNECT_STATE_QUEUE_PREVIEW_MAX] = {
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[0], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[1], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[2], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[3], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[4], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[5], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[6], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[7], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[8], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[9], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[10], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[11], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[12], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[13], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[14], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[15], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[16], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[17], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[18], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[19], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[20], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[21], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[22], (SDL_Color){ 235, 235, 235, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 160 }, font_regular, queueItemDisplay[23], (SDL_Color){ 235, 235, 235, 255 })
        };

        HolaTextElement queueItemSubtitleText[CONNECT_STATE_QUEUE_PREVIEW_MAX] = {
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[0], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[1], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[2], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[3], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[4], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[5], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[6], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[7], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[8], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[9], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[10], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[11], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[12], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[13], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[14], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[15], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[16], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[17], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[18], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[19], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[20], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[21], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[22], (SDL_Color){ 170, 170, 170, 255 }),
            HolaTextElement((HolaCoords){ HOLA_ANCHOR_TOP_LEFT, 110, 190 }, font_regular, queueItemSubtitleDisplay[23], (SDL_Color){ 170, 170, 170, 255 })
        };

        HolaTextElement nowPlayingLabel = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER,
                getDimensions().w / 2,
                530
            },
            font_bold,
            (char*)"No track selected yet",
            (SDL_Color){ 180, 180, 180, 255 }
        );

        HolaTextElement titleText = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER,
                getDimensions().w / 2,
                600
            },
            font_title,
            (char*)"",
            (SDL_Color){ 255, 255, 255, 255 }
        );

        HolaTextElement artistText = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER,
                getDimensions().w / 2,
                675
            },
            font_regular,
            (char*)"",
            (SDL_Color){ 220, 220, 220, 255 }
        );

        HolaTextElement albumText = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER,
                getDimensions().w / 2,
                730
            },
            font_regular,
            (char*)"",
            (SDL_Color){ 170, 170, 170, 255 }
        );

        HolaTextElement currentTimeText = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER_RIGHT,
                385,
                844
            },
            font_regular,
            currentTimeDisplay,
            (SDL_Color){ 180, 180, 180, 255 }
        );

        HolaTextElement durationTimeText = HolaTextElement(
            (HolaCoords){
                HOLA_ANCHOR_CENTER_LEFT,
                1535,
                844
            },
            font_regular,
            durationTimeDisplay,
            (SDL_Color){ 180, 180, 180, 255 }
        );

        UiColor progressGradientLeft = (UiColor){ 30, 215, 96, 255 };
        UiColor progressGradientRight = (UiColor){ 30, 215, 96, 255 };
        bool controllerGradientInitialized = false;
        Uint32 lastControllerGradientRefreshMs = 0;
        u32 lastLoggedLeftColor = 0;
        u32 lastLoggedRightColor = 0;
};
