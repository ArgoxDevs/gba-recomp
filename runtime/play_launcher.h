/* play_launcher.h: the launcher window of Linux (`play --launcher`), included by play.c after play_menu.h. It only draws and
 * reports what the person does; gba-port (src/launcher_linux.rs) holds the texts and decides. The game is not loaded.
 *
 * Lines on stdin, fields separated by tabs (\x1f is a line break inside a text, an empty label is no button):
 *   screen <kind> <text> <main> <second> <third>    kind: info, busy or error
 *   foot <check box> <0|1> <version> <status>       lang <code>       copy <text>       show       hide       quit
 * Lines on stdout: ready (once, when the window is open), main, second, third, check, lang, drop <path>, close.
 * Arguments: --brand, --theme and --game-dir as the player, --title (the line under the name) and --launcher-shot FILE.ppm,
 * which writes the picture after every line that changes it (tests, screenshots; SDL_VIDEODRIVER=dummy needs no screen).
 * --launcher-script main,lang,...: at each screen with buttons, reports the next of these as if pressed (tests). */
#ifndef PLAY_LAUNCHER_H
#define PLAY_LAUNCHER_H
#include <poll.h>
#include <unistd.h>

enum { LW = 640, LH = 400 };
enum { LB_MAIN, LB_SECOND, LB_THIRD, LB_CHECK, LB_LANG, LB_N };
static const SDL_Rect lb_rect[LB_N] = {{170, 252, 300, 50}, {195, 310, 250, 36}, {215, 352, 210, 22}, {26, 370, 300, 18}, {LW - 92, 22, 62, 22}};
static const char *const lb_event[LB_N] = {"main", "second", "third", "check", "lang"};
static uint8_t lpx[LW * LH * 3];
static Canvas lcv = {lpx, LW, LH};
static struct {
    char kind[16], text[4096], label[3][64], check[96], version[64], status[128], lang[8];
    int checked, hot, sel, pressed, tick, keys;
} L;
static const char *l_title = "", *l_shot, *l_script = "";

static int lb_there(int i) {
    if (i <= LB_THIRD) return L.label[i][0] != 0;
    return i == LB_CHECK ? L.check[0] && !L.label[LB_THIRD][0] : /* the third button needs its room */ L.lang[0] != 0;
}

static void l_say(const char *s) { printf("%s\n", s); fflush(stdout); }

/* A plate with round ends: outline, bevelled gold border and a two-tone face. */
static void l_pill(SDL_Rect r, int hot, int down) {
    uint32_t face = hot ? ui_mix(th_panel, 0xFFFFFF, 1, 8) : th_panel, dark = ui_mix(th_panel, th_bg, 1, 2);
    uint32_t hi = ui_mix(th_gold, 0xFFFFFF, 1, 3), lo = ui_mix(th_gold, 0, 2, 5), edge = ui_mix(th_bg, 0, 1, 2);
    int rad = r.h / 2;
    if (down) face = dark;
    for (int y = 0; y < r.h; y++) for (int x = 0; x < r.w; x++) {
        int dx = x < rad ? 2 * (rad - x) - 1 : x >= r.w - rad ? 2 * (x - (r.w - rad)) + 1 : 0, dy = abs(2 * y + 1 - r.h); /* in half pixels */
        int d, inset = 0;
        for (d = rad; d > rad - 4 && dx * dx + dy * dy <= 4 * d * d; d--) inset++; /* how many rings in from the rim */
        if (!inset) continue;
        uint32_t c = inset == 1 ? edge : inset <= 3 ? (y * 2 < r.h ? hi : lo) : (x + y * 2 < r.w * 3 / 5 ? face : dark);
        cv_put(&lcv, r.x + x, r.y + y, c);
    }
}

static void l_button(int i) {
    SDL_Rect r = lb_rect[i];
    int hot = L.hot == i || (L.keys && L.sel == i), down = L.pressed == i && L.hot == i;
    uint32_t ink = hot ? 0xFFFFFF : ui_mix(th_gold, 0xFFFFFF, 1, 3);
    const char *s = i == LB_LANG ? L.lang : L.label[i];
    l_pill(r, hot, down);
    if (i == LB_LANG) { /* a globe and the code of the language */
        int cx = r.x + 14, cy = r.y + 11;
        for (int y = -6; y <= 6; y++) for (int x = -6; x <= 6; x++) {
            int d = x * x + y * y, e = x * x * 25 + y * y * 9 - 225;
            if ((d >= 25 && d <= 36) || (d < 25 && (!y || !x || (e > -40 && e < 40)))) cv_put(&lcv, cx + x, cy + y, ink);
        }
        text_draw(&lcv, r.x + 28, r.y + 7, s, ink, 1);
    } else if (r.h > 30 && text_w2x(s) < r.w - 24) text_draw2x(&lcv, r.x + (r.w - text_w2x(s)) / 2, r.y + r.h / 2 - 9 + down, s, ink, ui_mix(th_bg, 0, 1, 2));
    else text_center(&lcv, r.x, r.w, r.y + r.h / 2 - 4 + down, s, ink);
}

