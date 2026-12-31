/**
 * @file music_player.c
 * @brief Playlist + NetEase Cloud MP3 playback through on-board speaker
 *
 * Uses the official public outer URL:
 *   http://music.163.com/song/media/outer/url?id=<song_id>.mp3
 * which 302-redirects to the CDN MP3 stream (Referer/UA headers are added
 * by datasink_url.c). The SDK player decodes MP3 and outputs to the
 * on-board audio codec (speaker enable pin P39).
 */
#include "tal_api.h"
#include "tkl_output.h"
#include "tdl_audio_manage.h"
#include "svc_ai_player.h"
#include "board_com_api.h"
#include "http_session.h"
#include "tuya_tls.h"
#include "cJSON.h"
#include "music_player.h"
#include "bt_audio.h"

/* Defined in audio_player/src/consumer/consumer_speaker.c */
extern void (*t5ai_audio_spectrum_hook)(const int16_t *pcm, uint32_t samples);
static void utf8_safe_copy(char *dst, size_t cap, const char *src);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define NETEASE_URL_FMT "http://music.163.com/song/media/outer/url?id=%s.mp3"
#define NETEASE_URL_MAX 128
#define TOPLIST_PATH    "/api/v3/playlist/detail?id=19723756&n=99"

#define POSTLIST_PATH   "/api/v3/playlist/detail?id=19723756&n=1"
#define SONG_DETAIL_FMT "/api/v3/song/detail?c=%s"

/* Live chart lookup: no full 99-song snapshot and no fixed rolling window.
 * Only RCACHE_MAX songs (current + short lookahead) are held; each refill
 * queries the live NetEase chart again so ranking changes take effect at once.
 * When playback advances past the first slot, RCACHE_SHIFT (1) played song is
 * dropped and the worker fetches the next chart position online. */
#define RCACHE_MAX      3
#define RCACHE_SHIFT    1
#define LIVE_SKIP_MAX   8
#define TOPLIST_BUF_MAX (32 * 1024)

static TDL_AUDIO_HANDLE_T sg_audio_hdl = NULL;
static AI_PLAYER_HANDLE sg_player = NULL;
static MUTEX_HANDLE sg_lock = NULL;
static MUTEX_HANDLE sg_play_mux = NULL; /* serializes play/stop/next transitions */

static char sg_list[RCACHE_MAX][24] = {0};
static char sg_titles[RCACHE_MAX][MUSIC_TITLE_MAX] = {0};
static int  sg_durations[RCACHE_MAX] = {0}; /* seconds */
static int  sg_chart_pos[RCACHE_MAX] = {0}; /* 1-based chart position, 0 = manual */
static int  sg_count = 0;                   /* cached songs (0..RCACHE_MAX) */
static int  sg_cur = -1;                    /* current slot in the cache */
static volatile int sg_toplist_loaded = 0;
static uint32_t sg_play_start_ms = 0;
static uint32_t sg_pause_ms = 0; /* timestamp when paused, 0 = not paused */
static int sg_volume = 80;
static BOOL_T sg_auto_next = FALSE;
static volatile BOOL_T sg_skip_unavailable = FALSE;
static char sg_url[NETEASE_URL_MAX] = {0};

static int  sg_chart_total = 0;  /* live chart trackCount for display */

/* Manual user playlist queue (independent of the live random chart). */
#define MANUAL_MAX 50
static char sg_manual_ids[MANUAL_MAX][24] = {0};
static int  sg_manual_count = 0;
static int  sg_manual_pos = -1;  /* -1 = not in manual queue mode */
static int  sg_manual_shuffle = 0; /* 1 = shuffled queue, 0 = in order */

/* Recently played songs, so random chart picks never replay a fresh track. */
#define RECENT_MAX 24
static char sg_recent_ids[RECENT_MAX][24] = {0};
static int  sg_recent_pos[RECENT_MAX] = {0};
static int  sg_recent_head = 0;
static int  sg_recent_n = 0;

static BOOL_T sg_refill_busy = FALSE;
static THREAD_HANDLE sg_refill_thread = NULL;

static void rcache_kick_refill(void);
static void rcache_wait_idle(uint32_t timeout_ms);
static OPERATE_RET play_index_core(int idx, BOOL_T auto_next);
static OPERATE_RET stop_core(void);

static void lock(void)
{
    if (sg_lock != NULL) {
        tal_mutex_lock(sg_lock);
    }
}

static void unlock(void)
{
    if (sg_lock != NULL) {
        tal_mutex_unlock(sg_lock);
    }
}

static void play_lock(void)
{
    if (sg_play_mux != NULL) {
        tal_mutex_lock(sg_play_mux);
    }
}

static void play_unlock(void)
{
    if (sg_play_mux != NULL) {
        tal_mutex_unlock(sg_play_mux);
    }
}

/** Remember a started song (id + chart position) in a small ring */
static void recent_add(const char *id, int pos)
{
    if (id == NULL || id[0] == '\0') {
        return;
    }
    lock();
    int slot = sg_recent_head;
    snprintf(sg_recent_ids[slot], sizeof(sg_recent_ids[0]), "%s", id);
    sg_recent_pos[slot] = pos;
    sg_recent_head = (slot + 1) % RECENT_MAX;
    if (sg_recent_n < RECENT_MAX) {
        sg_recent_n++;
    }
    unlock();
}

static BOOL_T recent_has_id(const char *id)
{
    BOOL_T hit = FALSE;
    lock();
    for (int i = 0; i < sg_recent_n; i++) {
        if (strcmp(sg_recent_ids[i], id) == 0) {
            hit = TRUE;
            break;
        }
    }
    unlock();
    return hit;
}

static BOOL_T cache_has_id(const char *id)
{
    BOOL_T hit = FALSE;
    lock();
    for (int i = 0; i < sg_count; i++) {
        if (strcmp(sg_list[i], id) == 0) {
            hit = TRUE;
            break;
        }
    }
    unlock();
    return hit;
}

typedef struct {
    char id[24];
    char title[MUSIC_TITLE_MAX];
    int  dur;
    int  pos;
} song_meta_t;

OPERATE_RET music_player_stop(void);

/* Custom output consumer: routes decoded PCM either to the on-board speaker
 * or to the Bluetooth A2DP-source stream when the BT master role is active. */
static OPERATE_RET mc_open(PLAYER_CONSUMER_HANDLE *handle)
{
    *handle = (PLAYER_CONSUMER_HANDLE)sg_audio_hdl;
    return OPRT_OK;
}

static OPERATE_RET mc_close(PLAYER_CONSUMER_HANDLE handle)
{
    (void)handle;
    return OPRT_OK;
}

static OPERATE_RET mc_start(PLAYER_CONSUMER_HANDLE handle)
{
    (void)handle;
    return OPRT_OK;
}

static OPERATE_RET mc_stop(PLAYER_CONSUMER_HANDLE handle)
{
    (void)handle;
    if (sg_audio_hdl != NULL) {
        (void)tdl_audio_play_stop(sg_audio_hdl);
    }
    return OPRT_OK;
}

static OPERATE_RET mc_write(PLAYER_CONSUMER_HANDLE handle, const void *buf, uint32_t len)
{
    (void)handle;
    if (buf == NULL || len < 2) {
        return OPRT_OK;
    }
    if (t5ai_audio_spectrum_hook != NULL) {
        t5ai_audio_spectrum_hook((const int16_t *)buf, len / 2);
    }
    if (sg_audio_hdl != NULL) {
        return tdl_audio_play(sg_audio_hdl, (uint8_t *)buf, len);
    }
    return OPRT_OK;
}

static OPERATE_RET mc_set_volume(PLAYER_CONSUMER_HANDLE handle, uint32_t volume)
{
    (void)handle;
    (void)volume;
    return OPRT_OK;
}

static AI_PLAYER_CONSUMER_T sg_my_consumer = {
    .open = mc_open,
    .close = mc_close,
    .start = mc_start,
    .write = mc_write,
    .stop = mc_stop,
    .set_volume = mc_set_volume,
};

static void __audio_frame_cb(TDL_AUDIO_FRAME_FORMAT_E type, TDL_AUDIO_STATUS_E status,
                             uint8_t *data, uint32_t len)
{
    (void)type;
    (void)status;
    (void)data;
    (void)len;
}

/** Extract numeric song ID from a plain ID or a NetEase share URL */
static BOOL_T extract_id(const char *input, char *out, size_t out_len)
{
    const char *p = input;
    const char *q = NULL;
    size_t n = 0;

    out[0] = '\0';
    if (input == NULL || out_len == 0) {
        return FALSE;
    }
    q = input;
    while ((q = strstr(q, "id=")) != NULL) {
        if (q == input || !isalpha((unsigned char)q[-1])) {
            p = q + 3;
            break;
        }
        q += 3;
    }
    while (*p != '\0' && !isdigit((unsigned char)*p)) {
        p++;
    }
    while (*p != '\0' && isdigit((unsigned char)*p) && (n + 1) < out_len) {
        out[n++] = *p++;
    }
    out[n] = '\0';
    return (n > 0) ? TRUE : FALSE;
}

/* ------------------------------------------------------------------------- */
/* Real-time 17-band spectrum (Goertzel on decoded 16 kHz 16-bit mono PCM)   */
/* ------------------------------------------------------------------------- */
#define SPECTRUM_BANDS 17
/* 1024 samples @ 16 kHz = 64 ms -> 15.6 Hz resolution, enough to separate
 * the 30 Hz..2500 Hz log-spaced bands (30, 40, 52, ... 2500 Hz). */
#define GOERTZEL_N     1024
#define SPEC_AVG_BLOCKS 1   /* one 64 ms block per update */
/* Q15 coefficients for 2*cos(2*pi*f/16000), f = 30..2500 Hz log-spaced */
static const int32_t sg_goertzel_coeff[SPECTRUM_BANDS] = {
    65531, 65528, 65522, 65512, 65494, 65464, 65411, 65318, 65157,
    64878, 64394, 63556, 62107, 59614, 55358, 48191, 36410,
};
static int16_t sg_spec_pcm[GOERTZEL_N] = {0};
static int32_t sg_spec_win[GOERTZEL_N] = {0};
static int sg_spec_pos = 0;
static uint32_t sg_spec_acc[SPECTRUM_BANDS] = {0};
static int sg_spec_blk = 0;
static uint16_t sg_spec_val[SPECTRUM_BANDS] = {0}; /* Q10: 0..1000 => 0..100 */
/* Per-band slow average (Q8), used as the dynamic reference level so every
 * band fluctuates visibly around the middle of the scale instead of pinning
 * at full height (which made only one or two columns appear to move). */
static uint32_t sg_spec_mean_q8[SPECTRUM_BANDS];
static uint32_t sg_spec_last_ms = 0;

