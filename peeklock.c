/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * peeklock - an xtrlock-style input locker for Wayland (and anything else on Linux).
 *
 * Blocks every keyboard and pointer at the kernel level (evdev EVIOCGRAB), so the
 * compositor and all apps receive no input, while the screen keeps updating.
 * A small dialog shows one dot per typed character. The password is checked
 * against your normal login password using PAM.
 *
 * Needs read access to /dev/input/event* (the packages' udev rule, or the "input" group).
 *
 * Build: make     Usage: peeklock [-l layout] [-v variant] [-o xkb-options]
 *                                 [-t seconds] [-s pam-service] [-a center|top|bottom]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gdk/gdkwayland.h>
#include <math.h>
#include <glib-unix.h>
#include <gtk-layer-shell.h>
#include <gtk/gtk.h>
#include <linux/input.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

/* generated from the files in protocol/ by the Makefile */
#include "blur-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"

#define MAXDEV 64
#define MAXPW 512

#define LONG_BITS (8 * sizeof(long))
#define NLONGS(x) (((x) + LONG_BITS - 1) / LONG_BITS)
static int test_bit(int bit, const unsigned long *arr)
{
    return (arr[bit / LONG_BITS] >> (bit % LONG_BITS)) & 1;
}

typedef struct {
    char path[300];
    int fd;          /* -1 = free slot */
    guint watch;
    gboolean keyboard;
    gboolean grabbed;
} Dev;

static Dev devs[MAXDEV];
static gboolean grabbing;   /* devices are being grabbed */
static gboolean checking;   /* PAM check in progress */
static gboolean unlocking;  /* password accepted, waiting for keys to be released */

static char pw[MAXPW];
static size_t pwlen;
/* Debug mode only: the typed keys as digits by physical position (number row or numpad),
   'x' for any other key, so test codes work whatever the keyboard layout. */
static char digits[MAXPW];
static size_t digitslen;

static struct xkb_context *xctx;
static struct xkb_keymap *xmap;
static struct xkb_state *xstate;

static GtkWidget *dots_label, *status_label, *caps_label;
static const char *pam_service = "peeklock";
static const char *user;
static int timeout_left = 0;   /* seconds, 0 = no auto-unlock */
static int auto_len = 0;       /* -L: submit automatically after this many characters */
static int unlock_wait_ticks;
static int orig_caps_led = -1, orig_num_led = -1;   /* LED state when we started */

/* ---------- PAM ---------- */

static int pam_conv_fn(int n, const struct pam_message **msg,
                       struct pam_response **resp, void *data)
{
    struct pam_response *r = calloc(n, sizeof *r);
    if (!r)
        return PAM_BUF_ERR;
    for (int i = 0; i < n; i++) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF ||
            msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            r[i].resp = strdup((const char *)data);
            if (!r[i].resp) {
                for (int j = 0; j < i; j++) free(r[j].resp);
                free(r);
                return PAM_BUF_ERR;
            }
        }
    }
    *resp = r;
    return PAM_SUCCESS;
}

static gboolean debug_mode;
static char pam_msg[160];

static gboolean password_ok(const char *pass)
{
    pam_handle_t *h = NULL;
    struct pam_conv conv = { pam_conv_fn, (void *)pass };
    int rc = pam_start(pam_service, user, &conv, &h);
    if (rc != PAM_SUCCESS) {
        snprintf(pam_msg, sizeof pam_msg, "PAM start failed: %s", pam_strerror(h, rc));
        fprintf(stderr, "peeklock: %s\n", pam_msg);
        return FALSE;
    }
    rc = pam_authenticate(h, 0);
    snprintf(pam_msg, sizeof pam_msg, "%s", pam_strerror(h, rc));
    if (rc != PAM_SUCCESS)
        fprintf(stderr, "peeklock: PAM service '%s', user '%s': %s (code %d)\n",
                pam_service, user, pam_msg, rc);
    pam_end(h, rc);
    return rc == PAM_SUCCESS;
}

/* ---------- block sleep and screen locking while we run ---------- */

static gboolean inhibit_enabled = TRUE;   /* -i turns this off */
static GDBusConnection *session_bus;
static guint32 ss_cookie, pm_cookie, gsm_cookie;
static gboolean ss_held, pm_held, gsm_held;
#define REASON "Input is locked; the screen should stay visible"

static gboolean dbus_inhibit(const char *name, const char *path, const char *iface,
                             GVariant *args, guint32 *cookie)
{
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(session_bus, name, path, iface, "Inhibit",
        args, G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, &err);
    if (!r) {
        if (debug_mode)
            fprintf(stderr, "peeklock: %s.Inhibit failed: %s\n", iface, err->message);
        g_clear_error(&err);
        return FALSE;
    }
    g_variant_get(r, "(u)", cookie);
    g_variant_unref(r);
    return TRUE;
}

static void dbus_uninhibit(const char *name, const char *path, const char *iface,
                           const char *method, guint32 cookie)
{
    GVariant *r = g_dbus_connection_call_sync(session_bus, name, path, iface, method,
        g_variant_new("(u)", cookie), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (r)
        g_variant_unref(r);
}

/* KDE Plasma (and other desktops implementing these freedesktop interfaces):
   ScreenSaver blocks dimming, screen-off and the lock screen; PowerManagement blocks sleep.
   GNOME has neither; its session manager blocks both instead (flags 4 = suspend, 8 = idle).
   All are dropped automatically if peeklock exits or crashes. */
static void inhibit_start(void)
{
    if (!inhibit_enabled)
        return;
    session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!session_bus)
        return;
    ss_held = dbus_inhibit("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                           "org.freedesktop.ScreenSaver",
                           g_variant_new("(ss)", "peeklock", REASON), &ss_cookie);
    pm_held = dbus_inhibit("org.freedesktop.PowerManagement",
                           "/org/freedesktop/PowerManagement/Inhibit",
                           "org.freedesktop.PowerManagement.Inhibit",
                           g_variant_new("(ss)", "peeklock", REASON), &pm_cookie);
    gsm_held = dbus_inhibit("org.gnome.SessionManager", "/org/gnome/SessionManager",
                            "org.gnome.SessionManager",
                            g_variant_new("(susu)", "peeklock", 0, REASON, 4 | 8), &gsm_cookie);
    if (debug_mode)
        fprintf(stderr, "peeklock: blocking screen lock: %s, blocking sleep: %s\n",
                ss_held || gsm_held ? "yes" : "no", pm_held || gsm_held ? "yes" : "no");
}

