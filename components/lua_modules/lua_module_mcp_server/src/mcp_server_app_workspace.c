/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
// Session-owned project directories; installed packages are never upload targets.
#include "mcp_server_apps.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "claw_paths.h"
#ifdef ESP_PLATFORM
#define package_stat stat
#else
#define package_stat lstat
#endif
#define MCP_APP_PROJECTS_MAX 4
static const char *field(const cJSON *args, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, key));
}

char *claw_mcp_app_directory(const mcp_session_t *session, const char *id)
{
    char *path = NULL;
    if (session && app_registry_id_is_valid(id)) {
        if (asprintf(&path, "%s/mcp/%s/apps/%s", claw_paths_get(CLAW_PATH_DATA), session->token, id) < 0) {
            path = NULL;
        }
    }
    return path;
}

static bool make_directories(const char *path)
{
    char *copy = strdup(path);
    if (!copy) {
        return false;
    }
    bool ok = true;
    for (char *p = copy + 1; ok; ++p) {
        if (*p && *p != '/') {
            continue;
        }
        char saved = *p; *p = 0;
        struct stat st;
        ok = !package_stat(copy, &st) ? S_ISDIR(st.st_mode) : (!mkdir(copy, 0700) || errno == EEXIST);
        *p = saved;
        if (!saved) {
            break;
        }
    }
    free(copy); return ok;
}

static bool canonical_child(const char *directory, const char *relative)
{
    // FAT is case insensitive: reject a different spelling of an existing segment.
    char *base = strdup(directory), *parts = strdup(relative);
    if (!base || !parts) {
        free(base);
        free(parts);
        return false;
    }
    bool ok = true;
    char *save = NULL;
    for (char *part = strtok_r(parts, "/", &save); ok && part; part = strtok_r(NULL, "/", &save)) {
        DIR *dir = opendir(base);
        struct dirent *item;
        if (dir) {
            while ((item = readdir(dir))) {
                if (!strcasecmp(item->d_name, part) && strcmp(item->d_name, part)) {
                    ok = false;
                    break;
                }
            }
            closedir(dir);
        }
        char *next = NULL;
        if (asprintf(&next, "%s/%s", base, part) < 0) {
            ok = false;
        }
        free(base); base = next;
    }
    free(base); free(parts); return ok;
}

static esp_err_t remove_tree(const char *path, unsigned depth)
{
    if (depth > APP_PACKAGE_MAX_DEPTH + 1) {
        return ESP_ERR_INVALID_SIZE;
    }
    struct stat root;
    if (package_stat(path, &root)) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (!S_ISDIR(root.st_mode)) {
        return ESP_ERR_INVALID_ARG;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    esp_err_t err = ESP_OK;
    struct dirent *item;
    while (err == ESP_OK && (item = readdir(dir))) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) {
            continue;
        }
        char *child = NULL;
        struct stat st;
        if (asprintf(&child, "%s/%s", path, item->d_name) < 0) {
            err = ESP_ERR_NO_MEM;
        } else if (package_stat(child, &st)) {
            err = ESP_FAIL;
        } else if (S_ISDIR(st.st_mode)) {
            err = remove_tree(child, depth + 1);
        } else if (unlink(child)) {
            err = ESP_FAIL;
        }
        free(child);
    }
    closedir(dir);
    if (err == ESP_OK && rmdir(path)) {
        err = ESP_FAIL;
    }
    return err;
}

static int base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

static unsigned char *decode(const char *content, bool base64, size_t *bytes)
{
    size_t length = strlen(content);
    *bytes = 0;
    if (!base64) {
        if (length > MCP_SERVER_CHUNK_BYTES) {
            return NULL;
        }
        *bytes = length;
        return (unsigned char *)strdup(content);
    }
    if (length % 4 || length / 4 * 3 > MCP_SERVER_CHUNK_BYTES + 2) {
        return NULL;
    }
    unsigned char *output = malloc(length / 4 * 3 + 1);
    if (!output) {
        return NULL;
    }
    for (size_t i = 0; i < length; i += 4) {
        int a = base64_value(content[i]), b = base64_value(content[i + 1]);
        int c = content[i + 2] == '=' ? 0 : base64_value(content[i + 2]);
        int d = content[i + 3] == '=' ? 0 : base64_value(content[i + 3]);
        bool pad2 = content[i + 2] == '=', pad1 = content[i + 3] == '=';
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad1) ||
                ((pad1 || pad2) && i + 4 != length) || (pad2 && (b & 15)) || (pad1 && !pad2 && (c & 3))) {
            free(output); return NULL;
        }
        output[(*bytes)++] = (a << 2) | (b >> 4);
        if (!pad2) {
            output[(*bytes)++] = (b << 4) | (c >> 2);
        }
        if (!pad1) {
            output[(*bytes)++] = (c << 6) | d;
        }
    }
    if (*bytes > MCP_SERVER_CHUNK_BYTES) {
        free(output);
        return NULL;
    }
    return output;
}

