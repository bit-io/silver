#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "silver_fx.h"
#include "silver_vfs.h"
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include "third_party/nanosvg/nanosvg.h"
#include "third_party/nanosvg/nanosvgrast.h"
#include "silver_svgfx.h"
#include <zlib.h>
#include "silver_shape.h"

#define SILVER_MAX_WINDOWS   8
#define SILVER_EV_QUEUE      512
#define SILVER_EV_PAYLOAD    1024
#define SILVER_MAX_FONTS     16
#define SILVER_TEXT_CACHE    256
#define SILVER_IMAGE_CACHE   128

typedef struct { int code; char payload[SILVER_EV_PAYLOAD]; } SilverEv;

typedef struct { int size; int tag; TTF_Font *font; } SilverFontSlot;

/* 0.3: rodziny czcionek z @font-face — klucz 15-bitowy (hash nazwy liczony po stronie H#),
 * cztery warianty: 0 regular, 1 bold, 2 italic, 3 bold-italic. */
#define SILVER_MAX_FAMILIES 24
typedef struct { int key; char *paths[4]; } SilverFamily;

typedef struct {
    char        *key;
    SDL_Texture *tex;
    int          w, h;       /* piksele fizyczne */
    Uint32       used;
} SilverTextEntry;

typedef struct {
    char        *path;
    SDL_Texture *tex;
    int          w, h;          /* piksele surowe oryginału (przed orientacją EXIF) — wymiary dla układu */
    int          tw, th;        /* 0.5.2: wymiary tekstury (≤ oryginału; duże obrazy są zmniejszane przy ładowaniu) */
    int          exif;          /* 0.4: orientacja EXIF 1..8 (1 = brak) */
    Uint32       used;
} SilverImage;

typedef struct {
    int           used;
    int           open;
    SDL_Window   *win;
    SDL_Renderer *ren;
    void         *wl;                  /* 0.5: prezenter Wayland (wl_shm) dla renderera programowego — patrz silver_wlshm */
    SDL_Surface  *wl_dummy;            /* powierzchnia 1×1, na której stoi programowy renderer w trybie wl_shm */
    SDL_Texture  *wl_tgt;              /* tekstura docelowa o rozmiarze okna, do której rysuje silnik w trybie wl_shm */
    Uint32        win_id;
    char         *font_path;
    int           font_base;           /* rozmiar logiczny */
    SilverFontSlot fonts[SILVER_MAX_FONTS];
    int           font_count;
    SilverFamily  fams[SILVER_MAX_FAMILIES];
    int           fam_count;
    int           scale_pct;           /* 100 = brak HiDPI, 200 = Retina */
    SilverTextEntry texts[SILVER_TEXT_CACHE];
    SilverImage   images[SILVER_IMAGE_CACHE];
    SilverEv      queue[SILVER_EV_QUEUE];
    int           q_head, q_count;
    SilverEv      cur;                 /* ostatnio zwrócone zdarzenie */
} SilverWindow;

static SilverWindow g_windows[SILVER_MAX_WINDOWS];
static int          g_sdl_ready = 0;
static SDL_Cursor  *g_cursors[9];
static char        *g_clip_buf = NULL;

#define VALID(h) ((h) >= 0 && (h) < SILVER_MAX_WINDOWS && g_windows[(h)].used)

/* ====================================================================
 *  0.5 — wybór backendu wideo (Wayland domyślnie, X11 opcjonalnie)
 *
 *  SILVER_BACKEND / silver_set_backend():
 *    "wayland"       (domyślnie) Wayland, a gdy niedostępny — X11 (XWayland)
 *    "wayland-only"  tylko Wayland (błąd, gdy brak kompozytora)
 *    "x11"           tylko X11 (także XWayland)
 *    "auto"          wybór SDL (nie ingerujemy)
 *  SDL_VIDEODRIVER ustawione przez użytkownika ma zawsze pierwszeństwo.
 * ==================================================================== */
static char g_backend_pref[24] = "";
static char g_app_id[96] = "";

int silver_set_backend(const char *b) {
    if (b) snprintf(g_backend_pref, sizeof g_backend_pref, "%s", b);
    return 1;
}

/* app_id (Wayland) / WM_CLASS (X11): dopasowanie do pliku .desktop, ikona i grupowanie okien */
int silver_set_app_id(const char *id) {
    if (!id || !id[0]) return 0;
    snprintf(g_app_id, sizeof g_app_id, "%s", id);
    setenv("SDL_VIDEO_WAYLAND_WMCLASS", g_app_id, 1);
    setenv("SDL_VIDEO_X11_WMCLASS", g_app_id, 1);
    SDL_SetHint(SDL_HINT_APP_NAME, g_app_id);
    return 1;
}

static void apply_backend_pref(void) {
    if (getenv("SDL_VIDEODRIVER") && getenv("SDL_VIDEODRIVER")[0]) return;
    const char *pref = getenv("SILVER_BACKEND");
    if (!pref || !pref[0]) pref = g_backend_pref[0] ? g_backend_pref : "wayland";
    if (strcmp(pref, "auto") == 0) return;
    if (strcmp(pref, "x11") == 0 || strcmp(pref, "xorg") == 0) { SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11"); return; }
    if (strcmp(pref, "wayland-only") == 0) { SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland"); return; }
    if (strcmp(pref, "wayland") == 0) {
        /* bez kompozytora Wayland (np. czysty X11) SDL przejdzie na X11 */
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland,x11");
        return;
    }
    fprintf(stderr, "[silver] UWAGA: nieznany SILVER_BACKEND='%s' (wayland|wayland-only|x11|auto) — używam wayland\n", pref);
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland,x11");
}

/* nazwa użytego sterownika: "wayland" | "x11" | "dummy" | … | "" */
const char *silver_video_driver(void) {
    const char *d = SDL_GetCurrentVideoDriver();
    return d ? d : "";
}

static int ensure_sdl(void) {
    if (g_sdl_ready) return 1;
    apply_backend_pref();
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "[silver] BŁĄD: SDL_Init(VIDEO): %s\n", SDL_GetError());
        const char *pref = getenv("SILVER_BACKEND");
        if (pref && strcmp(pref, "wayland-only") == 0)
            fprintf(stderr, "[silver]   brak kompozytora Wayland (WAYLAND_DISPLAY='%s', XDG_RUNTIME_DIR='%s'). "
                            "Użyj SILVER_BACKEND=wayland (z zapasem X11) albo x11.\n",
                    getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "", getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "");
        return 0;
    }
    if (getenv("SILVER_DEBUG")) {
        const char *want = SDL_GetHint(SDL_HINT_VIDEODRIVER);
        fprintf(stderr, "[silver] backend: żądany=%s użyty=%s\n", want ? want : "(auto)", SDL_GetCurrentVideoDriver());
    }
    {   /* 0.5: diagnostyka — czy ten binarek w ogóle ma sterownik Wayland? (zawsze, nie tylko przy SILVER_DEBUG) */
        int has_wl = 0; char drivers[256] = "";
        for (int i = 0; i < SDL_GetNumVideoDrivers(); i++) {
            const char *dn = SDL_GetVideoDriver(i);
            if (!dn) continue;
            if (strcmp(dn, "wayland") == 0) has_wl = 1;
            if (strlen(drivers) + strlen(dn) + 2 < sizeof drivers) { if (drivers[0]) strcat(drivers, ","); strcat(drivers, dn); }
        }
        const char *pref0 = getenv("SILVER_BACKEND"); if (!pref0 || !pref0[0]) pref0 = g_backend_pref[0] ? g_backend_pref : "wayland";
        const char *vd0 = SDL_GetCurrentVideoDriver();
        int wants_wl = (strcmp(pref0, "wayland") == 0 || strcmp(pref0, "wayland-only") == 0) && !getenv("SDL_VIDEODRIVER");
        if (wants_wl && !has_wl && !getenv("SILVER_QUIET"))
            fprintf(stderr, "[silver] UWAGA: ten binarek NIE MA sterownika Wayland (wkompilowane: %s) — okno działa przez %s.\n"
                            "         Statyczny SDL zbudowano bez Waylanda (brak meson/ninja/bison/libexpat/libffi albo stary cache).\n"
                            "         Napraw: doinstaluj pakiety i  FORCE=1 sh native/build-static-deps.sh  (potem przebuduj aplikację).\n"
                            "         Zmienna SILVER_QUIET=1 wycisza to ostrzeżenie.\n", drivers, vd0 ? vd0 : "?");
        if (getenv("SILVER_DEBUG")) fprintf(stderr, "[silver] sterowniki wideo w binarku: %s (wayland: %s)\n", drivers, has_wl ? "tak" : "NIE");
    }
    {   /* czytelna informacja o zapasie X11 */
        const char *vd = SDL_GetCurrentVideoDriver();
        const char *pref = getenv("SILVER_BACKEND");
        if (vd && strcmp(vd, "x11") == 0 && (!pref || strcmp(pref, "wayland") == 0) && !getenv("SDL_VIDEODRIVER")
            && getenv("WAYLAND_DISPLAY") && getenv("WAYLAND_DISPLAY")[0])
            fprintf(stderr, "[silver] UWAGA: sesja Wayland (WAYLAND_DISPLAY=%s), ale SDL użył X11 (XWayland). "
                            "Sprawdź XDG_RUNTIME_DIR i WAYLAND_DISPLAY (SDL nie połączył się z kompozytorem); jeśli binarek nie ma Waylanda — FORCE=1 sh native/build-static-deps.sh\n",
                    getenv("WAYLAND_DISPLAY"));
    }
    if (TTF_Init() != 0) return 0;
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_WEBP);
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
    SDL_EventState(SDL_DROPTEXT, SDL_ENABLE);
    g_sdl_ready = 1;
    return 1;
}

/* ====================================================================
 *  0.5 — wbudowane zasoby frontendu (VFS) — patrz silver_vfs.h
 * ==================================================================== */
/* 0.5.2: adres `data:[<mime>][;base64],<dane>` (RFC 2397) → bajty. Zwraca bufor z malloc (len w *outlen) albo NULL.
 * Obsługuje base64 oraz zapis z procentami (np. SVG wstawiany jako tekst). Dzięki temu <img src="data:…"> i url(data:…) w CSS
 * trafiają do tego samego loadera co pliki i obrazy wbudowane. */
static int silver_hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static unsigned char *silver_data_url_decode(const char *url, size_t *outlen) {
    if (!url || strncasecmp(url, "data:", 5) != 0) return NULL;
    const char *comma = strchr(url + 5, ',');
    if (!comma) return NULL;
    int is_b64 = 0;
    for (const char *p = url + 5; p + 7 <= comma; p++) if (strncasecmp(p, ";base64", 7) == 0) { is_b64 = 1; break; }
    const char *body = comma + 1;
    size_t n = strlen(body);
    unsigned char *out = (unsigned char *)malloc(n + 4);
    if (!out) return NULL;
    size_t o = 0; unsigned acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)body[i];
        if (c == '%' && i + 2 < n + 0 && silver_hexv(body[i + 1]) >= 0 && silver_hexv(body[i + 2]) >= 0) {
            c = silver_hexv(body[i + 1]) * 16 + silver_hexv(body[i + 2]); i += 2;
            if (!is_b64) { out[o++] = (unsigned char)c; continue; }
        } else if (!is_b64) { out[o++] = (unsigned char)c; continue; }
        if (c == '=' || c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        int v = vfs_b64val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (unsigned)v; bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (unsigned char)((acc >> bits) & 0xFF); }
    }
    if (o == 0) { free(out); return NULL; }
    *outlen = o;
    return out;
}

static SDL_Surface *silver_img_load(const char *path) {
    const SilverVfsEnt *e = vfs_get(path);
    if (e) { SDL_RWops *rw = SDL_RWFromConstMem(e->data, (int)e->len); return rw ? IMG_Load_RW(rw, 1) : NULL; }
    if (path && (path[0] == 'd' || path[0] == 'D') && strncasecmp(path, "data:", 5) == 0) {
        size_t n = 0;
        unsigned char *buf = silver_data_url_decode(path, &n);
        if (!buf) return NULL;
        SDL_RWops *rw = SDL_RWFromConstMem(buf, (int)n);
        SDL_Surface *s = rw ? IMG_Load_RW(rw, 1) : NULL;
        free(buf);
        return s;
    }
    return IMG_Load(path);
}
int silver_vfs_add(const char *path, const char *b64) { return vfs_add_b64(path, b64); }
int silver_vfs_has(const char *path) { return vfs_get(path) != NULL; }
int silver_vfs_count(void) { return g_silver_vfs.n; }
/* treść pliku wbudowanego jako C-string ("" gdy brak) — dla HTML/CSS/JS/SVG/JSON */
const char *silver_vfs_text(const char *path) { const SilverVfsEnt *e = vfs_get(path); return e ? (const char *)e->data : ""; }
/* 1 = wbudowane wygrywają (domyślnie), 0 = plik na dysku wygrywa (tryb dev / hot reload) */
int silver_vfs_set_embedded_first(int on) { vfs_init_once(); g_silver_vfs.embedded_first = on ? 1 : 0; return 1; }
/* nazwa i wersja biblioteki natywnej */
const char *silver_native_version(void) {
#ifdef SILVER_VERSION
    return SILVER_VERSION;
#else
    return "0.5.0";
#endif
}

/* ====================================================================
 *  UTF-8 — H# operuje na bajtach, więc granice znaków liczy shim
 * ==================================================================== */
int silver_utf8_next(const char *s, int pos) {
    if (!s) return 0;
    int n = (int)strlen(s);
    if (pos < 0) pos = 0;
    if (pos >= n) return n;
    pos++;
    while (pos < n && (((unsigned char)s[pos]) & 0xC0) == 0x80) pos++;
    return pos;
}

int silver_utf8_prev(const char *s, int pos) {
    if (!s) return 0;
    int n = (int)strlen(s);
    if (pos > n) pos = n;
    if (pos <= 0) return 0;
    pos--;
    while (pos > 0 && (((unsigned char)s[pos]) & 0xC0) == 0x80) pos--;
    return pos;
}

int silver_utf8_len(const char *s) {
    if (!s) return 0;
    int c = 0;
    for (; *s; s++) if ((((unsigned char)*s) & 0xC0) != 0x80) c++;
    return c;
}

/* offset bajtowy początku znaku o numerze nchars (obcięty do długości) */
int silver_utf8_offset(const char *s, int nchars) {
    if (!s) return 0;
    int n = (int)strlen(s), pos = 0;
    while (nchars > 0 && pos < n) { pos = silver_utf8_next(s, pos); nchars--; }
    return pos;
}

/* Czy proces jest zlinkowany w pełni statycznie? W statycznym (nie-PIE) wykonywalnym nie ma
 * sekcji dynamicznej, więc słaby symbol _DYNAMIC jest NULL. Dzięki temu wybór renderera nie
 * zależy od tego, którą wersję libsilvershim.a linker faktycznie wziął. */
extern char _DYNAMIC[] __attribute__((weak));
static int silver_is_static_exe(void) {
#ifdef SILVER_STATIC_BUILD
    return 1;
#else
    char *volatile dyn = _DYNAMIC;   /* volatile: kompilator nie może założyć, że adres != NULL */
    return dyn == NULL;
#endif
}


/* ====================================================================
 *  0.5: SILVER_RENDERER=auto — sonda akcelerowanego renderera w OSOBNYM procesie.
 *  Zły sterownik GL (albo statyczny glibc, który nie potrafi dlopen) kończy się SIGSEGV w
 *  SDL_CreateRenderer — nie da się tego złapać w tym samym procesie. Dlatego proces uruchamia
 *  się ponownie (/proc/self/exe) z SILVER_GL_PROBE=1: konstruktor poniżej (działa przed main
 *  aplikacji) próbuje utworzyć ukryte okno i renderer akcelerowany i kończy się kodem 0 przy
 *  sukcesie. Wynik jest buforowany w ~/.cache/silver/gl-probe (klucz: exe+mtime+sterownik+DISPLAY).
 * ==================================================================== */
#if !defined(_WIN32) && !defined(__APPLE__)
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
extern char **environ;
static void __attribute__((constructor)) silver_probe_ctor(void) {
    const char *p = getenv("SILVER_GL_PROBE");
    if (!p || p[0] != '1') return;
    int rc = 3;
    if (SDL_Init(SDL_INIT_VIDEO) == 0) {
        SDL_Window *w = SDL_CreateWindow("", 0, 0, 64, 64, SDL_WINDOW_HIDDEN);
        if (w) {
            SDL_Renderer *r = SDL_CreateRenderer(w, -1, SDL_RENDERER_ACCELERATED);
            if (r) { SDL_RendererInfo ri; rc = (SDL_GetRendererInfo(r, &ri) == 0 && !(ri.flags & SDL_RENDERER_SOFTWARE)) ? 0 : 4; SDL_DestroyRenderer(r); }
            SDL_DestroyWindow(w);
        }
        SDL_Quit();
    }
    _exit(rc);
}
static int silver_gl_probe(void) {                /* 1 = renderer akcelerowany działa */
    char exe[1024]; ssize_t en = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (en <= 0) return 0;
    exe[en] = 0;
    struct stat st; long mt = stat(exe, &st) == 0 ? (long)st.st_mtime : 0;
    char key[1400];
    snprintf(key, sizeof key, "%s|%ld|%s|%s|%s", exe, mt, SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "",
             getenv("DISPLAY") ? getenv("DISPLAY") : "", getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "");
    char cache[1200] = ""; const char *home = getenv("XDG_CACHE_HOME"), *hm = getenv("HOME");
    if (home && home[0]) snprintf(cache, sizeof cache, "%s/silver", home); else if (hm && hm[0]) snprintf(cache, sizeof cache, "%s/.cache/silver", hm);
    char cfile[1300] = "";
    if (cache[0]) { snprintf(cfile, sizeof cfile, "%s/gl-probe", cache); FILE *f = fopen(cfile, "r"); if (f) { char line[1500]; while (fgets(line, sizeof line, f)) { size_t kl = strlen(key); if (strncmp(line, key, kl) == 0 && line[kl] == '=') { fclose(f); return line[kl + 1] == '1'; } } fclose(f); } }
    char *envs[256]; int ne = 0;
    for (char **e = environ; *e && ne < 250; e++) if (strncmp(*e, "SILVER_GL_PROBE=", 16) != 0) envs[ne++] = *e;
    envs[ne++] = (char *)"SILVER_GL_PROBE=1"; envs[ne] = NULL;
    char *argv[2] = { exe, NULL };
    pid_t pid; int ok = 0;
    if (posix_spawn(&pid, exe, NULL, NULL, argv, envs) == 0) {
        int status = 0; int64_t until = (int64_t)SDL_GetTicks() + 4000; int done = 0;
        while (!done) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) done = 1;
            else if ((int64_t)SDL_GetTicks() > until) { kill(pid, SIGKILL); waitpid(pid, &status, 0); done = 2; }
            else SDL_Delay(10);
        }
        ok = done == 1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    if (cfile[0]) { mkdir(cache, 0755); FILE *f = fopen(cfile, "a"); if (f) { fprintf(f, "%s=%d\n", key, ok); fclose(f); } }
    if (getenv("SILVER_DEBUG")) fprintf(stderr, "[silver] sonda GL: %s\n", ok ? "akcelerowany działa" : "tylko programowy");
    return ok;
}
#else
static int silver_gl_probe(void) { return 1; }
#endif


/* ====================================================================
 *  0.5: prezenter programowy przez wl_shm (Wayland bez OpenGL)
 *
 *  SDL2 nie ma renderera programowego dla okien Wayland (brak SDL_GetWindowSurface), a w pełni statyczny
 *  plik nie potrafi użyć OpenGL/EGL (dlopen sterowników hosta → SIGSEGV). Bez tego aplikacja ze statycznego
 *  buildu NIE STARTUJE na Waylandzie ("Couldn't find matching render driver") albo — gdy SDL ma tylko X11 —
 *  działa przez XWayland. Rozwiązanie: silnik rysuje programowym rendererem SDL do tekstury docelowej o rozmiarze
 *  okna, a ta funkcja kopiuje piksele do bufora wl_shm (memfd) i dołącza go do wl_surface okna SDL
 *  (SDL_GetWindowWMInfo). wl_shm wiązany jest na własnej kolejce zdarzeń, więc nie wchodzi w drogę pętli SDL.
 *  Kompiluje się tylko, gdy dostępne są nagłówki wayland-client.h i SDL_syswm.h z obsługą Wayland.
 * ==================================================================== */
#if defined(__has_include)
#  if __has_include(<wayland-client.h>) && !defined(SILVER_NO_WLSHM) && !defined(_WIN32) && !defined(__APPLE__)
#    include <SDL_syswm.h>
#    include <wayland-client.h>
#    include <sys/mman.h>
#    include <unistd.h>
#    ifdef SDL_VIDEO_DRIVER_WAYLAND
#      define SILVER_WLSHM 1
#    endif
#  endif
#endif

#ifdef SILVER_WLSHM
typedef struct {
    struct wl_display *dpy; struct wl_surface *surf; struct wl_event_queue *q; struct wl_shm *shm;
    struct wl_shm_pool *pool; struct wl_buffer *buf[2]; int busy[2];
    unsigned char *map; size_t map_size; int fd;
    int w, h, stride, scale, next;
    long frames;
} SilverWl;

