/**
 * @file cylinder_led.h
 * @brief Custom 5x17 pixel-art canvas backed by the cylinder screen framebuffer.
 */
#ifndef __CYLINDER_LED_H__
#define __CYLINDER_LED_H__

#include "tuya_cloud_types.h"

#define CYLINDER_DRAW_W     17
#define CYLINDER_DRAW_H     5
#define CYLINDER_DRAW_PX    (CYLINDER_DRAW_W * CYLINDER_DRAW_H)
#define CYLINDER_DRAW_BYTES (CYLINDER_DRAW_PX * 3)

/** Upload a full 5x17 RGB canvas (row-major, 3 bytes per pixel). */
void cylinder_led_set_draw(const uint8_t *rgb);
/** Read back the current canvas into a CYLINDER_DRAW_BYTES buffer. */
void cylinder_led_get_draw(uint8_t *rgb);
/** Whether a canvas has been uploaded. */
BOOL_T cylinder_led_has_draw(void);
/** Seamless ring scrolling of the pixel-art canvas (0/1). */
int cylinder_led_draw_scroll(void);
void cylinder_led_set_draw_scroll(int on);
/** Current rhythm animation scene index (0..4). */
int cylinder_led_rhythm_scene(void);
/** Skip to the next rhythm animation scene immediately. */
void cylinder_led_rhythm_next(void);
/** Whether scenes auto-rotate (1) or the show is locked to one scene (0). */
int cylinder_led_rhythm_auto(void);
/** Enable/disable auto-rotation of the five scenes. */
void cylinder_led_set_rhythm_auto(int on);
/** Select scene 0..4 and lock the show to it. */
void cylinder_led_set_rhythm_scene(int scene);

#endif /* __CYLINDER_LED_H__ */
