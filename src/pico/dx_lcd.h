// dx_lcd.h -- the ILI9341 SPI LCD of the Adafruit Fruit Jam Touch Deck (DX_LCD), in place
// of HSTX HDMI. See dx_lcd.c.

#ifndef DX_LCD_H
#define DX_LCD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Brings up the panel and launches core1 on the given stack. Core1 then runs the LCD's
// interrupts and a steady 60 Hz tick, which calls vsync_cb at every vertical blank as the
// HDMI driver does, and calls the background task in its main loop.
void dx_lcd_init(void (*vsync_cb)(void), uint32_t *core1_stack, size_t core1_stack_bytes);
// The function core1's main loop calls (NULL: none), as video_output_set_background_task.
void dx_lcd_set_background_task(void (*task)(void));
// Shows the 8 bpp picture fb (w x h, stride bytes a row) through lut (256 RGB565 colours)
// on the whole screen, made smaller with each screen pixel blending the colours it covers,
// and sends it once. Returns once no send reads the previous picture or palette any more.
void dx_lcd_show(const uint8_t *fb, int w, int h, int stride, const uint16_t *lut);
// Sends the picture again, after it has changed.
void dx_lcd_present(void);
// True while no send reads the picture or is about to: it may be written then.
bool dx_lcd_idle(void);
// Sends the picture again by itself every 100 ms without a dx_lcd_present (for the boot
// console, which draws without presenting), or never.
void dx_lcd_set_idle_refresh(bool on);

#ifdef __cplusplus
}
#endif

#endif