static void wl_reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    SilverWl *L = (SilverWl *)data;
    if (strcmp(iface, "wl_shm") == 0) L->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
}
static void wl_reg_remove(void *data, struct wl_registry *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static const struct wl_registry_listener g_wl_reg_l = { wl_reg_global, wl_reg_remove };
static void wl_buf_release(void *data, struct wl_buffer *b) {
    SilverWl *L = (SilverWl *)data;
    for (int i = 0; i < 2; i++) if (L->buf[i] == b) L->busy[i] = 0;
}
static const struct wl_buffer_listener g_wl_buf_l = { wl_buf_release };

static void silver_wl_free_buffers(SilverWl *L) {
    for (int i = 0; i < 2; i++) { if (L->buf[i]) wl_buffer_destroy(L->buf[i]); L->buf[i] = NULL; L->busy[i] = 0; }
    if (L->pool) { wl_shm_pool_destroy(L->pool); L->pool = NULL; }
    if (L->map) { munmap(L->map, L->map_size); L->map = NULL; }
    if (L->fd >= 0) { close(L->fd); L->fd = -1; }
}

static int silver_wl_alloc(SilverWl *L, int w, int h) {
    silver_wl_free_buffers(L);
    L->w = w; L->h = h; L->stride = w * 4;
    size_t one = (size_t)L->stride * (size_t)h; L->map_size = one * 2;
    int fd = -1;
#ifdef MFD_CLOEXEC
    fd = memfd_create("silver-shm", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char nm[64]; snprintf(nm, sizeof nm, "/silver-shm-%d-%ld", (int)getpid(), (long)L->frames);
        fd = shm_open(nm, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) shm_unlink(nm);
    }
    if (fd < 0 || ftruncate(fd, (off_t)L->map_size) != 0) { if (fd >= 0) close(fd); return 0; }
    L->fd = fd;
    L->map = (unsigned char *)mmap(NULL, L->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (L->map == MAP_FAILED) { L->map = NULL; close(fd); L->fd = -1; return 0; }
    L->pool = wl_shm_create_pool(L->shm, fd, (int)L->map_size);
    for (int i = 0; i < 2; i++) {
        L->buf[i] = wl_shm_pool_create_buffer(L->pool, (int32_t)(one * (size_t)i), w, h, L->stride, WL_SHM_FORMAT_XRGB8888);
        wl_buffer_add_listener(L->buf[i], &g_wl_buf_l, L);
    }
    return 1;
}

/* dopasowuje teksturę docelową i bufory do aktualnego rozmiaru okna (w pikselach); 1 = ok */
static int silver_wl_sync(SilverWindow *w) {
    SilverWl *L = (SilverWl *)w->wl;
    if (!L) return 0;
    int ww = 0, wh = 0, pw = 0, ph = 0;
    SDL_GetWindowSize(w->win, &ww, &wh);
    SDL_GetWindowSizeInPixels(w->win, &pw, &ph);
    if (pw <= 0 || ph <= 0) { pw = ww; ph = wh; }
    if (pw <= 0 || ph <= 0) return 0;
    if (w->wl_tgt && L->w == pw && L->h == ph) return 1;
    SDL_Texture *nt = SDL_CreateTexture(w->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, pw, ph);
    if (!nt) return 0;
    SDL_Texture *prev = SDL_GetRenderTarget(w->ren);
    SDL_SetRenderTarget(w->ren, nt);
    SDL_SetRenderDrawColor(w->ren, 255, 255, 255, 255); SDL_RenderClear(w->ren);
    if (w->wl_tgt && prev == w->wl_tgt) { /* zastąp bieżący cel */ } 
    if (w->wl_tgt) SDL_DestroyTexture(w->wl_tgt);
    w->wl_tgt = nt;
    L->scale = (ww > 0 && pw % ww == 0) ? pw / ww : 1;
    if (L->scale < 1) L->scale = 1;
    wl_surface_set_buffer_scale(L->surf, L->scale);
    return silver_wl_alloc(L, pw, ph);
}

static int silver_wl_init(SilverWindow *w) {
    SDL_SysWMinfo info; SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(w->win, &info) || info.subsystem != SDL_SYSWM_WAYLAND) return 0;
    SilverWl *L = (SilverWl *)calloc(1, sizeof *L);
    if (!L) return 0;
    L->fd = -1; L->dpy = info.info.wl.display; L->surf = info.info.wl.surface;
    if (!L->dpy || !L->surf) { free(L); return 0; }
    L->q = wl_display_create_queue(L->dpy);
    struct wl_display *wrap = (struct wl_display *)wl_proxy_create_wrapper(L->dpy);
    wl_proxy_set_queue((struct wl_proxy *)wrap, L->q);
    struct wl_registry *reg = wl_display_get_registry(wrap);
    wl_registry_add_listener(reg, &g_wl_reg_l, L);
    wl_display_roundtrip_queue(L->dpy, L->q);
    wl_proxy_wrapper_destroy(wrap);
    if (!L->shm) { fprintf(stderr, "[silver] wl_shm: kompozytor nie udostępnia wl_shm\n"); wl_registry_destroy(reg); wl_event_queue_destroy(L->q); free(L); return 0; }
    wl_registry_destroy(reg);
    w->wl = L;
    return 1;
}

/* zwraca 0 tylko gdy oba bufory są zajęte (klatkę trzeba powtórzyć), w pozostałych przypadkach 1 */
static int silver_wl_present(SilverWindow *w) {
    SilverWl *L = (SilverWl *)w->wl;
    if (!L) return 1;
    wl_display_dispatch_queue_pending(L->dpy, L->q);
    if (!silver_wl_sync(w)) return 1;
    int i = L->next;
    if (L->busy[i]) i = 1 - i;
    if (L->busy[i]) { wl_display_flush(L->dpy); wl_display_dispatch_queue_pending(L->dpy, L->q); if (L->busy[i]) return 0; }   /* oba bufory zajęte: klatka nie trafiła do kompozytora — wołający ją powtórzy */
    unsigned char *dst = L->map + (size_t)i * (size_t)L->stride * (size_t)L->h;
    if (SDL_RenderReadPixels(w->ren, NULL, SDL_PIXELFORMAT_ARGB8888, dst, L->stride) != 0) return 1;
    { const char *dump = getenv("SILVER_WL_DUMP");      /* debug: zapis klatki nr 5 jako PPM (sprawdzenie, co trafia do kompozytora) */
      if (dump && dump[0] && L->frames == 5) {
          FILE *df = fopen(dump, "wb");
          if (df) { fprintf(df, "P6\n%d %d\n255\n", L->w, L->h);
              for (int y = 0; y < L->h; y++) for (int x = 0; x < L->w; x++) { const unsigned char *px = dst + (size_t)y * (size_t)L->stride + (size_t)x * 4; fputc(px[2], df); fputc(px[1], df); fputc(px[0], df); }
              fclose(df); }
      } }
    wl_surface_attach(L->surf, L->buf[i], 0, 0);
    wl_surface_damage_buffer(L->surf, 0, 0, L->w, L->h);
    wl_surface_commit(L->surf);
    wl_display_flush(L->dpy);
    L->busy[i] = 1; L->next = 1 - i; L->frames++;
    return 1;
}

static void silver_wl_destroy(SilverWindow *w) {
    SilverWl *L = (SilverWl *)w->wl;
    if (!L) return;
    silver_wl_free_buffers(L);
    if (L->shm) wl_shm_destroy(L->shm);
    if (L->q) wl_event_queue_destroy(L->q);
    free(L); w->wl = NULL;
}
#else
static int silver_wl_init(SilverWindow *w) { (void)w; return 0; }
static int silver_wl_sync(SilverWindow *w) { (void)w; return 0; }
static int silver_wl_present(SilverWindow *w) { (void)w; return 1; }
static void silver_wl_destroy(SilverWindow *w) { (void)w; }
#endif

/* ====================================================================
 *  Fonty i skala
 * ==================================================================== */
static const char *k_font_candidates[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
    "/System/Library/Fonts/Helvetica.ttc",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/Library/Fonts/Arial.ttf",
    "C:\\Windows\\Fonts\\segoeui.ttf",
    "C:\\Windows\\Fonts\\arial.ttf",
    NULL
};

/* Fallback: przeszukaj katalogi z fontami (Fedora/Bazzite/Arch/NixOS… mają inne ścieżki niż
 * Debian). Szukamy po kolei znanych nazw plików, na końcu dowolnego *.ttf z "Sans" w nazwie. */
static char g_font_found[1024];

static int has_ext_ttf(const char *n) {
    size_t l = strlen(n);
    return l > 4 && (strcmp(n + l - 4, ".ttf") == 0 || strcmp(n + l - 4, ".otf") == 0 ||
                     strcmp(n + l - 4, ".TTF") == 0);
}

/* depth-limited DFS; pass 0 = dokładne nazwy preferowane, pass 1 = dowolny *Sans*.ttf */
static int scan_fonts(const char *dir, int depth, int pass) {
    static const char *prefer[] = { "DejaVuSans.ttf", "LiberationSans-Regular.ttf",
                                    "NotoSans-Regular.ttf", "Roboto-Regular.ttf",
                                    "Cantarell-Regular.otf", "Ubuntu-R.ttf", NULL };
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while (!found && (de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[1024];
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0 && scan_fonts(path, depth - 1, pass)) found = 1;
        } else if (S_ISREG(st.st_mode)) {
            if (pass == 0) {
                for (int i = 0; prefer[i]; i++)
                    if (strcmp(de->d_name, prefer[i]) == 0) { found = 1; break; }
            } else if (has_ext_ttf(de->d_name) && strstr(de->d_name, "Sans") &&
                       !strstr(de->d_name, "Mono") && !strstr(de->d_name, "Bold") &&
                       !strstr(de->d_name, "Italic") && !strstr(de->d_name, "Oblique")) {
                found = 1;
            }
            if (found) { snprintf(g_font_found, sizeof g_font_found, "%s", path); }
        }
    }
    closedir(d);
    return found;
}

const char *silver_find_system_font(void) {
    const char *env = getenv("SILVER_FONT");
    if (env && env[0]) {
        FILE *f = fopen(env, "rb");
        if (f) { fclose(f); snprintf(g_font_found, sizeof g_font_found, "%s", env); return g_font_found; }
    }
    for (int i = 0; k_font_candidates[i]; i++) {
        FILE *f = fopen(k_font_candidates[i], "rb");
        if (f) { fclose(f); return k_font_candidates[i]; }
    }
    static const char *roots[] = { "/usr/share/fonts", "/usr/local/share/fonts",
                                   "/run/host/usr/share/fonts", "/run/host/fonts", NULL };
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; roots[i]; i++)
            if (scan_fonts(roots[i], 4, pass)) return g_font_found;
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char hp[900];
            snprintf(hp, sizeof hp, "%s/.local/share/fonts", home);
            if (scan_fonts(hp, 4, pass)) return g_font_found;
            snprintf(hp, sizeof hp, "%s/.fonts", home);
            if (scan_fonts(hp, 4, pass)) return g_font_found;
        }
    }
    return "";
}

static void flush_fonts(SilverWindow *w) {
    for (int i = 0; i < w->font_count; i++)
        if (w->fonts[i].font) TTF_CloseFont(w->fonts[i].font);
    w->font_count = 0;
}

static void flush_texts(SilverWindow *w) {
    for (int i = 0; i < SILVER_TEXT_CACHE; i++) {
        if (w->texts[i].tex) SDL_DestroyTexture(w->texts[i].tex);
        free(w->texts[i].key);
        memset(&w->texts[i], 0, sizeof(SilverTextEntry));
    }
}

static void update_scale(SilverWindow *w) {
    int ow = 0, oh = 0, ww = 0, wh = 0;
    SDL_GetRendererOutputSize(w->ren, &ow, &oh);
    SDL_GetWindowSize(w->win, &ww, &wh);
    int pct = (ww > 0 && ow > 0) ? (int)((ow * 100.0f) / ww + 0.5f) : 100;
    if (pct < 100) pct = 100;
    if (pct != w->scale_pct) {
        w->scale_pct = pct;
        flush_fonts(w);
        flush_texts(w);
    }
    SDL_RenderSetScale(w->ren, pct / 100.0f, pct / 100.0f);
}

/* 0.4: ścieżka pliku ostatnio wybranej czcionki (dla ścieżki kształtowania HarfBuzz) i przedrostek tekstu
 * "\x02 ładunek \x03 tekst" z cechami OpenType / językiem / paletą (font-variant-alternates, font-language-override,
 * font-palette). Bez SILVER_SHAPING przedrostek jest po prostu odcinany. */
static const char *g_last_font_path = NULL;
static const char *silver_text_prefix(const char *text, char *payload, size_t n) {
    if (!text || text[0] != '\x02') return NULL;
    const char *e = strchr(text + 1, '\x03');
    if (!e) return NULL;
    size_t l = (size_t)(e - (text + 1)); if (l >= n) l = n - 1;
    memcpy(payload, text + 1, l); payload[l] = 0;
    return e + 1;
}
static int silver_phys_px(SilverWindow *w, int size) {
    if (size <= 0) size = w->font_base;
    int phys = (size * w->scale_pct + 50) / 100;
    return phys < 4 ? 4 : phys;
}

/* font o rozmiarze logicznym `size` (0 = bazowy) w pikselach fizycznych;
 * `tag` odróżnia pliki (0 = bazowy, inaczej indeks rodziny*4+wariant+1) */
static TTF_Font *get_font_tag(SilverWindow *w, int size, int tag, const char *path) {
    if (!path) return NULL;
    g_last_font_path = path;
    if (size <= 0) size = w->font_base;
    int phys = (size * w->scale_pct + 50) / 100;
    if (phys < 4) phys = 4;
    for (int i = 0; i < w->font_count; i++)
        if (w->fonts[i].size == phys && w->fonts[i].tag == tag) return w->fonts[i].font;
    if (w->font_count >= SILVER_MAX_FONTS) {
        TTF_CloseFont(w->fonts[0].font);
        memmove(&w->fonts[0], &w->fonts[1], sizeof(SilverFontSlot) * (SILVER_MAX_FONTS - 1));
        w->font_count--;
    }
    TTF_Font *f = NULL;
    { const SilverVfsEnt *ve = vfs_get(path);
      if (ve) f = TTF_OpenFontRW(SDL_RWFromConstMem(ve->data, (int)ve->len), 1, phys);
      else f = TTF_OpenFont(path, phys); }
    if (!f) return NULL;
    w->fonts[w->font_count].size = phys;
    w->fonts[w->font_count].tag = tag;
    w->fonts[w->font_count].font = f;
    w->font_count++;
    return f;
}

static TTF_Font *get_font(SilverWindow *w, int size) {
    return get_font_tag(w, size, 0, w->font_path);
}

/* Wybiera font dla `style` (0.4: bity 0..15 = flagi, 16..30 = klucz rodziny).
 * Flagi: 1 bold, 2 italic, 4 underline, 8 strike, 16 bez kerningu, 32 bez hintingu, 64/128 bez syntezy b/i,
 * 256 = cyfry tabelaryczne (font-variant-numeric: tabular-nums), bity 9..14 = font-stretch w krokach 5% (0 = 100%), 32768 = text-spacing-trim.
 * `eff_style` = flagi, które trzeba jeszcze zasymulować przez TTF (pogrubienie/kursywa, gdy brak prawdziwego kroju). */
static TTF_Font *get_font_style(SilverWindow *w, int size, int style, int *eff_style) {
    int key = (style >> 16) & 0x7FFF;
    *eff_style = style & 0xFFFF;
    if (key) {
        int variant = (style & 1) | ((style & 2));
        for (int fi = 0; fi < w->fam_count; fi++) {
            if (w->fams[fi].key != key) continue;
            const char *path = w->fams[fi].paths[variant];
            int used = variant;
            if (!path) { path = w->fams[fi].paths[0]; used = 0; }
            if (!path) break;
            if (used & 1) *eff_style &= ~1;
            if (used & 2) *eff_style &= ~2;
            TTF_Font *f = get_font_tag(w, size, fi * 4 + used + 1, path);
            if (f) return f;
            break;
        }
    }
    return get_font(w, size);
}

/* ====================================================================
 *  Okna
 * ==================================================================== */
int silver_window_create(const char *title, int w, int h) {
    if (!ensure_sdl()) return -1;
    int slot = -1;
    for (int i = 0; i < SILVER_MAX_WINDOWS; i++)
        if (!g_windows[i].used) { slot = i; break; }
    if (slot < 0) return -1;

    /* Ostrzeż, gdy SDL cicho wybrał sterownik bez widocznego okna (np. brak DISPLAY → dummy). */
    {
        const char *vd = SDL_GetCurrentVideoDriver();
        if (vd && (strcmp(vd, "dummy") == 0 || strcmp(vd, "offscreen") == 0) &&
            !getenv("SDL_VIDEODRIVER"))
            fprintf(stderr, "[silver] UWAGA: wybrano sterownik '%s' — okno nie będzie widoczne "
                            "(X11 niedostępne? DISPLAY='%s')\n", vd,
                    getenv("DISPLAY") ? getenv("DISPLAY") : "");
        /* 'offscreen' w SDL 2.30 nie ma framebufferu dla renderera programowego (segfault
         * w SDL_CreateRenderer) — działa tylko z GL/EGL, którego statyczny glibc nie obsłuży. */
        if (vd && strcmp(vd, "offscreen") == 0) {
            const char *rp = getenv("SILVER_RENDERER");
            if (silver_is_static_exe() && !(rp && strcmp(rp, "accelerated") == 0)) {
                fprintf(stderr, "[silver] BŁĄD: sterownik 'offscreen' wymaga OpenGL/EGL "
                                "(SILVER_RENDERER=accelerated), a w buildzie statycznym domyślnie "
                                "renderujemy programowo. Użyj SDL_VIDEODRIVER=dummy lub x11.\n");
                return -1;
            }
        }
    }

    if (getenv("SILVER_DEBUG"))
        fprintf(stderr, "[silver] okno: video=%s static=%d renderer-pref=%s\n",
                SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?",
                silver_is_static_exe(), getenv("SILVER_RENDERER") ? getenv("SILVER_RENDERER") : "(auto)");
    SDL_Window *win = SDL_CreateWindow(
        title ? title : "", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        w, h, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "[silver] BŁĄD: SDL_CreateWindow (%s): %s\n", SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?", SDL_GetError()); return -1; }

    /* Wybór renderera. SILVER_RENDERER=software|accelerated|auto nadpisuje domyślne zachowanie (auto: sonda GL w osobnym procesie).
     * Domyślnie: akcelerowany (GL), a w buildzie W PEŁNI STATYCZNYM (-DSILVER_STATIC_BUILD)
     * programowy — statyczny glibc nie potrafi dlopen-ować sterowników GL hosta (Mesa/libLLVM)
     * i kończy się to SIGSEGV / "double free or corruption". */
    const char *rpref = getenv("SILVER_RENDERER");
    int want_sw = 0;
    if (silver_is_static_exe()) want_sw = 1;
    if (rpref && strcmp(rpref, "software") == 0) want_sw = 1;
    if (rpref && strcmp(rpref, "accelerated") == 0) want_sw = 0;
    if (rpref && strcmp(rpref, "auto") == 0) want_sw = !silver_gl_probe();   /* 0.5: sonda w osobnym procesie */

    /* Renderer programowy: wyłącz też framebuffer z akcelerowanej tekstury. Domyślnie SDL przy
     * SDL_GetWindowSurface próbuje najpierw renderera GL (dlopen sterowników hosta) — w buildzie
     * statycznym to SIGSEGV w SDL_CreateRenderer. */
    if (want_sw) {
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    }

    SDL_Renderer *ren = NULL;
    SDL_Surface *wl_dummy = NULL;
    int is_wl = SDL_GetCurrentVideoDriver() && strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0;
    if (!want_sw)
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren && !is_wl) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren && is_wl) {
        /* 0.5: SDL2 nie ma renderera programowego dla okien Wayland → rysujemy do tekstury, a prezenter wl_shm wysyła piksele */
        wl_dummy = SDL_CreateRGBSurfaceWithFormat(0, 1, 1, 32, SDL_PIXELFORMAT_ARGB8888);
        if (wl_dummy) ren = SDL_CreateSoftwareRenderer(wl_dummy);
        if (getenv("SILVER_DEBUG")) fprintf(stderr, "[silver] Wayland bez OpenGL: renderer programowy + prezenter wl_shm\n");
    }
    if (!ren) {
        fprintf(stderr, "[silver] BŁĄD: SDL_CreateRenderer (%s): %s\n", SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?", SDL_GetError());
        if (wl_dummy) SDL_FreeSurface(wl_dummy);
        SDL_DestroyWindow(win); return -1;
    }

    if (getenv("SILVER_DEBUG")) {
        SDL_RendererInfo ri; const char *rn = "?";
        if (SDL_GetRendererInfo(ren, &ri) == 0) rn = ri.name;
        fprintf(stderr, "[silver] video=%s renderer=%s\n", SDL_GetCurrentVideoDriver(), rn);
    }
    SilverWindow *sw = &g_windows[slot];
    memset(sw, 0, sizeof(*sw));
    sw->used = 1; sw->open = 1; sw->win = win; sw->ren = ren;
    if (wl_dummy) {
        sw->wl_dummy = wl_dummy;
        if (!silver_wl_init(sw) || !silver_wl_sync(sw)) {
            fprintf(stderr, "[silver] BŁĄD: prezenter Wayland (wl_shm) nie wystartował\n");
            int others = 0; for (int k = 0; k < SILVER_MAX_WINDOWS; k++) if (g_windows[k].used && k != slot) others++;
            silver_wl_destroy(sw);
            if (sw->wl_tgt) SDL_DestroyTexture(sw->wl_tgt);
            SDL_DestroyRenderer(ren); SDL_FreeSurface(wl_dummy); SDL_DestroyWindow(win);
            memset(sw, 0, sizeof(*sw));
            static int fallback_done = 0;
            if (!fallback_done && !others && !getenv("SILVER_NO_X11_FALLBACK")) {
                fallback_done = 1;
                fprintf(stderr, "[silver] UWAGA: wracam do X11 (XWayland) — okno Wayland nie dało się utworzyć. Wyłącz zapas: SILVER_NO_X11_FALLBACK=1\n");
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
                SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11");
                if (SDL_InitSubSystem(SDL_INIT_VIDEO) == 0) return silver_window_create(title, w, h);
            }
            return -1;
        }
    }
    sw->win_id = SDL_GetWindowID(win);
    sw->scale_pct = 100;
    sw->font_base = 14;
    update_scale(sw);
    return slot;
}

/* path == "" → automatyczne wyszukanie fontu systemowego */
int silver_load_font(int h, const char *path, int size) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    const char *p = (path && path[0]) ? path : silver_find_system_font();
    if (getenv("SILVER_DEBUG"))
        fprintf(stderr, "[silver] font: %s (zadany: '%s', rozmiar %d)\n",
                p[0] ? p : "BRAK CZCIONKI — ustaw SILVER_FONT=/sciezka/do/font.ttf",
                path ? path : "", size);
    if (!p[0]) return 0;
    char *copy = strdup(p);
    if (!copy) return 0;
    flush_fonts(w);
    flush_texts(w);
    free(w->font_path);
    w->font_path = copy;
    w->font_base = size > 0 ? size : 14;
    return get_font(w, 0) != NULL;
}



/* ====================================================================
 *  0.3: backdrop-filter: blur() — rozmycie tego, co już narysowano pod prostokątem.
 *  Odczyt pikseli renderera → trzy przebiegi rozmycia pudełkowego (≈ Gauss) → tekstura → rysunek.
 * ==================================================================== */
static void box_blur_axis(Uint8 *src, Uint8 *dst, int w, int h, int r, int horiz) {
    int len = horiz ? w : h, lines = horiz ? h : w;
    int stride = horiz ? 4 : w * 4, step = horiz ? w * 4 : 4;
    for (int l = 0; l < lines; l++) {
        Uint8 *sp = src + (size_t)l * step, *dp = dst + (size_t)l * step;
        int acc[4] = {0, 0, 0, 0};
        for (int i = -r; i <= r; i++) {
            int k = i < 0 ? 0 : i >= len ? len - 1 : i;
            for (int c = 0; c < 4; c++) acc[c] += sp[(size_t)k * stride + c];
        }
        int n = 2 * r + 1;
        for (int i = 0; i < len; i++) {
            for (int c = 0; c < 4; c++) dp[(size_t)i * stride + c] = (Uint8)(acc[c] / n);
            int a = i - r, b = i + r + 1;
            a = a < 0 ? 0 : a; b = b >= len ? len - 1 : b;
            for (int c = 0; c < 4; c++) acc[c] += sp[(size_t)b * stride + c] - sp[(size_t)a * stride + c];
        }
    }
}

/* 0.5.3: rozmycie w zmniejszonej rozdzielczości. Pełny obszar (np. okno 1000x700 px) był rozmywany sześcioma przebiegami
 * w pełnej rozdzielczości w KAŻDEJ klatce. Rozmycie jest dolnoprzepustowe, więc wystarczy policzyć je na obrazie
 * zmniejszonym f razy (uśrednianie bloków f x f), z promieniem r/f, i przeskalować dwuliniowo. Koszt spada ok. f*f razy. */
static void bb_down(const Uint8 *src, int w, int h, Uint8 *dst, int sw, int sh, int f) {
    for (int y = 0; y < sh; y++) {
        int y0 = y * f, y1 = y0 + f; if (y1 > h) y1 = h;
        for (int x = 0; x < sw; x++) {
            int x0 = x * f, x1 = x0 + f; if (x1 > w) x1 = w;
            int acc[4] = {0, 0, 0, 0}, n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const Uint8 *p = src + ((size_t)yy * w + x0) * 4;
                for (int xx = x0; xx < x1; xx++, p += 4, n++) { acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; acc[3] += p[3]; }
            }
            Uint8 *d = dst + ((size_t)y * sw + x) * 4;
            if (n < 1) n = 1;
            for (int c = 0; c < 4; c++) d[c] = (Uint8)(acc[c] / n);
        }
    }
}
static void bb_up(const Uint8 *src, int sw, int sh, Uint8 *dst, int w, int h, int f) {
    for (int y = 0; y < h; y++) {
        int fy = ((2 * y + 1) * 256) / (2 * f) - 128;           /* pozycja w pikselach źródła x256 */
        if (fy < 0) fy = 0;
        int y0 = fy >> 8, wy = fy & 255, y1 = y0 + 1;
        if (y0 > sh - 1) y0 = sh - 1;
        if (y1 > sh - 1) y1 = sh - 1;
        for (int x = 0; x < w; x++) {
            int fx = ((2 * x + 1) * 256) / (2 * f) - 128;
            if (fx < 0) fx = 0;
            int x0 = fx >> 8, wx = fx & 255, x1 = x0 + 1;
            if (x0 > sw - 1) x0 = sw - 1;
            if (x1 > sw - 1) x1 = sw - 1;
            const Uint8 *p00 = src + ((size_t)y0 * sw + x0) * 4, *p10 = src + ((size_t)y0 * sw + x1) * 4;
            const Uint8 *p01 = src + ((size_t)y1 * sw + x0) * 4, *p11 = src + ((size_t)y1 * sw + x1) * 4;
            Uint8 *d = dst + ((size_t)y * w + x) * 4;
            for (int c = 0; c < 4; c++) {
                int top = p00[c] * (256 - wx) + p10[c] * wx, bot = p01[c] * (256 - wx) + p11[c] * wx;
                d[c] = (Uint8)((top * (256 - wy) + bot * wy) >> 16);
            }
        }
    }
}

