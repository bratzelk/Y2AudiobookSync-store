// SPDX-License-Identifier: MIT
#include "shelf.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The UI owns its own snapshot. Only workers take this lock. A concurrent
// 401 must reuse a rotated token instead of spending the refresh token twice.
static pthread_mutex_t rotation = PTHREAD_MUTEX_INITIALIZER;
static Account session;

void snapshot(App *a) {
    pthread_mutex_lock(&rotation);
    a->account = session;
    pthread_mutex_unlock(&rotation);
}

bool valid_id(const char *id) {
    return *id && strlen(id) <= 100 &&
           !id[strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")];
}

static bool valid_url(const char *url) {
    return !strncmp(url, "https://", 8) && url[8] && url[8] != '/' && !strpbrk(url, "@?# \\\t\r\n");
}

static bool valid_key(const char *key) {
    return *key && strlen(key) < sizeof(((Account *)0)->token) && !strpbrk(key, "\r\n ");
}

void restore(App *a) {
    size_t size = 0;
    char *bytes = y2_load(a->p, "account-v1", &size);
    if (bytes && size == sizeof(Account)) {
        Account copy;
        memcpy(&copy, bytes, size);
        copy.url[sizeof(copy.url) - 1] = copy.storage[sizeof(copy.storage) - 1] = 0;
        copy.token[sizeof(copy.token) - 1] = copy.refresh[sizeof(copy.refresh) - 1] = 0;
        if (valid_url(copy.url) && valid_key(copy.token) && (!*copy.refresh || valid_key(copy.refresh)))
            a->account = copy;
        if (!strcmp(copy.storage, "internal") || !strcmp(copy.storage, "sd"))
            memcpy(a->account.storage, copy.storage, sizeof(copy.storage));
        else
            *a->account.storage = 0;
        explicit_bzero(&copy, sizeof(copy));
    }
    if (bytes)
        explicit_bzero(bytes, size);
    free(bytes);
    session = a->account;
}

static void save(App *a) {
    if (y2_save(a->p, "account-v1", &a->account, sizeof(Account)))
        a->error = "Could not save changes. Check free space on the player.";
    else
        session = a->account;
}

void persist(App *a) {
    pthread_mutex_lock(&rotation);
    if (*session.token) {
        memcpy(a->account.token, session.token, sizeof(session.token));
        memcpy(a->account.refresh, session.refresh, sizeof(session.refresh));
    }
    save(a);
    pthread_mutex_unlock(&rotation);
}

void forget(App *a) {
    snapshot(a);
    Account old = a->account;
    explicit_bzero(&a->account, sizeof(a->account));
    pthread_mutex_lock(&rotation);
    save(a);
    pthread_mutex_unlock(&rotation);
    if (a->error)
        a->account = old;
    else if (*old.refresh) {
        char header[4140], url[360], *body = NULL;
        snprintf(header, sizeof(header), "x-refresh-token: %s", old.refresh);
        snprintf(url, sizeof(url), "%s/logout", old.url);
        const char *headers[] = {header, NULL};
        int status = y2_request(a->p, url, &(y2_ask){.method = "POST", .headers = headers}, &body, NULL);
        if (status < 200 || status >= 300)
            a->error = "Forgot account locally. Server sign-out failed.";
        free(body);
    }
    explicit_bzero(&old, sizeof(old));
}

static y2_json *request(App *a, const char *route, const y2_ask *ask, int *status) {
    char url[1600], *body = NULL;
    if (snprintf(url, sizeof(url), "%s%s", a->account.url, route) >= (int)sizeof(url)) {
        a->error = "Address too long.";
        return NULL;
    }
    *status = y2_request(a->p, url, ask, &body, NULL);
    y2_json *result = *status == 200 && body ? y2_json_read(body) : NULL;
    if (body)
        explicit_bzero(body, strlen(body));
    free(body);
    if (!result) {
        if (*status == 401 || *status == 403)
            a->error = "Access denied. Check the account or sign in again.";
        else if (*status < 0)
            a->error = "Check Wi-Fi, the HTTPS address and the server certificate.";
        else
            a->error = "Check the Audiobookshelf address including any server path.";
    }
    return result;
}

static bool tokens(App *a, const char *login) {
    char refresh[4140];
    snprintf(refresh, sizeof(refresh), "x-refresh-token: %s", a->account.refresh);
    const char *headers[] = {"Content-Type: application/json", login ? "x-return-tokens: true" : refresh,
                             NULL};
    y2_ask ask = {
        .method = "POST", .headers = headers, .data = login, .size = login ? strlen(login) : 0};
    int status = 0;
    y2_json *reply = request(a, login ? "/login" : "/auth/refresh", &ask, &status);
    if (!reply)
        return false;
    const char *access = y2_json_text(reply, "user.accessToken");
    const char *next = y2_json_text(reply, "user.refreshToken");
    if (!valid_key(access) || !valid_key(next))
        a->error = "Missing session tokens. Try an API key.";
    else {
        explicit_bzero(a->account.token, sizeof(a->account.token));
        explicit_bzero(a->account.refresh, sizeof(a->account.refresh));
        memcpy(a->account.token, access, strlen(access) + 1);
        memcpy(a->account.refresh, next, strlen(next) + 1);
    }
    y2_json_free(reply);
    return !a->error;
}

bool refresh_session(App *a) {
    if (!*a->account.refresh)
        return false;
    pthread_mutex_lock(&rotation);
    bool ok = *session.token && !strcmp(a->account.url, session.url);
    if (ok && strcmp(a->account.token, session.token))
        a->account = session;
    else if (ok) {
        ok = tokens(a, NULL);
        if (ok)
            save(a);
    }
    pthread_mutex_unlock(&rotation);
    return ok && !a->error;
}

void fetch(App *a) {
    if (!a->login && !a->authenticating)
        snapshot(a);
    for (int attempt = 0; attempt < 2; attempt++) {
        char auth[4140];
        snprintf(auth, sizeof(auth), "Authorization: Bearer %s", a->account.token);
        const char *headers[] = {auth, NULL};
        int status = 0;
        a->reply = request(a, a->route, &(y2_ask){.headers = headers}, &status);
        if (status != 401 || attempt || !*a->account.refresh)
            return;
        a->error = NULL;
        if (a->authenticating ? !tokens(a, NULL) : !refresh_session(a)) {
            if (!a->error)
                a->error = "Sign in again.";
            return;
        }
    }
}

void authenticate(App *a) {
    if (!valid_url(a->account.url))
        a->error = "Use an HTTPS server address without credentials or a query.";
    else if (a->login && !tokens(a, a->login))
        return;
    else if (!valid_key(a->account.token))
        a->error = "Enter a valid API key.";
    if (a->error)
        return;
    a->route = "/api/libraries";
    a->authenticating = true;
    fetch(a);
    a->authenticating = false;
    if (!a->error && !y2_json_at(a->reply, "libraries"))
        a->error = "No library list returned.";
    y2_json_free(a->reply);
    a->reply = NULL;
    if (!a->error)
        persist(a);
}