static void inhibit_stop(void)
{
    if (!session_bus)
        return;
    if (ss_held)
        dbus_uninhibit("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                       "org.freedesktop.ScreenSaver", "UnInhibit", ss_cookie);
    if (pm_held)
        dbus_uninhibit("org.freedesktop.PowerManagement",
                       "/org/freedesktop/PowerManagement/Inhibit",
                       "org.freedesktop.PowerManagement.Inhibit", "UnInhibit", pm_cookie);
    if (gsm_held)
        dbus_uninhibit("org.gnome.SessionManager", "/org/gnome/SessionManager",
                       "org.gnome.SessionManager", "Uninhibit", gsm_cookie);
    ss_held = pm_held = gsm_held = FALSE;
    g_clear_object(&session_bus);
}

/* A call to a GNOME Shell/Mutter service. Elsewhere nobody owns the name and it fails at once. */
static void gnome_call(const char *name, const char *path, const char *iface,
                       const char *method, GVariant *args)
{
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus)
        return;
    GVariant *r = g_dbus_connection_call_sync(bus, name, path, iface, method, args,
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, &err);
    if (r)
        g_variant_unref(r);
    else if (debug_mode)
        fprintf(stderr, "peeklock: %s.%s failed: %s\n", iface, method, err->message);
    g_clear_error(&err);
    g_object_unref(bus);
}

/* ---------- devices ---------- */

/* The compositor saw no input while we held it, so it counts the whole lock as idle time and
   would blank the screen (or the idle lock from peeklock --setup would fire again) right after unlock.
   A Shift tap written to an ungrabbed keyboard reaches it like a real one and resets that. */
static void poke_compositor(void)
{
    struct input_event ev[4] = {
        { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 1 }, { .type = EV_SYN, .code = SYN_REPORT },
        { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 0 }, { .type = EV_SYN, .code = SYN_REPORT },
    };
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0 && devs[i].keyboard && write(devs[i].fd, ev, sizeof ev) == sizeof ev)
            return;
}

/* Is this a keyboard or a pointer we want to block? Switches, power buttons etc. are left alone. */
static gboolean classify(int fd, gboolean *is_kbd)
{
    unsigned long ev[NLONGS(EV_MAX + 1)] = { 0 };
    unsigned long keys[NLONGS(KEY_MAX + 1)] = { 0 };
    if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) < 0)
        return FALSE;
    if (test_bit(EV_KEY, ev))
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);

    *is_kbd = test_bit(EV_KEY, ev) && test_bit(KEY_A, keys) &&
              test_bit(KEY_Z, keys) && test_bit(KEY_ENTER, keys);
    gboolean pointer = test_bit(EV_REL, ev) || test_bit(BTN_LEFT, keys) ||
                       (test_bit(EV_ABS, ev) && test_bit(BTN_TOUCH, keys));
    return *is_kbd || pointer;
}

static gboolean any_key_down(void)
{
    for (int i = 0; i < MAXDEV; i++) {
        if (devs[i].fd < 0 || !devs[i].keyboard)
            continue;
        unsigned long st[NLONGS(KEY_MAX + 1)] = { 0 };
        if (ioctl(devs[i].fd, EVIOCGKEY(sizeof st), st) < 0)
            continue;
        for (size_t j = 0; j < NLONGS(KEY_MAX + 1); j++)
            if (st[j])
                return TRUE;
    }
    return FALSE;
}

static void grab_dev(Dev *d)
{
    if (d->grabbed)
        return;
    if (ioctl(d->fd, EVIOCGRAB, 1) == 0)
        d->grabbed = TRUE;
    else
        fprintf(stderr, "peeklock: could not grab %s: %s\n", d->path, strerror(errno));
}

static void ungrab_all(void)
{
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0 && devs[i].grabbed) {
            ioctl(devs[i].fd, EVIOCGRAB, 0);
            devs[i].grabbed = FALSE;
        }
    grabbing = FALSE;
}

static void close_dev(Dev *d)
{
    if (d->watch)
        g_source_remove(d->watch);
    close(d->fd);
    d->fd = -1;
    d->watch = 0;
    d->grabbed = FALSE;
}

static void update_ui(void);
static void submit(void);

static char key_digit(int code)
{
    static const int row[] = { KEY_0, KEY_1, KEY_2, KEY_3, KEY_4,
                               KEY_5, KEY_6, KEY_7, KEY_8, KEY_9 };
    static const int pad[] = { KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4,
                               KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9 };
    for (int i = 0; i < 10; i++)
        if (code == row[i] || code == pad[i])
            return '0' + i;
    return 'x';
}

static void write_led(int fd, int led, int on)
{
    struct input_event ev[2];
    memset(ev, 0, sizeof ev);
    ev[0].type = EV_LED; ev[0].code = led; ev[0].value = on;
    ev[1].type = EV_SYN; ev[1].code = SYN_REPORT;
    if (write(fd, ev, sizeof ev) < 0) { /* read-only device: ignore */ }
}

/* Keep the Caps Lock warning and the keyboard LEDs in step with our keyboard state. */
static void update_caps(void)
{
    static int last_caps = -1, last_num = -1;
    int caps = xkb_state_mod_name_is_active(xstate, XKB_MOD_NAME_CAPS,
                                            XKB_STATE_MODS_LOCKED) > 0;
    int num = xkb_state_mod_name_is_active(xstate, XKB_MOD_NAME_NUM,
                                           XKB_STATE_MODS_LOCKED) > 0;
    if (caps_label)
        gtk_widget_set_visible(caps_label, caps);
    if (caps == last_caps && num == last_num)
        return;
    last_caps = caps;
    last_num = num;
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0 && devs[i].keyboard) {
            write_led(devs[i].fd, LED_CAPSL, caps);
            write_led(devs[i].fd, LED_NUML, num);
        }
}

