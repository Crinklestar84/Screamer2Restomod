/* Port options menu: an overlay drawn over the game (render_gl.c) and opened
 * with the controller's Back/View button or Insert (F1-F4 are the game's cameras). While it is open the game is
 * frozen inside gl_swap; settings apply at once and can be saved to S2N.ini.
 * Input arrives from the window / timer threads through a small queue and is
 * consumed on the render thread. */
#include "runtime.h"
#include "portmenu.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

PortCfg port_cfg = { 250, 1, 1, 2, 0, 0, 3, 15, 0, 0, 0, 0, 1, -1, -1 };
volatile int portmenu_open;
static volatile int q[32]; static volatile unsigned qh, qt;
static int sel, confirm_quit, saved_flash, restart_note;

void portmenu_action(int a)
{
    unsigned n = (qt + 1) & 31;
    if (n != qh) { q[qt] = a; qt = n; }
}

static const int fps_vals[] = { 60, 75, 90, 120, 144, 165, 240, 360, 500 };
static const float growth_vals[] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
enum { I_FPS, I_INTERP, I_SUBPIX, I_GROWTH, I_HALFTEX, I_FILTER, I_SCALE, I_FULL, I_DEAD, I_CURVE, I_GEARS, I_REFLWIN, I_REFLCAR, I_SAVE, I_RESUME, I_QUIT, NITEMS };
static const char *labels[NITEMS] = {
    "Limite d'images/s", "Interpolation du mouvement", "Sommets sous-pixel (anti-lignes)", "Agrandissement des polygones",
    "Décalage demi-texel", "Filtrage des textures", "Résolution interne *", "Plein écran",
    "Manette : zone morte direction", "Manette : réponse direction", "Manette : inverser RB / LB",
    "Reflets : vitres (S2DXR=3)", "Reflets : carrosseries (S2DXR=3)",
    "Enregistrer les réglages", "Reprendre le jeu", "Quitter le jeu"
};
static const float view_vals[] = { 1.0f, 1.5f, 2.0f, 2.5f, 2.75f };
float port_view_scale(void) { if (!getenv("S2VIEW")) return 1.0f; return view_vals[port_cfg.viewdist < 0 ? 0 : port_cfg.viewdist > 4 ? 4 : port_cfg.viewdist]; }
float port_growth(void) { return growth_vals[port_cfg.growth < 0 ? 0 : port_cfg.growth > 4 ? 4 : port_cfg.growth]; }

