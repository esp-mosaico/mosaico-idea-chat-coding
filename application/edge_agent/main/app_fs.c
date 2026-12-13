/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ramfs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_check.h"
#include "nvs.h"
#include "sdkconfig.h"

#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
#include "esp_littlefs.h"
#include "mosaico_nand_storage.h"
#else
#include "esp_vfs_fat.h"
#include "esp_board_manager_includes.h"
#include "wear_levelling.h"
#endif

#define APP_FS_SYSTEM_PARTITION_LABEL   "system"
#define APP_FS_STORAGE_PARTITION_LABEL  "storage"
#define APP_FS_SDCARD_DEVICE_NAME       "fs_sdcard"
#define APP_FS_NVS_NAMESPACE            "app_fs"
#define APP_FS_NVS_FORMAT_KEY           "format_req"

#define APP_FS_RAMFS_MAX_FILES          (8)
#define APP_FS_RAMFS_MAX_BYTES          (512 * 1024)

static const char *TAG = "app_fs";

static const char *const s_system_base_path = "/system";
static const char *const s_ramfs_base_path = "/ramfs";
static const char *const s_recovery_dir_name = ".recovery";

#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
#define APP_FS_NAND_MOUNT_PATH         "/nand"
#define APP_FS_NAND_LEGACY_RESET_PATH  APP_FS_NAND_MOUNT_PATH "/.claw-reset"
#define APP_FS_NAND_TRASH_PATH         APP_FS_NAND_MOUNT_PATH "/.claw-trash"
#define APP_FS_NAND_RESET_TEMPLATE     APP_FS_NAND_TRASH_PATH "/reset-XXXXXX"

static const char s_storage_base_path[] = APP_FS_NAND_MOUNT_PATH "/claw";
#else
static const char *const s_flash_storage_base_path = "/fatfs";
static wl_handle_t s_wl_handle = WL_INVALID_HANDLE;

// Resolved once at boot from the board's SD card or flash storage.
static char s_storage_base_path[32] = "/fatfs";
#endif

// Dot-prefixed by convention so storage list_dir hides the seed tree from the LLM.
static esp_err_t build_recovery_path(char *path, size_t path_size)
{
    int len = snprintf(path, path_size, "%s/%s", s_system_base_path, s_recovery_dir_name);
    ESP_RETURN_ON_FALSE(len > 0 && len < (int)path_size, ESP_ERR_INVALID_SIZE, TAG, "Recovery path too long");
    return ESP_OK;
}

#ifndef CONFIG_ESP_BOARD_ESP_MOSAICO
static void log_fatfs_info(const char *base_path)
{
    uint64_t total = 0;
    uint64_t free_bytes = 0;
    esp_err_t err = esp_vfs_fat_info(base_path, &total, &free_bytes);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to query FATFS info for %s: %s", base_path, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "FATFS at %s total=%u used=%u",
                 base_path,
                 (unsigned int)total,
                 (unsigned int)(total - free_bytes));
    }
}
#endif

static esp_err_t copy_file(const char *src_path, const char *dst_path)
{
    esp_err_t ret = ESP_OK;
    char buf[512];
    size_t n;
    FILE *dst = NULL;
    FILE *src = fopen(src_path, "rb");
    ESP_RETURN_ON_FALSE(src, ESP_FAIL, TAG, "open src failed: %s (%s)", src_path, strerror(errno));

    dst = fopen(dst_path, "wb");
    ESP_GOTO_ON_FALSE(dst, ESP_FAIL, cleanup, TAG, "open dst failed: %s (%s)", dst_path, strerror(errno));

    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
        ESP_GOTO_ON_FALSE(fwrite(buf, 1, n, dst) == n, ESP_FAIL, cleanup, TAG,
                          "write failed: %s (%s)", dst_path, strerror(errno));
    }

cleanup:
    if (dst) {
        fclose(dst);
    }
    fclose(src);
    return ret;
}

