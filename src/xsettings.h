#ifndef XSETTINGS_H
#define XSETTINGS_H
#include <X11/Xlib.h>
#include <stdbool.h>

typedef struct {
    Atom selection, property, manager;
    Window owner;
} XSettings;

void xsettings_init(XSettings *, Display *);
bool xsettings_event(XSettings *, Display *, const XEvent *);
double xsettings_dpi(const XSettings *, Display *);
#endif
