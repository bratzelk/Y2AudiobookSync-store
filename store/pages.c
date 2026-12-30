// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <stdio.h>
#include <string.h>

void clipped(int x, int y, int width, const char *text, uint32_t color, y2_size size, y2_program *p) {
    size_t len = strnlen(text, 240);
    while (len && ((unsigned char)text[len] & 192U) == 128U)
        len--;
    char cut[244] = {0};
    memcpy(cut, text, len);
    if (text[len] || y2_text_width(cut, size) > width) {
        size_t bytes = y2_text_fit(cut, width - 30, size);
        if (bytes > len)
            bytes = len;
        memcpy(cut + bytes, "…", 4);
    }
    y2_text_sized(p, x, y, cut, color, size);
}

static void draw_rows(y2_program *p, const char *title, const y2_item *rows, const char *const *ids,
                      int count, int last, int at) {
    y2_fill(p, 0, 0, 480, 360, y2_style.background);
    clipped(16, 8, 305, title, y2_style.text, Y2_NORMAL, p);
    y2_text_sized(p, 336, 15, "Play: queue", y2_style.accent, Y2_SMALL);
    int first = at > 3 ? at - 3 : 0;
    for (int i = first; i < count && i < first + 4; i++) {
        int y = 54 + (i - first) * 75;
        uint32_t ink = i == at ? y2_style.on_accent : y2_style.text;
        if (i == at)
            y2_fill(p, 8, y, 464, 70, y2_style.accent);
        if (i > 0 && i < last) {
            draw_cover(p, ids[i], 18, y + 9, 52);
            clipped(82, y + 2, 378, rows[i].label, ink, Y2_NORMAL, p);
            State state = state_for(ids[i]);
            const char *note = rows[i].note;
            if (state == SAVED)
                note = "Downloaded";
            if (state == ACTIVE)
                note = "Downloading";
            if (state == WAITING)
                note = "Queued";
            if (state == FAILED)
                note = "Download failed";
            clipped(82, y + 37, 378, note, i == at ? ink : y2_style.dim, Y2_SMALL, p);
        } else
            clipped(18, y + 15, 430, rows[i].label, ink, Y2_NORMAL, p);
    }
    y2_present(p);
}

int book_rows(App *a, const char *title, const y2_item *rows, const char *const *ids, int count,
              int last, int at) {
    bool dirty = true;
    int seen = -1;
    int64_t down = -1;
    for (;;) {
        int version = art_version() + queue_version();
        if ((dirty || seen != version) && y2_lit(a->p)) {
            draw_rows(a->p, title, rows, ids, count, last, at);
            dirty = false;
            seen = version;
        }
        y2_event e = y2_wait(a->p, 100);
        if (e.kind == Y2_END)
            return Y2_MUST_END;
        if (e.kind == Y2_REDRAW)
            dirty = true;
        if (e.kind == Y2_RELEASED && e.button == Y2_BACK)
            return Y2_WENT_BACK;
        if (e.kind == Y2_RELEASED && e.button == Y2_SELECT && down >= 0)
            return at;
        if (e.kind == Y2_PRESSED) {
            if (e.button == Y2_WHEEL_ON && at + 1 < count)
                at++;
            if (e.button == Y2_WHEEL_BACK && at > 0)
                at--;
            if (e.button == Y2_SELECT)
                down = y2_ms();
            dirty = true;
        }
        if ((e.kind == Y2_PRESSED && e.button == Y2_PLAY) || (down >= 0 && y2_ms() - down >= 650)) {
            queue_page(a);
            if (a->end)
                return Y2_MUST_END;
            down = -1;
            dirty = true;
        }
    }
}

bool details(App *a, const y2_json *item) {
    y2_program *p = a->p;
    const char *id = y2_json_text(item, "id");
    bool add = false;
    while (!a->end) {
        State state = a->downloaded ? SAVED : state_for(id);
        bool allowed = state == ABSENT || state == FAILED;
        const char *action = state == ACTIVE    ? "Downloading"
                             : state == SAVED   ? "Downloaded"
                             : state == WAITING ? "Queued"
                             : state == FAILED  ? "Retry download"
                                                : "Add to queue";
        if (y2_lit(p)) {
            y2_fill(p, 0, 0, 480, 360, y2_style.background);
            draw_cover(p, id, 18, 20, 152);
            clipped(186, 32, 274, y2_json_text(item, "media.metadata.title"), y2_style.text, Y2_NORMAL,
                    p);
            clipped(186, 83, 274, y2_json_text(item, "media.metadata.authorName"), y2_style.dim,
                    Y2_SMALL, p);
            y2_text_sized(p, 186, 128,
                          !strcmp(a->account.storage, "sd") ? "SD card" : "Internal storage",
                          y2_style.accent, Y2_SMALL);
            y2_fill(p, 10, add ? 250 : 192, 460, 52, y2_style.accent);
            y2_text(p, 23, 198, "Back", add ? y2_style.text : y2_style.on_accent);
            y2_text(p, 23, 256, action, add ? y2_style.on_accent : y2_style.text);
            y2_text_sized(p, 20, 318, "Play: download queue", y2_style.dim, Y2_SMALL);
            y2_present(p);
        }
        y2_event e = y2_wait(p, 250);
        if (e.kind == Y2_END)
            a->end = true;
        if (e.kind == Y2_RELEASED && e.button == Y2_BACK)
            return false;
        if (e.kind != Y2_PRESSED)
            continue;
        if (e.button == Y2_WHEEL_ON)
            add = true;
        if (e.button == Y2_WHEEL_BACK)
            add = false;
        if (e.button == Y2_PLAY || (e.button == Y2_SELECT && add && !allowed))
            queue_page(a);
        else if (e.button == Y2_SELECT)
            return add;
    }
    return false;
}
