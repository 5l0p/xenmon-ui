/*
 * xenmon - Plan 9 style Xen CPU monitor
 * Per-domain scrolling histogram using X11 + Xft
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp */
#include <unistd.h>
#include <math.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/select.h>
#include <sys/time.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>

/* ── Layout ───────────────────────────────────────────────────────────── */
#define WIN_W      100       /* fixed window width */
#define BAND_H     25        /* fixed per-domain band height (incl. separator) */
#define SEP_H      1
#define POLL_SEC     3
#define _STR(x)      #x
#define POLL_SEC_STR _STR(POLL_SEC)  /* string version for popen command */
#define MAX_DOMAINS 64
#define HISTORY_MAX 2000

/* ── Colors ───────────────────────────────────────────────────────────── */
#define COL_BG      0x1E1E1E
#define COL_GBKG    0x252526
#define COL_SEP     0x3F3F46
#define COL_LABEL   0xCCCCCC

/* Fallback palette when qvm-ls has no entry for a domain */
static const unsigned long PALETTE[] = {
    0x0078D4, 0x107C10, 0xC7A008, 0xDA3B01,
    0x9B4F96, 0x00B7C3, 0xE74856, 0x00CC6A
};
#define PALETTE_N ((int)(sizeof(PALETTE)/sizeof(PALETTE[0])))

/* ── Domain data ──────────────────────────────────────────────────────── */
typedef struct {
    char          name[64];
    float         history[HISTORY_MAX];
    int           head;
    int           count;
    unsigned long vm_color;   /* actual RGB from qvm-ls or fallback palette */
    int           alive;
} Domain;

static Domain domains[MAX_DOMAINS];
static int    n_domains    = 0;
static int    show_dom0    = 0;
static int    color_counter = 0;
static int    n_cpus       = 1;

/* ── X11 globals ──────────────────────────────────────────────────────── */
static Display  *dpy;
static int       screen;
static Window    win;
static Pixmap    pix;
static GC        gc;
static XftDraw  *xft_draw_pix;
static XftFont  *font;
static Atom      wm_delete;

static int win_w         = WIN_W;
static int win_h         = BAND_H;
static int band_h        = BAND_H; /* per-domain band height; recalc on user resize */
static int n_domains_last = -1;
static int user_resized  = 0;     /* once user resizes, stop auto-resizing window */
static int pix_valid     = 0;
static int last_queried_w = 0;
static int last_queried_h = 0;

/* ── Color helpers ────────────────────────────────────────────────────── */
typedef struct { unsigned long rgb; unsigned long pixel; } ColorCache;
static ColorCache color_cache[128];
static int        color_cache_n = 0;

static unsigned long alloc_color(unsigned long rgb)
{
    for (int i = 0; i < color_cache_n; i++)
        if (color_cache[i].rgb == rgb)
            return color_cache[i].pixel;

    XColor xc;
    xc.red   = ((rgb >> 16) & 0xFF) * 257;
    xc.green = ((rgb >>  8) & 0xFF) * 257;
    xc.blue  = ( rgb        & 0xFF) * 257;
    xc.flags = DoRed | DoGreen | DoBlue;
    XAllocColor(dpy, DefaultColormap(dpy, screen), &xc);

    if (color_cache_n < 128) {
        color_cache[color_cache_n].rgb   = rgb;
        color_cache[color_cache_n].pixel = xc.pixel;
        color_cache_n++;
    }
    return xc.pixel;
}

static XftColor xft_color(unsigned long rgb)
{
    XftColor c;
    XRenderColor rc;
    rc.red   = ((rgb >> 16) & 0xFF) * 257;
    rc.green = ((rgb >>  8) & 0xFF) * 257;
    rc.blue  = ( rgb        & 0xFF) * 257;
    rc.alpha = 0xFFFF;
    XftColorAllocValue(dpy, DefaultVisual(dpy, screen),
                       DefaultColormap(dpy, screen), &rc, &c);
    return c;
}

