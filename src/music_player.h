#ifndef __MUSIC_PLAYER_H__
#define __MUSIC_PLAYER_H__

#include "tuya_cloud_types.h"

#define MUSIC_LIST_MAX 120
#define MUSIC_TITLE_MAX 96

/** Initialize audio codec + MP3 player (on-board speaker). */
OPERATE_RET music_player_init(void);

/** Add song ID (or share URL) to playlist and play it. */
OPERATE_RET music_player_add(const char *song_input);

/** Play a comma-separated list of song IDs as a manual queue (optionally
 *  shuffled). After the last song the player returns to the live random chart. */
OPERATE_RET music_player_play_manual_queue(const char *ids_csv, BOOL_T shuffle);
/** Re-shuffle the active manual queue and restart from its first song. */
OPERATE_RET music_player_reshuffle_queue(void);
/** 0 = live random chart, 1 = ordered queue, 2 = shuffled queue. */
int music_player_manual_mode(void);
/** 1-based position and size of the active manual queue (0 in chart mode). */
int music_player_manual_pos(void);
int music_player_manual_count(void);

/** Play song by numeric ID without changing playlist. */
OPERATE_RET music_player_play_id(const char *song_id);

/** Playback control */
OPERATE_RET music_player_resume(void);
OPERATE_RET music_player_pause(void);
OPERATE_RET music_player_next(void);
OPERATE_RET music_player_prev(void);
OPERATE_RET music_player_stop(void);
OPERATE_RET music_player_remove(const char *song_id);
OPERATE_RET music_player_clear(void);
OPERATE_RET music_player_set_volume(int volume);

/** Fetch NetEase Cloud top chart (飙升榜) in real time into the playlist.
 *  Keeps a small 3-song lookahead cache filled from live random chart positions. */
OPERATE_RET music_player_refresh_toplist(void);
BOOL_T music_player_toplist_loaded(void);
/** Total songs in the chart (trackCount), e.g. 99 */
int music_player_total(void);
/** 1-based chart position of cached slot `index`, 0 if manual/unknown */
int music_player_chart_pos_at(int index);

/** Search NetEase Cloud songs; writes a JSON array of {id,title,duration} */
OPERATE_RET music_player_search(const char *keyword, char *out, size_t cap);
OPERATE_RET music_player_search_page(const char *keyword, int offset,
                                     char *out, size_t cap);

/** Called periodically to auto-advance to the next song */
void music_player_tick(void);

/** Play externally decoded PCM (16 kHz mono int16) e.g. Bluetooth A2DP sink */
void music_player_external_pcm(const int16_t *pcm, uint32_t samples);

/** Real-time 17-band spectrum (0..100 per band), derived from decoded PCM */
int music_spectrum_get(int band);
BOOL_T music_spectrum_active(void);
/** Raw low-end envelope (0..100), decaying kick strength (0..100), kick counter */
int music_bass_energy(void);
int music_bass_flux(void);
uint32_t music_beat_tick(void);
/** UTC epoch seconds from an HTTP Date header (0 if unavailable) */
uint32_t music_player_http_time(void);

/** Status queries */
int music_player_get_volume(void);
int music_player_get_elapsed(void);   /* seconds played */
int music_player_get_duration(void);  /* seconds total, 0 if unknown */
int music_player_count(void);
int music_player_current_index(void);
BOOL_T music_player_is_playing(void);
BOOL_T music_player_is_paused(void);
const char *music_player_song_at(int index);
const char *music_player_title_at(int index);
const char *music_player_current_id(void);
const char *music_player_next_id(void);
/** Next ID inside the manual queue ("" when the last song is playing) */
const char *music_player_manual_next_id(void);

#endif /* __MUSIC_PLAYER_H__ */
