#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "lfs.h"
#include "display_output.h"

#define CONFIG_LFS_BLOCK_SIZE FLASH_SECTOR_SIZE
#define CONFIG_LFS_BLOCK_COUNT 16u
#define CONFIG_LFS_READ_SIZE 16u
#define CONFIG_LFS_PROG_SIZE 256u
#define CONFIG_LFS_CACHE_SIZE 256u
#define CONFIG_LFS_LOOKAHEAD 32u
#define CONFIG_LFS_FLASH_OFFSET (PICO_FLASH_SIZE_BYTES - (CONFIG_LFS_BLOCK_SIZE * CONFIG_LFS_BLOCK_COUNT))
#define CONFIG_FILE_NAME "/config.bin"

_Static_assert(CONFIG_LFS_CACHE_SIZE % CONFIG_LFS_READ_SIZE == 0, "littlefs cache must be a multiple of read size");
_Static_assert(CONFIG_LFS_CACHE_SIZE % CONFIG_LFS_PROG_SIZE == 0, "littlefs cache must be a multiple of program size");
_Static_assert(CONFIG_LFS_BLOCK_SIZE % CONFIG_LFS_CACHE_SIZE == 0, "littlefs cache must divide block size");

#define CONFIG_MAGIC 0x50434f4eUL
#define CONFIG_VERSION 4u

typedef struct {
    uint32_t magic;
    uint32_t version;
    int32_t timezone_offset_seconds;
    uint8_t timezone_set;
    uint8_t clock_colour;
    uint8_t clock_colour_set;
    uint8_t wifi_configured;
    char wifi_ssid[32];
    char wifi_password[64];
    uint8_t ntp_server_set;
    char ntp_server[64];
    uint8_t date_display_mode;
    char hostname[33];
    uint8_t mac_randomize;
} persisted_config_t;

typedef struct {
    uint32_t flash_offset;
    size_t block_size;
    size_t block_count;
} flash_lfs_context_t;

static lfs_t g_lfs;
static struct lfs_config g_lfs_config;
static flash_lfs_context_t g_lfs_context;
static bool g_lfs_ready = false;

static int flash_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer, lfs_size_t size) {
    const flash_lfs_context_t *ctx = (const flash_lfs_context_t *)c->context;
    const uint8_t *source = (const uint8_t *)(XIP_BASE + ctx->flash_offset + (size_t)block * ctx->block_size + (size_t)off);
    memcpy(buffer, source, size);
    return 0;
}

static int flash_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buffer, lfs_size_t size) {
    flash_lfs_context_t *ctx = (flash_lfs_context_t *)c->context;
    uint32_t flash_offset = ctx->flash_offset + (size_t)block * ctx->block_size + (size_t)off;
    flash_range_program(flash_offset, (const uint8_t *)buffer, size);
    return 0;
}

static int flash_erase(const struct lfs_config *c, lfs_block_t block) {
    flash_lfs_context_t *ctx = (flash_lfs_context_t *)c->context;
    uint32_t flash_offset = ctx->flash_offset + (size_t)block * ctx->block_size;
    flash_range_erase(flash_offset, ctx->block_size);
    return 0;
}

static int flash_sync(const struct lfs_config *c) {
    (void)c;
    return 0;
}