/* Raw low-end dynamics, kept separate from the AGC-normalised spectrum above.
 * music_spectrum_get() flattens every band around 55 %, which hides kick
 * transients; the light show needs the real bass envelope and beat onsets. */
static uint32_t sg_bass_avg_q8 = 0;   /* slow loudness reference (~2 s) */
static int      sg_bass_env = 0;      /* 0..100 smoothed bass intensity */
static int      sg_bass_flux = 0;     /* 0..100 decaying onset strength */
static uint32_t sg_beat_seq = 0;      /* incremented on each detected kick */
static uint32_t sg_beat_ms = 0;

static void spectrum_update(void)
{
    int avg[SPECTRUM_BANDS];

    for (int b = 0; b < SPECTRUM_BANDS; b++) {
        avg[b] = (int)(sg_spec_acc[b] / SPEC_AVG_BLOCKS);
        sg_spec_acc[b] = 0;

        /* Track the band's own slow loudness (time constant ~2 s) */
        uint32_t q = (uint32_t)avg[b] << 8;
        if (sg_spec_mean_q8[b] == 0) {
            sg_spec_mean_q8[b] = q;
        } else {
            int32_t m = (int32_t)sg_spec_mean_q8[b];
            m += ((int32_t)q - m) / 32;
            if (m < 0) {
                m = 0;
            }
            sg_spec_mean_q8[b] = (uint32_t)m;
        }
        int mean = (int)(sg_spec_mean_q8[b] >> 8);

        /* Map instantaneous level relative to the band's own average so the
         * bar sits around 55 % and swings 0..100 % with the music. */
        int v = 0;
        if (avg[b] > 0 && mean >= 2) {
            v = (avg[b] * 55) / mean;
            if (v > 100) {
                v = 100;
            }
        } else if (avg[b] > 0) {
            v = avg[b] * 6;
            if (v > 100) {
                v = 100;
            }
        }

        int cur = (int)sg_spec_val[b];
        int tgt = v * 10;
        /* Quick attack, medium release: lively equalizer motion */
        if (tgt > cur) {
            cur += (tgt - cur) / 2;
        } else {
            cur -= (cur - tgt) / 5;
        }
        sg_spec_val[b] = (uint16_t)cur;
    }
    sg_spec_last_ms = tal_system_get_millisecond();
}

/** Update the bass envelope and detect kick onsets once per PCM block */
static void bass_update(uint32_t raw)
{
    if (raw > 1000000u) raw = 1000000u;
    uint32_t q = raw << 8;
    if (sg_bass_avg_q8 == 0) {
        sg_bass_avg_q8 = q;
    } else {
        int32_t m = (int32_t)sg_bass_avg_q8;
        m += ((int32_t)q - m) / 32;
        if (m < 0) m = 0;
        sg_bass_avg_q8 = (uint32_t)m;
    }
    uint32_t avg = sg_bass_avg_q8 >> 8;

    /* Intensity relative to the slow reference, clamped to 0..100 */
    int lvl = (avg > 0) ? (int)((uint64_t)raw * 55 / (avg + 1))
                        : (int)(raw * 6);
    if (lvl > 100) lvl = 100;
    /* Fast attack, slow release: visible swell that follows the bass line */
    if (lvl > sg_bass_env) {
        sg_bass_env += ((lvl - sg_bass_env) * 3) / 4 + 1;
    } else {
        sg_bass_env -= (sg_bass_env - lvl) / 6 + 1;
    }
    if (sg_bass_env < 0) sg_bass_env = 0;
    if (sg_bass_env > 100) sg_bass_env = 100;
    if (sg_bass_flux > 0) {
        sg_bass_flux -= (sg_bass_flux / 4 + 1);
        if (sg_bass_flux < 0) sg_bass_flux = 0;
    }

    /* Adaptive onset: low end jumps >=30 % above its slow average,
     * with a 160 ms refractory window (up to ~6 beats/s). Lower threshold
     * and wider band catch softer / higher kick drums that previously lagged. */
    if (raw > avg && avg > 0 && raw > 8) {
        int rel = (int)(((uint64_t)(raw - avg) * 100) / avg);
        uint32_t now = tal_system_get_millisecond();
        if (rel >= 30 && (uint32_t)(now - sg_beat_ms) >= 160) {
            sg_beat_ms = now;
            sg_beat_seq++;
            int strength = rel / 2;
            if (strength > 100) strength = 100;
            if (strength > sg_bass_flux) sg_bass_flux = strength;
        }
    }
}

/** Called from consumer_speaker_write() with decoded PCM samples. */
void music_spectrum_feed(const int16_t *pcm, uint32_t samples)
{
    for (uint32_t i = 0; i < samples; i++) {
        sg_spec_pcm[sg_spec_pos++] = pcm[i];
        if (sg_spec_pos < GOERTZEL_N) {
            continue;
        }
        sg_spec_pos = 0;
        /* Parabolic (Hann-like) window to suppress spectral leakage between
         * neighbouring bands: w(k) = 4*k*(N-1-k)/(N-1)^2 */
        const int64_t denom = (int64_t)(GOERTZEL_N - 1) * (GOERTZEL_N - 1);
        for (int k = 0; k < GOERTZEL_N; k++) {
            int64_t w = ((int64_t)4 * k * (GOERTZEL_N - 1 - k) * 32767) / denom;
            sg_spec_win[k] = ((int32_t)sg_spec_pcm[k] * (int32_t)w) >> 15;
        }
        uint32_t low_mag = 0;
        for (int b = 0; b < SPECTRUM_BANDS; b++) {
            int32_t coeff = sg_goertzel_coeff[b];
            int32_t s1 = 0, s2 = 0;
            for (int k = 0; k < GOERTZEL_N; k++) {
                int32_t s0 = sg_spec_win[k]
                             + (int32_t)(((int64_t)coeff * s1) >> 15) - s2;
                s2 = s1;
                s1 = s0;
            }
            /* magnitude estimate (phase independent enough after abs-sum) */
            uint32_t mag = (uint32_t)(abs(s1) + abs(s2)) >> 10;
            if (b < 6) low_mag += mag;   /* 30..115 Hz: kick drum / bass */
            sg_spec_acc[b] += mag;
        }
        if (++sg_spec_blk >= SPEC_AVG_BLOCKS) {
            sg_spec_blk = 0;
            spectrum_update();
            bass_update(low_mag / SPEC_AVG_BLOCKS);
        }
    }
}

int music_spectrum_get(int band)
{
    if (band < 0 || band >= SPECTRUM_BANDS || sg_spec_last_ms == 0) {
        return 0;
    }
    /* When paused / stopped no PCM arrives; decay the visualisation to 0 */
    if ((uint32_t)(tal_system_get_millisecond() - sg_spec_last_ms) > 800) {
        return 0;
    }
    return (int)(sg_spec_val[band] / 10);
}

static void spectrum_reset(void)
{
    memset(sg_spec_val, 0, sizeof(sg_spec_val));
    memset(sg_spec_acc, 0, sizeof(sg_spec_acc));
    memset(sg_spec_mean_q8, 0, sizeof(sg_spec_mean_q8));
    sg_spec_pos = 0;
    sg_spec_blk = 0;
    sg_spec_last_ms = 0;
    sg_bass_avg_q8 = 0;
    sg_bass_env = 0;
    sg_bass_flux = 0;
    sg_beat_seq = 0;
    sg_beat_ms = 0;
}

BOOL_T music_spectrum_active(void)
{
    return (sg_spec_last_ms != 0 &&
            (tal_system_get_millisecond() - sg_spec_last_ms) < 600) ? TRUE : FALSE;
}

/** 0..100 sustained bass intensity (0 when no audio is playing) */
int music_bass_energy(void)
{
    return music_spectrum_active() ? sg_bass_env : 0;
}

/** 0..100 decaying strength of the most recent kick onset */
int music_bass_flux(void)
{
    return music_spectrum_active() ? sg_bass_flux : 0;
}

/** Monotonically increasing kick counter; the LED task compares it per frame */
uint32_t music_beat_tick(void)
{
    return sg_beat_seq;
}

/* ------------------------------------------------------------------------- */
/* Raw socket MP3 streamer (bypasses coreHTTP strict header parser on CDN)   */
/* ------------------------------------------------------------------------- */
static volatile BOOL_T sg_stream_exited = FALSE;
static volatile uint32_t sg_stream_gen = 0; /* session token: isolates old streams */
static THREAD_HANDLE sg_stream_thread = NULL;
static char sg_stream_path[256] = {0};

/* DNS is on the critical path of every Range resume. CDN nodes are stable for
 * the lifetime of a song, so reuse the resolved IP and only re-resolve after a
 * failed connect (or when the host changes). */
static char sg_dns_host[128] = {0};
static TUYA_IP_ADDR_T sg_dns_ip = 0;

static int connect_http_host(const char *host, uint16_t port)
{
    TUYA_IP_ADDR_T ip = 0;
    lock();
    BOOL_T cached = (sg_dns_ip != 0 &&
                     strncmp(sg_dns_host, host, sizeof(sg_dns_host) - 1) == 0);
    if (cached) {
        ip = sg_dns_ip;
    }
    unlock();
    if (!cached) {
        if (tal_net_gethostbyname(host, &ip) != OPRT_OK) {
            PR_ERR("dns fail: %s", host);
            return -1;
        }
        lock();
        snprintf(sg_dns_host, sizeof(sg_dns_host), "%s", host);
        sg_dns_ip = ip;
        unlock();
    }
    int fd = tal_net_socket_create(PROTOCOL_TCP);
    if (fd < 0) {
        return -1;
    }
    tal_net_set_timeout(fd, 15000, TRANS_RECV);
    (void)tal_net_set_bufsize(fd, 32768, TRANS_RECV);
    if (tal_net_connect(fd, ip, port) != OPRT_OK) {
        tal_net_close(fd);
        if (cached) {
            lock();
            if (sg_dns_ip == ip) {
                sg_dns_ip = 0;   /* node changed: fresh lookup next time */
            }
            unlock();
        }
        return -1;
    }
    return fd;
}

