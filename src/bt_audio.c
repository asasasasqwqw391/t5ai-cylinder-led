/**
 * @file bt_audio.c
 * @brief Bluetooth Classic A2DP Sink (slave) only:
 *        device acts as a Bluetooth speaker; a phone connects to "T5AI-Pixel"
 *        and streams music, we decode SBC -> speaker + LED spectrum.
 */
#include "tal_api.h"
#include "tkl_output.h"
#include "bt_audio.h"
#include "music_player.h"

#include "components/bluetooth/bk_dm_bluetooth.h"
#include "components/bluetooth/bk_dm_bluetooth_types.h"
#include "components/bluetooth/bk_dm_bt.h"
#include "components/bluetooth/bk_dm_bt_types.h"
#include "components/bluetooth/bk_dm_a2dp.h"
#include "components/bluetooth/bk_dm_a2dp_types.h"
#include "bt_include.h"
#include <driver/sbc.h>
#include <driver/sbc_types.h>
#include <modules/sbc_encoder.h>

#include <stdio.h>
#include <string.h>

#define BT_SINK_RING 16384
#define BT_SBC_FRAME_MAX 140

#define A2DP_SBC_CH_MONO   0x08u
#define A2DP_SBC_CH_DUAL   0x04u
#define A2DP_SBC_CH_STEREO 0x02u
#define A2DP_SBC_CH_JOINT  0x01u

static volatile BOOL_T s_ready = FALSE;
static volatile int s_state = 0;
static volatile uint32_t s_evt_cnt = 0;
static volatile int s_init_err = -1;

static uint8_t s_peer[6];
static BOOL_T s_have_peer = FALSE;
static uint8_t s_linkkey_addr[6];
static uint8_t s_linkkey[16];
static BOOL_T s_have_linkkey = FALSE;
static char s_codec_str[48] = "-";

/* ===================== sink state ===================== */
static volatile BOOL_T s_codec_valid = FALSE;
static volatile uint16_t s_frame_len = 0;
static volatile uint32_t s_drop_cnt = 0;
static volatile uint32_t s_play_frames = 0;
static bk_a2dp_mcc_t s_mcc;
static uint8_t *s_ring = NULL;
static volatile uint32_t s_ring_w = 0;
static volatile uint32_t s_ring_r = 0;
static sbcdecodercontext_t s_dec;
static THREAD_HANDLE s_dec_thread = NULL;
static volatile BOOL_T s_dec_run = FALSE;
static volatile BOOL_T s_data_cb_registered = FALSE;

static uint32_t s_in_rate = 44100;
static uint32_t s_rs_step_q16 = 0;
static uint32_t s_rs_acc_q16 = 0;
static int16_t s_rs_prev = 0;
static int16_t s_mono_buf[256];
static int16_t s_out_buf[512];
static int s_out_n = 0;

static const char *mac_str_raw(const uint8_t *a, char *out, size_t cap)
{
    snprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X",
             a[5], a[4], a[3], a[2], a[1], a[0]);
    return out;
}

/* ===================== sink helpers ===================== */
static uint32_t ring_avail(void) { return s_ring_w - s_ring_r; }

static void ring_write(const uint8_t *data, uint32_t len)
{
    uint32_t w = s_ring_w, r = s_ring_r;
    if (s_ring == NULL || len > BT_SINK_RING - (w - r)) { s_drop_cnt++; return; }
    uint32_t off = w & (BT_SINK_RING - 1);
    uint32_t first = BT_SINK_RING - off;
    if (first > len) first = len;
    memcpy(s_ring + off, data, first);
    if (len > first) memcpy(s_ring, data + first, len - first);
    s_ring_w = w + len;
}

static uint32_t ring_read(uint8_t *out, uint32_t len)
{
    uint32_t r = s_ring_r, w = s_ring_w;
    if (s_ring == NULL) return 0;
    if (w - r < len) len = w - r;
    if (len == 0) return 0;
    uint32_t off = r & (BT_SINK_RING - 1);
    uint32_t first = BT_SINK_RING - off;
    if (first > len) first = len;
    memcpy(out, s_ring + off, first);
    if (len > first) memcpy(out + first, s_ring, len - first);
    s_ring_r = r + len;
    return len;
}

static void flush_out_buf(void)
{
    if (s_out_n > 0) {
        music_player_external_pcm(s_out_buf, (uint32_t)s_out_n);
        s_out_n = 0;
    }
}

