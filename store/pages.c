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

static const char *row_note(State state, const char *note) {
    if (state == SAVED)
        note = "Downloaded";
    if (state == ACTIVE)
        note = "Downloading";
    if (state == WAITING)
        note = "Queued";
    if (state == FAILED)
        note = "Download failed";
    return note;
}

static void centered(y2_program *p, int y, const char *label, uint32_t color, y2_size size) {
    int width = y2_text_width(label, size);
    clipped(width > 448 ? 16 : (480 - width) / 2, y, 448, label, color, size, p);
}

typedef struct {
    int from, target, seen;
    int64_t start, next;
} Glide;

static int position_at(const Glide *g, int64_t now) {
    int64_t remaining = 150 - (now - g->start);
    if (remaining <= 0 || g->from == g->target)
        return g->target;
    return g->target + (int)((g->from - g->target) * remaining * remaining / (150 * 150));
}

static void retarget(Glide *g, int before, int at, int last) {
    int64_t now = y2_ms();
    int from = position_at(g, now);
    int target = at * COVER_STEP;
    // Skip non-book actions and bound visual lag during rapid scrolling.
    if (!before || !at || before >= last || at >= last)
        from = target;
    else if (from < target - 2 * COVER_STEP)
        from = target - 2 * COVER_STEP;
    else if (from > target + 2 * COVER_STEP)
        from = target + 2 * COVER_STEP;
    g->from = from;
    g->target = target;
    g->start = now;
    g->seen = -1;
}

static void draw_flow(y2_program *p, const char *const *ids, int last, int pos) {
    int mid = (pos + COVER_STEP / 2) / COVER_STEP;
    if (pos == mid * COVER_STEP) {
        y2_fill(p, 162, 52, 156, 156, y2_style.accent);
        draw_cover(p, ids[mid], 164, 54, 152);
    } else
        flow_cover(p, ids[mid], mid * COVER_STEP - pos);
    for (int d = 1; d <= 3; d++) {
        if (mid > d)
            flow_cover(p, ids[mid - d], (mid - d) * COVER_STEP - pos);
        if (mid + d < last)
            flow_cover(p, ids[mid + d], (mid + d) * COVER_STEP - pos);
    }
}

static void draw_rows(y2_program *p, const char *title, const y2_item *rows, const char *const *ids,
                      int count, int last, int at, int pos) {
    char position[32];
    snprintf(position, sizeof(position), "%d / %d", at, last - 1);
    bool book = at > 0 && at < last;
    heading(p, title, book ? position : NULL);
    if (book) {
        draw_flow(p, ids, last, pos);
        centered(p, 218, rows[at].label, y2_style.text, Y2_NORMAL);
        centered(p, 260, row_note(state_for(ids[at]), rows[at].note), y2_style.dim, Y2_SMALL);
    } else {
        panel(p, 94, 72, true);
        centered(p, 110, rows[at].label, y2_style.on_accent, Y2_NORMAL);
        y2_present(p);
        return;
    }
    y2_fill(p, 18, 302, 444, 1, 0x314359);
    char hint[56] = "Select: details";
    if (at == 1)
        snprintf(hint, sizeof(hint), "Wheel back: %s", rows[0].label);
    else if (at + 1 == last && last < count)
        snprintf(hint, sizeof(hint), "Wheel on: %s", rows[last].label);
    y2_text_sized(p, 18, 316, hint, y2_style.accent, Y2_SMALL);
    y2_text_sized(p, 316, 316, "Play: queue", y2_style.dim, Y2_SMALL);
    y2_present(p);
}

static int move_selection(y2_event e, int at, int count, int64_t *down) {
    if (e.button == Y2_WHEEL_ON && at + 1 < count)
        at++;
    if (e.button == Y2_WHEEL_BACK && at > 0)
        at--;
    if (e.button == Y2_PREVIOUS)
        at = at > 5 ? at - 5 : 0;
    if (e.button == Y2_NEXT)
        at = at + 5 < count ? at + 5 : count - 1;
    if (e.button == Y2_SELECT)
        *down = y2_ms();
    return at;
}