/** Send GET and read response headers; returns body offset or -1 */
static int http_get_raw(int fd, const char *host, const char *path, uint32_t range_from,
                        char *buf, size_t cap, int *total_read)
{
    char req[1024] = {0};
    int n = 0;
    if (range_from > 0) {
        n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Referer: https://music.163.com/\r\n"
                     "User-Agent: Mozilla/5.0\r\n"
                     "Range: bytes=%u-\r\n"
                     "Connection: close\r\n\r\n",
                     path, host, (unsigned)range_from);
    } else {
        n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Referer: https://music.163.com/\r\n"
                     "User-Agent: Mozilla/5.0\r\n"
                     "Connection: close\r\n\r\n",
                     path, host);
    }
    if (n <= 0 || n >= (int)sizeof(req)) {
        return -1;
    }
    if (tal_net_send(fd, req, (uint32_t)n) != n) {
        return -1;
    }
    int total = 0;
    while (total < (int)cap - 1) {
        int r = tal_net_recv(fd, buf + total, (uint32_t)(cap - 1 - total));
        if (r <= 0) {
            return -1;
        }
        total += r;
        buf[total] = '\0';
        char *e = strstr(buf, "\r\n\r\n");
        if (e != NULL) {
            *total_read = total;
            return (int)(e + 4 - buf);
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Whole-song PSRAM ring buffer                                              */
/*                                                                           */
/* Keeping a whole MP3 in PSRAM decouples socket reading from the audio       */
/* player's 48 KB ring, so playback never depends on TCP back-pressure. When */
/* the connection stalls near buffer underrun the stream thread reconnects    */
/* and resumes with an HTTP Range request.                                    */
/* ------------------------------------------------------------------------- */
static uint8_t *sg_ring = NULL;
static uint32_t sg_ring_cap = 0;
static volatile uint32_t sg_ring_w = 0; /* bytes received into the ring */
static volatile uint32_t sg_ring_r = 0; /* bytes fed to the player */
static volatile BOOL_T sg_ring_eof = FALSE;
static volatile BOOL_T sg_feeder_exited = TRUE;
static THREAD_HANDLE sg_feeder_thread = NULL;

static void ring_alloc_once(void)
{
    static const uint32_t want[] = {
        6 * 1024 * 1024, 4 * 1024 * 1024, 2 * 1024 * 1024,
        1024 * 1024, 512 * 1024, 256 * 1024,
    };
    int free_ps = 0;

    if (sg_ring != NULL) {
        return;
    }
    free_ps = tal_psram_get_free_heap_size();
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        if (free_ps > 0 && (int)want[i] > free_ps - 64 * 1024) {
            continue;
        }
        uint8_t *p = tal_psram_malloc(want[i]);
        if (p != NULL) {
            sg_ring = p;
            sg_ring_cap = want[i];
            break;
        }
    }
    if (sg_ring == NULL) {
        uint8_t *p = tal_psram_malloc(512 * 1024);
        if (p != NULL) {
            sg_ring = p;
            sg_ring_cap = 512 * 1024;
        }
    }
    PR_NOTICE("song ring buffer: %u bytes (psram free %d)", sg_ring_cap, free_ps);
}

/** Resolve the NetEase outer URL redirect to the CDN host + path */
static BOOL_T resolve_cdn_url(const char *song_path, char *cdn_host, size_t host_cap,
                              char *cdn_path, size_t path_cap)
{
    char hdr[2048] = {0};
    int total = 0;
    int fd = connect_http_host("music.163.com", 80);
    char *loc = NULL;
    char *slash = NULL;
    char *eol = NULL;

    if (fd < 0) {
        return FALSE;
    }
    int body_off = http_get_raw(fd, "music.163.com", song_path, 0, hdr, sizeof(hdr), &total);
    tal_net_close(fd);
    if (body_off <= 0) {
        return FALSE;
    }
    loc = strstr(hdr, "Location: http://");
    if (loc == NULL) {
        loc = strstr(hdr, "location: http://");
    }
    if (loc == NULL) {
        PR_WARN("no 302 Location for song %s", song_path);
        return FALSE;
    }
    loc += strlen("Location: http://");
    if (loc >= hdr + body_off) {
        return FALSE;
    }
    if (strstr(loc, "/404") != NULL) {
        PR_WARN("song unavailable on NetEase CDN (404), skip");
        return FALSE;
    }
    slash = strchr(loc, '/');
    if (slash == NULL) {
        return FALSE;
    }
    size_t hlen = (size_t)(slash - loc);
    if (hlen == 0 || hlen >= host_cap) {
        return FALSE;
    }
    memcpy(cdn_host, loc, hlen);
    cdn_host[hlen] = '\0';
    eol = strstr(slash, "\r\n");
    size_t plen = (eol != NULL) ? (size_t)(eol - slash) : strlen(slash);
    if (plen == 0 || plen >= path_cap) {
        return FALSE;
    }
    memcpy(cdn_path, slash, plen);
    cdn_path[plen] = '\0';
    return TRUE;
}

/** Copy n bytes into the PSRAM ring at *wpos, waiting while the ring is full */
static void ring_write(const uint8_t *data, uint32_t n, uint32_t *wpos, uint32_t gen)
{
#define WRITE_CURRENT (sg_stream_gen == gen)
    while (n > 0 && WRITE_CURRENT) {
        uint32_t room = sg_ring_cap - (*wpos - sg_ring_r);
        if (room == 0) {
            tal_system_sleep(50);
            continue;
        }
        uint32_t off = *wpos % sg_ring_cap;
        uint32_t chunk = sg_ring_cap - off;
        if (chunk > room) {
            chunk = room;
        }
        if (chunk > n) {
            chunk = n;
        }
        memcpy(sg_ring + off, data, chunk);
        *wpos += chunk;
        sg_ring_w = *wpos;
        data += chunk;
        n -= chunk;
    }
#undef WRITE_CURRENT
}

static void stream_thread(void *arg)
{
    (void)arg;
    char hdr[2048] = {0};
    char cdn_host[128] = {0};
    char cdn_path[1024] = {0};
    BOOL_T reached_eof = FALSE;
    uint32_t gen = sg_stream_gen;
    uint32_t wpos = 0;
    int reconnects = 0;
    int no_progress = 0;
    int early_resumes = 0;
    uint32_t stream_start_ms = tal_system_get_millisecond();
#define STREAM_CURRENT (sg_stream_gen == gen)

    if (!resolve_cdn_url(sg_stream_path, cdn_host, sizeof(cdn_host),
                         cdn_path, sizeof(cdn_path))) {
        goto out;
    }
    if (sg_ring == NULL || !STREAM_CURRENT) {
        goto out;
    }

    while (STREAM_CURRENT) {
        int total = 0;
        int body_off = 0;
        BOOL_T is206 = FALSE;
        BOOL_T is200 = FALSE;
        uint32_t skip = 0;

        int fd = connect_http_host(cdn_host, 80);
        if (fd < 0) {
            if (++no_progress > 6) {
                break;
            }
            tal_system_sleep(200);
            continue;
        }
        body_off = http_get_raw(fd, cdn_host, cdn_path, wpos, hdr, sizeof(hdr), &total);
        if (body_off <= 0) {
            tal_net_close(fd);
            if (++no_progress > 6) {
                break;
            }
            tal_system_sleep(200);
            continue;
        }
        is206 = (strstr(hdr, "206 Partial Content") != NULL);
        is200 = (strstr(hdr, "200 OK") != NULL);
        if (wpos == 0) {
            if (!is200) {
                PR_ERR("CDN stream http failed: %.80s", hdr);
                tal_net_close(fd);
                break;
            }
        } else if (!is206) {
            /* CDN token may have expired: refresh the redirect URL once */
            PR_WARN("range resume at %u failed (%.40s), refreshing URL", wpos, hdr);
            tal_net_close(fd);
            if (++no_progress > 6) {
                break;
            }
            if (!resolve_cdn_url(sg_stream_path, cdn_host, sizeof(cdn_host),
                                 cdn_path, sizeof(cdn_path))) {
                break;
            }
            continue;
        }
        if (wpos > 0 && is200) {
            skip = wpos; /* server ignored Range: discard already-stored bytes */
        }
        PR_NOTICE("streaming from %s at %u bytes (reconnect %d, initial body %d)",
                  cdn_host, wpos, reconnects, total - body_off);

        if (total > body_off) {
            uint8_t *p = (uint8_t *)(hdr + body_off);
            uint32_t n = (uint32_t)(total - body_off);
            if (skip >= n) {
                skip -= n;
            } else {
                ring_write(p + skip, n - skip, &wpos, gen);
                skip = 0;
            }
        }

        /* A shorter recv timeout during startup detects the CDN's first
         * burst pause in 200 ms instead of 500 ms, while the ring still has
         * enough audio to cover the Range-resume round trip. */
        BOOL_T startup_now = (tal_system_get_millisecond() - stream_start_ms) < 15000;
        tal_net_set_timeout(fd, startup_now ? 200 : 500, TRANS_RECV);
        int timeouts = 0;
        BOOL_T stalled = FALSE;
        uint32_t wpos_before = wpos;
        while (STREAM_CURRENT) {
            uint32_t rpos = sg_ring_r;
            if (wpos - rpos >= sg_ring_cap) {
                tal_system_sleep(50);
                continue;
            }
            uint32_t room = sg_ring_cap - (wpos - rpos);
            uint32_t off = wpos % sg_ring_cap;
            uint32_t chunk = sg_ring_cap - off;
            if (chunk > room) {
                chunk = room;
            }
            if (chunk > 1024) {
                chunk = 1024;
            }
            int n = tal_net_recv(fd, sg_ring + off, chunk);
            if (!STREAM_CURRENT) {
                break;
            }
            if (n > 0) {
                timeouts = 0;
                uint32_t got = (uint32_t)n;
                if (skip > 0) {
                    if (got <= skip) {
                        skip -= got;
                        continue;
                    }
                    memmove(sg_ring + off, sg_ring + off + skip, got - skip);
                    got -= skip;
                    skip = 0;
                }
                wpos += got;
                sg_ring_w = wpos;
            } else if (n == 0) {
                reached_eof = TRUE;
                break;
            } else {
                timeouts++;
                uint32_t avail = wpos - sg_ring_r;
                if (timeouts == 1 || timeouts >= 6) {
                    PR_WARN("stream recv ret=%d timeout %d at %u bytes (buffered %u)",
                            n, timeouts, wpos, avail);
                }
                /* During the first 15 s the CDN often sends one ~20-28 KB
                 * burst then pauses 1-2 s. Resume while there is still up to
                 * 2 s buffered (32 KB @128 kbps) instead of waiting until the
                 * decoder has drained the ring; cap the early resumes so a
                 * jittery link cannot turn into a reconnect storm. */
                BOOL_T startup = (tal_system_get_millisecond() - stream_start_ms) < 15000;
                BOOL_T early = (startup && early_resumes < 3);
                if ((early && timeouts >= 1 && avail < 32 * 1024) ||
                    (startup && timeouts >= 1 && avail < 16 * 1024) ||
                    (timeouts >= 2 && avail < 8 * 1024) || timeouts >= 8) {
                    if (early) {
                        early_resumes++;
                        PR_NOTICE("startup early resume at %u bytes (buffered %u)",
                                  wpos, avail);
                    }
                    stalled = TRUE;
                    break;
                }
                tal_system_sleep(20);
            }
        }
        tal_net_close(fd);
        if (!STREAM_CURRENT || reached_eof) {
            break;
        }
        if (stalled) {
            reconnects++;
            if (wpos > wpos_before) {
                no_progress = 0;
            } else {
                no_progress++;
            }
            if (reconnects > 80 || no_progress > 6) {
                PR_ERR("stream stalled too many times at %u bytes", wpos);
                break;
            }
            continue;
        }
        break;
    }
    PR_NOTICE("stream ended: received %u bytes, eof=%d, current=%d, reconnects=%d",
              wpos, (int)reached_eof, (int)STREAM_CURRENT, reconnects);

out:
    if (STREAM_CURRENT) {
        if (reached_eof) {
            sg_ring_eof = TRUE; /* feeder signals EOF once the ring is drained */
        } else {
            /* Aborted stream: let music_player_tick() advance to next song */
            sg_skip_unavailable = TRUE;
            (void)tuya_ai_player_stop(sg_player);
        }
    }
    sg_stream_exited = TRUE;
#undef STREAM_CURRENT
}

/** Feeder: drains the PSRAM ring into the audio player at playback pace. */
static void feeder_thread(void *arg)
{
    (void)arg;
    uint32_t gen = sg_stream_gen;
    uint32_t rpos = 0;
    uint32_t fed_total = 0;
#define FEED_CURRENT (sg_stream_gen == gen)

    /* Pre-buffer 16 KB before feeding the decoder: smaller than a typical
     * ~24 KB initial CDN burst so playback starts immediately, larger than
     * the decoder's internal buffer to ride out a short burst pause. */
    while (FEED_CURRENT && !sg_ring_eof &&
           (sg_ring_w - sg_ring_r) < (16 * 1024 + 512)) {
        tal_system_sleep(20);
    }

    uint32_t first_feed_ms = tal_system_get_millisecond();
    while (FEED_CURRENT) {
        if (sg_player != NULL &&
            tuya_ai_player_get_state(sg_player) == AI_PLAYER_PAUSED) {
            tal_system_sleep(50);
            continue;
        }
        uint32_t wpos = sg_ring_w;
        if (rpos < wpos) {
            uint32_t off = rpos % sg_ring_cap;
            uint32_t chunk = wpos - rpos;
            if (chunk > 1024) {
                chunk = 1024;
            }
            if (chunk > sg_ring_cap - off) {
                chunk = sg_ring_cap - off;
            }
            if (tuya_ai_player_feed(sg_player, sg_ring + off, chunk) != OPRT_OK) {
                if (FEED_CURRENT) {
                    PR_WARN("feed rejected after %u bytes, state=%d", fed_total,
                            (int)tuya_ai_player_get_state(sg_player));
                }
                break;
            }
            rpos += chunk;
            sg_ring_r = rpos;
            fed_total += chunk;
            if (fed_total == chunk) {
                PR_NOTICE("feeder first feed after %u ms (prebuf %u B)",
                          (unsigned)(tal_system_get_millisecond() - first_feed_ms),
                          (unsigned)chunk);
            }
        } else if (sg_ring_eof) {
            (void)tuya_ai_player_feed(sg_player, NULL, 0); /* EOF */
            PR_NOTICE("feeder EOF after %u bytes", fed_total);
            break;
        } else {
            tal_system_sleep(10);
        }
    }
    sg_feeder_exited = TRUE;
#undef FEED_CURRENT
}

static void stream_session_end(void)
{
    sg_stream_gen++; /* invalidate reader + feeder of the previous song */
}

static void stream_thread_join(void)
{
    if (sg_stream_thread != NULL) {
        for (int i = 0; i < 300 && !sg_stream_exited; i++) {
            tal_system_sleep(10);
        }
        if (!sg_stream_exited) {
            PR_ERR("stream thread stuck, force delete");
            tal_thread_delete(sg_stream_thread);
        }
        sg_stream_thread = NULL;
    }
    if (sg_feeder_thread != NULL) {
        /* The player has been stopped first, so a feed() blocked on the ring
         * returns immediately and the feeder exits within ~50 ms. */
        for (int i = 0; i < 300 && !sg_feeder_exited; i++) {
            tal_system_sleep(10);
        }
        if (!sg_feeder_exited) {
            PR_ERR("feeder thread stuck, force delete");
            tal_thread_delete(sg_feeder_thread);
        }
        sg_feeder_thread = NULL;
    }
}

/** When playback advances past the first slot, drop the played RCACHE_SHIFT
 *  songs and let the worker fetch the next live chart position. */
static int cache_shift_for_play(int idx)
{
    BOOL_T shifted = FALSE;

    lock();
    if (idx >= RCACHE_SHIFT && sg_count > RCACHE_SHIFT) {
        int remain = sg_count - RCACHE_SHIFT;
        for (int i = 0; i < remain; i++) {
            memcpy(sg_list[i], sg_list[i + RCACHE_SHIFT], sizeof(sg_list[0]));
            memcpy(sg_titles[i], sg_titles[i + RCACHE_SHIFT], MUSIC_TITLE_MAX);
            sg_durations[i] = sg_durations[i + RCACHE_SHIFT];
            sg_chart_pos[i] = sg_chart_pos[i + RCACHE_SHIFT];
        }
        sg_count = remain;
        idx = 0;
        shifted = TRUE;
        PR_NOTICE("song cache shifted: %d kept, live chart total %d", remain,
                  sg_chart_total);
    }
    unlock();
    if (shifted) {
        rcache_kick_refill();
    }
    return idx;
}

/** Pick the cache slot after `from`, waiting for a live chart fetch when the
 *  slot is beyond the currently cached window. */
static int prepare_next_index(int from)
{
    int nxt = from + 1;

    for (int tries = 0; tries < 3; tries++) {
        lock();
        int count = sg_count;
        unlock();
        if (nxt < count) {
            return nxt;
        }
        if (count == 0) {
            return -1;
        }
        /* Cache is full and we are at its tail: drop the played front song so
         * the worker can fetch the next live chart position. */
        if (count >= RCACHE_MAX) {
            nxt = cache_shift_for_play(nxt);
        }
        rcache_kick_refill();
        rcache_wait_idle(10000);
    }
    lock();
    int ok = (nxt < sg_count) ? nxt : -1;
    unlock();
    return ok;
}

static OPERATE_RET play_index_core(int idx, BOOL_T auto_next)
{
    if (sg_player == NULL) {
        return OPRT_COM_ERROR;
    }
    idx = cache_shift_for_play(idx);
    lock();
    if (idx < 0 || idx >= sg_count) {
        unlock();
        return OPRT_COM_ERROR;
    }
    char song[24] = {0};
    snprintf(song, sizeof(song), "%s", sg_list[idx]);
    int count = sg_count;
    int cpos = sg_chart_pos[idx];
    unlock();

    /* End the old session, then stop the player FIRST: resetting the ring
     * buffer unblocks a feed() that is waiting on a full ring (e.g. while
     * paused), so the old stream thread exits within ~50 ms. */
    stream_session_end();
    (void)tuya_ai_player_stop(sg_player);
    stream_thread_join();
    spectrum_reset();
    if (sg_ring == NULL) {
        ring_alloc_once();
        if (sg_ring == NULL) {
            PR_ERR("no PSRAM for song buffer");
            return OPRT_COM_ERROR;
        }
    }
    sg_ring_w = 0;
    sg_ring_r = 0;
    sg_ring_eof = FALSE;
    OPERATE_RET rt = tuya_ai_player_start(sg_player, AI_PLAYER_SRC_MEM,
                                          NULL, AI_AUDIO_CODEC_MP3);
    if (rt == OPRT_OK) {
        sg_cur = idx;
        sg_auto_next = auto_next;
        sg_skip_unavailable = FALSE;
        sg_play_start_ms = tal_system_get_millisecond();
        sg_pause_ms = 0;
        snprintf(sg_stream_path, sizeof(sg_stream_path),
                 "/song/media/outer/url?id=%s.mp3", song);
        sg_stream_exited = FALSE;
        sg_feeder_exited = FALSE;
        THREAD_CFG_T cfg = {0};
        cfg.stackDepth = 1024 * 8;
        cfg.priority = THREAD_PRIO_2;
        cfg.thrdname = "music_stream";
        if (tal_thread_create_and_start(&sg_stream_thread, NULL, NULL,
                                        stream_thread, NULL, &cfg) != OPRT_OK) {
            sg_stream_thread = NULL;
            sg_feeder_exited = TRUE;
            (void)tuya_ai_player_stop(sg_player);
            return OPRT_COM_ERROR;
        }
        THREAD_CFG_T fcfg = {0};
        fcfg.stackDepth = 1024 * 4;
        fcfg.priority = THREAD_PRIO_2;
        fcfg.thrdname = "music_feed";
        if (tal_thread_create_and_start(&sg_feeder_thread, NULL, NULL,
                                        feeder_thread, NULL, &fcfg) != OPRT_OK) {
            PR_ERR("feeder thread create failed");
            sg_feeder_thread = NULL;
            sg_feeder_exited = TRUE;
            stream_session_end();
            (void)tuya_ai_player_stop(sg_player);
            stream_thread_join();
            return OPRT_COM_ERROR;
        }
        recent_add(song, cpos);
        PR_NOTICE("playing NetEase song %s (cache %d/%d, live chart total %d, ring %u KB)",
                  song, idx + 1, count, sg_chart_total, sg_ring_cap / 1024);
    } else {
        PR_ERR("play song %s failed: %d", song, rt);
    }
    return rt;
}

OPERATE_RET music_player_init(void)
{
    OPERATE_RET rt = OPRT_OK;
    AI_PLAYER_CFG_T cfg = {.sample = 16000, .datebits = 16, .channel = 1};

    if (sg_lock == NULL) {
        (void)tal_mutex_create_init(&sg_lock);
    }
    if (sg_play_mux == NULL) {
        (void)tal_mutex_create_init(&sg_play_mux);
    }
    ring_alloc_once();
    PR_NOTICE("music cache: psram free %d, heap free %d",
              tal_psram_get_free_heap_size(), tal_system_get_free_heap_size());
    rt = board_register_hardware();
    if (rt != OPRT_OK) {
        PR_ERR("board_register_hardware fail: %d", rt);
        return rt;
    }
    rt = tdl_audio_find(AUDIO_CODEC_NAME, &sg_audio_hdl);
    if (rt != OPRT_OK) {
        PR_ERR("tdl_audio_find fail: %d", rt);
        return rt;
    }
    rt = tdl_audio_open(sg_audio_hdl, __audio_frame_cb);
    if (rt != OPRT_OK) {
        PR_ERR("tdl_audio_open fail: %d", rt);
        return rt;
    }
    tuya_tls_init();
    rt = tuya_ai_player_service_init(&cfg);
    if (rt != OPRT_OK) {
        PR_ERR("player service init fail: %d", rt);
        return rt;
    }
    rt = tuya_ai_player_create(AI_PLAYER_MODE_FOREGROUND, &sg_player);
    if (rt != OPRT_OK) {
        PR_ERR("player create fail: %d", rt);
        return rt;
    }
    t5ai_audio_spectrum_hook = music_spectrum_feed;
    (void)tuya_ai_player_set_consumer(&sg_my_consumer);
    (void)tuya_ai_player_set_volume(sg_player, sg_volume);
    PR_NOTICE("music player ready (on-board speaker)");
    return OPRT_OK;
}

/** Raw socket GET until connection close (avoids coreHTTP premature-close failures) */
static int http_get_raw_all(const char *host, const char *path, char *buf, size_t cap)
{
    char *hdr = malloc(2048); /* keep large buffer off thread stacks */
    int fd = connect_http_host(host, 80);
    int total = 0;
    int copied = 0;
    int err_streak = 0;
    int clen = 0;

    if (hdr == NULL || fd < 0) {
        free(hdr);
        if (fd >= 0) tal_net_close(fd);
        return -1;
    }
    tal_net_set_timeout(fd, 15000, TRANS_RECV);
    (void)tal_net_set_bufsize(fd, 32768, TRANS_RECV);
    PR_NOTICE("http_get connected %s", host);
    int body_off = http_get_raw(fd, host, path, 0, hdr, 2048, &total);
    PR_NOTICE("http_get hdr %d/%d", body_off, total);
    if (body_off <= 0 || strstr(hdr, "200 OK") == NULL) {
        tal_net_close(fd);
        free(hdr);
        return -1;
    }
    /* NetEase API answers with Connection: keep-alive; never wait for FIN. */
    char *cl = strstr(hdr, "Content-Length:");
    if (cl == NULL) {
        cl = strstr(hdr, "content-length:");
    }
    if (cl != NULL) {
        clen = atoi(cl + 15);
    }
    if (total > body_off) {
        copied = total - body_off;
        if (clen > 0 && copied > clen) {
            copied = clen;
        }
        if (copied > (int)cap - 1) {
            copied = (int)cap - 1;
        }
        memcpy(buf, hdr + body_off, (size_t)copied);
        buf[copied] = '\0';
    }
    free(hdr);
    while (copied < (int)cap - 1) {
        if (clen > 0 && copied >= clen) {
            break;
        }
        int want = (int)cap - 1 - copied;
        if (clen > 0 && clen - copied < want) {
            want = clen - copied;
        }
        int n = tal_net_recv(fd, buf + copied, (uint32_t)want);
        if (n > 0) {
            err_streak = 0;
            copied += n;
            buf[copied] = '\0';
        } else if (n == 0) {
            break;
        } else if (++err_streak >= 10) {
            break;
        } else {
            tal_system_sleep(50);
        }
    }
    tal_net_close(fd);
    return copied;
}

/** Copy UTF-8 without cutting in the middle of a multi-byte character */
static void utf8_safe_copy(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    if (src == NULL || cap == 0) {
        return;
    }
    while (src[n] != '\0' && n + 1 < cap) {
        unsigned char c = (unsigned char)src[n];
        size_t step = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        size_t avail = strlen(src + n);
        if (avail < step || n + step >= cap) {
            break;
        }
        memcpy(dst + n, src + n, step);
        n += step;
    }
    dst[n] = '\0';
}

static void url_encode_utf8(const char *src, char *dst, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *src != '\0' && n + 3 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            dst[n++] = (char)c;
        } else {
            dst[n++] = '%';
            dst[n++] = hex[c >> 4];
            dst[n++] = hex[c & 0x0F];
        }
    }
    dst[n] = '\0';
}

