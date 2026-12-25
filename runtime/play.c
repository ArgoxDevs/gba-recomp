/* Plays the recompiled game in a window (SDL2): video, keyboard and game controller, frame pacing at 59.7275 Hz.
     play <rom.gba> [--scale N] [--window WxH] [--fullscreen] [--nolimit]
   Keys (rebindable in the menu): arrows, X = A, Z = B, A = L, S = R, Enter = Start, Backspace = Select; Tab (held) = fast forward; F11 = full screen; R (held) or L3 = rewind; F1 or Esc = menu (language, video, audio, controls; Start+Back on a controller);
   F5 = save state, F8 = load state (slot 1..9 with the number keys; <rom>.sN; done at the next pass of the game's main loop);
   F12 = screenshot (shot-N.ppm); window close or Quit in the menu = quit. Controller: B/A = A/B, shoulders = L/R, Start, Back = Select, D-pad or left stick. */
#include "gba_sys.h"
#include <setjmp.h>
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rt_entry(Cpu *c); /* generated: calls the function at the entry of the ROM */

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static SDL_GameController *pad;
static SDL_AudioDeviceID audio;
static int limit = 1, shots, slot = 1;
static char state_base[512];
static Uint64 next_tick, freq;

void sys_report(void) {} /* only the headless runner reports */


#include "play_menu.h"
#if defined(__linux__) && !defined(__ANDROID__)
#define PLAY_LAUNCHER
#include "play_launcher.h"
#endif
#ifdef __ANDROID__
#include "play_touch.h"
#include "play_edit.h"

#ifdef __ANDROID__
/* Android: when the app goes to the background the OS may kill it at any time, so a state is saved first (<saves>/<rom>.auto) and a
   marker left beside it; the next start loads it if the marker is still there, so the player continues exactly where they left. A
   normal exit (menu, back) removes the marker. When the window loses focus (notifications, split screen) the game just pauses. */
static char auto_path[560], auto_marker[570];
static int focus_lost;   /* frames since the focus was lost: the "background" event comes ~400 ms later and must find the game running */
static int bg_save, bg_wait;   /* 1: ask for the state, 2: waiting for it to be written; frames spent waiting */

static void auto_clear(void) { if (auto_marker[0]) remove(auto_marker); }

/* Waits (the game is stopped) until the window is back in front and has the focus. */
static void wait_foreground(void) {
    if (audio) SDL_PauseAudioDevice(audio, 1);
    SDL_Event e;
    for (;;) {
        if (SDL_WaitEventTimeout(&e, 250)) {
            if (e.type == SDL_QUIT) exit(0);
            if (e.type == SDL_APP_TERMINATING) exit(0);
            if (e.type == SDL_APP_DIDENTERFOREGROUND || (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)) break;
        } else if (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) break;   /* a missed event must not leave it frozen */
    }
    if (audio) SDL_ClearQueuedAudio(audio);
    apu_n = 0;
    next_tick = 0; focus_lost = 0;
    memset(tfinger, 0, sizeof tfinger);
}

/* Called at the start of every frame while a save for the background is pending: lets the game run on until the main loop writes it. */
static int background_save(void) {
    if (!bg_save) return 0;
    if (++bg_wait > 180) {   /* no state point (intro, title): there is nothing to save, just wait for the way back */
        SDL_Log("gbaport: no state point reached, not saving");
        rt_state_req = 0;
        bg_save = 0; bg_wait = 0;
        wait_foreground();
        return 1;
    }
    if (bg_save == 1 && !rt_state_req) {
        snprintf(rt_state_path, sizeof rt_state_path, "%s", auto_path);
        rt_state_req = 1;
        bg_save = 2;
    } else if (bg_save == 2 && !rt_state_req) {
        bg_save = 0; bg_wait = 0;
        SDL_Log("gbaport: state result: %s", rt_state_msg ? rt_state_msg : "(none)");
        if (rt_state_msg && !strcmp(rt_state_msg, "state saved")) { FILE *m = fopen(auto_marker, "wb"); if (m) fclose(m); }
        rt_state_msg = NULL;
        wait_foreground();
    }
    return 1;
}
#endif
#define TOUCH_KEYS() touch_mask()
#define TOUCH_EVENT(e) touch_event(e)
#define TOUCH_REWIND() touch_rewind
#else
#define TOUCH_KEYS() 0u
#define TOUCH_EVENT(e) ((void)0)
#define TOUCH_REWIND() 0
#endif

