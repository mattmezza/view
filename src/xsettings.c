#include "xsettings.h"
#include <X11/Xlib-xcb.h>
#include <xcb/xcb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t read_uint(const unsigned char *data, int bytes, bool big_endian) {
    uint32_t value = 0;
    for (int i = 0; i < bytes; ++i)
        value = (value << 8) | data[big_endian ? i : bytes - 1 - i];
    return value;
}

static double parse_dpi(const unsigned char *data, size_t length) {
    if (length < 12 || (data[0] != LSBFirst && data[0] != MSBFirst)) return 0;
    bool big_endian = data[0] == MSBFirst;
    uint32_t count = read_uint(data + 8, 4, big_endian);
    data += 12;
    length -= 12;
    double dpi = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (length < 12) return 0;
        size_t name_length = read_uint(data + 2, 2, big_endian);
        size_t value_offset = 8 + ((name_length + 3) & ~(size_t)3);
        if (value_offset > length - 4) return 0;
        const unsigned char *value = data + value_offset;
        size_t value_length = 4;
        switch (data[0]) {
        case 0: /* Integer */
            if (name_length == sizeof "Xft/DPI" - 1 && !memcmp(data + 4, "Xft/DPI", name_length)) {
                uint32_t fixed_dpi = read_uint(value, 4, big_endian);
                dpi = fixed_dpi <= INT32_MAX ? fixed_dpi / 1024.0 : 0;
            }
            break;
        case 1: { /* String */
            size_t text_length = read_uint(value, 4, big_endian);
            if (text_length > length - value_offset - 4) return 0;
            value_length += (text_length + 3) & ~(size_t)3;
            break;
        }
        case 2: /* Color */
            value_length = 8;
            break;
        default:
            return 0;
        }
        size_t record_length = value_offset + value_length;
        if (record_length > length) return 0;
        data += record_length;
        length -= record_length;
    }
    return dpi;
}

double xsettings_dpi(const XSettings *settings, Display *display) {
    if (!settings->owner) return 0;
    XFlush(display);
    xcb_connection_t *conn = XGetXCBConnection(display);
    xcb_get_property_cookie_t cookie = xcb_get_property(conn, false, settings->owner,
        settings->property, settings->property, 0, 65536);
    xcb_get_property_reply_t *reply = xcb_get_property_reply(conn, cookie, NULL);
    double dpi = 0;
    if (reply && reply->format == 8 && !reply->bytes_after)
        dpi = parse_dpi(xcb_get_property_value(reply), xcb_get_property_value_length(reply));
    free(reply);
    return dpi;
}

static void watch_owner(XSettings *settings, Display *display) {
    XFlush(display);
    xcb_connection_t *conn = XGetXCBConnection(display);
    Window root = DefaultRootWindow(display);
    /* Subscribe while the server is grabbed so an owner cannot disappear between requests. */
    xcb_grab_server(conn);
    xcb_get_selection_owner_cookie_t cookie = xcb_get_selection_owner(conn, settings->selection);
    xcb_get_selection_owner_reply_t *reply = xcb_get_selection_owner_reply(conn, cookie, NULL);
    Window owner = reply ? reply->owner : None;
    free(reply);
    if (owner != settings->owner) {
        if (settings->owner && settings->owner != root) {
            uint32_t mask = XCB_EVENT_MASK_NO_EVENT;
            free(xcb_request_check(conn, xcb_change_window_attributes_checked(
                conn, settings->owner, XCB_CW_EVENT_MASK, &mask)));
        }
        settings->owner = owner;
        if (owner && owner != root) {
            uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
            free(xcb_request_check(conn, xcb_change_window_attributes_checked(
                conn, owner, XCB_CW_EVENT_MASK, &mask)));
        }
    }
    xcb_ungrab_server(conn);
    xcb_flush(conn);
}

void xsettings_init(XSettings *settings, Display *display) {
    char selection[32];
    snprintf(selection, sizeof selection, "_XSETTINGS_S%d", DefaultScreen(display));
    char *names[] = {selection, "_XSETTINGS_SETTINGS", "MANAGER"};
    Atom atoms[3];
    XInternAtoms(display, names, 3, False, atoms);
    *settings = (XSettings){.selection = atoms[0], .property = atoms[1], .manager = atoms[2]};
    watch_owner(settings, display);
}

bool xsettings_event(XSettings *settings, Display *display, const XEvent *event) {
    if (event->type == PropertyNotify)
        return event->xproperty.window == settings->owner && event->xproperty.atom == settings->property;
    if ((event->type == DestroyNotify && event->xdestroywindow.window == settings->owner) ||
        (event->type == ClientMessage && event->xclient.window == DefaultRootWindow(display) &&
         event->xclient.message_type == settings->manager && event->xclient.format == 32 &&
         (Atom)event->xclient.data.l[1] == settings->selection)) {
        watch_owner(settings, display);
        return true;
    }
    return false;
}