/** Fetch metadata + playability for up to 8 song ids in one small request
 *  (GET /api/v3/song/detail?c=[{"id":"..."},...]  ≈ 18 KB for 8 songs).
 *  Songs whose privilege pl == 0 would redirect to /404 and are dropped.
 *  Returns number of playable songs written to out[] (order preserved),
 *  or -1 on network/parse error. */
static int fetch_songs_meta(const char ids[][24], const int *chart_pos, int n,
                            song_meta_t *out, int out_max)
{
    char raw_json[256] = {0};
    char enc[512] = {0};
    char path[600] = {0};
    int off = 0;
    int written = 0;
    char *buf = NULL;
    cJSON *root = NULL;
    cJSON *songs = NULL;
    cJSON *privs = NULL;

    off = snprintf(raw_json, sizeof(raw_json), "[");
    for (int i = 0; i < n && off < (int)sizeof(raw_json) - 32; i++) {
        off += snprintf(raw_json + off, sizeof(raw_json) - (size_t)off,
                        "%s{\"id\":\"%s\"}", (i > 0) ? "," : "", ids[i]);
    }
    snprintf(raw_json + off, sizeof(raw_json) - (size_t)off, "]");
    url_encode_utf8(raw_json, enc, sizeof(enc));
    snprintf(path, sizeof(path), SONG_DETAIL_FMT, enc);

    buf = malloc(TOPLIST_BUF_MAX);
    if (buf == NULL) {
        return -1;
    }
    int total = http_get_raw_all("music.163.com", path, buf, TOPLIST_BUF_MAX);
    if (total <= 0) {
        free(buf);
        return -1;
    }
    buf[total] = '\0';
    root = cJSON_Parse(buf);
    free(buf);
    if (root == NULL) {
        return -1;
    }
    songs = cJSON_GetObjectItemCaseSensitive(root, "songs");
    privs = cJSON_GetObjectItemCaseSensitive(root, "privileges");
    if (!cJSON_IsArray(songs)) {
        cJSON_Delete(root);
        return -1;
    }
    for (int i = 0; i < n && written < out_max; i++) {
        cJSON *s = NULL;
        cJSON *hit = NULL;
        cJSON_ArrayForEach(s, songs) {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(s, "id");
            if (cJSON_IsNumber(id)) {
                char sid[24] = {0};
                snprintf(sid, sizeof(sid), "%.0f", id->valuedouble);
                if (strcmp(sid, ids[i]) == 0) {
                    hit = s;
                    break;
                }
            }
        }
        if (hit == NULL) {
            continue;
        }
        if (cJSON_IsArray(privs)) {
            cJSON *p = NULL;
            BOOL_T blocked = FALSE;
            cJSON_ArrayForEach(p, privs) {
                cJSON *pid = cJSON_GetObjectItemCaseSensitive(p, "id");
                if (!cJSON_IsNumber(pid)) {
                    continue;
                }
                char pid_s[24] = {0};
                snprintf(pid_s, sizeof(pid_s), "%.0f", pid->valuedouble);
                if (strcmp(pid_s, ids[i]) != 0) {
                    continue;
                }
                cJSON *pl = cJSON_GetObjectItemCaseSensitive(p, "pl");
                if (cJSON_IsNumber(pl) && pl->valuedouble <= 0) {
                    blocked = TRUE;
                }
                break;
            }
            if (blocked) {
                continue;
            }
        }
        cJSON *name = cJSON_GetObjectItemCaseSensitive(hit, "name");
        cJSON *ar = cJSON_GetObjectItemCaseSensitive(hit, "ar");
        const char *artist = "";
        if (cJSON_IsArray(ar) && cJSON_GetArraySize(ar) > 0) {
            cJSON *an = cJSON_GetObjectItemCaseSensitive(
                cJSON_GetArrayItem(ar, 0), "name");
            if (cJSON_IsString(an)) {
                artist = an->valuestring;
            }
        }
        char full_title[256] = {0};
        snprintf(full_title, sizeof(full_title), "%s - %s",
                 cJSON_IsString(name) ? name->valuestring : ids[i], artist);
        song_meta_t *m = &out[written++];
        snprintf(m->id, sizeof(m->id), "%s", ids[i]);
        utf8_safe_copy(m->title, sizeof(m->title), full_title);
        cJSON *dt = cJSON_GetObjectItemCaseSensitive(hit, "dt");
        m->dur = (cJSON_IsNumber(dt) && dt->valuedouble > 0)
                     ? (int)(dt->valuedouble / 1000.0) : 0;
        m->pos = (chart_pos != NULL) ? chart_pos[i] : 0;
    }
    cJSON_Delete(root);
    return written;
}

