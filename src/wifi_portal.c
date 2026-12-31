/**
 * @file wifi_portal.c
 * @brief SoftAP captive portal + LAN HTTP control for the cylinder pixel screen
 *
 * Flow:
 *   1. Boot as SoftAP "T5AI-Pixel" (192.168.50.1), DNS redirects all domains
 *      to the AP so phones/popups show the captive provisioning page.
 *   2. User submits router SSID/password at POST /api/provision.
 *   3. Device switches to STA and joins the router; HTTP server keeps running
 *      on port 80 for playback control, LED spectrum and brightness.
 *   4. If STA fails, fall back to SoftAP for re-provisioning.
 */
#include "tal_api.h"
#include "tal_wifi.h"
#include "tal_network.h"
#include "tal_kv.h"
#include "tkl_gpio.h"
#include "tkl_output.h"

#include "cylinder_led.h"
#include "wifi_portal.h"
#include "music_player.h"
#include "bt_audio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define AP_SSID            "T5AI-Pixel"
#define AP_PASSWD          "12345678"
#define AP_IP_STR          "192.168.50.1"
#define AP_MASK_STR        "255.255.255.0"
#define AP_GW_STR          "192.168.50.1"
#define AP_CHANNEL         6
#define HTTP_PORT          80
#define HTTP_BUF_SIZE      2048
#define HTTP_RECV_TIMEOUT  2500
#define STA_CONNECT_TIMEOUT_MS 40000
#define PROVISION_DELAY_MS 1500
#define RESET_BUTTON_PIN   TUYA_GPIO_NUM_29   /* P29 on T5AI-Core */
#define KV_KEY_SSID        "t5ai_wifi_ssid"
#define KV_KEY_PASSWD      "t5ai_wifi_passwd"
#define KV_KEY_BRIGHTNESS  "t5ai_led_brightness"
#define KV_KEY_MODE        "t5ai_led_mode"
#define KV_KEY_TEXT        "t5ai_led_text"
#define KV_KEY_DRAW        "t5ai_led_draw"
#define KV_KEY_VOLUME      "t5ai_music_volume"
#define KV_KEY_PLAYLIST    "t5ai_user_playlist"
#define PLAYLIST_MAX       30

typedef enum {
    PORTAL_STATE_AP = 0,
    PORTAL_STATE_CONNECTING,
    PORTAL_STATE_STA,
} PORTAL_STATE_E;

/* Display modes: 0=spectrum, 1=rhythm, 2=off, 3=scrolling text, 4=canvas, 5=clock */
static int s_display_mode = 0;
static int s_brightness = 100;    /* 0..100 */
static char s_scroll_text[40] = "T5AI MUSIC  ";

/* User playlist (separate from the live random chart), persisted in KV. */
static char s_pl_id[PLAYLIST_MAX][24] = {0};
static char s_pl_title[PLAYLIST_MAX][MUSIC_TITLE_MAX] = {0};
static int  s_pl_count = 0;

static char s_sta_ssid[WIFI_SSID_LEN + 1] = {0};
static char s_sta_passwd[WIFI_PASSWD_LEN + 1] = {0};
static volatile BOOL_T s_provision_pending = FALSE;
static volatile BOOL_T s_toplist_pending = FALSE;
static uint32_t s_provision_due_ms = 0;
static volatile PORTAL_STATE_E s_state = PORTAL_STATE_AP;
static uint32_t s_connect_start_ms = 0;
static WF_AP_CFG_IF_S s_ap_cfg = {0};

static THREAD_HANDLE s_mgr_thread = NULL;
static THREAD_HANDLE s_http_thread = NULL;

/* Temporary LED banner showing the assigned STA IP right after connecting. */
static char s_ip_banner[48] = {0};
static uint32_t s_ip_banner_until = 0;

static BOOL_T ip_banner_active(void)
{
    return (s_ip_banner_until != 0 &&
            (int32_t)(tal_system_get_millisecond() - s_ip_banner_until) < 0)
               ? TRUE : FALSE;
}

int wifi_portal_get_brightness(void)
{
    return s_brightness;
}

int wifi_portal_get_display_mode(void)
{
    return ip_banner_active() ? 3 : s_display_mode;
}

const char *wifi_portal_get_scroll_text(void)
{
    return ip_banner_active() ? s_ip_banner : s_scroll_text;
}

