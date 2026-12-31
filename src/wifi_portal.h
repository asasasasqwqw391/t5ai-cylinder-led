#ifndef __WIFI_PORTAL_H__
#define __WIFI_PORTAL_H__

#include "tuya_cloud_types.h"

/** LED brightness 0..100 (persisted in KV). */
int wifi_portal_get_brightness(void);

/** Display mode: 0=spectrum, 1=music-reactive disco, 2=off, 3=scrolling text. */
int wifi_portal_get_display_mode(void);

/** Text used by the scrolling-text display mode (upper-case ASCII). */
const char *wifi_portal_get_scroll_text(void);

/** Playback progress 0..100, or -1 when nothing is playing. */
int wifi_portal_get_play_progress(void);

/** True once the device has joined the router and got an IP. */
BOOL_T wifi_portal_is_connected(void);

/** Start SoftAP + captive portal + HTTP server + Wi-Fi manager. */
OPERATE_RET wifi_portal_start(void);

#endif /* __WIFI_PORTAL_H__ */
