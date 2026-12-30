// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int answer(App *a, int choice) {
    if (choice == Y2_MUST_END)
        a->end = true;
    return choice;
}

static void message(App *a, const char *title, const char *text) {
    if (!a->end)
        answer(a, y2_message(a->p, title, text));
}

typedef struct {
    App *app;
    void (*task)(App *);
} Job;
static void *work(void *data) {
    Job *job = data;
    job->task(job->app);
    atomic_store(&job->app->done, true);
    return NULL;
}

// Only the input thread touches the display. Read task results after joining.
static bool run(App *a, void (*task)(App *), const char *label) {
    Job job = {a, task};
    pthread_t thread;
    a->error = NULL;
    atomic_store(&a->cancel, false);
    atomic_store(&a->done, false);
    if (pthread_create(&thread, NULL, work, &job)) {
        message(a, "Unavailable", "Cannot start worker. Reopen the app.");
        return false;
    }
    bool shown = false;
    while (!atomic_load(&a->done)) {
        if (!shown && y2_lit(a->p)) {
            y2_working(a->p, label, -1);
            shown = true;
        }
        y2_event e = y2_wait(a->p, 40);
        if (e.kind == Y2_REDRAW)
            shown = false;
        if (e.kind == Y2_END)
            a->end = true;
        if (a->end) {
            atomic_store(&a->cancel, true);
            break;
        }
    }
    pthread_join(thread, NULL);
    if (a->error)
        message(a, "Audiobookshelf Sync", a->error);
    return !a->end && !a->error;
}

static void choose(App *a) {
    if (pending()) {
        message(a, "Storage", "Finish downloads before changing storage.");
        return;
    }
    if (!run(a, locations, "Checking storage"))
        return;
    char notes[2][40];
    y2_item items[2];
    int start = 0;
    for (int i = 0; i < a->count; i++) {
        y2_storage *s = &a->places[i];
        char size[24];
        y2_size_text(s->free, size, sizeof(size));
        snprintf(notes[i], sizeof(notes[i]), "%s free", size);
        items[i] = (y2_item){s->name, s->problem ? "Unavailable" : notes[i]};
        if (!strcmp(s->id, a->account.storage))
            start = i;
    }
    int at = answer(a, y2_menu(a->p, "Save books to", items, a->count, start));
    if (at < 0)
        return;
    if (a->places[at].problem) {
        message(a, "Storage", a->places[at].problem);
        return;
    }
    if (strcmp(a->account.storage, a->places[at].id))
        clear_history();
    snprintf(a->account.storage, sizeof(a->account.storage), "%s", a->places[at].id);
    run(a, persist, "Saving choice");
}

// Encode the printable keyboard input for JSON, including quotes and backslashes.
static char *quote(char *out, const char *text) {
    *out++ = '"';
    for (; *text; text++) {
        if (*text == '"' || *text == '\\')
            *out++ = '\\';
        *out++ = *text;
    }
    *out++ = '"';
    *out = 0;
    return out;
}

static bool credentials(App *a, Credentials *c) {
    const y2_item methods[] = {
        {"Username and password", NULL}, {"API key", NULL}, {"Connect with phone", "QR"}};
    int method = answer(a, y2_menu(a->p, "Sign in", methods, 3, 0));
    if (method < 0)
        return false;
    if (method == 2)
        return phone_setup(a, c);
    c->key = method == 1;
    if (answer(a, y2_enter_text(a->p, "Server (HTTPS)", c->address, sizeof(c->address))) < 0)
        return false;
    if (!c->key &&
        (answer(a, y2_enter_text(a->p, "Username", c->user, sizeof(c->user))) < 0 || !*c->user))
        return false;
    return answer(a, enter_secret(a->p, c->key ? "API key" : "Password", c->secret,
                                  sizeof(c->secret))) >= 0 &&
           *c->secret;
}