static void resample_to_16k(void)
{
    int len = (int)s_dec.pcm_length;
    if (len <= 0) return;
    if (s_in_rate != 0 && s_rs_step_q16 == 0) {
        s_rs_step_q16 = (s_in_rate << 16) / 16000u;
    }
    uint32_t pos = s_rs_acc_q16;
    uint32_t end = (uint32_t)len << 16;
    while (pos < end) {
        int idx = (int)(pos >> 16);
        int frac = (int)(pos & 0xFFFF);
        int16_t a = (idx == 0) ? s_rs_prev : s_mono_buf[idx - 1];
        int16_t b = s_mono_buf[idx];
        int16_t v = (int16_t)(a + (((int32_t)(b - a) * frac) >> 16));
        s_out_buf[s_out_n++] = v;
        if (s_out_n >= (int)(sizeof(s_out_buf) / sizeof(s_out_buf[0]))) flush_out_buf();
        pos += s_rs_step_q16;
    }
    s_rs_acc_q16 = pos - end;
    s_rs_prev = s_mono_buf[len - 1];
}

static void decode_one_frame(const uint8_t *frame, uint16_t len)
{
    int r = bk_sbc_decoder_frame_decode(&s_dec, frame, len);
    if (r < 0) {
        if ((s_play_frames & 0x3F) == 0) PR_WARN("sbc decode err %d len=%u", r, (unsigned)len);
        return;
    }
    s_play_frames++;
    int plen = (int)s_dec.pcm_length;
    int ch = (int)s_dec.channel_number;
    int16_t *pcm = (int16_t *)s_dec.pcm_sample;
    if (plen <= 0 || plen > 256) return;
    if (ch >= 2) {
        for (int i = 0; i < plen; i++) {
            s_mono_buf[i] = (int16_t)(((int32_t)pcm[i * 2] + (int32_t)pcm[i * 2 + 1]) / 2);
        }
    } else {
        for (int i = 0; i < plen; i++) s_mono_buf[i] = pcm[i];
    }
    uint32_t rate = s_dec.sample_rate;
    if (rate != s_in_rate) {
        s_in_rate = rate;
        s_rs_step_q16 = 0;
        s_rs_acc_q16 = 0;
    }
    resample_to_16k();
}

static void dec_thread(void *arg)
{
    (void)arg;
    uint8_t frame_hdr = 0;
    uint8_t frame[BT_SBC_FRAME_MAX];
    /* Silence the network player from this worker thread (not from the BT
     * callback context, which must stay short). */
    (void)music_player_stop();
    PR_NOTICE("bt sink decode thread start");
    while (s_dec_run) {
        if (!s_codec_valid || s_frame_len == 0 || s_frame_len > BT_SBC_FRAME_MAX) {
            tal_system_sleep(20);
            continue;
        }
        if (ring_avail() < 1) {
            if (s_out_n >= 64) flush_out_buf();
            tal_system_sleep(5);
            continue;
        }
        ring_read(&frame_hdr, 1);
        int fn = frame_hdr & 0x0F;
        if (fn <= 0 || fn > 15) continue;
        for (int i = 0; i < fn && s_dec_run; i++) {
            if (ring_read(frame, s_frame_len) < s_frame_len) break;
            decode_one_frame(frame, s_frame_len);
        }
        if ((s_play_frames % 600) < (uint32_t)fn) {
            PR_NOTICE("bt sink stat: frames=%u drops=%u heap=%d psram=%d",
                      (unsigned)s_play_frames, (unsigned)s_drop_cnt,
                      tal_system_get_free_heap_size(), tal_psram_get_free_heap_size());
        }
    }
    flush_out_buf();
    PR_NOTICE("bt sink decode thread stop, frames=%u drops=%u",
              (unsigned)s_play_frames, (unsigned)s_drop_cnt);
    s_dec_thread = NULL;
}

static void dec_thread_start(void)
{
    if (s_dec_thread != NULL) return;
    s_dec_run = TRUE;
    THREAD_CFG_T cfg = {0};
    cfg.stackDepth = 1024 * 8;
    cfg.priority = THREAD_PRIO_3;
    cfg.thrdname = "bt_dec";
    if (tal_thread_create_and_start(&s_dec_thread, NULL, NULL, dec_thread, NULL, &cfg) != OPRT_OK) {
        s_dec_thread = NULL;
        s_dec_run = FALSE;
        PR_ERR("bt decode thread create failed");
    }
}

