// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS 12
typedef struct {
    char id[101];
    bool wanted;
    unsigned generation;
    uint32_t *small, *large;
} Cover;
static Cover cache[SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t decoder = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static int next;
static atomic_int revision;
static bool stop;

static char *image_data(App *a, const char *id, size_t *size) {
    char url[512], header[4140], *data = NULL;
    // Ask Audiobookshelf to resize and convert before sending to the PNG/JPEG-only SDK.
    snprintf(url, sizeof(url), "%s/api/items/%.100s/cover?format=jpeg&width=384", a->account.url, id);
    snprintf(header, sizeof(header), "Authorization: Bearer %s", a->account.token);
    const char *headers[] = {header, "Accept: image/jpeg, image/png", NULL};
    int status = y2_request(a->p, url, &(y2_ask){.headers = headers}, &data, size);
    if (status != 200 || !data || *size > 4194304 || *size < 8 ||
        (memcmp(data, "\x89PNG\r\n\x1a\n", 8) && memcmp(data, "\xff\xd8\xff", 3))) {
        free(data);
        return NULL;
    }
    return data;
}

static uint32_t *decode_image(const char *bytes, size_t size, int *w, int *h) {
    // Limit peak memory and serialize the SDK's image decoder.
    pthread_mutex_lock(&decoder);
    uint32_t *pixels = y2_picture(bytes, size, w, h);
    pthread_mutex_unlock(&decoder);
    return pixels;
}

Picture fetch_picture(App *a, const char *id) {
    size_t size = 0;
    char *data = image_data(a, id, &size);
    int w, h;
    uint32_t *pixels = data ? decode_image(data, size, &w, &h) : NULL;
    if (!pixels) {
        free(data);
        return (Picture){0};
    }
    free(pixels);
    return (Picture){data, size};
}

void save_picture(App *a, const Picture *art, const char *folder) {
    const char *data = art->data;
    size_t size = art->size;
    if (data && !atomic_load(&a->cancel)) {
        char path[224];
        snprintf(path, sizeof(path), "%s/cover.%s", folder, data[1] == 'P' ? "png" : "jpg");
        y2_music *file = y2_music_add(a->p, path, (int64_t)size);
        if (file) {
            if (y2_music_write(file, data, size) || atomic_load(&a->cancel))
                y2_music_drop(file);
            else
                (void)y2_music_keep(file);
        }
    }
}

static void *loader(void *context) {
    App local = {.p = context};
    pthread_mutex_lock(&lock);
    while (!stop) {
        int i = 0;
        while (i < SLOTS && !cache[i].wanted)
            i++;
        if (i == SLOTS) {
            pthread_cond_wait(&wake, &lock);
            continue;
        }
        Cover *slot = cache + i;
        slot->wanted = false;
        Cover copy = *slot;
        pthread_mutex_unlock(&lock);
        snapshot(&local);
        size_t size = 0;
        char *data = *local.account.token ? image_data(&local, copy.id, &size) : NULL;
        explicit_bzero(&local.account, sizeof(local.account));
        int w = 0, h = 0;
        uint32_t *pixels = data ? decode_image(data, size, &w, &h) : NULL;
        free(data);
        uint32_t *small = pixels ? y2_resize(pixels, w, h, 52, 52) : NULL;
        uint32_t *large = pixels ? y2_resize(pixels, w, h, 152, 152) : NULL;
        free(pixels);
        pthread_mutex_lock(&lock);
        if (copy.generation == slot->generation) {
            slot->small = small;
            slot->large = large;
            atomic_fetch_add(&revision, 1);
        } else {
            free(small);
            free(large);
        }
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void clear(Cover *slot) {
    free(slot->small);
    free(slot->large);
    *slot = (Cover){.generation = slot->generation + 1};
}

void art_reset(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < SLOTS; i++)
        clear(&cache[i]);
    pthread_mutex_unlock(&lock);
}

bool art_start(y2_program *p) {
    return !pthread_create(&thread, NULL, loader, p);
}
void art_stop(void) {
    pthread_mutex_lock(&lock);
    stop = true;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    art_reset();
}
int art_version(void) {
    return atomic_load(&revision);
}

bool draw_cover(y2_program *p, const char *id, int x, int y, int side) {
    if (!valid_id(id))
        return false;
    pthread_mutex_lock(&lock);
    int i = 0;
    while (i < SLOTS && strcmp(cache[i].id, id))
        i++;
    if (i == SLOTS) {
        i = next;
        next = (next + 1) % SLOTS;
        clear(&cache[i]);
        snprintf(cache[i].id, sizeof(cache[i].id), "%s", id);
        cache[i].wanted = true;
        pthread_cond_signal(&wake);
    }
    const uint32_t *pixels = side == 52 ? cache[i].small : cache[i].large;
    bool found = pixels != NULL;
    if (found)
        y2_image(p, x, y, side, side, pixels);
    pthread_mutex_unlock(&lock);
    if (!found) {
        y2_fill(p, x, y, side, side, 0x26374f);
        int mid = x + side / 2;
        y2_fill(p, mid - side / 4, y + side / 4, side / 4 - 1, side / 2, 0xf5c47c);
        y2_fill(p, mid + 1, y + side / 4, side / 4 - 1, side / 2, 0xffe1aa);
    }
    return found;
}