static void lowercase_copy(char *dst, size_t size, const char *src) {
    if (dst == NULL || size == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t index = 0u;
    while (index + 1u < size && src[index] != '\0') {
        unsigned char ch = (unsigned char)src[index];
        dst[index] = (char)((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
        ++index;
    }
    dst[index] = '\0';
}

static void copy_string(char *dst, size_t dst_size, const char *src) {
    if (dst == NULL || dst_size == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t length = 0u;
    while (length + 1u < dst_size && src[length] != '\0') {
        dst[length] = src[length];
        ++length;
    }
    dst[length] = '\0';
}

static void config_apply_default_hostname(pico_config_t *config) {
    if (config == NULL) {
        return;
    }
    copy_string(config->hostname, sizeof(config->hostname), PICO_DEFAULT_HOSTNAME);
}

static bool config_hostname_is_valid(const char *hostname) {
    if (hostname == NULL) {
        return false;
    }
    size_t length = strlen(hostname);
    if (length == 0u || length > 32u) {
        return false;
    }
    if (hostname[0] == '-' || hostname[length - 1u] == '-') {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        unsigned char ch = (unsigned char)hostname[index];
        if (!((ch >= 'a' && ch <= 'z') ||
              (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') ||
              ch == '-')) {
            return false;
        }
    }
    return true;
}

static const char *config_hostname_or_default(const char *hostname) {
    if (!config_hostname_is_valid(hostname)) {
        return PICO_DEFAULT_HOSTNAME;
    }
    return hostname;
}

static void config_apply_defaults(pico_config_t *config) {
    if (config == NULL) {
        return;
    }

    memset(config, 0, sizeof(*config));
    config->clock_colour = 0xFFu;
    config->wifi_ssid[0] = '\0';
    config->wifi_password[0] = '\0';
    config->ntp_server[0] = '\0';
    config->date_display_mode = PICO_DATE_DISPLAY_OFF;
    config->mac_randomize = true;
    config->hostname[0] = '\0';
    copy_string(config->ntp_server, sizeof(config->ntp_server), "2001:4860:4860::8888,216.239.35.0");
    config_apply_default_hostname(config);
}

static void config_load_persisted(const persisted_config_t *persisted, pico_config_t *config) {
    if (persisted == NULL || config == NULL) {
        return;
    }

    config->timezone_set = persisted->timezone_set != 0;
    config->timezone_offset_seconds =
        persisted->timezone_offset_seconds >= -(23L * 3600L + 59L * 60L) &&
        persisted->timezone_offset_seconds <= (23L * 3600L + 59L * 60L)
            ? persisted->timezone_offset_seconds : 0;
    if (config->timezone_offset_seconds == 0) {
        config->timezone_set = persisted->timezone_set != 0 && persisted->timezone_offset_seconds == 0;
    }
    config->clock_colour_set = persisted->clock_colour_set != 0;
    config->clock_colour = persisted->clock_colour;
    config->wifi_configured = persisted->wifi_configured != 0;
    copy_string(config->wifi_ssid, sizeof(config->wifi_ssid), persisted->wifi_ssid);
    copy_string(config->wifi_password, sizeof(config->wifi_password), persisted->wifi_password);
    if (config->wifi_configured && config->wifi_ssid[0] == '\0') {
        config->wifi_configured = false;
    }
    config->ntp_server_set = persisted->ntp_server_set != 0 && persisted->ntp_server[0] != '\0';
    copy_string(config->ntp_server, sizeof(config->ntp_server), persisted->ntp_server);
    if (persisted->date_display_mode <= PICO_DATE_DISPLAY_AUTO) {
        config->date_display_mode = (pico_date_display_mode_t)persisted->date_display_mode;
    } else {
        config->date_display_mode = PICO_DATE_DISPLAY_OFF;
    }
    copy_string(config->hostname, sizeof(config->hostname), config_hostname_or_default(persisted->hostname));
    config->mac_randomize = persisted->mac_randomize != 0;
}

static void config_store_persisted(const pico_config_t *config, persisted_config_t *persisted) {
    if (persisted == NULL || config == NULL) {
        return;
    }

    memset(persisted, 0, sizeof(*persisted));
    persisted->magic = CONFIG_MAGIC;
    persisted->version = CONFIG_VERSION;
    persisted->timezone_offset_seconds = config->timezone_set ? config->timezone_offset_seconds : 0;
    persisted->timezone_set = config->timezone_set ? 1u : 0u;
    persisted->clock_colour = config->clock_colour_set ? config->clock_colour : 0xFFu;
    persisted->clock_colour_set = config->clock_colour_set ? 1u : 0u;
    persisted->wifi_configured = config->wifi_configured ? 1u : 0u;
    copy_string(persisted->wifi_ssid, sizeof(persisted->wifi_ssid), config->wifi_ssid);
    copy_string(persisted->wifi_password, sizeof(persisted->wifi_password), config->wifi_password);
    persisted->ntp_server_set = config->ntp_server_set ? 1u : 0u;
    copy_string(persisted->ntp_server, sizeof(persisted->ntp_server), config->ntp_server);
    persisted->date_display_mode = (uint8_t)config->date_display_mode;
    persisted->mac_randomize = config->mac_randomize ? 1u : 0u;
    copy_string(persisted->hostname, sizeof(persisted->hostname), config_hostname_or_default(config->hostname));
}

static bool parse_timezone_offset(const char *text, int32_t *offset_seconds) {
    if (text == NULL || *text == '\0' || offset_seconds == NULL) {
        return false;
    }

    if (strcmp(text, "utc") == 0 || strcmp(text, "z") == 0) {
        *offset_seconds = 0;
        return true;
    }

    const char *hours_start = text;
    if (*hours_start == '+' || *hours_start == '-') {
        ++hours_start;
    }
    if (*hours_start < '0' || *hours_start > '9') {
        return false;
    }

    char *end = NULL;
    long hours = strtol(text, &end, 10);
    if (end == text) {
        return false;
    }

    if (*end == '\0') {
        if (hours < -23 || hours > 23) {
            return false;
        }
        *offset_seconds = (int32_t)(hours * 3600L);
        return true;
    }

    if (*end == ':' && end[1] >= '0' && end[1] <= '9' && hours >= -23 && hours <= 23) {
        char *minute_end = NULL;
        long minutes = strtol(end + 1, &minute_end, 10);
        if (minute_end == (end + 1) || *minute_end != '\0' || minutes < 0 || minutes > 59) {
            return false;
        }
        long offset = (labs(hours) * 60L + minutes) * 60L;
        *offset_seconds = (int32_t)((text[0] == '-' ? -1L : 1L) * offset);
        return true;
    }

    return false;
}

static bool parse_colour(const char *text, uint8_t *value) {
    char *end = NULL;
    long parsed = strtol(text, &end, 10);
    if (end == text || *end != '\0' || parsed < 0 || parsed > 255) {
        return false;
    }

    *value = (uint8_t)parsed;
    return true;
}

static bool parse_date_display_mode(const char *text, pico_date_display_mode_t *value) {
    if (text == NULL || value == NULL) {
        return false;
    }

    if (strcmp(text, "on") == 0) {
        *value = PICO_DATE_DISPLAY_ON;
        return true;
    }
    if (strcmp(text, "auto") == 0) {
        *value = PICO_DATE_DISPLAY_AUTO;
        return true;
    }
    if (strcmp(text, "off") == 0) {
        *value = PICO_DATE_DISPLAY_OFF;
        return true;
    }
    return false;
}

static bool config_prepare_filesystem(void) {
    if (g_lfs_ready) {
        return true;
    }

    memset(&g_lfs, 0, sizeof(g_lfs));
    memset(&g_lfs_config, 0, sizeof(g_lfs_config));
    g_lfs_context.flash_offset = CONFIG_LFS_FLASH_OFFSET;
    g_lfs_context.block_size = CONFIG_LFS_BLOCK_SIZE;
    g_lfs_context.block_count = CONFIG_LFS_BLOCK_COUNT;

    g_lfs_config.context = &g_lfs_context;
    g_lfs_config.read = flash_read;
    g_lfs_config.prog = flash_prog;
    g_lfs_config.erase = flash_erase;
    g_lfs_config.sync = flash_sync;
    g_lfs_config.read_size = CONFIG_LFS_READ_SIZE;
    g_lfs_config.prog_size = CONFIG_LFS_PROG_SIZE;
    g_lfs_config.block_size = CONFIG_LFS_BLOCK_SIZE;
    g_lfs_config.block_count = CONFIG_LFS_BLOCK_COUNT;
    g_lfs_config.cache_size = CONFIG_LFS_CACHE_SIZE;
    g_lfs_config.lookahead_size = CONFIG_LFS_LOOKAHEAD;
    g_lfs_config.name_max = 32;
    g_lfs_config.file_max = 256;
    g_lfs_config.attr_max = 0;
    g_lfs_config.metadata_max = 0;
    g_lfs_config.inline_max = 16;

    int err = lfs_mount(&g_lfs, &g_lfs_config);
    if (err == LFS_ERR_CORRUPT) {
        lfs_format(&g_lfs, &g_lfs_config);
        err = lfs_mount(&g_lfs, &g_lfs_config);
    }
    if (err == LFS_ERR_NOENT) {
        lfs_format(&g_lfs, &g_lfs_config);
        err = lfs_mount(&g_lfs, &g_lfs_config);
    }
    if (err != LFS_ERR_OK) {
        return false;
    }

    g_lfs_ready = true;
    return true;
}

void config_init(pico_config_t *config) {
    config_apply_defaults(config);
}

bool config_load(pico_config_t *config) {
    if (config == NULL) {
        return false;
    }

    config_init(config);
    if (!config_prepare_filesystem()) {
        return false;
    }

    lfs_file_t file;
    int err = lfs_file_open(&g_lfs, &file, CONFIG_FILE_NAME, LFS_O_RDONLY);
    if (err != LFS_ERR_OK) {
        return true;
    }

    persisted_config_t persisted;
    memset(&persisted, 0, sizeof(persisted));
    lfs_ssize_t size = lfs_file_read(&g_lfs, &file, &persisted, sizeof(persisted));
    lfs_file_close(&g_lfs, &file);

    if (size == (lfs_ssize_t)sizeof(persisted) &&
        persisted.magic == CONFIG_MAGIC && persisted.version == CONFIG_VERSION) {
        config_load_persisted(&persisted, config);
    }

    return true;
}

bool config_save(const pico_config_t *config) {
    if (config == NULL) {
        return false;
    }

    display_output_suspend_for_flash();
    if (!config_prepare_filesystem()) {
        display_output_resume_after_flash();
        return false;
    }

    lfs_file_t file;
    int err = lfs_file_open(&g_lfs, &file, CONFIG_FILE_NAME, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC);
    if (err != LFS_ERR_OK) {
        display_output_resume_after_flash();
        return false;
    }

    persisted_config_t persisted;
    config_store_persisted(config, &persisted);

    err = lfs_file_write(&g_lfs, &file, &persisted, sizeof(persisted));
    if (err != (lfs_ssize_t)sizeof(persisted)) {
        lfs_file_close(&g_lfs, &file);
        display_output_resume_after_flash();
        return false;
    }

    bool synced = lfs_file_sync(&g_lfs, &file) == LFS_ERR_OK;
    bool closed = lfs_file_close(&g_lfs, &file) == LFS_ERR_OK;
    display_output_resume_after_flash();
    return synced && closed;
}

void config_reset(pico_config_t *config) {
    config_apply_defaults(config);
}

static bool config_parse_command(const char *line, char *command, size_t command_size, char *value, size_t value_size) {
    if (line == NULL || command == NULL || value == NULL || command_size == 0u || value_size == 0u) {
        return false;
    }

    char work[160];
    char *cursor = NULL;
    char *token = NULL;

    strlcpy(work, line, sizeof(work));
    cursor = work;
    while (*cursor == ' ' || *cursor == '\t') {
        ++cursor;
    }
    token = cursor;
    while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t') {
        ++cursor;
    }
    if (*cursor != '\0') {
        *cursor++ = '\0';
    }
    while (*cursor == ' ' || *cursor == '\t') {
        ++cursor;
    }

    copy_string(command, command_size, token);
    copy_string(value, value_size, cursor);
    return true;
}

static bool config_handle_wifi_command(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (config == NULL || response == NULL || response_size == 0u) {
        return false;
    }

    char ssid[33];
    char password[64];
    char *ssid_ptr = NULL;
    char *password_ptr = NULL;

    memset(ssid, 0, sizeof(ssid));
    memset(password, 0, sizeof(password));

    char work[160];
    if (value == NULL) {
        snprintf(response, response_size, "wifi unset");
        config->wifi_configured = false;
        memset(config->wifi_ssid, 0, sizeof(config->wifi_ssid));
        memset(config->wifi_password, 0, sizeof(config->wifi_password));
        return true;
    }
    strlcpy(work, value, sizeof(work));
    ssid_ptr = strtok(work, " ");
    if (ssid_ptr == NULL || *ssid_ptr == '\0') {
        snprintf(response, response_size, "wifi unset");
        config->wifi_configured = false;
        memset(config->wifi_ssid, 0, sizeof(config->wifi_ssid));
        memset(config->wifi_password, 0, sizeof(config->wifi_password));
        return true;
    }

    password_ptr = strtok(NULL, " ");
    copy_string(ssid, sizeof(ssid), ssid_ptr);
    if (password_ptr != NULL) {
        copy_string(password, sizeof(password), password_ptr);
    }

    config->wifi_configured = true;
    copy_string(config->wifi_ssid, sizeof(config->wifi_ssid), ssid);
    copy_string(config->wifi_password, sizeof(config->wifi_password), password);
    snprintf(response, response_size, "wifi configured for %s", ssid);
    return true;
}

static bool config_apply_timezone(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (value == NULL || value[0] == '\0') {
        snprintf(response, response_size, "timezone unset");
        config->timezone_set = false;
        return true;
    }
    int32_t offset_seconds = 0;
    if (!parse_timezone_offset(value, &offset_seconds)) {
        snprintf(response, response_size, "invalid timezone");
        return false;
    }
    config->timezone_set = true;
    config->timezone_offset_seconds = offset_seconds;
    snprintf(response, response_size, "timezone set to %ld seconds", (long)offset_seconds);
    return true;
}

static bool config_apply_colour(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (value == NULL || value[0] == '\0') {
        snprintf(response, response_size, "color unset");
        config->clock_colour_set = false;
        return true;
    }
    uint8_t colour = 0;
    if (!parse_colour(value, &colour)) {
        snprintf(response, response_size, "invalid color");
        return false;
    }
    config->clock_colour_set = true;
    config->clock_colour = colour;
    snprintf(response, response_size, "color set to %u", (unsigned)colour);
    return true;
}

static bool config_apply_date_mode(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (value == NULL || value[0] == '\0') {
        config->date_display_mode = PICO_DATE_DISPLAY_OFF;
        snprintf(response, response_size, "date display set to off");
        return true;
    }

    pico_date_display_mode_t date_display_mode = PICO_DATE_DISPLAY_OFF;
    if (!parse_date_display_mode(value, &date_display_mode)) {
        snprintf(response, response_size, "invalid date mode");
        return false;
    }

    config->date_display_mode = date_display_mode;
    const char *date_mode_name = "off";
    if (date_display_mode == PICO_DATE_DISPLAY_ON) {
        date_mode_name = "on";
    } else if (date_display_mode == PICO_DATE_DISPLAY_AUTO) {
        date_mode_name = "auto";
    }
    snprintf(response, response_size, "date display set to %s", date_mode_name);
    return true;
}

static bool config_apply_mac_randomize(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (value != NULL && strcmp(value, "off") == 0) {
        config->mac_randomize = false;
    } else if (value == NULL || value[0] == '\0' || strcmp(value, "on") == 0) {
        config->mac_randomize = true;
    } else {
        snprintf(response, response_size, "invalid mac randomization mode");
        return false;
    }
    snprintf(response, response_size, "mac randomization set to %s", config->mac_randomize ? "on" : "off");
    return true;
}

static bool config_apply_ntp_server(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (value == NULL || value[0] == '\0') {
        snprintf(response, response_size, "ntp unset");
        config->ntp_server_set = false;
        return true;
    }
    config->ntp_server_set = true;
    copy_string(config->ntp_server, sizeof(config->ntp_server), value);
    snprintf(response, response_size, "ntp server set to %s", config->ntp_server);
    return true;
}

static bool config_apply_hostname(pico_config_t *config, const char *value, char *response, size_t response_size) {
    if (config == NULL || response == NULL || response_size == 0u) {
        return false;
    }

    char work[160];
    char *token = NULL;
    memset(work, 0, sizeof(work));
    if (value != NULL) {
        strlcpy(work, value, sizeof(work));
    }

    token = strtok(work, " ");
    if (token == NULL || *token == '\0') {
        copy_string(config->hostname, sizeof(config->hostname), PICO_DEFAULT_HOSTNAME);
        snprintf(response, response_size, "hostname set to %s", config->hostname);
        return true;
    }

    size_t hostname_length = strlen(token);
    if (hostname_length == 0u || hostname_length > 32u) {
        snprintf(response, response_size, "invalid hostname");
        return false;
    }
    for (size_t index = 0; index < hostname_length; ++index) {
        unsigned char ch = (unsigned char)token[index];
        if (!((ch >= 'a' && ch <= 'z') ||
              (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') ||
              ch == '-')) {
            snprintf(response, response_size, "invalid hostname");
            return false;
        }
    }
    if (token[0] == '-' || token[hostname_length - 1u] == '-') {
        snprintf(response, response_size, "invalid hostname");
        return false;
    }

    copy_string(config->hostname, sizeof(config->hostname), token);
    snprintf(response, response_size, "hostname set to %s", config->hostname);
    return true;
}

static void config_print_status(const pico_config_t *config, char *response, size_t response_size) {
    if (config == NULL || response == NULL || response_size == 0u) {
        return;
    }
    snprintf(response, response_size,
             "wifi=%s hostname=%s timezone=%ld color=%u date=%u ntp=%s macrandom=%s",
             config->wifi_configured ? "configured" : "scan",
             config_hostname_or_default(config->hostname),
             (long)config->timezone_offset_seconds,
             (unsigned)(config->clock_colour_set ? config->clock_colour : 0xFFu),
             (unsigned)config->date_display_mode,
             config->ntp_server_set ? config->ntp_server : "default",
             config->mac_randomize ? "on" : "off");
}

bool config_handle_command(pico_config_t *config, const char *line, char *response, size_t response_size) {
    if (config == NULL || line == NULL || response == NULL || response_size == 0) {
        return false;
    }

    char command[32];
    char value[128];
    memset(command, 0, sizeof(command));
    memset(value, 0, sizeof(value));

    if (!config_parse_command(line, command, sizeof(command), value, sizeof(value))) {
        snprintf(response, response_size, "unknown command");
        return false;
    }

    char command_lower[32];
    lowercase_copy(command_lower, sizeof(command_lower), command);
    if (strcmp(command_lower, "timezone") == 0 || strcmp(command_lower, "tz") == 0) {
        return config_apply_timezone(config, value, response, response_size);
    }

    if (strcmp(command_lower, "color") == 0 || strcmp(command_lower, "colour") == 0) {
        return config_apply_colour(config, value, response, response_size);
    }

    if (strcmp(command_lower, "wifi") == 0) {
        return config_handle_wifi_command(config, value, response, response_size);
    }

    if (strcmp(command_lower, "date") == 0) {
        return config_apply_date_mode(config, value, response, response_size);
    }

    if (strcmp(command_lower, "ntp") == 0) {
        return config_apply_ntp_server(config, value, response, response_size);
    }

    if (strcmp(command_lower, "hostname") == 0) {
        return config_apply_hostname(config, value, response, response_size);
    }

    if (strcmp(command_lower, "macrandom") == 0) {
        return config_apply_mac_randomize(config, value, response, response_size);
    }

    if (strcmp(command_lower, "status") == 0) {
        config_print_status(config, response, response_size);
        return true;
    }

    if (strcmp(command_lower, "help") == 0) {
        snprintf(response, response_size,
                 "commands: wifi, timezone, color, date, ntp, hostname, macrandom, status, reset");
        return true;
    }

    if (strcmp(command_lower, "reset") == 0) {
        config_reset(config);
        snprintf(response, response_size, "config reset to defaults");
        return true;
    }

    snprintf(response, response_size, "unknown command");
    return false;
}
