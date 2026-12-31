/**
 * @file bt_audio.h
 * @brief Bluetooth Classic A2DP Sink (slave) only:
 *        phone connects to "T5AI-Pixel" and streams music, we decode
 *        SBC -> speaker + LED spectrum.
 */
#ifndef __BT_AUDIO_H__
#define __BT_AUDIO_H__

#include "tuya_cloud_types.h"

void bt_audio_init(void);
BOOL_T bt_audio_is_ready(void);

int bt_audio_state(void);
BOOL_T bt_audio_is_streaming(void);
const char *bt_audio_state_str(void);
int bt_audio_disconnect(void);

const char *bt_audio_codec_str(void);
uint32_t bt_audio_evt_count(void);
int bt_audio_init_err(void);
uint32_t bt_audio_play_frames(void);
uint32_t bt_audio_drop_count(void);

/* diagnostic */
BOOL_T bt_audio_selftest(char *out, size_t cap);

#endif /* __BT_AUDIO_H__ */