static void handle_key(int code, int value)
{
    if (value == 2)          /* autorepeat */
        return;
    xkb_keycode_t kc = code + 8;
    if (value == 1 && !checking && !unlocking) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(xstate, kc);
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            submit();
        } else if (sym == XKB_KEY_BackSpace) {
            if (digitslen > 0)
                digitslen--;
            while (pwlen > 0) {
                pwlen--;
                if (((unsigned char)pw[pwlen] & 0xC0) != 0x80)
                    break;   /* removed a whole UTF-8 character */
            }
        } else if (sym == XKB_KEY_Escape) {
            explicit_bzero(pw, sizeof pw);
            pwlen = 0;
            digitslen = 0;
        } else {
            char buf[16];
            int n = xkb_state_key_get_utf8(xstate, kc, buf, sizeof buf);
            if (n > 0 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f &&
                pwlen + n < MAXPW - 1) {
                memcpy(pw + pwlen, buf, n);
                pwlen += n;
                if (digitslen < MAXPW - 1)
                    digits[digitslen++] = key_digit(code);
            }
            explicit_bzero(buf, sizeof buf);
            if (auto_len > 0 && (int)digitslen == auto_len) {   /* one entry per character */
                update_ui();
                submit();
            }
        }
        update_ui();
    }
    xkb_state_update_key(xstate, kc, value ? XKB_KEY_DOWN : XKB_KEY_UP);
    update_caps();
}

static gboolean on_dev(gint fd, GIOCondition cond, gpointer data)
{
    Dev *d = data;
    struct input_event ev[64];
    for (;;) {
        ssize_t n = read(fd, ev, sizeof ev);
        if (n < 0 && errno == EAGAIN)
            break;
        if (n <= 0) {              /* unplugged */
            d->watch = 0;          /* returning REMOVE drops the source */
            close(d->fd);
            d->fd = -1;
            d->grabbed = FALSE;
            return G_SOURCE_REMOVE;
        }
        if (!d->keyboard)
            continue;              /* pointer: just swallow */
        for (size_t i = 0; i < n / sizeof *ev; i++)
            if (ev[i].type == EV_KEY && ev[i].code < 256)
                handle_key(ev[i].code, ev[i].value);
    }
    (void)cond;
    return G_SOURCE_CONTINUE;
}

static int count_keyboards(void)
{
    int k = 0;
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0 && devs[i].keyboard)
            k++;
    return k;
}

/* Open any input devices we don't have yet (also catches hot-plugged ones). */
static void scan_devices(void)
{
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (strncmp(e->d_name, "event", 5) != 0)
            continue;
        char path[300];
        snprintf(path, sizeof path, "/dev/input/%s", e->d_name);

        gboolean known = FALSE;
        int slot = -1;
        for (int i = 0; i < MAXDEV; i++) {
            if (devs[i].fd >= 0 && strcmp(devs[i].path, path) == 0)
                known = TRUE;
            else if (devs[i].fd < 0 && slot < 0)
                slot = i;
        }
        if (known || slot < 0)
            continue;

        /* Read-write so we can set the keyboard LEDs; fall back to read-only. */
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        gboolean kbd;
        if (!classify(fd, &kbd)) {
            close(fd);
            continue;
        }
        Dev *d = &devs[slot];
        snprintf(d->path, sizeof d->path, "%s", path);
        d->fd = fd;
        d->keyboard = kbd;
        d->grabbed = FALSE;
        if (grabbing)
            grab_dev(d);
        d->watch = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_dev, d);
    }
    closedir(dir);
}

/* ---------- UI ---------- */

#define CARD_MARGIN 48   /* transparent room around the card for its shadow */
#define CARD_RADIUS 22
#define SHAKE_ROOM 16    /* side margin of the password field, room for the shake */

static GtkWidget *card, *pill, *lock_icon;
static double open_t;              /* padlock opening: 0 closed .. 1 open */
static gint64 shake_start, fade_start, open_start;
#define OPEN_US 420000             /* padlock opening animation, in microseconds */
static gboolean fading_out;

static void set_status_class(const char *s, const char *cls)
{
    GtkStyleContext *sc = gtk_widget_get_style_context(status_label);
    gtk_style_context_remove_class(sc, "error");
    gtk_style_context_remove_class(sc, "ok");
    if (cls)
        gtk_style_context_add_class(sc, cls);
    gtk_label_set_text(GTK_LABEL(status_label), s);
}

static void set_status(const char *s)
{
    set_status_class(s, NULL);
}

static void update_ui(void)
{
    size_t chars = 0;
    for (size_t i = 0; i < pwlen; i++)
        if (((unsigned char)pw[i] & 0xC0) != 0x80)
            chars++;
    GtkStyleContext *sc = gtk_widget_get_style_context(dots_label);
    if (chars == 0) {
        gtk_style_context_add_class(sc, "placeholder");
        gtk_label_set_text(GTK_LABEL(dots_label), "Enter Password");
        return;
    }
    gtk_style_context_remove_class(sc, "placeholder");
    GString *s = g_string_new(NULL);
    if (debug_mode)
        g_string_append_len(s, pw, pwlen);   /* -d: show the actual characters */
    else
        for (size_t i = 0; i < chars && i < 24; i++)
            g_string_append(s, "•");
    gtk_label_set_text(GTK_LABEL(dots_label), s->str);
    g_string_free(s, TRUE);
}