// Restore files from src_dir (e.g. /system/.recovery) into DATA, copying only
// entries that are missing in dst_dir. Existing files
// are left untouched regardless of whether their content is intact - this both
// re-seeds a freshly formatted partition and patches up partial data loss.
// Missing source dir is not an error; there is simply nothing to recover.
static esp_err_t recover_missing_files(const char *src_dir, const char *dst_dir)
{
    DIR *dir = opendir(src_dir);
    if (!dir) {
        ESP_LOGW(TAG, "recovery source unavailable: %s (%s)", src_dir, strerror(errno));
        return ESP_OK;
    }

    esp_err_t result = ESP_OK;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char src_path[256];
        char dst_path[256];
        if (snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, entry->d_name) >= (int)sizeof(src_path) ||
                snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_dir, entry->d_name) >= (int)sizeof(dst_path)) {
            ESP_LOGW(TAG, "path too long, skipping %s/%s", src_dir, entry->d_name);
            result = ESP_ERR_INVALID_SIZE;
            continue;
        }

        struct stat st;
        if (stat(src_path, &st) != 0) {
            ESP_LOGW(TAG, "stat failed: %s (%s)", src_path, strerror(errno));
            result = ESP_FAIL;
            continue;
        }

        struct stat dst_st;
        bool dst_exists = (stat(dst_path, &dst_st) == 0);

        if (S_ISDIR(st.st_mode)) {
            if (!dst_exists && mkdir(dst_path, 0777) != 0 && errno != EEXIST) {
                ESP_LOGE(TAG, "mkdir failed: %s (%s)", dst_path, strerror(errno));
                result = ESP_FAIL;
                continue;
            }
            // Recurse so files missing inside an existing directory are restored too.
            esp_err_t sub_err = recover_missing_files(src_path, dst_path);
            if (sub_err != ESP_OK) {
                result = sub_err;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (dst_exists) {
                continue;  // keep whatever is already there, even if corrupt
            }
            esp_err_t copy_err = copy_file(src_path, dst_path);
            if (copy_err != ESP_OK) {
                result = copy_err;
            } else {
                ESP_LOGW(TAG, "recovered %s -> %s", src_path, dst_path);
            }
        }
    }

    closedir(dir);
    return result;
}

esp_err_t app_fs_request_storage_format(void *ctx)
{
    (void)ctx;
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open(APP_FS_NVS_NAMESPACE, NVS_READWRITE, &nvs), TAG, "Failed to open format request");
    esp_err_t err = nvs_set_u8(nvs, APP_FS_NVS_FORMAT_KEY, 1);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    ESP_RETURN_ON_ERROR(err, TAG, "Failed to persist format request");
    ESP_LOGW(TAG, "DATA storage will be formatted on next boot");
    return ESP_OK;
}

static esp_err_t clear_storage_format_request(nvs_handle_t nvs)
{
    ESP_RETURN_ON_ERROR(nvs_erase_key(nvs, APP_FS_NVS_FORMAT_KEY), TAG, "Failed to erase format request");
    return nvs_commit(nvs);
}