static int fps_index(void) { int b = 0; for (int i = 0; i < 9; i++) if (abs(fps_vals[i] - port_cfg.fps) < abs(fps_vals[b] - port_cfg.fps)) b = i; return b; }
static void value_text(int i, char *o, size_t n)
{
    static const char *yn[] = { "Non", "Oui" };
    static const char *filt[] = { "Comme le jeu", "Lisse", "Pixelisé" };
    static const char *curve[] = { "Linéaire", "Douce", "Très douce" };
    switch (i) {
    case I_FPS: snprintf(o, n, "%d", port_cfg.fps); break;
    case I_INTERP: snprintf(o, n, "%s", yn[port_cfg.interp != 0]); break;
    case I_SUBPIX: snprintf(o, n, "%s", yn[port_cfg.subpix != 0]); break;
    case I_GROWTH: snprintf(o, n, "%.2f px", port_growth()); break;
    case I_HALFTEX: snprintf(o, n, "%s", yn[port_cfg.halftex != 0]); break;
    case I_FILTER: snprintf(o, n, "%s", filt[port_cfg.filter % 3]); break;
    case I_SCALE: snprintf(o, n, "%dx (%dx%d)", port_cfg.scale, 640 * port_cfg.scale, 480 * port_cfg.scale); break;
    case I_FULL: snprintf(o, n, "%s", yn[host_fullscreen(-1) != 0]); break;
    case I_DEAD: snprintf(o, n, "%d %%", port_cfg.deadzone); break;
    case I_CURVE: snprintf(o, n, "%s", curve[port_cfg.curve % 3]); break;
    case I_GEARS: snprintf(o, n, "%s", yn[port_cfg.gearswap != 0]); break;
    case I_REFLWIN: snprintf(o, n, "%d %%", port_cfg.reflwin < 0 ? 80 : port_cfg.reflwin); break;
    case I_REFLCAR: snprintf(o, n, "%d %%", port_cfg.reflcar < 0 ? 25 : port_cfg.reflcar); break;
    case I_QUIT: snprintf(o, n, "%s", confirm_quit ? "Appuyer encore pour confirmer" : ""); break;
    case I_SAVE: snprintf(o, n, "%s", saved_flash ? "Enregistré" : ""); break;
    default: o[0] = 0;
    }
}
static void change(int i, int d)
{
    switch (i) {
    case I_FPS: { int k = fps_index() + d; if (k < 0) k = 0; if (k > 8) k = 8; port_cfg.fps = fps_vals[k]; break; }
    case I_INTERP: port_cfg.interp ^= 1; break;
    case I_SUBPIX: port_cfg.subpix ^= 1; break;
    case I_GROWTH: port_cfg.growth += d; if (port_cfg.growth < 0) port_cfg.growth = 0; if (port_cfg.growth > 4) port_cfg.growth = 4; break;
    case I_HALFTEX: port_cfg.halftex ^= 1; break;
    case I_FILTER: port_cfg.filter = (port_cfg.filter + 3 + d) % 3; break;
    case I_SCALE: port_cfg.scale += d; if (port_cfg.scale < 1) port_cfg.scale = 1; if (port_cfg.scale > 6) port_cfg.scale = 6; restart_note = 1; break;
    case I_FULL: host_fullscreen(1); break;
    case I_DEAD: port_cfg.deadzone += 5 * d; if (port_cfg.deadzone < 0) port_cfg.deadzone = 0; if (port_cfg.deadzone > 40) port_cfg.deadzone = 40; break;
    case I_CURVE: port_cfg.curve = (port_cfg.curve + 3 + d) % 3; break;
    case I_GEARS: port_cfg.gearswap ^= 1; break;
    case I_REFLWIN: { int r = (port_cfg.reflwin < 0 ? 80 : port_cfg.reflwin) + 10 * d; port_cfg.reflwin = r < 0 ? 0 : r > 100 ? 100 : r; break; }
    case I_REFLCAR: { int r = (port_cfg.reflcar < 0 ? 25 : port_cfg.reflcar) + 5 * d; port_cfg.reflcar = r < 0 ? 0 : r > 100 ? 100 : r; break; }
    }
    port_cfg.changed = 1;
}

/* render thread: consume queued input */
void portmenu_frame(void)
{
    while (qh != qt) {
        int a = q[qh]; qh = (qh + 1) & 31;
        if (a == PM_TOGGLE) { portmenu_open = !portmenu_open; confirm_quit = 0; saved_flash = 0; LOG("port menu %s", portmenu_open ? "open" : "closed"); continue; }
        if (!portmenu_open) continue;
        if (a != PM_OK) confirm_quit = 0;
        switch (a) {
        case PM_BACK: portmenu_open = 0; break;
        case PM_UP: sel = (sel + NITEMS - 1) % NITEMS; saved_flash = 0; break;
        case PM_DOWN: sel = (sel + 1) % NITEMS; saved_flash = 0; break;
        case PM_LEFT: if (sel < I_SAVE) change(sel, -1); break;
        case PM_RIGHT: if (sel < I_SAVE) change(sel, +1); break;
        case PM_OK:
            if (sel < I_SAVE) change(sel, +1);
            else if (sel == I_SAVE) { host_save_settings(); saved_flash = 1; }
            else if (sel == I_RESUME) portmenu_open = 0;
            else if (sel == I_QUIT) { if (confirm_quit) { LOG("port menu: quit"); host_exit(0); } confirm_quit = 1; }
            break;
        }
    }
}

