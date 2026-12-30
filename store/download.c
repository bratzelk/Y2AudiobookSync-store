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
    if (have > b->current && (!b->size || have <= b->size)) {
        b->current = have;
        b->updated = y2_ms();
        publish_progress(*b);
    }
    return !atomic_load(&a->cancel);
}

static const char *extension(const char *filename) {

    const char *types[] = {"mp3", "m4b",  "m4a", "aac",  "flac", "ogg", "oga", "opus",
                           "wav", "aiff", "aif", "aifc", "ape",  "wv",  NULL};
    for (int i = 0; types[i]; i++)
        if (!strcasecmp(filename, types[i]))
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
            ((!size && files[i].size > 0) || files[i].size == size ||
             (files[i].size > size && !strcmp(path + strlen(path) - 4, ".mp3") &&
              tagged_size(files[i].size - size))))
            return true;
    return false;
}

static bool book_folder(App *a, const y2_music_file *files, int count, bool check_only, char *folder,
                        size_t capacity) {
    char *title = y2_music_name(a->book.title);
    char *author = y2_music_name(*a->book.author ? a->book.author : "Unknown Author");
    if (!title || !author) {
        free(title);
        free(author);
        a->error = "Out of memory.";
        return false;
    }
    snprintf(folder, capacity, "%s/Audiobooks/%s/%s", a->account.storage, author, title);
    free(title);
    free(author);
    // Keep the first book's folder readable. Remember its owner privately across sign-outs.
    char identity[460];
    snprintf(identity, sizeof(identity), "%s/%s", a->account.service, a->account.url);
    uint64_t key = folder_key(identity, a->book.id);
    for (int pass = 0; pass < 2; pass++) {
        size_t n = strlen(folder);
        bool occupied = false;
        for (int i = 0; i < count; i++) {
            if (!strncasecmp(files[i].path, folder, n) && files[i].path[n] == '/') {
                occupied = true;
                break;
            }
        }
        char marker[40];
        snprintf(marker, sizeof(marker), "folder-%016" PRIx64, folder_key(folder, "owner"));
        size_t length = 0;
        char *owner = y2_load(a->p, marker, &length);
        bool same = owner && length == sizeof(key) && !memcmp(owner, &key, sizeof(key));
        free(owner);
        if (same || !occupied) {
            if (!check_only && !same && y2_save(a->p, marker, &key, sizeof(key))) {
                a->error = "Cannot save book folder choice.";
                return false;
            }
            return true;
        }
        if (!pass && capacity - n >= 20)
            snprintf(folder + n, capacity - n, " (%016" PRIx64 ")", key);
    }
    a->error = "Book folder already in use.";
    return false;
}

static bool load_part(App *a, const char *path, const Part *file, const Picture *art) {
    char url[640], bearer[4140];
    if (!service(a) || !service(a)->part_url(a, file, url, sizeof(url))) {
        a->error = "Address too long.";
        return false;
    }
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
    const char *id = a->book.id;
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
    char folder[256];
    if (!book_folder(a, files, count, check_only, folder, sizeof(folder))) {
        free(files);
        return;
    }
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
        for (int i = 0; i < a->length; i++) {
            if (atomic_load(&a->cancel))
                break;
            const Part *f = &a->parts[i];
            int64_t index = f->index, size = f->size;
            const char *ext = extension(f->ext);
            if (!ext || !valid_id(f->id) || index < 0 || index > UINT32_MAX || size < 0) {
                a->error = "Incomplete or unsupported audio details.";
                break;
            }
            if (!pass) {
                for (int j = 0; j < i; j++) {
                    if (index == a->parts[j].index || !strcmp(f->id, a->parts[j].id)) {
                        a->error = "Duplicate audio part.";
                        break;
                    }
                }
                if (a->error)
                    break;
                if (!size)
                    b->unknown = true;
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
            char path[300];
            snprintf(path, sizeof(path), "%s/%010" PRId64 ".%s", folder, index, ext);
            bool mp3 = size > 0 && !strcmp(ext, "mp3");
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
                if (!load_part(a, path, f, mp3 ? &art : NULL))
                    break;
            }
        }
        if (!parts && !a->error && !atomic_load(&a->cancel))
            a->error = "No downloadable audio.";
    }
    if (check_only)
        a->downloaded = complete && !a->error;
    if ((!check_only || complete) && !a->failed && !a->error && !atomic_load(&a->cancel)) {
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