/* The text broken into lines of `maxw`; draws them centred from `y` when `draw`. A line that is too long without spaces (a path) is cut. */
static int l_text(const char *s, int y, int maxw, int max, uint32_t ink, int draw) {
    int n = 0;
    while (*s && n < max) {
        size_t len = strcspn(s, "\x1f"), cut = len;
        char line[512];
        for (;;) {
            snprintf(line, sizeof line, "%.*s", (int)(cut < sizeof line ? cut : sizeof line - 1), s);
            if (text_w(line) <= maxw) break;
            size_t sp = cut - 1;
            while (sp > 0 && s[sp] != ' ') sp--;
            if (sp > 0) { cut = sp; continue; }
            char whole[512];
            snprintf(whole, sizeof whole, "%s", line);
            text_fit(line, sizeof line, whole, maxw);
            while (cut < len && s[cut] != ' ') cut++;
            break;
        }
        if (draw) text_center(&lcv, 0, LW, y + n * 14, line, ink);
        n++;
        s += cut;
        if (*s == ' ' || *s == '\x1f') s++;
    }
    return n;
}

static void l_draw(void) {
    uint32_t gold_hi = ui_mix(th_gold, 0xFFFFFF, 1, 3), gold_lo = ui_mix(th_gold, 0, 2, 5), edge = ui_mix(th_bg, 0, 1, 2);
    uint32_t dim = ui_mix(th_ink, th_bg, 2, 5), top = ui_mix(th_bg, 0, 1, 4), low = ui_mix(th_bg, th_panel, 1, 2);
    int error = !strcmp(L.kind, "error"), buttons = lb_there(LB_MAIN);
    for (int y = 0; y < LH; y++) for (int x = 0; x < LW; x++) {
        uint32_t c = ui_mix(top, low, y, LH);
        if ((x / 16 + y / 16) % 2 == 0) c = ui_mix(c, th_panel, 1, 5);
        cv_put(&lcv, x, y, c);
    }
    for (int i = 0; i < 3; i++) { /* the frame */
        uint32_t c = i == 0 ? edge : i == 1 ? th_gold : gold_lo;
        int m = 8 + i * 2;
        cv_rect(&lcv, m, m, LW - 2 * m, 2, c); cv_rect(&lcv, m, LH - m - 2, LW - 2 * m, 2, c);
        cv_rect(&lcv, m, m, 2, LH - 2 * m, c); cv_rect(&lcv, LW - m - 2, m, 2, LH - 2 * m, c);
    }
    for (int i = 0; i < 4; i++) { /* a diamond in each corner */
        int cx = i & 1 ? LW - 14 : 13, cy = i & 2 ? LH - 14 : 13;
        for (int d = -6; d <= 6; d++) { int h = 6 - abs(d); cv_rect(&lcv, cx - h, cy + d, 2 * h + 1, 1, d < 0 ? gold_hi : gold_lo); }
    }
    if (emblem_ok) for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) { /* twice its size */
        const uint8_t *p = emblem + (y / 2 * 32 + x / 2) * 3;
        if (p[0] == 255 && p[1] == 0 && p[2] == 255) continue;
        cv_put(&lcv, LW / 2 - 32 + x, 24 + y, (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]);
    }
    text_draw2x(&lcv, (LW - text_w2x(brand)) / 2, 96, brand, gold_hi, edge);
    text_center(&lcv, 0, LW, 122, l_title, dim);
    { /* the message, in the middle of the room it has */
        int y0 = 142, y1 = buttons ? 246 : 340, max = (y1 - y0) / 14, n = l_text(L.text, 0, LW - 90, max, 0, 0);
        int y = y0 + (y1 - y0 - n * 14) / 2 + 2;
        if (!buttons) y -= 10;
        l_text(L.text, y, LW - 90, max, error ? UI_WARN : th_ink, 1);
        if (!strcmp(L.kind, "busy")) for (int i = 0; i < 5; i++) { /* it is working */
            int on = L.tick / 8 % 5 == i;
            cv_rect(&lcv, LW / 2 - 34 + i * 15, y + n * 14 + 14 - on, 7, 7, on ? gold_hi : th_panel);
        }
    }
    for (int i = LB_MAIN; i <= LB_THIRD; i++) if (lb_there(i)) l_button(i);
    if (lb_there(LB_LANG)) l_button(LB_LANG);
    if (lb_there(LB_CHECK)) {
        SDL_Rect r = lb_rect[LB_CHECK];
        int hot = L.hot == LB_CHECK || (L.keys && L.sel == LB_CHECK);
        cv_rect(&lcv, r.x, r.y + 2, 13, 13, hot ? gold_hi : th_gold);
        cv_rect(&lcv, r.x + 2, r.y + 4, 9, 9, edge);
        if (L.checked) cv_rect(&lcv, r.x + 4, r.y + 6, 5, 5, gold_hi);
        text_draw(&lcv, r.x + 20, r.y + 5, L.check, hot ? gold_hi : dim, 1);
    }
    if (L.version[0]) text_right(&lcv, LW - 26, 375, L.version, dim);
    if (L.status[0]) text_right(&lcv, LW - 26, 361, L.status, th_gold);
}