/*
 * Boost very dark colors so they are visible on COL_GBKG (#252526).
 * Perceived luminance threshold ~60 (out of 255).
 */
static unsigned long ensure_visible(unsigned long rgb)
{
    int r = (rgb >> 16) & 0xFF;
    int g = (rgb >>  8) & 0xFF;
    int b =  rgb        & 0xFF;
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    if (lum < 60) {
        float f = (lum > 0) ? (80.0f / lum) : 10.0f;
        r = (int)(r * f); if (r > 220) r = 220;
        g = (int)(g * f); if (g > 220) g = 220;
        b = (int)(b * f); if (b > 220) b = 220;
        /* push black (0,0,0) to a neutral mid-gray */
        if (r < 80 && g < 80 && b < 80) { r = 90; g = 90; b = 90; }
    }
    return ((unsigned long)r << 16) | ((unsigned long)g << 8) | (unsigned long)b;
}

/* ── Qubes label name → RGB ───────────────────────────────────────────── */
static unsigned long label_to_color(const char *label)
{
    /* Standard Qubes 8 labels */
    if (!strcasecmp(label, "red"))    return 0xCC0000;
    if (!strcasecmp(label, "orange")) return 0xF57900;
    if (!strcasecmp(label, "yellow")) return 0xEDD400;
    if (!strcasecmp(label, "green"))  return 0x73D216;
    if (!strcasecmp(label, "gray"))   return 0x888A85;
    if (!strcasecmp(label, "grey"))   return 0x888A85;
    if (!strcasecmp(label, "blue"))   return 0x3465A4;
    if (!strcasecmp(label, "purple")) return 0x75507B;
    if (!strcasecmp(label, "black"))  return 0xFFFFFF; /* boosted by ensure_visible */

    /* CSS named colors seen in this setup */
    if (!strcasecmp(label, "darkslategray"))      return 0x2F4F4F;
    if (!strcasecmp(label, "darkslategrey"))      return 0x2F4F4F;
    if (!strcasecmp(label, "mediumspringgreen"))  return 0x00FA9A;
    if (!strcasecmp(label, "aqua"))               return 0x00FFFF;
    if (!strcasecmp(label, "cyan"))               return 0x00FFFF;
    if (!strcasecmp(label, "pink"))               return 0xFF69B4;
    if (!strcasecmp(label, "hotpink"))            return 0xFF69B4;
    if (!strcasecmp(label, "burgundy"))           return 0x800020;
    if (!strcasecmp(label, "lime"))               return 0x00FF00;
    if (!strcasecmp(label, "limegreen"))          return 0x32CD32;
    if (!strcasecmp(label, "maroon"))             return 0x800000;
    if (!strcasecmp(label, "darkgreen"))          return 0x006400;
    if (!strcasecmp(label, "fuchia"))             return 0xFF00FF; /* user's spelling */
    if (!strcasecmp(label, "fuchsia"))            return 0xFF00FF;
    if (!strcasecmp(label, "magenta"))            return 0xFF00FF;
    if (!strcasecmp(label, "teal"))               return 0x008080;
    if (!strcasecmp(label, "navy"))               return 0x000080;
    if (!strcasecmp(label, "olive"))              return 0x808000;
    if (!strcasecmp(label, "silver"))             return 0xC0C0C0;
    if (!strcasecmp(label, "white"))              return 0xFFFFFF;
    if (!strcasecmp(label, "coral"))              return 0xFF7F50;
    if (!strcasecmp(label, "salmon"))             return 0xFA8072;
    if (!strcasecmp(label, "gold"))               return 0xFFD700;
    if (!strcasecmp(label, "violet"))             return 0xEE82EE;
    if (!strcasecmp(label, "indigo"))             return 0x4B0082;

    return 0; /* unknown — caller uses palette fallback */
}

