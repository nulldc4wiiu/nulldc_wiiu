// Box art panel & carousel cache, from libretro-thumbnails (GameTDB has no Dreamcast art).
#pragma once
#include <stdint.h>
#include <vector>

#define COVER_PANEL_W 320
void cover_request(const char *covers_dir, const char *disc_path, bool need_synopsis = true);
void cover_prefetch(const char *covers_dir, const char *const *paths, int count);
bool cover_image(const uint32_t **px, int *w, int *h);   // the selected game's art, when it is in
bool cover_peek(const char *disc_path, const uint32_t **px, int *w, int *h);
const char *cover_message();                             // why there is none
const char *cover_synopsis();   // from Wikipedia, "" if none
bool cover_changed();                          // a new cover arrived since the last call
void cover_stop();                             // waits for the download thread
bool cover_decode_png_rgba(const uint8_t *data, int len, int max_w, int max_h,
                           std::vector<uint32_t> &out_px, int *out_w, int *out_h);