static cJSON *inventory(const char *directory)
{
    app_package_handle_t package = NULL;
    esp_err_t err = app_package_create(&(app_package_config_t) {
        .directory = directory, .include_staging = true
    }, &package);
    if (err != ESP_OK) {
        return claw_mcp_tool_error("invalid_project", "Finish uploads before reading the bounded project inventory");
    }
    cJSON *result = cJSON_CreateObject(), *files = result ? cJSON_AddArrayToObject(result, "files") : NULL;
    cJSON *manifest = files ? cJSON_AddObjectToObject(result, "manifest") : NULL;
    size_t count = app_package_file_count(package);
    app_package_fingerprint_t *data = count ? calloc(count, sizeof(*data)) : NULL;
    char revision[APP_PACKAGE_REVISION_SIZE];
    bool ok = manifest && (!count || data) && app_package_measure(package, revision, data) == ESP_OK &&
              cJSON_AddStringToObject(result, "revision", revision) &&
              cJSON_AddNumberToObject(result, "total_bytes", app_package_bytes(package));
    for (size_t i = 0; ok && i < count; ++i) {
        const char *name = app_package_file(package, i);
        cJSON *entry = cJSON_AddObjectToObject(manifest, name);
        ok = entry && cJSON_AddStringToObject(entry, "crc32", data[i].crc32) &&
             cJSON_AddNumberToObject(entry, "bytes", data[i].bytes) &&
             cJSON_AddItemToArray(files, cJSON_CreateString(name));
    }
    free(data);
    app_package_delete(package);
    if (!ok) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

static cJSON *upload(const char *directory, const cJSON *args)
{
    const char *relative = field(args, "path"), *content = field(args, "content"), *encoding = field(args, "encoding");
    if (!app_package_path_valid(relative) || !canonical_child(directory, relative)) {
        return claw_mcp_tool_error("invalid_path", "Use canonical package-relative ASCII paths without aliases or dot segments");
    }
    size_t bytes = 0;
    unsigned char *data = decode(content, encoding && !strcmp(encoding, "base64"), &bytes);
    if (!data) {
        return claw_mcp_tool_error("invalid_content", "Use UTF-8 or canonical base64; decoded chunks are at most 8192 bytes");
    }
    const cJSON *position = cJSON_GetObjectItemCaseSensitive(args, "offset");
    size_t offset = position ? (size_t)position->valuedouble : 0;
    bool final = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(args, "final"));
    char *path = NULL, *part = NULL, *parent = NULL, *backup = NULL;
    cJSON *result = NULL;
    if (offset + bytes > APP_PACKAGE_MAX_FILE_BYTES || asprintf(&path, "%s/%s", directory, relative) < 0 ||
            asprintf(&part, "%s.part", path) < 0 || asprintf(&backup, "%s.old", path) < 0) {
        goto failed;
    }
    // .part/.old are implementation-reserved suffixes, never package entries.
    size_t length = strlen(relative);
    if ((length >= 5 && !strcmp(relative + length - 5, ".part")) || (length >= 4 && !strcmp(relative + length - 4, ".old"))) {
        goto failed;
    }
    parent = strdup(path);
    if (!parent) {
        goto failed;
    }
    *strrchr(parent, '/') = 0;
    struct stat st;
    if (offset && (stat(part, &st) || (size_t)st.st_size != offset)) {
        result = claw_mcp_tool_error("upload_conflict", "Staging offset differs; do not append blindly"); goto done;
    }
    // Inventory includes all staging bytes and enforces total/file quotas.
    app_package_handle_t package = NULL;
    esp_err_t err = app_package_create(&(app_package_config_t) {
        .directory = directory, .include_staging = true
    }, &package);
    size_t old_bytes = !stat(part, &st) ? st.st_size : 0;
    bool creating = stat(part, &st) != 0;
    bool quota = err == ESP_OK && app_package_bytes(package) - (offset ? 0 : old_bytes) + bytes <= APP_PACKAGE_MAX_BYTES &&
                 (!creating || app_package_file_count(package) < APP_PACKAGE_MAX_FILES);
    app_package_delete(package);
    if (!quota) {
        result = claw_mcp_tool_error("project_limit", "Project exceeds its file or byte quota");
        goto done;
    }
    if (!make_directories(parent)) {
        goto failed;
    }
    FILE *file = fopen(part, offset ? "ab" : "wb");
    if (!file) {
        goto failed;
    }
    bool ok = fwrite(data, 1, bytes, file) == bytes;
    if (fclose(file)) {
        ok = false;
    }
    if (!ok) {
        unlink(part);
        goto failed;
    }
    if (final) {
        if (!stat(backup, &st)) {
            result = claw_mcp_tool_error("recovery_required", "Previous staging backup must be recovered before replacing this file");
            goto done;
        }
        bool existed = !stat(path, &st);
        if (existed && rename(path, backup)) {
            goto failed;
        }
        if (rename(part, path)) {
            if (existed) {
                (void)rename(backup, path);
            } goto failed;
        }
        if (existed && unlink(backup)) {
            result = claw_mcp_tool_error("cleanup_required", "New file is complete; staging backup remains");
            goto done;
        }
    }
    result = cJSON_CreateObject();
    if (result) {
        cJSON_AddNumberToObject(result, "next_offset", offset + bytes);
        cJSON_AddBoolToObject(result, "complete", final);
        cJSON_AddStringToObject(result, "path", relative);
    }
    goto done;
failed:
    result = claw_mcp_tool_error("upload_failed", "Cannot stage the file; the installed App was not changed");
done:
    free(data); free(path); free(part); free(parent); free(backup);
    return result;
}