/* ── Load colors from qvm-ls ──────────────────────────────────────────── */
static void load_qubes_colors(void)
{
    FILE *fp = popen("qvm-ls --raw-data -O name,label 2>/dev/null", "r");
    if (!fp) return;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\n\r")] = '\0';

        char *sep = strchr(line, '|');
        if (!sep) continue;
        *sep = '\0';
        char *vmname = line;
        const char *label  = sep + 1;

        if (strcmp(vmname, "NAME") == 0) continue; /* header */
        if (!*vmname || !*label)         continue;

        /* Truncate to match xentop's format specifier (%28s) */
        if (strlen(vmname) > 28)
            vmname[28] = '\0';

        unsigned long col = label_to_color(label);

        for (int i = 0; i < n_domains; i++) {
            if (strcmp(domains[i].name, vmname) == 0) {
                domains[i].vm_color = ensure_visible(col ? col :
                                        PALETTE[i % PALETTE_N]);
                break;
            }
        }
    }
    pclose(fp);
}

/* ── Domain management ────────────────────────────────────────────────── */
static Domain *find_or_create(const char *name)
{
    for (int i = 0; i < n_domains; i++)
        if (strcmp(domains[i].name, name) == 0)
            return &domains[i];

    if (n_domains >= MAX_DOMAINS)
        return NULL;

    Domain *d = &domains[n_domains++];
    memset(d, 0, sizeof(*d));
    snprintf(d->name, sizeof(d->name), "%s", name);
    /* palette fallback until qvm-ls runs */
    d->vm_color = ensure_visible(PALETTE[color_counter++ % PALETTE_N]);
    return d;
}

static void push_sample(Domain *d, float pct)
{
    d->history[d->head] = pct;
    d->head = (d->head + 1) % HISTORY_MAX;
    if (d->count < HISTORY_MAX)
        d->count++;
}

static void remove_dead(void)
{
    int j = 0;
    for (int i = 0; i < n_domains; i++)
        if (domains[i].alive)
            domains[j++] = domains[i];
    n_domains = j;
}

/* forward declarations for functions called from process_xentop_line */
static void maybe_resize(void);
static void redraw(void);

/* ── Streaming xentop ─────────────────────────────────────────────────── */
static FILE *xentop_pipe  = NULL;
static int   xentop_fd    = -1;
static char  stream_buf[4096];
static int   stream_len   = 0;
static int   batch_num    = 0;  /* 0=not started; 1=first(zeros) batch; 2+=real data */
static int   batch_active = 0;  /* currently collecting domain data */
static time_t last_qvm_ls_time = 0;  /* throttle qvm-ls lookups */
#define QVM_LS_INTERVAL 30  /* call qvm-ls every N seconds */

static void start_xentop_stream(void)
{
    if (xentop_pipe) { pclose(xentop_pipe); xentop_pipe = NULL; xentop_fd = -1; }
    stream_len   = 0;
    batch_num    = 0;
    batch_active = 0;

    xentop_pipe = popen("xentop -b -d 1 -i 0 2>/dev/null", "r");
    if (!xentop_pipe) return;

    xentop_fd = fileno(xentop_pipe);
    int flags = fcntl(xentop_fd, F_GETFL, 0);
    fcntl(xentop_fd, F_SETFL, flags | O_NONBLOCK);
}

