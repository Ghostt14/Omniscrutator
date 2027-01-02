// Multi-target file clipboard helpers for Linux (included by os_linux_clip.c and unit tests).
// xclip can only advertise one target at a time, which breaks pasting in Nemo (Cinnamon / Linux
// Mint, expects x-special/gnome-copied-files) and Caja (MATE, expects x-special/mate-copied-files).
// On X11, serve CLIPBOARD in-process via libxcb (matching os_linux_clip_secret.h) offering
// text/uri-list, x-special/gnome-copied-files, and x-special/mate-copied-files together.
#pragma once

#include "os_linux_internal.h"
#include <xcb/xcb.h>

#define OS_LIN_FILE_URI_CAP    6400u
#define OS_LIN_FILE_COPIED_CAP (OS_LIN_FILE_URI_CAP + 8u)

typedef struct {
    xcb_connection_t *conn;
    xcb_window_t      win;
    xcb_timestamp_t   ts;
    xcb_atom_t        a_clipboard;
    xcb_atom_t        a_targets;
    xcb_atom_t        a_timestamp;
    xcb_atom_t        a_uri_list;
    xcb_atom_t        a_gnome_files;
    xcb_atom_t        a_mate_files;
    char             *uri_list;
    size_t            uri_len;
    char             *copied;
    size_t            copied_len;
} OsLinX11FileJob;

typedef enum {
    OS_LIN_FILE_REPLY_NONE = 0,
    OS_LIN_FILE_REPLY_TARGETS,
    OS_LIN_FILE_REPLY_TIMESTAMP,
    OS_LIN_FILE_REPLY_BYTES,
} OsLinFileReplyKind;

// Encodes an absolute POSIX path into both RFC 2483 `text/uri-list` (`file://...\r\n`) and
// the GNOME/Nemo/Caja `x-special/*-copied-files` payload (`copy\nfile://...`, no trailing CRLF).
static inline bool os_lin_build_file_clip_payloads(
    const char *src_path,
    char *uri_list, size_t uri_cap, size_t *uri_len_out,
    char *copied, size_t copied_cap, size_t *copied_len_out
) {
    if (!src_path || src_path[0] != '/' || !uri_list || uri_cap < 16u ||
        !copied || copied_cap < 16u || !uri_len_out || !copied_len_out) {
        return false;
    }
    static const char kHex[] = "0123456789ABCDEF";
    memcpy(uri_list, "file://", 7u);
    size_t ulen = 7u;
    for (size_t i = 0; src_path[i] != '\0'; i++) {
        uint8_t c = (uint8_t)src_path[i];
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                          c == '_' || c == '~' || c == '/';
        if (unreserved) {
            if (ulen + 4u >= uri_cap) return false;
            uri_list[ulen++] = (char)c;
        } else {
            if (ulen + 6u >= uri_cap) return false;
            uri_list[ulen++] = '%';
            uri_list[ulen++] = kHex[(c >> 4) & 0xFu];
            uri_list[ulen++] = kHex[c & 0xFu];
        }
    }
    if (5u + ulen + 1u > copied_cap) return false;
    memcpy(copied, "copy\n", 5u);
    memcpy(copied + 5u, uri_list, ulen);
    copied[5u + ulen] = '\0';
    *copied_len_out = 5u + ulen;

    uri_list[ulen++] = '\r';
    uri_list[ulen++] = '\n';
    uri_list[ulen] = '\0';
    *uri_len_out = ulen;
    return true;
}

static inline OsLinFileReplyKind os_lin_x11_file_select_reply(
    const OsLinX11FileJob *j, xcb_atom_t target,
    xcb_atom_t targets_out[5], uint32_t *targets_n_out,
    const char **bytes_out, size_t *bytes_len_out
) {
    if (!j || target == XCB_ATOM_NONE) return OS_LIN_FILE_REPLY_NONE;
    if (target == j->a_targets) {
        xcb_atom_t cands[5] = {
            j->a_targets, j->a_timestamp, j->a_uri_list, j->a_gnome_files, j->a_mate_files,
        };
        uint32_t n = 0u;
        for (size_t i = 0; i < 5u; i++) {
            if (cands[i] != XCB_ATOM_NONE) targets_out[n++] = cands[i];
        }
        *targets_n_out = n;
        return OS_LIN_FILE_REPLY_TARGETS;
    }
    if (target == j->a_timestamp) return OS_LIN_FILE_REPLY_TIMESTAMP;
    if (target == j->a_uri_list) {
        *bytes_out = j->uri_list;
        *bytes_len_out = j->uri_len;
        return OS_LIN_FILE_REPLY_BYTES;
    }
    if (target == j->a_gnome_files || target == j->a_mate_files) {
        *bytes_out = j->copied;
        *bytes_len_out = j->copied_len;
        return OS_LIN_FILE_REPLY_BYTES;
    }
    return OS_LIN_FILE_REPLY_NONE;
}

#ifndef SB_CLIP_FILE_PURE_ONLY
#include "os_linux_clip_secret.h"

static void os_lin_file_job_free(OsLinX11FileJob *j) {
    if (!j) return;
    free(j->uri_list);
    free(j->copied);
    if (j->conn) {
        if (j->win != XCB_WINDOW_NONE) {
            xcb_destroy_window(j->conn, j->win);
            xcb_flush(j->conn);
        }
        xcb_disconnect(j->conn);
    }
    free(j);
}