typedef struct {
    const char *id;
    const char *directory;
    bool copied;
} project_seed_t;

static bool copy_entry(const char *source, const char *target, const char *name)
{
    char *src = NULL, *dst = NULL;
    bool ok = asprintf(&src, "%s/%s", source, name) >= 0 && asprintf(&dst, "%s/%s", target, name) >= 0;
    if (ok) {
        char *slash = strrchr(dst, '/');
        *slash = 0;
        ok = make_directories(dst);
        *slash = '/';
    }
    FILE *in = ok ? fopen(src, "rb") : NULL;
    FILE *out = in ? fopen(dst, "wb") : NULL;
    free(src);
    free(dst);
    size_t n, total = 0;
    unsigned char block[1024];
    ok = out != NULL;
    while (ok && (n = fread(block, 1, sizeof(block), in))) {
        total += n;
        ok = total <= APP_PACKAGE_MAX_FILE_BYTES && fwrite(block, 1, n, out) == n;
    }
    ok = ok && !ferror(in);
    if (in && fclose(in)) {
        ok = false;
    }
    if (out && fclose(out)) {
        ok = false;
    }
    return ok;
}

// app_registry_foreach holds the registry lock so installation cannot swap the source mid-copy.
static esp_err_t seed_entry(const app_registry_entry_t *entry, void *ctx)
{
    project_seed_t *seed = ctx;
    if (strcmp(entry->app_id, seed->id)) {
        return ESP_OK;
    }
    if (entry->manage_mode != APP_REGISTRY_MANAGE_MODE_RUNTIME) {
        return ESP_ERR_INVALID_STATE;
    }
    app_package_handle_t package = NULL;
    esp_err_t err = app_package_create(&(app_package_config_t) {
        .directory = entry->app_dir
    }, &package);
    for (size_t i = 0; err == ESP_OK && i < app_package_file_count(package); ++i) {
        if (!copy_entry(entry->app_dir, seed->directory, app_package_file(package, i))) {
            err = ESP_FAIL;
        }
    }
    app_package_delete(package);
    seed->copied = err == ESP_OK;
    return err;
}