/* Padlock in a glassy circle, drawn with cairo so it looks the same with any icon theme. */
static gboolean draw_lock(GtkWidget *w, cairo_t *cr, gpointer unused)
{
    (void)unused;
    double W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    double cx = W / 2, cy = H / 2, r = MIN(W, H) / 2 - 1;

    cairo_pattern_t *g = cairo_pattern_create_linear(0, cy - r, 0, cy + r);
    cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, 0.30);
    cairo_pattern_add_color_stop_rgba(g, 1, 1, 1, 1, 0.08);
    cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
    cairo_set_source(cr, g);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(g);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    /* shackle: pops up (first 35%), then swings half a turn around its long left leg */
    double bw = r * 0.80, bh = r * 0.62;               /* body size */
    double by = cy - bh * 0.18;
    double sr = bw * 0.30;                             /* shackle radius */
    double up = MIN(open_t / 0.35, 1), sw = MAX((open_t - 0.35) / 0.65, 0);
    up = 1 - (1 - up) * (1 - up);                      /* ease out */
    sw = sw < 0.5 ? 4 * sw * sw * sw : 1 - pow(-2 * sw + 2, 3) / 2;   /* ease in-out */
    double lift = up * r * 0.16;
    cx += sw * r * 0.19;                               /* open, the shackle hangs left: keep the whole lock centred */
    double bx = cx - bw / 2;
    double turn = cos(sw * G_PI);                      /* x scale of the swing, seen from the front */
    if (fabs(turn) < 0.02)
        turn = turn < 0 ? -0.02 : 0.02;                /* a zero scale would break the cairo matrix */
    cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
    cairo_set_line_width(cr, r * 0.11);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_save(cr);
    cairo_translate(cr, cx - sr, 0);
    cairo_scale(cr, turn, 1);
    cairo_move_to(cr, 0, by + 1);                      /* long leg, stays in the body */
    cairo_line_to(cr, 0, by - sr * 0.55 - lift);
    cairo_arc(cr, sr, by - sr * 0.55 - lift, sr, G_PI, 2 * G_PI);
    cairo_line_to(cr, 2 * sr, by + 1 - lift);          /* short leg, comes out of the body */
    cairo_restore(cr);                                 /* stroke unscaled, so the line keeps its width */
    cairo_stroke(cr);

    /* body */
    double rr = bw * 0.14;
    cairo_new_sub_path(cr);
    cairo_arc(cr, bx + bw - rr, by + rr, rr, -G_PI / 2, 0);
    cairo_arc(cr, bx + bw - rr, by + bh - rr, rr, 0, G_PI / 2);
    cairo_arc(cr, bx + rr, by + bh - rr, rr, G_PI / 2, G_PI);
    cairo_arc(cr, bx + rr, by + rr, rr, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_fill(cr);

    /* keyhole */
    cairo_set_source_rgba(cr, 0.16, 0.16, 0.19, 0.85);
    cairo_arc(cr, cx, by + bh * 0.44, bw * 0.08, 0, 2 * G_PI);
    cairo_fill(cr);
    cairo_rectangle(cr, cx - bw * 0.035, by + bh * 0.44, bw * 0.07, bh * 0.28);
    cairo_fill(cr);
    return FALSE;
}

/* Wrong password: shake the field side to side, like macOS. */
static gboolean shake_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused)
{
    (void)unused;
    double t = (gdk_frame_clock_get_frame_time(clock) - shake_start) / 450000.0;
    int off = 0;
    if (t < 1)
        off = (int)(SHAKE_ROOM * 0.9 * sin(t * 6 * G_PI) * (1 - t));
    gtk_widget_set_margin_start(w, SHAKE_ROOM + off);
    gtk_widget_set_margin_end(w, SHAKE_ROOM - off);
    return t < 1 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void shake(void)
{
    GdkFrameClock *clock = gtk_widget_get_frame_clock(pill);
    if (!clock)
        return;
    shake_start = gdk_frame_clock_get_frame_time(clock);
    gtk_widget_add_tick_callback(pill, shake_tick, NULL, NULL);
}

/* Fade the card in when shown, and out after unlocking. */
static gboolean fade_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused)
{
    (void)unused;
    double t = (gdk_frame_clock_get_frame_time(clock) - fade_start) / 180000.0;
    if (t < 0)
        t = 0;                 /* fade-out waits for the padlock to open */
    if (t > 1)
        t = 1;
    gtk_widget_set_opacity(w, fading_out ? 1 - t : t);
    if (t < 1)
        return G_SOURCE_CONTINUE;
    if (fading_out)
        gtk_main_quit();
    return G_SOURCE_REMOVE;
}

static void start_fade(gboolean out)
{
    GdkFrameClock *clock = gtk_widget_get_frame_clock(card);
    fading_out = out;
    if (!clock) {
        gtk_widget_set_opacity(card, 1);
        if (out)
            gtk_main_quit();
        return;
    }
    fade_start = gdk_frame_clock_get_frame_time(clock);
    if (out && open_start)
        fade_start = MAX(fade_start, open_start + OPEN_US);
    gtk_widget_add_tick_callback(card, fade_tick, NULL, NULL);
}

