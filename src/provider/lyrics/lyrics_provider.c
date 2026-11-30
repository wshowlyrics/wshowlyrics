// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include "lyrics_provider.h"
#include "../lrclib/lrclib_provider.h"
#include "../../parser/lrc/lrc_parser.h"
#include "../../parser/lrc/lrcx_parser.h"
#include "../../parser/srt/srt_parser.h"
#include "../../user_experience/config/config.h"
#include "../../translator/common/translator_common.h"
#include "../../constants.h"
#include "../../utils/file/file_utils.h"
#include "../../utils/string/string_utils.h"
#include "../../utils/thread/thread_cancel.h"
#include "../../utils/url/url_utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <limits.h>

// ============================================================================
// Translation helper
// ============================================================================

// Translate lyrics using the configured translation provider.
// Exposed so the caller can start translation on the LIVE lyrics AFTER an async
// fetch has been swapped in — starting it inside the provider chain would bind
// the translation thread to the worker-private result buffer, which is then
// moved, causing a use-after-free / double-free.
void lyrics_provider_translate(struct lyrics_data *data, int64_t track_length_us) {
    if (!data || !g_config.translation.provider) {
        return;
    }

    const char *provider = g_config.translation.provider;

    // Skip if translation is disabled
    if (strcmp(provider, "false") == 0) {
        log_info("Translation disabled (provider=false)");
        return;
    }

    // Only translate LRC files
    // SRT/VTT/LRCX already have ruby text {} support and don't need translation
    if (data->source_file_path) {
        const char *ext = strrchr(data->source_file_path, '.');
        if (ext && (strcasecmp(ext, ".srt") == 0 ||
                    strcasecmp(ext, ".vtt") == 0 ||
                    strcasecmp(ext, ".lrcx") == 0)) {
            log_info("Translation skipped for format: %s", ext);
            return;  // Skip translation silently
        }
    }

    log_info("Starting translation with provider: %s", provider);

    // Dispatch to the first registered provider that claims this provider string.
    for (const struct translator_provider *const *p = translator_providers; *p; p++) {
        if ((*p)->matches(provider)) {
            (*p)->translate_lyrics(data, track_length_us);
            return;
        }
    }
    log_warn("Unknown translation provider: %s", provider);
}

// ============================================================================
// Local file provider
// ============================================================================

static char* sanitize_filename(const char *str) {
    if (!str) return NULL;

    char *result = strdup(str);
    if (!result) return NULL;

    // Replace invalid filename characters
    for (char *p = result; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ':' || *p == '*' ||
            *p == '?' || *p == '"' || *p == '<' || *p == '>' || *p == '|') {
            *p = '_';
        }
    }

    return result;
}

static bool try_load_lyrics_file(const char *path, struct lyrics_data *data) {
    // A search that was dropped (track change) may only now be coming back
    // from a file system that had stopped answering; it looks no further
    if (thread_cancel_requested()) {
        return false;
    }

    // Check file extension to determine parser
    // Note: No stat() call here to avoid TOCTOU race condition
    // Parser functions will handle missing/inaccessible files
    const char *ext = strrchr(path, '.');
    if (!ext) return false;

    // No "is this extension enabled" check: every caller builds path from the
    // search's own extension list (get_extension_priority), and asking the
    // config here would read it from the worker thread.

    log_info("Trying: %s", sanitize_path(path));
    bool success = false;

    // Try LRCX only for .lrcx files
    if (strcasecmp(ext, ".lrcx") == 0 && lrcx_parse_file(path, data)) {
        log_success("Loaded LRCX file: %s", sanitize_path(path));
        success = true;
    }

    // Try LRC for .lrc files
    if (strcasecmp(ext, ".lrc") == 0 && lrc_parse_file(path, data)) {
        log_success("Loaded LRC file: %s", sanitize_path(path));
        success = true;
    }

    // Try SRT for .srt and .vtt files
    if ((strcasecmp(ext, ".srt") == 0 || strcasecmp(ext, ".vtt") == 0) && srt_parse_file(path, data)) {
        log_success("Loaded %s file: %s", strcasecmp(ext, ".vtt") == 0 ? "VTT" : "SRT", sanitize_path(path));
        success = true;
    }

    if (success) {
        // Store the file path and calculate checksum
        data->source_file_path = strdup(path);
        if (!calculate_file_md5(path, data->md5_checksum)) {
            log_warn("Failed to calculate MD5 checksum for %s", sanitize_path(path));
            data->md5_checksum[0] = '\0';
        }
    }

    return success;
}