static u32 key_state(void) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    u32 r = 0;
    for (int i = 0; i < 10; i++) {
        if (k[kb[i]]) r |= 1u << i;
        if (pad && SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)pb[i])) r |= 1u << i;
    }
    r |= TOUCH_KEYS();
    if (pad) {
        int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        r |= ax > 16000 ? 16 : 0; r |= ax < -16000 ? 32 : 0; r |= ay < -16000 ? 64 : 0; r |= ay > 16000 ? 128 : 0;
    }
    return r;
}

/* --main-shot FILE.ppm: writes the window as it was just presented (frame 900) and quits (tests of the video settings) */
static const char *main_shot_path;
static void main_shot(void) {
    int w, h;
    SDL_GetRendererOutputSize(ren, &w, &h);
    uint32_t *px = malloc((size_t)w * h * 4);
    if (px && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ARGB8888, px, w * 4) == 0) {
        FILE *f = fopen(main_shot_path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int i = 0; i < w * h; i++) { uint8_t q[3] = {(uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i]}; fwrite(q, 1, 3, f); }
            fclose(f);
        }
    }
    exit(0);
}

static void on_frame(u32 frame) {
    if (menu_shot_path && frame == 900) menu_shot();
#ifdef __ANDROID__
    if (background_save()) return;
#endif
#ifdef __ANDROID__
    SDL_RenderSetLogicalSize(ren, 0, 0); /* with a logical size the renderer maps the touches into it: the buttons need the real window */
#endif
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        TOUCH_EVENT(&e);
        if (e.type == SDL_QUIT) exit(0);
#ifdef __ANDROID__
        if (e.type == SDL_APP_WILLENTERBACKGROUND) { SDL_Log("gbaport: background, saving state to %s", auto_path); bg_save = 1; break; }   /* the rest of the events wait: the next poll would block */
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) focus_lost = 1;
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) focus_lost = 0;
#endif
#ifdef __ANDROID__
        if ((e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_AC_BACK) || touch_menu_req) { touch_menu_req = 0; if (menu_run()) exit(0); if (touch_edit_req) { touch_edit_req = 0; touch_edit_run(); } memset(tfinger, 0, sizeof tfinger); }
#endif
        if (e.type == SDL_KEYDOWN && (
#ifndef __ANDROID__
            e.key.keysym.sym == SDLK_ESCAPE ||
#endif
            e.key.keysym.sym == SDLK_F1)) { if (menu_run()) exit(0); }
        if (e.type == SDL_CONTROLLERBUTTONDOWN && pad && e.cbutton.button == SDL_CONTROLLER_BUTTON_START
            && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK)) { if (menu_run()) exit(0); }
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F11) {
            cfg.fullscreen = !cfg.fullscreen;
            SDL_SetWindowFullscreen(win, cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
            cfg_save();
        }
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym >= SDLK_1 && e.key.keysym.sym <= SDLK_9) {
            slot = e.key.keysym.sym - SDLK_0;
            char t[64]; snprintf(t, sizeof t, "gba-recomp - slot %d", slot); SDL_SetWindowTitle(win, t);
        }
        if (e.type == SDL_KEYDOWN && (e.key.keysym.sym == SDLK_F5 || e.key.keysym.sym == SDLK_F8) && !rt_state_req) {
            snprintf(rt_state_path, sizeof rt_state_path, "%s.s%d", state_base, slot);
            rt_state_req = e.key.keysym.sym == SDLK_F5 ? 1 : 2;
        }
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F12) {
            char name[64];
            snprintf(name, sizeof name, "shot-%d.ppm", ++shots);
            if (ppu_write_ppm(name)) printf("screenshot %s\n", name);
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad && e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) { SDL_GameControllerClose(pad); pad = NULL; }
    }
#ifdef __ANDROID__
    if (focus_lost && ++focus_lost > 45) { focus_lost = 0; wait_foreground(); }   /* focus gone but still in front (notifications, split screen): pause */