#ifndef CONFIG_ESP_BOARD_ESP_MOSAICO
// Consume a pending format request. The request is erased before formatting so
// one request destroys DATA at most once; if it cannot be erased, nothing is formatted.
static bool take_storage_format_request(void)
{
    nvs_handle_t nvs;
    uint8_t requested = 0;
    if (nvs_open(APP_FS_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_u8(nvs, APP_FS_NVS_FORMAT_KEY, &requested);
    if (err == ESP_OK) {
        err = clear_storage_format_request(nvs);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to consume format request, skipping format: %s", esp_err_to_name(err));
        }
    }
    nvs_close(nvs);
    return err == ESP_OK && requested;
}
#endif

#if !defined(CONFIG_ESP_BOARD_ESP_MOSAICO) && defined(CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT)
// Return the SD card device that the board manager mounted, or NULL when there
// is no usable SD card. The mount point is taken from the device handle
// (board_devices.yaml decides where the card lives) rather than assumed.
// Hot-plug is out of scope, so the handle is sampled once at boot.
static dev_fs_fat_handle_t *storage_sdcard_handle(void)
{
    dev_fs_fat_handle_t *handle = NULL;
    esp_err_t err = esp_board_device_get_handle(APP_FS_SDCARD_DEVICE_NAME, (void **)&handle);
    if (err != ESP_OK || handle == NULL) {
        ESP_LOGI(TAG, "No SD card device, using flash fatfs");
        return NULL;
    }

    if (!handle->mount_point || !handle->mount_point[0] || handle->card == NULL) {
        ESP_LOGW(TAG, "SD card device present but not mounted, using flash fatfs");
        return NULL;
    }

    return handle;
}
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */

static esp_err_t app_fs_init_system(void)
{
#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
    const esp_vfs_littlefs_conf_t mount_config = {
        .base_path = s_system_base_path,
        .partition_label = APP_FS_SYSTEM_PARTITION_LABEL,
        .read_only = true,
    };
    return esp_vfs_littlefs_register(&mount_config);
#else
    esp_vfs_fat_mount_config_t mount_config = {
        .max_files = 8,
        .allocation_unit_size = 4096,
        .disk_status_check_enable = false,
    };

    esp_err_t err = esp_vfs_fat_spiflash_mount_ro(s_system_base_path,
                                                  APP_FS_SYSTEM_PARTITION_LABEL,
                                                  &mount_config);
    ESP_RETURN_ON_ERROR(err, TAG, "Failed to mount system FATFS: %s", esp_err_to_name(err));

    log_fatfs_info(s_system_base_path);
    return ESP_OK;
#endif
}

#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
// Walk the private LittleFS tree using one open directory and a growable path.
static int remove_reset_tree(const char *root)
{
    const size_t root_len = strlen(root);
    size_t capacity = root_len + 1;
    char *path = strdup(root);
    if (!path) {
        return ENOMEM;
    }
    int error = 0;
    while (error == 0) {
        DIR *dir = opendir(path);
        if (!dir) {
            error = errno;
            if (error == ENOTDIR) {
                error = unlink(path) == 0 ? 0 : errno;
            } else if (error == ENOENT) {
                error = 0;
            }
        } else {
            struct dirent *entry;
            do {
                errno = 0;
                entry = readdir(dir);
            } while (entry && (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0));
            bool descend = entry != NULL;
            if (descend) {
                size_t parent_len = strlen(path);
                size_t name_len = strlen(entry->d_name);
                size_t needed = parent_len + name_len + 2;
                if (needed > capacity) {
                    char *grown = realloc(path, needed);
                    if (grown) {
                        path = grown;
                        capacity = needed;
                    } else {
                        error = ENOMEM;
                    }
                }
                if (error == 0) {
                    path[parent_len] = '/';
                    memcpy(path + parent_len + 1, entry->d_name, name_len + 1);
                }
            } else {
                error = errno;
            }
            if (closedir(dir) != 0 && error == 0) {
                error = errno;
            }
            if (descend) {
                continue;
            }
            if (error == 0 && rmdir(path) != 0) {
                error = errno;
            }
        }
        if (strlen(path) == root_len) {
            break;
        }
        *strrchr(path, '/') = '\0';
    }
    free(path);
    return error;
}

static void cleanup_reset_tree(const char *path)
{
    int error = remove_reset_tree(path);
    if (error != 0) {
        ESP_LOGW(TAG, "DATA reset cleanup of %s will retry at boot: %s", path, strerror(error));
    }
}

static esp_err_t move_nand_data_aside(char *reset_dir)
{
    struct stat st;
    if (stat(s_storage_base_path, &st) != 0) {
        ESP_RETURN_ON_FALSE(errno == ENOENT, ESP_FAIL, TAG, "Failed to check DATA: %s", strerror(errno));
        reset_dir[0] = '\0';
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(mkdir(APP_FS_NAND_TRASH_PATH, 0700) == 0 || errno == EEXIST,
                        ESP_FAIL, TAG, "Failed to create DATA reset directory: %s", strerror(errno));
    ESP_RETURN_ON_FALSE(mkdtemp(reset_dir), ESP_FAIL, TAG, "Failed to reserve DATA reset directory: %s", strerror(errno));
    const char suffix[] = "/data";
    char reset_data[sizeof(APP_FS_NAND_RESET_TEMPLATE) + sizeof(suffix) - 1];
    snprintf(reset_data, sizeof(reset_data), "%s%s", reset_dir, suffix);
    ESP_RETURN_ON_FALSE(rename(s_storage_base_path, reset_data) == 0,
                        ESP_FAIL, TAG, "Failed to move DATA for reset: %s", strerror(errno));
    return ESP_OK;
}

static esp_err_t apply_nand_reset(void)
{
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open(APP_FS_NVS_NAMESPACE, NVS_READWRITE, &nvs), TAG, "Failed to open format request");
    uint8_t requested = 0;
    esp_err_t err = nvs_get_u8(nvs, APP_FS_NVS_FORMAT_KEY, &requested);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    char reset_dir[] = APP_FS_NAND_RESET_TEMPLATE;
    if (err == ESP_OK && requested) {
        err = move_nand_data_aside(reset_dir);
        if (err == ESP_OK) {
            // A reboot before this commit sees DATA absent and completes the same reset.
            err = clear_storage_format_request(nvs);
        }
    }
    nvs_close(nvs);
    if (err == ESP_OK && requested && reset_dir[0] != '\0') {
        cleanup_reset_tree(reset_dir);
    }
    return err;
}

static esp_err_t app_fs_mount_storage(void)
{
    mosaico_nand_storage_config_t config = MOSAICO_NAND_STORAGE_DEFAULT_CONFIG();
    config.base_path = APP_FS_NAND_MOUNT_PATH;
    ESP_RETURN_ON_ERROR(mosaico_nand_storage_mount(&config), TAG, "Failed to mount NAND LittleFS");

    // The volume is shared with Vibe Mode. Only Claw's private trees are removed.
    cleanup_reset_tree(APP_FS_NAND_LEGACY_RESET_PATH);
    cleanup_reset_tree(APP_FS_NAND_TRASH_PATH);
    ESP_RETURN_ON_ERROR(apply_nand_reset(), TAG, "Failed to apply DATA reset");

    if (mkdir(s_storage_base_path, 0777) != 0) {
        struct stat st;
        ESP_RETURN_ON_FALSE(errno == EEXIST && stat(s_storage_base_path, &st) == 0 && S_ISDIR(st.st_mode),
                            ESP_FAIL, TAG, "Failed to open DATA directory %s", s_storage_base_path);
    }
    ESP_LOGI(TAG, "Using external NAND LittleFS for DATA at %s", s_storage_base_path);
    return ESP_OK;
}
#else
static esp_err_t app_fs_mount_storage(void)
{
    // Apply a requested format before any service opens DATA; recovery below re-seeds it.
    bool format_requested = take_storage_format_request();

#if defined(CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT)
    // 1. Prefer an SD card that the board manager already mounted. The active
    //    storage path becomes the card's own mount point (from the handle), so
    //    the rest of the app follows it via app_fs_storage_base_path(). The
    //    flash fatfs partition is left unmounted in this case. Only available
    //    when the board manager was built with fs_fat (SD card) support.
    dev_fs_fat_handle_t *sdcard = storage_sdcard_handle();
    if (sdcard) {
        strlcpy(s_storage_base_path, sdcard->mount_point, sizeof(s_storage_base_path));
        ESP_LOGI(TAG, "Using SD card at '%s' as fatfs storage", s_storage_base_path);
        if (format_requested) {
            ESP_LOGW(TAG, "Formatting SD card storage as requested");
            esp_err_t fmt = esp_vfs_fat_sdcard_format(s_storage_base_path, sdcard->card);
            ESP_RETURN_ON_ERROR(fmt, TAG, "SD card format failed: %s", esp_err_to_name(fmt));
        }
        log_fatfs_info(s_storage_base_path);
        return ESP_OK;
    }
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */

    // 2. No usable SD card: mount the flash partition without destroying
    //    existing data on a corrupt or incompatible filesystem.
    esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 4096,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    strlcpy(s_storage_base_path, s_flash_storage_base_path, sizeof(s_storage_base_path));
    if (format_requested) {
        // An explicit format request may also replace a filesystem that no longer mounts.
        esp_vfs_fat_mount_config_t format_config = mount_config;
        format_config.format_if_mount_failed = true;
        ESP_LOGW(TAG, "Formatting flash storage as requested");
        esp_err_t fmt = esp_vfs_fat_spiflash_format_cfg_rw_wl(s_flash_storage_base_path,
                                                              APP_FS_STORAGE_PARTITION_LABEL,
                                                              &format_config);
        ESP_RETURN_ON_ERROR(fmt, TAG, "Flash storage format failed: %s", esp_err_to_name(fmt));
    }
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(s_flash_storage_base_path,
                                                     APP_FS_STORAGE_PARTITION_LABEL,
                                                     &mount_config,
                                                     &s_wl_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Flash fatfs mount failed: %s; DATA preserved, explicit recovery required",
                 esp_err_to_name(err));
        return err;
    }

    log_fatfs_info(s_storage_base_path);
    return ESP_OK;
}
#endif