// Cleanup partially allocated extension array (helper for error paths)
static void cleanup_partial_extensions(char **exts, int count) {
    if (!exts) return;
    for (int i = 0; i < count; i++) {
        free(exts[i]);
    }
    free(exts);
}

// Helper: Create default extension priority list
static char** create_default_extensions(void) {
    const char *defaults[] = {"lrcx", "lrc", "srt", "vtt", NULL};
    const int count = 5; // 4 extensions + NULL terminator

    char **exts = malloc(count * sizeof(char*));
    if (!exts) return NULL;

    // Initialize all pointers to NULL for safe cleanup
    for (int i = 0; i < count; i++) {
        exts[i] = NULL;
    }

    // Allocate strings with error checking
    for (int i = 0; defaults[i] != NULL; i++) {
        exts[i] = strdup(defaults[i]);
        if (!exts[i]) {
            cleanup_partial_extensions(exts, count);
            return NULL;
        }
    }

    return exts;
}

// Helper: Parse comma-separated custom extension list
static char** parse_custom_extensions(const char *extensions) {
    char *exts_copy = strdup(extensions);
    if (!exts_copy) return NULL;

    // Count extensions
    int count = 1;
    for (const char *p = exts_copy; *p; p++) {
        if (*p == ',') count++;
    }

    char **result = malloc((count + 1) * sizeof(char*));
    if (!result) {
        free(exts_copy);
        return NULL;
    }

    // Initialize all pointers to NULL for safe cleanup
    for (int i = 0; i <= count; i++) {
        result[i] = NULL;
    }

    // Split and trim
    int idx = 0;
    char *saveptr;
    char *token = strtok_r(exts_copy, ",", &saveptr);
    while (token && idx < count) {
        const char *trimmed = trim_whitespace(token);
        result[idx] = strdup(trimmed);
        if (!result[idx]) {
            cleanup_partial_extensions(result, idx);
            free(exts_copy);
            return NULL;
        }
        idx++;
        token = strtok_r(NULL, ",", &saveptr);
    }
    result[idx] = NULL;

    free(exts_copy);
    return result;
}

// The options of the search running on this thread. Set by
// lyrics_find_for_track for the length of the call, so the helpers below read
// the search's own copy of the settings and never the config.
static _Thread_local const struct lyrics_search_options *t_options = NULL;

void lyrics_search_options_capture(struct lyrics_search_options *options) {
    const struct config *cfg = config_get();
    options->extensions = strdup(cfg->lyrics.extensions ? cfg->lyrics.extensions : "");
    options->search_dirs = strdup(cfg->lyrics.search_dirs ? cfg->lyrics.search_dirs : "");
    options->ignore_dirs = strdup(cfg->lyrics.ignore_dirs ? cfg->lyrics.ignore_dirs : "");
    options->enable_lrclib = cfg->lyrics.enable_lrclib;
}

void lyrics_search_options_free(struct lyrics_search_options *options) {
    free(options->extensions);
    free(options->search_dirs);
    free(options->ignore_dirs);
    memset(options, 0, sizeof(*options));
}

// Get ordered list of extensions from the search options
// Returns NULL-terminated array of extension strings
// Caller must free the array and all strings
static char** get_extension_priority(void) {
    if (!str_is_set(t_options->extensions)) {
        return create_default_extensions();
    }

    return parse_custom_extensions(t_options->extensions);
}