int silver_backdrop_blur(int h, int x, int y, int w, int hh, int radius) {
    if (!VALID(h) || w <= 0 || hh <= 0 || radius <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    int sc = sw->scale_pct;
    SDL_Rect rc = { x * sc / 100, y * sc / 100, w * sc / 100, hh * sc / 100 };
    /* przytnij do powierzchni renderera */
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(sw->ren, &ow, &oh);
    if (rc.x < 0) { rc.w += rc.x; rc.x = 0; }
    if (rc.y < 0) { rc.h += rc.y; rc.y = 0; }
    if (rc.x + rc.w > ow) rc.w = ow - rc.x;
    if (rc.y + rc.h > oh) rc.h = oh - rc.y;
    if (rc.w < 2 || rc.h < 2 || (long)rc.w * rc.h > 8L * 1024 * 1024) return 0;
    size_t bytes = (size_t)rc.w * rc.h * 4;
    Uint8 *a = (Uint8 *)malloc(bytes), *b = (Uint8 *)malloc(bytes);
    if (!a || !b) { free(a); free(b); return 0; }
    if (SDL_RenderReadPixels(sw->ren, &rc, SDL_PIXELFORMAT_ABGR8888, a, rc.w * 4) != 0) { free(a); free(b); return 0; }
    int r = radius * sc / 100 / 2;
    if (r < 1) r = 1;
    if (r > 40) r = 40;
    int f = r >= 8 ? 4 : (r >= 4 ? 2 : 1);           /* 0.5.3: współczynnik zmniejszenia (patrz bb_down) */
    if (getenv("SILVER_BLUR_FULL")) f = 1;           /* diagnostyka: stary tor pełnej rozdzielczości */
    if (f > 1) {
        int sw2 = (rc.w + f - 1) / f, sh2 = (rc.h + f - 1) / f;
        Uint8 *s1 = (Uint8 *)malloc((size_t)sw2 * sh2 * 4), *s2 = (Uint8 *)malloc((size_t)sw2 * sh2 * 4);
        if (s1 && s2) {
            int rs = r / f; if (rs < 1) rs = 1;
            bb_down(a, rc.w, rc.h, s1, sw2, sh2, f);
            for (int pass = 0; pass < 3; pass++) {
                box_blur_axis(s1, s2, sw2, sh2, rs, 1);
                box_blur_axis(s2, s1, sw2, sh2, rs, 0);
            }
            bb_up(s1, sw2, sh2, a, rc.w, rc.h, f);
            f = -1;                                   /* gotowe */
        } else f = 1;
        free(s1); free(s2);
    }
    if (f == 1) {
        for (int pass = 0; pass < 3; pass++) {
            box_blur_axis(a, b, rc.w, rc.h, r, 1);
            box_blur_axis(b, a, rc.w, rc.h, r, 0);
        }
    }
    SDL_Texture *tex = SDL_CreateTexture(sw->ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, rc.w, rc.h);
    if (!tex) { free(a); free(b); return 0; }
    SDL_UpdateTexture(tex, NULL, a, rc.w * 4);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
    SDL_Rect dst = { rc.x * 100 / sc, rc.y * 100 / sc, rc.w * 100 / sc, rc.h * 100 / sc };
    SDL_RenderCopy(sw->ren, tex, NULL, &dst);
    SDL_DestroyTexture(tex);
    free(a); free(b);
    return 1;
}

/* ====================================================================
 *  0.3: WOFF 1.0 → SFNT (TTF/OTF). SDL_ttf nie czyta WOFF, więc przy rejestracji kroju plik
 *  jest dekompresowany (własny, mały inflate — bez zależności od zlib) do pliku tymczasowego.
 *  0.5: WOFF2 — silver_woff2.h (Brotli + transformacje glyf/loca/hmtx); przy buildzie bez libbrotlidec
 *  (SILVER_WOFF2 niezdefiniowane) rejestracja WOFF2 zwraca 0, a silnik wybiera inny wpis `src`.
 * ==================================================================== */
#include "silver_woff2.h"
typedef struct { const unsigned char *in; size_t inlen, pos; int bit, bitcnt; unsigned char *out; size_t outlen, outpos; int err; } Inf;

static int inf_bit(Inf *s) {
    if (s->bitcnt == 0) {
        if (s->pos >= s->inlen) { s->err = 1; return 0; }
        s->bit = s->in[s->pos++]; s->bitcnt = 8;
    }
    int b = s->bit & 1; s->bit >>= 1; s->bitcnt--;
    return b;
}
static int inf_bits(Inf *s, int n) { int v = 0; for (int i = 0; i < n; i++) v |= inf_bit(s) << i; return v; }

typedef struct { short count[16]; short sym[288]; } InfHuff;
static void inf_build(InfHuff *h, const unsigned char *len, int n) {
    short offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = offs[i] + h->count[i];
    for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (short)i;
}
static int inf_decode(Inf *s, const InfHuff *h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l <= 15; l++) {
        code |= inf_bit(s);
        int cnt = h->count[l];
        if (code - cnt < first) return h->sym[index + (code - first)];
        index += cnt; first += cnt; first <<= 1; code <<= 1;
        if (s->err) return -1;
    }
    return -1;
}
static int inf_codes(Inf *s, const InfHuff *lit, const InfHuff *dist) {
    static const short lbase[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short lext[]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short dbase[] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short dext[]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    for (;;) {
        int sym = inf_decode(s, lit);
        if (sym < 0 || s->err) return -1;
        if (sym < 256) {
            if (s->outpos >= s->outlen) return -1;
            s->out[s->outpos++] = (unsigned char)sym;
        } else if (sym == 256) return 0;
        else {
            sym -= 257;
            if (sym >= 29) return -1;
            int len = lbase[sym] + inf_bits(s, lext[sym]);
            int ds = inf_decode(s, dist);
            if (ds < 0 || ds >= 30) return -1;
            size_t dd = (size_t)(dbase[ds] + inf_bits(s, dext[ds]));
            if (dd > s->outpos || s->outpos + (size_t)len > s->outlen) return -1;
            for (int i = 0; i < len; i++) { s->out[s->outpos] = s->out[s->outpos - dd]; s->outpos++; }
        }
    }
}
/* zlib (RFC 1950) → surowe bajty; zwraca liczbę bajtów albo -1 */
static long inf_zlib(const unsigned char *in, size_t inlen, unsigned char *out, size_t outlen) {
    if (inlen < 2) return -1;
    Inf s; memset(&s, 0, sizeof s);
    s.in = in; s.inlen = inlen; s.pos = 2; s.out = out; s.outlen = outlen;
    int last;
    do {
        last = inf_bit(&s);
        int type = inf_bits(&s, 2);
        if (s.err) return -1;
        if (type == 0) {
            s.bitcnt = 0;
            if (s.pos + 4 > s.inlen) return -1;
            unsigned len = s.in[s.pos] | (s.in[s.pos + 1] << 8);
            s.pos += 4;
            if (s.pos + len > s.inlen || s.outpos + len > s.outlen) return -1;
            memcpy(s.out + s.outpos, s.in + s.pos, len);
            s.pos += len; s.outpos += len;
        } else if (type == 1 || type == 2) {
            InfHuff lit, dist;
            unsigned char lens[320];
            if (type == 1) {
                int i = 0;
                for (; i < 144; i++) lens[i] = 8;
                for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7;
                for (; i < 288; i++) lens[i] = 8;
                inf_build(&lit, lens, 288);
                for (i = 0; i < 30; i++) lens[i] = 5;
                inf_build(&dist, lens, 30);
            } else {
                static const unsigned char order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
                int nlen = inf_bits(&s, 5) + 257, ndist = inf_bits(&s, 5) + 1, ncode = inf_bits(&s, 4) + 4;
                if (nlen > 286 || ndist > 30) return -1;
                unsigned char cl[19] = {0};
                for (int i = 0; i < ncode; i++) cl[order[i]] = (unsigned char)inf_bits(&s, 3);
                InfHuff ch; inf_build(&ch, cl, 19);
                int idx = 0;
                while (idx < nlen + ndist) {
                    int sym = inf_decode(&s, &ch);
                    if (sym < 0) return -1;
                    if (sym < 16) lens[idx++] = (unsigned char)sym;
                    else {
                        int prev = 0, rep;
                        if (sym == 16) { if (idx == 0) return -1; prev = lens[idx - 1]; rep = 3 + inf_bits(&s, 2); }
                        else if (sym == 17) rep = 3 + inf_bits(&s, 3);
                        else rep = 11 + inf_bits(&s, 7);
                        if (idx + rep > nlen + ndist) return -1;
                        while (rep--) lens[idx++] = (unsigned char)prev;
                    }
                }
                inf_build(&lit, lens, nlen);
                inf_build(&dist, lens + nlen, ndist);
            }
            if (inf_codes(&s, &lit, &dist) != 0) return -1;
        } else return -1;
    } while (!last);
    return (long)s.outpos;
}

static unsigned be32(const unsigned char *p) { return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static void put32(unsigned char *p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put16(unsigned char *p, unsigned v) { p[0] = v >> 8; p[1] = v; }

/* Konwertuje plik WOFF 1.0 `in_path` na SFNT w `out_path`. 1 = ok, 0 = błąd / nie WOFF / WOFF2. */
int silver_woff_to_sfnt(const char *in_path, const char *out_path) {
    FILE *f = vfs_fopen_rb(in_path);
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 44 || n > 64 * 1024 * 1024) { fclose(f); return 0; }
    unsigned char *buf = (unsigned char *)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return 0; }
    fclose(f);
    if (memcmp(buf, "wOFF", 4) != 0) { free(buf); return 0; }
    unsigned flavor = be32(buf + 4), total = be32(buf + 16);
    int nt = (buf[12] << 8) | buf[13];
    if (nt <= 0 || nt > 64 || (long)(44 + nt * 20) > n || total < 12 || total > 128u * 1024 * 1024) { free(buf); return 0; }
    unsigned char *out = (unsigned char *)calloc(1, (size_t)total + 8);
    if (!out) { free(buf); return 0; }
    int sr = 1, es = 0; while (sr * 2 <= nt) { sr *= 2; es++; }
    put32(out, flavor); put16(out + 4, nt); put16(out + 6, sr * 16); put16(out + 8, es); put16(out + 10, nt * 16 - sr * 16);
    size_t dpos = 12 + (size_t)nt * 16;
    int ok = 1;
    for (int i = 0; i < nt && ok; i++) {
        const unsigned char *e = buf + 44 + i * 20;
        unsigned off = be32(e + 4), comp = be32(e + 8), orig = be32(e + 12), sum = be32(e + 16);
        if ((unsigned long)off + comp > (unsigned long)n || dpos + orig > total) { ok = 0; break; }
        if (comp < orig) { if (inf_zlib(buf + off, comp, out + dpos, orig) != (long)orig) { ok = 0; break; } }
        else if (comp == orig) memcpy(out + dpos, buf + off, orig);
        else { ok = 0; break; }
        unsigned char *rec = out + 12 + i * 16;
        memcpy(rec, e, 4); put32(rec + 4, sum); put32(rec + 8, (unsigned)dpos); put32(rec + 12, orig);
        dpos += (orig + 3u) & ~3u;
    }
    if (ok) {
        FILE *o = fopen(out_path, "wb");
        if (!o) ok = 0; else { ok = fwrite(out, 1, dpos < total ? dpos : total, o) == (dpos < total ? dpos : total); fclose(o); }
    }
    free(out); free(buf);
    return ok;
}

/* Jeśli `path` to WOFF — zdekoduj do pliku tymczasowego i zwróć jego ścieżkę (strdup); inaczej strdup(path). */
static char *woff_resolve(const char *path) {
    FILE *f = vfs_fopen_rb(path);
    unsigned char magic[4] = {0};
    if (f) { size_t r = fread(magic, 1, 4, f); (void)r; fclose(f); }
    if (memcmp(magic, "wOF2", 4) == 0) {                /* 0.5: WOFF2 → SFNT (Brotli); bez SILVER_WOFF2 zwraca NULL */
        FILE *wf = vfs_fopen_rb(path);
        if (!wf) return NULL;
        fseek(wf, 0, SEEK_END); long wn = ftell(wf); fseek(wf, 0, SEEK_SET);
        if (wn < 48 || wn > 64 * 1024 * 1024) { fclose(wf); return NULL; }
        unsigned char *wb = (unsigned char *)malloc((size_t)wn), *sf = NULL; size_t sn = 0;
        if (!wb || fread(wb, 1, (size_t)wn, wf) != (size_t)wn) { free(wb); fclose(wf); return NULL; }
        fclose(wf);
        int dok = silver_woff2_decode(wb, (size_t)wn, &sf, &sn);
        free(wb);
        if (!dok) return NULL;
        char wtmp[1100];
        const char *wdir = getenv("TMPDIR"); if (!wdir || !wdir[0]) wdir = "/tmp";
        Uint32 wh = 2166136261u; for (const char *c = path; *c; c++) { wh ^= (unsigned char)*c; wh *= 16777619u; }
        snprintf(wtmp, sizeof wtmp, "%s/silver-woff2-%08x.ttf", wdir, (unsigned)wh);
        FILE *wo = fopen(wtmp, "wb");
        int wok = wo && fwrite(sf, 1, sn, wo) == sn;
        if (wo) fclose(wo);
        free(sf);
        return wok ? strdup(wtmp) : NULL;
    }
    if (memcmp(magic, "wOFF", 4) != 0) return strdup(path);
    char tmp[1100];
    const char *dir = getenv("TMPDIR"); if (!dir || !dir[0]) dir = "/tmp";
    Uint32 hsh = 2166136261u; for (const char *c = path; *c; c++) { hsh ^= (unsigned char)*c; hsh *= 16777619u; }
    snprintf(tmp, sizeof tmp, "%s/silver-woff-%08x.ttf", dir, (unsigned)hsh);
    if (!silver_woff_to_sfnt(path, tmp)) return NULL;
    return strdup(tmp);
}

/* 0.3: rejestruje plik czcionki dla rodziny `key` i wariantu (bold/italic).
 * Zwraca 1 przy powodzeniu. Powtórna rejestracja tego samego wariantu go podmienia. */
int silver_font_register(int h, int key, const char *path, int bold, int italic) {
    if (!VALID(h) || key <= 0 || key > 0x7FFF || !path || !path[0]) return 0;
    SilverWindow *w = &g_windows[h];
    FILE *probe = vfs_fopen_rb(path);
    if (!probe) return 0;
    fclose(probe);
    int fi = -1;
    for (int i = 0; i < w->fam_count; i++) if (w->fams[i].key == key) { fi = i; break; }
    if (fi < 0) {
        if (w->fam_count >= SILVER_MAX_FAMILIES) return 0;
        fi = w->fam_count++;
        memset(&w->fams[fi], 0, sizeof(SilverFamily));
        w->fams[fi].key = key;
    }
    int variant = (bold ? 1 : 0) | (italic ? 2 : 0);
    char *copy = woff_resolve(path);   /* WOFF → tymczasowy SFNT; WOFF2/uszkodzony → NULL */
    if (!copy) return 0;
    free(w->fams[fi].paths[variant]);
    w->fams[fi].paths[variant] = copy;
    flush_fonts(w);
    flush_texts(w);
    return 1;
}

int silver_is_open(int h) { return VALID(h) ? g_windows[h].open : 0; }

int silver_get_width(int h) {
    if (!VALID(h)) return 0;
    int w = 0, hh = 0; SDL_GetWindowSize(g_windows[h].win, &w, &hh); return w;
}
int silver_get_height(int h) {
    if (!VALID(h)) return 0;
    int w = 0, hh = 0; SDL_GetWindowSize(g_windows[h].win, &w, &hh); return hh;
}
/* 100 = 1x, 200 = 2x (HiDPI/Retina) */
int silver_get_scale(int h) { return VALID(h) ? g_windows[h].scale_pct : 100; }

int silver_set_title(int h, const char *t) {
    if (!VALID(h)) return 0;
    SDL_SetWindowTitle(g_windows[h].win, t ? t : ""); return 1;
}
int silver_set_min_size(int h, int w, int hh) {
    if (!VALID(h)) return 0;
    SDL_SetWindowMinimumSize(g_windows[h].win, w, hh); return 1;
}
int silver_set_max_size(int h, int w, int hh) {
    if (!VALID(h)) return 0;
    SDL_SetWindowMaximumSize(g_windows[h].win, w, hh); return 1;
}
int silver_set_size(int h, int w, int hh) {
    if (!VALID(h)) return 0;
    SDL_SetWindowSize(g_windows[h].win, w, hh); return 1;
}
int silver_set_position(int h, int x, int y) {
    if (!VALID(h)) return 0;
    SDL_SetWindowPosition(g_windows[h].win, x, y); return 1;
}
int silver_get_x(int h) {
    if (!VALID(h)) return 0;
    int x = 0, y = 0; SDL_GetWindowPosition(g_windows[h].win, &x, &y); return x;
}
int silver_get_y(int h) {
    if (!VALID(h)) return 0;
    int x = 0, y = 0; SDL_GetWindowPosition(g_windows[h].win, &x, &y); return y;
}
int silver_set_fullscreen(int h, int on) {
    if (!VALID(h)) return 0;
    return SDL_SetWindowFullscreen(g_windows[h].win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0;
}
int silver_is_fullscreen(int h) {
    if (!VALID(h)) return 0;
    return (SDL_GetWindowFlags(g_windows[h].win) & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 1 : 0;
}
int silver_set_resizable(int h, int on) {
    if (!VALID(h)) return 0;
    SDL_SetWindowResizable(g_windows[h].win, on ? SDL_TRUE : SDL_FALSE); return 1;
}
int silver_set_bordered(int h, int on) {
    if (!VALID(h)) return 0;
    SDL_SetWindowBordered(g_windows[h].win, on ? SDL_TRUE : SDL_FALSE); return 1;
}
/* ====================================================================
 *  0.5 — okna bez ramki: obszary przeciągania (CSS `app-region: drag|no-drag`)
 *  i uchwyty zmiany rozmiaru. Działa na Waylandzie (xdg_toplevel_move/resize)
 *  i X11 (_NET_WM_MOVERESIZE) przez SDL_SetWindowHitTest.
 *  spec: "x,y,w,h,k;x,y,w,h,k;…"  (k: 0 = przeciąganie, 1 = bez przeciągania)
 * ==================================================================== */
#define SILVER_MAX_DRAG 48
typedef struct { int n; int rect[SILVER_MAX_DRAG][5]; int resize_border; } SilverDrag;
static SilverDrag g_drag[SILVER_MAX_WINDOWS];

static SDL_HitTestResult SDLCALL drag_hit(SDL_Window *win, const SDL_Point *p, void *data) {
    SilverDrag *d = (SilverDrag *)data;
    int ww = 0, wh = 0;
    SDL_GetWindowSize(win, &ww, &wh);
    int rb = d->resize_border;
    if (rb > 0 && !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) &&
        (SDL_GetWindowFlags(win) & SDL_WINDOW_RESIZABLE)) {
        int l = p->x < rb, r = p->x >= ww - rb, t = p->y < rb, b = p->y >= wh - rb;
        if (t && l) return SDL_HITTEST_RESIZE_TOPLEFT;
        if (t && r) return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (b && l) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (b && r) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (t) return SDL_HITTEST_RESIZE_TOP;
        if (b) return SDL_HITTEST_RESIZE_BOTTOM;
        if (l) return SDL_HITTEST_RESIZE_LEFT;
        if (r) return SDL_HITTEST_RESIZE_RIGHT;
    }
    int drag = 0;
    for (int i = 0; i < d->n; i++) {
        const int *q = d->rect[i];
        if (p->x >= q[0] && p->y >= q[1] && p->x < q[0] + q[2] && p->y < q[1] + q[3]) {
            if (q[4] == 1) return SDL_HITTEST_NORMAL;   /* no-drag wygrywa */
            drag = 1;
        }
    }
    return drag ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

/* resize_border: grubość uchwytu zmiany rozmiaru w px (0 = brak) */
int silver_set_drag_regions(int h, const char *spec, int resize_border) {
    if (!VALID(h)) return 0;
    SilverDrag *d = &g_drag[h];
    d->n = 0; d->resize_border = resize_border < 0 ? 0 : resize_border;
    if (spec) {
        const char *c = spec;
        while (*c && d->n < SILVER_MAX_DRAG) {
            int v[5] = {0,0,0,0,0}, got = 0;
            char *e;
            for (; got < 5; got++) {
                v[got] = (int)strtol(c, &e, 10);
                if (e == c) break;
                c = e; if (*c == ',') c++; else break;
            }
            if (got >= 3) { memcpy(d->rect[d->n], v, sizeof v); d->n++; }
            while (*c && *c != ';') c++;
            if (*c == ';') c++;
        }
    }
    if (d->n == 0 && d->resize_border == 0) return SDL_SetWindowHitTest(g_windows[h].win, NULL, NULL) == 0;
    return SDL_SetWindowHitTest(g_windows[h].win, drag_hit, d) == 0;
}

/* ====================================================================
 *  0.5 — pojedyncza instancja aplikacji (gniazdo UNIX w $XDG_RUNTIME_DIR)
 *  silver_single_instance(id, args): 1 = jesteśmy pierwszą instancją (nasłuchujemy),
 *  0 = istnieje już instancja — `args` (argv rozdzielone \n) zostały jej przekazane.
 *  silver_single_poll(): "" albo argumenty kolejnego uruchomienia (do zdarzenia second_instance).
 * ==================================================================== */
static int  g_si_fd = -1;
static char g_si_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static char g_si_buf[4096];

static int si_path(const char *id) {
    const char *rd = getenv("XDG_RUNTIME_DIR");
    if (!rd || !rd[0]) rd = "/tmp";
    char clean[64]; int n = 0;
    for (const char *c = id; *c && n < 60; c++) clean[n++] = (isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_') ? *c : '_';
    clean[n] = 0;
    int r = snprintf(g_si_path, sizeof g_si_path, "%s/silver-%s-%u.sock", rd, clean, (unsigned)getuid());
    return r > 0 && (size_t)r < sizeof g_si_path;
}

int silver_single_instance(const char *id, const char *args) {
#ifdef _WIN32
    (void)id; (void)args; return 1;
#else
    if (!id || !id[0] || !si_path(id)) return 1;
    struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_si_path);
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c >= 0 && connect(c, (struct sockaddr *)&a, sizeof a) == 0) {
        const char *m = args ? args : "";
        size_t len = strlen(m), off = 0;
        while (off < len) { ssize_t w = write(c, m + off, len - off); if (w <= 0) break; off += (size_t)w; }
        close(c);
        return 0;                                   /* inna instancja żyje */
    }
    if (c >= 0) close(c);
    unlink(g_si_path);                              /* martwe gniazdo po awarii */
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return 1;
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 4) != 0) { close(s); return 1; }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    fcntl(s, F_SETFD, FD_CLOEXEC);
    g_si_fd = s;
    return 1;
#endif
}

const char *silver_single_poll(void) {
#ifndef _WIN32
    g_si_buf[0] = 0;
    if (g_si_fd < 0) return g_si_buf;
    int c = accept(g_si_fd, NULL, NULL);
    if (c < 0) return g_si_buf;
    fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
    size_t n = 0;
    for (int tries = 0; tries < 50 && n < sizeof g_si_buf - 1; tries++) {   /* ≤ ~50 ms na klienta */
        ssize_t r = read(c, g_si_buf + n, sizeof g_si_buf - 1 - n);
        if (r > 0) { n += (size_t)r; continue; }
        if (r == 0) break;
        if (errno == EAGAIN || errno == EWOULDBLOCK) { SDL_Delay(1); continue; }
        break;
    }
    g_si_buf[n] = 0;
    close(c);
#else
    g_si_buf[0] = 0;
#endif
    return g_si_buf;
}

int silver_single_release(void) {
#ifndef _WIN32
    if (g_si_fd >= 0) { close(g_si_fd); g_si_fd = -1; unlink(g_si_path); }
#endif
    return 1;
}

int silver_set_always_on_top(int h, int on) {
#if SDL_VERSION_ATLEAST(2, 0, 16)
    if (!VALID(h)) return 0;
    SDL_SetWindowAlwaysOnTop(g_windows[h].win, on ? SDL_TRUE : SDL_FALSE); return 1;
#else
    (void)h; (void)on; return 0;
#endif
}
int silver_set_opacity(int h, int pct) {
    if (!VALID(h)) return 0;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return SDL_SetWindowOpacity(g_windows[h].win, pct / 100.0f) == 0;
}
int silver_maximize(int h) { if (!VALID(h)) return 0; SDL_MaximizeWindow(g_windows[h].win); return 1; }
int silver_minimize(int h) { if (!VALID(h)) return 0; SDL_MinimizeWindow(g_windows[h].win); return 1; }
int silver_restore(int h)  { if (!VALID(h)) return 0; SDL_RestoreWindow(g_windows[h].win);  return 1; }
int silver_raise(int h)    { if (!VALID(h)) return 0; SDL_RaiseWindow(g_windows[h].win);    return 1; }
int silver_show(int h)     { if (!VALID(h)) return 0; SDL_ShowWindow(g_windows[h].win);     return 1; }
int silver_hide(int h)     { if (!VALID(h)) return 0; SDL_HideWindow(g_windows[h].win);     return 1; }

int silver_set_icon(int h, const char *path) {
    if (!VALID(h) || !path || !path[0]) return 0;
    SDL_Surface *s = silver_img_load(path);
    if (!s) return 0;
    SDL_SetWindowIcon(g_windows[h].win, s);
    SDL_FreeSurface(s);
    return 1;
}

static void grad_cache_purge(SDL_Renderer *ren);
static void svg_cache_purge(SDL_Renderer *ren);

int silver_window_close(int h) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    grad_cache_purge(w->ren);
    svg_cache_purge(w->ren);
    flush_fonts(w);
    flush_texts(w);
    for (int i = 0; i < SILVER_IMAGE_CACHE; i++) {
        if (w->images[i].tex) SDL_DestroyTexture(w->images[i].tex);
        free(w->images[i].path);
    }
    free(w->font_path);
    for (int fi = 0; fi < w->fam_count; fi++)
        for (int vi = 0; vi < 4; vi++) free(w->fams[fi].paths[vi]);
    silver_wl_destroy(w);
    if (w->wl_tgt) SDL_DestroyTexture(w->wl_tgt);
    SDL_DestroyRenderer(w->ren);
    if (w->wl_dummy) SDL_FreeSurface(w->wl_dummy);
    SDL_DestroyWindow(w->win);
    memset(w, 0, sizeof(*w));
    return 1;
}

int silver_delay(int ms) { SDL_Delay((Uint32)(ms > 0 ? ms : 0)); return 1; }
int silver_ticks(void)   { return (int)(SDL_GetTicks() & 0x7fffffff); }
/* Rezydentna pamięć procesu w MB (z /proc/self/statm; fs::read na plikach /proc zwraca pusty napis, bo ich rozmiar to 0). 0 = nieznana. */
int silver_rss_mb(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    long total = 0, res = 0;
    if (!f) return 0;
    if (fscanf(f, "%ld %ld", &total, &res) != 2) res = 0;
    fclose(f);
    long ps = sysconf(_SC_PAGESIZE);
    return (int)((res * (ps > 0 ? ps : 4096)) / 1048576);
}

