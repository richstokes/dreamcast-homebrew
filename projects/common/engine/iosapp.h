/* Engine: the iOS app (dreamkarts-ios), which runs a game in Flycast.

   The app stamps "DKiOS" and a byte into the last 6 bytes of the console ID
   (the first 2 are a checksum). Bit 0 of the byte is always set; bits 1-7
   are how far the app stretches the picture out sideways to fill the screen,
   in percent over 100 (0: plain 4:3). A real Dreamcast and stock Flycast
   never match, so nothing here changes anything on a console. All inline. */
#ifndef ENG_IOSAPP_H
#define ENG_IOSAPP_H

#include <kos.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "render.h"

/* The console ID's last byte, 0 off the app. */
static inline uint8_t iosapp_byte(void) {
    uint64_t id = syscall_sysinfo_id();
    const uint8_t *b = (const uint8_t *)&id + 2;
    return memcmp(b, "DKiOS", 5) == 0 && (b[5] & 1) ? b[5] : 0;
}

static inline bool iosapp_running(void) {
    return iosapp_byte() != 0;
}

/* How far the app stretches the picture, 1 for plain 4:3. */
static inline float iosapp_stretch(void) {
    return 1.0f + (float)(iosapp_byte() >> 1) / 100.0f;
}

/* Once at boot: draw squeezed into 4:3 with a view that much wider, for the
   app to stretch back out (r_set_anamorphic). */
static inline void iosapp_widescreen(void) {
    float stretch = iosapp_stretch();
    if(stretch <= 1.0f) return;
    r_set_anamorphic(1.0f / stretch);
    printf("iOS app: anamorphic, stretched %.2fx\n", (double)stretch);
}

#endif