// Free extension priority array
static void free_extension_priority(char **exts) {
    if (!exts) return;
    for (int i = 0; exts[i]; i++) {
        free(exts[i]);
    }
    free(exts);
}

// Decoded local path of a file:// URL (or a bare path); NULL for other URLs
// Caller must free the returned string
static char* get_path_from_url(const char *url) {
    if (!url) return NULL;

    // Skip non-file URLs (http://, https://, spotify:, etc.)
    // These should not be used for local file searching
    if (strstr(url, "://") != NULL && strncmp(url, "file://", 7) != 0) {
        return NULL;
    }

    // Handle file:// URLs
    const char *path = url;
    if (strncmp(url, "file://", 7) == 0) {
        path = url + 7;
    }

    // URL decode the path to handle Unicode and special characters
    return url_decode_string(path);
}

static char* get_directory_from_url(const char *url) {
    char *decoded_path = get_path_from_url(url);
    if (!decoded_path) return NULL;

    // Get directory part
    char *last_slash = strrchr(decoded_path, '/');
    if (last_slash) {
        *last_slash = '\0';
    } else {
        free(decoded_path);
        return NULL;
    }

    log_info("Extracted directory from URL: %s", sanitize_path(decoded_path));
    return decoded_path;
}

// Extract filename from URL (without extension)
static char* get_filename_from_url(const char *url) {
    char *decoded = get_path_from_url(url);
    if (!decoded) return NULL;

    // Get filename part
    const char *last_slash = strrchr(decoded, '/');
    const char *filename = last_slash ? (last_slash + 1) : decoded;

    char *result = strdup(filename);
    if (result) {
        strip_file_extension(result);
    }

    free(decoded);
    return result;
}

// Check if running from local build directory
static bool is_local_build_executable(void) {
    char exe_path[PATH_BUFFER_SIZE];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len == -1) {
        return false;
    }

    exe_path[len] = '\0';
    // Local builds run from the meson build dir (build/lyrics) or are the
    // dev-named "lyrics" binary; the installed binary is renamed "wshowlyrics".
    const char *base = strrchr(exe_path, '/');
    bool dev_named = base != NULL && strcmp(base, "/lyrics") == 0;
    return strstr(exe_path, "/build/") != NULL || dev_named;
}