static void os_lin_file_handle_req(const OsLinX11FileJob *j, const xcb_selection_request_event_t *req) {
    xcb_atom_t prop = (req->property != XCB_ATOM_NONE) ? req->property : req->target;
    xcb_atom_t reply_prop = XCB_ATOM_NONE;

    if (req->selection == j->a_clipboard && prop != XCB_ATOM_NONE) {
        xcb_atom_t list[5];
        uint32_t n = 0u;
        const char *bytes = NULL;
        size_t blen = 0u;
        OsLinFileReplyKind kind = os_lin_x11_file_select_reply(j, req->target, list, &n, &bytes, &blen);
        if (kind == OS_LIN_FILE_REPLY_TARGETS) {
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                XCB_ATOM_ATOM, 32, n, list);
            reply_prop = prop;
        } else if (kind == OS_LIN_FILE_REPLY_TIMESTAMP) {
            uint32_t ts = (uint32_t)j->ts;
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                XCB_ATOM_INTEGER, 32, 1, &ts);
            reply_prop = prop;
        } else if (kind == OS_LIN_FILE_REPLY_BYTES && bytes) {
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                req->target, 8, (uint32_t)blen, bytes);
            reply_prop = prop;
        }
    }

    xcb_selection_notify_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_SELECTION_NOTIFY;
    ev.time = req->time;
    ev.requestor = req->requestor;
    ev.selection = req->selection;
    ev.target = req->target;
    ev.property = reply_prop;
    xcb_send_event(j->conn, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(j->conn);
}

static void *os_lin_x11_file_thread(void *arg) {
    OsLinX11FileJob *j = (OsLinX11FileJob *)arg;
    for (;;) {
        xcb_generic_event_t *ev = xcb_wait_for_event(j->conn);
        if (!ev) break;
        uint8_t type = ev->response_type & ~0x80u;
        if (type == XCB_SELECTION_REQUEST) {
            os_lin_file_handle_req(j, (const xcb_selection_request_event_t *)ev);
        } else if (type == XCB_SELECTION_CLEAR) {
            const xcb_selection_clear_event_t *sc = (const xcb_selection_clear_event_t *)ev;
            if (sc->selection == j->a_clipboard && sc->owner == j->win) {
                free(ev);
                break;
            }
        }
        free(ev);
    }
    os_lin_file_job_free(j);
    return NULL;
}

static inline bool os_lin_x11_set_file(
    const char *uri_list, size_t uri_len, const char *copied, size_t copied_len
) {
    if (!uri_list || uri_len == 0u || !copied || copied_len == 0u) return false;
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) {
        if (c) xcb_disconnect(c);
        return false;
    }
    uint32_t max_words = xcb_get_maximum_request_length(c);
    size_t max_len = (uri_len > copied_len) ? uri_len : copied_len;
    if (max_words <= 16u || max_len > ((size_t)max_words - 16u) * 4u) {
        xcb_disconnect(c);
        return false;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) { xcb_disconnect(c); return false; }

    OsLinX11FileJob *j = (OsLinX11FileJob *)calloc(1, sizeof(*j));
    if (!j) { xcb_disconnect(c); return false; }
    j->conn = c;
    j->uri_list = (char *)malloc(uri_len);
    j->copied = (char *)malloc(copied_len);
    if (!j->uri_list || !j->copied) { os_lin_file_job_free(j); return false; }
    memcpy(j->uri_list, uri_list, uri_len);
    j->uri_len = uri_len;
    memcpy(j->copied, copied, copied_len);
    j->copied_len = copied_len;

    j->a_clipboard   = os_lin_secret_atom(c, "CLIPBOARD");
    j->a_targets     = os_lin_secret_atom(c, "TARGETS");
    j->a_timestamp   = os_lin_secret_atom(c, "TIMESTAMP");
    j->a_uri_list    = os_lin_secret_atom(c, "text/uri-list");
    j->a_gnome_files = os_lin_secret_atom(c, "x-special/gnome-copied-files");
    j->a_mate_files  = os_lin_secret_atom(c, "x-special/mate-copied-files");
    if (j->a_clipboard == XCB_ATOM_NONE || j->a_targets == XCB_ATOM_NONE ||
        j->a_uri_list == XCB_ATOM_NONE || j->a_gnome_files == XCB_ATOM_NONE ||
        j->a_mate_files == XCB_ATOM_NONE) {
        os_lin_file_job_free(j);
        return false;
    }

    j->win = xcb_generate_id(c);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(c, 0, j->win, it.data->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_EVENT_MASK, &mask);
    j->ts = os_lin_secret_server_time(c, j->win, j->a_uri_list);

    xcb_set_selection_owner(c, j->win, j->a_clipboard, j->ts);
    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(
        c, xcb_get_selection_owner(c, j->a_clipboard), NULL);
    bool owned = own && own->owner == j->win;
    free(own);
    if (!owned) { os_lin_file_job_free(j); return false; }

    pthread_t th;
    if (pthread_create(&th, NULL, os_lin_x11_file_thread, j) != 0) {
        os_lin_file_job_free(j);
        return false;
    }
    pthread_detach(th);
    return true;
}
#endif // SB_CLIP_FILE_PURE_ONLY