static gboolean open_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused)
{
    (void)unused;
    open_t = MIN((gdk_frame_clock_get_frame_time(clock) - open_start) / (double)OPEN_US, 1);
    gtk_widget_queue_draw(w);
    return open_t < 1 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void start_open(void)
{
    GdkFrameClock *clock = gtk_widget_get_frame_clock(lock_icon);
    if (!clock) {
        open_t = 1;
        gtk_widget_queue_draw(lock_icon);
        return;
    }
    open_start = gdk_frame_clock_get_frame_time(clock);
    gtk_widget_add_tick_callback(lock_icon, open_tick, NULL, NULL);
}

static gboolean finish_unlock(gpointer unused)
{
    (void)unused;
    /* Wait (max ~1.5s) until every key is up, so the compositor doesn't see a stuck key. */
    if (any_key_down() && unlock_wait_ticks++ < 75)
        return G_SOURCE_CONTINUE;
    /* Put the LEDs back to what the compositor last set, so they match its state again. */
    if (orig_caps_led >= 0)
        for (int i = 0; i < MAXDEV; i++)
            if (devs[i].fd >= 0 && devs[i].keyboard) {
                write_led(devs[i].fd, LED_CAPSL, orig_caps_led);
                write_led(devs[i].fd, LED_NUML, orig_num_led);
            }
    ungrab_all();          /* input comes back right away; the card fades out after */
    start_fade(TRUE);
    return G_SOURCE_REMOVE;
}

static void start_unlock(void)
{
    if (unlocking)
        return;
    unlocking = TRUE;
    start_open();
    set_status_class("Unlocked", "ok");
    g_timeout_add(20, finish_unlock, NULL);
}

static int error_hold;   /* seconds the "Incorrect password" message stays before the countdown */

static void submit(void)
{
    if (pwlen == 0)
        return;
    pw[pwlen] = '\0';
    checking = TRUE;
    set_status("Checking…");
    while (gtk_events_pending())
        gtk_main_iteration();

    digits[digitslen] = '\0';
    gboolean test_code = debug_mode &&
        (strcmp(digits, "0000") == 0 || strcmp(digits, "1234") == 0);
    gboolean ok = test_code || password_ok(pw);
    explicit_bzero(pw, sizeof pw);
    pwlen = 0;
    explicit_bzero(digits, sizeof digits);
    digitslen = 0;
    update_ui();
    checking = FALSE;

    if (!ok)
        error_hold = 4;
    if (ok) {
        start_unlock();
    } else if (debug_mode) {
        char msg[200];
        snprintf(msg, sizeof msg, "Failed: %s", pam_msg);
        set_status_class(msg, "error");
        shake();
    } else {
        set_status_class("Incorrect password", "error");
        shake();
    }
}

static gboolean force_numlock = TRUE;   /* -n turns this off */

/* Start with the keyboard's Caps Lock state, and Num Lock on (or as the LED shows, with -n). */
static void sync_lock_keys(void)
{
    for (int i = 0; i < MAXDEV; i++) {
        if (devs[i].fd < 0 || !devs[i].keyboard)
            continue;
        unsigned long leds[NLONGS(LED_MAX + 1)] = { 0 };
        if (ioctl(devs[i].fd, EVIOCGLED(sizeof leds), leds) < 0)
            continue;
        orig_caps_led = test_bit(LED_CAPSL, leds);
        orig_num_led = test_bit(LED_NUML, leds);
        xkb_mod_mask_t locked = 0;
        xkb_mod_index_t caps = xkb_keymap_mod_get_index(xmap, XKB_MOD_NAME_CAPS);
        xkb_mod_index_t num = xkb_keymap_mod_get_index(xmap, XKB_MOD_NAME_NUM);
        if (test_bit(LED_CAPSL, leds) && caps != XKB_MOD_INVALID)
            locked |= 1u << caps;
        if ((force_numlock || test_bit(LED_NUML, leds)) && num != XKB_MOD_INVALID)
            locked |= 1u << num;
        xkb_state_update_mask(xstate, 0, 0, locked, 0, 0, 0);
        if (debug_mode)
            fprintf(stderr, "peeklock: Caps Lock %s, Num Lock %s\n",
                    test_bit(LED_CAPSL, leds) ? "on" : "off",
                    test_bit(LED_NUML, leds) ? "on" : "off");
        return;
    }
}

static gboolean every_second(gpointer unused)
{
    (void)unused;
    if (unlocking)
        return G_SOURCE_REMOVE;
    scan_devices();
    if (timeout_left > 0) {
        if (--timeout_left == 0) {
            start_unlock();
            return G_SOURCE_REMOVE;
        }
        if (error_hold > 0) {
            error_hold--;
        } else if (!checking) {
            char msg[64];
            snprintf(msg, sizeof msg, "Auto-unlock in %d s", timeout_left);
            set_status(msg);
        }
    }
    return G_SOURCE_CONTINUE;
}

static gboolean on_signal(gpointer unused)
{
    (void)unused;
    start_unlock();
    return G_SOURCE_CONTINUE;
}

/* ---------- background blur (frosted glass) ---------- */

/* Two ways to ask the compositor for blur: the standard ext-background-effect-v1
   (current KWin, others), and the older KDE-only org_kde_kwin_blur (older KWin). */
static struct ext_background_effect_manager_v1 *bg_mgr;
static struct ext_background_effect_surface_v1 *bg_effect;
static struct org_kde_kwin_blur_manager *blur_mgr;
static struct org_kde_kwin_blur *blur;
static struct wl_compositor *wl_comp;

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    (void)data; (void)version;
    if (strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0)
        bg_mgr = wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1);
    else if (strcmp(iface, org_kde_kwin_blur_manager_interface.name) == 0)
        blur_mgr = wl_registry_bind(reg, name, &org_kde_kwin_blur_manager_interface, 1);
    else if (strcmp(iface, wl_compositor_interface.name) == 0)
        wl_comp = wl_registry_bind(reg, name, &wl_compositor_interface, 1);
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void blur_init(void)
{
    GdkDisplay *gd = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(gd))
        return;
    struct wl_display *d = gdk_wayland_display_get_wl_display(gd);
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(d);
    if (debug_mode)
        fprintf(stderr, "peeklock: background blur %s\n",
                bg_mgr ? "available (ext-background-effect-v1)"
                : blur_mgr ? "available (org_kde_kwin_blur)" : "not available");
}

/* Blur only behind the rounded card, not the shadow around it. Called whenever the card is
   resized and again once the window is on screen, because the Wayland surface may not exist
   yet when the first size is known. */
static struct wl_surface *blur_surface;

