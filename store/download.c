// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void locations(App *a) {
    a->count = y2_music_storages(a->p, a->places);
    if (a->count < 0)
        a->error = y2_music_problem(errno);
    else if (!a->count)
        a->error = "No storage available.";
}

static bool progress(void *data, int64_t have, int64_t total) {
    App *a = data;
    (void)total; // The server may stream without Content-Length.
    BookProgress *b = &a->progress;
    if (have > b->current && have <= b->size) {
        b->current = have;
        b->updated = y2_ms();
        publish_progress(*b);
    }
    return !atomic_load(&a->cancel);
}

static const char *extension(const char *filename) {
    const char *dot = strrchr(filename, '.');
    const char *types[] = {"mp3", "m4b",  "m4a", "aac",  "flac", "ogg", "oga", "opus",
                           "wav", "aiff", "aif", "aifc", "ape",  "wv",  NULL};
    for (int i = 0; dot && types[i]; i++)
        if (!strcasecmp(dot + 1, types[i]))
            return types[i];
    return NULL;
}

// Keep different servers and books separate without putting addresses in filenames.
static uint64_t folder_key(const char *url, const char *id) {
    uint64_t key = UINT64_C(14695981039346656037);
    const char *parts[] = {url, "/", id};
    for (int i = 0; i < 3; i++)
        for (const unsigned char *p = (const unsigned char *)parts[i]; *p; p++)
            key = (key ^ *p) * UINT64_C(1099511628211);
    return key;
}

static bool exists(const y2_music_file *files, int count, const char *path, int64_t size) {
    for (int i = 0; i < count; i++)
        if (!strcmp(files[i].path, path) &&
            (files[i].size == size ||
             (files[i].size > size && !strcmp(path + strlen(path) - 4, ".mp3") &&
              tagged_size(files[i].size - size))))
            return true;
    return false;
}

static bool load_part(App *a, const char *id, const char *ino, const char *path, const y2_json *file,
                      const Picture *art) {
    char url[640], bearer[4140];
    snprintf(url, sizeof(url), "%s/api/items/%s/file/%s/download", a->account.url, id, ino);
    snprintf(bearer, sizeof(bearer), "Authorization: Bearer %s", a->account.token);
    const char *headers[] = {bearer, NULL};
    publish_progress(a->progress);
    int status = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) {
            if (status != 401 || !refresh_session(a))
                break;
            snprintf(bearer, sizeof(bearer), "Authorization: Bearer %s", a->account.token);
        }
        status = art ? tagged_download(a, url, bearer, path, file, art)
                     : y2_music_load(a->p, url, headers, path, progress, a);
    }
    int reason = errno;
    if (status == 200) {
        a->progress.saved += a->progress.size;
        a->progress.current = 0;
        a->progress.updated = y2_ms();
        publish_progress(a->progress);
        a->saved++;
        return true;
    }
    if (atomic_load(&a->cancel))
        return false;
    a->failed++;
    if (status < 0 && reason == EBADMSG)
        a->error = "Invalid audio or incomplete range.";
    else if (status == 403)
        a->error = "Download permission denied.";
    else if (status == 401)
        a->error = "Session expired. Open the book again.";
    else if (status < 0 && (reason == ENODEV || reason == ENOSPC || reason == EROFS || reason == EBUSY ||
                            reason == EACCES || reason == EAGAIN)) {
        a->blocked = true;
        a->error = y2_music_problem(reason);
    }
    return !a->error;
}