// Expand path token: ~ → $HOME, {music_dir} → music file directory
// Caller must free the returned string
static char* expand_path_token(const char *token, const char *music_file_dir) {
    if (strcmp(token, "{music_dir}") == 0) {
        return music_file_dir ? strdup(music_file_dir) : strdup("");
    }

    if (token[0] == '~' && (token[1] == '/' || token[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home) {
            size_t len = strlen(home) + strlen(token + 1) + 1;
            char *result = malloc(len);
            if (result) {
                snprintf(result, len, "%s%s", home, token + 1);
            }
            return result;
        }
    }

    return strdup(token);
}

// True if path is dir itself or lies below it ("/a/b" is within "/a", not "/ab")
static bool path_is_within(const char *path, const char *dir) {
    size_t len = strlen(dir);
    while (len > 0 && dir[len - 1] == '/') {
        len--;  // "/a/" names the same directory as "/a"; "/" becomes ""
    }
    return strncmp(path, dir, len) == 0 && (path[len] == '\0' || path[len] == '/');
}

// Check if the music file lies in (or below) any entry in ignore_dirs (#72)
// Returns true if the track should be skipped (not searched for lyrics)
//
// Both sides are compared as written and with symlinks resolved, in every
// combination, so a directory link on either side matches, and a file that is
// itself a link is ignored when either the link or its target is in an ignored
// directory. A path realpath() cannot resolve (missing, mount not answering) is
// still compared as written.
static bool is_track_ignored(const char *music_file_path, const char *music_file_dir) {
    if (!music_file_path || !music_file_dir || !str_is_set(t_options->ignore_dirs)) {
        return false;
    }

    char resolved_dir[PATH_MAX];
    char resolved_file[PATH_MAX];
    const char *candidates[3] = { music_file_dir, NULL, NULL };
    if (realpath(music_file_dir, resolved_dir)) {
        candidates[1] = resolved_dir;
    }
    if (realpath(music_file_path, resolved_file)) {
        char *slash = strrchr(resolved_file, '/');
        if (slash) {
            *slash = '\0';
            candidates[2] = resolved_file;
        }
    }

    char *ignore_copy = strdup(t_options->ignore_dirs);
    if (!ignore_copy) return false;

    bool match = false;
    char *saveptr;
    for (char *token = strtok_r(ignore_copy, ":", &saveptr); token && !match;
         token = strtok_r(NULL, ":", &saveptr)) {
        char *expanded = expand_path_token(trim_whitespace(token), music_file_dir);
        if (!expanded || expanded[0] == '\0') {
            free(expanded);
            continue;
        }

        char resolved_ignore[PATH_MAX];
        const char *entries[2] = { expanded, NULL };
        if (realpath(expanded, resolved_ignore)) {
            entries[1] = resolved_ignore;
        }

        for (int c = 0; c < 3 && !match; c++) {
            for (int e = 0; e < 2 && !match; e++) {
                match = candidates[c] && entries[e] && path_is_within(candidates[c], entries[e]);
            }
        }
        free(expanded);
    }

    free(ignore_copy);
    return match;
}

// Parse user-defined search directories from the search options
// Returns number of directories added
static int build_custom_search_dirs(const char **search_dirs, int max_dirs,
                                    const char *current_dir,
                                    char **allocated_dirs, int *alloc_count) {
    int dir_count = 0;
    char *dirs_copy = strdup(t_options->search_dirs);
    if (!dirs_copy) return 0;

    char *saveptr;
    char *token = strtok_r(dirs_copy, ":", &saveptr);

    while (token && dir_count < max_dirs) {
        const char *trimmed = trim_whitespace(token);
        char *expanded = expand_path_token(trimmed, current_dir);

        if (expanded && expanded[0] != '\0') {
            allocated_dirs[*alloc_count] = expanded;
            search_dirs[dir_count++] = expanded;
            (*alloc_count)++;
        } else {
            free(expanded);
        }
        token = strtok_r(NULL, ":", &saveptr);
    }
    free(dirs_copy);
    return dir_count;
}

// Build default search directory list (hardcoded priority order)
// Returns number of directories added
static int build_default_search_dirs(const char **search_dirs, int max_dirs,
                                     const char *current_dir,
                                     char *lyrics_dir_buf, size_t buf_size) {
    int dir_count = 0;

    // Priority 1: Directory of currently playing file
    if (current_dir && dir_count < max_dirs) {
        search_dirs[dir_count++] = current_dir;
    }

    // Priority 2: Current directory (only for local builds)
    if (is_local_build_executable() && dir_count < max_dirs) {
        search_dirs[dir_count++] = ".";
    }

    // Priority 3: XDG_MUSIC_DIR
    const char *xdg_music = getenv("XDG_MUSIC_DIR");
    if (xdg_music && dir_count < max_dirs) {
        search_dirs[dir_count++] = xdg_music;
    }

    // Priority 4: ~/.lyrics directory
    const char *home = getenv("HOME");
    if (home && dir_count < max_dirs &&
        join_path_2(lyrics_dir_buf, buf_size, home, ".lyrics") >= 0) {
        search_dirs[dir_count++] = lyrics_dir_buf;
    }

    // Priority 5: Home directory
    if (home && dir_count < max_dirs) {
        search_dirs[dir_count++] = home;
    }

    return dir_count;
}

// Build list of directories to search for lyrics files
// allocated_dirs/alloc_count track dynamically allocated paths (from search_dirs config)
// Caller must free allocated_dirs[0..alloc_count-1] after use
// Returns number of directories added
static int build_search_directories(const char **search_dirs, int max_dirs,
                                    const char *current_dir, char *lyrics_dir_buf, size_t buf_size,
                                    char **allocated_dirs, int *alloc_count) {
    *alloc_count = 0;

    if (str_is_set(t_options->search_dirs)) {
        return build_custom_search_dirs(search_dirs, max_dirs, current_dir,
                                        allocated_dirs, alloc_count);
    }

    return build_default_search_dirs(search_dirs, max_dirs, current_dir,
                                     lyrics_dir_buf, buf_size);
}

// Try to find lyrics using exact filename from URL
static bool try_exact_filename(const char *dir, const char *filename,
                                char **extensions, struct lyrics_data *data) {
    if (!filename) {
        return false;
    }

    char path[PATH_BUFFER_SIZE];
    for (int ext_idx = 0; extensions[ext_idx]; ext_idx++) {
        if (build_path_with_ext(path, sizeof(path), dir, filename, extensions[ext_idx]) < 0) {
            continue;  // Path too long, skip
        }
        if (try_load_lyrics_file(path, data)) {
            return true;
        }
    }

    return false;
}

// Try to find lyrics using title-based patterns
// skip_bare_title: skip the plain "<title>.<ext>" pattern because the caller
// already tried an identical path via try_exact_filename (happens when the
// MPRIS title equals the URL filename, e.g. video files).
static bool try_title_patterns(const char *dir, const char *title_safe,
                                const char *artist_safe, char **extensions,
                                struct lyrics_data *data, bool skip_bare_title) {
    char path[PATH_BUFFER_SIZE];

    for (int ext_idx = 0; extensions[ext_idx]; ext_idx++) {
        const char *ext = extensions[ext_idx];

        // Search: <title>.<extension>
        if (!skip_bare_title &&
            build_path_with_ext(path, sizeof(path), dir, title_safe, ext) >= 0 &&
            try_load_lyrics_file(path, data)) {
            return true;
        }

        if (artist_safe) {
            // Search: <artist> - <title>.<extension>
            if (build_path_artist_title(path, sizeof(path), dir, artist_safe, title_safe, ext) >= 0 &&
                try_load_lyrics_file(path, data)) {
                return true;
            }

            // Search: <artist>/<title>.<extension>
            // (build_path_with_subdir_ext refuses an artist of "." or "..")
            if (build_path_with_subdir_ext(path, sizeof(path), dir, artist_safe, title_safe, ext) >= 0 &&
                try_load_lyrics_file(path, data)) {
                return true;
            }
        }
    }

    return false;
}

// Free dynamically allocated search directories
static void free_allocated_dirs(char **allocated_dirs, int alloc_count) {
    for (int i = 0; i < alloc_count; i++) {
        free(allocated_dirs[i]);
    }
}

// Cleanup all allocated resources used in search
static void cleanup_search_resources(char **extensions, char *title_safe,
                                     char *artist_safe, char *current_dir,
                                     char *filename_from_url,
                                     char **allocated_dirs, int alloc_count) {
    free_extension_priority(extensions);
    free(title_safe);
    free(artist_safe);
    free(current_dir);
    free(filename_from_url);
    free_allocated_dirs(allocated_dirs, alloc_count);
}

static bool local_search(const char *title, const char *artist, const char *album,
                         const char *url, int64_t duration_ms, struct lyrics_data *data) {
    (void)duration_ms; // Unused for local search
    (void)album;       // Unused for local search

    // Require title with non-empty content
    if (!title || title[0] == '\0') {
        log_info("Missing title, cannot search local files");
        return false;
    }

    // Prepare sanitized filenames
    char *title_safe = sanitize_filename(title);
    char *artist_safe = artist ? sanitize_filename(artist) : NULL;

    // Extract paths from URL
    char *current_dir = get_directory_from_url(url);
    char *filename_from_url = get_filename_from_url(url);

    // Get extension priority list
    char **extensions = get_extension_priority();
    if (!extensions) {
        cleanup_search_resources(extensions, title_safe, artist_safe, current_dir, filename_from_url, NULL, 0);
        return false;
    }

    // Build directory search list
    const char *search_dirs[10] = {0};
    char lyrics_dir[FILENAME_BUFFER_SIZE] = {0};
    char *allocated_dirs[10] = {0};
    int alloc_count = 0;
    int dir_count = build_search_directories(search_dirs, 10, current_dir, lyrics_dir, sizeof(lyrics_dir),
                                             allocated_dirs, &alloc_count);

    // try_exact_filename already covers the URL filename in every directory.
    // If the MPRIS title matches that filename (common for untagged video
    // files, where the player uses the filename as the title), the bare
    // "<title>.<ext>" pattern would retry identical paths — skip it.
    bool skip_bare_title = (title_safe && filename_from_url &&
                            strcmp(title_safe, filename_from_url) == 0);

    // Search every configured directory, each for the file's own name first.
    // Not only the first one: a tagged file's MPRIS title is no longer its
    // filename, so "<filename>.lrc" kept in e.g. ~/.lyrics is found only here,
    // and with a custom search_dirs the first entry need not be {music_dir}.
    bool found = false;
    for (int i = 0; i < dir_count; i++) {
        if (!search_dirs[i]) continue;

        if (try_exact_filename(search_dirs[i], filename_from_url, extensions, data) ||
            try_title_patterns(search_dirs[i], title_safe, artist_safe, extensions, data,
                               skip_bare_title)) {
            found = true;
            break;
        }
    }

    cleanup_search_resources(extensions, title_safe, artist_safe, current_dir, filename_from_url,
                             allocated_dirs, alloc_count);
    return found;
}

static bool local_init(void) {
    return true; // Nothing to initialize
}

static void local_cleanup(void) {
    // Nothing to cleanup
}

static bool local_is_enabled(const struct lyrics_search_options *options) {
    return str_is_set(options->extensions);
}

struct lyrics_provider local_provider = {
    .name = "local",
    .search = local_search,
    .init = local_init,
    .cleanup = local_cleanup,
    .is_enabled = local_is_enabled,
};

// ============================================================================
// High-level API
// ============================================================================

static struct lyrics_provider *providers[] = {
    &local_provider,
    &lrclib_provider,  // Try online if local not found
    NULL
};

void lyrics_providers_init(void) {
    for (int i = 0; providers[i]; i++) {
        if (providers[i]->init) {
            providers[i]->init();
        }
    }
}

void lyrics_providers_cleanup(void) {
    for (int i = 0; providers[i]; i++) {
        if (providers[i]->cleanup) {
            providers[i]->cleanup();
        }
    }
}

// Whether cached lyrics belong to a track of this length. The cache is keyed
// by artist, title and album, which for a file without tags is the title
// alone, so the same entry can come up for a different recording (#71).
static bool cached_lyrics_fit_track(const struct lyrics_data *data, int64_t track_length_us) {
    if (track_length_us <= 0) {
        return true;   // nothing to check against
    }
    const int64_t track_ms = track_length_us / 1000;

    // The length the lyrics were cached for, as written by cache_lrclib_lyrics
    if (data->metadata.length_ms > 0) {
        return llabs(data->metadata.length_ms - track_ms) <= LRCLIB_MAX_DURATION_DIFF_MS;
    }

    // A cache file from before that tag was written (or cached with the length
    // unknown). All that can be said is that lyrics running past the end of
    // the track were timed against a longer one.
    const struct lyrics_line *last = data->lines;
    while (last && last->next) {
        last = last->next;
    }
    return !last || last->timestamp_us / 1000 <= track_ms + LRCLIB_MAX_DURATION_DIFF_MS;
}

// Try to load lyrics from cache
static bool try_load_from_cache(const char *metadata_hash, struct lyrics_data *data,
                               int64_t track_length_us) {
    char cache_path[512];
    if (build_lyrics_cache_path(cache_path, sizeof(cache_path), metadata_hash) <= 0) {
        return false;
    }

    if (!lrc_parse_file(cache_path, data)) {
        return false;
    }

    // Left in place: a search that finds the right lyrics overwrites it
    if (!cached_lyrics_fit_track(data, track_length_us)) {
        log_info("Cached lyrics are for a track of another length, searching again: %s",
                 sanitize_path(cache_path));
        lrc_free_data(data);
        return false;
    }

    log_info("Found cached lyrics: %s", sanitize_path(cache_path));
    log_success("Found lyrics via cache");

    // Update access time to prevent automatic cleanup
    touch_cache_file(cache_path);

    // Store the file path and calculate checksum
    data->source_file_path = strdup(cache_path);
    if (!calculate_file_md5(cache_path, data->md5_checksum)) {
        log_warn("Failed to calculate MD5 checksum for %s", sanitize_path(cache_path));
        data->md5_checksum[0] = '\0';
    }

    // Translation is started by the caller on the live lyrics after this returns
    // (see lyrics_provider_translate) — never here, so it is safe to run this
    // path on the async fetch worker thread.
    return true;
}

// Check if provider should be skipped via is_enabled callback
static bool should_skip_provider(const struct lyrics_provider *provider) {
    if (provider->is_enabled && !provider->is_enabled(t_options)) {
        log_info("Skipped provider: %s (disabled)", provider->name);
        return true;
    }
    return false;
}

// Cache lrclib lyrics to file
static void cache_lrclib_lyrics(const struct track_metadata *track, struct lyrics_data *data,
                                const char *metadata_hash) {
    char cache_path[512];
    if (build_lyrics_cache_path(cache_path, sizeof(cache_path), metadata_hash) <= 0) {
        return;
    }

    // Renamed into place when complete: a dropped search and its successor
    // can be alive at once for the same track, and neither may read or
    // overwrite a half-written cache file
    char tmp_path[sizeof(cache_path) + 32];
    FILE *f = fopen_private_tmp(cache_path, tmp_path, sizeof(tmp_path));

    if (!f) {
        log_warn("Failed to cache lyrics");
        return;
    }

    // Write LRC metadata tags
    fprintf(f, "[ar:%s]\n", track->artist ? track->artist : "Unknown");
    fprintf(f, "[ti:%s]\n", track->title ? track->title : "Unknown");
    fprintf(f, "[al:%s]\n", track->album ? track->album : "Unknown");
    // The length of the track these lyrics were fetched for. The cache key is
    // artist, title and album only, so this is what tells the cache reader
    // that a later track of the same name is a different recording (#71).
    if (track->length_us > 0) {
        const int64_t length_s = track->length_us / 1000000;
        fprintf(f, "[length:%02ld:%02ld]\n", length_s / 60, length_s % 60);
    }

    // Write lyrics lines with timestamps
    struct lyrics_line *line = data->lines;
    while (line) {
        fprintf(f, "[%02ld:%02ld.%02ld]%s\n",
               (line->timestamp_us / 1000000) / 60,
               (line->timestamp_us / 1000000) % 60,
               (line->timestamp_us / 10000) % 100,
               line->text);
        line = line->next;
    }
    if (!fclose_into_place(f, tmp_path, cache_path)) {
        log_warn("Failed to cache lyrics");
        return;
    }
    log_info("Cached lyrics: %s", sanitize_path(cache_path));

    // Calculate MD5 checksum of cached file
    data->source_file_path = strdup(cache_path);
    if (!calculate_file_md5(cache_path, data->md5_checksum)) {
        log_warn("Failed to calculate MD5 checksum for %s", sanitize_path(cache_path));
        data->md5_checksum[0] = '\0';
    }
}

// Try all providers to find lyrics
static bool try_providers(const struct track_metadata *track, struct lyrics_data *data,
                         int64_t duration_ms, const char *metadata_hash,
                         bool *tried_local, bool *tried_lrclib) {
    for (int i = 0; providers[i]; i++) {
        // A dropped search does not go on to the next provider
        if (thread_cancel_requested()) {
            return false;
        }
        if (should_skip_provider(providers[i])) {
            continue;
        }

        // Track which providers were actually tried
        if (strcmp(providers[i]->name, "local") == 0) {
            *tried_local = true;
        } else if (strcmp(providers[i]->name, "lrclib") == 0) {
            *tried_lrclib = true;
        }

        log_info("Trying provider: %s", providers[i]->name);
        if (!providers[i]->search(track->title, track->artist, track->album,
                                 track->url, duration_ms, data)) {
            continue;
        }

        log_success("Found lyrics via %s provider", providers[i]->name);

        // If lyrics came from lrclib, cache them first. Not for a dropped
        // search: nobody will use its result.
        if (strcmp(providers[i]->name, "lrclib") == 0 && metadata_hash &&
            !thread_cancel_requested()) {
            cache_lrclib_lyrics(track, data, metadata_hash);
        }

        // Translation is started by the caller on the live lyrics after the
        // (possibly off-thread) fetch completes — see lyrics_provider_translate.

        return true;
    }

    return false;
}

// Log search feedback based on which providers were tried
static void log_search_feedback(bool tried_local, bool tried_lrclib) {
    if (!tried_local && !tried_lrclib) {
        log_warn("No lyrics providers enabled. Check 'extensions' and 'enable_lrclib' settings in ~/.config/wshowlyrics/settings.ini");
    } else if (tried_local && tried_lrclib) {
        log_warn("Tried local files and online provider (lrclib), but no lyrics found");
    } else if (tried_local) {
        log_warn("Tried local files, but no lyrics found");
    } else if (tried_lrclib) {
        log_warn("Tried online provider (lrclib), but no lyrics found");
    }
}

static bool find_for_track(struct track_metadata *track, struct lyrics_data *data) {

    log_info("Searching lyrics for: %s - %s",
             track->artist ? track->artist : "Unknown", track->title);

    if (track->url) {
        log_info("File location: %s", sanitize_path(track->url));
    }

    // Check if music file's directory is in ignore_dirs (skip lyrics search entirely)
    if (track->url) {
        char *music_path = get_path_from_url(track->url);
        char *music_dir = get_directory_from_url(track->url);
        bool ignored = is_track_ignored(music_path, music_dir);
        if (ignored) {
            log_info("Skipping lyrics search: music directory is in ignore_dirs (%s)",
                     sanitize_path(music_dir));
        }
        free(music_path);
        free(music_dir);
        if (ignored) {
            return false;
        }
    }

    // Convert duration from microseconds to milliseconds
    int64_t duration_ms = track->length_us / 1000;

    // Calculate metadata hash for caching
    char metadata_hash[MD5_DIGEST_STRING_LENGTH];
    bool has_hash = calculate_metadata_md5(track->artist, track->title, track->album, metadata_hash);

    // Ensure cache directories exist
    ensure_cache_directories();

    // Check cache first
    if (has_hash && try_load_from_cache(metadata_hash, data, track->length_us)) {
        return true;
    }

    // Try each provider in order
    bool tried_local = false;
    bool tried_lrclib = false;

    if (try_providers(track, data, duration_ms, has_hash ? metadata_hash : NULL,
                     &tried_local, &tried_lrclib)) {
        return true;
    }

    // Provide helpful feedback based on what happened (not for a dropped
    // search, which did not look everywhere)
    if (!thread_cancel_requested()) {
        log_search_feedback(tried_local, tried_lrclib);
    }
    return false;
}

bool lyrics_find_for_track(struct track_metadata *track, struct lyrics_data *data,
                           const struct lyrics_search_options *options) {
    if (!track || !track->title || !options) {
        return false;
    }

    t_options = options;
    const bool found = find_for_track(track, data);
    t_options = NULL;
    return found;
}