/* ====================================================================
 *  Zdarzenia: SDL → kolejki per okno
 *  Kody: 0 brak, 1 QUIT/CLOSE, 2 MOUSE_DOWN, 3 MOUSE_UP, 4 MOUSE_MOVE,
 *        5 KEY_DOWN, 6 RESIZE, 7 TEXT_INPUT, 8 MOUSE_WHEEL,
 *        9 FOCUS_GAINED, 10 FOCUS_LOST, 11 KEY_UP, 12 DROP_FILE,
 *        13 TEXT_EDITING (IME), 14 DROP_TEXT, 15 EXPOSED, 16 LEAVE
 *  Payloady (pola rozdzielone '|'):
 *    2/3  x|y|button|clicks|mods      4 x|y|buttons|mods
 *    5/11 mods|repeat|keycode|scancode
 *    6    w|h|scale_pct               7 0|0|tekst
 *    8    dx|dy|mods|x|y (dx/dy w px) 12/14 0|0|ścieżka / tekst
 *    13   start|length|tekst
 *  mods: 1 shift, 2 ctrl, 4 alt, 8 gui (cmd/win)
 * ==================================================================== */
static int mods_now(void) {
    SDL_Keymod m = SDL_GetModState();
    int r = 0;
    if (m & KMOD_SHIFT) r |= 1;
    if (m & KMOD_CTRL)  r |= 2;
    if (m & KMOD_ALT)   r |= 4;
    if (m & KMOD_GUI)   r |= 8;
    return r;
}

static SilverWindow *by_window_id(Uint32 id) {
    for (int i = 0; i < SILVER_MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].win_id == id) return &g_windows[i];
    return NULL;
}

static void push_ev(SilverWindow *w, int code, const char *fmt, ...) {
    if (!w) return;
    char buf[SILVER_EV_PAYLOAD];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    /* scalanie ruchów myszy — ostatni wygrywa */
    if (code == 4 && w->q_count > 0) {
        SilverEv *last = &w->queue[(w->q_head + w->q_count - 1) % SILVER_EV_QUEUE];
        if (last->code == 4) { memcpy(last->payload, buf, sizeof(buf)); return; }
    }
    if (w->q_count >= SILVER_EV_QUEUE) {
        /* pełna: zgub najstarsze (nigdy nie blokuj pętli) */
        w->q_head = (w->q_head + 1) % SILVER_EV_QUEUE;
        w->q_count--;
    }
    SilverEv *e = &w->queue[(w->q_head + w->q_count) % SILVER_EV_QUEUE];
    e->code = code;
    memcpy(e->payload, buf, sizeof(buf));
    w->q_count++;
}

static void route(SDL_Event *e) {
    SilverWindow *w;
    switch (e->type) {
    case SDL_QUIT:
        for (int i = 0; i < SILVER_MAX_WINDOWS; i++)
            if (g_windows[i].used) push_ev(&g_windows[i], 1, "0|0|0");
        break;
    case SDL_FINGERDOWN:
    case SDL_FINGERMOTION:
    case SDL_FINGERUP: {                    /* 0.4: gesty dotykowe (touch-action) */
        w = by_window_id(e->tfinger.windowID);
        if (!w) break;
        int ww = 0, wh = 0;
        SDL_GetWindowSize(w->win, &ww, &wh);
        push_ev(w, e->type == SDL_FINGERDOWN ? 18 : e->type == SDL_FINGERMOTION ? 19 : 20, "%d|%d|%d",
                (int)e->tfinger.fingerId, (int)(e->tfinger.x * ww), (int)(e->tfinger.y * wh));
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
        if (e->button.which == SDL_TOUCH_MOUSEID) break;   /* mysz emulowana z dotyku: obsługują ją zdarzenia palców */
        push_ev(by_window_id(e->button.windowID), 2, "%d|%d|%d|%d|%d",
                e->button.x, e->button.y, e->button.button, e->button.clicks, mods_now());
        break;
    case SDL_MOUSEBUTTONUP:
        if (e->button.which == SDL_TOUCH_MOUSEID) break;
        push_ev(by_window_id(e->button.windowID), 3, "%d|%d|%d|%d|%d",
                e->button.x, e->button.y, e->button.button, e->button.clicks, mods_now());
        break;
    case SDL_MOUSEMOTION:
        if (e->motion.which == SDL_TOUCH_MOUSEID) break;
        push_ev(by_window_id(e->motion.windowID), 4, "%d|%d|%u|%d",
                e->motion.x, e->motion.y, (unsigned)e->motion.state, mods_now());
        break;
    case SDL_MOUSEWHEEL: {
        int dx = e->wheel.x, dy = e->wheel.y;
        if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) { dx = -dx; dy = -dy; }
        int mx = 0, my = 0; SDL_GetMouseState(&mx, &my);
        push_ev(by_window_id(e->wheel.windowID), 8, "%d|%d|%d|%d|%d",
                dx * 24, dy * 24, mods_now(), mx, my);
        break;
    }
    case SDL_KEYDOWN:
        push_ev(by_window_id(e->key.windowID), 5, "%d|%d|%d|%d",
                mods_now(), (int)e->key.repeat, (int)e->key.keysym.sym, (int)e->key.keysym.scancode);
        break;
    case SDL_KEYUP:
        push_ev(by_window_id(e->key.windowID), 11, "%d|%d|%d|%d",
                mods_now(), 0, (int)e->key.keysym.sym, (int)e->key.keysym.scancode);
        break;
    case SDL_TEXTINPUT:
        push_ev(by_window_id(e->text.windowID), 7, "0|0|%s", e->text.text);
        break;
    case SDL_TEXTEDITING:
        push_ev(by_window_id(e->edit.windowID), 13, "%d|%d|%s",
                e->edit.start, e->edit.length, e->edit.text);
        break;
    case SDL_DROPFILE:
        w = by_window_id(e->drop.windowID);
        if (!w) { for (int i = 0; i < SILVER_MAX_WINDOWS; i++) if (g_windows[i].used) { w = &g_windows[i]; break; } }
        if (e->drop.file) { push_ev(w, 12, "0|0|%s", e->drop.file); SDL_free(e->drop.file); }
        break;
    case SDL_DROPTEXT:
        w = by_window_id(e->drop.windowID);
        if (!w) { for (int i = 0; i < SILVER_MAX_WINDOWS; i++) if (g_windows[i].used) { w = &g_windows[i]; break; } }
        if (e->drop.file) { push_ev(w, 14, "0|0|%s", e->drop.file); SDL_free(e->drop.file); }
        break;
    case SDL_WINDOWEVENT:
        w = by_window_id(e->window.windowID);
        if (!w) break;
        switch (e->window.event) {
        case SDL_WINDOWEVENT_CLOSE:
            push_ev(w, 1, "0|0|0"); break;
        case SDL_WINDOWEVENT_SIZE_CHANGED:
        case SDL_WINDOWEVENT_DISPLAY_CHANGED:
            if (w->wl) silver_wl_sync(w);          /* 0.5: tekstura docelowa i bufory wl_shm zgodne z nowym rozmiarem */
            update_scale(w);
            push_ev(w, 6, "%d|%d|%d", silver_get_width((int)(w - g_windows)),
                    silver_get_height((int)(w - g_windows)), w->scale_pct);
            break;
        case SDL_WINDOWEVENT_FOCUS_GAINED: push_ev(w, 9, "0|0|0"); break;
        case SDL_WINDOWEVENT_FOCUS_LOST:   push_ev(w, 10, "0|0|0"); break;
        case SDL_WINDOWEVENT_EXPOSED:
        case SDL_WINDOWEVENT_RESTORED:
        case SDL_WINDOWEVENT_SHOWN:        push_ev(w, 15, "0|0|0"); break;
        case SDL_WINDOWEVENT_LEAVE:        push_ev(w, 16, "0|0|0"); break;
        default: break;
        }
        break;
    default: break;
    }
}

static int pump(int timeout_ms) {
    SDL_Event e;
    int got = 0;
    if (timeout_ms > 0) {
        if (SDL_WaitEventTimeout(&e, timeout_ms)) { route(&e); got = 1; }
    }
    while (SDL_PollEvent(&e)) { route(&e); got = 1; }
    return got;
}

/* Czeka (maks. ms) na jakiekolwiek zdarzenie i rozdziela je do okien.
 * Zwraca true, jeśli cokolwiek przyszło. Pętla aplikacji woła to zamiast
 * sztywnego silver_delay(16) — brak zdarzeń = brak zużycia CPU. */
int silver_wait_event(int ms) {
    if (!g_sdl_ready) return 0;
    return pump(ms);
}

/* 0.4: wstrzykuje zdarzenie palca (kind: 0 = down, 1 = move, 2 = up; x,y w pikselach okna) — testy i automatyzacja. */
int silver_inject_touch(int h, int kind, int finger, int x, int y) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    int ww = 0, wh = 0;
    SDL_GetWindowSize(w->win, &ww, &wh);
    if (ww <= 0 || wh <= 0) return 0;
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = kind == 0 ? SDL_FINGERDOWN : kind == 1 ? SDL_FINGERMOTION : SDL_FINGERUP;
    ev.tfinger.windowID = SDL_GetWindowID(w->win);
    ev.tfinger.fingerId = (SDL_FingerID)finger;
    ev.tfinger.x = (float)x / (float)ww;
    ev.tfinger.y = (float)y / (float)wh;
    route(&ev);
    return 1;
}

int silver_poll_event(int h) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    if (w->q_count == 0) pump(0);
    if (w->q_count == 0) return 0;
    w->cur = w->queue[w->q_head];
    w->q_head = (w->q_head + 1) % SILVER_EV_QUEUE;
    w->q_count--;
    if (w->cur.code == 1) w->open = 0;
    return w->cur.code;
}

const char *silver_event_payload(int h) {
    return VALID(h) ? g_windows[h].cur.payload : "";
}

/* Diagnostyka: SILVER_DEBUG=2 → na stderr liczba wywołań rysowania na klatkę (pierwsze klatki
 * i co 120.). Pokazuje, czy silnik w ogóle zleca rysowanie (pusty ekran = 0 prostokątów/tekstów). */
static int g_dbg_level = -1;
static long g_dbg_frame = 0;
static int g_cnt_clear, g_cnt_rect, g_cnt_text, g_cnt_image, g_cnt_other;
static int dbg_level(void) {
    if (g_dbg_level < 0) { const char *e = getenv("SILVER_DEBUG"); g_dbg_level = e ? (atoi(e) > 0 ? atoi(e) : 1) : 0; }
    return g_dbg_level;
}
#define CNT(x) do { x++; } while (0)

/* ====================================================================
 *  Rysowanie (współrzędne logiczne)
 * ==================================================================== */
int silver_clear(int h, int r, int g, int b) {
    CNT(g_cnt_clear);
    if (!VALID(h)) return 0;
    SDL_SetRenderDrawColor(g_windows[h].ren, r, g, b, 255);
    SDL_RenderClear(g_windows[h].ren);
    return 1;
}

static void set_col(SilverWindow *w, int r, int g, int b, int a) {
    SDL_SetRenderDrawBlendMode(w->ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(w->ren, r, g, b, a);
}

int silver_fill_rect(int h, int x, int y, int w, int rh, int r, int g, int b, int a) {
    CNT(g_cnt_rect);
    if (!VALID(h) || w <= 0 || rh <= 0) return 0;
    set_col(&g_windows[h], r, g, b, a);
    SDL_Rect rect = { x, y, w, rh };
    SDL_RenderFillRect(g_windows[h].ren, &rect);
    return 1;
}

int silver_stroke_rect(int h, int x, int y, int w, int rh, int r, int g, int b, int a) {
    CNT(g_cnt_other);
    if (!VALID(h) || w <= 0 || rh <= 0) return 0;
    set_col(&g_windows[h], r, g, b, a);
    SDL_Rect rect = { x, y, w, rh };
    SDL_RenderDrawRect(g_windows[h].ren, &rect);
    return 1;
}

/* wcięcie wiersza `j` (0..hh-1) zaokrąglonego prostokąta o promieniu rad */
static int row_inset(int j, int hh, int rad) {
    if (rad <= 0) return 0;
    int dy;
    if (j < rad) dy = rad - j;
    else if (j >= hh - rad) dy = j - (hh - rad) + 1;
    else return 0;
    float fy = (float)dy - 0.5f;
    float fr = (float)rad;
    float inset = fr - sqrtf(fmaxf(fr * fr - fy * fy, 0.0f));
    return (int)ceilf(inset - 0.25f);
}

static int clamp_radius(int rad, int w, int hh) {
    int m = (w < hh ? w : hh) / 2;
    if (rad > m) rad = m;
    return rad < 0 ? 0 : rad;
}

int silver_fill_round_rect(int h, int x, int y, int w, int hh, int rad,
                           int r, int g, int b, int a) {
    CNT(g_cnt_rect);
    if (!VALID(h) || w <= 0 || hh <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    rad = clamp_radius(rad, w, hh);
    set_col(sw, r, g, b, a);
    if (rad == 0) {
        SDL_Rect rc = { x, y, w, hh };
        SDL_RenderFillRect(sw->ren, &rc);
        return 1;
    }
    for (int j = 0; j < rad; j++) {
        int in = row_inset(j, hh, rad);
        SDL_Rect rc = { x + in, y + j, w - 2 * in, 1 };
        SDL_RenderFillRect(sw->ren, &rc);
    }
    if (hh - 2 * rad > 0) {
        SDL_Rect mid = { x, y + rad, w, hh - 2 * rad };
        SDL_RenderFillRect(sw->ren, &mid);
    }
    for (int j = hh - rad; j < hh; j++) {
        int in = row_inset(j, hh, rad);
        SDL_Rect rc = { x + in, y + j, w - 2 * in, 1 };
        SDL_RenderFillRect(sw->ren, &rc);
    }
    return 1;
}

/* ---- 0.4: corner-shape — wypełnienie/obramowanie prostokąta o dowolnych kształtach narożników ----
   Kształt narożnika (kod): 1 round, 2 squircle, 3 bevel, 4 square, -1 scoop, -2 notch.
   spec: "rtl,rtr,rbr,rbl,stl,str,sbr,sbl,bw" (bw=0: wypełnienie; bw>0: pierścień grubości bw). */
static float corner_inset_f(int shape, float r, float d) {
    if (r <= 0.0f || d >= r) return 0.0f;
    float p = 2.0f; int concave = 0;
    switch (shape) {
        case 1: p = 2.0f; break;
        case 2: p = 4.0f; break;
        case 3: p = 1.0f; break;
        case 4: return 0.0f;
        case -1: p = 2.0f; concave = 1; break;
        case -2: return r;
        default: p = 2.0f; break;
    }
    float t = d / r;
    if (concave) return r * powf(1.0f - powf(t, p), 1.0f / p);
    float y = 1.0f - t;
    return r * (1.0f - powf(1.0f - powf(y, p), 1.0f / p));
}

static void shape_row_span(const int *rad, const int *shp, int w, int hh, int j, int *lo, int *hi) {
    float dt = (float)j + 0.5f, db = (float)(hh - j) - 0.5f;
    float l = 0.0f, r = 0.0f, v;
    v = corner_inset_f(shp[0], (float)rad[0], dt); if (v > l) l = v;   /* tl */
    v = corner_inset_f(shp[3], (float)rad[3], db); if (v > l) l = v;   /* bl */
    v = corner_inset_f(shp[1], (float)rad[1], dt); if (v > r) r = v;   /* tr */
    v = corner_inset_f(shp[2], (float)rad[2], db); if (v > r) r = v;   /* br */
    *lo = (int)ceilf(l - 0.25f); *hi = (int)ceilf(r - 0.25f);
    if (*lo < 0) *lo = 0;
    if (*hi < 0) *hi = 0;
    if (*lo + *hi > w) { *lo = w / 2; *hi = w - *lo; }
}

int silver_fill_shape_rect(int h, int x, int y, int w, int hh, const char *spec,
                           int r, int g, int b, int a) {
    CNT(g_cnt_rect);
    if (!VALID(h) || w <= 0 || hh <= 0 || !spec) return 0;
    int rad[4], shp[4], bw = 0;
    if (sscanf(spec, "%d,%d,%d,%d,%d,%d,%d,%d,%d", &rad[0], &rad[1], &rad[2], &rad[3],
               &shp[0], &shp[1], &shp[2], &shp[3], &bw) < 8) return 0;
    int m = (w < hh ? w : hh) / 2;
    for (int i = 0; i < 4; i++) { if (rad[i] > m) rad[i] = m; if (rad[i] < 0) rad[i] = 0; }
    SilverWindow *sw = &g_windows[h];
    set_col(sw, r, g, b, a);
    int irad[4];
    /* wypukłe: promień wewnętrzny r-bw; wklęsłe (scoop/notch): ten sam promień wokół narożnika wewnętrznego prostokąta */
    for (int i = 0; i < 4; i++) { irad[i] = shp[i] < 0 ? rad[i] : rad[i] - bw; if (irad[i] < 0) irad[i] = 0; }
    int iw = w - 2 * bw, ih = hh - 2 * bw;
    for (int j = 0; j < hh; j++) {
        int lo, hi;
        shape_row_span(rad, shp, w, hh, j, &lo, &hi);
        int ox0 = lo, ox1 = w - hi;
        if (ox1 <= ox0) continue;
        if (bw <= 0 || iw <= 0 || ih <= 0 || j < bw || j >= hh - bw) {
            SDL_Rect rc = { x + ox0, y + j, ox1 - ox0, 1 };
            SDL_RenderFillRect(sw->ren, &rc);
            continue;
        }
        int ilo, ihi;
        shape_row_span(irad, shp, iw, ih, j - bw, &ilo, &ihi);
        int ix0 = bw + ilo, ix1 = bw + iw - ihi;
        if (ix1 <= ix0) {
            SDL_Rect rc = { x + ox0, y + j, ox1 - ox0, 1 };
            SDL_RenderFillRect(sw->ren, &rc);
            continue;
        }
        if (ix0 > ox0) { SDL_Rect rc = { x + ox0, y + j, ix0 - ox0, 1 }; SDL_RenderFillRect(sw->ren, &rc); }
        if (ox1 > ix1) { SDL_Rect rc = { x + ix1, y + j, ox1 - ix1, 1 }; SDL_RenderFillRect(sw->ren, &rc); }
    }
    return 1;
}

/* obramowanie o grubości bw; bez nakładania się pikseli (poprawna alfa) */
int silver_stroke_round_rect(int h, int x, int y, int w, int hh, int rad, int bw,
                             int r, int g, int b, int a) {
    CNT(g_cnt_other);
    if (!VALID(h) || w <= 0 || hh <= 0 || bw <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    rad = clamp_radius(rad, w, hh);
    if (bw * 2 >= w || bw * 2 >= hh) return silver_fill_round_rect(h, x, y, w, hh, rad, r, g, b, a);
    set_col(sw, r, g, b, a);
    if (rad == 0) {
        SDL_Rect t = { x, y, w, bw }, bt = { x, y + hh - bw, w, bw };
        SDL_Rect l = { x, y + bw, bw, hh - 2 * bw }, rt = { x + w - bw, y + bw, bw, hh - 2 * bw };
        SDL_RenderFillRect(sw->ren, &t);  SDL_RenderFillRect(sw->ren, &bt);
        SDL_RenderFillRect(sw->ren, &l);  SDL_RenderFillRect(sw->ren, &rt);
        return 1;
    }
    int irad = rad - bw; if (irad < 0) irad = 0;
    int iw = w - 2 * bw, ih = hh - 2 * bw;
    for (int j = 0; j < hh; j++) {
        if (j >= rad && j < hh - rad) {
            if (j == rad) { /* środek: dwa pionowe paski na całą wysokość */
                int len = hh - 2 * rad;
                SDL_Rect l = { x, y + rad, bw, len }, rt = { x + w - bw, y + rad, bw, len };
                SDL_RenderFillRect(sw->ren, &l); SDL_RenderFillRect(sw->ren, &rt);
            }
            continue;
        }
        int oin = row_inset(j, hh, rad);
        int ox0 = x + oin, ox1 = x + w - oin;
        int ij = j - bw;
        if (ij >= 0 && ij < ih) {
            int iin = row_inset(ij, ih, irad);
            int ix0 = x + bw + iin, ix1 = x + bw + iw - iin;
            if (ix0 > ox0) { SDL_Rect a1 = { ox0, y + j, ix0 - ox0, 1 }; SDL_RenderFillRect(sw->ren, &a1); }
            if (ox1 > ix1) { SDL_Rect a2 = { ix1, y + j, ox1 - ix1, 1 }; SDL_RenderFillRect(sw->ren, &a2); }
        } else {
            SDL_Rect full = { ox0, y + j, ox1 - ox0, 1 };
            SDL_RenderFillRect(sw->ren, &full);
        }
    }
    return 1;
}

/* liniowy gradient dwukolorowy; vertical=1: góra→dół, 0: lewo→prawo */
int silver_fill_gradient(int h, int x, int y, int w, int hh,
                         int r1, int g1, int b1, int a1,
                         int r2, int g2, int b2, int a2, int vertical) {
    CNT(g_cnt_rect);
    if (!VALID(h) || w <= 0 || hh <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    int n = vertical ? hh : w;
    for (int i = 0; i < n; i++) {
        float t = n > 1 ? (float)i / (float)(n - 1) : 0.0f;
        int r = (int)(r1 + (r2 - r1) * t + 0.5f), g = (int)(g1 + (g2 - g1) * t + 0.5f);
        int b = (int)(b1 + (b2 - b1) * t + 0.5f), a = (int)(a1 + (a2 - a1) * t + 0.5f);
        set_col(sw, r, g, b, a);
        SDL_Rect rc = vertical ? (SDL_Rect){ x, y + i, w, 1 } : (SDL_Rect){ x + i, y, 1, hh };
        SDL_RenderFillRect(sw->ren, &rc);
    }
    return 1;
}

int silver_clip_set(int h, int x, int y, int w, int hh) {
    if (!VALID(h)) return 0;
    SDL_Rect rc = { x, y, w < 0 ? 0 : w, hh < 0 ? 0 : hh };
    return SDL_RenderSetClipRect(g_windows[h].ren, &rc) == 0;
}
int silver_clip_clear(int h) {
    if (!VALID(h)) return 0;
    return SDL_RenderSetClipRect(g_windows[h].ren, NULL) == 0;
}

/* 0.5.2: „bazowy” clip pudełka. Funkcje rysujące obrazy/pola (object-fit, input, select) ustawiały clip na prostokąt własnej zawartości
 * i tym ZASTĘPOWAŁY przycięcie przez przewijany kontener-przodka, więc obrazy miniatur wychodziły poza `max-h … overflow-y-auto`. Teraz
 * set_box_clip zapamiętuje clip pudełka (silver_clip_base_*), a silver_clip_intersect ustawia jego część wspólną z prostokątem zawartości. */
static SDL_Rect g_base_clip; static int g_base_has = 0;
int silver_clip_base_set(int h, int x, int y, int w, int hh) {
    g_base_clip.x = x; g_base_clip.y = y; g_base_clip.w = w < 0 ? 0 : w; g_base_clip.h = hh < 0 ? 0 : hh; g_base_has = 1;
    return silver_clip_set(h, x, y, w, hh);
}
int silver_clip_base_clear(int h) { g_base_has = 0; return silver_clip_clear(h); }
int silver_clip_intersect(int h, int x, int y, int w, int hh) {
    SDL_Rect r = { x, y, w < 0 ? 0 : w, hh < 0 ? 0 : hh };
    if (g_base_has) {
        SDL_Rect o;
        if (SDL_IntersectRect(&r, &g_base_clip, &o)) r = o; else { r.w = 0; r.h = 0; }
    }
    return silver_clip_set(h, r.x, r.y, r.w, r.h);
}

/* ---- tekst ---- */
static Uint32 fnv(const char *s) {
    Uint32 h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

/* 0.4: font-kerning: none — SDL_ttf (HarfBuzz) zawsze stosuje kerning GPOS i nie pozwala go wyłączyć,
 * więc przy fladze 16 mierzymy i rysujemy znak po znaku (suma przesunięć pojedynczych glifów). */
static int utf8_step(const char *s) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x80) return 1;
    if ((c >> 5) == 6) return 2;
    if ((c >> 4) == 14) return 3;
    if ((c >> 3) == 30) return 4;
    return 1;
}

/* 0.4: komórka cyfry tabelarycznej = szerokość najszerszej cyfry 0..9 */
static int digit_cell(TTF_Font *font) {
    int best = 0;
    for (char c = '0'; c <= '9'; c++) {
        char buf[2] = { c, 0 };
        int gw = 0, gh = 0;
        TTF_SizeUTF8(font, buf, &gw, &gh);
        if (gw > best) best = gw;
    }
    return best;
}

/* szerokość znaku w trybie „po znaku" (bez kerningu i/lub z cyframi tabelarycznymi) */
static int glyph_adv(TTF_Font *font, const char *buf, int tnum, int cell) {
    int gw = 0, gh = 0;
    TTF_SizeUTF8(font, buf, &gw, &gh);
    if (tnum && buf[0] >= '0' && buf[0] <= '9' && buf[1] == 0) return cell;
    return gw;
}

/* 0.4: text-spacing-trim — klasy pełnoszerokiej interpunkcji CJK: 1 otwierająca, 2 zamykająca/kropka/przecinek */
static int cp_of(const char *b) {
    unsigned char c = (unsigned char)b[0];
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0) return ((c & 0x1F) << 6) | (b[1] & 0x3F);
    if ((c & 0xF0) == 0xE0) return ((c & 0x0F) << 12) | ((b[1] & 0x3F) << 6) | (b[2] & 0x3F);
    return 0x10000;
}
static int trim_class(int cp) {
    switch (cp) {
        case 0x3008: case 0x300A: case 0x300C: case 0x300E: case 0x3010: case 0x3014: case 0xFF08: case 0xFF3B: case 0xFF5B: return 1;
        case 0x3009: case 0x300B: case 0x300D: case 0x300F: case 0x3011: case 0x3015: case 0xFF09: case 0xFF3D: case 0xFF5D:
        case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF1A: case 0xFF1B: case 0xFF01: case 0xFF1F: return 2;
        default: return 0;
    }
}
/* tekst zawiera bajty, od których zaczynają się znaki z trim_class (U+3000–U+30FF lub U+FF00–U+FFEF) */
static int has_trim_candidates(const char *text) {
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (p[0] == 0xE3 && (p[1] == 0x80 || p[1] == 0x81 || p[1] == 0x82 || p[1] == 0x83)) return 1;
        if (p[0] == 0xEF && (p[1] == 0xBC || p[1] == 0xBD)) return 1;
    }
    return 0;
}

/* Rozmieszczenie znaków: szerokość zaawansowania każdego znaku i przesunięcie rysowania (x), z uwzględnieniem
 * cyfr tabelarycznych (tnum) i przycinania odstępów między sąsiednimi znakami interpunkcji CJK (trim). */
typedef struct { int adv; int dx; } GlyphPos;

static int layout_glyphs(TTF_Font *font, const char *text, int tnum, int trim, GlyphPos *out, int cap) {
    int cell = tnum ? digit_cell(font) : 0;
    int n = 0, prev_cls = 0;
    for (const char *p = text; *p && n < cap; ) {
        int len = utf8_step(p);
        char buf[8];
        memcpy(buf, p, (size_t)len); buf[len] = 0;
        int gw = glyph_adv(font, buf, tnum, cell);
        int cls = trim ? trim_class(cp_of(buf)) : 0;
        out[n].adv = gw; out[n].dx = 0;
        if (trim && n > 0) {
            if (prev_cls == 2 && (cls == 1 || cls == 2)) out[n - 1].adv -= out[n - 1].adv / 2;   /* …）（ i …）） — przytnij prawą połowę poprzedniego */
            else if (prev_cls == 1 && cls == 1) { out[n].adv -= gw / 2; out[n].dx = -(gw / 2); } /* （（ — przytnij lewą połowę drugiego */
        }
        prev_cls = cls;
        n++;
        p += len;
    }
    return n;
}

static int nokern_width(TTF_Font *font, const char *text, int tnum, int trim) {
    enum { CAP = 4096 };
    static GlyphPos gp[CAP];
    int n = layout_glyphs(font, text, tnum, trim, gp, CAP);
    int total = 0;
    for (int i = 0; i < n; i++) total += gp[i].adv;
    return total;
}

static SDL_Surface *render_nokern(TTF_Font *font, const char *text, SDL_Color col, int tnum, int trim) {
    enum { CAP = 4096 };
    static GlyphPos gp[CAP];
    int n = layout_glyphs(font, text, tnum, trim, gp, CAP);
    int total = 0;
    for (int i = 0; i < n; i++) total += gp[i].adv;
    int fh = TTF_FontHeight(font);
    int cell = tnum ? digit_cell(font) : 0;
    if (total < 1 || fh < 1) return NULL;
    SDL_Surface *dst = SDL_CreateRGBSurfaceWithFormat(0, total, fh, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!dst) return NULL;
    SDL_FillRect(dst, NULL, 0);
    SDL_SetSurfaceBlendMode(dst, SDL_BLENDMODE_BLEND);
    int x = 0, k = 0;
    for (const char *p = text; *p && k < n; k++) {
        int len = utf8_step(p);
        char buf[8];
        memcpy(buf, p, (size_t)len); buf[len] = 0;
        if (buf[0] != ' ') {
            SDL_Surface *g = TTF_RenderUTF8_Blended(font, buf, col);
            if (g) {
                SDL_SetSurfaceBlendMode(g, SDL_BLENDMODE_NONE);
                int ox = (tnum && buf[0] >= '0' && buf[0] <= '9' && buf[1] == 0) ? (gp[k].adv - g->w) / 2 : 0;
                SDL_Rect r = { x + ox + gp[k].dx, 0, g->w, g->h };
                SDL_BlitSurface(g, NULL, dst, &r);
                SDL_FreeSurface(g);
            }
        }
        x += gp[k].adv;
        p += len;
    }
    (void)cell;
    return dst;
}

/* 0.4: font-stretch → współczynnik poziomego skalowania w procentach (bity 9..15 flag × 5) */
static int stretch_pct(int eff_style) {
    int v = (eff_style >> 9) & 0x3F;
    return v ? v * 5 : 100;
}

static SilverTextEntry *text_entry(SilverWindow *w, TTF_Font *font, const char *text,
                                   int size, int style, int eff_style, int r, int g, int b) {
    size_t kl = strlen(text) + 48;
    char *key = (char *)malloc(kl);
    if (!key) return NULL;
    snprintf(key, kl, "%d|%d|%d,%d,%d|%s", size, style, r, g, b, text);
    (void)fnv;
    static Uint32 clock_ = 0;
    clock_++;
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < SILVER_TEXT_CACHE; i++) {
        SilverTextEntry *e = &w->texts[i];
        if (e->key && strcmp(e->key, key) == 0) { e->used = clock_; free(key); return e; }
        if (!e->key && free_slot < 0) free_slot = i;
        if (e->key && e->used < w->texts[oldest].used) oldest = i;
    }
    int slot = free_slot >= 0 ? free_slot : oldest;
    SilverTextEntry *e = &w->texts[slot];
    if (e->key) { SDL_DestroyTexture(e->tex); free(e->key); memset(e, 0, sizeof(*e)); }

    TTF_SetFontStyle(font, ((eff_style & 1) && !(eff_style & 64) ? TTF_STYLE_BOLD : 0) | ((eff_style & 2) && !(eff_style & 128) ? TTF_STYLE_ITALIC : 0) |
                           (eff_style & 4 ? TTF_STYLE_UNDERLINE : 0) | (eff_style & 8 ? TTF_STYLE_STRIKETHROUGH : 0));
    /* 0.4: bit 16 = font-kerning: none, bit 32 = text-rendering: geometricPrecision (bez hintingu) */
    TTF_SetFontKerning(font, (eff_style & 16) ? 0 : 1);
    TTF_SetFontHinting(font, (eff_style & 32) ? TTF_HINTING_NONE : TTF_HINTING_NORMAL);
    SDL_Color col = { (Uint8)r, (Uint8)g, (Uint8)b, 255 };
    char shp_pl[600];
    const char *shp_real = silver_text_prefix(text, shp_pl, sizeof shp_pl);
    SDL_Surface *shp_surf = NULL;
#ifdef SILVER_SHAPING
    /* font-optical-sizing: auto — czcionka zmienna z osią opsz jest zawsze kształtowana ścieżką HarfBuzz */
    if (!shp_real && g_last_font_path && shp_font_has_opsz(g_last_font_path)) { shp_real = text; shp_pl[0] = 0; }
    if (shp_real && g_last_font_path) {
        ShpBitmap bm;
        if (shp_render(g_last_font_path, silver_phys_px(w, size), shp_pl, shp_real, r, g, b, TTF_FontAscent(font), TTF_FontHeight(font), eff_style & 12, &bm)) {
            shp_surf = SDL_CreateRGBSurfaceWithFormat(0, bm.w, bm.h, 32, SDL_PIXELFORMAT_ARGB8888);
            if (shp_surf) memcpy(shp_surf->pixels, bm.argb, (size_t)bm.w * bm.h * 4);
            free(bm.argb);
        }
    }
#endif
    if (shp_real) text = shp_real;
    int tnum = (eff_style & 256) ? 1 : 0;
    int trim = ((eff_style & 32768) && has_trim_candidates(text)) ? 1 : 0;
    SDL_Surface *surf = shp_surf ? shp_surf : (((eff_style & 16) || tnum || trim) ? render_nokern(font, text, col, tnum, trim) : TTF_RenderUTF8_Blended(font, text, col));
    if (!surf) { free(key); return NULL; }
    SDL_Texture *tex = SDL_CreateTextureFromSurface(w->ren, surf);
    e->w = surf->w; e->h = surf->h;
    SDL_FreeSurface(surf);
    if (!tex) { free(key); memset(e, 0, sizeof(*e)); return NULL; }
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    e->key = key; e->tex = tex; e->used = clock_;
    return e;
}