static uint32_t sg_rand_state = 0;

static uint32_t live_rand_u32(void)
{
    if (sg_rand_state == 0) {
        sg_rand_state = tal_system_get_millisecond() | 1u;
    }
    sg_rand_state = sg_rand_state * 1664525u + 1013904223u;
    return sg_rand_state;
}

/** Unbiased 0..n-1 from the LCG high bits (low bits have a short period) */
static uint32_t rand_below(uint32_t n)
{
    if (n == 0) {
        return 0;
    }
    if (n > 0xFFFFFFu) {
        return live_rand_u32() % n;
    }
    uint32_t v = live_rand_u32() >> 8;
    uint32_t lim = 0xFFFFFFu - (0xFFFFFFu % n);
    while (v > lim) {
        v = live_rand_u32() >> 8;
    }
    return v % n;
}

/** Pick a random chart position (1..total) absent from cache and recent play */
static int pick_random_chart_pos(int total)
{
    if (total <= 0) {
        return 1;
    }
    lock();
    int fallback = 1 + (int)rand_below((uint32_t)total);
    for (int tries = 0; tries < LIVE_SKIP_MAX * 3; tries++) {
        int p = 1 + (int)rand_below((uint32_t)total);
        BOOL_T dup = FALSE;
        for (int i = 0; i < sg_count; i++) {
            if (sg_chart_pos[i] == p) {
                dup = TRUE;
                break;
            }
        }
        if (!dup) {
            for (int i = 0; i < sg_recent_n; i++) {
                if (sg_recent_pos[i] == p) {
                    dup = TRUE;
                    break;
                }
            }
        }
        if (!dup) {
            unlock();
            return p;
        }
    }
    unlock();
    return fallback;
}

/** Query the live NetEase chart every time we need a song, then pick a random
 *  position and fetch its metadata/playability. No 99-song snapshot is kept.
 *  Returns 1 (playable song written), 0 (unavailable), -1 (network/parse error). */