static void sink_data_cb(const uint8_t *data, uint16_t len)
{
    if (s_state == 2 && data != NULL && len > 0) ring_write(data, len);
}

static void sink_compute_frame_len(void)
{
    uint8_t chnl_mode = s_mcc.cie.sbc_codec.channel_mode;
    uint8_t chnls = s_mcc.cie.sbc_codec.channels;
    uint8_t subbands = s_mcc.cie.sbc_codec.subbands;
    uint8_t blocks = s_mcc.cie.sbc_codec.block_len;
    uint8_t bitpool = s_mcc.cie.sbc_codec.bit_pool;
    if (chnls == 0) chnls = (chnl_mode == A2DP_SBC_CH_MONO) ? 1 : 2;
    uint32_t fl;
    if (chnl_mode == A2DP_SBC_CH_MONO || chnl_mode == A2DP_SBC_CH_DUAL) {
        fl = 4 + ((4 * subbands * chnls) >> 3) + ((blocks * chnls * bitpool + 7) >> 3);
    } else if (chnl_mode == A2DP_SBC_CH_STEREO) {
        fl = 4 + ((4 * subbands * chnls) >> 3) + ((blocks * bitpool + 7) >> 3);
    } else {
        fl = 4 + ((4 * subbands * chnls) >> 3) + ((subbands + blocks * bitpool + 7) >> 3);
    }
    s_frame_len = (uint16_t)fl;
    snprintf(s_codec_str, sizeof(s_codec_str), "SBC %u/ch%u/blk%u/sub%u/bp%u len%u",
             (unsigned)s_mcc.cie.sbc_codec.sample_rate, (unsigned)chnls,
             (unsigned)blocks, (unsigned)subbands, (unsigned)bitpool, (unsigned)fl);
    PR_NOTICE("bt sink codec: %s (mode=0x%02x)", s_codec_str, (unsigned)chnl_mode);
}

/* ===================== callbacks ===================== */
static void a2dp_cb(bk_a2dp_cb_event_t event, bk_a2dp_cb_param_t *param)
{
    char buf[24];
    s_evt_cnt++;

    switch (event) {
    case BK_A2DP_PROF_STATE_EVT:
        PR_NOTICE("a2dp prof evt action=%d role=%d status=%d",
                  (int)param->a2dp_prof_stat.action, (int)param->a2dp_prof_stat.role,
                  (int)param->a2dp_prof_stat.status);
        if (param->a2dp_prof_stat.action == 0 && param->a2dp_prof_stat.status == 0 &&
            !s_data_cb_registered) {
            bt_err_t r = bk_bt_a2dp_sink_register_data_callback(sink_data_cb);
            PR_NOTICE("a2dp sink register data cb: %d", (int)r);
            if (r == BT_OK) s_data_cb_registered = TRUE;
        }
        break;
    case BK_A2DP_CONNECTION_STATE_EVT:
        PR_NOTICE("a2dp conn state=%d peer=%s",
                  (int)param->conn_state.state,
                  mac_str_raw(param->conn_state.remote_bda, buf, sizeof(buf)));
        if (param->conn_state.state == BK_A2DP_CONNECTION_STATE_CONNECTED) {
            memcpy(s_peer, param->conn_state.remote_bda, 6);
            s_have_peer = TRUE;
            s_state = 1;
        } else if (param->conn_state.state == BK_A2DP_CONNECTION_STATE_DISCONNECTED) {
            s_dec_run = FALSE;
            s_have_peer = FALSE;
            s_state = 0;
        }
        break;
    case BK_A2DP_AUDIO_CFG_EVT:
        memcpy(&s_mcc, &param->audio_cfg.mcc, sizeof(s_mcc));
        PR_NOTICE("a2dp audio cfg: type=0x%02x ch=%d chmode=0x%02x blk=%d sub=%d rate=%u bp=%d",
                  (int)s_mcc.type, (int)s_mcc.cie.sbc_codec.channels,
                  (int)s_mcc.cie.sbc_codec.channel_mode, (int)s_mcc.cie.sbc_codec.block_len,
                  (int)s_mcc.cie.sbc_codec.subbands, (unsigned)s_mcc.cie.sbc_codec.sample_rate,
                  (int)s_mcc.cie.sbc_codec.bit_pool);
        if (s_mcc.type == 0) {
            sink_compute_frame_len();
            s_codec_valid = TRUE;
        }
        break;
    case BK_A2DP_AUDIO_STATE_EVT:
        PR_NOTICE("a2dp audio state=%d", (int)param->audio_state.state);
        if (param->audio_state.state == BK_A2DP_AUDIO_STATE_STARTED) {
            bk_sbc_decoder_init(&s_dec);
            s_rs_acc_q16 = 0;
            s_rs_prev = 0;
            s_rs_step_q16 = 0;
            s_ring_w = 0;
            s_ring_r = 0;
            s_play_frames = 0;
            s_state = 2;
            dec_thread_start();
        } else {
            s_state = 1;
            s_dec_run = FALSE;
            flush_out_buf();
        }
        break;
    default:
        PR_NOTICE("a2dp event %d", (int)event);
        break;
    }
}

