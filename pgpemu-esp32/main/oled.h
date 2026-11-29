#ifndef OLED_H
#define OLED_H

#include <stdbool.h>

// SSD1306 128x32 (0.91") or 128x64 (0.96") over I2C, used as a text screen of
// 4 or 8 lines x 21 characters.

#define OLED_COLS 21
#define OLED_ROWS 8 // most lines (128x64)
#define OLED_DEFAULT_HEIGHT 32

// probes 0x3C and 0x3D; false if no display answers (the hub then runs without one)
bool oled_init(int sda_gpio, int scl_gpio);
bool oled_present();
// text lines on this panel: 4 (128x32) or 8 (128x64)
int oled_rows();

void oled_clear();
// text is cut at OLED_COLS; inverted draws white background, black text
void oled_text(int row, const char *text, bool inverted);
// send the frame buffer to the display
void oled_flush();

// turn every pixel on for 2 s (tests the panel without display memory)
void oled_selftest();
// panel on/off (sleep); display memory is kept
void oled_power(bool on);
// switch between 128x32 and 128x64; saved in NVS
void oled_toggle_height();

#endif /* OLED_H */
