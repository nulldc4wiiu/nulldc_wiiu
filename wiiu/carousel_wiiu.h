#pragma once
#include <stdint.h>

struct CarouselGame {
    const char *name;
    const char *path;
    const char *ext;
};

struct CarouselState {
    const CarouselGame *games;
    int count;
    int sel;
    bool case_frame;
    bool bios_ok;
    bool has_update_badge;
    const char *version_str;
    const char *region_str;
    const char *vga_str;
    const char *clock_str;
    int battery;   // -1 unknown, 0 charging, 1..6 level
};

void carousel_reset_anim(int sel);
bool carousel_animating();
void carousel_draw(const CarouselState *st);
void carousel_play_launch_anim(const CarouselState *st, bool (*skip_pressed)());
