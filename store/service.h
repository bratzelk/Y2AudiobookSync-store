// SPDX-License-Identifier: MIT
#pragma once
#include "shelf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
y2_json *request(App *a, const char *route, const y2_ask *ask, int *status);
y2_json *api(App *a, const char *route, const char *body);
bool valid_key(const char *key);
char *quote(char *out, const char *text);
bool allocate_parts(App *a, const y2_json *list);
void label(char *out, const char *text);