static int fetch_live_chart_song(song_meta_t *out)
{
    char *buf = malloc(TOPLIST_BUF_MAX);
    if (buf == NULL) {
        return -1;
    }
    int total = 0;
    for (int attempt = 0; attempt < 2 && total <= 0; attempt++) {
        total = http_get_raw_all("music.163.com", POSTLIST_PATH, buf, TOPLIST_BUF_MAX);
    }
    if (total <= 0) {
        free(buf);
        return -1;
    }
    buf[total] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (root == NULL) {
        return -1;
    }
    cJSON *playlist = cJSON_GetObjectItemCaseSensitive(root, "playlist");
    cJSON *ids = cJSON_GetObjectItemCaseSensitive(playlist, "trackIds");
    cJSON *tc = cJSON_GetObjectItemCaseSensitive(playlist, "trackCount");
    int len = cJSON_IsArray(ids) ? cJSON_GetArraySize(ids) : 0;
    if (len > MUSIC_LIST_MAX) {
        len = MUSIC_LIST_MAX;
    }
    if (cJSON_IsNumber(tc) && (int)tc->valuedouble > len) {
        lock();
        sg_chart_total = (int)tc->valuedouble;
        unlock();
    } else {
        lock();
        sg_chart_total = len;
        unlock();
    }
    int got = -1;
    if (len > 0) {
        for (int tries = 0; tries < LIVE_SKIP_MAX; tries++) {
            int pos = pick_random_chart_pos(len);
            cJSON *it = cJSON_GetArrayItem(ids, pos - 1);
            cJSON *id_node = (it != NULL)
                                 ? cJSON_GetObjectItemCaseSensitive(it, "id") : NULL;
            if (!cJSON_IsNumber(id_node)) {
                got = 0;
                continue;
            }
            char batch[1][24];
            int bpos[1] = {pos};
            snprintf(batch[0], sizeof(batch[0]), "%.0f", id_node->valuedouble);
            if (recent_has_id(batch[0]) || cache_has_id(batch[0])) {
                PR_NOTICE("live chart fetch pos %d/%d skipped (recent/cached)", pos, len);
                got = 0;
                continue;
            }
            PR_NOTICE("live chart fetch pos %d/%d id %s", pos, len, batch[0]);
            got = fetch_songs_meta((const char (*)[24])batch, bpos, 1, out, 1);
            if (got > 0) {
                break;
            }
            if (got < 0) {
                break;
            }
        }
    }
    cJSON_Delete(root);
    return got;
}

/** Append one song to the rolling cache (caller holds the lock). */
static void cache_append(const song_meta_t *m)
{
    if (sg_count >= RCACHE_MAX) {
        return;
    }
    snprintf(sg_list[sg_count], sizeof(sg_list[0]), "%s", m->id);
    utf8_safe_copy(sg_titles[sg_count], MUSIC_TITLE_MAX, m->title);
    sg_durations[sg_count] = m->dur;
    sg_chart_pos[sg_count] = m->pos;
    sg_count++;
}

/** Fetch up to (target - sg_count) live playable songs (used by refresh). */
static int cache_fill_blocking(int target)
{
    for (;;) {
        lock();
        int want = target - sg_count;
        unlock();
        if (want <= 0) {
            break;
        }
        song_meta_t meta;
        int got = fetch_live_chart_song(&meta);
        if (got <= 0) {
            PR_WARN("live chart fetch failed (%d)", got);
            break;
        }
        lock();
        cache_append(&meta);
        unlock();
    }
    lock();
    int count = sg_count;
    unlock();
    return count;
}

static void refill_worker(void *arg)
{
    (void)arg;
    for (;;) {
        lock();
        int want = RCACHE_MAX - sg_count;
        unlock();
        if (want <= 0) {
            break;
        }
        song_meta_t meta;
        int got = fetch_live_chart_song(&meta);
        if (got <= 0) {
            PR_WARN("live chart refill failed (%d)", got);
            break;
        }
        lock();
        cache_append(&meta);
        unlock();
    }
    lock();
    sg_refill_busy = FALSE;
    sg_refill_thread = NULL;
    unlock();
}

/** Start the background worker that tops the cache up to RCACHE_MAX songs. */
static void rcache_kick_refill(void)
{
    lock();
    if (sg_refill_busy || sg_lock == NULL || sg_count >= RCACHE_MAX) {
        unlock();
        return;
    }
    sg_refill_busy = TRUE;
    unlock();
    THREAD_CFG_T cfg = {0};
    cfg.stackDepth = 1024 * 8;
    cfg.priority = THREAD_PRIO_4;
    cfg.thrdname = "song_cache";
    if (tal_thread_create_and_start(&sg_refill_thread, NULL, NULL,
                                    refill_worker, NULL, &cfg) != OPRT_OK) {
        lock();
        sg_refill_busy = FALSE;
        sg_refill_thread = NULL;
        unlock();
    }
}

static void rcache_wait_idle(uint32_t timeout_ms)
{
    uint32_t t0 = tal_system_get_millisecond();
    while ((uint32_t)(tal_system_get_millisecond() - t0) < timeout_ms) {
        lock();
        BOOL_T busy = sg_refill_busy;
        unlock();
        if (!busy) {
            break;
        }
        tal_system_sleep(50);
    }
}

/** Refresh the live chart: keep the current song playing, then fetch a few
 *  random playable songs from the live chart into the small lookahead cache. */
OPERATE_RET music_player_refresh_toplist(void)
{
    if (sg_lock == NULL) {
        return OPRT_COM_ERROR;
    }
    rcache_wait_idle(20000);
    sg_manual_count = 0;
    sg_manual_pos = -1;
    sg_manual_shuffle = 0;

    BOOL_T playing = music_player_is_playing() || music_player_is_paused();
    char keep_id[24] = {0};
    char keep_title[MUSIC_TITLE_MAX] = {0};
    int keep_dur = 0;
    int keep_pos = 0;

    lock();
    if (playing && sg_cur >= 0 && sg_cur < sg_count) {
        snprintf(keep_id, sizeof(keep_id), "%s", sg_list[sg_cur]);
        snprintf(keep_title, sizeof(keep_title), "%s", sg_titles[sg_cur]);
        keep_dur = sg_durations[sg_cur];
        keep_pos = sg_chart_pos[sg_cur];
    }
    sg_count = 0;
    sg_cur = -1;
    memset(sg_list, 0, sizeof(sg_list));
    memset(sg_titles, 0, sizeof(sg_titles));
    memset(sg_durations, 0, sizeof(sg_durations));
    memset(sg_chart_pos, 0, sizeof(sg_chart_pos));
    if (keep_id[0] != '\0') {
        snprintf(sg_list[0], sizeof(sg_list[0]), "%s", keep_id);
        snprintf(sg_titles[0], MUSIC_TITLE_MAX, "%s", keep_title);
        sg_durations[0] = keep_dur;
        sg_chart_pos[0] = keep_pos;
        sg_count = 1;
        sg_cur = 0;
    }
    sg_toplist_loaded = 1;
    unlock();

    (void)cache_fill_blocking(RCACHE_MAX);
    PR_NOTICE("toplist refreshed (live random): chart total %d, cached %d, playing=%d",
              sg_chart_total, sg_count, (int)playing);
    return (sg_count > 0) ? OPRT_OK : OPRT_COM_ERROR;
}

BOOL_T music_player_toplist_loaded(void)
{
    return sg_toplist_loaded ? TRUE : FALSE;
}

int music_player_total(void)
{
    return sg_chart_total;
}

int music_player_chart_pos_at(int index)
{
    if (index < 0 || index >= sg_count) {
        return 0;
    }
    return sg_chart_pos[index];
}

OPERATE_RET music_player_search_page(const char *keyword, int offset,
                                     char *out, size_t cap)
{
    char q[128] = {0};
    char path[512] = {0};
    char *buf = NULL;
    cJSON *root = NULL;
    cJSON *arr = NULL;
    char *rendered = NULL;
    OPERATE_RET rt = OPRT_COM_ERROR;

    if (keyword == NULL || keyword[0] == '\0' || out == NULL || cap == 0) {
        return OPRT_INVALID_PARM;
    }
    if (offset < 0) {
        offset = 0;
    }
    out[0] = '\0';
    url_encode_utf8(keyword, q, sizeof(q));
    snprintf(path, sizeof(path),
             "/api/search/get/web?csrf_token=&hlpretag=&hlposttag=&s=%s"
             "&type=1&offset=%d&total=true&limit=12", q, offset);
    buf = malloc(48 * 1024);
    if (buf == NULL) {
        return OPRT_COM_ERROR;
    }
    int total = http_get_raw_all("music.163.com", path, buf, 48 * 1024);
    PR_NOTICE("search '%s' got %d bytes", keyword, total);
    if (total <= 0) {
        goto out;
    }
    buf[total] = '\0';
    root = cJSON_Parse(buf);
    cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    cJSON *songs = cJSON_GetObjectItemCaseSensitive(result, "songs");
    if (!cJSON_IsArray(songs)) {
        goto out;
    }
    arr = cJSON_CreateArray();
    cJSON *s = NULL;
    cJSON_ArrayForEach(s, songs) {
        cJSON *id = cJSON_GetObjectItemCaseSensitive(s, "id");
        if (!cJSON_IsNumber(id)) {
            continue;
        }
        char id_str[24] = {0};
        snprintf(id_str, sizeof(id_str), "%.0f", id->valuedouble);
        cJSON *name = cJSON_GetObjectItemCaseSensitive(s, "name");
        cJSON *ar = cJSON_GetObjectItemCaseSensitive(s, "artists");
        const char *artist = "";
        if (cJSON_IsArray(ar) && cJSON_GetArraySize(ar) > 0) {
            cJSON *an = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(ar, 0), "name");
            if (cJSON_IsString(an)) {
                artist = an->valuestring;
            }
        }
        char full_title[256] = {0};
        char title[MUSIC_TITLE_MAX] = {0};
        snprintf(full_title, sizeof(full_title), "%s - %s",
                 cJSON_IsString(name) ? name->valuestring : id_str, artist);
        utf8_safe_copy(title, sizeof(title), full_title);
        cJSON *dur = cJSON_GetObjectItemCaseSensitive(s, "duration");
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", id_str);
        cJSON_AddStringToObject(item, "title", title);
        cJSON_AddNumberToObject(item, "duration",
                                cJSON_IsNumber(dur) ? (int)(dur->valuedouble / 1000.0) : 0);
        cJSON_AddItemToArray(arr, item);
    }
    rendered = cJSON_PrintUnformatted(arr);
    if (rendered != NULL) {
        snprintf(out, cap, "%s", rendered);
        rt = OPRT_OK;
    }

out:
    if (rendered != NULL) {
        cJSON_free(rendered);
    }
    if (arr != NULL) {
        cJSON_Delete(arr);
    }
    if (root != NULL) {
        cJSON_Delete(root);
    }
    free(buf);
    return rt;
}

OPERATE_RET music_player_search(const char *keyword, char *out, size_t cap)
{
    return music_player_search_page(keyword, 0, out, cap);
}

/** Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm) */
static uint32_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint32_t)((int64_t)era * 146097 + (int)doe - 719468);
}

/** UTC epoch seconds read from an HTTP Date header; 0 when unavailable.
 *  Clock-mode fallback for boards whose Tuya time service has not synced. */