static void connect_server(App *a) {
    Credentials c = {0};
    char body[2 * (sizeof(c.user) + sizeof(c.secret)) + 64] = {0};
    if (!credentials(a, &c))
        goto clear;
    size_t n = strlen(c.address);
    while (n && c.address[n - 1] == '/')
        c.address[--n] = 0;
    if (!n || (strstr(c.address, "://") && strncmp(c.address, "https://", 8))) {
        message(a, "Server", "Enter the HTTPS host and optional path.");
        goto clear;
    }
    snprintf(a->account.url, sizeof(a->account.url), "%s%s",
             !strncmp(c.address, "https://", 8) ? "" : "https://", c.address);
    if (c.key)
        memcpy(a->account.token, c.secret, sizeof(c.secret));
    else {
        static const char start[] = "{\"username\":", separator[] = ",\"password\":";
        memcpy(body, start, sizeof(start));
        char *end = quote(body + sizeof(start) - 1, c.user);
        memcpy(end, separator, sizeof(separator));
        *quote(end + sizeof(separator) - 1, c.secret) = '}';
        a->login = body;
    }
    if (!run(a, authenticate, "Checking account")) {
        explicit_bzero(a->account.token, sizeof(a->account.token));
        explicit_bzero(a->account.refresh, sizeof(a->account.refresh));
        explicit_bzero(a->account.url, sizeof(a->account.url));
    }
    a->login = NULL;
clear:
    explicit_bzero(&c, sizeof(c));
    explicit_bzero(body, sizeof(body));
}

static y2_json *get(App *a, const char *route) {
    a->route = route;
    a->reply = NULL;
    bool ok = run(a, fetch, "Loading library");
    y2_json *reply = a->reply;
    a->reply = NULL;
    if (!ok) {
        y2_json_free(reply);
        return NULL;
    }
    return reply;
}

static void book(App *a, const char *id) {
    if (!valid_id(id)) {
        message(a, "Book", "Invalid book ID.");
        return;
    }
    char route[160];
    snprintf(route, sizeof(route), "/api/items/%s?expanded=1", id);
    y2_json *item = get(a, route);
    if (!item)
        return;
    if (strcmp(y2_json_text(item, "id"), id)) {
        message(a, "Book", "The server returned another book.");
        y2_json_free(item);
        return;
    }
    if (!*a->account.storage)
        choose(a);
    a->downloaded = false;
    if (*a->account.storage && !a->end && !pending() && state_for(id) == ABSENT) {
        a->reply = item;
        run(a, check_book, "Checking downloads");
        a->reply = NULL;
    }
    if (*a->account.storage && !a->end && details(a, item) &&
        !enqueue(id, y2_json_text(item, "media.metadata.title")))
        message(a, "Queue", "Already queued or queue full.");
    y2_json_free(item);
}

static void books(App *a, const char *library, const char *title) {
    if (!valid_id(library)) {
        message(a, "Library", "Invalid library ID.");
        return;
    }
    int page = 0;
    char query[128] = "";
    while (!a->end) {
        char route[640];
        if (*query) {
            char *coded = y2_url_text(query);
            if (!coded)
                return;
            snprintf(route, sizeof(route), "/api/libraries/%s/search?q=%s", library, coded);
            free(coded);
        } else
            snprintf(route, sizeof(route),
                     "/api/libraries/%s/items?limit=50&page=%d&sort=media.metadata.title", library,
                     page);
        y2_json *reply = get(a, route);
        if (!reply)
            return;
        y2_item rows[53] = {{*query ? "Clear search" : "Search", NULL}};
        const char *ids[51];
        int count = 1;
        const y2_json *list = y2_json_at(reply, *query ? "book" : "results");
        for (const y2_json *r = y2_json_first(list); r && count <= 50; r = y2_json_next(r)) {
            const y2_json *b = *query ? y2_json_at(r, "libraryItem") : r;
            ids[count] = y2_json_text(b, "id");
            rows[count++] = (y2_item){y2_json_text(b, "media.metadata.title"),
                                      y2_json_text(b, "media.metadata.authorName")};
        }
        int last = count, next = -1;
        if (!*query && last > 1 && (page + 1LL) * 50 < y2_json_number(reply, "total")) {
            next = count;
            rows[count++].label = "Next page";
        }
        if (!*query && page > 0)
            rows[count++].label = "Previous page";
        if (last == 1)
            message(a, "Books", "No books found.");
        int at = 0;
        while (!a->end) {
            at = answer(a, book_rows(a, title, rows, ids, count, last, at));
            if (at < 0)
                break;
            if (at == 0) {
                if (*query)
                    *query = 0;
                else if (answer(a, y2_enter_text(a->p, "Search books", query, sizeof(query))) < 0)
                    *query = 0;
                page = 0;
                break;
            }
            if (at >= last) {
                page += at == next ? 1 : -1;
                break;
            }
            book(a, ids[at]);
        }
        y2_json_free(reply);
        if (at < 0)
            return;
    }
}

