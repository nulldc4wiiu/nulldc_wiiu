#pragma once
#include <stddef.h>
#include <stdint.h>

void wiiu_report_init();
void wiiu_report_log_push(const char *line);

bool wiiu_report_save(const char *type, const char *reason, const char *game_name,
                      uint32_t pc, int seconds, uint32_t renders, uint32_t vblanks,
                      int rt_w, int fastmem, int disc_kbps, int cable, int fskip, int rdelay,
                      const char *disc_fmt = "none", uint32_t bios_crc = 0, int fps_limit = 1);

bool wiiu_report_send(char *status_out, size_t status_sz);