uint32_t music_player_http_time(void)
{
    char hdr[2048] = {0};
    int total = 0;
    int fd = connect_http_host("music.163.com", 80);
    if (fd < 0) {
        return 0;
    }
    int off = http_get_raw(fd, "music.163.com", "/", 0, hdr, sizeof(hdr), &total);
    tal_net_close(fd);
    if (off <= 0) {
        return 0;
    }
    const char *d = strstr(hdr, "Date: ");
    if (d == NULL) {
        d = strstr(hdr, "date: ");
    }
    if (d == NULL) {
        return 0;
    }
    d += 6;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[4] = {0};
    if (sscanf(d, "%*[^,], %d %3s %d %d:%d:%d",
               &day, mon, &year, &hh, &mm, &ss) != 6) {
        return 0;
    }
    static const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int mi = -1;
    for (int i = 0; i < 12; i++) {
        if (strncmp(mon, months + i * 3, 3) == 0) {
            mi = i + 1;
            break;
        }
    }
    if (mi < 0 || year < 2020) {
        return 0;
    }
    return days_from_civil(year, mi, day) * 86400u +
           (uint32_t)(hh * 3600 + mm * 60 + ss);
}

/** Play one numeric song ID; caller holds play_lock(). */
static OPERATE_RET play_id_core(const char *song_input)
{
    char id[24] = {0};
    if (!extract_id(song_input, id, sizeof(id))) {
        return OPRT_INVALID_PARM;
    }
    lock();
    int found = -1;
    for (int i = 0; i < sg_count; i++) {
        if (strcmp(sg_list[i], id) == 0) {
            found = i;
            break;
        }
    }
    unlock();
    if (found >= 0) {
        return play_index_core(found, TRUE);
    }

    /* Not in the rolling cache (e.g. a search result): fetch its title and
     * slot it in place of the current song; playback continues from there. */
    char one[1][24] = {{0}};
    snprintf(one[0], sizeof(one[0]), "%s", id);
    song_meta_t meta[1];
    memset(meta, 0, sizeof(meta));
    int got = fetch_songs_meta((const char (*)[24])one, NULL, 1, meta, 1);
    if (got <= 0) {
        PR_WARN("song %s not playable / not found (got=%d)", id, got);
        return (got == 0) ? OPRT_NOT_FOUND : OPRT_COM_ERROR;
    }
    char title[MUSIC_TITLE_MAX] = {0};
    snprintf(title, sizeof(title), "%s", meta[0].title);
    int dur = meta[0].dur;

    lock();
    int slot = 0;
    if (sg_count > 0) {
        slot = (sg_cur >= 0 && sg_cur < sg_count) ? sg_cur : 0;
    }
    snprintf(sg_list[slot], sizeof(sg_list[0]), "%s", id);
    utf8_safe_copy(sg_titles[slot], MUSIC_TITLE_MAX, title);
    sg_durations[slot] = dur;
    sg_chart_pos[slot] = 0;
    if (sg_count <= slot) {
        sg_count = slot + 1;
    }
    unlock();
    return play_index_core(slot, TRUE);
}

OPERATE_RET music_player_add(const char *song_input)
{
    play_lock();
    OPERATE_RET rt = play_id_core(song_input);
    play_unlock();
    return rt;
}

/** Try manual-queue entries from 'start' in direction 'dir', skipping songs
 *  that turn out to be unplayable instead of stopping the show. wrap=TRUE
 *  cycles the queue (manual next/prev), FALSE only scans to the tail. */
static OPERATE_RET play_manual_from(int start, int dir, BOOL_T wrap)
{
    if (sg_manual_count <= 0) {
        return OPRT_INVALID_PARM;
    }
    int limit = wrap ? sg_manual_count
                     : ((dir > 0) ? (sg_manual_count - start) : (start + 1));
    if (limit > sg_manual_count) limit = sg_manual_count;
    for (int k = 0; k < limit; k++) {
        int p = start + dir * k;
        if (p < 0 || p >= sg_manual_count) {
            if (!wrap) {
                break;
            }
            p = ((p % sg_manual_count) + sg_manual_count) % sg_manual_count;
        }
        OPERATE_RET rt = play_id_core(sg_manual_ids[p]);
        if (rt == OPRT_OK) {
            sg_manual_pos = p;
            return rt;
        }
        PR_WARN("manual queue song %d/%d (id %s) unavailable: %d",
                p + 1, sg_manual_count, sg_manual_ids[p], (int)rt);
        if (rt == OPRT_COM_ERROR) {
            break;   /* network/player fault: do not hammer the API */
        }
    }
    return OPRT_NOT_FOUND;
}

/** Play a comma-separated ID list as a manual queue; optionally shuffled.
 *  When the last song finishes, playback returns to the live random chart. */
OPERATE_RET music_player_play_manual_queue(const char *ids_csv, BOOL_T shuffle)
{
    if (ids_csv == NULL || sg_player == NULL) {
        return OPRT_INVALID_PARM;
    }
    char tmp[MANUAL_MAX][24] = {{0}};
    int n = 0;
    const char *p = ids_csv;
    while (*p != '\0' && n < MANUAL_MAX) {
        while (*p == ',') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != ',') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len >= 4 && len < sizeof(tmp[0])) {
            BOOL_T digits = TRUE;
            for (size_t i = 0; i < len; i++) {
                if (start[i] < '0' || start[i] > '9') {
                    digits = FALSE;
                    break;
                }
            }
            if (digits) {
                memcpy(tmp[n], start, len);
                tmp[n][len] = '\0';
                n++;
            }
        }
    }
    if (n == 0) {
        return OPRT_INVALID_PARM;
    }
    if (shuffle) {
        for (int i = n - 1; i > 0; i--) {
            int j = (int)rand_below((uint32_t)(i + 1));
            char t[24];
            memcpy(t, tmp[i], sizeof(t));
            memcpy(tmp[i], tmp[j], sizeof(t));
            memcpy(tmp[j], t, sizeof(t));
        }
    }
    play_lock();
    memcpy(sg_manual_ids, tmp, sizeof(sg_manual_ids));
    sg_manual_count = n;
    sg_manual_pos = 0;
    sg_manual_shuffle = shuffle ? 1 : 0;
    /* Shuffling should not start with the song that is already playing */
    if (shuffle && n > 1 && sg_cur >= 0 && sg_cur < sg_count &&
        strcmp(sg_manual_ids[0], sg_list[sg_cur]) == 0) {
        char t[24];
        memcpy(t, sg_manual_ids[0], sizeof(t));
        memcpy(sg_manual_ids[0], sg_manual_ids[1], sizeof(t));
        memcpy(sg_manual_ids[1], t, sizeof(t));
    }
    PR_NOTICE("manual playlist start: %d songs, shuffle=%d", n, (int)shuffle);
    OPERATE_RET rt = play_manual_from(0, 1, FALSE);
    if (rt != OPRT_OK) {
        sg_manual_count = 0;
        sg_manual_pos = -1;
        sg_manual_shuffle = 0;
        PR_WARN("manual playlist first song failed: %d", (int)rt);
    }
    play_unlock();
    return rt;
}

/** Re-shuffle the current manual queue and start it again from the top */
OPERATE_RET music_player_reshuffle_queue(void)
{
    play_lock();
    if (sg_manual_count <= 0 || sg_manual_pos < 0) {
        play_unlock();
        return OPRT_INVALID_PARM;
    }
    int n = sg_manual_count;
    for (int i = n - 1; i > 0; i--) {
        int j = (int)rand_below((uint32_t)(i + 1));
        char t[24];
        memcpy(t, sg_manual_ids[i], sizeof(t));
        memcpy(sg_manual_ids[i], sg_manual_ids[j], sizeof(t));
        memcpy(sg_manual_ids[j], t, sizeof(t));
    }
    if (n > 1 && sg_cur >= 0 && sg_cur < sg_count &&
        strcmp(sg_manual_ids[0], sg_list[sg_cur]) == 0) {
        char t[24];
        memcpy(t, sg_manual_ids[0], sizeof(t));
        memcpy(sg_manual_ids[0], sg_manual_ids[1], sizeof(t));
        memcpy(sg_manual_ids[1], t, sizeof(t));
    }
    sg_manual_shuffle = 1;
    PR_NOTICE("manual playlist reshuffled: %d songs", n);
    OPERATE_RET rt = play_manual_from(0, 1, FALSE);
    if (rt != OPRT_OK) {
        PR_WARN("reshuffle first song failed: %d", (int)rt);
    }
    play_unlock();
    return rt;
}

int music_player_manual_mode(void)
{
    return (sg_manual_pos < 0 || sg_manual_count <= 0)
               ? 0 : (sg_manual_shuffle ? 2 : 1);
}

int music_player_manual_pos(void)
{
    return (sg_manual_pos < 0) ? 0 : sg_manual_pos + 1;
}

int music_player_manual_count(void)
{
    return (sg_manual_pos < 0) ? 0 : sg_manual_count;
}

OPERATE_RET music_player_play_id(const char *song_id)
{
    char id[24] = {0};
    if (!extract_id(song_id, id, sizeof(id))) {
        return OPRT_INVALID_PARM;
    }
    if (sg_player == NULL) {
        return OPRT_COM_ERROR;
    }
    snprintf(sg_url, sizeof(sg_url), NETEASE_URL_FMT, id);
    (void)tuya_ai_player_stop(sg_player);
    return tuya_ai_player_start(sg_player, AI_PLAYER_SRC_URL,
                                sg_url, AI_AUDIO_CODEC_MP3);
}

OPERATE_RET music_player_pause(void)
{
    play_lock();
    OPERATE_RET rt = OPRT_COM_ERROR;
    if (sg_player != NULL &&
        tuya_ai_player_get_state(sg_player) == AI_PLAYER_PLAYING) {
        rt = tuya_ai_player_pause(sg_player);
        if (rt == OPRT_OK) {
            sg_pause_ms = tal_system_get_millisecond();
            PR_NOTICE("music paused");
        }
    }
    play_unlock();
    return rt;
}

OPERATE_RET music_player_resume(void)
{
    play_lock();
    OPERATE_RET rt = OPRT_COM_ERROR;
    AI_PLAYER_STATE_T st = (sg_player != NULL) ? tuya_ai_player_get_state(sg_player)
                                               : AI_PLAYER_STOPPED;
    if (st == AI_PLAYER_PAUSED) {
        /* Continue exactly where the song was paused (stream thread and ring
         * buffer stay intact). */
        rt = tuya_ai_player_resume(sg_player);
        if (rt == OPRT_OK) {
            uint32_t now = tal_system_get_millisecond();
            if (sg_pause_ms != 0 && now > sg_pause_ms) {
                sg_play_start_ms += (now - sg_pause_ms);
            }
            sg_pause_ms = 0;
            PR_NOTICE("music resumed");
        }
    } else if (st == AI_PLAYER_PLAYING) {
        rt = OPRT_OK;
    } else {
        lock();
        int count = sg_count;
        int idx = (sg_cur >= 0 && sg_cur < count) ? sg_cur : 0;
        unlock();
        if (count > 0) {
            rt = play_index_core(idx, TRUE);
        }
    }
    play_unlock();
    return rt;
}