#endif
    if (rt_state_msg && !strcmp(rt_state_msg, "no more history")) rt_state_msg = NULL; /* holding R at the start of the history */
    if (rt_state_msg) {
        if (!strcmp(rt_state_msg, "state saved")) thumb_save(rt_state_path);
        char t[96]; snprintf(t, sizeof t, "gba-recomp - slot %d: %s", slot, rt_state_msg);
        SDL_SetWindowTitle(win, t); printf("slot %d: %s\n", slot, rt_state_msg); rt_state_msg = NULL;
    }
    /* sound: the samples of this frame go to the device; when it is far ahead (fast forward, a pause) they are dropped */
    if (audio) {
        if (SDL_GetQueuedAudioSize(audio) < 32768 * 4 / 5) {
            if (cfg.volume >= 100) SDL_QueueAudio(audio, apu_out, apu_n * 4);
            else {
                static short scaled[8192 * 2];
                int n = apu_n * 2 > 8192 * 2 ? 8192 * 2 : apu_n * 2;
                const short *src = (const short *)apu_out;
                for (int i = 0; i < n; i++) scaled[i] = (short)(src[i] * cfg.volume / 100);
                SDL_QueueAudio(audio, scaled, n * 2);
            }
        }
    }
    /* the device starts only when about four frames are queued, and stops again if it runs dry: without that cushion the
       device (which asks for 1024 samples at a time) outruns a queue that is refilled one frame at a time, and it crackles */
    if (audio) {
        static int primed;
        Uint32 queued = SDL_GetQueuedAudioSize(audio);
        if (!primed && queued >= 4 * 549 * 4) { SDL_PauseAudioDevice(audio, 0); primed = 1; }
        else if (primed && queued == 0) { SDL_PauseAudioDevice(audio, 1); primed = 0; }
    }
    apu_n = 0;
    /* rewind: a state every 3 frames while the game runs; holding R (or L3) goes back one step per frame */
    int rewinding = cfg.rewind && (SDL_GetKeyboardState(NULL)[SDL_SCANCODE_R] || (pad && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_LEFTSTICK)) || TOUCH_REWIND());
    if (cfg.rewind && !rt_state_req) {
        if (rewinding) rt_state_req = 4;
        else if (frame % 3 == 0) rt_state_req = 3;
    }
    if (rewinding) { rt_state_msg = NULL; if (audio) SDL_ClearQueuedAudio(audio); apu_n = 0; }
    sys_keys = key_state();
    if (rewinding && rt_rewind_steps() > 0) {
        /* a mark on the picture while going back (the picture of the game is not touched) */
        static uint8_t rgb[240 * 160 * 3]; static uint32_t px[240 * 160]; const uint32_t *view = frame_view();
        Canvas cv = {rgb, 240, 160};
        for (int i = 0; i < 240 * 160; i++) { uint32_t c = view[i]; rgb[i * 3] = (uint8_t)(c >> 16); rgb[i * 3 + 1] = (uint8_t)(c >> 8); rgb[i * 3 + 2] = (uint8_t)c; }
        cv_rect(&cv, 4, 4, 62, 13, 0x101028);
        ui_arrow(&cv, 8, 7, -1, UI_WARN); ui_arrow(&cv, 12, 7, -1, UI_WARN);
        text_draw(&cv, 20, 4, "REWIND", UI_TEXT, 0);
        for (int i = 0; i < 240 * 160; i++) px[i] = (uint32_t)rgb[i * 3] << 16 | (uint32_t)rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2];
        SDL_UpdateTexture(tex, NULL, px, 240 * 4);
    } else
    SDL_UpdateTexture(tex, NULL, frame_view(), 240 * 4);
    SDL_RenderClear(ren);
#ifdef __ANDROID__
    if (touch_portrait()) { /* upright: the picture across the top, the buttons in the space below */
        int tw0, th0;
        SDL_GetRendererOutputSize(ren, &tw0, &th0);
        SDL_RenderSetLogicalSize(ren, 0, 0);
        SDL_Rect d = {0, 0, tw0, tw0 * 2 / 3};
        SDL_RenderCopy(ren, tex, NULL, &d);
    } else {
        SDL_RenderSetLogicalSize(ren, 240, 160);
#endif
    if (cfg.borders) draw_bars();
    draw_picture();
#ifdef __ANDROID__
    }