static uint32_t bt_event_cb(bt_event_enum_t event, void *param)
{
    uint8_t *addr = (uint8_t *)param;
    char buf[24];
    s_evt_cnt++;
    switch (event) {
    case BK_DM_BT_EVENT_CONNECTION_COMPLETE:
        if (param != NULL) {
            PR_NOTICE("bt ACL connected %s", mac_str_raw(addr, buf, sizeof(buf)));
            memcpy(s_peer, addr, 6);
            s_have_peer = TRUE;
        }
        break;
    case BK_DM_BT_EVENT_DISCONNECT:
        PR_NOTICE("bt disconnected");
        s_dec_run = FALSE;
        s_have_peer = FALSE;
        s_state = 0;
        break;
    case BK_DM_BT_EVENT_LINKKEY_NOTIFY: {
        bk_bt_linkkey_storage_t *lk = (bk_bt_linkkey_storage_t *)param;
        if (lk != NULL) {
            memcpy(s_linkkey_addr, lk->addr, 6);
            memcpy(s_linkkey, lk->link_key, 16);
            s_have_linkkey = TRUE;
            PR_NOTICE("bt linkkey stored");
        }
        break;
    }
    case BK_DM_BT_EVENT_LINKKEY_REQ:
        if (param != NULL) {
            if (s_have_linkkey && memcmp(addr, s_linkkey_addr, 6) == 0) {
                bk_bt_linkkey_storage_t lk;
                memset(&lk, 0, sizeof(lk));
                lk.size = sizeof(lk);
                memcpy(lk.addr, s_linkkey_addr, 6);
                memcpy(lk.link_key, s_linkkey, 16);
                bk_bt_gap_linkkey_reply(1, &lk);
            } else {
                bk_bt_linkkey_storage_t tmp;
                memset(&tmp, 0, sizeof(tmp));
                tmp.size = sizeof(tmp);
                memcpy(tmp.addr, addr, 6);
                bk_bt_gap_linkkey_reply(0, &tmp);
            }
        }
        break;
    default:
        PR_NOTICE("bt event %d", (int)event);
        break;
    }
    return 0;
}

static void profile_start(void)
{
    s_codec_valid = FALSE;
    s_frame_len = 0;
    s_data_cb_registered = FALSE;
    snprintf(s_codec_str, sizeof(s_codec_str), "-");
    (void)bk_bt_a2dp_register_callback(a2dp_cb);
    bk_bt_gap_set_visibility(BK_BT_CONNECTABLE, BK_BT_DISCOVERABLE);
    bt_err_t r = bk_bt_a2dp_sink_init(0);
    bt_err_t rc = bk_bt_a2dp_sink_register_data_callback(sink_data_cb);
    if (rc == BT_OK) {
        s_data_cb_registered = TRUE;
    }
    PR_NOTICE("a2dp sink init: %d, data cb: %d", (int)r, (int)rc);
}

/* ===================== public API ===================== */
void bt_audio_init(void)
{
    if (s_ready) return;
    if (s_ring == NULL) {
        s_ring = (uint8_t *)tal_psram_malloc(BT_SINK_RING);
    }
    PR_NOTICE("bt buffers: sbc_ring=%p heap=%d psram=%d",
              s_ring, tal_system_get_free_heap_size(),
              tal_psram_get_free_heap_size());
    bt_err_t r = bk_bluetooth_init();
    s_init_err = (int)r;
    PR_NOTICE("bk_bluetooth_init: %d heap=%d", (int)r, tal_system_get_free_heap_size());
    if (r != BT_OK) return;
    int err = 0;
    err |= bk_bt_gap_set_event_callback(bt_event_cb);
    uint8_t name[] = "T5AI-Pixel";
    err |= bk_bt_gap_set_local_name(name, (uint8_t)strlen((char *)name));
    err |= bk_bt_gap_set_device_class(COD_SOUNDBAR);
    err |= bk_bt_a2dp_register_callback(a2dp_cb);
    PR_NOTICE("bt setup err=%d", err);
    profile_start();
    s_init_err = err;
    s_ready = TRUE;
}