OPERATE_RET music_player_next(void)
{
    play_lock();
    if (sg_manual_pos >= 0 && sg_manual_count > 0) {
        OPERATE_RET rt = play_manual_from(sg_manual_pos + 1, 1, TRUE);
        play_unlock();
        return rt;
    }
    lock();
    int count = sg_count;
    int from = (sg_cur >= 0 && sg_cur < count) ? sg_cur : -1;
    unlock();
    OPERATE_RET rt = OPRT_COM_ERROR;
    if (count > 0) {
        int next = prepare_next_index(from);
        if (next >= 0) {
            rt = play_index_core(next, TRUE);
        }
    }
    play_unlock();
    return rt;
}

OPERATE_RET music_player_prev(void)
{
    play_lock();
    if (sg_manual_pos >= 0 && sg_manual_count > 0) {
        OPERATE_RET rt = play_manual_from(sg_manual_pos - 1, -1, TRUE);
        play_unlock();
        return rt;
    }
    lock();
    int count = sg_count;
    int cur = sg_cur;
    unlock();
    OPERATE_RET rt = OPRT_COM_ERROR;
    if (count > 0) {
        int prev = (cur <= 0) ? (count - 1) : (cur - 1);
        rt = play_index_core(prev, TRUE);
    }
    play_unlock();
    return rt;
}

static OPERATE_RET stop_core(void)
{
    sg_auto_next = FALSE;
    sg_skip_unavailable = FALSE;
    sg_manual_count = 0;
    sg_manual_pos = -1;
    sg_manual_shuffle = 0;
    sg_pause_ms = 0;
    stream_session_end();
    OPERATE_RET rt = OPRT_COM_ERROR;
    if (sg_player != NULL) {
        rt = tuya_ai_player_stop(sg_player);
    }
    stream_thread_join();
    spectrum_reset();
    return rt;
}

OPERATE_RET music_player_stop(void)
{
    play_lock();
    OPERATE_RET rt = stop_core();
    play_unlock();
    return rt;
}

OPERATE_RET music_player_remove(const char *song_id)
{
    if (song_id == NULL) {
        return OPRT_INVALID_PARM;
    }
    int play_slot = -1;
    BOOL_T stop_after = FALSE;

    play_lock();
    lock();
    int hit = -1;
    for (int i = 0; i < sg_count; i++) {
        if (strcmp(sg_list[i], song_id) == 0) {
            hit = i;
            break;
        }
    }
    if (hit < 0) {
        unlock();
        play_unlock();
        return OPRT_NOT_FOUND;
    }
    BOOL_T was_playing = (hit == sg_cur) && sg_auto_next;
    for (int j = hit; j + 1 < sg_count; j++) {
        snprintf(sg_list[j], sizeof(sg_list[0]), "%s", sg_list[j + 1]);
        snprintf(sg_titles[j], MUSIC_TITLE_MAX, "%s", sg_titles[j + 1]);
        sg_durations[j] = sg_durations[j + 1];
        sg_chart_pos[j] = sg_chart_pos[j + 1];
    }
    sg_count--;
    sg_list[sg_count][0] = '\0';
    sg_titles[sg_count][0] = '\0';
    sg_durations[sg_count] = 0;
    sg_chart_pos[sg_count] = 0;
    if (sg_cur > hit) {
        sg_cur--;
    } else if (sg_cur >= sg_count) {
        sg_cur = sg_count - 1;
    }
    if (was_playing) {
        if (sg_count > 0) {
            play_slot = (sg_cur >= 0) ? sg_cur : 0;
        } else {
            stop_after = TRUE;
        }
    }
    int need_refill = sg_count < RCACHE_MAX;
    unlock();

    OPERATE_RET rt = OPRT_OK;
    if (stop_after) {
        rt = stop_core();
    } else if (play_slot >= 0) {
        rt = play_index_core(play_slot, TRUE);
    } else if (need_refill) {
        rcache_kick_refill();
    }
    play_unlock();
    return rt;
}

OPERATE_RET music_player_clear(void)
{
    play_lock();
    (void)stop_core();
    lock();
    sg_count = 0;
    sg_cur = -1;
    sg_chart_total = 0;
    memset(sg_list, 0, sizeof(sg_list));
    memset(sg_titles, 0, sizeof(sg_titles));
    memset(sg_durations, 0, sizeof(sg_durations));
    memset(sg_chart_pos, 0, sizeof(sg_chart_pos));
    sg_play_start_ms = 0;
    unlock();
    play_unlock();
    return OPRT_OK;
}

OPERATE_RET music_player_set_volume(int volume)
{
    if (volume < 0 || volume > 100) {
        return OPRT_INVALID_PARM;
    }
    sg_volume = volume;
    if (sg_player == NULL) {
        return OPRT_COM_ERROR;
    }
    return tuya_ai_player_set_volume(sg_player, volume);
}

/** Output PCM decoded outside the player (Bluetooth A2DP sink path) */
void music_player_external_pcm(const int16_t *pcm, uint32_t samples)
{
    if (pcm == NULL || samples == 0) {
        return;
    }
    if (t5ai_audio_spectrum_hook != NULL) {
        t5ai_audio_spectrum_hook(pcm, samples);
    }
    if (sg_audio_hdl != NULL) {
        (void)tdl_audio_play(sg_audio_hdl, (uint8_t *)pcm, samples * 2);
    }
}

/** Leave manual queue mode and continue with the live random chart */
static void manual_finish_to_chart(int cur)
{
    PR_NOTICE("manual playlist finished, back to live chart");
    sg_manual_count = 0;
    sg_manual_pos = -1;
    sg_manual_shuffle = 0;
    rcache_kick_refill();
    int next = prepare_next_index(cur);
    if (next >= 0) {
        (void)play_index_core(next, TRUE);
    }
}

void music_player_tick(void)
{
    if (sg_player == NULL) {
        return;
    }
    /* Serialize with manual play/next/stop so a transition in progress is
     * never mistaken for a finished song (state is STOPPED mid-transition). */
    play_lock();
    if (tuya_ai_player_get_state(sg_player) != AI_PLAYER_STOPPED) {
        /* Keep the rolling cache topped up while playing */
        lock();
        BOOL_T need = (sg_manual_pos < 0 && sg_count < RCACHE_MAX &&
                       !sg_refill_busy &&
                       (sg_ring_w - sg_ring_r) >= 16 * 1024);
        unlock();
        if (need) {
            rcache_kick_refill();
        }
        play_unlock();
        return;
    }
    lock();
    int cur = sg_cur;
    int count = sg_count;
    unlock();
    if (cur >= 0 && cur < count && (sg_skip_unavailable || sg_auto_next)) {
        PR_NOTICE("tick auto-advance from slot %d (skip=%d, el=%d ms, manual=%d)",
                  cur, (int)sg_skip_unavailable, sg_play_start_ms, sg_manual_pos);
        sg_skip_unavailable = FALSE;
        if (sg_manual_pos >= 0 && sg_manual_count > 0) {
            /* Skip unavailable songs; if the tail is exhausted, go back
             * to the live chart instead of stalling on a dead song. */
            if (play_manual_from(sg_manual_pos + 1, 1, FALSE) != OPRT_OK) {
                manual_finish_to_chart(cur);
            }
        } else {
            int next = prepare_next_index(cur);
            if (next >= 0) {
                (void)play_index_core(next, TRUE);
            }
        }
    }
    play_unlock();
}

int music_player_get_volume(void)
{
    return sg_volume;
}

int music_player_get_duration(void)
{
    lock();
    int dur = (sg_cur >= 0 && sg_cur < sg_count) ? sg_durations[sg_cur] : 0;
    unlock();
    return dur;
}

int music_player_get_elapsed(void)
{
    int elapsed = 0;
    uint32_t now_ms = 0;
    lock();
    int cur = sg_cur;
    int count = sg_count;
    int dur = (cur >= 0 && cur < count) ? sg_durations[cur] : 0;
    unlock();
    if (cur < 0 || cur >= count || sg_play_start_ms == 0 || sg_player == NULL) {
        return 0;
    }
    AI_PLAYER_STATE_T st = tuya_ai_player_get_state(sg_player);
    if (st == AI_PLAYER_PLAYING) {
        now_ms = tal_system_get_millisecond();
    } else if (st == AI_PLAYER_PAUSED) {
        now_ms = (sg_pause_ms != 0) ? sg_pause_ms : tal_system_get_millisecond();
    } else {
        return 0;
    }
    if ((int32_t)(now_ms - sg_play_start_ms) < 0) {
        return 0;
    }
    elapsed = (int)((now_ms - sg_play_start_ms) / 1000);
    if (dur > 0 && elapsed > dur) {
        elapsed = dur;
    }
    return (elapsed > 0) ? elapsed : 0;
}

int music_player_count(void)
{
    lock();
    int count = sg_count;
    unlock();
    return count;
}

int music_player_current_index(void)
{
    lock();
    int cur = sg_cur;
    unlock();
    return cur;
}

BOOL_T music_player_is_playing(void)
{
    return (sg_player != NULL && tuya_ai_player_get_state(sg_player) == AI_PLAYER_PLAYING)
               ? TRUE : FALSE;
}

BOOL_T music_player_is_paused(void)
{
    return (sg_player != NULL && tuya_ai_player_get_state(sg_player) == AI_PLAYER_PAUSED)
               ? TRUE : FALSE;
}

const char *music_player_song_at(int index)
{
    if (index < 0 || index >= sg_count) {
        return "";
    }
    return sg_list[index];
}

const char *music_player_title_at(int index)
{
    if (index < 0 || index >= sg_count) {
        return "";
    }
    return (sg_titles[index][0] != '\0') ? sg_titles[index] : sg_list[index];
}

const char *music_player_current_id(void)
{
    return music_player_song_at(sg_cur);
}

const char *music_player_next_id(void)
{
    if (sg_count == 0 || sg_cur < 0 || sg_cur + 1 >= sg_count) {
        return "";
    }
    return sg_list[sg_cur + 1];
}

/** ID of the next song in the manual queue ("" when it is the last one) */
const char *music_player_manual_next_id(void)
{
    if (sg_manual_pos < 0 || sg_manual_count <= 0 ||
        sg_manual_pos + 1 >= sg_manual_count) {
        return "";
    }
    return sg_manual_ids[sg_manual_pos + 1];
}
