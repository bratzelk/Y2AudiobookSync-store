// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ID3v2.4 encodes frame and tag lengths in four seven-bit bytes.
static void synchsafe(unsigned char *out, size_t value) {
    for (int i = 3; i >= 0; i--) {
        out[i] = (unsigned char)(value & 127U);
        value >>= 7;
    }
}

static bool old_tag(const unsigned char *data, size_t n, size_t *skip) {
    *skip = 0;
    if (n < 3 || memcmp(data, "ID3", 3))
        return true;
    if (n < 10 || data[3] < 2 || data[3] > 4)
        return false;
    for (int i = 6; i < 10; i++) {
        if (data[i] > 127)
            return false;
        *skip = *skip * 128 + data[i];
    }
    *skip += data[3] == 4 && (data[5] & 16) ? 20U : 10U;
    return *skip <= 8U * 1024 * 1024;
}

// The SDK lists sizes but cannot read music back. Pad by a predictable amount
// relative to the source, including its original tag. Shared with repair-mp3.py.
int64_t tag_space(size_t picture) {
    return picture <= 120 * 1024 ? 131072 : picture <= 504 * 1024 ? 524288 : 4325376;
}

bool tagged_size(int64_t extra) {
    return extra == tag_space(0) || extra == tag_space(131072) || extra == tag_space(524288);
}

static void text_frame(unsigned char **at, const char *name, const char *value) {
    if (!*value)
        return;
    size_t len = strnlen(value, 1024);
    while (len && ((unsigned char)value[len] & 192U) == 128U)
        len--;
    unsigned char *frame = *at;
    memcpy(frame, name, 4);
    synchsafe(frame + 4, len + 1);
    frame[10] = 3; // UTF-8
    memcpy(frame + 11, value, len);
    *at += 11 + len;
}

static int write_tag(y2_music *out, const App *a, const y2_json *file, const Picture *art, size_t old) {
    size_t length = old + (size_t)tag_space(art->size);
    unsigned char *tag = calloc(1, length);
    if (!tag)
        return -1;
    memcpy(tag, "ID3\x04", 4);
    synchsafe(tag + 6, length - 10);
    unsigned char *at = tag + 10;
    const char *title = y2_json_text(a->reply, "media.metadata.title");
    const char *author = y2_json_text(a->reply, "media.metadata.authorName");
    if (!*author)
        author = y2_json_text(y2_json_first(y2_json_at(a->reply, "media.metadata.authors")), "name");
    const char *chapter = y2_json_text(file, "metaTags.tagTitle");
    char track[32], label[64];
    int64_t index = y2_json_number(file, "index");
    snprintf(track, sizeof(track), "%" PRId64, index);
    snprintf(label, sizeof(label), "Part %s", track);
    text_frame(&at, "TALB", title);
    text_frame(&at, "TPE1", author);
    text_frame(&at, "TPE2", author);
    text_frame(&at, "TIT2", *chapter ? chapter : a->progress.parts == 1 ? title : label);
    text_frame(&at, "TRCK", track);
    // Let the desktop repair utility reuse the padding on subsequent edits.
    char marker[48];
    static const char key[] = "Y2 Sync tag bytes";
    snprintf(marker, sizeof(marker), "%s:%zu", key, length - old);
    unsigned char *description = at + 11;
    text_frame(&at, "TXXX", marker);
    description[sizeof(key) - 1] = 0;
    if (art->size) {
        const char *mime = art->data[1] == 'P' ? "image/png" : "image/jpeg";
        size_t n = strlen(mime);
        memcpy(at, "APIC", 4);
        synchsafe(at + 4, n + 4 + art->size);
        memcpy(at + 11, mime, n);
        at[12 + n] = 3; // Front cover, empty description
        memcpy(at + 14 + n, art->data, art->size);
    }
    int result = y2_music_write(out, tag, length);
    free(tag);
    return result;
}

static bool audio_start(const unsigned char *p, size_t size) {
    return size >= 3 && p[0] == 255 && (p[1] & 230U) == 226U && (p[2] & 12U) != 12U;
}

// Use bounded HTTP ranges since y2_request buffers its answer. Never append a
// full-body response to an earlier range or commit a short transfer.
int tagged_download(App *a, const char *url, const char *auth, const char *path, const y2_json *file,
                    const Picture *art) {
    int64_t size = a->progress.size;
    int64_t extra = tag_space(art->size);
    if (size > INT64_MAX - extra)
        return -1;
    int64_t offset = 0;
    size_t skip = 0;
    unsigned char prefix[3] = {0};
    size_t checked = 0;
    y2_music *out = NULL;
    int result = -1;
    while (offset < size && !atomic_load(&a->cancel)) {
        int64_t want = size - offset;
        if (want > 1048576)
            want = 1048576;
        char range[96], *data = NULL;
        snprintf(range, sizeof(range), "Range: bytes=%" PRId64 "-%" PRId64, offset, offset + want - 1);
        const char *headers[] = {auth, range, "Accept-Encoding: identity", NULL};
        size_t n = 0;
        int status = y2_request(a->p, url, &(y2_ask){.headers = headers}, &data, &n);
        if (!data || !((status == 206 && (int64_t)n == want) ||
                       (status == 200 && !offset && (int64_t)n == size))) {
            free(data);
            if (status != 200 && status != 206)
                result = status;
            else
                errno = EBADMSG;
            break;
        }
        if (!offset) {
            if (!old_tag((const unsigned char *)data, n, &skip) || (int64_t)skip >= size) {
                free(data);
                errno = EBADMSG;
                break;
            }
            out = y2_music_add(a->p, path, size + extra);
            if (!out || write_tag(out, a, file, art, skip)) {
                free(data);
                break;
            }
        }
        size_t start = skip < n ? skip : n;
        skip -= start;
        if (n > start) {
            if (checked < sizeof(prefix)) {
                size_t take = sizeof(prefix) - checked;
                if (take > n - start)
                    take = n - start;
                memcpy(prefix + checked, data + start, take);
                checked += take;
                if (checked == sizeof(prefix) && !audio_start(prefix, checked)) {
                    free(data);
                    errno = EBADMSG;
                    break;
                }
            }
            if (y2_music_write(out, data + start, n - start)) {
                free(data);
                break;
            }
        }
        free(data);
        offset += (int64_t)n;
        a->progress.current = offset;
        a->progress.updated = y2_ms();
        publish_progress(a->progress);
    }
    if (checked == sizeof(prefix) && offset == size && !atomic_load(&a->cancel))
        return y2_music_keep(out) ? -1 : 200;
    if (out)
        y2_music_drop(out);
    return result;
}