static cJSON *seed_project(const char *id, const char *directory, const char *expected)
{
    project_seed_t seed = {.id = id, .directory = directory};
    esp_err_t err = app_registry_foreach(seed_entry, &seed);
    cJSON *result = err == ESP_OK && seed.copied ? inventory(directory) : NULL;
    const char *actual = field(result, "revision");
    if (actual && !strcmp(expected, actual) && cJSON_AddStringToObject(result, "app_id", id)) {
        return result;
    }
    cJSON_Delete(result);
    if (remove_tree(directory, 0) != ESP_OK) {
        return claw_mcp_tool_error("cleanup_required", "Discard the incomplete project before retrying");
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return claw_mcp_tool_error("snapshot_failed", "Cannot copy installed package into staging");
    }
    return claw_mcp_tool_error("revision_conflict", "Use the current installed DATA revision");
}

static cJSON *delete_file(const char *directory, const char *relative)
{
    if (!app_package_path_valid(relative) || !canonical_child(directory, relative)) {
        return claw_mcp_tool_error("invalid_path", "Select a canonical staged file");
    }
    char *path = NULL;
    struct stat st;
    bool ok = asprintf(&path, "%s/%s", directory, relative) >= 0 && !package_stat(path, &st) &&
              S_ISREG(st.st_mode) && !unlink(path);
    free(path);
    return ok ? cJSON_Parse("{\"deleted\":true}") : claw_mcp_tool_error("remove_failed", "Cannot remove staged file");
}

cJSON *claw_mcp_app_workspace_call(const mcp_session_t *session, const char *name, const cJSON *args)
{
    const char *id = field(args, "app_id");
    char *directory = claw_mcp_app_directory(session, id);
    if (!directory) {
        return claw_mcp_tool_error("invalid_app_id", "Use an App package id with 1..63 letters, digits, underscores or hyphens");
    }
    cJSON *result = NULL;
    struct stat st;
    const char *action = field(args, "action"), *expected = field(args, "expected_revision");
    if (action) {
        bool deleting = !strcmp(action, "delete_file");
        if ((expected && strcmp(action, "begin")) || (field(args, "path") != NULL) != deleting) {
            result = claw_mcp_tool_error("invalid_project_action", "Only begin accepts expected_revision and only delete_file takes path");
            goto done;
        }
        name = deleting ? "delete_file" : !strcmp(action, "begin") ? "app.begin" :
               !strcmp(action, "files") ? "app.files" : "app.discard";
    }
    if (!strcmp(name, "app.begin")) {
        char *parent = strdup(directory);
        if (!parent) {
            goto done;
        }
        *strrchr(parent, '/') = 0;
        if (!make_directories(parent) || !canonical_child(parent, id)) {
            free(parent);
            goto done;
        }
        DIR *dir = opendir(parent);
        unsigned count = 0;
        struct dirent *item;
        while (dir && (item = readdir(dir))) {
            if (item->d_name[0] != '.') {
                ++count;
            }
        }
        if (dir) {
            closedir(dir);
        }
        free(parent);
        bool exists = !package_stat(directory, &st);
        if (exists && expected) {
            result = claw_mcp_tool_error("project_exists", "Discard or finish the existing project before seeding a new one");
            goto done;
        }
        if (!exists && count >= MCP_APP_PROJECTS_MAX) {
            result = claw_mcp_tool_error("project_limit", "At most four App projects per session");
            goto done;
        }
        if (!make_directories(directory)) {
            goto done;
        }
        if (expected) {
            result = seed_project(id, directory, expected);
            goto done;
        }
        result = cJSON_CreateObject();
        if (result) {
            cJSON_AddStringToObject(result, "app_id", id);
            cJSON_AddStringToObject(result, "workspace", directory);
        }
    } else if (!strcmp(name, "app.discard")) {
        result = remove_tree(directory, 0) == ESP_OK ? cJSON_CreateObject() : NULL;
        if (result) {
            cJSON_AddBoolToObject(result, "discarded", true);
        }
    } else if (stat(directory, &st) || !S_ISDIR(st.st_mode)) {
        result = claw_mcp_tool_error("project_not_found", "Call app.project with action=begin first");
    } else if (!strcmp(name, "delete_file")) {
        result = delete_file(directory, field(args, "path"));
    } else if (!strcmp(name, "app.upload")) {
        result = upload(directory, args);
    } else if (!strcmp(name, "app.files")) {
        result = inventory(directory);
    }
done:
    free(directory);
    return result ? result : claw_mcp_tool_error("workspace_failed", "Cannot prepare the session App workspace");
}