/* style: 1 bold, 2 italic, 4 underline, 8 strikethrough; size 0 = bazowy.
 * Zwraca wysokość tekstu (px logiczne). */
int silver_draw_text_ex(int h, int x, int y, const char *text, int r, int g, int b, int a,
                        int size, int style) {
    CNT(g_cnt_text);
    if (!VALID(h) || !text || !text[0]) return 0;
    SilverWindow *w = &g_windows[h];
    int eff = 0;
    TTF_Font *font = get_font_style(w, size, style, &eff);
    if (!font) return 0;
    SilverTextEntry *e = text_entry(w, font, text, size, style, eff, r, g, b);
    if (!e) return 0;
    float fw = e->w * 100.0f / w->scale_pct, fh = e->h * 100.0f / w->scale_pct;
    fw = fw * stretch_pct(eff) / 100.0f;      /* 0.4: font-stretch (skalowanie poziome) */
    SDL_SetTextureAlphaMod(e->tex, (Uint8)a);
    SDL_FRect dst = { (float)x, (float)y, fw, fh };
    SDL_RenderCopyF(w->ren, e->tex, NULL, &dst);
    return (int)(fh + 0.5f);
}

/* ---- 0.4: obrys tekstu (stroke-width / stroke-align / -webkit-text-stroke) ----
   Rysuje WYŁĄCZNIE pierścień obrysu (wypełnienie rysuje się osobno, kolejność: fill, stroke). align: 0 center, 1 inside, 2 outside.
   Pierścień = różnica dylatacji i erozji alfy glifów dyskiem o promieniu R (px fizyczne). */
static void alpha_morph(const uint8_t *src, uint8_t *dst, int W, int H, int R, int dilate) {
    if (R <= 0) { memcpy(dst, src, (size_t)W * H); return; }
    int R2 = R * R + R / 2;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int best = dilate ? 0 : 255;
            for (int dy = -R; dy <= R; dy++) {
                int yy = y + dy;
                int inside_y = yy >= 0 && yy < H;
                for (int dx = -R; dx <= R; dx++) {
                    if (dx * dx + dy * dy > R2) continue;
                    int xx = x + dx;
                    int v = (inside_y && xx >= 0 && xx < W) ? src[yy * W + xx] : 0;
                    if (dilate) { if (v > best) best = v; } else { if (v < best) best = v; }
                }
            }
            dst[y * W + x] = (uint8_t)best;
        }
    }
}