static void l_present(void) {
    l_draw();
    if (l_shot) {
        FILE *f = fopen(l_shot, "wb");
        if (f) { fprintf(f, "P6\n%d %d\n255\n", LW, LH); fwrite(lpx, 1, sizeof lpx, f); fclose(f); }
    }
    SDL_UpdateTexture(tex, NULL, lpx, LW * 3);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);
}

/* One order from gba-port. Returns 0 when the window has to close. */
static int l_order(char *line) {
    char *f[7] = {0};
    int n = 0;
    for (char *p = line; n < 7; n++) {
        f[n] = p;
        p = strchr(p, '\t');
        if (!p) break;
        *p++ = 0;
    }
#define L_SET(dst, i) snprintf(dst, sizeof dst, "%s", f[i] ? f[i] : "")
    if (!strcmp(f[0], "quit")) return 0;
    if (!strcmp(f[0], "hide")) SDL_HideWindow(win);
    else if (!strcmp(f[0], "show")) { SDL_ShowWindow(win); SDL_RaiseWindow(win); }
    else if (!strcmp(f[0], "lang")) L_SET(L.lang, 1);
    else if (!strcmp(f[0], "copy") && f[1]) {
        for (char *p = f[1]; *p; p++) if (*p == '\x1f') *p = '\n';
        SDL_SetClipboardText(f[1]);
    } else if (!strcmp(f[0], "screen")) {
        L_SET(L.kind, 1); L_SET(L.text, 2);
        for (int i = 0; i < 3; i++) L_SET(L.label[i], 3 + i);
        L.sel = LB_MAIN; L.pressed = -1;
        if (lb_there(LB_MAIN) && *l_script) {
            int n = (int)strcspn(l_script, ",");
            printf("%.*s\n", n, l_script); fflush(stdout);
            l_script += n + (l_script[n] == ',');
        }
    } else if (!strcmp(f[0], "foot")) {
        L_SET(L.check, 1); L.checked = f[2] && f[2][0] == '1'; L_SET(L.version, 3); L_SET(L.status, 4);
    }
#undef L_SET
    return 1;
}

static int l_at(int x, int y) {
    SDL_Point p = {x, y};
    for (int i = 0; i < LB_N; i++) if (lb_there(i) && SDL_PointInRect(&p, &lb_rect[i])) return i;
    return -1;
}

static void l_move(int d) {
    for (int i = 0; i < LB_N; i++) { L.sel = (L.sel + d + LB_N) % LB_N; if (lb_there(L.sel)) break; }
    L.keys = 1;
}

static void l_press(void) { if (lb_there(L.sel)) l_say(lb_event[L.sel]); }