static void process_xentop_line(char *line)
{
    if (strstr(line, "NAME")) {
        if (batch_active) {
            /* previous batch complete — update display */
            remove_dead();

            /* Throttle qvm-ls lookups to every QVM_LS_INTERVAL seconds */
            time_t now = time(NULL);
            if (now - last_qvm_ls_time >= QVM_LS_INTERVAL) {
                load_qubes_colors();
                last_qvm_ls_time = now;
            }

            maybe_resize();
            redraw();
        }
        batch_num++;
        /* skip first batch: xentop has no prior sample so all CPU% are 0 */
        batch_active = (batch_num >= 2);
        if (batch_active)
            for (int i = 0; i < n_domains; i++)
                domains[i].alive = 0;
        return;
    }

    if (!batch_active) return;

    char  name[64];
    float cpu_pct = 0.0f;
    if (sscanf(line, "%28s %*s %*f %f", name, &cpu_pct) < 2)
        return;

    if (!show_dom0 && strcmp(name, "Domain-0") == 0)
        return;

    size_t nl = strlen(name);
    if (nl > 3 && strcmp(name + nl - 3, "-dm") == 0)
        return;

    if (!isfinite(cpu_pct) || cpu_pct < 0.0f)
        cpu_pct = 0.0f;

    cpu_pct /= n_cpus;

    Domain *d = find_or_create(name);
    if (!d) return;
    d->alive = 1;
    push_sample(d, cpu_pct);
}

static void read_xentop_stream(void)
{
    char    buf[1024];
    ssize_t n;

    /* Read one chunk, process it, then return to allow UI responsiveness */
    n = read(xentop_fd, buf, sizeof(buf));
    if (n > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c == '\n') {
                stream_buf[stream_len] = '\0';
                if (stream_len > 0)
                    process_xentop_line(stream_buf);
                stream_len = 0;
            } else if (stream_len < (int)sizeof(stream_buf) - 1) {
                stream_buf[stream_len++] = c;
            }
        }
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        /* xentop exited — restart */
        start_xentop_stream();
    }
}

/* ── Motif / EWMH window hints ────────────────────────────────────────── */
typedef struct {
    unsigned long flags, functions, decorations;
    long          inputMode;
    unsigned long status;
} MWMHints;

static void set_wm_hints(void)
{
    /* No titlebar, no decorations, but allow resize and move */
    Atom mwm = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    MWMHints h = {0};
    h.flags       = 1UL | 2UL;  /* functions and decorations */
    h.functions   = (1L << 2) | (1L << 1) | (1L << 4) | (1L << 5);  /* move, resize, maximize, close */
    h.decorations = 0UL;  /* no decorations at all */
    XChangeProperty(dpy, win, mwm, mwm, 32, PropModeReplace,
                    (unsigned char *)&h, 5);

    /* Floating utility window */
    Atom net_type    = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE",         False);
    Atom net_utility = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_UTILITY", False);
    XChangeProperty(dpy, win, net_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&net_utility, 1);

    /* Always on top (set as property before map; also sent as event after map) */
    Atom net_state = XInternAtom(dpy, "_NET_WM_STATE",       False);
    Atom net_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    XChangeProperty(dpy, win, net_state, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&net_above, 1);
}

