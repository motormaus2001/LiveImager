// Types used in function signatures (kept in a header so the Arduino
// builder's automatic prototypes can see them).
#pragma once
#include <stdint.h>

enum Icon { IC_PLAY, IC_PREV, IC_NEXT, IC_VOLUP, IC_VOLDN, IC_MUTE };

// Large bitmap fonts (clock_font.h, title_font.h, artist_font.h).
// Like the Adafruit GFX format, but yOffset is 16-bit so glyphs can be
// taller than 128 pixels.
struct BigGlyph {
  uint32_t offset;  // first byte in the bitmap
  uint8_t w, h;     // size in pixels
  uint8_t advance;  // distance to the next character
  int8_t xo;        // left edge relative to the cursor
  int16_t yo;       // top edge relative to the baseline (negative = above)
};
struct BigFont {
  const uint8_t* bitmap;
  const BigGlyph* glyphs;
  uint8_t first, last;
};
