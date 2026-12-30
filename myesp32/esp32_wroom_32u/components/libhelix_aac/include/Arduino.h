/* Minimal Arduino.h shim for ESP-IDF builds of the vendored Helix AAC decoder.
 * Upstream aaccommon.h includes "Arduino.h" and uses PROGMEM for ROM tables.
 * On ESP32-C3 const tables already reside in flash (.rodata), so PROGMEM is a no-op.
 * This keeps every vendored RealNetworks source file byte-for-byte untouched.
 */
#ifndef _ARDUINO_COMPAT_H
#define _ARDUINO_COMPAT_H
#include <stdint.h>
#include <stddef.h>
#define PROGMEM
/* AVR PROGMEM read macros: on ESP32-C3 const tables live in flash (.rodata)
 * and are directly addressable, so these are plain dereferences. */
#define pgm_read_byte(addr)   (*(const uint8_t *)(addr))
#define pgm_read_word(addr)   (*(const uint16_t *)(addr))
#endif
