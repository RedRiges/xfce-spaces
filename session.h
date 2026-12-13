#ifndef XFCE_SPACES_SESSION_H
#define XFCE_SPACES_SESSION_H

#include "layout.h"

#include <X11/Xlib.h>

typedef enum {
    IDLE,
    GROWING,
    MOVING,
    SWITCHING,
    SHRINKING,
} Phase;

typedef struct {
    Atom number, current, active, clients, desktop, state, fullscreen, maximized_horz,
         maximized_vert, skip_pager, type, normal, dock, desktop_type, wm_check, wm_name, utf8, owner;
} Atoms;

typedef struct {
    GMainLoop *loop;
    struct _GdkDisplay *display;
    Display *xdisplay;
    Window root, owner, manager;
    Time event_time;
    Atoms atoms;
    GPtrArray *clients;
    GArray *order;
    SpaceId next_id;
    SpacePlan *plan;
    Phase phase;
    guint count_before_move;
    guint current_before_move;
    guint scheduled;
    guint placement_delay;
    guint deadline;
    gboolean initialized;
    gboolean fullscreen;
    gboolean stopping;
    int status;
} Session;

/* The session processes X events and schedules work on the default GLib context. */
void session_start(Session *session);
void session_handle_event(Session *session, const XEvent *event);
void session_clear(Session *session);
gboolean session_check_manager(Session *session, gboolean required);

/* X11 transport. The caller releases returned property data with XFree. */
unsigned char *read_property(Session *session, Window window, Atom property, Atom type,
                             int format, long length, unsigned long *items, gboolean *missing);
void watch_window(Session *session, Window xid);
Window transient_parent(Session *session, Window xid);
void send_request(Session *session, Window window, Atom type, long first, long second);
void flush_requests(Session *session);

#endif