int silver_draw_text_stroke(int h, int x, int y, const char *text, int r, int g, int b, int a,
                            int size, int style, int width, int align) {
    if (!VALID(h) || !text || !text[0] || width <= 0) return 0;
    SilverWindow *w = &g_windows[h];
    int eff = 0;
    TTF_Font *font = get_font_style(w, size, style, &eff);
    if (!font) return 0;
    SilverTextEntry *e = text_entry(w, font, text, size, style, eff, 255, 255, 255);
    if (!e || e->w < 1 || e->h < 1) return 0;
    int R = (width * w->scale_pct + 50) / 100;
    if (R < 1) R = 1;
    int Rd = align == 0 ? (R + 1) / 2 : R;
    int pad = Rd + 1;
    int W = e->w + 2 * pad, H = e->h + 2 * pad;
    /* alfa glifów: kopiujemy teksturę tekstu do tymczasowego celu i odczytujemy piksele */
    SDL_Texture *T = SDL_CreateTexture(w->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, W, H);
    if (!T) return 0;
    SDL_Texture *prev = SDL_GetRenderTarget(w->ren);
    SDL_Rect pvp; SDL_RenderGetViewport(w->ren, &pvp);
    SDL_Rect pclip; int had_clip = SDL_RenderIsClipEnabled(w->ren); SDL_RenderGetClipRect(w->ren, &pclip);
    float osx, osy; SDL_RenderGetScale(w->ren, &osx, &osy);
    SDL_SetRenderTarget(w->ren, T);
    SDL_RenderSetViewport(w->ren, NULL); SDL_RenderSetClipRect(w->ren, NULL); SDL_RenderSetScale(w->ren, 1.0f, 1.0f);
    SDL_SetTextureBlendMode(T, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawBlendMode(w->ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(w->ren, 0, 0, 0, 0);
    SDL_RenderClear(w->ren);
    SDL_SetTextureAlphaMod(e->tex, 255);
    SDL_Rect dst = { pad, pad, e->w, e->h };
    SDL_RenderCopy(w->ren, e->tex, NULL, &dst);
    uint32_t *px = (uint32_t *)malloc((size_t)W * H * 4);
    int ok = px && SDL_RenderReadPixels(w->ren, NULL, SDL_PIXELFORMAT_ARGB8888, px, W * 4) == 0;
    SDL_SetRenderTarget(w->ren, prev);
    SDL_RenderSetViewport(w->ren, &pvp);
    if (had_clip) SDL_RenderSetClipRect(w->ren, &pclip); else SDL_RenderSetClipRect(w->ren, NULL);
    SDL_RenderSetScale(w->ren, osx, osy);
    SDL_DestroyTexture(T);
    if (!ok) { free(px); return 0; }
    uint8_t *A = (uint8_t *)malloc((size_t)W * H), *D = (uint8_t *)malloc((size_t)W * H), *E = (uint8_t *)malloc((size_t)W * H);
    uint32_t *out = (uint32_t *)malloc((size_t)W * H * 4);
    if (!A || !D || !E || !out) { free(px); free(A); free(D); free(E); free(out); return 0; }
    for (long i = 0; i < (long)W * H; i++) A[i] = (uint8_t)(px[i] >> 24);
    free(px);
    if (align == 1) {            /* inside: glif minus erozja */
        memcpy(D, A, (size_t)W * H); alpha_morph(A, E, W, H, Rd, 0);
    } else if (align == 2) {     /* outside: dylatacja minus glif */
        alpha_morph(A, D, W, H, Rd, 1); memcpy(E, A, (size_t)W * H);
    } else {                     /* center: dylatacja minus erozja o połowę szerokości */
        alpha_morph(A, D, W, H, Rd, 1); alpha_morph(A, E, W, H, Rd, 0);
    }
    for (long i = 0; i < (long)W * H; i++) {
        int v = D[i] - E[i]; if (v < 0) v = 0;
        out[i] = ((uint32_t)v << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
    free(A); free(D); free(E);
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(out, W, H, 32, W * 4, SDL_PIXELFORMAT_ARGB8888);
    SDL_Texture *tex = surf ? SDL_CreateTextureFromSurface(w->ren, surf) : NULL;
    if (surf) SDL_FreeSurface(surf);
    free(out);
    if (!tex) return 0;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureAlphaMod(tex, (Uint8)a);
    float k = 100.0f / w->scale_pct;
    SDL_FRect dstf = { (float)x - pad * k, (float)y - pad * k, W * k * stretch_pct(eff) / 100.0f, H * k };
    SDL_RenderCopyF(w->ren, tex, NULL, &dstf);
    SDL_DestroyTexture(tex);
    return 1;
}

int silver_draw_text(int h, int x, int y, const char *text, int r, int g, int b, int a) {
    return silver_draw_text_ex(h, x, y, text, r, g, b, a, 0, 0);
}

int silver_measure_text_ex(int h, const char *text, int size, int style) {
    if (!VALID(h) || !text) return 0;
    SilverWindow *w = &g_windows[h];
    int eff = 0;
    TTF_Font *font = get_font_style(w, size, style, &eff);
    if (!font) return 0;
    TTF_SetFontStyle(font, ((eff & 1) && !(eff & 64) ? TTF_STYLE_BOLD : 0) | ((eff & 2) && !(eff & 128) ? TTF_STYLE_ITALIC : 0));
    TTF_SetFontKerning(font, (eff & 16) ? 0 : 1);
    TTF_SetFontHinting(font, (eff & 32) ? TTF_HINTING_NONE : TTF_HINTING_NORMAL);
    int tw = 0, th = 0;
    char shp_pl[600];
    const char *shp_real = silver_text_prefix(text, shp_pl, sizeof shp_pl);
#ifdef SILVER_SHAPING
    if (!shp_real && g_last_font_path && shp_font_has_opsz(g_last_font_path)) { shp_real = text; shp_pl[0] = 0; }
#endif
    if (shp_real) {
#ifdef SILVER_SHAPING
        if (g_last_font_path) {
            int sw = shp_measure(g_last_font_path, silver_phys_px(w, size), shp_pl, shp_real);
            if (sw >= 0) { sw = sw * stretch_pct(eff) / 100; return (sw * 100 + w->scale_pct - 1) / w->scale_pct; }
        }
#endif
        text = shp_real;
    }
    int trim_m = ((eff & 32768) && has_trim_candidates(text)) ? 1 : 0;
    if ((eff & 16) || (eff & 256) || trim_m) tw = nokern_width(font, text, (eff & 256) ? 1 : 0, trim_m); else TTF_SizeUTF8(font, text, &tw, &th);
    tw = tw * stretch_pct(eff) / 100;         /* 0.4: font-stretch */
    return (tw * 100 + w->scale_pct - 1) / w->scale_pct;
}

int silver_measure_text(int h, const char *text) {
    return silver_measure_text_ex(h, text, 0, 0);
}

int silver_font_height(int h, int size) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    TTF_Font *font = get_font(w, size);
    if (!font) return 0;
    return (TTF_FontHeight(font) * 100 + w->scale_pct - 1) / w->scale_pct;
}

/* 0.4: proporcje kroju (promil rozmiaru) dla font-size-adjust:
 * kind 0 = wysokość x, 1 = wysokość wersalika (H), 2 = szerokość „0" (ch), 3 = szerokość ideogramu 水 (ic).
 * Zwraca 0, gdy nie da się zmierzyć (brak glifu). `style` jak w silver_measure_text_ex (wybór rodziny). */
int silver_font_ratio(int h, int size, int style, int kind) {
    if (!VALID(h)) return 0;
    SilverWindow *w = &g_windows[h];
    int eff = 0;
    TTF_Font *font = get_font_style(w, size, style, &eff);
    if (!font) return 0;
    int phys = (size <= 0 ? w->font_base : size) * w->scale_pct / 100;
    if (phys < 4) phys = 4;
    Uint16 ch = kind == 0 ? 'x' : kind == 1 ? 'H' : kind == 2 ? '0' : 0x6C34;
    if (!TTF_GlyphIsProvided(font, ch)) return 0;
    int minx = 0, maxx = 0, miny = 0, maxy = 0, adv = 0;
    if (TTF_GlyphMetrics(font, ch, &minx, &maxx, &miny, &maxy, &adv) != 0) return 0;
    int v = (kind <= 1) ? maxy : adv;
    return v * 1000 / phys;
}

/* największy prefiks `text` (offset bajtowy, na granicy znaku), który mieści
 * się w max_w px — do zawijania wierszy bez pomiaru znak po znaku. */
int silver_text_fit(int h, const char *text, int size, int style, int max_w) {
    if (!VALID(h) || !text) return 0;
    char shp_pl[600];
    const char *real = silver_text_prefix(text, shp_pl, sizeof shp_pl);
    size_t plen = real ? (size_t)(real - text) : 0;      /* przedrostek zachowujemy w każdym mierzonym fragmencie */
    const char *body = real ? real : text;
    int n = (int)strlen(body);
    if (silver_measure_text_ex(h, text, size, style) <= max_w) return n;
    int lo = 0, hi = silver_utf8_len(body);       /* w znakach */
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        int off = silver_utf8_offset(body, mid);
        char *tmp = (char *)malloc(plen + (size_t)off + 1);
        if (!tmp) return 0;
        memcpy(tmp, text, plen); memcpy(tmp + plen, body, (size_t)off); tmp[plen + off] = '\0';
        int wd = silver_measure_text_ex(h, tmp, size, style);
        free(tmp);
        if (wd <= max_w) lo = mid; else hi = mid - 1;
    }
    return silver_utf8_offset(body, lo);
}

int silver_present(int h) {
    if (!VALID(h)) return 0;
    if (dbg_level() >= 2 && (g_dbg_frame < 6 || g_dbg_frame % 120 == 0)) {
        int ww = 0, wh = 0, ow = 0, oh = 0;
        SDL_GetWindowSize(g_windows[h].win, &ww, &wh);
        SDL_GetRendererOutputSize(g_windows[h].ren, &ow, &oh);
        fprintf(stderr, "[silver] klatka %ld: clear=%d rect=%d text=%d image=%d inne=%d | okno=%dx%d render=%dx%d\n",
                g_dbg_frame, g_cnt_clear, g_cnt_rect, g_cnt_text, g_cnt_image, g_cnt_other, ww, wh, ow, oh);
    }
    g_dbg_frame++;
    g_cnt_clear = g_cnt_rect = g_cnt_text = g_cnt_image = g_cnt_other = 0;
    if (g_windows[h].wl) return silver_wl_present(&g_windows[h]);
    SDL_RenderPresent(g_windows[h].ren);
    return 1;
}

/* ---- input tekstowy / IME ---- */
int silver_start_text_input(int h) { if (!VALID(h)) return 0; SDL_StartTextInput(); return 1; }
int silver_stop_text_input(int h)  { if (!VALID(h)) return 0; SDL_StopTextInput();  return 1; }
int silver_set_text_input_rect(int h, int x, int y, int w, int hh) {
    if (!VALID(h)) return 0;
    SDL_Rect r = { x, y, w, hh };
    SDL_SetTextInputRect(&r);
    return 1;
}

/* ---- obrazki: cache LRU kluczowany pełną ścieżką ---- */
/* 0.4: orientacja EXIF (tag 0x0112) z nagłówka JPEG; 1 gdy brak / nie JPEG */
static int read_exif_orientation(const char *path) {
    FILE *f = vfs_fopen_rb(path);
    if (!f) return 1;
    unsigned char hdr[2];
    int res = 1;
    if (fread(hdr, 1, 2, f) != 2 || hdr[0] != 0xFF || hdr[1] != 0xD8) { fclose(f); return 1; }
    for (int guard = 0; guard < 64; guard++) {
        int c = fgetc(f);
        while (c != EOF && c != 0xFF) c = fgetc(f);
        int m = fgetc(f);
        while (m == 0xFF) m = fgetc(f);
        if (c == EOF || m == EOF || m == 0xDA || m == 0xD9) break;
        unsigned char lb[2];
        if (fread(lb, 1, 2, f) != 2) break;
        int len = (lb[0] << 8) | lb[1];
        if (len < 2) break;
        if (m == 0xE1 && len >= 14) {
            unsigned char buf[4096];
            int n = len - 2 > (int)sizeof(buf) ? (int)sizeof(buf) : len - 2;
            if (fread(buf, 1, (size_t)n, f) != (size_t)n) break;
            if (memcmp(buf, "Exif\0\0", 6) != 0) { fseek(f, len - 2 - n, SEEK_CUR); continue; }
            unsigned char *t = buf + 6;
            int le = t[0] == 'I';
            #define RD16(p) (le ? (t[p] | (t[(p) + 1] << 8)) : ((t[p] << 8) | t[(p) + 1]))
            #define RD32(p) (le ? (t[p] | (t[(p) + 1] << 8) | (t[(p) + 2] << 16) | ((unsigned)t[(p) + 3] << 24)) : (((unsigned)t[p] << 24) | (t[(p) + 1] << 16) | (t[(p) + 2] << 8) | t[(p) + 3]))
            if (n < 14) break;
            unsigned off = RD32(4);
            if ((int)off + 2 > n - 6) break;
            int cnt = RD16((int)off);
            for (int i = 0; i < cnt; i++) {
                int e = (int)off + 2 + i * 12;
                if (e + 12 > n - 6) break;
                if (RD16(e) == 0x0112) { int v = RD16(e + 8); if (v >= 1 && v <= 8) res = v; break; }
            }
            #undef RD16
            #undef RD32
            break;
        }
        fseek(f, len - 2, SEEK_CUR);
    }
    fclose(f);
    return res;
}

/* 0.5.2: zużycie pamięci przez obrazy. Dawniej każdy obraz trafiał do cache jako pełna tekstura RGBA (4K = 33 MB, 128 wpisów = kilka GB),
 * więc lista kilkudziesięciu tapet w Ustawieniach kończyła się zabiciem procesu przez OOM. Teraz:
 *  - tekstura ma rozdzielczość dopasowaną do rozmiaru rysowania (`want` px; 0 = tylko wymiary → mała) i rośnie dopiero, gdy ten sam obraz
 *    jest rysowany większy (miniatura 160 px dostaje ~512 px, tapeta na cały ekran ~2,5× więcej), maks. SILVER_IMAGE_MAX_DIM (domyślnie 4096);
 *  - zmniejszanie przy ładowaniu uśrednia bloki pikseli (dobra jakość, bez „schodków”);
 *  - łączny budżet tekstur obrazów (SILVER_IMAGE_BUDGET_MB, domyślnie 256) z wywłaszczaniem najdawniej użytych. */
static SDL_Surface *box_downscale(SDL_Surface *src, int f) {
    SDL_Surface *a = SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_ARGB8888, 0);
    if (!a) return NULL;
    int nw = a->w / f, nh = a->h / f;
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    SDL_Surface *d = SDL_CreateRGBSurfaceWithFormat(0, nw, nh, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!d) { SDL_FreeSurface(a); return NULL; }
    SDL_LockSurface(a); SDL_LockSurface(d);
    for (int y = 0; y < nh; y++) {
        Uint32 *dp = (Uint32 *)((Uint8 *)d->pixels + y * d->pitch);
        for (int x = 0; x < nw; x++) {
            unsigned A = 0, R = 0, G = 0, B = 0, n = 0;
            for (int j = 0; j < f; j++) {
                int sy = y * f + j; if (sy >= a->h) break;
                const Uint32 *sp = (const Uint32 *)((const Uint8 *)a->pixels + sy * a->pitch);
                for (int i = 0; i < f; i++) {
                    int sx = x * f + i; if (sx >= a->w) break;
                    Uint32 p = sp[sx];
                    A += p >> 24; R += (p >> 16) & 255; G += (p >> 8) & 255; B += p & 255; n++;
                }
            }
            if (!n) n = 1;
            dp[x] = ((A / n) << 24) | ((R / n) << 16) | ((G / n) << 8) | (B / n);
        }
    }
    SDL_UnlockSurface(d); SDL_UnlockSurface(a);
    SDL_FreeSurface(a);
    return d;
}
static long image_bytes(const SilverWindow *w) {
    long t = 0;
    for (int i = 0; i < SILVER_IMAGE_CACHE; i++) if (w->images[i].path) t += (long)w->images[i].tw * w->images[i].th * 4;
    return t;
}
static void image_drop(SilverImage *im) {
    if (im->path) { SDL_DestroyTexture(im->tex); free(im->path); }
    memset(im, 0, sizeof(*im));
}

static SilverImage *find_or_load_image_w(int h, const char *path, int want) {
    SilverWindow *w = &g_windows[h];
    static Uint32 clock_ = 0;
    clock_++;
    int free_slot = -1, oldest = -1, hit = -1;
    for (int i = 0; i < SILVER_IMAGE_CACHE; i++) {
        SilverImage *im = &w->images[i];
        if (im->path && strcmp(im->path, path) == 0) { hit = i; continue; }
        if (!im->path && free_slot < 0) free_slot = i;
    }
    int maxdim = 4096;
    { const char *e = getenv("SILVER_IMAGE_MAX_DIM"); if (e && atoi(e) >= 256) maxdim = atoi(e); }
    long budget = 256L * 1024 * 1024;
    { const char *e = getenv("SILVER_IMAGE_BUDGET_MB"); if (e && atoi(e) >= 16) budget = (long)atoi(e) * 1024 * 1024; }
    if (hit >= 0) {
        SilverImage *im = &w->images[hit];
        im->used = clock_;
        int omax = im->w > im->h ? im->w : im->h, tmax = im->tw > im->th ? im->tw : im->th;
        int need = want > maxdim ? maxdim : want;
        if (want <= 0 || tmax >= omax || tmax * 10 >= need * 9) return im;        /* tekstura wystarcza */
        /* rysowane większe niż tekstura — przeładuj w wyższej rozdzielczości */
        char *keep = strdup(path);
        image_drop(im);
        free_slot = hit;
        path = keep;                                                              /* zwolnimy po załadowaniu */
        SilverImage *r = NULL;
        (void)r;
        SDL_Surface *surf = silver_img_load(path);
        if (!surf) { free((void *)path); return NULL; }
        int ow = surf->w, oh = surf->h, om = ow > oh ? ow : oh;
        int cap = (int)(need * 5 / 4); if (cap > maxdim) cap = maxdim; if (cap < 256) cap = 256;
        int f = om > cap ? (om + cap - 1) / cap : 1;
        SDL_Surface *ds = f > 1 ? box_downscale(surf, f) : NULL;
        SDL_Surface *use = ds ? ds : surf;
        SDL_Texture *tex = SDL_CreateTextureFromSurface(w->ren, use);
        int tw = use->w, th = use->h;
        if (ds) SDL_FreeSurface(ds);
        SDL_FreeSurface(surf);
        if (!tex) { free((void *)path); return NULL; }
        SilverImage *nim = &w->images[free_slot];
        nim->path = (char *)path; nim->tex = tex; nim->w = ow; nim->h = oh; nim->tw = tw; nim->th = th; nim->used = clock_;
        nim->exif = read_exif_orientation(path);
        return nim;
    }
    SDL_Surface *surf = silver_img_load(path);
    if (!surf) return NULL;
    int ow = surf->w, oh = surf->h, om = ow > oh ? ow : oh;
    int cap = want > 0 ? (int)((want > maxdim ? maxdim : want) * 5 / 4) : 512;
    if (cap > maxdim) cap = maxdim;
    if (cap < 256) cap = 256;
    int f = om > cap ? (om + cap - 1) / cap : 1;
    SDL_Surface *ds = f > 1 ? box_downscale(surf, f) : NULL;
    SDL_Surface *use = ds ? ds : surf;
    int tw = use->w, th = use->h;
    /* budżet: wywłaszcz najdawniej używane, aż nowa tekstura się zmieści */
    long need_b = (long)tw * th * 4, cur = image_bytes(w);
    while (cur + need_b > budget) {
        int ol = -1;
        for (int i = 0; i < SILVER_IMAGE_CACHE; i++) if (w->images[i].path && (ol < 0 || w->images[i].used < w->images[ol].used)) ol = i;
        if (ol < 0) break;
        cur -= (long)w->images[ol].tw * w->images[ol].th * 4;
        image_drop(&w->images[ol]);
        if (free_slot < 0) free_slot = ol;
    }
    SDL_Texture *tex = SDL_CreateTextureFromSurface(w->ren, use);
    if (ds) SDL_FreeSurface(ds);
    SDL_FreeSurface(surf);
    if (!tex) return NULL;
    if (free_slot < 0) {                                  /* brak wolnego wpisu: wywłaszcz najdawniej używany */
        for (int i = 0; i < SILVER_IMAGE_CACHE; i++) if (free_slot < 0 || w->images[i].used < w->images[free_slot].used) free_slot = i;
        image_drop(&w->images[free_slot]);
    }
    SilverImage *im = &w->images[free_slot];
    im->path = strdup(path);
    im->tex = tex; im->w = ow; im->h = oh; im->tw = tw; im->th = th; im->used = clock_;
    im->exif = read_exif_orientation(path);
    return im;
}
static SilverImage *find_or_load_image(int h, const char *path) { return find_or_load_image_w(h, path, 0); }

/* 0.4: stan rysowania obrazu ustawiany przez silver_image_xform (jak silver_image_filter, na czas jednego rysowania):
 * g_img_xf bity 0..1 = dodatkowy obrót w ćwiartkach (cw), bit 2 = dodatkowe odbicie poziome, bit 3 = ignoruj EXIF (none);
 * g_img_view = kadr źródła w promilach surowego obrazu (sw > 0 → aktywny). */
static int g_img_xf = 0;
static int g_img_view[4] = { 0, 0, 0, 0 };
int silver_image_xform(int h, int xf, int vx, int vy, int vw, int vh) {
    (void)h; g_img_xf = xf; g_img_view[0] = vx; g_img_view[1] = vy; g_img_view[2] = vw; g_img_view[3] = vh; return 1;
}
/* (obrót cw w stopniach, odbicie) dla orientacji EXIF — SDL: najpierw odbicie, potem obrót */
static void exif_xf(int o, int *rot, int *flip) {
    static const int R[9] = { 0, 0, 0, 180, 180, 270, 90, 90, 270 };
    static const int F[9] = { 0, 0, 1, 0, 1, 1, 0, 1, 0 };
    if (o < 1 || o > 8) o = 1;
    *rot = R[o]; *flip = F[o];
}
/* końcowa transformacja = dodatkowa ∘ bazowa; (r2,f2)∘(r1,f1): rot = r2 + (f2 ? -r1 : r1), flip = f1 ^ f2 */
static void final_xf(SilverImage *im, int *rot, int *flip) {
    int r1 = 0, f1 = 0;
    if (!(g_img_xf & 8)) exif_xf(im->exif, &r1, &f1);
    int r2 = (g_img_xf & 3) * 90, f2 = (g_img_xf >> 2) & 1;
    int r = r2 + (f2 ? -r1 : r1);
    r %= 360; if (r < 0) r += 360;
    *rot = r; *flip = f1 ^ f2;
}
int silver_image_width(int h, const char *path) {
    if (!VALID(h) || !path) return 0;
    SilverImage *im = find_or_load_image(h, path);
    if (!im) return 0;
    if (g_img_view[2] > 0) return im->w * g_img_view[2] / 1000;
    int rot, flip; final_xf(im, &rot, &flip);
    return (rot == 90 || rot == 270) ? im->h : im->w;
}
int silver_image_height(int h, const char *path) {
    if (!VALID(h) || !path) return 0;
    SilverImage *im = find_or_load_image(h, path);
    if (!im) return 0;
    if (g_img_view[3] > 0) return im->h * g_img_view[3] / 1000;
    int rot, flip; final_xf(im, &rot, &flip);
    return (rot == 90 || rot == 270) ? im->w : im->h;
}
/* usuwa obrazek z cache (np. po zmianie pliku na dysku) */
int silver_image_forget(int h, const char *path) {
    if (!VALID(h) || !path) return 0;
    SilverWindow *w = &g_windows[h];
    for (int i = 0; i < SILVER_IMAGE_CACHE; i++) {
        if (w->images[i].path && strcmp(w->images[i].path, path) == 0) {
            SDL_DestroyTexture(w->images[i].tex);
            free(w->images[i].path);
            memset(&w->images[i], 0, sizeof(SilverImage));
            return 1;
        }
    }
    return 0;
}

/* 0.3: image-rendering — 0 domyślne (bez zmian), 1 najbliższy sąsiad (pixelated/crisp-edges), 2 liniowe (smooth) */
static int g_img_filter = 0;
int silver_image_filter(int h, int mode) { (void)h; g_img_filter = mode; return 1; }

int silver_draw_image(int h, const char *path, int x, int y, int w, int rh, int a) {
    CNT(g_cnt_image);
    if (!VALID(h) || !path) return 0;
    SilverImage *im = find_or_load_image_w(h, path, w > rh ? w : rh);
    if (!im) return 0;
    if (g_img_filter == 1) SDL_SetTextureScaleMode(im->tex, SDL_ScaleModeNearest);
    else if (g_img_filter == 2) SDL_SetTextureScaleMode(im->tex, SDL_ScaleModeLinear);
    SDL_SetTextureBlendMode(im->tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureAlphaMod(im->tex, (Uint8)a);
    SDL_Rect dst = { x, y, w, rh };
    SDL_Rect src, *sp = NULL;
    if (g_img_view[2] > 0 && g_img_view[3] > 0) {
        src.x = im->tw * g_img_view[0] / 1000; src.y = im->th * g_img_view[1] / 1000;
        src.w = im->tw * g_img_view[2] / 1000; src.h = im->th * g_img_view[3] / 1000;
        if (src.w < 1) src.w = 1;
        if (src.h < 1) src.h = 1;
        sp = &src;
    }
    int rot = 0, flip = 0;
    if (g_img_view[2] > 0) { rot = (g_img_xf & 3) * 90; flip = (g_img_xf >> 2) & 1; }
    else final_xf(im, &rot, &flip);
    if (rot == 0 && !flip) {
        SDL_RenderCopy(g_windows[h].ren, im->tex, sp, &dst);
    } else {
        SDL_Rect d2 = dst;
        if (rot == 90 || rot == 270) {   /* prostokąt przed obrotem ma zamienione boki, ten sam środek */
            int cx = x + w / 2, cy = y + rh / 2;
            d2.w = rh; d2.h = w; d2.x = cx - d2.w / 2; d2.y = cy - d2.h / 2;
        }
        SDL_RenderCopyEx(g_windows[h].ren, im->tex, sp, &d2, (double)rot, NULL, flip ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
    }
    return 1;
}


/* ---- 0.4: kafelkowanie obrazków i gradientów (background-*, mask-*, border-image) ----
 * kind 0: src = ścieżka obrazka; kind 1: src = specyfikacja gradientu (patrz silver_fx.h).
 * Kafelek tw×th (px logiczne) jest rysowany od (tx,ty) co (stepx,stepy); repx/repy włączają powtarzanie
 * w danej osi; wszystko przycięte do prostokąta (cx,cy,cw,ch) (część wspólna z aktualnym przycięciem). */
static SDL_Texture *fx_texture(SDL_Renderer *ren, const uint32_t *px, int w, int h);
#define GRAD_CACHE 24
static struct { char *key; SDL_Texture *tex; SDL_Renderer *ren; unsigned used; } g_grad_cache[GRAD_CACHE];

static SDL_Texture *gradient_texture(SilverWindow *sw, const char *spec, int tw, int th) {
    static unsigned clk = 0;
    clk++;
    int pw = (tw * sw->scale_pct + 50) / 100, ph = (th * sw->scale_pct + 50) / 100;
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 4096) pw = 4096;
    if (ph > 4096) ph = 4096;
    char keybuf[2300];
    snprintf(keybuf, sizeof(keybuf), "%dx%d#%s", pw, ph, spec);
    int free_i = -1, old_i = 0;
    for (int i = 0; i < GRAD_CACHE; i++) {
        if (g_grad_cache[i].key && g_grad_cache[i].ren == sw->ren && strcmp(g_grad_cache[i].key, keybuf) == 0) {
            g_grad_cache[i].used = clk;
            return g_grad_cache[i].tex;
        }
        if (!g_grad_cache[i].key && free_i < 0) free_i = i;
        if (g_grad_cache[i].key && g_grad_cache[i].used < g_grad_cache[old_i].used) old_i = i;
    }
    uint32_t *px = (uint32_t *)malloc((size_t)pw * (size_t)ph * 4);
    if (!px) return NULL;
    if (!fx_gradient_render(px, pw, ph, spec)) { free(px); return NULL; }
    /* tekstura z niemnożonym kolorem + zwykłe BLEND (działa też w rendererze programowym) */
    for (long i = 0; i < (long)pw * ph; i++) {
        uint32_t q = px[i];
        int a = FX_A(q);
        if (a > 0 && a < 255) px[i] = FX_PACK(a, fx_clamp255(FX_R(q) * 255 / a), fx_clamp255(FX_G(q) * 255 / a), fx_clamp255(FX_B(q) * 255 / a));
    }
    SDL_Texture *t = fx_texture(sw->ren, px, pw, ph);
    free(px);
    if (!t) return NULL;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    int slot = free_i >= 0 ? free_i : old_i;
    if (g_grad_cache[slot].key) { SDL_DestroyTexture(g_grad_cache[slot].tex); free(g_grad_cache[slot].key); }
    g_grad_cache[slot].key = strdup(keybuf);
    g_grad_cache[slot].tex = t;
    g_grad_cache[slot].ren = sw->ren;
    g_grad_cache[slot].used = clk;
    return t;
}

/* usuwa tekstury gradientów należące do zamykanego renderera (adres renderera może zostać użyty ponownie) */
static void grad_cache_purge(SDL_Renderer *ren) {
    for (int i = 0; i < GRAD_CACHE; i++) {
        if (g_grad_cache[i].key && g_grad_cache[i].ren == ren) {
            SDL_DestroyTexture(g_grad_cache[i].tex);
            free(g_grad_cache[i].key);
            g_grad_cache[i].key = NULL;
            g_grad_cache[i].tex = NULL;
            g_grad_cache[i].ren = NULL;
        }
    }
}

static int floor_div(int a, int b) { int q = a / b; if ((a % b != 0) && ((a < 0) != (b < 0))) q--; return q; }

int silver_draw_tiled(int h, int kind, const char *src, int cx, int cy, int cw, int ch,
                      int tx, int ty, int tw, int th, int stepx, int stepy, int repx, int repy, int alpha) {
    if (!VALID(h) || !src || tw < 1 || th < 1 || cw < 1 || ch < 1) return 0;
    SilverWindow *sw = &g_windows[h];
    SDL_Texture *tex = NULL;
    if (kind == 1) {
        tex = gradient_texture(sw, src, tw, th);
    } else {
        SilverImage *im = find_or_load_image_w(h, src, tw > th ? tw : th);
        if (im) {
            tex = im->tex;
            if (g_img_filter == 1) SDL_SetTextureScaleMode(tex, SDL_ScaleModeNearest);
            else if (g_img_filter == 2) SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        }
    }
    if (!tex) return 0;
    SDL_SetTextureAlphaMod(tex, (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha));
    if (stepx < 1) stepx = tw;
    if (stepy < 1) stepy = th;
    /* przycięcie = część wspólna (cx,cy,cw,ch) z bieżącym */
    SDL_Rect want = { cx, cy, cw, ch }, cur, isect;
    int had = SDL_RenderIsClipEnabled(sw->ren);
    SDL_RenderGetClipRect(sw->ren, &cur);
    if (had) {
        if (!SDL_IntersectRect(&want, &cur, &isect)) return 1;
    } else isect = want;
    SDL_RenderSetClipRect(sw->ren, &isect);
    int x0 = repx ? tx + floor_div(isect.x - tx, stepx) * stepx : tx;
    int y0 = repy ? ty + floor_div(isect.y - ty, stepy) * stepy : ty;
    int xe = repx ? isect.x + isect.w : tx + 1;
    int ye = repy ? isect.y + isect.h : ty + 1;
    int count = 0;
    for (int y = y0; y < ye && count < 40000; y += stepy) {
        for (int x = x0; x < xe && count < 40000; x += stepx) {
            SDL_Rect dst = { x, y, tw, th };
            SDL_RenderCopy(sw->ren, tex, NULL, &dst);
            count++;
            if (!repx) break;
        }
        if (!repy) break;
    }
    CNT(g_cnt_image);
    if (had) SDL_RenderSetClipRect(sw->ren, &cur);
    else SDL_RenderSetClipRect(sw->ren, NULL);
    return 1;
}

/* ---- 0.4: SVG (NanoSVG) — silver_draw_svg rysuje znacznik SVG w prostokącie (x,y,w,h) w px logicznych ---- */
#define SVG_CACHE 16
static struct { unsigned long long hash; int pw, ph; SDL_Texture *tex; SDL_Renderer *ren; unsigned used; } g_svg_cache[SVG_CACHE];

static unsigned long long fnv64(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static void svg_cache_purge(SDL_Renderer *ren) {
    for (int i = 0; i < SVG_CACHE; i++)
        if (g_svg_cache[i].tex && g_svg_cache[i].ren == ren) { SDL_DestroyTexture(g_svg_cache[i].tex); g_svg_cache[i].tex = NULL; g_svg_cache[i].ren = NULL; }
}

int silver_draw_svg(int h, const char *markup, int x, int y, int w, int hh, int alpha) {
    if (!VALID(h) || !markup || w < 1 || hh < 1) return 0;
    SilverWindow *sw = &g_windows[h];
    static unsigned clk = 0;
    clk++;
    int pw = (w * sw->scale_pct + 50) / 100, ph = (hh * sw->scale_pct + 50) / 100;
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 4096) pw = 4096;
    if (ph > 4096) ph = 4096;
    unsigned long long key = fnv64(markup) ^ ((unsigned long long)pw * 2654435761ULL) ^ ((unsigned long long)ph * 40503ULL << 20);
    SDL_Texture *tex = NULL;
    int slot = -1, old_i = 0;
    for (int i = 0; i < SVG_CACHE; i++) {
        if (g_svg_cache[i].tex && g_svg_cache[i].ren == sw->ren && g_svg_cache[i].hash == key && g_svg_cache[i].pw == pw && g_svg_cache[i].ph == ph) {
            tex = g_svg_cache[i].tex; g_svg_cache[i].used = clk; break;
        }
        if (!g_svg_cache[i].tex && slot < 0) slot = i;
        if (g_svg_cache[i].tex && g_svg_cache[i].used < g_svg_cache[old_i].used) old_i = i;
    }
    if (!tex && (!strncmp(markup, "draw\x1f", 5) || !strncmp(markup, "fx\x1f", 3))) {
        /* 0.4: znacznik warstwowy (clip-path / mask / filter) — patrz silver_svgfx.h */
        unsigned char *rgba = sfx_render(markup, pw, ph);
        if (!rgba) return 0;
        uint32_t *px = (uint32_t *)malloc((size_t)pw * (size_t)ph * 4);
        if (px) {
            for (long i = 0; i < (long)pw * ph; i++) {
                const unsigned char *q = rgba + i * 4;
                px[i] = FX_PACK(q[3], q[0], q[1], q[2]);
            }
            tex = fx_texture(sw->ren, px, pw, ph);
            free(px);
        }
        free(rgba);
        if (!tex) return 0;
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        int sl = slot >= 0 ? slot : old_i;
        if (g_svg_cache[sl].tex) SDL_DestroyTexture(g_svg_cache[sl].tex);
        g_svg_cache[sl].hash = key; g_svg_cache[sl].pw = pw; g_svg_cache[sl].ph = ph;
        g_svg_cache[sl].tex = tex; g_svg_cache[sl].ren = sw->ren; g_svg_cache[sl].used = clk;
    }
    if (!tex) {
        char *copy = strdup(markup);
        if (!copy) return 0;
        NSVGimage *img = nsvgParse(copy, "px", 96.0f);
        free(copy);
        if (!img) return 0;
        NSVGrasterizer *rast = nsvgCreateRasterizer();
        unsigned char *rgba = (unsigned char *)calloc((size_t)pw * (size_t)ph, 4);
        if (!rast || !rgba || img->width <= 0 || img->height <= 0) {
            if (rast) nsvgDeleteRasterizer(rast);
            free(rgba); nsvgDelete(img);
            return 0;
        }
        /* dopasowanie jak preserveAspectRatio="xMidYMid meet" względem rozmiaru obrazu */
        float sx = (float)pw / img->width, sy = (float)ph / img->height;
        float sc = sx < sy ? sx : sy;
        float ox = ((float)pw - img->width * sc) * 0.5f, oy = ((float)ph - img->height * sc) * 0.5f;
        nsvgRasterize(rast, img, ox, oy, sc, rgba, pw, ph, pw * 4);
        /* shape-rendering: crispEdges / optimizeSpeed (atrybut data-sr na korzeniu) → bez antyaliasingu */
        if (strstr(markup, "data-sr=\"crisp") || strstr(markup, "data-sr=\"optimizespeed")) {
            for (long qi = 0; qi < (long)pw * ph; qi++) rgba[qi * 4 + 3] = rgba[qi * 4 + 3] >= 128 ? 255 : 0;
        }
        uint32_t *px = (uint32_t *)malloc((size_t)pw * (size_t)ph * 4);
        if (px) {
            for (long i = 0; i < (long)pw * ph; i++) {
                const unsigned char *q = rgba + i * 4;
                px[i] = FX_PACK(q[3], q[0], q[1], q[2]);
            }
            tex = fx_texture(sw->ren, px, pw, ph);
            free(px);
        }
        free(rgba);
        nsvgDeleteRasterizer(rast);
        nsvgDelete(img);
        if (!tex) return 0;
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        int sl = slot >= 0 ? slot : old_i;
        if (g_svg_cache[sl].tex) SDL_DestroyTexture(g_svg_cache[sl].tex);
        g_svg_cache[sl].hash = key; g_svg_cache[sl].pw = pw; g_svg_cache[sl].ph = ph;
        g_svg_cache[sl].tex = tex; g_svg_cache[sl].ren = sw->ren; g_svg_cache[sl].used = clk;
    }
    SDL_SetTextureAlphaMod(tex, (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha));
    SDL_Rect dst = { x, y, w, hh };
    SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
    CNT(g_cnt_image);
    SDL_RenderCopy(sw->ren, tex, NULL, &dst);
    return 1;
}

/* Rysuje fragment źródła (obrazek lub gradient) w prostokącie docelowym z kafelkowaniem — do border-image / mask-border.
 * piece = "sx,sy,sw,sh,dx,dy,dw,dh,tw,th,tx,ty,stepx,stepy,repx,repy":
 *   (sx,sy,sw,sh) fragment źródła w px naturalnych (dla gradientu: w obszarze nat_w×nat_h),
 *   (dx,dy,dw,dh) obszar docelowy (przycięcie), kafelek tw×th od (tx,ty) co (stepx,stepy), repx/repy = powtarzanie. */
int silver_draw_part(int h, int kind, const char *src, int nat_w, int nat_h, int alpha, const char *piece) {
    if (!VALID(h) || !src || !piece || nat_w < 1 || nat_h < 1) return 0;
    int v[16];
    if (sscanf(piece, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7],
               &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15]) != 16) return 0;
    SilverWindow *sw = &g_windows[h];
    double bi_kx = 1.0, bi_ky = 1.0;
    SDL_Texture *tex = NULL;
    float k = 1.0f;     /* skala źródła → tekstura */
    if (kind == 1) {
        tex = gradient_texture(sw, src, nat_w, nat_h);
        k = sw->scale_pct / 100.0f;
    } else {
        SilverImage *im = find_or_load_image(h, src);
        if (im) {
            tex = im->tex;
            if (im->w > 0 && im->h > 0) { bi_kx = (double)im->tw / im->w; bi_ky = (double)im->th / im->h; }
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            if (g_img_filter == 1) SDL_SetTextureScaleMode(tex, SDL_ScaleModeNearest);
            else if (g_img_filter == 2) SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
        }
    }
    if (!tex) return 0;
    int sx = (int)(v[0] * bi_kx), sy = (int)(v[1] * bi_ky), sw_ = (int)(v[2] * bi_kx + 0.5), sh_ = (int)(v[3] * bi_ky + 0.5);   /* źródło w pikselach tekstury (obraz mógł zostać zmniejszony) */
    if (sw_ < 1 && v[2] > 0) sw_ = 1;
    if (sh_ < 1 && v[3] > 0) sh_ = 1;
    int dx = v[4], dy = v[5], dw = v[6], dh = v[7];
    int tw = v[8], th = v[9], tx = v[10], ty = v[11], stx = v[12], sty = v[13], repx = v[14], repy = v[15];
    if (sw_ < 1 || sh_ < 1 || dw < 1 || dh < 1 || tw < 1 || th < 1) return 1;
    if (stx < 1) stx = tw;
    if (sty < 1) sty = th;
    SDL_Rect srcr = { (int)lroundf(sx * k), (int)lroundf(sy * k), (int)lroundf(sw_ * k), (int)lroundf(sh_ * k) };
    if (srcr.w < 1) srcr.w = 1;
    if (srcr.h < 1) srcr.h = 1;
    SDL_SetTextureAlphaMod(tex, (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha));
    SDL_Rect want = { dx, dy, dw, dh }, cur, isect;
    int had = SDL_RenderIsClipEnabled(sw->ren);
    SDL_RenderGetClipRect(sw->ren, &cur);
    if (had) { if (!SDL_IntersectRect(&want, &cur, &isect)) return 1; } else isect = want;
    SDL_RenderSetClipRect(sw->ren, &isect);
    int x0 = repx ? tx + floor_div(isect.x - tx, stx) * stx : tx;
    int y0 = repy ? ty + floor_div(isect.y - ty, sty) * sty : ty;
    int xe = repx ? isect.x + isect.w : tx + 1;
    int ye = repy ? isect.y + isect.h : ty + 1;
    int count = 0;
    for (int y = y0; y < ye && count < 20000; y += sty) {
        for (int x = x0; x < xe && count < 20000; x += stx) {
            SDL_Rect dst = { x, y, tw, th };
            SDL_RenderCopy(sw->ren, tex, &srcr, &dst);
            count++;
            if (!repx) break;
        }
        if (!repy) break;
    }
    CNT(g_cnt_image);
    if (had) SDL_RenderSetClipRect(sw->ren, &cur); else SDL_RenderSetClipRect(sw->ren, NULL);
    return 1;
}