BOOL_T bt_audio_is_ready(void) { return s_ready; }

int bt_audio_state(void) { return s_state; }

BOOL_T bt_audio_is_streaming(void)
{
    return (s_state == 2) ? TRUE : FALSE;
}

const char *bt_audio_state_str(void)
{
    if (!s_ready) return "off";
    switch (s_state) {
    case 1: return "connected";
    case 2: return "streaming";
    default: return "waiting";
    }
}

const char *bt_audio_codec_str(void) { return s_codec_str; }

int bt_audio_disconnect(void)
{
    if (!s_ready || !s_have_peer) return -1;
    s_dec_run = FALSE;
    s_state = 0;
    bt_err_t r = bk_bt_disconnect(s_peer, 0x13, NULL);
    PR_NOTICE("bt disconnect req -> %d", (int)r);
    return (r == BT_OK) ? 0 : -2;
}

uint32_t bt_audio_evt_count(void) { return s_evt_cnt; }
int bt_audio_init_err(void) { return s_init_err; }
uint32_t bt_audio_play_frames(void) { return s_play_frames; }
uint32_t bt_audio_drop_count(void) { return s_drop_cnt; }

/** Diagnostic: encode a stereo sine with the SBC encoder, decode it with the
 *  SBC decoder and report statistics. */
BOOL_T bt_audio_selftest(char *out, size_t cap)
{
    static SbcEncoderContext enc;
    static uint8_t sbc[8 * BT_SBC_FRAME_MAX];
    static sbcdecodercontext_t dec;
    int16_t pcm[2 * 128];
    int total = 0;

    memset(&enc, 0, sizeof(enc));
    sbc_encoder_init(&enc, 44100, 1);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_ALLOCATION_METHOD, 0);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_BITPOOL, 53);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_BLOCK_MODE, 3);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_CHANNEL_MODE, 3);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_SAMPLE_RATE_INDEX, 2);
    sbc_encoder_ctrl(&enc, SBC_ENCODER_CTRL_CMD_SET_SUBBAND_MODE, 1);
    int flen = enc.pcm_length;
    for (int i = 0; i < 4; i++) {
        for (int n = 0; n < flen; n++) {
            int idx = i * flen + n;
            int16_t v = (int16_t)((idx % 44) < 22 ? 12000 : -12000);
            pcm[n * 2] = v;
            pcm[n * 2 + 1] = v;
        }
        int32_t el = sbc_encoder_encode(&enc, pcm);
        if (el <= 0) {
            snprintf(out, cap, "{\"ok\":false,\"err\":\"encode\",\"el\":%d}", (int)el);
            return FALSE;
        }
        if (total + el > (int)sizeof(sbc)) break;
        memcpy(sbc + total, enc.stream, (size_t)el);
        total += el;
    }
    int32_t enc_frame_len = total / 4;
    bk_sbc_decoder_init(&dec);
    int dec_ret = -1;
    for (int i = 0; i < 4; i++) {
        dec_ret = bk_sbc_decoder_frame_decode(&dec, sbc + i * enc_frame_len, (uint32_t)enc_frame_len);
    }
    int16_t *p = (int16_t *)dec.pcm_sample;
    int32_t maxv = 0;
    for (int k = 0; k < 16; k++) {
        int32_t v = p[k] < 0 ? -p[k] : p[k];
        if (v > maxv) maxv = v;
    }
    snprintf(out, cap,
             "{\"ok\":true,\"enc_frame\":%d,\"dec_ret\":%d,\"pcm_len\":%d,"
             "\"ch\":%d,\"rate\":%d,\"max16\":%d,\"first16\":[%d,%d,%d,%d,%d,%d,%d,%d]}",
             (int)enc_frame_len, dec_ret, (int)dec.pcm_length, (int)dec.channel_number,
             (int)dec.sample_rate, (int)maxv,
             p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
    return TRUE;
}