static void blur_apply(void)
{
    if ((!bg_mgr && !blur_mgr) || !wl_comp || !card)
        return;
    GdkWindow *gw = gtk_widget_get_window(gtk_widget_get_toplevel(card));
    struct wl_surface *surf = gw ? gdk_wayland_window_get_wl_surface(gw) : NULL;
    if (!surf) {
        if (debug_mode)
            fprintf(stderr, "peeklock: blur: window not on screen yet, will retry\n");
        return;
    }
    if (surf != blur_surface) {       /* new surface (first time, or window re-mapped) */
        if (bg_effect) { ext_background_effect_surface_v1_destroy(bg_effect); bg_effect = NULL; }
        if (blur) { org_kde_kwin_blur_release(blur); blur = NULL; }
        blur_surface = surf;
    }

    GtkAllocation a;
    gtk_widget_get_allocation(card, &a);
    /* Typing re-runs layout on every key; only talk to the compositor if something changed. */
    static GtkAllocation last;
    static struct wl_surface *last_surf;
    if (surf == last_surf && a.x == last.x && a.y == last.y &&
        a.width == last.width && a.height == last.height)
        return;
    last = a;
    last_surf = surf;
    int x = a.x + CARD_MARGIN, y = a.y + CARD_MARGIN;
    int wd = a.width - 2 * CARD_MARGIN, ht = a.height - 2 * CARD_MARGIN;
    int r = CARD_RADIUS;
    if (wd <= 2 * r || ht <= 2 * r)
        return;
    struct wl_region *region = wl_compositor_create_region(wl_comp);
    wl_region_add(region, x, y + r, wd, ht - 2 * r);
    for (int i = 0; i < r; i++) {     /* rounded corners, one pixel row at a time */
        double dy = r - i - 0.5;
        int inset = (int)ceil(r - sqrt(r * r - dy * dy));
        wl_region_add(region, x + inset, y + i, wd - 2 * inset, 1);
        wl_region_add(region, x + inset, y + ht - 1 - i, wd - 2 * inset, 1);
    }
    if (bg_mgr) {
        if (!bg_effect)
            bg_effect = ext_background_effect_manager_v1_get_background_effect(bg_mgr, surf);
        ext_background_effect_surface_v1_set_blur_region(bg_effect, region);  /* applied on next commit */
    } else {
        if (!blur)
            blur = org_kde_kwin_blur_manager_create(blur_mgr, surf);
        org_kde_kwin_blur_set_region(blur, region);
        org_kde_kwin_blur_commit(blur);
    }
    wl_region_destroy(region);
    if (debug_mode)
        fprintf(stderr, "peeklock: blur: requested for %dx%d at %d,%d\n", wd, ht, x, y);
    gtk_widget_queue_draw(card);      /* makes GTK commit the surface */
}

static void blur_on_size(GtkWidget *w, GdkRectangle *alloc, gpointer unused)
{
    (void)w; (void)alloc; (void)unused;
    blur_apply();
}

static gboolean blur_retry(gpointer unused)
{
    (void)unused;
    blur_apply();
    return G_SOURCE_REMOVE;
}

static gboolean blur_on_map(GtkWidget *w, GdkEvent *e, gpointer unused)
{
    (void)w; (void)e; (void)unused;
    g_idle_add(blur_retry, NULL);
    g_timeout_add(250, blur_retry, NULL);
    return FALSE;
}

static int panel_opacity = -1;   /* -p, percent; default depends on whether blur is available */

