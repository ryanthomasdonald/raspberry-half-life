/*
 * input_script.c - input.h backend for tests on a PC: a scripted keyboard
 * and mouse instead of real ones.
 *
 * RHL_FAKE_INPUT="60 move -300 40; 70 btn 272 1; 75 btn 272 0; 200 key 17 1"
 *
 * Each step has the frame it happens at (frames are counted by the calls
 * that find nothing left to read, one a frame), then: "key CODE 1|0|2"
 * (Linux KEY_* code; down, up, repeat), "btn CODE 1|0" (272 left, 273
 * right, 274 middle), "move DX DY" or "wheel N". In order of frames.
 */
#include "input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *next;
static int frame;
static float moved_x, moved_y;

int ri_init(void)
{
    next = getenv("RHL_FAKE_INPUT");
    return 0;
}

int ri_device_count(void)
{
    return next ? 1 : 0;
}

int ri_poll(ri_event *ev)
{
    int at, a = 0, b = 0;
    char what[16];

    while (next && sscanf(next, "%d %15s %d %d", &at, what, &a, &b) >= 3 && at <= frame) {
        next = strchr(next, ';');
        if (next)
            next++;
        memset(ev, 0, sizeof(*ev));
        if (!strcmp(what, "key")) {
            ev->type = b == 1 ? RI_KEY_DOWN : b == 2 ? RI_KEY_REPEAT : RI_KEY_UP;
            ev->code = a;
            ev->value = b;
        } else if (!strcmp(what, "btn")) {
            ev->type = RI_MOUSE_BUTTON;
            ev->code = a;
            ev->value = b;
        } else if (!strcmp(what, "move")) {
            ev->type = RI_MOUSE_MOTION;
            ev->dx = a;
            ev->dy = b;
            moved_x += a;
            moved_y += b;
        } else if (!strcmp(what, "wheel")) {
            ev->type = RI_MOUSE_WHEEL;
            ev->value = a;
        } else
            continue;
        return 1;
    }
    frame++;
    return 0;
}

/* (a script moves in whole frames) */
void ri_motion(float *dx, float *dy)
{
    *dx = moved_x;
    *dy = moved_y;
    moved_x = moved_y = 0;
}

int ri_mouse_hz(void)
{
    return 0;
}

void ri_shutdown(void)
{
    next = NULL;
}