static void transfer_book(App *a, bool check_only) {
    bool complete = true;
    BookProgress *b = &a->progress;
    *b = (BookProgress){0};
    a->saved = a->failed = a->skipped = 0;
    const char *id = y2_json_text(a->reply, "id");
    const char *storage = a->account.storage;
    a->blocked = true;
    locations(a);
    if (a->error)
        return;
    int64_t space = -1;
    for (int i = 0; i < a->count; i++) {
        if (strcmp(a->places[i].id, storage))
            continue;
        if (a->places[i].problem) {
            a->error = a->places[i].problem;
            return;
        }
        space = a->places[i].free;
    }
    if (space < 0) {
        a->error = "Storage missing. Choose another destination.";
        return;
    }
    y2_music_file *files = NULL;
    int count = y2_music_list(a->p, storage, &files);
    if (count < 0) {
        a->error = y2_music_problem(errno);
        return;
    }
    a->blocked = false;
    char *title = y2_music_name(y2_json_text(a->reply, "media.metadata.title"));
    if (!title) {
        a->error = "Out of memory.";
        free(files);
        return;
    }
    const y2_json *first = y2_json_first(y2_json_at(a->reply, "media.audioFiles"));
    Picture art = {0};
    int missing_mp3 = 0;
    // Validate all parts and the space for missing files before opening a writer.
    for (int pass = 0; pass < (check_only ? 1 : 2) && !a->error; pass++) {
        int parts = 0;
        if (pass) {
            if (missing_mp3 && !atomic_load(&a->cancel)) {
                art = fetch_picture(a, id);
                if (space < (tag_space(art.size) - tag_space(0)) * missing_mp3) {
                    a->blocked = true;
                    a->error = "Not enough space for artwork.";
                    break;
                }
            }
            b->started = b->updated = y2_ms();
        }
        for (const y2_json *f = first; f; f = y2_json_next(f)) {
            if (atomic_load(&a->cancel))
                break;
            if (y2_json_number(f, "exclude"))
                continue;
            int64_t index = y2_json_number(f, "index"), size = y2_json_number(f, "metadata.size");
            const char *ino = y2_json_text(f, "ino");
            const char *ext = extension(y2_json_text(f, "metadata.filename"));
            if (!ext || !valid_id(ino) || !y2_json_at(f, "index") || index < 0 || index > UINT32_MAX ||
                size <= 0) {
                a->error = "Incomplete or unsupported audio details.";
                break;
            }
            if (!pass) {
                for (const y2_json *other = first; other != f; other = y2_json_next(other)) {
                    if (y2_json_number(other, "exclude"))
                        continue;
                    if (index == y2_json_number(other, "index") ||
                        !strcmp(ino, y2_json_text(other, "ino"))) {
                        a->error = "Duplicate audio part.";
                        break;
                    }
                }
                if (a->error)
                    break;
            }
            parts++;
            if (!pass) {
                if (size > INT64_MAX - b->total) {
                    a->error = "Invalid total book size.";
                    break;
                }
                b->total += size;
                b->parts = parts;
            }
            char path[200];
            snprintf(path, sizeof(path), "%s/Audiobooks/%016" PRIx64 "/%s/%010" PRId64 ".%s", storage,
                     folder_key(a->account.url, id), title, index, ext);
            bool mp3 = !strcmp(ext, "mp3");
            if (exists(files, count, path, size)) {
                if (pass)
                    a->skipped++;
                else
                    b->existing += size;
            } else if (!pass) {
                complete = false;
                if (mp3)
                    missing_mp3++;
                int64_t extra = mp3 ? tag_space(0) : 0;
                if (!check_only && size > space - extra) {
                    a->blocked = true;
                    a->error = "Not enough free space for this book.";
                    break;
                }
                if (!check_only)
                    space -= size + extra;
            } else {
                b->part = parts;
                b->size = size;
                b->current = 0;
                if (!load_part(a, id, ino, path, f, mp3 ? &art : NULL))
                    break;
            }
        }
        if (!parts && !a->error && !atomic_load(&a->cancel))
            a->error = "No downloadable audio.";
    }
    if (check_only)
        a->downloaded = complete && !a->error;
    if ((!check_only || complete) && !a->failed && !a->error && !atomic_load(&a->cancel)) {
        char folder[180];
        snprintf(folder, sizeof(folder), "%s/Audiobooks/%016" PRIx64 "/%s", storage,
                 folder_key(a->account.url, id), title);
        bool cover = false;
        for (int i = 0; i < count; i++) {
            size_t n = strlen(folder);
            if (!strncmp(files[i].path, folder, n) &&
                (!strcmp(files[i].path + n, "/cover.png") || !strcmp(files[i].path + n, "/cover.jpg")))
                cover = true;
        }
        if (!cover) {
            if (!missing_mp3)
                art = fetch_picture(a, id);
            save_picture(a, &art, folder);
        }
    }
    free(art.data);
    free(title);
    free(files);
}

void download(App *a) {
    transfer_book(a, false);
}

void check_book(App *a) {
    transfer_book(a, true);
    // Only an authoritative match disables Add. Dispatch rechecks all errors.
    a->error = NULL;
}