#endif
#ifdef __ANDROID__
    touch_draw(sys_keys);
#endif
    SDL_RenderPresent(ren);
    if (main_shot_path && frame == 900) main_shot();
#ifdef __ANDROID__
    SDL_RenderSetLogicalSize(ren, 0, 0); /* at rest: SDL maps a touch through the logical size when it arrives, not when it is polled */
#endif
#ifdef __ANDROID__
    { /* frames per second, to logcat every 600 frames: adb logcat -s gbaport */
        static Uint32 t0; static int n;
        if (++n == 600) { Uint32 t = SDL_GetTicks(); SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "gbaport: %.1f fps", 600000.0 / (t - t0 ? t - t0 : 1)); t0 = t; n = 0; }
    }
#endif
    /* pace: 280896 cycles at 16.78 MHz per frame; Tab = fast forward */
    int fast = SDL_GetKeyboardState(NULL)[SDL_SCANCODE_TAB];
    Uint64 now = SDL_GetPerformanceCounter(), period = (Uint64)((double)freq * 280896.0 / 16777216.0);
    if (!next_tick) next_tick = now;
    next_tick += period;
    if (limit && !fast) {
        if (next_tick > now) {
            Uint64 wait_ms = (next_tick - now) * 1000 / freq;
            if (wait_ms > 1) SDL_Delay((Uint32)(wait_ms - 1));
            while (SDL_GetPerformanceCounter() < next_tick) {}
        } else if (now - next_tick > period * 5) {
            next_tick = now; /* far behind (window dragged, a pause): do not run to catch up */
        }
    } else {
        next_tick = now;
    }
}

#ifdef RT_GAME_SO
int game_so_load(void); /* game_so.c */
#endif