static void request_always_on_top(void)
{
    /* Tell the running WM to raise us above other windows */
    Atom net_state = XInternAtom(dpy, "_NET_WM_STATE",       False);
    Atom net_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    XEvent ev = {0};
    ev.type                 = ClientMessage;
    ev.xclient.window       = win;
    ev.xclient.message_type = net_state;
    ev.xclient.format       = 32;
    ev.xclient.data.l[0]    = 1;          /* _NET_WM_STATE_ADD */
    ev.xclient.data.l[1]    = (long)net_above;
    ev.xclient.data.l[2]    = 0;
    ev.xclient.data.l[3]    = 1;          /* source: normal application */
    XSendEvent(dpy, DefaultRootWindow(dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

/* ── Rendering ────────────────────────────────────────────────────────── */
static void ensure_pixmap(void)
{
    if (!pix_valid) {
        pix = XCreatePixmap(dpy, win, win_w, win_h,
                            DefaultDepth(dpy, screen));
        if (xft_draw_pix) XftDrawDestroy(xft_draw_pix);
        xft_draw_pix = XftDrawCreate(dpy, pix,
                                     DefaultVisual(dpy, screen),
                                     DefaultColormap(dpy, screen));
        pix_valid = 1;
    }
}

static void maybe_resize(void)
{
    int n = n_domains > 0 ? n_domains : 1;
    if (n == n_domains_last) return;
    n_domains_last = n;
    if (pix_valid) { XFreePixmap(dpy, pix); pix_valid = 0; }

    /* grow/shrink window to fit n domains at the current band_h */
    if (!user_resized) band_h = BAND_H;
    win_h = n * band_h;
    XResizeWindow(dpy, win, win_w, win_h);
}

static void redraw(void)
{
    ensure_pixmap();

    int graph_h = band_h - SEP_H;
    int gw      = win_w > 0 ? win_w : 1;

    /* background */
    XSetForeground(dpy, gc, alloc_color(COL_BG));
    XFillRectangle(dpy, pix, gc, 0, 0, win_w, win_h);

    for (int di = 0; di < n_domains; di++) {
        Domain *d        = &domains[di];
        int     band_top = di * band_h;

        /* graph background */
        XSetForeground(dpy, gc, alloc_color(COL_GBKG));
        XFillRectangle(dpy, pix, gc, 0, band_top, gw, graph_h);

        /* separator */
        XSetForeground(dpy, gc, alloc_color(COL_SEP));
        XFillRectangle(dpy, pix, gc, 0, band_top + graph_h, gw, SEP_H);

        /* histogram bars */
        XSetForeground(dpy, gc, alloc_color(d->vm_color));

        int samples = d->count < gw ? d->count : gw;
        int start   = (d->head - samples + HISTORY_MAX) % HISTORY_MAX;

        for (int xi = 0; xi < samples; xi++) {
            int   idx   = (start + xi) % HISTORY_MAX;
            float pct   = d->history[idx];
            if (pct < 0.0f) continue;
            if (pct > 100.0f) pct = 100.0f;

            /* always draw at least 1px so idle domains show the timeline */
            int bar_h = (int)(pct / 100.0f * graph_h + 0.5f);
            if (bar_h < 1) bar_h = 1;

            int sx = (gw - samples) + xi;
            int sy = band_top + graph_h - bar_h;
            XFillRectangle(dpy, pix, gc, sx, sy, 1, bar_h);
        }

        /* label overlaid on graph (shadow + text) */
        {
            int ty = band_top + font->ascent + 2;

            XftColor shadow = xft_color(0x000000);
            XftDrawString8(xft_draw_pix, &shadow, font, 5, ty + 1,
                           (FcChar8 *)d->name, strlen(d->name));
            XftColorFree(dpy, DefaultVisual(dpy, screen),
                         DefaultColormap(dpy, screen), &shadow);

            XftColor fc = xft_color(COL_LABEL);
            XftDrawString8(xft_draw_pix, &fc, font, 4, ty,
                           (FcChar8 *)d->name, strlen(d->name));
            XftColorFree(dpy, DefaultVisual(dpy, screen),
                         DefaultColormap(dpy, screen), &fc);
        }
    }

    XCopyArea(dpy, pix, win, gc, 0, 0, win_w, win_h, 0, 0);
    XFlush(dpy);
}

/* ── Window size polling ──────────────────────────────────────────────── */
static void check_window_size(void)
{
    XWindowAttributes attr;
    if (!XGetWindowAttributes(dpy, win, &attr)) {
        fprintf(stderr, "XGetWindowAttributes failed\n");
        return;
    }


    if (attr.width != last_queried_w || attr.height != last_queried_h) {
        win_w = attr.width;
        win_h = attr.height;
        last_queried_w = attr.width;
        last_queried_h = attr.height;

        int n = n_domains > 0 ? n_domains : 1;
        band_h = win_h / n;
        if (band_h < 1) band_h = 1;


        user_resized = 1;
        n_domains_last = n;
        if (pix_valid) { XFreePixmap(dpy, pix); pix_valid = 0; }
        redraw();
    }
}

/* ── Signal handling ──────────────────────────────────────────────────── */
static void sigint_handler(int sig)
{
    (void)sig;
    exit(0);
}

/* ── Event handling ───────────────────────────────────────────────────── */
static void handle_event(XEvent *ev)
{
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            redraw();
        break;
    case ConfigureNotify:
        if (ev->xconfigure.width != win_w || ev->xconfigure.height != win_h) {
            win_w = ev->xconfigure.width;
            win_h = ev->xconfigure.height;
            user_resized = 1;
            int n = n_domains > 0 ? n_domains : 1;
            band_h = win_h / n;
            if (band_h < 1) band_h = 1;
            n_domains_last = n;
            if (pix_valid) { XFreePixmap(dpy, pix); pix_valid = 0; }
            redraw();
        }
        break;
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (ks == XK_F5)
            redraw();
        else if (ks == XK_q || ks == XK_Escape)
            exit(0);
        break;
    }
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == wm_delete)
            exit(0);
        break;
    }
}

