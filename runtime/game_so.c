/* The precompiled player (`gba-port --build-player`): the game's generated code is not linked in, it is `game.so` in the folder of the
   program, compiled by TinyCC from the person's ROM. Its rt_entry, rt_dispatch and rt_known have other names (see port.rs), and it
   takes the rest of the runtime from this program (-rdynamic). Only with -DRT_GAME_SO; Android has its own version of this. */
#include "gba_rt.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void (*so_entry)(Cpu *);
static void (*so_dispatch)(Cpu *, u32);
static int (*so_known)(u32);

/* 1 = loaded; otherwise it says why on stderr */
int game_so_load(void) {
    char path[4096 + 16];
    ssize_t n = readlink("/proc/self/exe", path, 4096);
    char *slash;
    void *h;
    if (so_entry) return 1;
    if (n <= 0) { perror("/proc/self/exe"); return 0; }
    path[n] = 0;
    slash = strrchr(path, '/');
    strcpy(slash ? slash + 1 : path, "game.so");
    h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "%s\n", dlerror()); return 0; }
    *(void **)&so_dispatch = dlsym(h, "gen_dispatch");
    *(void **)&so_known = dlsym(h, "gen_known");
    *(void **)&so_entry = dlsym(h, "gen_entry");
    if (so_entry && so_dispatch && so_known) return 1;
    fprintf(stderr, "%s: not a game\n", path);
    so_entry = NULL;
    return 0;
}

void rt_entry(Cpu *c) { so_entry(c); }
void rt_dispatch(Cpu *c, u32 t) { so_dispatch(c, t); }
int rt_known(u32 t) { return so_known(t); }