static GtkWidget *build_card(void)
{
    /* Without blur behind it, the glass needs to be lighter to look see-through. */
    /* Without blur (GNOME, older KDE) whatever is behind shows through the text: be more opaque. */
    double op = (panel_opacity >= 0 ? panel_opacity : ((bg_mgr || blur_mgr) ? 62 : 85)) / 100.0;
    char a_top[G_ASCII_DTOSTR_BUF_SIZE], a_bottom[G_ASCII_DTOSTR_BUF_SIZE];
    /* g_ascii_formatd: CSS needs '.' as decimal point whatever the locale (lt_LT uses ',') */
    g_ascii_formatd(a_top, sizeof a_top, "%.2f", op * 0.88);
    g_ascii_formatd(a_bottom, sizeof a_bottom, "%.2f", op);
    GtkCssProvider *css = gtk_css_provider_new();
    char *style = g_strdup_printf(
        "window#peeklock { background-color: transparent; }"
        "#card {"
        "  margin: %dpx; padding: 26px 30px 20px 30px; border-radius: %dpx;"
        "  background-image: linear-gradient(to bottom, rgba(84,84,92,%s), rgba(34,34,40,%s));"
        "  border: 1px solid rgba(255,255,255,0.16);"
        "  box-shadow: inset 0 1px 0 rgba(255,255,255,0.30), 0 12px 26px rgba(0,0,0,0.40),"
        "              0 2px 6px rgba(0,0,0,0.30);"
        "  color: white; }"
        "#title { font-size: 15pt; font-weight: 600; color: rgba(255,255,255,0.97); }"
        "#subtitle { font-size: 10pt; color: rgba(255,255,255,0.62); }"
        "#pill {"
        "  min-height: 34px; padding: 0 14px; border-radius: 17px;"
        "  background-color: rgba(255,255,255,0.13);"
        "  border: 1px solid rgba(255,255,255,0.24);"
        "  box-shadow: inset 0 1px 2px rgba(0,0,0,0.30); }"
        "#dots { font-size: 13pt; letter-spacing: 3px; color: white; min-height: 26px; }"
        "#dots.placeholder { font-size: 10.5pt; letter-spacing: 0; color: rgba(255,255,255,0.45); }"
        "#caps { font-size: 12pt; font-weight: bold; color: rgba(255,255,255,0.88); }"
        "#status { font-size: 9.5pt; color: rgba(255,255,255,0.62); }"
        "#status.error { color: #ff9b8f; background: none; }"
        "#status.ok { color: #9fe6a0; }"
        "#debug { font-size: 8.5pt; color: #ffbf66; }",
        CARD_MARGIN, CARD_RADIUS, a_top, a_bottom);
    gtk_css_provider_load_from_data(css, style, -1, NULL);
    g_free(style);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_name(card, "card");

    lock_icon = gtk_drawing_area_new();
    gtk_widget_set_size_request(lock_icon, 64, 64);
    gtk_widget_set_halign(lock_icon, GTK_ALIGN_CENTER);
    g_signal_connect(lock_icon, "draw", G_CALLBACK(draw_lock), NULL);

    /* Show the user's real name like macOS does, falling back to the login name. */
    struct passwd *pwent = getpwnam(user);
    char *name = NULL;
    if (pwent && pwent->pw_gecos && pwent->pw_gecos[0] && pwent->pw_gecos[0] != ',')
        name = g_strndup(pwent->pw_gecos, strcspn(pwent->pw_gecos, ","));
    GtkWidget *title = gtk_label_new("Locked");
    gtk_widget_set_name(title, "title");
    GtkWidget *subtitle = gtk_label_new(name ? name : user);
    gtk_widget_set_name(subtitle, "subtitle");
    g_free(name);

    /* Password field: dots centred, Caps Lock symbol on the right. */
    pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);   /* a box draws the CSS background */
    gtk_widget_set_name(pill, "pill");
    gtk_widget_set_size_request(pill, 236, -1);
    gtk_widget_set_margin_start(pill, SHAKE_ROOM);
    gtk_widget_set_margin_end(pill, SHAKE_ROOM);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_box_pack_start(GTK_BOX(pill), overlay, TRUE, TRUE, 0);
    dots_label = gtk_label_new(NULL);
    gtk_widget_set_name(dots_label, "dots");
    gtk_label_set_ellipsize(GTK_LABEL(dots_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(dots_label), 18);
    gtk_container_add(GTK_CONTAINER(overlay), dots_label);
    caps_label = gtk_label_new("⇪");
    gtk_widget_set_name(caps_label, "caps");
    gtk_widget_set_tooltip_text(caps_label, "Caps Lock is on");
    gtk_widget_set_halign(caps_label, GTK_ALIGN_END);
    gtk_widget_set_valign(caps_label, GTK_ALIGN_CENTER);
    gtk_widget_set_no_show_all(caps_label, TRUE);   /* hidden until Caps Lock is on */
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), caps_label);
    update_ui();

    status_label = gtk_label_new("Type your password and press Enter");
    gtk_widget_set_name(status_label, "status");

    gtk_box_pack_start(GTK_BOX(card), lock_icon, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), subtitle, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), pill, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), status_label, FALSE, FALSE, 0);
    gtk_widget_set_margin_top(title, 12);
    gtk_widget_set_margin_top(subtitle, 2);
    gtk_widget_set_margin_top(pill, 18);
    gtk_widget_set_margin_top(status_label, 10);

    if (debug_mode) {
        GtkWidget *dbg = gtk_label_new("Debug mode · 0000 or 1234 unlocks");
        gtk_widget_set_name(dbg, "debug");
        gtk_widget_set_margin_top(dbg, 8);
        gtk_box_pack_start(GTK_BOX(card), dbg, FALSE, FALSE, 0);
    }
    return card;
}

static GtkWidget *build_window(const char *anchor)
{
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "peeklock");
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    gtk_window_set_keep_above(GTK_WINDOW(win), TRUE);
    gtk_window_set_position(GTK_WINDOW(win), GTK_WIN_POS_CENTER);
    gtk_window_set_accept_focus(GTK_WINDOW(win), FALSE);
    gtk_widget_set_name(win, "peeklock");

    /* Transparent window so the card can have rounded corners and a shadow. */
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(win));
    if (rgba)
        gtk_widget_set_visual(win, rgba);
    gtk_widget_set_app_paintable(win, TRUE);

    if (gtk_layer_is_supported()) {
        /* wlroots compositors (sway, Hyprland, river...), and others with layer-shell */
        gtk_layer_init_for_window(GTK_WINDOW(win));
        gtk_layer_set_namespace(GTK_WINDOW(win), "peeklock");
        gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        if (strcmp(anchor, "top") == 0) {
            gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
            gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, 24);
        } else if (strcmp(anchor, "bottom") == 0) {
            gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
            gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, 24);
        }
    }

    gtk_container_add(GTK_CONTAINER(win), build_card());
    gtk_widget_set_opacity(card, 0);                 /* faded in once shown */
    g_signal_connect(card, "size-allocate", G_CALLBACK(blur_on_size), NULL);
    g_signal_connect(win, "map-event", G_CALLBACK(blur_on_map), NULL);
    return win;
}

/* PEEKLOCK_PREVIEW=out.png: render the dialog to an image and exit (no locking). */
static int render_preview(const char *path)
{
    GtkWidget *off = gtk_offscreen_window_new();
    gtk_widget_set_name(off, "peeklock");
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gdk_screen_get_default());
    if (rgba)
        gtk_widget_set_visual(off, rgba);
    gtk_widget_set_app_paintable(off, TRUE);
    gtk_container_add(GTK_CONTAINER(off), build_card());
    if (g_getenv("PEEKLOCK_PREVIEW_TYPED")) {
        snprintf(pw, sizeof pw, "%s", g_getenv("PEEKLOCK_PREVIEW_TYPED"));
        pwlen = strlen(pw);
        update_ui();
    }
    if (g_getenv("PEEKLOCK_PREVIEW_CAPS"))
        gtk_widget_show(caps_label);
    if (g_getenv("PEEKLOCK_PREVIEW_OPEN")) {
        open_t = g_ascii_strtod(g_getenv("PEEKLOCK_PREVIEW_OPEN"), NULL);
        if (open_t <= 0 || open_t > 1)
            open_t = 1;        /* any other value: fully open */
        set_status_class("Unlocked", "ok");
    }
    if (g_getenv("PEEKLOCK_PREVIEW_ERROR"))
        set_status_class("Incorrect password", "error");
    gtk_widget_show_all(off);
    for (int i = 0; i < 50; i++)
        while (gtk_events_pending())
            gtk_main_iteration();
    GdkPixbuf *pb = gtk_offscreen_window_get_pixbuf(GTK_OFFSCREEN_WINDOW(off));
    gboolean ok = pb && gdk_pixbuf_save(pb, path, "png", NULL, NULL);
    if (pb)
        g_object_unref(pb);
    return ok ? 0 : 1;
}