int main(int argc, char **argv) {
#ifdef PLAY_LAUNCHER
    if (argc > 1 && !strcmp(argv[1], "--launcher")) return launcher_main(argc, argv); /* the window of gba-port: no game yet */
#endif
#ifdef RT_GAME_SO
    if (!game_so_load()) return 9;
    if (argc == 2 && !strcmp(argv[1], "--probe")) return 0; /* gba-port asks whether this program and its game.so work here */
#endif
    if (argc < 2) { fprintf(stderr, "usage: play <rom.gba> [--scale N] [--window WxH] [--fullscreen] [--nolimit]\n"); return 2; }
    int scale = 4, full = 0, win_w = 0, win_h = 0;
    const char *saves_dir = NULL, *title = "gba-recomp", *cli_lang = "";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--window") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &win_w, &win_h);
        else if (!strcmp(argv[i], "--saves") && i + 1 < argc) saves_dir = argv[++i];
        else if (!strcmp(argv[i], "--title") && i + 1 < argc) title = argv[++i];
        else if (!strcmp(argv[i], "--game-dir") && i + 1 < argc) snprintf(game_dir, sizeof game_dir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--language") && i + 1 < argc) cli_lang = argv[++i];
        else if (!strcmp(argv[i], "--main-shot") && i + 1 < argc) main_shot_path = argv[++i];
        else if (!strcmp(argv[i], "--menu-shot") && i + 1 < argc) menu_shot_path = argv[++i];
        else if (!strcmp(argv[i], "--menu-tab") && i + 1 < argc) menu_tab = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--menu-focus") && i + 1 < argc) menu_focus = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--menu-size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &menu_shot_w, &menu_shot_h);
        else if (!strcmp(argv[i], "--brand") && i + 1 < argc) snprintf(brand, sizeof brand, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--theme") && i + 1 < argc) theme_parse(argv[++i]);
        else if (!strcmp(argv[i], "--fullscreen")) full = 1;
        else if (!strcmp(argv[i], "--nolimit")) limit = 0;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    rt_rom_len = (u32)ftell(f);
    fseek(f, 0, SEEK_SET);
    rt_rom = malloc(rt_rom_len);
    if (fread(rt_rom, 1, rt_rom_len, f) != rt_rom_len) return 1;
    fclose(f);
    /* settings: config.ini in the saves folder (or next to the ROM); a --language on the command line wins and is kept */
    emblem_load();
    snprintf(cfg_path, sizeof cfg_path, "%s/config.ini", saves_dir ? saves_dir : ".");
    rt_opts_init();
    cfg_load();
    rt_opts_args(argc, argv);
    menu_init();
    if (cli_lang[0] && strcmp(cli_lang, "dump")) { int l = lang_index(cli_lang); if (l != cfg.lang) { cfg.lang = l; cfg_save(); } }
    if (full) cfg.fullscreen = 1;
    rom_orig = malloc(rt_rom_len);
    memcpy(rom_orig, rt_rom, rt_rom_len);
    rt_game_init(game_dir, !strcmp(cli_lang, "dump") ? "dump" : langs[cfg.lang].code);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    win = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, win_w > 0 ? win_w : 240 * scale, win_h > 0 ? win_h : 160 * scale,
                           SDL_WINDOW_RESIZABLE);
    ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : NULL;
    if (!ren && win) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    SDL_RenderSetLogicalSize(ren, 240, 160);
    apply_video();
#ifdef __ANDROID__
    touch_init();
#endif
    {
        SDL_AudioSpec want, have;
        SDL_zero(want);
        want.freq = 32768; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 512;
        audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio) SDL_PauseAudioDevice(audio, 1); else fprintf(stderr, "no audio: %s\n", SDL_GetError());
    }
    freq = SDL_GetPerformanceFrequency();
    for (int i = 0; i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i)) { pad = SDL_GameControllerOpen(i); break; }

    {
        /* the save file goes next to the ROM (<rom without .gba>.sav) or, with --saves DIR, into that folder under the
           ROM's name; a save found next to the ROM is copied there the first time */
        char sav[512], old[512];
        snprintf(sav, sizeof sav, "%s", argv[1]);
        char *dot = strrchr(sav, '.');
        if (dot && (!strchr(dot, '/')) && (!strchr(dot, 92))) *dot = 0;
        snprintf(old, sizeof old, "%s.sav", sav);
        if (saves_dir) {
            const char *name = strrchr(sav, '/'); const char *bs = strrchr(sav, 92);
            if (bs && (!name || bs > name)) name = bs;
            name = name ? name + 1 : sav;
            char moved[512];
            snprintf(moved, sizeof moved, "%s/%s", saves_dir, name);
            snprintf(sav, sizeof sav, "%s", moved);
        }
        snprintf(state_base, sizeof state_base, "%s", sav);
        strncat(sav, ".sav", sizeof sav - strlen(sav) - 1);
        if (saves_dir) {
            FILE *have = fopen(sav, "rb");
            if (have) fclose(have);
            else {
                FILE *src = fopen(old, "rb");
                if (src) {
                    FILE *dst = fopen(sav, "wb");
                    if (dst) { char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, src)) > 0) fwrite(buf, 1, n, dst); fclose(dst); }
                    fclose(src);
                }
            }
        }
        save_init(sav);
        /* the addresses that the game reaches and the profile lacks: for games/<id>/dynamic_roots.txt */
        snprintf(rt_roots_path, sizeof rt_roots_path, "%s.roots.txt", state_base);
    }
#ifdef __ANDROID__
    if (state_base[0]) {
        snprintf(auto_path, sizeof auto_path, "%s.auto", state_base);
        snprintf(auto_marker, sizeof auto_marker, "%s.auto.on", state_base);
        FILE *m = fopen(auto_marker, "rb");
        if (m) {   /* the last run was cut off in the background: continue from its state */
            fclose(m);
            remove(auto_marker);
            snprintf(rt_state_path, sizeof rt_state_path, "%s", auto_path);
            rt_state_req = 2;
        }
        atexit(auto_clear);
    }
#endif
    sys_max_frames = 0;
    sys_frame_hook = on_frame;
    static Cpu cpu;
    rt_reset_armed = 1;
    setjmp(rt_reset_jb); /* SoftReset comes back here */
    sys_init(&cpu);
    rt_entry(&cpu);
    return 0;
}