int wifi_portal_get_play_progress(void)
{
    int dur = music_player_get_duration();
    int el = music_player_get_elapsed();
    if (dur <= 0 || !music_player_is_playing()) {
        return -1;
    }
    int pct = (el * 100) / dur;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

BOOL_T wifi_portal_is_connected(void)
{
    return (s_state == PORTAL_STATE_STA) ? TRUE : FALSE;
}

static void kv_save_wifi(const char *ssid, const char *passwd)
{
    (void)tal_kv_set(KV_KEY_SSID, (const uint8_t *)ssid, strlen(ssid));
    (void)tal_kv_set(KV_KEY_PASSWD, (const uint8_t *)passwd, strlen(passwd));
}

static void kv_clear_wifi(void)
{
    (void)tal_kv_del(KV_KEY_SSID);
    (void)tal_kv_del(KV_KEY_PASSWD);
}

static void kv_save_brightness(int brightness)
{
    uint8_t v = (uint8_t)brightness;
    (void)tal_kv_set(KV_KEY_BRIGHTNESS, &v, 1);
}

static void kv_load_brightness(void)
{
    uint8_t *val = NULL;
    size_t len = 0;
    if (tal_kv_get(KV_KEY_BRIGHTNESS, &val, &len) == OPRT_OK && val != NULL && len == 1) {
        if (val[0] <= 100) {
            s_brightness = val[0];
        }
        tal_kv_free(val);
    }
}

static void kv_save_volume(int volume)
{
    uint8_t v = (uint8_t)volume;
    (void)tal_kv_set(KV_KEY_VOLUME, &v, 1);
}

static void kv_load_volume(void)
{
    uint8_t *val = NULL;
    size_t len = 0;
    if (tal_kv_get(KV_KEY_VOLUME, &val, &len) == OPRT_OK && val != NULL && len == 1) {
        if (val[0] <= 100) {
            (void)music_player_set_volume(val[0]);
        }
        tal_kv_free(val);
    }
}

static void playlist_save_kv(void)
{
    static char buf[4096];
    int off = 0;
    for (int i = 0; i < s_pl_count && off < (int)sizeof(buf) - 140; i++) {
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%s|%s\n", s_pl_id[i], s_pl_title[i]);
    }
    buf[off] = '\0';
    (void)tal_kv_set(KV_KEY_PLAYLIST, (uint8_t *)buf, (size_t)off);
}

static void playlist_load_kv(void)
{
    uint8_t *val = NULL;
    size_t len = 0;
    s_pl_count = 0;
    if (tal_kv_get(KV_KEY_PLAYLIST, &val, &len) != OPRT_OK ||
        val == NULL || len == 0) {
        return;
    }
    char *p = (char *)val;
    char *end = p + len;
    while (p < end && s_pl_count < PLAYLIST_MAX) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = (nl != NULL) ? (size_t)(nl - p) : (size_t)(end - p);
        char *bar = memchr(p, '|', ll);
        if (bar != NULL && bar > p) {
            size_t idlen = (size_t)(bar - p);
            if (idlen < sizeof(s_pl_id[0])) {
                memcpy(s_pl_id[s_pl_count], p, idlen);
                s_pl_id[s_pl_count][idlen] = '\0';
                size_t tlen = ll - idlen - 1;
                if (tlen >= sizeof(s_pl_title[0])) {
                    tlen = sizeof(s_pl_title[0]) - 1;
                }
                memcpy(s_pl_title[s_pl_count], bar + 1, tlen);
                s_pl_title[s_pl_count][tlen] = '\0';
                s_pl_count++;
            }
        }
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    tal_kv_free(val);
}

static BOOL_T valid_song_id(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        return FALSE;
    }
    size_t n = strlen(id);
    if (n < 4 || n >= sizeof(s_pl_id[0])) {
        return FALSE;
    }
    for (size_t i = 0; i < n; i++) {
        if (id[i] < '0' || id[i] > '9') {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL_T playlist_add(const char *id, const char *title)
{
    if (!valid_song_id(id)) {
        return FALSE;
    }
    for (int i = 0; i < s_pl_count; i++) {
        if (strcmp(s_pl_id[i], id) == 0) {
            return TRUE; /* already in playlist */
        }
    }
    if (s_pl_count >= PLAYLIST_MAX) {
        return FALSE;
    }
    snprintf(s_pl_id[s_pl_count], sizeof(s_pl_id[0]), "%s", id);
    const char *src = (title != NULL && title[0] != '\0') ? title : id;
    size_t tlen = strlen(src);
    if (tlen > 72) {
        tlen = 72;
        while (tlen > 0 && ((unsigned char)src[tlen] & 0xC0) == 0x80) {
            tlen--;
        }
    }
    memcpy(s_pl_title[s_pl_count], src, tlen);
    s_pl_title[s_pl_count][tlen] = '\0';
    s_pl_count++;
    playlist_save_kv();
    return TRUE;
}

static BOOL_T playlist_remove(const char *id)
{
    int found = -1;
    for (int i = 0; i < s_pl_count; i++) {
        if (strcmp(s_pl_id[i], id) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        return FALSE;
    }
    for (int i = found; i + 1 < s_pl_count; i++) {
        memcpy(s_pl_id[i], s_pl_id[i + 1], sizeof(s_pl_id[0]));
        memcpy(s_pl_title[i], s_pl_title[i + 1], sizeof(s_pl_title[0]));
    }
    s_pl_count--;
    playlist_save_kv();
    return TRUE;
}

static void json_safe_copy(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (in == NULL || cap < 2) {
        if (out != NULL && cap > 0) out[0] = '\0';
        return;
    }
    for (const char *p = in; *p != '\0' && n + 2 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            out[n++] = '\\';
        }
        out[n++] = *p;
    }
    out[n] = '\0';
}

/** Keep printable ASCII glyphs (32..126) supported by the 5x5 font.
 *  '"' and '\\' are excluded so the lightweight HTTP JSON parser stays safe. */
static void sanitize_scroll_text(const char *in, char *out, size_t cap)
{
    size_t n = 0;

    if (out == NULL || cap < 2) {
        return;
    }
    out[0] = '\0';
    if (in == NULL) {
        return;
    }
    for (const char *p = in; *p != '\0' && n + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 32 && c <= 126 && c != '"' && c != '\\') {
            out[n++] = (char)c;
        }
    }
    while (n > 0 && out[n - 1] == ' ') {
        n--;
    }
    out[n] = '\0';
}

static void kv_save_mode(int mode)
{
    uint8_t v = (uint8_t)mode;
    (void)tal_kv_set(KV_KEY_MODE, &v, 1);
}

static void kv_save_text(const char *text)
{
    (void)tal_kv_set(KV_KEY_TEXT, (const uint8_t *)text, (uint32_t)strlen(text));
}

static void kv_save_draw(const uint8_t *rgb)
{
    (void)tal_kv_set(KV_KEY_DRAW, rgb, CYLINDER_DRAW_BYTES);
}

static void kv_load_display(void)
{
    uint8_t *val = NULL;
    size_t len = 0;

    if (tal_kv_get(KV_KEY_MODE, &val, &len) == OPRT_OK && val != NULL) {
        if (len == 1 && val[0] <= 5) {
            s_display_mode = val[0];
        }
        tal_kv_free(val);
        val = NULL;
        len = 0;
    }
    if (tal_kv_get(KV_KEY_TEXT, &val, &len) == OPRT_OK && val != NULL && len > 0) {
        char tmp[48] = {0};
        char clean[40] = {0};
        size_t n = (len < sizeof(tmp) - 1) ? len : (sizeof(tmp) - 1);
        memcpy(tmp, val, n);
        sanitize_scroll_text(tmp, clean, sizeof(clean));
        if (clean[0] != '\0') {
            snprintf(s_scroll_text, sizeof(s_scroll_text), "%s", clean);
        }
        tal_kv_free(val);
        val = NULL;
        len = 0;
    }
    if (tal_kv_get(KV_KEY_DRAW, &val, &len) == OPRT_OK && val != NULL &&
        len == CYLINDER_DRAW_BYTES) {
        cylinder_led_set_draw(val);
        tal_kv_free(val);
    }
}

static BOOL_T kv_load_wifi(char *ssid, size_t slen, char *passwd, size_t plen)
{
    uint8_t *val = NULL;
    size_t len = 0;

    ssid[0] = '\0';
    passwd[0] = '\0';
    if (tal_kv_get(KV_KEY_SSID, &val, &len) != OPRT_OK || val == NULL ||
        len == 0 || len >= slen) {
        if (val != NULL) {
            tal_kv_free(val);
        }
        return FALSE;
    }
    memcpy(ssid, val, len);
    ssid[len] = '\0';
    tal_kv_free(val);

    val = NULL;
    len = 0;
    if (tal_kv_get(KV_KEY_PASSWD, &val, &len) == OPRT_OK && val != NULL && len < plen) {
        memcpy(passwd, val, len);
        passwd[len] = '\0';
    }
    if (val != NULL) {
        tal_kv_free(val);
    }
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* HTML pages                                                                */
/* ------------------------------------------------------------------------- */
static const char s_page_provision[] =
    "<!doctype html><html lang=zh><head><meta charset=utf-8>"
    "<meta name=viewport content=width=device-width,initial-scale=1>"
    "<title>Wi-Fi 配网</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:380px;margin:40px auto;padding:0 16px;color:#222}"
    "h1{font-size:20px}form{background:#f5f6f8;padding:18px;border-radius:12px}"
    "label{display:block;margin:12px 0 6px;font-size:14px}input{width:100%;box-sizing:border-box;"
    "padding:10px;border:1px solid #ccc;border-radius:7px;font-size:15px}"
    "button{width:100%;margin-top:18px;padding:11px;border:0;border-radius:7px;"
    "background:#1677ff;color:#fff;font-size:15px;cursor:pointer}"
    "small{color:#666;display:block;margin-top:12px}"
    "</style></head><body>"
    "<h1>Wi-Fi 配网</h1>"
    "<form method=post action=/api/provision>"
    "<label>路由器名称 (SSID)</label><input name=ssid maxlength=32 required>"
    "<label>密码</label><input name=password type=password maxlength=64 placeholder=\"无密码可留空\">"
    "<button type=submit>连接</button></form>"
    "<small>提交后设备将连接所选 Wi-Fi。</small>"
    "</body></html>";

static const char s_page_message[] =
    "<!doctype html><html lang=zh><head><meta charset=utf-8>"
    "<meta name=viewport content=width=device-width,initial-scale=1>"
    "<title>T5AI 控制台</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:420px;margin:24px auto;padding:0 14px;color:#222;background:#fafafa}"
    "h1{font-size:20px;margin:0 0 14px}"
    ".card{background:#fff;border:1px solid #e5e7eb;border-radius:12px;padding:14px;margin-bottom:12px}"
    ".card h2{font-size:15px;margin:0 0 10px}"
    ".row{display:flex;gap:8px;align-items:center;margin-bottom:8px}"
    "input[type=text]{flex:1;padding:9px;border:1px solid #ccc;border-radius:7px;font-size:14px;min-width:0}"
    "button{padding:9px 12px;border:0;border-radius:7px;background:#1677ff;color:#fff;font-size:14px;cursor:pointer;white-space:nowrap}"
    "button.gray{background:#64748b}button.red{background:#ef4444}"
    ".lbl{font-size:12px;color:#666;margin-top:8px}.val{font-size:15px;font-weight:600;color:#111}"
    "#list{list-style:none;padding:0;margin:8px 0 0;font-size:14px}"
    "#list li,#sres li,#pllist li{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:7px 0;border-bottom:1px solid #f1f5f9}"
    "#list li span,#sres li span,#pllist li span{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    "#sres li button,#pllist li button{flex:none;padding:5px 9px;font-size:12px}"
    "#list li.active{color:#1677ff;font-weight:600}"
    "#vol{width:100%;margin:6px 0}"
    "input[type=color]{width:44px;height:32px;padding:2px;border:1px solid #ccc;border-radius:6px;background:#fff;cursor:pointer}"
    "#grid{display:grid;grid-template-columns:repeat(17,1fr);gap:2px;background:#e5e7eb;padding:3px;border-radius:8px;touch-action:none;user-select:none}"
    "#grid div{aspect-ratio:1;background:#000;border-radius:2px;cursor:pointer}"
    "#grid div.mid{box-shadow:inset 0 0 0 1px #1677ff}"
    ".sw{width:20px;height:20px;border-radius:4px;border:1px solid #ccc;cursor:pointer;display:inline-block}"
    "</style></head><body>"
    "<h1>T5AI 控制台</h1>"
    "<div class=card><h2>播放状态</h2>"
    "<div class=lbl>当前曲目</div><div class=val id=cur>-</div>"
    "<div class=lbl>接下来</div><div class=val id=nxt>-</div>"
    "<div class=row style='margin-top:10px'>"
    "<button onclick='cmd(\"/api/music/play\")'>播放</button>"
    "<button class=gray onclick='cmd(\"/api/music/pause\")'>暂停</button>"
    "<button onclick='cmd(\"/api/music/prev\")'>上一首</button>"
    "<button onclick='cmd(\"/api/music/next\")'>下一首</button></div>"
    "<div class=lbl>进度 <span id=progtxt>0:00 / 0:00</span></div>"
    "<div style='height:6px;background:#e5e7eb;border-radius:3px;margin-top:4px'>"
    "<div id=prog style='height:6px;background:#1677ff;border-radius:3px;width:0%'></div></div>"
    "<div class=lbl>音量 <span id=volv>80</span></div>"
    "<input id=vol type=range min=0 max=100 value=80 onchange='cmd(\"/api/volume\",{volume:+this.value})'>"
    "</div>"
    "<div class=card><h2>歌曲列表（网易云飙升榜）</h2>"
    "<div class=lbl id=cinfo>实时随机飙升榜 · 3 首前瞻</div>"
    "<div class=row><input id=song type=text placeholder='歌曲ID或分享链接'>"
    "<button onclick='addSong()'>添加播放</button></div>"
    "<ul id=list></ul>"
    "<div class=row style='margin-top:8px'>"
    "<button style='flex:1' onclick='cmd(\"/api/toplist\")'>刷新榜单</button>"
    "<button class=red style='flex:1' onclick='cmd(\"/api/music/clear\")'>清空列表</button></div>"
    "</div>"
    "<div class=card><h2>搜索网易云</h2>"
    "<div class=row><input id=q type=text placeholder='输入歌名或歌手'>"
    "<button onclick='doSearch()'>搜索</button></div>"
    "<div class=lbl>点歌名直接播放；点「+歌单」收藏到我的歌单</div>"
    "<ul id=sres></ul><div id=smsg class=lbl></div>"
    "<div class=row style='margin-top:6px'>"
    "<button class=gray style='flex:1' onclick='doSearch(-1)'>上一页</button>"
    "<button class=gray style='flex:1' onclick='doSearch(1)'>下一页</button></div></div>"
    "<div class=card><h2>我的歌单 <span id=plinfo style='color:#888;font-size:12px'></span></h2>"
    "<div class=lbl>点歌名播放（与实时飙升榜分开）</div>"
    "<div class=row style='margin-top:6px'>"
    "<button style='flex:1' onclick='cmd(\"/api/playlist/play\",{shuffle:0})'>顺序播放</button>"
    "<button style='flex:1' onclick='cmd(\"/api/playlist/play\",{shuffle:1})'>随机播放</button></div>"
    "<div class=row style='margin-top:6px'>"
    "<button class=gray style='flex:1' onclick='cmd(\"/api/playlist/reshuffle\")'>重新洗牌</button>"
    "<button class=gray style='flex:1' onclick='cmd(\"/api/playlist/clear\")'>清空歌单</button></div>"
    "<div class=lbl id=qmode style='color:#888'></div>"
    "<ul id=pllist></ul></div>"
    "<div class=card><h2>蓝牙音响</h2>"
    "<div class=lbl>从模式(手机连我)</div>"
    "<div class=lbl>状态 <span id=btst>-</span><span id=btcodec style='color:#888'></span></div>"
    "<div class=lbl>手机蓝牙搜索 <b>T5AI-Pixel</b> 配对连接即可播放</div>"
    "</div>"
    "<div class=card><h2>显示屏</h2>"
    "<div class=lbl>亮度 <span id=briv>100</span></div>"
    "<input id=bri type=range min=0 max=100 value=100 onchange='cmd(\"/api/brightness\",{brightness:+this.value})'>"
    "<div class=lbl>显示模式</div>"
    "<div class=row style='margin-top:6px'>"
    "<button id=m0 onclick='cmd(\"/api/display\",{mode:0})'>频谱</button>"
    "<button id=m1 onclick='cmd(\"/api/display\",{mode:1})'>律动</button>"
    "<button id=m3 onclick='cmd(\"/api/display\",{mode:3})'>循环文字</button>"
    "<button id=m4 onclick='cmd(\"/api/display\",{mode:4})'>画板</button>"
    "<button id=m5 onclick='cmd(\"/api/display\",{mode:5})'>时钟</button>"
    "<button id=m2 onclick='cmd(\"/api/display\",{mode:2})'>关屏</button></div>"
    "<div class=row style='margin-top:6px'><button class=gray onclick='cmd(\"/api/display\",{mode:1,next:1})'>换动画</button>"
    "<span id=scn style='color:#888;font-size:12px'></span></div>"
    "<div class=row style='flex-wrap:wrap;margin-top:4px'>"
    "<button class=gray id=ra style='flex:1;min-width:76px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,rauto:1})'>自动轮播</button>"
    "<button class=gray id=s0 style='flex:1;min-width:60px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,scene:0})'>彗星</button>"
    "<button class=gray id=s1 style='flex:1;min-width:60px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,scene:1})'>水波</button>"
    "<button class=gray id=s2 style='flex:1;min-width:60px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,scene:2})'>光瀑</button>"
    "<button class=gray id=s3 style='flex:1;min-width:60px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,scene:3})'>万花筒</button>"
    "<button class=gray id=s4 style='flex:1;min-width:60px;font-size:12px;padding:7px 8px' onclick='cmd(\"/api/display\",{mode:1,scene:4})'>能量柱</button></div>"
    "<div class=lbl id=aud style='margin-top:4px;color:#888'></div>"
    "<div class=row><input id=txt type=text maxlength=32 placeholder='滚动文字(英文/数字/符号)'>"
    "<button onclick='sendText()'>发送文字</button></div>"
    "<div class=lbl>支持英文大小写、数字与符号</div>"
    "</div>"
    "<div class=card><h2>像素画板 (5×17)</h2>"
    "<div class=row>"
    "<input id=dcol type=color value='#ff4646' onchange='drawColor=this.value'>"
    "<span class=sw data-c='#ff4646' style='background:#ff4646' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#46ff6e' style='background:#46ff6e' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#4696ff' style='background:#4696ff' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#ffdc3c' style='background:#ffdc3c' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#3cffff' style='background:#3cffff' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#ff5aff' style='background:#ff5aff' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#ffffff' style='background:#ffffff' onclick='pickColor(this.dataset.c)'></span>"
    "<span class=sw data-c='#000000' style='background:#000000' onclick='pickColor(this.dataset.c)'></span>"
    "<button class=gray onclick='clearGrid()'>清空</button></div>"
    "<div id=grid></div>"
    "<div class=row style='margin-top:6px'>"
    "<button class=gray id=dsc style='flex:1' onclick='cmd(\"/api/display\",{mode:4,dscroll:1})'>画板滚动</button>"
    "<button class=gray id=dst style='flex:1' onclick='cmd(\"/api/display\",{mode:4,dscroll:0})'>画板静止</button></div>"
    "<div class=row style='margin-top:8px'>"
    "<button style='flex:1' onclick='uploadDraw()'>上传屏幕</button>"
    "<button class=gray onclick='cmd(\"/api/display\",{mode:0})'>回频谱</button></div>"
    "<div class=lbl>点击或拖动涂色；蓝框列为屏幕中心</div>"
    "</div>"
    "<script>"
    "function fmt(t){t=Math.floor(t);return Math.floor(t/60)+':'+('0'+(t%60)).slice(-2)}"
    "function toast(msg){var t=document.getElementById('toast');if(!t){t=document.createElement('div');t.id='toast';t.style.cssText='position:fixed;left:50%;top:16px;transform:translateX(-50%);background:#b3261e;color:#fff;padding:10px 18px;border-radius:8px;z-index:99;font-size:14px;box-shadow:0 4px 14px rgba(0,0,0,.4)';document.body.appendChild(t)}t.textContent=msg;t.style.display='block';clearTimeout(t._h);t._h=setTimeout(function(){t.style.display='none'},6000)}"
    "function cmd(url,data){fetch(url,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(data||{})}).then(function(r){if(!r.ok)return r.text().then(function(t){toast(t||'操作失败')});setTimeout(refresh,300)}).catch(function(){toast('请求失败，请稍后重试')})}"
    "var drawColor='#ff4646',drawing=false,drawCells=[];"
    "function pickColor(c){drawColor=c;document.getElementById('dcol').value=c}"
    "function initGrid(){var g=document.getElementById('grid');g.innerHTML='';"
    "for(var y=0;y<5;y++)for(var x=0;x<17;x++){var d=document.createElement('div');"
    "if(x===8)d.className='mid';d.style.background='#000';d.dataset.rgb='000000';g.appendChild(d)}"
    "drawCells=Array.prototype.slice.call(g.children);"
    "g.addEventListener('pointerdown',function(e){var t=e.target;if(t.parentNode!==g)return;"
    "drawing=true;t.style.background=drawColor;t.dataset.rgb=drawColor.slice(1).toUpperCase();"
    "if(t.setPointerCapture)try{t.setPointerCapture(e.pointerId)}catch(err){}});"
    "g.addEventListener('pointermove',function(e){if(!drawing)return;"
    "var t=document.elementFromPoint(e.clientX,e.clientY);"
    "if(t&&t.parentNode===g){t.style.background=drawColor;t.dataset.rgb=drawColor.slice(1).toUpperCase()}});"
    "window.addEventListener('pointerup',function(){drawing=false});"
    "window.addEventListener('pointercancel',function(){drawing=false})}"
    "function clearGrid(){for(var i=0;i<drawCells.length;i++){drawCells[i].style.background='#000';drawCells[i].dataset.rgb='000000'}}"
    "function uploadDraw(){var s='';for(var i=0;i<drawCells.length;i++)s+=drawCells[i].dataset.rgb||'000000';"
    "cmd('/api/draw',{data:s})}"
    "function loadDraw(){fetch('/api/draw').then(function(r){return r.json()}).then(function(d){"
    "var s=(d&&d.data)||'';for(var i=0;i<drawCells.length&&i*6+6<=s.length;i++){"
    "var h=s.substr(i*6,6).toUpperCase();drawCells[i].style.background='#'+h;drawCells[i].dataset.rgb=h}})}"
    "function addSong(){var v=document.getElementById('song').value.trim();if(!v)return;"
    "cmd('/api/music',{song:v});document.getElementById('song').value=''}"
    "function sendText(){var v=document.getElementById('txt').value.trim();if(!v)return;"
    "cmd('/api/display',{mode:3,text:v})}"
    "var sQ='',sOff=0;"
    "function doSearch(delta){"
    "if(delta===undefined){sQ=document.getElementById('q').value.trim();sOff=0;}"
    "else if(delta<0){sOff=Math.max(0,sOff-12);}else{sOff+=12;}"
    "if(!sQ)return;"
    "fetch('/api/search?q='+encodeURIComponent(sQ)+'&offset='+sOff).then(function(r){return r.json()}).then(function(a){"
    "var ul=document.getElementById('sres');ul.innerHTML='';var list=a||[];"
    "document.getElementById('smsg').textContent=list.length?('第 '+(sOff+1)+'-'+(sOff+list.length)+' 条'):'未搜索到相关歌曲';"
    "list.forEach(function(it){var li=document.createElement('li');"
    "var sp=document.createElement('span');sp.textContent=it.title;"
    "sp.style.cursor='pointer';sp.onclick=function(){cmd('/api/music',{song:it.id})};"
    "var b=document.createElement('button');b.textContent='+歌单';"
    "b.onclick=function(){cmd('/api/playlist/add',{id:it.id,title:it.title.replace(/[\"\\\\]/g,'')})};"
    "li.appendChild(sp);li.appendChild(b);ul.appendChild(li)})})}"
    "function refresh(){fetch('/api/status').then(function(r){return r.json()}).then(function(s){"
    "document.getElementById('cur').textContent=(s.titles&&s.titles[s.index])||s.current||'-';"
    "var ni=s.index+1;document.getElementById('nxt').textContent=(s.manual>0)?(s.next_title||'歌单播放中'):((s.titles&&ni<s.count&&s.titles[ni])||s.next||'-');"
    "document.getElementById('vol').value=s.volume;document.getElementById('volv').textContent=s.volume;"
    "document.getElementById('bri').value=s.brightness;document.getElementById('briv').textContent=s.brightness;"
    "var el=s.elapsed||0,du=s.duration||0;"
    "document.getElementById('progtxt').textContent=fmt(el)+' / '+fmt(du);"
    "document.getElementById('prog').style.width=(du>0?Math.min(100,el*100/du):0)+'%';"
    "var ul=document.getElementById('list');ul.innerHTML='';"
    "if(s.total&&s.count>0)document.getElementById('cinfo').textContent='已缓存 '+s.count+' 首 / 榜单共 '+s.total+' 首';"
    "s.songs.forEach(function(id,i){var li=document.createElement('li');if(i===s.index)li.className='active';"
    "var no=(s.pos&&s.pos[i])?s.pos[i]:(i+1);"
    "var sp=document.createElement('span');sp.textContent=no+'. '+((s.titles&&s.titles[i])||id);"
    "sp.style.cursor='pointer';sp.onclick=function(){cmd('/api/music',{song:id})};"
    "var b=document.createElement('button');b.className='red';b.textContent='删';"
    "b.onclick=function(){cmd('/api/music/remove',{id:id})};"
    "li.appendChild(sp);li.appendChild(b);ul.appendChild(li)});"
    "var mm={m0:0,m1:1,m2:2,m3:3,m4:4,m5:5};"
    "Object.keys(mm).forEach(function(id){document.getElementById(id).className=(s.mode===mm[id])?'':'gray'});"
    "var scn=['彗星环绕','节拍水波','光瀑流','万花筒','能量柱'];"
    "document.getElementById('scn').textContent=(s.mode===1)?('当前: '+(scn[s.scene]||'-')+(s.rauto?' · 自动轮播':' · 已锁定单组')):'律动含 5 组动画, 可单独锁定';"
    "var rb=['ra','s0','s1','s2','s3','s4'];"
    "rb.forEach(function(id,i){var e=document.getElementById(id);if(e)e.className=((s.rauto===1&&i===0)||(s.rauto===0&&s.scene===i-1))?'':'gray'});"
    "var ds=document.getElementById('dsc'),dt=document.getElementById('dst');"
    "if(ds)ds.className=(s.dscroll===1)?'':'gray';if(dt)dt.className=(s.dscroll===0)?'':'gray';"
    "var ae=document.getElementById('aud');if(ae)ae.textContent=(s.mode===1)?('低音 '+s.bass+' / 100 · 节拍 '+s.beat+' · 灯光随低音与鼓点联动'):'';"
    "var qm=document.getElementById('qmode');if(qm)qm.textContent=(s.manual===2)?('随机播放中 · '+s.mpos+' / '+s.mcount+' · 播完回随机榜'):((s.manual===1)?('顺序播放中 · '+s.mpos+' / '+s.mcount):'实时随机飙升榜 · 最近 24 首不重复');"
    "if(document.activeElement!==document.getElementById('txt'))document.getElementById('txt').value=s.text||'';"
    "document.getElementById('btst').textContent=s.bt||'-';"
    "document.getElementById('btcodec').textContent=(s.bt_codec&&s.bt_codec!=='-')?(' ['+s.bt_codec+']'):'';"
    "refreshPlaylist()})}"
    "function refreshPlaylist(){fetch('/api/playlist').then(function(r){return r.json()}).then(function(d){"
    "var pl=document.getElementById('pllist');pl.innerHTML='';"
    "var items=(d&&d.items)||[];document.getElementById('plinfo').textContent='共 '+items.length+' 首';"
    "items.forEach(function(it){var li=document.createElement('li');"
    "var sp=document.createElement('span');sp.textContent=it[1];sp.style.cursor='pointer';"
    "sp.onclick=function(){cmd('/api/music',{song:it[0]})};"
    "var b=document.createElement('button');b.className='red';b.textContent='删';"
    "b.onclick=function(){cmd('/api/playlist/remove',{id:it[0]})};"
    "li.appendChild(sp);li.appendChild(b);pl.appendChild(li)})})}"
    "initGrid();loadDraw();refresh();setInterval(refresh,2000);"
    "</script></body></html>";

static const char s_page_ok[] =
    "<!doctype html><html><head><meta charset=utf-8><title>OK</title></head>"
    "<body style=font-family:system-ui;padding:32px><h2>已提交，正在连接 Wi-Fi…</h2></body></html>";

static const char s_page_msg_ok[] =
    "<!doctype html><html><head><meta charset=utf-8><title>OK</title></head>"
    "<body style=font-family:system-ui;padding:32px><h2>已设置</h2>"
    "<p><a href=/>返回</a></p></body></html>";

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */
/* Send whole response in one TCP write, then let lwIP flush before close().
 * NOTE: tal_net_shutdown() crashes this platform's lwIP (NULL conn in
 * lwip_netconn_do_close), so do NOT call shutdown here. */
static void http_reply_raw(int fd, const char *data, int len)
{
    int sent = 0;
    int stall = 0;
    while (sent < len) {
        int n = tal_net_send(fd, data + sent, (uint32_t)(len - sent));
        if (n > 0) {
            sent += n;
            stall = 0;
        } else if (++stall >= 10) {
            PR_WARN("http send stalled at %d/%d (ret=%d)", sent, len, n);
            break;
        } else {
            tal_system_sleep(20);
        }
    }
    tal_system_sleep(200);
}

static void http_send(int fd, const char *status, const char *ctype, const char *body)
{
    static char resp[16384] = {0};
    int hdr_len = snprintf(resp, sizeof(resp),
                           "HTTP/1.1 %s\r\n"
                           "Content-Type: %s; charset=utf-8\r\n"
                           "Cache-Control: no-store\r\n"
                           "Content-Length: %d\r\n"
                           "Connection: close\r\n\r\n",
                           status, ctype, (int)strlen(body));
    int body_len = (int)strlen(body);
    if (hdr_len > 0 && hdr_len + body_len <= (int)sizeof(resp)) {
        memcpy(resp + hdr_len, body, (size_t)body_len);
        http_reply_raw(fd, resp, hdr_len + body_len);
    } else {
        PR_ERR("http resp too large: hdr=%d body=%d cap=%d",
               hdr_len, body_len, (int)sizeof(resp));
    }
}

static void http_send_redirect(int fd, const char *location)
{
    char resp[256] = {0};
    int len = snprintf(resp, sizeof(resp),
                       "HTTP/1.1 302 Found\r\n"
                       "Location: %s\r\n"
                       "Content-Length: 0\r\n"
                       "Connection: close\r\n\r\n", location);
    if (len > 0) {
        http_reply_raw(fd, resp, len);
    }
}

static const char *str_case_find(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    const char *p = hay;
    for (; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               (char)tolower((unsigned char)p[i]) == (char)tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return p;
        }
    }
    return NULL;
}

static void url_decode(char *s)
{
    char *r = s;
    char *w = s;
    while (*r != '\0') {
        if ((*r == '%') && r[1] && r[2]) {
            int hi = -1, lo = -1;
            if (r[1] >= '0' && r[1] <= '9') hi = r[1] - '0';
            else if (r[1] >= 'a' && r[1] <= 'f') hi = r[1] - 'a' + 10;
            else if (r[1] >= 'A' && r[1] <= 'F') hi = r[1] - 'A' + 10;
            if (r[2] >= '0' && r[2] <= '9') lo = r[2] - '0';
            else if (r[2] >= 'a' && r[2] <= 'f') lo = r[2] - 'a' + 10;
            else if (r[2] >= 'A' && r[2] <= 'F') lo = r[2] - 'A' + 10;
            if (hi >= 0 && lo >= 0) {
                *w++ = (char)((hi << 4) | lo);
                r += 3;
                continue;
            }
        }
        *w++ = (*r == '+') ? ' ' : *r;
        r++;
    }
    *w = '\0';
}

static void parse_form_field(const char *body, const char *key, char *out, uint32_t out_len)
{
    char pattern[32] = {0};
    const char *start = NULL;
    const char *end = NULL;
    uint32_t n = 0;

    snprintf(pattern, sizeof(pattern), "%s=", key);
    start = strstr(body, pattern);
    if (start == NULL) {
        out[0] = '\0';
        return;
    }
    start += strlen(pattern);
    end = strchr(start, '&');
    if (end == NULL) {
        end = start + strlen(start);
    }
    n = (uint32_t)(end - start);
    if (n >= out_len) {
        n = out_len - 1;
    }
    memcpy(out, start, n);
    out[n] = '\0';
    url_decode(out);
}

static void parse_json_string(const char *body, const char *key, char *out, uint32_t out_len)
{
    char pattern[32] = {0};
    const char *p = NULL;
    const char *sp = NULL;
    const char *ep = NULL;
    uint32_t n = 0;

    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(body, pattern);
    if (p == NULL) {
        out[0] = '\0';
        return;
    }
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL) {
        out[0] = '\0';
        return;
    }
    sp = strchr(p, '"');
    if (sp == NULL) {
        out[0] = '\0';
        return;
    }
    sp++;
    ep = strchr(sp, '"');
    if (ep == NULL) {
        out[0] = '\0';
        return;
    }
    n = (uint32_t)(ep - sp);
    if (n >= out_len) {
        n = out_len - 1;
    }
    memcpy(out, sp, n);
    out[n] = '\0';
}

/** Parse numeric JSON field ("key":123) */
static OPERATE_RET parse_json_int(const char *body, const char *key, int *out)
{
    char pattern[32] = {0};
    const char *p = NULL;

    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(body, pattern);
    if (p == NULL) {
        return OPRT_NOT_FOUND;
    }
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL) {
        return OPRT_COM_ERROR;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!isdigit((unsigned char)*p) && *p != '-') {
        return OPRT_COM_ERROR;
    }
    *out = atoi(p);
    return OPRT_OK;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* DNS on UDP 53 is handled by the CP core (cif_wifi_dp.c routes port 53
 * there); its process_dns_message() resolves queries to the SoftAP IP. */

/* ------------------------------------------------------------------------- */
/* HTTP server                                                               */
/* ------------------------------------------------------------------------- */
static void append_json_str(char *dst, size_t cap, int *pos, const char *s)
{
    if (s == NULL) {
        return;
    }
    for (; *s != '\0' && *pos < (int)cap - 2; s++) {
        dst[(*pos)++] = (*s == '"' || *s == '\\') ? ' ' : *s;
    }
}

static void http_handle(int fd, char *raw, int raw_len)
{
    char method[16] = {0};
    char path[128] = {0};
    char *body = NULL;
    int body_len = 0;
    const char *hdr_end = NULL;
    const char *cl = NULL;

    raw[raw_len] = '\0';
    if (sscanf(raw, "%15s %127s", method, path) != 2) {
        http_send(fd, "400 Bad Request", "text/plain", "bad request");
        return;
    }

    hdr_end = strstr(raw, "\r\n\r\n");
    if (hdr_end != NULL) {
        body = (char *)hdr_end + 4;
        cl = str_case_find(raw, "Content-Length:");
        if (cl != NULL) {
            body_len = atoi(cl + 15);
            if (body_len < 0 || (body + body_len) > (raw + raw_len)) {
                body_len = (int)((raw + raw_len) - body);
            }
        } else {
            body_len = (int)((raw + raw_len) - body);
        }
        ((char *)hdr_end)[0] = '\0'; /* limit subsequent header checks to header section */
        body[body_len] = '\0';
    }

    PR_DEBUG("http %s %s", method, path);

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            http_send(fd, "200 OK", "text/html",
                      (s_state == PORTAL_STATE_STA) ? s_page_message : s_page_provision);
        } else if (strcmp(path, "/api/status") == 0) {
            static char json[8192]; /* keep large JSON off the HTTP stack */
            json[0] = '\0';
            /* In manual-queue mode the rolling chart cache no longer describes
             * what plays next: resolve the queue's next ID against the saved
             * playlist so the "接下来" label shows the real song. */
            char ntitle[MUSIC_TITLE_MAX] = {0};
            if (music_player_manual_mode() != 0) {
                const char *nid = music_player_manual_next_id();
                if (nid[0] != '\0') {
                    for (int i = 0; i < s_pl_count; i++) {
                        if (strcmp(s_pl_id[i], nid) == 0) {
                            snprintf(ntitle, sizeof(ntitle), "%s", s_pl_title[i]);
                            break;
                        }
                    }
                    if (ntitle[0] == '\0') {
                        snprintf(ntitle, sizeof(ntitle), "歌单下一曲 %s", nid);
                    }
                } else {
                    snprintf(ntitle, sizeof(ntitle), "播完回飙升榜");
                }
            }
            int n = snprintf(json, sizeof(json),
                             "{\"state\":%d,\"current\":\"%s\",\"next\":\"%s\",\"next_title\":\"%s\","
                             "\"index\":%d,\"count\":%d,\"total\":%d,\"volume\":%d,"
                             "\"playing\":%s,\"paused\":%s,\"elapsed\":%d,\"duration\":%d,"
                             "\"brightness\":%d,\"mode\":%d,\"scene\":%d,\"rauto\":%d,\"dscroll\":%d,"
                             "\"bass\":%d,\"beat\":%u,\"manual\":%d,\"mpos\":%d,\"mcount\":%d,\"text\":\"%s\","
                             "\"bt\":\"%s\",\"bt_state\":%d,\"bt_codec\":\"%s\","
                             "\"bt_evt\":%u,\"bt_ierr\":%d,"
                             "\"bt_frames\":%u,\"bt_drop\":%u,\"toplist\":%s,\"titles\":[",
                             (int)s_state, music_player_current_id(),
                             music_player_next_id(), ntitle,
                             music_player_current_index(),
                             music_player_count(), music_player_total(),
                             music_player_get_volume(),
                             music_player_is_playing() ? "true" : "false",
                             music_player_is_paused() ? "true" : "false",
                             music_player_get_elapsed(), music_player_get_duration(),
                             s_brightness, wifi_portal_get_display_mode(),
                             cylinder_led_rhythm_scene(), cylinder_led_rhythm_auto(),
                             cylinder_led_draw_scroll(),
                             music_bass_energy(), (unsigned)music_beat_tick(),
                             music_player_manual_mode(), music_player_manual_pos(),
                             music_player_manual_count(),
                             wifi_portal_get_scroll_text(),
                             bt_audio_state_str(), bt_audio_state(), bt_audio_codec_str(),
                             (unsigned)bt_audio_evt_count(), bt_audio_init_err(),
                             (unsigned)bt_audio_play_frames(), (unsigned)bt_audio_drop_count(),
                             music_player_toplist_loaded() ? "true" : "false");
            if (n < 0) n = 0;
            if (n >= (int)sizeof(json)) n = (int)sizeof(json) - 1;
            for (int i = 0; i < music_player_count() && n < (int)sizeof(json) - 128; i++) {
                if (i > 0) json[n++] = ',';
                json[n++] = '"';
                append_json_str(json, sizeof(json), &n, music_player_title_at(i));
                json[n++] = '"';
            }
            if (n < (int)sizeof(json) - 16) {
                snprintf(json + n, sizeof(json) - (size_t)n, "],\"songs\":[");
                n = (int)strlen(json);
            }
            for (int i = 0; i < music_player_count() && n < (int)sizeof(json) - 32; i++) {
                if (i > 0) json[n++] = ',';
                json[n++] = '"';
                append_json_str(json, sizeof(json), &n, music_player_song_at(i));
                json[n++] = '"';
            }
            if (n < (int)sizeof(json) - 16) {
                snprintf(json + n, sizeof(json) - (size_t)n, "],\"pos\":[");
                n = (int)strlen(json);
            }
            for (int i = 0; i < music_player_count() && n < (int)sizeof(json) - 16; i++) {
                if (i > 0) json[n++] = ',';
                n += snprintf(json + n, sizeof(json) - (size_t)n, "%d",
                              music_player_chart_pos_at(i));
                if (n >= (int)sizeof(json)) n = (int)sizeof(json) - 1;
            }
            if (n < (int)sizeof(json) - 16) {
                snprintf(json + n, sizeof(json) - (size_t)n, "],\"spec\":[");
                n = (int)strlen(json);
            }
            for (int i = 0; i < 17 && n < (int)sizeof(json) - 16; i++) {
                if (i > 0) json[n++] = ',';
                int sv = music_spectrum_get(i);
                n += snprintf(json + n, sizeof(json) - (size_t)n, "%d", sv);
                if (n >= (int)sizeof(json)) n = (int)sizeof(json) - 1;
            }
            if (n < (int)sizeof(json) - 4) {
                snprintf(json + n, sizeof(json) - (size_t)n, "]}");
            }
            http_send(fd, "200 OK", "application/json", json);
        } else if (strcmp(path, "/api/draw") == 0) {
            static char draw_json[CYLINDER_DRAW_BYTES * 2 + 32];
            uint8_t rgb[CYLINDER_DRAW_BYTES];
            cylinder_led_get_draw(rgb);
            int n = snprintf(draw_json, sizeof(draw_json), "{\"data\":\"");
            for (int i = 0; i < CYLINDER_DRAW_BYTES && n < (int)sizeof(draw_json) - 2; i++) {
                n += snprintf(draw_json + n, sizeof(draw_json) - (size_t)n, "%02X", rgb[i]);
            }
            snprintf(draw_json + n, sizeof(draw_json) - (size_t)n, "\"}");
            http_send(fd, "200 OK", "application/json", draw_json);
        } else if (strcmp(path, "/api/playlist") == 0) {
            static char pl_json[4096];
            char safe[MUSIC_TITLE_MAX * 2];
            int n = snprintf(pl_json, sizeof(pl_json), "{\"items\":[");
            for (int i = 0; i < s_pl_count && n < (int)sizeof(pl_json) - 200; i++) {
                json_safe_copy(s_pl_title[i], safe, sizeof(safe));
                n += snprintf(pl_json + n, sizeof(pl_json) - (size_t)n,
                              "%s[\"%s\",\"%s\"]", (i > 0) ? "," : "",
                              s_pl_id[i], safe);
            }
            snprintf(pl_json + n, sizeof(pl_json) - (size_t)n, "]}");
            http_send(fd, "200 OK", "application/json", pl_json);
        } else if (strncmp(path, "/api/search?q=", 14) == 0) {
            char q[96] = {0};
            int offset = 0;
            static char json[8192]; /* keep large JSON off the HTTP stack */
            json[0] = '\0';
            const char *rest = path + 14;
            const char *amp = strchr(rest, '&');
            size_t qlen = (amp != NULL) ? (size_t)(amp - rest) : strlen(rest);
            if (qlen >= sizeof(q)) {
                qlen = sizeof(q) - 1;
            }
            memcpy(q, rest, qlen);
            q[qlen] = '\0';
            if (amp != NULL) {
                const char *off = strstr(amp, "offset=");
                if (off != NULL) {
                    offset = atoi(off + 7);
                }
            }
            url_decode(q);
            if (music_player_search_page(q, offset, json, sizeof(json)) != OPRT_OK) {
                http_send(fd, "200 OK", "application/json", "[]");
            } else {
                http_send(fd, "200 OK", "application/json", json);
            }
        } else if (s_state == PORTAL_STATE_AP) {
            /* Captive portal probe URLs -> redirect to setup page */
            char loc[64] = {0};
            snprintf(loc, sizeof(loc), "http://%s/", AP_IP_STR);
            http_send_redirect(fd, loc);
        } else {
            http_send(fd, "404 Not Found", "text/plain", "not found");
        }
    } else if (strcmp(method, "POST") == 0) {
        if (body == NULL) {
            http_send(fd, "400 Bad Request", "text/plain", "no body");
            return;
        }
        if (strcmp(path, "/api/provision") == 0) {
            if (strstr(raw, "application/json") != NULL) {
                parse_json_string(body, "ssid", s_sta_ssid, sizeof(s_sta_ssid));
                parse_json_string(body, "password", s_sta_passwd, sizeof(s_sta_passwd));
            } else {
                parse_form_field(body, "ssid", s_sta_ssid, sizeof(s_sta_ssid));
                parse_form_field(body, "password", s_sta_passwd, sizeof(s_sta_passwd));
            }
            if (s_sta_ssid[0] == '\0') {
                http_send(fd, "400 Bad Request", "text/plain", "ssid required");
                return;
            }
            kv_save_wifi(s_sta_ssid, s_sta_passwd);
            s_provision_due_ms = tal_system_get_millisecond() + PROVISION_DELAY_MS;
            s_provision_pending = TRUE;
            PR_NOTICE("provision requested: ssid=%s", s_sta_ssid);
            http_send(fd, "200 OK", "text/html", s_page_ok);
        } else if (strcmp(path, "/api/brightness") == 0) {
            int bri = -1;
            if (strstr(raw, "application/json") != NULL) {
                parse_json_int(body, "brightness", &bri);
            } else {
                char bri_str[16] = {0};
                parse_form_field(body, "brightness", bri_str, sizeof(bri_str));
                bri = atoi(bri_str);
            }
            if (bri < 0 || bri > 100) {
                http_send(fd, "400 Bad Request", "text/plain", "invalid brightness");
            } else {
                s_brightness = bri;
                kv_save_brightness(bri);
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/bt/test") == 0) {
            static char json[1024];
            json[0] = '\0';
            bt_audio_selftest(json, sizeof(json));
            http_send(fd, "200 OK", "application/json", json);
        } else if (strcmp(path, "/api/draw") == 0) {
            char hex[CYLINDER_DRAW_BYTES * 2 + 8] = {0};
            if (strstr(raw, "application/json") != NULL) {
                parse_json_string(body, "data", hex, sizeof(hex));
            }
            if (strlen(hex) != CYLINDER_DRAW_BYTES * 2) {
                http_send(fd, "400 Bad Request", "text/plain", "invalid draw data");
            } else {
                uint8_t rgb[CYLINDER_DRAW_BYTES];
                BOOL_T ok = TRUE;
                for (int i = 0; i < CYLINDER_DRAW_BYTES; i++) {
                    int hi = hex_nibble(hex[i * 2]);
                    int lo = hex_nibble(hex[i * 2 + 1]);
                    if (hi < 0 || lo < 0) {
                        ok = FALSE;
                        break;
                    }
                    rgb[i] = (uint8_t)((hi << 4) | lo);
                }
                if (!ok) {
                    http_send(fd, "400 Bad Request", "text/plain", "invalid hex");
                } else {
                    cylinder_led_set_draw(rgb);
                    kv_save_draw(rgb);
                    s_display_mode = 4;
                    kv_save_mode(4);
                    PR_NOTICE("pixel canvas uploaded (5x17)");
                    http_send(fd, "200 OK", "text/html", s_page_msg_ok);
                }
            }
        } else if (strcmp(path, "/api/display") == 0) {
            int mode = -1;
            int next_scene = 0;
            int scene_req = -1;
            int rauto = -1;
            int dscroll = -1;
            char text[64] = {0};
            BOOL_T has_text = FALSE;
            if (strstr(raw, "application/json") != NULL) {
                parse_json_int(body, "mode", &mode);
                parse_json_int(body, "next", &next_scene);
                parse_json_int(body, "scene", &scene_req);
                parse_json_int(body, "rauto", &rauto);
                parse_json_int(body, "dscroll", &dscroll);
                parse_json_string(body, "text", text, sizeof(text));
            } else {
                char mode_str[16] = {0};
                parse_form_field(body, "mode", mode_str, sizeof(mode_str));
                mode = atoi(mode_str);
                parse_form_field(body, "text", text, sizeof(text));
            }
            if (text[0] != '\0') {
                has_text = TRUE;
            }
            if ((mode == -1 && !has_text && !next_scene && scene_req < 0 &&
                 rauto < 0 && dscroll < 0) ||
                (mode != -1 && (mode < 0 || mode > 5)) ||
                (scene_req != -1 && (scene_req < 0 || scene_req >= 5))) {
                http_send(fd, "400 Bad Request", "text/plain", "invalid mode");
            } else {
                if (scene_req >= 0) {
                    cylinder_led_set_rhythm_scene(scene_req);
                    if (mode < 0) {
                        s_display_mode = 1;
                        kv_save_mode(1);
                    }
                }
                if (rauto >= 0) {
                    cylinder_led_set_rhythm_auto(rauto);
                }
                if (dscroll >= 0) {
                    cylinder_led_set_draw_scroll(dscroll);
                    if (mode < 0) {
                        s_display_mode = 4;
                        kv_save_mode(4);
                    }
                }
                if (next_scene == 1) {
                    cylinder_led_rhythm_next();
                    if (mode < 0) {
                        s_display_mode = 1;
                        kv_save_mode(1);
                    }
                }
                if (mode >= 0) {
                    s_display_mode = mode;
                    kv_save_mode(mode);
                }
                if (has_text) {
                    char clean[40] = {0};
                    sanitize_scroll_text(text, clean, sizeof(clean));
                    if (clean[0] != '\0') {
                        snprintf(s_scroll_text, sizeof(s_scroll_text), "%s", clean);
                        kv_save_text(s_scroll_text);
                    }
                    if (mode < 0) {
                        s_display_mode = 3;
                        kv_save_mode(3);
                    }
                }
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/volume") == 0) {
            int vol = -1;
            if (strstr(raw, "application/json") != NULL) {
                parse_json_int(body, "volume", &vol);
            } else {
                char vol_str[16] = {0};
                parse_form_field(body, "volume", vol_str, sizeof(vol_str));
                vol = atoi(vol_str);
            }
            if (vol < 0 || vol > 100 || music_player_set_volume(vol) != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "invalid volume");
            } else {
                kv_save_volume(vol);
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/playlist/add") == 0 ||
                   strcmp(path, "/api/playlist/remove") == 0) {
            char pid[24] = {0};
            char ptitle[MUSIC_TITLE_MAX] = {0};
            BOOL_T is_json = (strstr(raw, "application/json") != NULL);
            if (is_json) {
                parse_json_string(body, "id", pid, sizeof(pid));
                parse_json_string(body, "title", ptitle, sizeof(ptitle));
            } else {
                parse_form_field(body, "id", pid, sizeof(pid));
                parse_form_field(body, "title", ptitle, sizeof(ptitle));
            }
            BOOL_T ok = (strcmp(path, "/api/playlist/add") == 0)
                            ? playlist_add(pid, ptitle)
                            : playlist_remove(pid);
            if (!ok) {
                http_send(fd, "400 Bad Request", "text/plain",
                          "歌曲ID无效或歌单已满（上限30首）");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/playlist/clear") == 0) {
            s_pl_count = 0;
            playlist_save_kv();
            http_send(fd, "200 OK", "text/html", s_page_msg_ok);
        } else if (strcmp(path, "/api/playlist/play") == 0) {
            int shuffle = 0;
            if (strstr(raw, "application/json") != NULL) {
                parse_json_int(body, "shuffle", &shuffle);
                if (strstr(body, "\"shuffle\":true") != NULL) {
                    shuffle = 1;
                }
            }
            static char csv[1024];
            int n = 0;
            for (int i = 0; i < s_pl_count && n < (int)sizeof(csv) - 24; i++) {
                n += snprintf(csv + n, sizeof(csv) - (size_t)n,
                              "%s%s", (i > 0) ? "," : "", s_pl_id[i]);
            }
            if (s_pl_count == 0 ||
                music_player_play_manual_queue(csv, shuffle != 0) != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "歌单为空或播放失败");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/playlist/reshuffle") == 0) {
            if (music_player_reshuffle_queue() != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "当前不在歌单播放中");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/music") == 0) {
            char input[160] = {0};
            if (strstr(raw, "application/json") != NULL) {
                parse_json_string(body, "song", input, sizeof(input));
            } else {
                parse_form_field(body, "song", input, sizeof(input));
            }
            OPERATE_RET mrt = music_player_add(input);
            if (mrt == OPRT_OK) {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            } else if (mrt == OPRT_NOT_FOUND) {
                http_send(fd, "400 Bad Request", "text/plain", "该歌曲不可播放（版权或VIP限制）");
            } else if (mrt == OPRT_INVALID_PARM) {
                http_send(fd, "400 Bad Request", "text/plain", "歌曲ID无效");
            } else {
                http_send(fd, "400 Bad Request", "text/plain", "该歌曲不可播放（版权或VIP限制）或获取失败，请重试");
            }
        } else if (strcmp(path, "/api/music/play") == 0) {
            if (music_player_resume() != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "playlist empty");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/music/pause") == 0) {
            if (music_player_pause() != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "not playing");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/music/next") == 0) {
            if (music_player_next() != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "playlist empty");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/music/prev") == 0) {
            if (music_player_prev() != OPRT_OK) {
                http_send(fd, "400 Bad Request", "text/plain", "playlist empty");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/music/stop") == 0) {
            (void)music_player_stop();
            http_send(fd, "200 OK", "text/html", s_page_msg_ok);
        } else if (strcmp(path, "/api/music/clear") == 0) {
            (void)music_player_clear();
            http_send(fd, "200 OK", "text/html", s_page_msg_ok);
        } else if (strcmp(path, "/api/music/remove") == 0) {
            char id[24] = {0};
            if (strstr(raw, "application/json") != NULL) {
                parse_json_string(body, "id", id, sizeof(id));
            } else {
                parse_form_field(body, "id", id, sizeof(id));
            }
            if (music_player_remove(id) != OPRT_OK) {
                http_send(fd, "404 Not Found", "text/plain", "song not found");
            } else {
                http_send(fd, "200 OK", "text/html", s_page_msg_ok);
            }
        } else if (strcmp(path, "/api/toplist") == 0) {
            /* Refresh asynchronously so the HTTP server never stalls */
            s_toplist_pending = TRUE;
            http_send(fd, "200 OK", "text/html", s_page_msg_ok);
        } else {
            http_send(fd, "404 Not Found", "text/plain", "not found");
        }
    } else {
        http_send(fd, "405 Method Not Allowed", "text/plain", "method not allowed");
    }
}

static void http_server_thread(void *arg)
{
    int listen_fd = tal_net_socket_create(PROTOCOL_TCP);
    char *raw = NULL;
    (void)arg;

    if (listen_fd < 0) {
        PR_ERR("http socket create fail");
        return;
    }
    (void)tal_net_set_reuse(listen_fd);
    if (tal_net_bind(listen_fd, 0, HTTP_PORT) != OPRT_OK ||
        tal_net_listen(listen_fd, 2) != OPRT_OK) {
        PR_ERR("http bind/listen %d fail", HTTP_PORT);
        tal_net_close(listen_fd);
        return;
    }
    PR_NOTICE("http server listening on port %d", HTTP_PORT);

    raw = (char *)malloc(HTTP_BUF_SIZE + 1);
    if (raw == NULL) {
        tal_net_close(listen_fd);
        return;
    }

    while (1) {
        TUYA_IP_ADDR_T client_ip = 0;
        int client_fd = tal_net_accept(listen_fd, &client_ip, NULL);
        int total = 0;
        if (client_fd < 0) {
            tal_system_sleep(50);
            continue;
        }
        (void)tal_net_set_timeout(client_fd, HTTP_RECV_TIMEOUT, TRANS_RECV);

        while (total < HTTP_BUF_SIZE) {
            int n = tal_net_recv(client_fd, raw + total, (uint32_t)(HTTP_BUF_SIZE - total));
            if (n <= 0) {
                break;
            }
            total += n;
            if (strstr(raw, "\r\n\r\n") != NULL) {
                const char *cl = str_case_find(raw, "Content-Length:");
                if (cl == NULL) {
                    break;
                }
                const char *hdr_end = strstr(raw, "\r\n\r\n") + 4;
                int need = atoi(cl + 15) + (int)(hdr_end - raw);
                if (total >= need) {
                    break;
                }
            }
        }
        if (total > 0) {
            http_handle(client_fd, raw, total);
        }
        tal_net_close(client_fd);
    }

    free(raw);
    tal_net_close(listen_fd);
}

/* ------------------------------------------------------------------------- */
/* Wi-Fi state manager                                                       */
/* ------------------------------------------------------------------------- */
static void wifi_event_cb(WF_EVENT_E event, void *arg)
{
    (void)event;
    (void)arg;
}

static OPERATE_RET softap_start(void)
{
    WF_AP_CFG_IF_S *cfg = &s_ap_cfg;
    memset(cfg, 0, sizeof(*cfg));
    strncpy((char *)cfg->ssid, AP_SSID, WIFI_SSID_LEN);
    strncpy((char *)cfg->passwd, AP_PASSWD, WIFI_PASSWD_LEN);
    cfg->s_len = (uint8_t)strlen(AP_SSID);
    cfg->p_len = (uint8_t)strlen(AP_PASSWD);
    cfg->chan = AP_CHANNEL;
    cfg->md = WAAM_WPA2_PSK;
    cfg->max_conn = 4;
    cfg->ms_interval = 100;
    strncpy(cfg->ip.ip, AP_IP_STR, sizeof(cfg->ip.ip) - 1);
    strncpy(cfg->ip.mask, AP_MASK_STR, sizeof(cfg->ip.mask) - 1);
    strncpy(cfg->ip.gw, AP_GW_STR, sizeof(cfg->ip.gw) - 1);

    OPERATE_RET rt = tal_wifi_set_work_mode(WWM_SOFTAP);
    if (rt != OPRT_OK) {
        PR_ERR("set softap mode fail: %d", rt);
        return rt;
    }
    rt = tal_wifi_ap_start(cfg);
    if (rt != OPRT_OK) {
        PR_ERR("softap start fail: %d", rt);
        return rt;
    }
    s_state = PORTAL_STATE_AP;
    PR_NOTICE("SoftAP started: %s / %s @ %s", AP_SSID, AP_PASSWD, AP_IP_STR);
    return OPRT_OK;
}

static THREAD_HANDLE s_toplist_thread = NULL;

static void toplist_worker(void *arg)
{
    (void)arg;
    PR_NOTICE("toplist refresh start");
    (void)music_player_refresh_toplist();
    PR_NOTICE("toplist refresh done, count=%d", music_player_count());
    s_toplist_thread = NULL;
}

static void start_toplist_refresh(void)
{
    if (s_toplist_thread != NULL) {
        PR_WARN("toplist worker already running, skip");
        return;
    }
    PR_NOTICE("start toplist worker");
    THREAD_CFG_T cfg = {0};
    cfg.stackDepth = 1024 * 10;
    cfg.priority = THREAD_PRIO_3;
    cfg.thrdname = "toplist_work";
    if (tal_thread_create_and_start(&s_toplist_thread, NULL, NULL,
                                    toplist_worker, NULL, &cfg) != OPRT_OK) {
        s_toplist_thread = NULL;
    }
}

static void mgr_thread(void *arg)
{
    uint32_t btn_down_ms = 0;
    BOOL_T btn_bt_done = FALSE;
    BOOL_T btn_reset_done = FALSE;
    uint32_t now = 0;
    uint32_t sta_chk_ms = 0;
    uint32_t sta_lost_ms = 0;
    BOOL_T toplist_fetched = FALSE;
    (void)arg;

    while (1) {
        now = tal_system_get_millisecond();

        /* P29 button:
         *   short press (<5s)      = pause / resume music
         *   hold >=5s              = disconnect current Bluetooth device
         *   hold >=10s             = forget Wi-Fi and restart provisioning */
        TUYA_GPIO_LEVEL_E lv = TUYA_GPIO_LEVEL_HIGH;
        if (tkl_gpio_read(RESET_BUTTON_PIN, &lv) == OPRT_OK &&
            lv == TUYA_GPIO_LEVEL_LOW) {
            if (btn_down_ms == 0) {
                btn_down_ms = now;
                btn_bt_done = FALSE;
                btn_reset_done = FALSE;
            } else if (!btn_bt_done && (now - btn_down_ms >= 5000)) {
                btn_bt_done = TRUE;
                PR_NOTICE("P29 hold 5s: disconnect current Bluetooth device");
                (void)bt_audio_disconnect();
            } else if (!btn_reset_done && (now - btn_down_ms >= 10000)) {
                btn_reset_done = TRUE;
                PR_NOTICE("P29 hold 10s: forget Wi-Fi and restart SoftAP");
                s_provision_pending = FALSE;
                kv_clear_wifi();
                s_sta_ssid[0] = '\0';
                s_sta_passwd[0] = '\0';
                s_display_mode = 0;
                (void)bt_audio_disconnect();
                (void)tal_wifi_station_disconnect();
                (void)tal_wifi_ap_stop();
                tal_system_sleep(200);
                (void)softap_start();
                btn_down_ms = 0;
                btn_bt_done = FALSE;
                continue;
            }
        } else if (btn_down_ms != 0) {
            if (!btn_bt_done && !btn_reset_done) {
                if (music_player_is_playing()) {
                    PR_NOTICE("P29 short press: pause music");
                    (void)music_player_pause();
                } else {
                    /* Covers both paused and stopped (e.g. right after boot
                     * when the chart is loaded but playback has not started). */
                    PR_NOTICE("P29 short press: start / resume music");
                    (void)music_player_resume();
                }
            }
            btn_down_ms = 0;
            btn_bt_done = FALSE;
            btn_reset_done = FALSE;
        }

        if (s_provision_pending && now >= s_provision_due_ms) {
            s_provision_pending = FALSE;
            (void)tal_wifi_ap_stop();
            tal_system_sleep(300);
            if (tal_wifi_set_work_mode(WWM_STATION) == OPRT_OK &&
                tal_wifi_station_connect((int8_t *)s_sta_ssid, (int8_t *)s_sta_passwd) == OPRT_OK) {
                s_state = PORTAL_STATE_CONNECTING;
                s_connect_start_ms = tal_system_get_millisecond();
                PR_NOTICE("connecting router: %s", s_sta_ssid);
            } else {
                PR_ERR("station connect request failed, back to SoftAP");
                kv_clear_wifi();
                (void)softap_start();
            }
        } else if (s_state == PORTAL_STATE_CONNECTING) {
            WF_STATION_STAT_E stat = WSS_IDLE;
            (void)tal_wifi_station_get_status(&stat);
            if (stat == WSS_GOT_IP) {
                NW_IP_S ip = {0};
                s_state = PORTAL_STATE_STA;
                if (tal_wifi_get_ip(WF_STATION, &ip) == OPRT_OK) {
                    PR_NOTICE("STA connected! IP: %s", ip.ip);
                    snprintf(s_ip_banner, sizeof(s_ip_banner), "IP:%s   ", ip.ip);
                    s_ip_banner_until = tal_system_get_millisecond() + 12000;
                    PR_NOTICE("IP banner: %s", s_ip_banner);
                }
                if (!toplist_fetched) {
                    toplist_fetched = TRUE;
                    s_toplist_pending = TRUE;
                }
            } else if ((stat == WSS_PASSWD_WRONG || stat == WSS_NO_AP_FOUND ||
                        stat == WSS_CONN_FAIL || stat == WSS_DHCP_FAIL) ||
                       (now - s_connect_start_ms > STA_CONNECT_TIMEOUT_MS)) {
                PR_WARN("STA connect failed (stat=%d), falling back to SoftAP", (int)stat);
                kv_clear_wifi();
                s_sta_ssid[0] = '\0';
                s_sta_passwd[0] = '\0';
                (void)tal_wifi_station_disconnect();
                (void)softap_start();
            }
        } else if (s_state == PORTAL_STATE_STA && (now - sta_chk_ms) >= 2000) {
            /* Wi-Fi can be kicked while a Bluetooth link starts (RF sharing);
             * detect the loss and reconnect automatically so the web UI
             * comes back without touching the board. */
            WF_STATION_STAT_E stat = WSS_IDLE;
            sta_chk_ms = now;
            (void)tal_wifi_station_get_status(&stat);
            if (stat == WSS_GOT_IP) {
                sta_lost_ms = 0;
            } else if (sta_lost_ms == 0) {
                sta_lost_ms = now;
                PR_WARN("STA link lost (stat=%d), waiting to reconnect", (int)stat);
            } else if (now - sta_lost_ms >= 2000 && s_sta_ssid[0] != '\0') {
                PR_WARN("STA reconnect attempt (stat=%d)", (int)stat);
                sta_lost_ms = now;
                (void)tal_wifi_set_work_mode(WWM_STATION);
                (void)tal_wifi_station_connect((int8_t *)s_sta_ssid, (int8_t *)s_sta_passwd);
            }
        }
        if (s_toplist_pending && s_state == PORTAL_STATE_STA) {
            s_toplist_pending = FALSE;
            start_toplist_refresh();
        }
        music_player_tick();
        tal_system_sleep(100);
    }
}

OPERATE_RET wifi_portal_start(void)
{
    OPERATE_RET rt = OPRT_OK;
    THREAD_CFG_T cfg = {0};

    tal_kv_init(&(tal_kv_cfg_t){
        .seed = "vmlkasdh93dlvlcy",
        .key  = "dflfuap134ddlduq",
    });
    tal_sw_timer_init();
    tal_workq_init();
    kv_load_brightness();
    kv_load_display();
    kv_load_volume();
    playlist_load_kv();

    TUYA_CALL_ERR_RETURN(tal_wifi_init(wifi_event_cb));

    /* P29: internal pull-up, active low */
    TUYA_GPIO_BASE_CFG_T btn_cfg = {0};
    btn_cfg.direct = TUYA_GPIO_INPUT;
    btn_cfg.level  = TUYA_GPIO_LEVEL_HIGH;
    btn_cfg.mode   = TUYA_GPIO_PULLUP;
    if (tkl_gpio_init(RESET_BUTTON_PIN, &btn_cfg) != OPRT_OK) {
        PR_ERR("P29 gpio init fail");
    }

    THREAD_CFG_T mgr_cfg = {0};
    mgr_cfg.stackDepth = 1024 * 10;
    mgr_cfg.priority = THREAD_PRIO_2;
    mgr_cfg.thrdname = "portal_mgr";
    TUYA_CALL_ERR_RETURN(tal_thread_create_and_start(&s_mgr_thread, NULL, NULL, mgr_thread, NULL, &mgr_cfg));

    cfg.stackDepth = 1024 * 16;
    cfg.priority = THREAD_PRIO_2;
    cfg.thrdname = "portal_httpd";
    TUYA_CALL_ERR_RETURN(tal_thread_create_and_start(&s_http_thread, NULL, NULL, http_server_thread, NULL, &cfg));

    /* Restore saved Wi-Fi if present, otherwise start provisioning AP */
    if (kv_load_wifi(s_sta_ssid, sizeof(s_sta_ssid),
                     s_sta_passwd, sizeof(s_sta_passwd)) &&
        tal_wifi_set_work_mode(WWM_STATION) == OPRT_OK &&
        tal_wifi_station_connect((int8_t *)s_sta_ssid, (int8_t *)s_sta_passwd) == OPRT_OK) {
        s_state = PORTAL_STATE_CONNECTING;
        s_connect_start_ms = tal_system_get_millisecond();
        PR_NOTICE("restored Wi-Fi, connecting: %s", s_sta_ssid);
    } else {
        s_sta_ssid[0] = '\0';
        s_sta_passwd[0] = '\0';
        kv_clear_wifi();
        TUYA_CALL_ERR_RETURN(softap_start());
    }
    return rt;
}