/* ====================================================================
 *  0.3: warstwy z transformacją afiniczną (obrót, pochylenie, skala)
 *  silver_layer_begin → zwykłe rysowanie (współrzędne okna) → silver_layer_end.
 *  Zawartość trafia do tekstury docelowej, a end składa ją na ekranie macierzą
 *  p' = pivot + A·(p − pivot) + (e,f), gdzie A = [[a c][b d]] (a–d ×1000).
 * ==================================================================== */
#define SILVER_LAYER_MAX 4
typedef struct {
    SDL_Texture *tex, *prev_target;
    SDL_Rect     prev_vp, prev_clip;
    int          had_clip, x, y, w, h, win;
} SilverLayer;
static SilverLayer g_layers[SILVER_LAYER_MAX];
static int         g_layer_n = 0;

int silver_layer_begin(int h, int x, int y, int w, int hh) {
    if (!VALID(h) || g_layer_n >= SILVER_LAYER_MAX || w <= 0 || hh <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    if (w > 4096) w = 4096;
    if (hh > 4096) hh = 4096;
    int pw = (w * sw->scale_pct + 50) / 100, ph = (hh * sw->scale_pct + 50) / 100;
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    SDL_Texture *tex = SDL_CreateTexture(sw->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, pw, ph);
    if (!tex) return 0;
    SilverLayer *L = &g_layers[g_layer_n];
    L->tex = tex; L->x = x; L->y = y; L->w = w; L->h = hh; L->win = h;
    L->prev_target = SDL_GetRenderTarget(sw->ren);
    SDL_RenderGetViewport(sw->ren, &L->prev_vp);
    L->had_clip = SDL_RenderIsClipEnabled(sw->ren) ? 1 : 0;
    SDL_RenderGetClipRect(sw->ren, &L->prev_clip);
    if (SDL_SetRenderTarget(sw->ren, tex) != 0) { SDL_DestroyTexture(tex); return 0; }
    SDL_RenderSetClipRect(sw->ren, NULL);
    SDL_SetRenderDrawBlendMode(sw->ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(sw->ren, 0, 0, 0, 0);
    SDL_RenderClear(sw->ren);
    SDL_Rect vp = { -x, -y, 16384, 16384 };
    SDL_RenderSetViewport(sw->ren, &vp);
    g_layer_n++;
    return 1;
}

/* ---- 0.4: efekty warstw (filter / mask / mix-blend-mode) — operacje na pikselach, patrz silver_fx.h ---- */
static struct { uint8_t *m; int w, h; } g_mask = { NULL, 0, 0 };

static void fx_mask_clear(void) {
    free(g_mask.m);
    g_mask.m = NULL; g_mask.w = g_mask.h = 0;
}

int silver_mask_clear(void) { fx_mask_clear(); return 1; }

/* Czyta cały cel renderowania (tekstura warstwy) jako ARGB8888 przemnożone alfą; wynik malloc, NULL przy błędzie. */
static uint32_t *fx_read_target(SDL_Renderer *ren, int pw, int ph) {
    uint32_t *px = (uint32_t *)malloc((size_t)pw * (size_t)ph * 4);
    if (!px) return NULL;
    float osx, osy; SDL_RenderGetScale(ren, &osx, &osy);
    SDL_Rect ovp; SDL_RenderGetViewport(ren, &ovp);
    SDL_RenderSetScale(ren, 1.0f, 1.0f);
    SDL_RenderSetViewport(ren, NULL);
    int ok = SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ARGB8888, px, pw * 4) == 0;
    SDL_RenderSetViewport(ren, &ovp);
    SDL_RenderSetScale(ren, osx, osy);
    if (!ok) { free(px); return NULL; }
    return px;
}

static SDL_Texture *fx_texture(SDL_Renderer *ren, const uint32_t *px, int w, int h) {
    SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (!t) return NULL;
    SDL_UpdateTexture(t, NULL, px, w * 4);
    return t;
}

/* Wykonuje filtry z `spec` (rozdzielone ';'): blur:σ  sat:%  hue:deg  shadow:dx,dy,σ,r,g,b,a  mask.
 * Zwraca tryb mieszania z `blend:<nazwa>` (FX_NORMAL gdy brak) przez *blend. scale = skala HiDPI. */
static void fx_run_spec(uint32_t *px, int pw, int ph, const char *spec, float scale, int *blend) {
    char buf[512];
    strncpy(buf, spec, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
    char *save = NULL;
    *blend = FX_NORMAL;
    for (char *tok = strtok_r(buf, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
        if (strncmp(tok, "blur:", 5) == 0) {
            fx_gauss_blur(px, pw, ph, (float)atof(tok + 5) * scale);
        } else if (strncmp(tok, "sat:", 4) == 0) {
            fx_saturate(px, (long)pw * ph, (float)atof(tok + 4) / 100.0f);
        } else if (strncmp(tok, "hue:", 4) == 0) {
            fx_hue_rotate(px, (long)pw * ph, (float)atof(tok + 4));
        } else if (strncmp(tok, "shadow:", 7) == 0) {
            int dx = 0, dy = 0, r = 0, g = 0, b = 0, a = 255; float sg = 0;
            sscanf(tok + 7, "%d,%d,%f,%d,%d,%d,%d", &dx, &dy, &sg, &r, &g, &b, &a);
            fx_drop_shadow(px, pw, ph, (int)lroundf(dx * scale), (int)lroundf(dy * scale), sg * scale, r, g, b, a);
        } else if (strcmp(tok, "mask") == 0) {
            if (g_mask.m && g_mask.w == pw && g_mask.h == ph) fx_apply_mask(px, g_mask.m, (long)pw * ph);
            fx_mask_clear();
        } else if (strncmp(tok, "blend:", 6) == 0) {
            *blend = fx_blend_mode_from_name(tok + 6);
        }
    }
}

/* Jak silver_layer_end, ale z efektami na pikselach warstwy (spec == NULL/"" → zwykłe składanie).
 * mix-blend-mode jest stosowany tylko przy macierzy tożsamościowej; inaczej warstwa składa się normalnie. */
int silver_layer_end_fx(int h, int a, int b, int c, int d, int e, int f, int ox, int oy, int alpha, const char *spec) {
    if (!VALID(h) || g_layer_n <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    SilverLayer *L = &g_layers[--g_layer_n];
    int has_spec = spec && *spec;
    int blend = FX_NORMAL;
    int pw = 0, ph = 0;
    uint32_t *px = NULL;
    /* renderer programowy nie zna trybów własnych → składanie „przemnożone” niedostępne; wtedy czytamy
     * piksele i zamieniamy je na niemnożoną alfę, by zwykłe BLEND dawało poprawny wynik */
    SDL_BlendMode pm_probe = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD,
                                                        SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
    int premult_ok = SDL_SetTextureBlendMode(L->tex, pm_probe) == 0;
    if (has_spec || !premult_ok) {
        SDL_QueryTexture(L->tex, NULL, NULL, &pw, &ph);
        SDL_RenderSetClipRect(sw->ren, NULL);
        px = fx_read_target(sw->ren, pw, ph);
        if (px && has_spec) fx_run_spec(px, pw, ph, spec, sw->scale_pct / 100.0f, &blend);
    }
    SDL_SetRenderTarget(sw->ren, L->prev_target);
    SDL_RenderSetViewport(sw->ren, &L->prev_vp);
    if (L->had_clip) SDL_RenderSetClipRect(sw->ren, &L->prev_clip);
    else SDL_RenderSetClipRect(sw->ren, NULL);
    int identity = (a == 1000 && b == 0 && c == 0 && d == 1000);
    Uint8 al = (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha);

    if (px && blend != FX_NORMAL && identity) {
        /* tło = to, co już jest w celu pod prostokątem warstwy; składamy wg trybu i nadpisujemy (NONE) */
        float sc = sw->scale_pct / 100.0f;
        int tw = 0, th = 0;
        SDL_Texture *tgt = SDL_GetRenderTarget(sw->ren);
        if (tgt) SDL_QueryTexture(tgt, NULL, NULL, &tw, &th); else SDL_GetRendererOutputSize(sw->ren, &tw, &th);
        int dlx = L->x + e, dly = L->y + f;                       /* prostokąt logiczny w układzie celu */
        int rx = (int)lroundf((dlx + L->prev_vp.x) * sc), ry = (int)lroundf((dly + L->prev_vp.y) * sc);
        uint32_t *bd = (uint32_t *)calloc((size_t)pw * (size_t)ph, 4);
        if (bd) {
            int x0 = rx < 0 ? -rx : 0, y0 = ry < 0 ? -ry : 0;
            int x1 = rx + pw > tw ? tw - rx : pw, y1 = ry + ph > th ? th - ry : ph;
            if (x1 > x0 && y1 > y0) {
                SDL_Rect rr = { rx + x0, ry + y0, x1 - x0, y1 - y0 };
                uint32_t *rowbuf = (uint32_t *)malloc((size_t)(x1 - x0) * (size_t)(y1 - y0) * 4);
                if (rowbuf) {
                    float osx, osy; SDL_RenderGetScale(sw->ren, &osx, &osy);
                    SDL_Rect ovp; SDL_RenderGetViewport(sw->ren, &ovp);
                    SDL_Rect oclip; int hadc = SDL_RenderIsClipEnabled(sw->ren);
                    SDL_RenderGetClipRect(sw->ren, &oclip);
                    SDL_RenderSetClipRect(sw->ren, NULL);
                    SDL_RenderSetScale(sw->ren, 1.0f, 1.0f);
                    SDL_RenderSetViewport(sw->ren, NULL);
                    if (SDL_RenderReadPixels(sw->ren, &rr, SDL_PIXELFORMAT_ARGB8888, rowbuf, (x1 - x0) * 4) == 0) {
                        for (int yy = y0; yy < y1; yy++)
                            memcpy(bd + (size_t)yy * pw + x0, rowbuf + (size_t)(yy - y0) * (x1 - x0), (size_t)(x1 - x0) * 4);
                    }
                    SDL_RenderSetViewport(sw->ren, &ovp);
                    SDL_RenderSetScale(sw->ren, osx, osy);
                    if (hadc) SDL_RenderSetClipRect(sw->ren, &oclip);
                    free(rowbuf);
                }
            }
            fx_blend(bd, px, (long)pw * ph, blend, al);
            SDL_Texture *bt = fx_texture(sw->ren, bd, pw, ph);
            if (bt) {
                SDL_SetTextureBlendMode(bt, SDL_BLENDMODE_NONE);
                SDL_Rect dst = { dlx, dly, L->w, L->h };
                SDL_RenderCopy(sw->ren, bt, NULL, &dst);
                SDL_DestroyTexture(bt);
            }
            free(bd);
        }
        free(px);
        SDL_DestroyTexture(L->tex);
        L->tex = NULL;
        return 1;
    }
    if (px) {
        if (!premult_ok) {
            for (long qi = 0; qi < (long)pw * ph; qi++) {
                uint32_t q = px[qi];
                int qa = FX_A(q);
                if (qa > 0 && qa < 255)
                    px[qi] = FX_PACK(qa, fx_clamp255(FX_R(q) * 255 / qa), fx_clamp255(FX_G(q) * 255 / qa), fx_clamp255(FX_B(q) * 255 / qa));
            }
        }
        SDL_Texture *nt = fx_texture(sw->ren, px, pw, ph);
        if (nt) { SDL_DestroyTexture(L->tex); L->tex = nt; }
        free(px);
    }
    float fa = a / 1000.0f, fb = b / 1000.0f, fc = c / 1000.0f, fd = d / 1000.0f;
    float cx[4] = { (float)L->x, (float)(L->x + L->w), (float)(L->x + L->w), (float)L->x };
    float cy[4] = { (float)L->y, (float)L->y, (float)(L->y + L->h), (float)(L->y + L->h) };
    float tu[4] = { 0, 1, 1, 0 }, tv[4] = { 0, 0, 1, 1 };
    SDL_BlendMode pm = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD,
                                                  SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
    /* tekstura warstwy ma kolory przemnożone alfą → składanie (ONE, 1−srcA); renderer programowy
     * nie zna trybów własnych — wtedy zwykłe BLEND i niemnożony kolor wierzchołków */
    int premult = SDL_SetTextureBlendMode(L->tex, pm) == 0;
    if (!premult) SDL_SetTextureBlendMode(L->tex, SDL_BLENDMODE_BLEND);
    SDL_Vertex v[4];
    for (int i = 0; i < 4; i++) {
        float u = cx[i] - (float)ox, w2 = cy[i] - (float)oy;
        v[i].position.x = (float)ox + fa * u + fc * w2 + (float)e;
        v[i].position.y = (float)oy + fb * u + fd * w2 + (float)f;
        Uint8 cm = premult ? al : 255;
        v[i].color.r = cm; v[i].color.g = cm; v[i].color.b = cm; v[i].color.a = al;
        v[i].tex_coord.x = tu[i]; v[i].tex_coord.y = tv[i];
    }
    int idx[6] = { 0, 1, 2, 0, 2, 3 };
    SDL_SetTextureScaleMode(L->tex, SDL_ScaleModeLinear);
    CNT(g_cnt_other);
    SDL_RenderGeometry(sw->ren, L->tex, v, 4, idx, 6);
    SDL_DestroyTexture(L->tex);
    L->tex = NULL;
    return 1;
}

int silver_layer_end(int h, int a, int b, int c, int d, int e, int f, int ox, int oy, int alpha) {
    return silver_layer_end_fx(h, a, b, c, d, e, f, ox, oy, alpha, NULL);
}

/* Kończy warstwę-maskę bez składania: zapamiętuje jej krycie (mode 0) lub luminancję (mode 1) jako maskę.
 * op: 0 zastąp, 1 add, 2 subtract, 3 intersect, 4 exclude (mask-composite przy wielu warstwach maski). */
/* 0.4: pas kanału alfa obrazu dla shape-outside: url(). Pas `band` z `bands` poziomych pasów; `thresh_pm` w promilach.
 * Zwraca l * 2048 + r (promile szerokości, r > l) albo -1, gdy w pasie nie ma pikseli o alfa > threshold lub obrazu nie da się wczytać.
 * Powierzchnia ostatnio użytego obrazu jest trzymana w pamięci (kolejne pasy tego samego obrazu nie ładują pliku od nowa). */
int silver_image_alpha_band(int h, const char *path, int bands, int band, int thresh_pm) {
    static SDL_Surface *sf = NULL;
    static char cached[512] = "";
    (void)h;
    if (!path || bands < 1 || band < 0 || band >= bands) return -1;
    if (!sf || strcmp(cached, path) != 0) {
        if (sf) { SDL_FreeSurface(sf); sf = NULL; }
        cached[0] = 0;
        SDL_Surface *raw = silver_img_load(path);
        if (!raw) return -1;
        sf = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(raw);
        if (!sf) return -1;
        snprintf(cached, sizeof(cached), "%s", path);
    }
    if (sf->w < 1 || sf->h < 1) return -1;
    int thr = thresh_pm * 255 / 1000;
    int y0 = band * sf->h / bands, y1 = (band + 1) * sf->h / bands;
    if (y1 <= y0) y1 = y0 + 1;
    if (y1 > sf->h) y1 = sf->h;
    int lo = sf->w, hi = -1;
    for (int y = y0; y < y1; y++) {
        const Uint8 *row = (const Uint8 *)sf->pixels + (size_t)y * sf->pitch;
        for (int x = 0; x < sf->w; x++) {
            if (row[x * 4 + 3] > thr) { if (x < lo) lo = x; if (x > hi) hi = x; }
        }
    }
    if (hi < 0) return -1;
    return (lo * 1000 / sf->w) * 2048 + ((hi + 1) * 1000 / sf->w);
}

/* 0.4: warstwa rysowana przez macierz 4×4 (transformacje 3D). `mat` = 16 liczb ×1e6 (wierszowo, współrzędne dokumentu,
 * po rzutowaniu x'=X/W), `dy` = przesunięcie przewijania (macierz jest w układzie dokumentu), `hide_back` = backface-visibility: hidden.
 * Prostokąt warstwy dzielony na siatkę 16×16 i rzutowany punkt po punkcie (poprawna perspektywa); punkty z W<=0 są pomijane. */
int silver_layer_end_3d(int h, const char *mat, int dy, int alpha, int hide_back) {
    if (!VALID(h) || g_layer_n <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    SilverLayer *L = &g_layers[--g_layer_n];
    double m[16];
    int ok = 1;
    {
        const char *p = mat;
        for (int i = 0; i < 16; i++) {
            char *end = NULL;
            long long v = strtoll(p ? p : "", &end, 10);
            if (!end || end == p) { ok = 0; break; }
            m[i] = (double)v / 1000000.0;
            p = end;
        }
    }
    SDL_SetRenderTarget(sw->ren, L->prev_target);
    SDL_RenderSetViewport(sw->ren, &L->prev_vp);
    if (L->had_clip) SDL_RenderSetClipRect(sw->ren, &L->prev_clip);
    else SDL_RenderSetClipRect(sw->ren, NULL);
    if (!ok) { SDL_DestroyTexture(L->tex); L->tex = NULL; return 0; }
    Uint8 al = (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha);
    enum { N = 16 };
    SDL_Vertex v[(N + 1) * (N + 1)];
    int valid[(N + 1) * (N + 1)];
    for (int gj = 0; gj <= N; gj++) {
        for (int gi = 0; gi <= N; gi++) {
            double u = (double)gi / N, t = (double)gj / N;
            double x = L->x + u * L->w, y = (L->y - dy) + t * L->h;      /* y w układzie dokumentu */
            double qx = m[0] * x + m[1] * y + m[3];
            double qy = m[4] * x + m[5] * y + m[7];
            double qw = m[12] * x + m[13] * y + m[15];
            int idx = gj * (N + 1) + gi;
            valid[idx] = qw > 1e-4;
            if (valid[idx]) {
                v[idx].position.x = (float)(qx / qw);
                v[idx].position.y = (float)(qy / qw + dy);
            } else {
                v[idx].position.x = 0; v[idx].position.y = 0;
            }
            v[idx].tex_coord.x = (float)u; v[idx].tex_coord.y = (float)t;
        }
    }
    /* tył: pole czworokąta (0,0)-(N,0)-(N,N)-(0,N) ze znakiem */
    int back = 0;
    {
        int i0 = 0, i1 = N, i2 = N * (N + 1) + N, i3 = N * (N + 1);
        if (valid[i0] && valid[i1] && valid[i2] && valid[i3]) {
            double ar = 0;
            int ids[4] = { i0, i1, i2, i3 };
            for (int k = 0; k < 4; k++) {
                int a = ids[k], b = ids[(k + 1) % 4];
                ar += (double)v[a].position.x * v[b].position.y - (double)v[b].position.x * v[a].position.y;
            }
            back = ar < 0;
        }
    }
    if (back && hide_back) { SDL_DestroyTexture(L->tex); L->tex = NULL; return 1; }
    SDL_BlendMode pm = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD,
                                                  SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
    int premult = SDL_SetTextureBlendMode(L->tex, pm) == 0;
    if (!premult) SDL_SetTextureBlendMode(L->tex, SDL_BLENDMODE_BLEND);
    Uint8 cm = premult ? al : 255;
    for (int i = 0; i < (N + 1) * (N + 1); i++) {
        v[i].color.r = cm; v[i].color.g = cm; v[i].color.b = cm; v[i].color.a = al;
    }
    int idxs[N * N * 6];
    int ni = 0;
    for (int gj = 0; gj < N; gj++) {
        for (int gi = 0; gi < N; gi++) {
            int a = gj * (N + 1) + gi, b = a + 1, c = a + (N + 1) + 1, d = a + (N + 1);
            if (!(valid[a] && valid[b] && valid[c] && valid[d])) continue;
            idxs[ni++] = a; idxs[ni++] = b; idxs[ni++] = c;
            idxs[ni++] = a; idxs[ni++] = c; idxs[ni++] = d;
        }
    }
    SDL_SetTextureScaleMode(L->tex, SDL_ScaleModeLinear);
    CNT(g_cnt_other);
    if (ni > 0) SDL_RenderGeometry(sw->ren, L->tex, v, (N + 1) * (N + 1), idxs, ni);
    SDL_DestroyTexture(L->tex);
    L->tex = NULL;
    return 1;
}

int silver_layer_capture_mask(int h, int mode, int op) {
    if (!VALID(h) || g_layer_n <= 0) return 0;
    SilverWindow *sw = &g_windows[h];
    SilverLayer *L = &g_layers[--g_layer_n];
    int pw = 0, ph = 0;
    SDL_QueryTexture(L->tex, NULL, NULL, &pw, &ph);
    SDL_RenderSetClipRect(sw->ren, NULL);
    uint32_t *px = fx_read_target(sw->ren, pw, ph);
    SDL_SetRenderTarget(sw->ren, L->prev_target);
    SDL_RenderSetViewport(sw->ren, &L->prev_vp);
    if (L->had_clip) SDL_RenderSetClipRect(sw->ren, &L->prev_clip);
    else SDL_RenderSetClipRect(sw->ren, NULL);
    SDL_DestroyTexture(L->tex);
    L->tex = NULL;
    if (!px) return 0;
    uint8_t *m = (uint8_t *)malloc((size_t)pw * (size_t)ph);
    if (!m) { free(px); return 0; }
    fx_mask_from_pixels(px, m, (long)pw * ph, mode);
    free(px);
    if (op > 0 && g_mask.m && g_mask.w == pw && g_mask.h == ph) {
        fx_mask_combine(g_mask.m, m, (long)pw * ph, op);
        free(m);
    } else {
        free(g_mask.m);
        g_mask.m = m; g_mask.w = pw; g_mask.h = ph;
    }
    return 1;
}

/* Piksel celu renderowania (okno albo bieżąca warstwa) w pikselach fizycznych → 0xAARRGGBB; -1 przy błędzie. */
int silver_pixel(int h, int x, int y) {
    if (!VALID(h)) return -1;
    SilverWindow *sw = &g_windows[h];
    float osx, osy; SDL_RenderGetScale(sw->ren, &osx, &osy);
    SDL_Rect ovp; SDL_RenderGetViewport(sw->ren, &ovp);
    SDL_RenderSetScale(sw->ren, 1.0f, 1.0f);
    SDL_RenderSetViewport(sw->ren, NULL);
    SDL_Rect r = { x, y, 1, 1 };
    uint32_t px = 0;
    int ok = SDL_RenderReadPixels(sw->ren, &r, SDL_PIXELFORMAT_ARGB8888, &px, 4) == 0;
    SDL_RenderSetViewport(sw->ren, &ovp);
    SDL_RenderSetScale(sw->ren, osx, osy);
    return ok ? (int)px : -1;
}

/* Zapis całego okna do PNG (testy wizualne, zrzuty ekranu). */
/* ---- 0.4: druk — renderowanie strony do tekstury i zapis PDF (strony jako obrazy RGB, FlateDecode) ---- */
static SDL_Texture *g_print_tgt = NULL;
int silver_target_begin(int h, int w, int ht) {
    if (!VALID(h) || w < 1 || ht < 1) return 0;
    SilverWindow *sw = &g_windows[h];
    if (g_print_tgt) { SDL_SetRenderTarget(sw->ren, sw->wl_tgt); SDL_DestroyTexture(g_print_tgt); g_print_tgt = NULL; }
    g_print_tgt = SDL_CreateTexture(sw->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, w, ht);
    if (!g_print_tgt) return 0;
    SDL_SetRenderTarget(sw->ren, g_print_tgt);
    SDL_SetRenderDrawColor(sw->ren, 255, 255, 255, 255);
    SDL_RenderClear(sw->ren);
    return 1;
}
int silver_target_end(int h) {
    if (!VALID(h)) return 0;
    SDL_SetRenderTarget(g_windows[h].ren, g_windows[h].wl_tgt);
    if (g_print_tgt) { SDL_DestroyTexture(g_print_tgt); g_print_tgt = NULL; }
    return 1;
}

static unsigned char *g_pdf = NULL;
static size_t g_pdf_len = 0, g_pdf_cap = 0;
static long g_pdf_off[8192];
static int g_pdf_nobj = 0, g_pdf_page_obj[2048], g_pdf_npages = 0;
static int g_pdf_page_ph[2048], g_pdf_page_ext[2048];
/* 0.4: zakładki PDF (bookmark-label/level/state) */
typedef struct { char *title; int level, page, y100, open; } PdfBm;
static PdfBm g_bm[512];
static int g_bm_n = 0;
static void pdf_bm_reset(void) { for (int i = 0; i < g_bm_n; i++) free(g_bm[i].title); g_bm_n = 0; }

static int pdf_put(const void *p, size_t n) {
    if (g_pdf_len + n + 1 > g_pdf_cap) {
        size_t nc = g_pdf_cap ? g_pdf_cap * 2 : 65536;
        while (nc < g_pdf_len + n + 1) nc *= 2;
        unsigned char *nb = (unsigned char *)realloc(g_pdf, nc);
        if (!nb) return 0;
        g_pdf = nb; g_pdf_cap = nc;
    }
    memcpy(g_pdf + g_pdf_len, p, n); g_pdf_len += n;
    return 1;
}
static int pdf_printf(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return n > 0 && pdf_put(buf, (size_t)n);
}
static int pdf_obj(void) {                      /* zaczyna obiekt; numery 1 i 2 zarezerwowane (katalog, drzewo stron) */
    if (g_pdf_nobj >= 8000) return 0;
    g_pdf_nobj++;
    g_pdf_off[g_pdf_nobj] = (long)g_pdf_len;
    pdf_printf("%d 0 obj\n", g_pdf_nobj);
    return g_pdf_nobj;
}
int silver_pdf_begin(void) {
    pdf_bm_reset();
    free(g_pdf); g_pdf = NULL; g_pdf_len = g_pdf_cap = 0; g_pdf_nobj = 2; g_pdf_npages = 0;
    return pdf_put("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", 15);
}
/* strona z bieżącego celu renderowania; wymiary w setnych punktu: strona pw×ph (TrimBox), obszar treści cx,cy (od lewego górnego rogu) cw×ch.
   0.4: rot (0/90/180/270 → /Rotate), bleed (spad, setne pkt: BleedBox), marks (1 = znaczniki cięcia, 2 = krzyżyki; rysowane poza spadem). */
int silver_pdf_page_ex(int h, int tw, int tht, int pw, int ph, int cx, int cy, int cw, int ch, int rot, int bleed, int marks) {
    if (!VALID(h) || tw < 1 || tht < 1 || g_pdf_npages >= 2000) return 0;
    if (bleed < 0) bleed = 0;
    SilverWindow *sw = &g_windows[h];
    uint32_t *px = (uint32_t *)malloc((size_t)tw * tht * 4);
    if (!px) return 0;
    if (SDL_RenderReadPixels(sw->ren, NULL, SDL_PIXELFORMAT_ARGB8888, px, tw * 4) != 0) { free(px); return 0; }
    unsigned char *rgb = (unsigned char *)malloc((size_t)tw * tht * 3);
    if (!rgb) { free(px); return 0; }
    for (long i = 0; i < (long)tw * tht; i++) {
        uint32_t v = px[i]; unsigned a = v >> 24, r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
        rgb[i * 3] = (unsigned char)((r * a + 255 * (255 - a)) / 255);
        rgb[i * 3 + 1] = (unsigned char)((g * a + 255 * (255 - a)) / 255);
        rgb[i * 3 + 2] = (unsigned char)((b * a + 255 * (255 - a)) / 255);
    }
    free(px);
    uLongf zl = compressBound((uLong)tw * tht * 3);
    unsigned char *z = (unsigned char *)malloc(zl);
    if (!z || compress2(z, &zl, rgb, (uLong)tw * tht * 3, 6) != Z_OK) { free(rgb); free(z); return 0; }
    free(rgb);
    int ext = bleed + ((marks & 3) ? 1500 : 0);          /* margines arkusza na spad i znaczniki */
    int W = pw + 2 * ext, H = ph + 2 * ext;
    int im = pdf_obj();
    pdf_printf("<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length %lu >>\nstream\n", tw, tht, (unsigned long)zl);
    pdf_put(z, zl); pdf_printf("\nendstream\nendobj\n");
    free(z);
    char cs[2048];
    int n = snprintf(cs, sizeof cs, "q %.2f 0 0 %.2f %.2f %.2f cm /Im0 Do Q", cw / 100.0, ch / 100.0, (cx + ext) / 100.0, (H - (cy + ext) - ch) / 100.0);
    if (marks & 3) {
        double x0 = ext / 100.0, y0 = ext / 100.0, x1 = (ext + pw) / 100.0, y1 = (ext + ph) / 100.0;
        double off = (bleed + 300) / 100.0, len = 9.0;
        n += snprintf(cs + n, sizeof cs - n, " q 0 G 0.5 w");
        if (marks & 1) {   /* crop: po dwie kreski przy każdym narożniku, poza spadem */
            double xs[2] = { x0, x1 }, ys[2] = { y0, y1 };
            for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
                double dx = i ? 1.0 : -1.0, dy = j ? 1.0 : -1.0;
                n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S", xs[i] + dx * off, ys[j], xs[i] + dx * (off + len), ys[j]);
                n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S", xs[i], ys[j] + dy * off, xs[i], ys[j] + dy * (off + len));
            }
        }
        if (marks & 2) {   /* cross: krzyżyki na środkach krawędzi */
            double mx = (x0 + x1) / 2, my = (y0 + y1) / 2, c = off + len / 2;
            n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S %.2f %.2f m %.2f %.2f l S", mx - len / 2, y1 + c, mx + len / 2, y1 + c, mx, y1 + c - len / 2, mx, y1 + c + len / 2);
            n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S %.2f %.2f m %.2f %.2f l S", mx - len / 2, y0 - c, mx + len / 2, y0 - c, mx, y0 - c - len / 2, mx, y0 - c + len / 2);
            n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S %.2f %.2f m %.2f %.2f l S", x0 - c - len / 2, my, x0 - c + len / 2, my, x0 - c, my - len / 2, x0 - c, my + len / 2);
            n += snprintf(cs + n, sizeof cs - n, " %.2f %.2f m %.2f %.2f l S %.2f %.2f m %.2f %.2f l S", x1 + c - len / 2, my, x1 + c + len / 2, my, x1 + c, my - len / 2, x1 + c, my + len / 2);
        }
        n += snprintf(cs + n, sizeof cs - n, " Q");
    }
    int co = pdf_obj();
    pdf_printf("<< /Length %d >>\nstream\n%s\nendstream\nendobj\n", n, cs);
    int po = pdf_obj();
    rot = ((rot % 360) + 360) % 360; rot -= rot % 90;
    pdf_printf("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] /TrimBox [%.2f %.2f %.2f %.2f] /BleedBox [%.2f %.2f %.2f %.2f] /Rotate %d /Resources << /XObject << /Im0 %d 0 R >> >> /Contents %d 0 R >>\nendobj\n",
               W / 100.0, H / 100.0, ext / 100.0, ext / 100.0, (ext + pw) / 100.0, (ext + ph) / 100.0,
               (ext - bleed) / 100.0, (ext - bleed) / 100.0, (ext + pw + bleed) / 100.0, (ext + ph + bleed) / 100.0, rot, im, co);
    g_pdf_page_ph[g_pdf_npages] = H; g_pdf_page_ext[g_pdf_npages] = ext;
    g_pdf_page_obj[g_pdf_npages++] = po;
    return po > 0;
}
int silver_pdf_page(int h, int tw, int tht, int pw, int ph, int cx, int cy, int cw, int ch) {
    return silver_pdf_page_ex(h, tw, tht, pw, ph, cx, cy, cw, ch, 0, 0, 0);
}
/* zakładka: tytuł UTF-8, poziom (>=1), indeks strony, odległość od góry arkusza w setnych pkt, open (1/0) */
int silver_pdf_bookmark(const char *title, int level, int page, int y100, int open) {
    if (!title || level < 1 || page < 0 || g_bm_n >= 512) return 0;
    g_bm[g_bm_n].title = strdup(title); g_bm[g_bm_n].level = level; g_bm[g_bm_n].page = page;
    g_bm[g_bm_n].y100 = y100; g_bm[g_bm_n].open = open ? 1 : 0; g_bm_n++;
    return 1;
}
static void pdf_utf16_hex(const char *u) {
    pdf_printf("<FEFF");
    const unsigned char *p = (const unsigned char *)u;
    while (*p) {
        unsigned cp = 0; int n = 1;
        if (*p < 0x80) cp = *p;
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
        else { cp = *p & 0x07; n = 4; }
        for (int i = 1; i < n && p[i]; i++) cp = (cp << 6) | (p[i] & 0x3F);
        p += n;
        if (cp >= 0x10000) { cp -= 0x10000; pdf_printf("%04X%04X", 0xD800 + (cp >> 10), 0xDC00 + (cp & 0x3FF)); }
        else pdf_printf("%04X", cp);
    }
    pdf_printf(">");
}
static int bm_visible(int i, const int *parent, int n) {   /* liczba widocznych potomków */
    int c = 0;
    for (int k = i + 1; k < n; k++) {
        if (parent[k] == i) c += 1 + (g_bm[k].open ? bm_visible(k, parent, n) : 0);
    }
    return c;
}
int silver_pdf_end(const char *path) {
    if (!g_pdf || g_pdf_npages == 0 || !path) return 0;
    /* zakładki → /Outlines (obiekty bezpośrednio po stronach) */
    int bn = g_bm_n, root = 0;
    int parent[512], first[512], last[512], prev[512], next[512], top_first = -1, top_last = -1;
    if (bn > 0) {
        int stack[16], sl[16], sp = 0;
        for (int i = 0; i < bn; i++) { first[i] = last[i] = prev[i] = next[i] = -1; }
        for (int i = 0; i < bn; i++) {
            int lv = g_bm[i].level > 15 ? 15 : g_bm[i].level;
            while (sp > 0 && sl[sp - 1] >= lv) sp--;
            parent[i] = sp > 0 ? stack[sp - 1] : -1;
            int *lastp = parent[i] >= 0 ? &last[parent[i]] : &top_last;
            int *firstp = parent[i] >= 0 ? &first[parent[i]] : &top_first;
            if (*lastp >= 0) { next[*lastp] = i; prev[i] = *lastp; } else *firstp = i;
            *lastp = i;
            stack[sp] = i; sl[sp] = lv; sp++;
        }
        root = g_pdf_nobj + 1;
    }
    int ol_first_obj = root + 1;
    g_pdf_off[1] = (long)g_pdf_len;
    if (bn > 0) pdf_printf("1 0 obj\n<< /Type /Catalog /Pages 2 0 R /Outlines %d 0 R /PageMode /UseOutlines >>\nendobj\n", root);
    else pdf_printf("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    g_pdf_off[2] = (long)g_pdf_len;
    pdf_printf("2 0 obj\n<< /Type /Pages /Count %d /Kids [", g_pdf_npages);
    for (int i = 0; i < g_pdf_npages; i++) pdf_printf("%d 0 R ", g_pdf_page_obj[i]);
    pdf_printf("] >>\nendobj\n");
    if (bn > 0) {
        int top_count = 0;
        for (int i = top_first; i >= 0; i = next[i]) top_count += 1 + (g_bm[i].open ? bm_visible(i, parent, bn) : 0);
        pdf_obj();
        pdf_printf("<< /Type /Outlines /First %d 0 R /Last %d 0 R /Count %d >>\nendobj\n", ol_first_obj + top_first, ol_first_obj + top_last, top_count);
        for (int i = 0; i < bn; i++) {
            pdf_obj();
            int pg = g_bm[i].page < g_pdf_npages ? g_bm[i].page : g_pdf_npages - 1;
            double ytop = (g_pdf_page_ph[pg] - g_bm[i].y100 - g_pdf_page_ext[pg]) / 100.0;
            pdf_printf("<< /Title "); pdf_utf16_hex(g_bm[i].title);
            pdf_printf(" /Parent %d 0 R", parent[i] >= 0 ? ol_first_obj + parent[i] : root);
            if (prev[i] >= 0) pdf_printf(" /Prev %d 0 R", ol_first_obj + prev[i]);
            if (next[i] >= 0) pdf_printf(" /Next %d 0 R", ol_first_obj + next[i]);
            if (first[i] >= 0) {
                int vis = bm_visible(i, parent, bn);
                pdf_printf(" /First %d 0 R /Last %d 0 R /Count %d", ol_first_obj + first[i], ol_first_obj + last[i], g_bm[i].open ? vis : -vis);
            }
            pdf_printf(" /Dest [%d 0 R /XYZ 0 %.2f null] >>\nendobj\n", g_pdf_page_obj[pg], ytop < 0 ? 0 : ytop);
        }
    }
    int info = pdf_obj();
    pdf_printf("<< /Producer (Silver 0.5) >>\nendobj\n");
    long xref = (long)g_pdf_len;
    pdf_printf("xref\n0 %d\n0000000000 65535 f \n", g_pdf_nobj + 1);
    for (int i = 1; i <= g_pdf_nobj; i++) pdf_printf("%010ld 00000 n \n", g_pdf_off[i]);
    pdf_printf("trailer\n<< /Size %d /Root 1 0 R /Info %d 0 R >>\nstartxref\n%ld\n%%%%EOF\n", g_pdf_nobj + 1, info, xref);
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(g_pdf, 1, g_pdf_len, f) == g_pdf_len;
    if (f) fclose(f);
    free(g_pdf); g_pdf = NULL; g_pdf_len = g_pdf_cap = 0; g_pdf_nobj = 0; g_pdf_npages = 0;
    pdf_bm_reset();
    return ok;
}

int silver_save_png(int h, const char *path) {
    if (!VALID(h) || !path) return 0;
    SilverWindow *sw = &g_windows[h];
    int w = 0, hh = 0;
    SDL_GetRendererOutputSize(sw->ren, &w, &hh);
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, w, hh, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return 0;
    float osx, osy; SDL_RenderGetScale(sw->ren, &osx, &osy);
    SDL_Rect ovp; SDL_RenderGetViewport(sw->ren, &ovp);
    SDL_RenderSetScale(sw->ren, 1.0f, 1.0f);
    SDL_RenderSetViewport(sw->ren, NULL);
    int ok = SDL_RenderReadPixels(sw->ren, NULL, SDL_PIXELFORMAT_ARGB8888, surf->pixels, surf->pitch) == 0;
    SDL_RenderSetViewport(sw->ren, &ovp);
    SDL_RenderSetScale(sw->ren, osx, osy);
    if (ok) ok = IMG_SavePNG(surf, path) == 0;
    SDL_FreeSurface(surf);
    return ok;
}

/* ====================================================================
 *  Kursor, schowek, powiadomienia, motyw
 * ==================================================================== */
/* 0 strzałka, 1 rączka, 2 I-beam, 3 krzyżyk, 4 zegar, 5 przesuwanie,
 * 6 ↕, 7 ↔, 8 zakaz */
int silver_set_cursor(int h, int kind) {
    if (!VALID(h) || kind < 0 || kind > 8) return 0;
    static const SDL_SystemCursor map[9] = {
        SDL_SYSTEM_CURSOR_ARROW, SDL_SYSTEM_CURSOR_HAND, SDL_SYSTEM_CURSOR_IBEAM,
        SDL_SYSTEM_CURSOR_CROSSHAIR, SDL_SYSTEM_CURSOR_WAIT, SDL_SYSTEM_CURSOR_SIZEALL,
        SDL_SYSTEM_CURSOR_SIZENS, SDL_SYSTEM_CURSOR_SIZEWE, SDL_SYSTEM_CURSOR_NO };
    if (!g_cursors[kind]) g_cursors[kind] = SDL_CreateSystemCursor(map[kind]);
    if (!g_cursors[kind]) return 0;
    SDL_SetCursor(g_cursors[kind]);
    return 1;
}

const char *silver_clipboard_get(void) {
    if (!g_sdl_ready || !SDL_HasClipboardText()) return "";
    char *t = SDL_GetClipboardText();
    free(g_clip_buf);
    g_clip_buf = t ? strdup(t) : NULL;
    if (t) SDL_free(t);
    return g_clip_buf ? g_clip_buf : "";
}

int silver_clipboard_set(const char *text) {
    if (!g_sdl_ready) return 0;
    return SDL_SetClipboardText(text ? text : "") == 0;
}

/* cytat dla powłoki: 'a'\''b' */
static void shq(const char *in, char *out, size_t cap) {
    size_t o = 0;
    if (o < cap) out[o++] = '\'';
    for (; in && *in && o + 5 < cap; in++) {
        if (*in == '\'') { memcpy(out + o, "'\\''", 4); o += 4; }
        else out[o++] = *in;
    }
    if (o < cap) out[o++] = '\'';
    out[o < cap ? o : cap - 1] = '\0';
}

/* Powiadomienie systemowe — Linux: notify-send, macOS: osascript,
 * Windows: PowerShell (balloon). Zwraca true, gdy polecenie wystartowało. */
int silver_notify(const char *title, const char *body) {
    char t[1024], b[2048], cmd[4600];
#if defined(__APPLE__)
    char script[3200];
    snprintf(script, sizeof(script), "display notification %s with title %s", "\"\"", "\"\"");
    (void)script;
    shq(title ? title : "", t, sizeof(t));
    shq(body ? body : "", b, sizeof(b));
    snprintf(cmd, sizeof(cmd),
        "osascript -e 'on run argv' -e 'display notification (item 2 of argv) with title (item 1 of argv)' -e 'end run' %s %s >/dev/null 2>&1",
        t, b);
#elif defined(_WIN32)
    /* podwajanie apostrofów w PowerShellu */
    char tt[1024], bb[2048]; size_t i, o;
    for (i = 0, o = 0; title && title[i] && o + 2 < sizeof(tt); i++) { if (title[i] == '\'') tt[o++] = '\''; tt[o++] = title[i]; } tt[o] = 0;
    for (i = 0, o = 0; body && body[i] && o + 2 < sizeof(bb); i++) { if (body[i] == '\'') bb[o++] = '\''; bb[o++] = body[i]; } bb[o] = 0;
    snprintf(cmd, sizeof(cmd),
        "powershell -NoProfile -Command \"Add-Type -AssemblyName System.Windows.Forms; $n=New-Object System.Windows.Forms.NotifyIcon; $n.Icon=[System.Drawing.SystemIcons]::Information; $n.Visible=$true; $n.ShowBalloonTip(5000,'%s','%s',[System.Windows.Forms.ToolTipIcon]::Info)\"",
        tt, bb);
    (void)t; (void)b;
#else
    shq(title ? title : "", t, sizeof(t));
    shq(body ? body : "", b, sizeof(b));
    snprintf(cmd, sizeof(cmd), "notify-send -- %s %s >/dev/null 2>&1", t, b);
#endif
    return system(cmd) == 0;
}

static int str_has_ci(const char *hay, const char *needle) {
    size_t hn = strlen(hay), nn = strlen(needle);
    if (nn > hn) return 0;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && (hay[i + k] | 0x20) == (needle[k] | 0x20)) k++;
        if (k == nn) return 1;
    }
    return 0;
}

static int run_capture(const char *cmd, char *out, size_t cap) {
    out[0] = '\0';
#if defined(_WIN32)
    FILE *p = _popen(cmd, "r");
#else
    FILE *p = popen(cmd, "r");
#endif
    if (!p) return 0;
    size_t n = fread(out, 1, cap - 1, p);
    out[n] = '\0';
#if defined(_WIN32)
    _pclose(p);
#else
    pclose(p);
#endif
    return 1;
}

/* "dark" | "light". Wynik jest cache'owany 2 s (nie forkuje co klatkę). */
const char *silver_system_theme(void) {
    static char buf[16] = "light";
    static Uint32 last = 0;
    Uint32 now = g_sdl_ready ? SDL_GetTicks() : 0;
    if (last != 0 && now - last < 2000) return buf;
    last = now ? now : 1;
    int dark = 0;
    char out[512];
#if defined(__APPLE__)
    if (run_capture("defaults read -g AppleInterfaceStyle 2>/dev/null", out, sizeof(out)))
        dark = str_has_ci(out, "dark");
#elif defined(_WIN32)
    if (run_capture("reg query HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize /v AppsUseLightTheme 2>nul", out, sizeof(out)))
        dark = str_has_ci(out, "0x0");
#else
    const char *gtk = getenv("GTK_THEME");
    if (gtk && str_has_ci(gtk, "dark")) dark = 1;
    if (!dark && run_capture("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null", out, sizeof(out)) && out[0])
        dark = str_has_ci(out, "dark");
    if (!dark && run_capture("gsettings get org.gnome.desktop.interface gtk-theme 2>/dev/null", out, sizeof(out)) && out[0])
        dark = str_has_ci(out, "dark");
    if (!dark && run_capture("kreadconfig5 --group General --key ColorScheme 2>/dev/null", out, sizeof(out)) && out[0])
        dark = str_has_ci(out, "dark");
#endif
    strcpy(buf, dark ? "dark" : "light");
    return buf;
}


/* ---- 0.5.2: areny pamięci dla relayoutu --------------------------------------------------------------------------------------------------
 * Runtime H# nie zwalnia obiektów (brak GC), więc każdy relayout zostawiał ~20–60 MB śmieci (style, pudełka, napisy), a monitor systemu
 * (odświeżenie co 2 s) w minutę dobijał do ~1,8 GB. Relayout alokuje teraz w arenie runtime'u (hsh_arena_*), którą powłoka zwalnia hurtowo,
 * gdy nic w App na nią nie wskazuje (patrz arena_collect w app.h#). SILVER_ARENA_POISON=1 wypełnia zwalnianą arenę wzorcem 0xDD, żeby
 * błąd „użycie po zwolnieniu” wyszedł od razu w testach, a nie jako cichy śmieć. */
extern void *hsh_arena_new_kind(unsigned long cap, long kind);
extern void hsh_arena_free(void *a);
extern void hsh_arena_push_current(void *a);
extern void *hsh_arena_pop_current(void);
typedef struct SilverArena { unsigned char *base; unsigned long cap; unsigned long used; long kind; struct SilverArena *prev; } SilverArena;
static unsigned long g_arena_bytes = 0;
long silver_arena_begin(long cap) {
#ifdef __GLIBC__
    /* Bloki areny (8 MB) mają wracać do systemu przy zwolnieniu. Domyślny, dynamiczny próg mmap glibc rośnie po każdym zwolnieniu
     * dużego bloku, więc kolejne areny lądowały na stercie (brk) i fragmentowały ją — RSS rósł mimo zwalniania. Stały próg wyłącza tę adaptację. */
    static int tuned = 0;
    if (!tuned) { tuned = 1; mallopt(M_MMAP_THRESHOLD, 4 * 1024 * 1024); mallopt(M_TRIM_THRESHOLD, 16 * 1024 * 1024); }
#endif
    void *a = hsh_arena_new_kind((unsigned long)cap, 0);
    if (!a) return 0;
    hsh_arena_push_current(a);
    return (long)a;
}
void silver_arena_end(void) { (void)hsh_arena_pop_current(); }
long silver_arena_release(long h) {
    SilverArena *a = (SilverArena *)h;
    if (!a) return 0;
    long total = 0;
    int poison = getenv("SILVER_ARENA_POISON") != NULL;
    for (SilverArena *b = a; b; b = b->prev) { total += (long)b->used; if (poison && b->base) memset(b->base, 0xDD, b->cap); }
    hsh_arena_free(a);
    g_arena_bytes += (unsigned long)total;
    return total;
}