/* ── main ─────────────────────────────────────────────────────────────── */
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-0") == 0)
            show_dom0 = 1;
        else {
            fprintf(stderr, "usage: xenmon [-0]\n  -0  show Domain-0\n");
            return 1;
        }
    }

    signal(SIGINT, sigint_handler);

    n_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (n_cpus < 1) n_cpus = 1;

    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "xenmon: cannot open display\n"); return 1; }
    screen = DefaultScreen(dpy);

    /* start with a single-band window; streaming data will trigger a resize */
    win_w = WIN_W;
    win_h = BAND_H;
    last_queried_w = WIN_W;
    last_queried_h = BAND_H;
    n_domains_last = 1;

    XSetWindowAttributes attr;
    attr.background_pixel = alloc_color(COL_BG);
    attr.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask;

    win = XCreateWindow(dpy, DefaultRootWindow(dpy),
                        0, 0, win_w, win_h, 0,
                        DefaultDepth(dpy, screen), InputOutput,
                        DefaultVisual(dpy, screen),
                        CWBackPixel | CWEventMask, &attr);

    XStoreName(dpy, win, "xenmon");
    wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wm_delete, 1);
    set_wm_hints();

    /* Allow window to be resized */
    XSizeHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = PMinSize;
    hints.min_width = 100;
    hints.min_height = 50;
    XSetWMNormalHints(dpy, win, &hints);

    gc = XCreateGC(dpy, win, 0, NULL);

    font = XftFontOpenName(dpy, screen, "monospace:size=9");
    if (!font) font = XftFontOpenName(dpy, screen, "fixed:size=9");
    if (!font) { fprintf(stderr, "xenmon: cannot open font\n"); return 1; }

    xft_draw_pix = NULL;
    XMapWindow(dpy, win);
    XFlush(dpy);
    request_always_on_top();
    XSetInputFocus(dpy, win, RevertToNone, CurrentTime);

    int xfd = ConnectionNumber(dpy);
    start_xentop_stream();

    while (1) {
        check_window_size();

        while (XPending(dpy)) {
            XEvent ev; XNextEvent(dpy, &ev); handle_event(&ev);
        }

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(xfd, &fds);
        int maxfd = xfd;
        if (xentop_fd >= 0) {
            FD_SET(xentop_fd, &fds);
            if (xentop_fd > maxfd) maxfd = xentop_fd;
        }

        struct timeval tv = { 5, 0 };  /* watchdog timeout */
        int r = select(maxfd + 1, &fds, NULL, NULL, &tv);

        if (r > 0) {
            if (xentop_fd >= 0 && FD_ISSET(xentop_fd, &fds))
                read_xentop_stream();
            check_window_size();  /* check again after xentop processing */
            while (XPending(dpy)) {
                XEvent ev; XNextEvent(dpy, &ev); handle_event(&ev);
            }
        } else {
            check_window_size();  /* check on timeout too */
        }
    }

    return 0;
}
