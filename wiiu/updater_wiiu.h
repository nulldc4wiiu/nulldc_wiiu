#pragma once
#include <stddef.h>
#include <stdint.h>

enum UpdaterState
{
    UPD_IDLE = 0,
    UPD_CHECKING,
    UPD_READY,
    UPD_OFFLINE
};

struct UpdaterInfo
{
    UpdaterState state;
    bool update_available;
    bool has_notice;
    char remote_version[48];
    char download_url[320];
    uint32_t remote_size;
    char remote_sha256[68];
    char release_notes[220];

    char notice_id[48];
    char notice_date[24];
    char notice_title[104];
    char notice_body[280];
    int notice_likes;
    int notice_checks;
};

typedef void (*UpdaterProgressFn)(const char *stage, int percent, void *user);

void wiiu_updater_init();
void wiiu_updater_check_async();          // Lanza consulta en segundo plano (no bloquea el menú)
void wiiu_updater_get(UpdaterInfo *out);  // Copia segura del estado actual
bool wiiu_updater_find_wuhb(char *path_out, size_t path_sz);

// Envía "like" o "check" al Worker y devuelve los contadores actualizados
bool wiiu_updater_react(const char *notice_id, const char *type, int *likes_out, int *checks_out,
                        char *status_out, size_t status_sz);

// Descarga, verifica tamaño + cabecera "WUHB" + SHA-256 e instala el .wuhb con respaldo atómico
bool wiiu_updater_install(UpdaterProgressFn cb, void *user, char *status_out, size_t status_sz);