// Let input interrupt every frame. Skip missed deadlines instead of replaying frames.
static int render_browser(y2_program *p, const char *title, const y2_item *rows, const char *const *ids,
                          int count, int last, int at, Glide *g) {
    if (!y2_lit(p))
        return 100;
    int64_t now = y2_ms();
    int version = art_version() + queue_version();
    if (g->from == g->target && g->seen == version)
        return 100;
    if (now >= g->next) {
        int pos = position_at(g, now);
        draw_rows(p, title, rows, ids, count, last, at, pos);
        g->seen = version;
        g->next = now + 17;
        if (pos == g->target) {
            g->from = pos;
            return 100;
        }
    }
    int64_t wait = g->next - y2_ms();
    return wait > 0 ? (int)wait : 0;
}

int book_rows(App *a, const char *title, const y2_item *rows, const char *const *ids, int count,
              int last, int at) {
    Glide glide = {.from = at * COVER_STEP, .target = at * COVER_STEP, .seen = -1};
    int64_t down = -1;
    for (;;) {
        int delay = render_browser(a->p, title, rows, ids, count, last, at, &glide);
        y2_event e = y2_wait(a->p, delay);
        if (e.kind == Y2_END)
            return Y2_MUST_END;
        if (e.kind == Y2_REDRAW)
            glide.seen = -1;
        if (e.kind == Y2_RELEASED && e.button == Y2_BACK)
            return Y2_WENT_BACK;
        if (e.kind == Y2_RELEASED && e.button == Y2_SELECT && down >= 0)
            return at;
        if (e.kind == Y2_PRESSED) {
            int before = at;
            at = move_selection(e, at, count, &down);
            if (at != before)
                retarget(&glide, before, at, last);
        }
        if ((e.kind == Y2_PRESSED && e.button == Y2_PLAY) || (down >= 0 && y2_ms() - down >= 650)) {
            queue_page(a);
            if (a->end)
                return Y2_MUST_END;
            down = -1;
            glide.seen = -1;
        }
    }
}

static void draw_details(App *a, State state, bool allowed) {
    y2_program *p = a->p;
    char parts[40];
    snprintf(parts, sizeof(parts), "%d audio %s", a->length, a->length == 1 ? "file" : "files");
    heading(p, "Book details", parts);
    draw_cover(p, a->book.id, 18, 66, 152);
    const char *title = a->book.title;
    size_t split = y2_text_fit(title, 274, Y2_NORMAL);
    if (split && split < strlen(title)) {
        char line[sizeof(a->book.title)];
        memcpy(line, title, split);
        line[split] = 0;
        y2_text(p, 186, 60, line, y2_style.text);
        title += split;
    }
    clipped(186, 95, 274, title, y2_style.text, Y2_NORMAL, p);
    clipped(186, 137, 274, a->book.author, y2_style.dim, Y2_SMALL, p);
    y2_text_sized(p, 186, 181, !strcmp(a->account.storage, "sd") ? "SD card" : "Internal storage",
                  y2_style.accent, Y2_SMALL);
    panel(p, 240, 60, true);
    const char *action = state == FAILED ? "Retry download" : "Add to queue";
    centered(p, 251, allowed ? action : row_note(state, ""), y2_style.on_accent, Y2_NORMAL);
    centered(p, 316, "Back: browse    ·    Play: queue", y2_style.dim, Y2_SMALL);
    y2_present(p);
}

bool details(App *a) {
    y2_program *p = a->p;
    int seen = -1;
    while (!a->end) {
        int version = art_version() + queue_version();
        State state = a->downloaded ? SAVED : state_for(a->book.id);
        bool allowed = state == ABSENT || state == FAILED;
        if (seen != version && y2_lit(p)) {
            draw_details(a, state, allowed);
            seen = version;
        }
        y2_event e = y2_wait(p, 250);
        if (e.kind == Y2_END)
            a->end = true;
        if (e.kind == Y2_REDRAW)
            seen = -1;
        if (e.kind == Y2_RELEASED && e.button == Y2_BACK)
            return false;
        if (e.kind != Y2_PRESSED)
            continue;
        if (e.button == Y2_SELECT && allowed)
            return true;
        if (e.button == Y2_PLAY || e.button == Y2_SELECT) {
            queue_page(a);
            seen = -1;
        }
    }
    return false;
}