/* overlay geometry in window pixels: filled boxes and glyphs (Latin-1) */
static int put_text(PmQuad *qv, int nq, int max, float x, float y, float sz, const char *s, uint32_t rgba)
{
    float cw = sz * 18.0f / 34.0f;
    for (const unsigned char *p = (const unsigned char *)s; *p && nq < max; p++) {
        unsigned c = *p;
        if (c == 0xc3 && p[1]) { c = 0xc0 + (p[1] & 0x3f); p++; }      /* UTF-8 -> Latin-1 for accents */
        else if (c == 0xc2 && p[1]) { c = p[1]; p++; }
        int idx = c >= 32 && c < 127 ? (int)c - 32 : c >= 160 ? 95 + (int)c - 160 : -1;
        if (idx >= 0 && c != ' ') {
            PmQuad *o = &qv[nq++];
            o->x0 = x; o->y0 = y; o->x1 = x + cw; o->y1 = y + sz;
            o->u0 = (float)(idx % 16) / 16.0f; o->v0 = (float)(idx / 16) / 12.0f;
            o->u1 = o->u0 + 1.0f / 16.0f; o->v1 = o->v0 + 1.0f / 12.0f;
            o->rgba = rgba; o->textured = 1;
        }
        x += cw;
    }
    return nq;
}
static int put_box(PmQuad *qv, int nq, int max, float x0, float y0, float x1, float y1, uint32_t rgba)
{
    if (nq >= max) return nq;
    PmQuad *o = &qv[nq++]; o->x0 = x0; o->y0 = y0; o->x1 = x1; o->y1 = y1; o->rgba = rgba; o->textured = 0;
    return nq;
}
/* short message at the top of the screen for 2 s (port_toast), drawn by the overlay pass */
static char pm_toast[96]; static uint64_t pm_toast_until;
void port_toast(const char *s) { snprintf(pm_toast, sizeof pm_toast, "%s", s); pm_toast_until = host_time_us() + 2000000; }
int port_toast_active(void) { return pm_toast_until && host_time_us() < pm_toast_until; }
int portmenu_build(PmQuad *qv, int max, int vw, int vh, float fps)
{
    int nq = 0;
    float sz = vh / 34.0f; if (sz < 12) sz = 12;
    float lh = sz * 1.45f, pw = sz * 34.0f, ph = lh * (NITEMS + 4.2f);
    if (pw > vw * 0.95f) { sz *= vw * 0.95f / pw; lh = sz * 1.45f; pw = vw * 0.95f; ph = lh * (NITEMS + 4.2f); }
    float x0 = (vw - pw) / 2, y0 = (vh - ph) / 2;
    if (!portmenu_open) {
        if (!port_toast_active()) return 0;
        float tw = sz * (float)(strlen(pm_toast) + 2) * 18.0f / 34.0f;
        nq = put_box(qv, nq, max, (vw - tw) / 2, lh * 0.5f, (vw + tw) / 2, lh * 1.9f, 0x141a26d0);
        return put_text(qv, nq, max, (vw - tw) / 2 + sz * 18.0f / 34.0f, lh * 0.7f, sz, pm_toast, 0xffd27fff);
    }
    nq = put_box(qv, nq, max, 0, 0, (float)vw, (float)vh, 0x00000070);
    nq = put_box(qv, nq, max, x0, y0, x0 + pw, y0 + ph, 0x141a26e8);
    nq = put_box(qv, nq, max, x0, y0, x0 + pw, y0 + lh * 1.5f, 0xc0392bff);
    nq = put_text(qv, nq, max, x0 + sz, y0 + lh * 0.3f, sz, "SCREAMER 2 - OPTIONS DU PORT", 0xffffffff);
    char fb[32]; snprintf(fb, sizeof fb, "%.0f img/s", fps);
    nq = put_text(qv, nq, max, x0 + pw - sz * (strlen(fb) + 1) * 18.0f / 34.0f, y0 + lh * 0.3f, sz, fb, 0xffe0c0ff);
    float y = y0 + lh * 2.0f;
    for (int i = 0; i < NITEMS; i++, y += lh) {
        if (i == I_SAVE) y += lh * 0.4f;
        if (i == sel) nq = put_box(qv, nq, max, x0 + sz * 0.4f, y - lh * 0.12f, x0 + pw - sz * 0.4f, y + lh * 0.88f, 0x3a4a6aff);
        nq = put_text(qv, nq, max, x0 + sz, y, sz, labels[i], i == sel ? 0xffffffff : 0xc8d0e0ff);
        char v[64]; value_text(i, v, sizeof v);
        if (v[0]) {
            char b[80]; snprintf(b, sizeof b, i < I_SAVE ? "< %s >" : "%s", v);
            float w = strlen(b) * sz * 18.0f / 34.0f;
            for (const char *p = b; *p; p++) if ((unsigned char)*p == 0xc3) w -= sz * 18.0f / 34.0f;   /* 2-byte accents */
            nq = put_text(qv, nq, max, x0 + pw - sz - w, y, sz, b, i == sel ? 0xffd27fff : 0x9fb4d8ff);
        }
    }
    y += lh * 0.3f;
    nq = put_text(qv, nq, max, x0 + sz, y, sz * 0.72f,
                  restart_note ? "* au redémarrage : penser à Enregistrer   -   A : choisir   -   B : fermer"
                               : "* au redémarrage   -   Gauche/Droite : changer   -   A : choisir   -   B : fermer", 0x8090a8ff);
    return nq;
}