/* ---------- main ---------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "       %s --version\n"
        "       %s --setup | --config | --status | --undo | --uninstall\n"
        "               make peeklock the lock screen / change its settings / check the setup /\n"
        "               undo it / remove peeklock\n"
        "  -l LAYOUT    keyboard layout, e.g. us, lt, \"us,lt\" (default: $XKB_DEFAULT_LAYOUT or us)\n"
        "  -v VARIANT   layout variant\n"
        "  -o OPTIONS   xkb options\n"
        "  -t SECONDS   auto-unlock after SECONDS (safety net while testing)\n"
        "  -s SERVICE   PAM service name (default: peeklock -> /etc/pam.d/peeklock)\n"
        "  -a POS       dialog position: center, top or bottom (layer-shell only)\n"
        "  -p PERCENT   panel opacity, 0-100 (default 62 with blur, 85 without)\n"
        "  -L LENGTH    check the password automatically once LENGTH characters are typed\n"
        "  -i           don't block sleep and screen locking while locked\n"
        "  -n           don't force Num Lock on; use the keyboard's current Num Lock state\n"
        "  -d           debug: show typed characters instead of dots, show PAM errors,\n"
        "               and also accept the test codes 0000 and 1234\n",
        argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    const char *layout = NULL, *variant = NULL, *options = NULL, *anchor = "center";
    int opt;
    /* --setup, --status, ...: desktop settings, kept in a shell script (it's all gsettings,
       kwriteconfig6 and file writes), which checks the option itself. */
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        puts("peeklock " VERSION);
        return 0;
    }
    if (argc >= 2 && strncmp(argv[1], "--", 2) == 0 && argv[1][2]) {
        execv(SETUP, argv);
        perror("peeklock: " SETUP);
        return 1;
    }
    while ((opt = getopt(argc, argv, "l:v:o:t:s:a:p:L:dnih")) != -1) {
        switch (opt) {
        case 'i': inhibit_enabled = FALSE; break;
        case 'L': auto_len = atoi(optarg); break;
        case 'p': panel_opacity = CLAMP(atoi(optarg), 0, 100); break;
        case 'n': force_numlock = FALSE; break;
        case 'd': debug_mode = TRUE; break;
        case 'l': layout = optarg; break;
        case 'v': variant = optarg; break;
        case 'o': options = optarg; break;
        case 't': timeout_left = atoi(optarg); break;
        case 's': pam_service = optarg; break;
        case 'a': anchor = optarg; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 2;
        }
    }

    struct passwd *pwent = getpwuid(getuid());
    if (!pwent) {
        fprintf(stderr, "peeklock: cannot determine user name\n");
        return 1;
    }
    user = strdup(pwent->pw_name);

    xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = { NULL, NULL, layout, variant, options };
    xmap = xctx ? xkb_keymap_new_from_names(xctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    if (!xmap) {
        fprintf(stderr, "peeklock: could not load keyboard layout\n");
        return 1;
    }
    xstate = xkb_state_new(xmap);

    /* GNOME has no layer-shell and ignores keep-above and centring for Wayland windows,
       so the dialog could end up behind other windows. It honours both for X11 windows:
       use XWayland there, falling back to Wayland without it. GDK_BACKEND still wins. */
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    if (desktop && strstr(desktop, "GNOME") && !g_getenv("GDK_BACKEND"))
        gdk_set_allowed_backends("x11,wayland");

    if (!gtk_init_check(&argc, &argv)) {
        fprintf(stderr, "peeklock: cannot open display\n");
        return 1;
    }
    if (g_getenv("PEEKLOCK_PREVIEW"))
        return render_preview(g_getenv("PEEKLOCK_PREVIEW"));

    for (int i = 0; i < MAXDEV; i++)
        devs[i].fd = -1;
    scan_devices();
    if (count_keyboards() == 0) {
        fprintf(stderr,
            "peeklock: no keyboard could be opened under /dev/input.\n"
            "Install the udev rule from the packages (packaging/70-peeklock.rules), or join the\n"
            "input group (sudo usermod -aG input $USER, then log out and in).\n");
        return 1;
    }

    /* Wait until the Enter key used to start us is released, otherwise the compositor
       would think it is held down for the whole time we're locked. */
    for (int i = 0; i < 150 && any_key_down(); i++)
        g_usleep(20000);
    sync_lock_keys();

    inhibit_start();

    grabbing = TRUE;
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0)
            grab_dev(&devs[i]);

    /* GNOME: leave the Activities overview, where the dialog would only be a window thumbnail
       (input is grabbed, so the user couldn't leave it either). */
    gnome_call("org.gnome.Shell", "/org/gnome/Shell", "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.gnome.Shell", "OverviewActive", g_variant_new_boolean(FALSE)));
    blur_init();
    GtkWidget *win = build_window(anchor);
    gtk_widget_show_all(win);
    update_caps();   /* Caps Lock may already be on when we start */
    start_fade(FALSE);
    g_timeout_add(500, blur_retry, NULL);   /* in case the map signal came before the surface */

    g_timeout_add_seconds(1, every_second, NULL);
    g_unix_signal_add(SIGINT, on_signal, NULL);
    g_unix_signal_add(SIGTERM, on_signal, NULL);
    if (timeout_left > 0) {
        char msg[64];
        snprintf(msg, sizeof msg, "Auto-unlock in %d s", timeout_left);
        set_status(msg);
    }

    gtk_main();

    ungrab_all();
    poke_compositor();
    inhibit_stop();
    for (int i = 0; i < MAXDEV; i++)
        if (devs[i].fd >= 0)
            close_dev(&devs[i]);
    explicit_bzero(pw, sizeof pw);
    xkb_state_unref(xstate);
    xkb_keymap_unref(xmap);
    xkb_context_unref(xctx);
    return 0;
}