static int launcher_main(int argc, char **argv) {
    static char in[16384];
    size_t have = 0;
    int open = 1, dirty = 1;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--brand")) snprintf(brand, sizeof brand, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--theme")) theme_parse(argv[i + 1]);
        else if (!strcmp(argv[i], "--game-dir")) snprintf(game_dir, sizeof game_dir, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--title")) l_title = argv[i + 1];
        else if (!strcmp(argv[i], "--launcher-shot")) l_shot = argv[i + 1];
        else if (!strcmp(argv[i], "--launcher-script")) l_script = argv[i + 1];
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    SDL_Rect area = {0, 0, 1920, 1080};
    SDL_GetDisplayUsableBounds(0, &area);
    int k = area.w * 2 / 3 / LW < area.h * 2 / 3 / LH ? area.w * 2 / 3 / LW : area.h * 2 / 3 / LH; /* whole pixels when they fit */
    if (k < 1) k = 1;
    win = SDL_CreateWindow(brand, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, LW * k, LH * k, SDL_WINDOW_RESIZABLE);
    ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC) : NULL;
    if (win && !ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, LW, LH) : NULL;
    if (!tex) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    SDL_RenderSetLogicalSize(ren, LW, LH);
    SDL_SetWindowMinimumSize(win, LW, LH);
    emblem_load();
    if (emblem_ok) { /* the icon of the window */
        SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(emblem, 32, 32, 24, 96, SDL_PIXELFORMAT_RGB24);
        if (s) { SDL_SetColorKey(s, SDL_TRUE, SDL_MapRGB(s->format, 255, 0, 255)); SDL_SetWindowIcon(win, s); SDL_FreeSurface(s); }
    }
    L.hot = L.pressed = -1;
    l_say("ready");
    while (open) {
        SDL_Event e;
        struct pollfd pf = {0, POLLIN, 0};
        while (open && poll(&pf, 1, 0) > 0) { /* what gba-port says; without it there is nothing to do here */
            ssize_t got = read(0, in + have, sizeof in - 1 - have);
            if (got <= 0) { open = 0; break; }
            have += (size_t)got;
            char *nl;
            while (open && (nl = memchr(in, '\n', have))) {
                size_t used = (size_t)(nl - in) + 1;
                *nl = 0;
                open = l_order(in);
                memmove(in, in + used, have -= used);
                dirty = 1;
            }
            if (have == sizeof in - 1) have = 0; /* a line that does not fit: ignored */
        }
        if (!open) break;
        if (dirty || (!strcmp(L.kind, "busy") && L.tick % 8 == 0)) { l_present(); dirty = 0; }
        L.tick++;
        if (!SDL_WaitEventTimeout(&e, 16)) continue;
        do {
            dirty = 1;
            switch (e.type) {
            case SDL_QUIT: l_say("close"); open = 0; break;
            case SDL_MOUSEMOTION: L.hot = l_at(e.motion.x, e.motion.y); L.keys = 0; break; /* already in the units of the canvas */
            case SDL_MOUSEBUTTONDOWN: if (e.button.button == SDL_BUTTON_LEFT) L.pressed = L.hot = l_at(e.button.x, e.button.y); break;
            case SDL_MOUSEBUTTONUP:
                if (e.button.button != SDL_BUTTON_LEFT) break;
                L.hot = l_at(e.button.x, e.button.y);
                if (L.pressed >= 0 && L.pressed == L.hot) l_say(lb_event[L.pressed]);
                L.pressed = -1;
                break;
            case SDL_DROPFILE: if (!strpbrk(e.drop.file, "\n\t")) printf("drop\t%s\n", e.drop.file); fflush(stdout); SDL_free(e.drop.file); break;
            case SDL_CONTROLLERDEVICEADDED: if (!pad) pad = SDL_GameControllerOpen(e.cdevice.which); break;
            case SDL_CONTROLLERBUTTONDOWN:
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN || e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) l_move(1);
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP || e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT) l_move(-1);
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A || e.cbutton.button == SDL_CONTROLLER_BUTTON_START) l_press();
                break;
            case SDL_KEYDOWN:
                if (e.key.repeat) break;
                switch (e.key.keysym.sym) {
                case SDLK_DOWN: case SDLK_RIGHT: l_move(1); break;
                case SDLK_TAB: l_move(e.key.keysym.mod & KMOD_SHIFT ? -1 : 1); break;
                case SDLK_UP: case SDLK_LEFT: l_move(-1); break;
                case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: l_press(); break;
                case SDLK_ESCAPE: l_say("close"); open = 0; break;
                default: break;
                }
                break;
            default: break;
            }
        } while (open && SDL_PollEvent(&e));
    }
    SDL_Quit();
    return 0;
}
#endif