static void browse(App *a) {
    y2_json *reply = get(a, "/api/libraries");
    if (!reply)
        return;
    y2_item rows[128];
    const char *ids[128];
    int count = 0, at = 0;
    for (const y2_json *l = y2_json_first(y2_json_at(reply, "libraries")); l && count < 128;
         l = y2_json_next(l)) {
        if (strcmp(y2_json_text(l, "mediaType"), "book"))
            continue;
        ids[count] = y2_json_text(l, "id");
        rows[count++] = (y2_item){y2_json_text(l, "name"), NULL};
    }
    if (!count)
        message(a, "Libraries", "No book libraries available.");
    while (count && !a->end) {
        at = answer(a, y2_menu(a->p, "Book libraries", rows, count, at));
        if (at < 0)
            break;
        books(a, ids[at], rows[at].label);
    }
    y2_json_free(reply);
}

int main(void) {
    App a = {.p = y2_open()};
    if (!a.p)
        return 1;
    y2_style = (y2_look){0x101927, 0xfaf7ef, 0xb0bfd4, 0xffbd73, 0x201709};
    if (!queue_start(a.p)) {
        y2_close(a.p);
        return 1;
    }
    if (!art_start(a.p)) {
        queue_stop();
        y2_close(a.p);
        return 1;
    }
    run(&a, restore, "Opening Audiobookshelf");
    for (int at = 0; !a.end;) {
        bool known = *a.account.token != 0;
        const char *target = !*a.account.storage                ? "Choose"
                             : !strcmp(a.account.storage, "sd") ? "SD card"
                                                                : "Internal";
        y2_item rows[] = {{known ? "Browse libraries" : "Sign in", NULL},
                          {"Save books to", target},
                          {"Offline listening", NULL},
                          {"Download queue", pending() ? "Active" : NULL},
                          {"Forget account", NULL}};
        at = answer(&a, y2_menu(a.p, "Audiobookshelf Sync", rows, known ? 5 : 3, at));
        if (at == Y2_WENT_BACK && pending()) {
            queue_page(&a);
            at = 0;
            continue;
        }
        if (at < 0)
            break;
        if (at == 0) {
            if (known)
                browse(&a);
            else
                connect_server(&a);
        }
        if (at == 1)
            choose(&a);
        if (at == 2)
            message(&a, "Offline listening",
                    "Choose a book and add it to the queue. Keep browsing while it downloads. Press "
                    "Play in the book list to see progress. Select an active book to stop it.\n\nExit "
                    "before removing the SD card. Listen in Reborn.");
        if (at == 3)
            queue_page(&a);
        if (at == 4) {
            if (pending()) {
                message(&a, "Downloads", "Finish downloads before signing out.");
                continue;
            }
            if (answer(&a, y2_confirm(a.p, "Forget account",
                                      "Clear credentials on this player? Downloads stay.", "Forget")) ==
                1) {
                art_reset();
                clear_history();
                run(&a, forget, "Signing out");
                at = 0;
            }
        }
    }
    queue_stop();
    art_stop();
    explicit_bzero(&a.account, sizeof(a.account));
    y2_close(a.p);
    return 0;
}
