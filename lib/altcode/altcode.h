#pragma once
#include <stdint.h>

// Turning UTF-8 text into what a USB keyboard can type on Windows.
// A HID keyboard sends key positions, so only plain US ASCII is safe. Everything
// else is typed as an Alt code: hold Alt, type 0 + the Windows-1252 byte on the numpad.
namespace altcode {

// Decodes one UTF-8 codepoint and advances p. Malformed input yields U+FFFD.
inline uint32_t nextCodepoint(const char *&p) {
  uint8_t c = *p++;
  if (c < 0x80) return c;
  int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
  if (extra < 0) return 0xFFFD;
  uint32_t cp = c & (0x3F >> extra);
  for (int i = 0; i < extra; i++) {
    if ((*p & 0xC0) != 0x80) return 0xFFFD;  // also stops at the terminating '\0'
    cp = (cp << 6) | (*p++ & 0x3F);
  }
  return cp;
}

// Windows-1252 byte for a codepoint, or 0 if there is none.
inline uint8_t cp1252(uint32_t cp) {
  if (cp < 0x80 || (cp >= 0xA0 && cp <= 0xFF)) return cp;  // ASCII and Latin-1 are identical
  switch (cp) {
    case 0x20AC: return 0x80;  // €
    case 0x2026: return 0x85;  // …
    case 0x2018: return 0x91;  // ‘
    case 0x2019: return 0x92;  // ’
    case 0x201C: return 0x93;  // “
    case 0x201D: return 0x94;  // ”
    case 0x2013: return 0x96;  // –
    case 0x2014: return 0x97;  // —
  }
  return 0;
}

// ' " ` ~ ^ are dead keys on the US-International layout (common in NL), so typing
// them as normal keys could merge them with the next letter (' + e -> é).
inline bool needsAltCode(uint32_t cp) {
  if (cp >= 0x80) return true;
  return cp == '\'' || cp == '"' || cp == '`' || cp == '~' || cp == '^';
}

}  // namespace altcode