static esp_err_t app_fs_init_storage(void)
{
    char recovery_path[64];
    ESP_RETURN_ON_ERROR(build_recovery_path(recovery_path, sizeof(recovery_path)), TAG, "Failed to build recovery path");
    ESP_RETURN_ON_ERROR(app_fs_mount_storage(), TAG, "Failed to prepare DATA");

    esp_err_t rec = recover_missing_files(recovery_path, s_storage_base_path);
    if (rec != ESP_OK) {
        ESP_LOGW(TAG, "Recovery into DATA incomplete: %s", esp_err_to_name(rec));
    }
    return ESP_OK;
}

const char *app_fs_storage_base_path(void)
{
    return s_storage_base_path;
}

const char *app_fs_system_base_path(void)
{
    return s_system_base_path;
}

const char *app_fs_ramfs_base_path(void)
{
#ifdef CONFIG_SPIRAM
    return s_ramfs_base_path;
#else
    return NULL;
#endif
}

esp_err_t app_fs_get_storage_space(void *ctx,
                                   uint64_t *total_bytes,
                                   uint64_t *free_bytes)
{
    (void)ctx;
    ESP_RETURN_ON_FALSE(total_bytes && free_bytes, ESP_ERR_INVALID_ARG, TAG,
                        "space output is NULL");
#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
    uint64_t total;
    uint64_t used;
    ESP_RETURN_ON_ERROR(mosaico_nand_storage_info(&total, &used, NULL, NULL), TAG, "Failed to query NAND capacity");
    *total_bytes = total;
    *free_bytes = total - used;
    return ESP_OK;
#else
    return esp_vfs_fat_info(s_storage_base_path, total_bytes, free_bytes);
#endif
}

static esp_err_t app_fs_init_ramfs(void)
{
    ramfs_config_t config = {
        .base_path = s_ramfs_base_path,
        .max_files = APP_FS_RAMFS_MAX_FILES,
        .max_bytes = APP_FS_RAMFS_MAX_BYTES,
        .caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
    };
    ESP_RETURN_ON_ERROR(ramfs_register(&config), TAG,
                        "Failed to mount RAMFS at %s", s_ramfs_base_path);

    ESP_LOGI(TAG, "RAMFS mounted at %s max_files=%u max_bytes=%u",
             s_ramfs_base_path,
             (unsigned int)APP_FS_RAMFS_MAX_FILES,
             (unsigned int)APP_FS_RAMFS_MAX_BYTES);

    return ESP_OK;
}

esp_err_t app_fs_init(void)
{
    ESP_RETURN_ON_ERROR(app_fs_init_system(), TAG, "Failed to mount SYSTEM");
    ESP_RETURN_ON_ERROR(app_fs_init_storage(), TAG, "Failed to initialize DATA");
#ifdef CONFIG_SPIRAM
    ESP_RETURN_ON_ERROR(app_fs_init_ramfs(), TAG, "Failed to mount RAMFS");
#endif
    return ESP_OK;
}
