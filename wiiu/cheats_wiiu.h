#pragma once
#include <stddef.h>
#include <string>
#include <utility>
#include <vector>

void wiiu_cheats_load(const char *game_path);
void wiiu_cheats_reload();
void wiiu_cheats_unload();
void wiiu_cheats_vblank();

int wiiu_cheats_count();
int wiiu_cheats_active_count();
const char *wiiu_cheats_desc(int idx);
const char *wiiu_cheats_code_preview(int idx);
bool wiiu_cheats_enabled(int idx);
bool wiiu_cheats_toggle(int idx);
void wiiu_cheats_disable_all();
const char *wiiu_cheats_file_path();
const char *wiiu_cheats_game_title();
const char *wiiu_cheats_source_name();

// Phase 2: Online catalog matching (multi-revision) & safe downloader
struct CheatCatalogMatch
{
    std::string local_name;                // Clean game title used by nullDC (<local_name>.cht)
    std::string local_path;                // Full disc path on SD
    std::string remote_file;               // Selected remote .cht filename (empty if no safe match)
    std::vector<std::string> remote_files; // All region-safe matching revisions (best first)
    int selected_idx = 0;                  // Active revision index in remote_files
    int score = 0;                         // 0 = no match, 80..105 = confidence
    bool has_local = false;                // True if sd:/wiiu/nulldc/cheats/<local_name>.cht exists
};

bool wiiu_cheats_fetch_index(std::vector<std::string> &out_files, char *err_out, size_t err_sz);
std::vector<CheatCatalogMatch> wiiu_cheats_match_catalog(
    const std::vector<std::pair<std::string, std::string>> &local_games,
    const std::vector<std::string> &remote_index);
bool wiiu_cheats_download_file(const std::string &remote_file, const std::string &local_name,
                               int *out_count, char *status_out, size_t status_sz);
bool wiiu_cheats_download_for_current(char *status_out, size_t status_sz);
bool wiiu_cheats_switch_revision_for_current(char *status_out, size_t status_sz);
