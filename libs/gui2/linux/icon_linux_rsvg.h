// Optional runtime-loaded librsvg (2.46+) SVG renderer onto a Cairo context.
// Uses dlopen("librsvg-2.so.2", RTLD_LAZY | RTLD_LOCAL) so Switchblade carries zero new
// build-time or runtime shared-library dependencies; callers fall back to nanosvg on false.
#pragma once

#include <cairo/cairo.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SB_RSVG_MAX_DIM 4096u

// Matches RsvgRectangle in <librsvg/rsvg.h>.
typedef struct {
    double x;
    double y;
    double width;
    double height;
} SbRsvgRect;

typedef void *(*SbRsvgNewFromFileFn)(const char *filename, void **error);
typedef void  (*SbRsvgSetDpiFn)(void *handle, double dpi);
typedef int   (*SbRsvgRenderDocFn)(void *handle, cairo_t *cr, const SbRsvgRect *viewport, void **error);
typedef void  (*SbGObjectUnrefFn)(void *object);
typedef void  (*SbGErrorFreeFn)(void *error);

typedef struct {
    bool                ready;
    SbRsvgNewFromFileFn new_from_file;
    SbRsvgSetDpiFn      set_dpi;
    SbRsvgRenderDocFn   render_document;
    SbGObjectUnrefFn    object_unref;
    SbGErrorFreeFn      error_free;
} SbRsvgApi;

static inline bool sb_icon_rsvg_enabled(const char *env_val) {
    if (!env_val || !env_val[0]) return true;
    return strcmp(env_val, "0") != 0 && strcmp(env_val, "false") != 0 && strcmp(env_val, "no") != 0;
}

static inline void *sb_icon_rsvg_lookup(void *primary, const char *fallback_soname, const char *sym) {
    void *p = primary ? dlsym(primary, sym) : NULL;
    if (!p && fallback_soname) {
        void *fb = dlopen(fallback_soname, RTLD_LAZY | RTLD_LOCAL);
        if (fb) p = dlsym(fb, sym);
    }
    return p;
}

// Loads librsvg and the two GLib/GObject cleanup symbols it depends on.
// Handles are intentionally never dlclose'd because GObject registers static GTypes.
static inline bool sb_icon_rsvg_load(SbRsvgApi *api, const char *soname) {
    if (!api) return false;
    memset(api, 0, sizeof(*api));
    if (!soname || !soname[0]) return false;
    void *dl = dlopen(soname, RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return false;

    void *s_new    = dlsym(dl, "rsvg_handle_new_from_file");
    void *s_dpi    = dlsym(dl, "rsvg_handle_set_dpi");
    void *s_render = dlsym(dl, "rsvg_handle_render_document");
    void *s_unref  = sb_icon_rsvg_lookup(dl, "libgobject-2.0.so.0", "g_object_unref");
    void *s_efree  = sb_icon_rsvg_lookup(dl, "libglib-2.0.so.0", "g_error_free");
    if (!s_new || !s_render || !s_unref) return false;

    memcpy(&api->new_from_file, &s_new, sizeof(api->new_from_file));
    if (s_dpi) memcpy(&api->set_dpi, &s_dpi, sizeof(api->set_dpi));
    memcpy(&api->render_document, &s_render, sizeof(api->render_document));
    memcpy(&api->object_unref, &s_unref, sizeof(api->object_unref));
    if (s_efree) memcpy(&api->error_free, &s_efree, sizeof(api->error_free));
    api->ready = true;
    return true;
}

// Renders into a scratch ARGB32 surface and paints onto cr only on success so a failed or
// partial render never leaves stray pixels before the nanosvg fallback runs.
static inline bool sb_icon_try_draw_svg_rsvg_api(
    const SbRsvgApi *api, cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h
) {
    if (!api || !api->ready || !cr || !path || !path[0]) return false;
    if (px_w == 0u || px_h == 0u || px_w > SB_RSVG_MAX_DIM || px_h > SB_RSVG_MAX_DIM) return false;

    void *err = NULL;
    void **err_ptr = api->error_free ? &err : NULL;
    void *handle = api->new_from_file(path, err_ptr);
    if (err && api->error_free) { api->error_free(err); err = NULL; }
    if (!handle) return false;
    if (api->set_dpi) api->set_dpi(handle, 96.0);

    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)px_w, (int)px_h);
    if (!tmp || cairo_surface_status(tmp) != CAIRO_STATUS_SUCCESS) {
        if (tmp) cairo_surface_destroy(tmp);
        api->object_unref(handle);
        return false;
    }
    cairo_t *tcr = cairo_create(tmp);
    if (!tcr || cairo_status(tcr) != CAIRO_STATUS_SUCCESS) {
        if (tcr) cairo_destroy(tcr);
        cairo_surface_destroy(tmp);
        api->object_unref(handle);
        return false;
    }

    SbRsvgRect vp = { 0.0, 0.0, (double)px_w, (double)px_h };
    int rendered = api->render_document(handle, tcr, &vp, err_ptr);
    if (err && api->error_free) { api->error_free(err); err = NULL; }
    bool ok = (rendered != 0) && (cairo_status(tcr) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(tcr);
    api->object_unref(handle);

    if (ok) {
        cairo_surface_flush(tmp);
        cairo_save(cr);
        cairo_set_source_surface(cr, tmp, 0.0, 0.0);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    cairo_surface_destroy(tmp);
    return ok;
}

static pthread_once_t sb_g_rsvg_once = PTHREAD_ONCE_INIT;
static SbRsvgApi      sb_g_rsvg_api;

static void sb_icon_rsvg_init_once(void) {
    if (!sb_icon_rsvg_enabled(getenv("SWITCHBLADE_LIBRSVG"))) return;
    (void)sb_icon_rsvg_load(&sb_g_rsvg_api, "librsvg-2.so.2");
}

static inline bool sb_icon_try_draw_svg_rsvg(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h) {
    pthread_once(&sb_g_rsvg_once, sb_icon_rsvg_init_once);
    return sb_icon_try_draw_svg_rsvg_api(&sb_g_rsvg_api, cr, path, px_w, px_h);
}
