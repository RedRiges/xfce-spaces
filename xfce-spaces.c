#include "layout.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <gdk/gdkx.h>
#include <glib-unix.h>
#include <signal.h>

enum {
    MAX_WORKSPACES = 4096,
    WINDOW_SETTLE_MS = 50,
    VISIBILITY_SETTLE_MS = 250,
    REPLY_TIMEOUT_MS = 1500,
    NET_WM_STATE_REMOVE = 0,
    NET_WM_STATE_TOGGLE = 2,
    MAXIMIZED = 1 << 0,
    FULLSCREEN = 1 << 1,
    SKIP_PAGER = 1 << 2,
    TEMPORARY_MODE = MAXIMIZED | FULLSCREEN,
};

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
    GdkDisplay *display;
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

typedef struct {
    Session *session;
    Window xid;
    Window parent;
    Atom type;
    guint state;
    guint restore_delay;
    gint64 unmapped_at;
    gboolean restore_deferred;
    gboolean listed;
    gboolean placed;
    SpaceId return_to;
    SpaceId temporary;
} Client;

static gboolean reconcile(gpointer data);
static void schedule(Session *session);

static unsigned char *
read_property(Session *session, Window window, Atom property, Atom type,
              int format, long length, unsigned long *items, gboolean *missing)
{
    Atom actual_type;
    int actual_format;
    unsigned long remaining;
    unsigned char *value = NULL;
    gdk_x11_display_error_trap_push(session->display);
    int status = XGetWindowProperty(session->xdisplay, window, property, 0, length,
                                    False, type, &actual_type, &actual_format,
                                    items, &remaining, &value);
    int xerror = gdk_x11_display_error_trap_pop(session->display);
    if (missing)
        *missing = status == Success && !xerror && actual_type == None;
    if (status == Success && !xerror && actual_type == type &&
        actual_format == format && !remaining)
        return value;

    if (value)
        XFree(value);
    *items = 0;
    return NULL;
}

static gulong
read_number(Session *session, Window window, Atom property, Atom type, gulong fallback)
{
    unsigned long length;
    unsigned char *value = read_property(session, window, property, type, 32, 1, &length, NULL);
    if (!value)
        return fallback;
    gulong result = length == 1 ? ((unsigned long *) value)[0] : fallback;
    XFree(value);
    return result;
}

static Window
focused_window(Session *session)
{
    unsigned long count;
    /* Xfwm4 writes the window ID and an extra timestamp. */
    unsigned char *value = read_property(session, session->root, session->atoms.active,
                                         XA_WINDOW, 32, 2, &count, NULL);
    if (!value)
        return None;
    Window focused = count ? ((Window *) value)[0] : None;
    XFree(value);
    return focused;
}

static gint
window_workspace(Session *session, Window window)
{
    gulong desktop = read_number(session, window, session->atoms.desktop, XA_CARDINAL, G_MAXULONG);
    return desktop < MAX_WORKSPACES ? (gint) desktop : -1;
}

static guint
window_state(Session *session, Window window)
{
    unsigned long count;
    unsigned char *value = read_property(session, window, session->atoms.state,
                                         XA_ATOM, 32, 256, &count, NULL);
    if (!value)
        return 0;

    const Atom *atoms = (Atom *) value;
    guint state = 0;
    gboolean horizontal = FALSE;
    gboolean vertical = FALSE;
    for (unsigned long i = 0; i < count; ++i) {
        if (atoms[i] == session->atoms.fullscreen && session->fullscreen)
            state |= FULLSCREEN;
        if (atoms[i] == session->atoms.skip_pager)
            state |= SKIP_PAGER;
        horizontal |= atoms[i] == session->atoms.maximized_horz;
        vertical |= atoms[i] == session->atoms.maximized_vert;
    }
    XFree(value);
    if (horizontal && vertical)
        state |= MAXIMIZED;
    return state;
}

static Atom
window_type(Session *session, Window window)
{
    unsigned long count;
    unsigned char *value = read_property(session, window, session->atoms.type,
                                         XA_ATOM, 32, 32, &count, NULL);
    if (!value)
        return session->atoms.normal;
    Atom result = count ? ((Atom *) value)[0] : session->atoms.normal;
    XFree(value);
    return result;
}

static void
send_request(Session *session, Window window, Atom type, long first, long second)
{
    XEvent event = {
        .xclient = {
            .type = ClientMessage,
            .display = session->xdisplay,
            .window = window,
            .message_type = type,
            .format = 32,
            .data.l = { first, second, 0, 0, 0 },
        },
    };
    XSendEvent(session->xdisplay, session->root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &event);
}

static Client *
find_client(Session *session, Window xid)
{
    for (guint i = 0; i < session->clients->len; ++i) {
        Client *client = g_ptr_array_index(session->clients, i);
        if (client->xid == xid)
            return client;
    }
    return NULL;
}

static gboolean
is_desktop_or_panel(Session *session, const Client *client)
{
    return client->type == session->atoms.desktop_type || client->type == session->atoms.dock;
}

static gboolean
is_application(Session *session, const Client *client)
{
    return client->type == session->atoms.normal && !(client->state & SKIP_PAGER) && !client->parent;
}

static void
refresh_parent(Session *session, Client *client)
{
    Window parent = None;
    gdk_x11_display_error_trap_push(session->display);
    XGetTransientForHint(session->xdisplay, client->xid, &parent);
    gdk_x11_display_error_trap_pop_ignored(session->display);
    client->parent = parent != session->root && parent != client->xid ? parent : None;
}

static gboolean
window_updates_ready(gpointer data)
{
    Session *session = data;
    session->placement_delay = 0;
    schedule(session);
    return G_SOURCE_REMOVE;
}

static void
settle_window_updates(Session *session)
{
    if (!session->placement_delay)
        session->placement_delay = g_timeout_add(WINDOW_SETTLE_MS, window_updates_ready, session);
}

static void
clear_deferred_restore(Client *client)
{
    g_clear_handle_id(&client->restore_delay, g_source_remove);
    client->restore_deferred = FALSE;
}

static void
free_client(gpointer data)
{
    Client *client = data;
    clear_deferred_restore(client);
    g_free(client);
}

static gboolean
recheck_after_map(gpointer data)
{
    Client *client = data;
    Session *session = client->session;
    client->restore_delay = 0;
    client->restore_deferred = FALSE;
    client->state = window_state(session, client->xid);
    schedule(session);
    return G_SOURCE_REMOVE;
}

static void
observe_window_visibility(Session *session, const XEvent *event)
{
    Window window = event->type == UnmapNotify ? event->xunmap.window : event->xmap.window;
    if (event->xany.window != window || event->xany.send_event)
        return;
    Client *client = find_client(session, window);
    if (!client)
        return;

    if (event->type == UnmapNotify) {
        client->unmapped_at = g_get_monotonic_time();
        g_clear_handle_id(&client->restore_delay, g_source_remove);
    } else {
        client->unmapped_at = 0;
        if (client->restore_deferred && !client->restore_delay)
            client->restore_delay = g_timeout_add(VISIBILITY_SETTLE_MS, recheck_after_map, client);
    }
}

static gboolean
is_temporary_state_atom(const Session *session, Atom atom)
{
    return (session->fullscreen && atom == session->atoms.fullscreen) ||
           atom == session->atoms.maximized_horz || atom == session->atoms.maximized_vert;
}

static void
observe_state_request(Session *session, const XClientMessageEvent *event)
{
    if (event->message_type != session->atoms.state || event->format != 32)
        return;
    long action = event->data.l[0];
    if (action != NET_WM_STATE_REMOVE && action != NET_WM_STATE_TOGGLE)
        return;
    if (!is_temporary_state_atom(session, event->data.l[1]) &&
        !is_temporary_state_atom(session, event->data.l[2]))
        return;

    /* Honor an explicit restore request even while the window is hidden. */
    Client *client = find_client(session, event->window);
    if (client) {
        client->unmapped_at = 0;
        if (client->restore_deferred) {
            clear_deferred_restore(client);
            settle_window_updates(session);
        }
    }
}

static Client *
track_window(Session *session, Window xid)
{
    Client *client = g_new0(Client, 1);
    client->session = session;
    client->xid = xid;
    client->placed = !session->initialized;
    XWindowAttributes attributes;
    gdk_x11_display_error_trap_push(session->display);
    if (XGetWindowAttributes(session->xdisplay, xid, &attributes))
        XSelectInput(session->xdisplay, xid,
                     attributes.your_event_mask | PropertyChangeMask | StructureNotifyMask);
    gdk_x11_display_error_trap_pop_ignored(session->display);
    client->type = window_type(session, xid);
    client->state = window_state(session, xid);
    refresh_parent(session, client);
    g_ptr_array_add(session->clients, client);
    /* The client list can change before Xfwm4 finishes its FocusIn round trip. */
    if (session->initialized && (is_application(session, client) || client->parent))
        settle_window_updates(session);
    return client;
}

static GArray *
snapshot(Session *session, guint current)
{
    unsigned long count;
    gboolean missing;
    unsigned char *value = read_property(session, session->root, session->atoms.clients,
                                         XA_WINDOW, 32, 65536, &count, &missing);
    if (!value && !missing)
        return NULL;
    GArray *windows = g_array_sized_new(FALSE, FALSE, sizeof(SpaceWindow), count);
    Window *ordered = (Window *) value;
    /* Xfwm4 can publish a managed window before it appears in the stacking list. */
    for (unsigned long i = 0; i < count; ++i) {
        Client *client = find_client(session, ordered[i]);
        if (!client)
            client = track_window(session, ordered[i]);
        client->listed = TRUE;
        gboolean application = is_application(session, client);
        gint workspace = is_desktop_or_panel(session, client) ? -1 : window_workspace(session, client->xid);
        if (client->restore_deferred &&
            (!application || !client->temporary || workspace < 0 ||
             (workspace == (gint) current && !client->restore_delay)))
            clear_deferred_restore(client);
        SpaceWindow row = {
            .xid = client->xid,
            .parent = client->parent,
            .workspace = workspace,
            .new_window = application && !client->placed,
            .temporary_mode = application && ((client->state & TEMPORARY_MODE) || client->restore_deferred),
            .return_to = client->return_to,
            .temporary = client->temporary,
        };
        g_array_append_val(windows, row);
    }
    for (guint i = session->clients->len; i > 0; --i) {
        Client *client = g_ptr_array_index(session->clients, i - 1);
        if (client->listed)
            client->listed = FALSE;
        else
            g_ptr_array_remove_index_fast(session->clients, i - 1);
    }
    if (value)
        XFree(value);
    return windows;
}

static void
clear_plan(Session *session)
{
    if (session->deadline) {
        g_source_remove(session->deadline);
        session->deadline = 0;
    }
    g_clear_pointer(&session->plan, space_plan_free);
    session->phase = IDLE;
}

static void
resync(Session *session, guint count)
{
    clear_plan(session);
    space_order_reset(session->order, count, &session->next_id);
    for (guint i = 0; i < session->clients->len; ++i) {
        Client *client = g_ptr_array_index(session->clients, i);
        clear_deferred_restore(client);
        client->unmapped_at = 0;
        client->placed = TRUE;
        client->return_to = 0;
        client->temporary = 0;
    }
    if (session->stopping)
        g_main_loop_quit(session->loop);
}

static gboolean
reply_timed_out(gpointer data)
{
    Session *session = data;
    session->deadline = 0;
    Phase waiting_for = session->phase;
    reconcile(session);
    if (session->phase == waiting_for && !session->deadline) {
        guint count = read_number(session, session->root, session->atoms.number, XA_CARDINAL, 0);
        g_warning("Xfwm4 did not confirm a workspace operation; keeping the observed layout");
        resync(session, count <= MAX_WORKSPACES ? count : 0);
    }
    return G_SOURCE_REMOVE;
}

static void
wait_for(Session *session, Phase phase)
{
    session->phase = phase;
    if (session->deadline)
        g_source_remove(session->deadline);
    session->deadline = g_timeout_add(REPLY_TIMEOUT_MS, reply_timed_out, session);
    XFlush(session->xdisplay);
}

static void
commit_plan(Session *session, guint count)
{
    SpacePlan *plan = session->plan;
    gboolean changed = session->phase != IDLE;
    for (guint i = 0; i < plan->placements->len; ++i) {
        const SpacePlacement *placement = &g_array_index(plan->placements, SpacePlacement, i);
        Client *client = find_client(session, placement->xid);
        if (client) {
            client->placed = placement->to >= 0 || client->placed;
            client->return_to = placement->return_to;
            client->temporary = placement->temporary;
        }
    }
    g_array_unref(session->order);
    session->order = g_array_ref(plan->order);
    space_order_resize(session->order, count, &session->next_id);
    clear_plan(session);
    if (session->stopping)
        g_main_loop_quit(session->loop);
    else if (changed)
        schedule(session);
}

static gboolean
tail_is_empty(Session *session, guint keep)
{
    unsigned long count;
    gboolean missing;
    unsigned char *value = read_property(session, session->root, session->atoms.clients,
                                         XA_WINDOW, 32, 65536, &count, &missing);
    /* Xfwm4 removes the client-list property when its last window closes. */
    if (!value)
        return missing;
    Window *windows = (Window *) value;
    gboolean empty = TRUE;
    for (unsigned long i = 0; i < count; ++i) {
        Client *client = find_client(session, windows[i]);
        if (client && is_desktop_or_panel(session, client))
            continue;
        if (window_workspace(session, windows[i]) >= (gint) keep) {
            empty = FALSE;
            break;
        }
    }
    XFree(value);
    return empty;
}

static void
finish_moves(Session *session, guint count, guint current, gboolean followed)
{
    SpacePlan *plan = session->plan;
    if (followed && current == (guint) plan->active && plan->restore_focus &&
        find_client(session, plan->restore_focus)) {
        /* Xfwm4 treats a pager request with timestamp zero as an app request. */
        send_request(session, plan->restore_focus, session->atoms.active, 2, session->event_time);
    }
    if (count > plan->order->len && tail_is_empty(session, plan->order->len)) {
        send_request(session, session->root, session->atoms.number, plan->order->len, 0);
        wait_for(session, SHRINKING);
    } else {
        XFlush(session->xdisplay);
        commit_plan(session, count);
    }
}

static gboolean
moves_confirmed(Session *session)
{
    SpacePlan *plan = session->plan;
    for (guint i = 0; i < plan->placements->len; ++i) {
        const SpacePlacement *placement = &g_array_index(plan->placements, SpacePlacement, i);
        if (placement->to < 0 || !find_client(session, placement->xid))
            continue;
        gint found = window_workspace(session, placement->xid);
        if (found >= 0 && found != placement->to)
            return FALSE;
    }
    return TRUE;
}

static void
after_moves(Session *session, guint count, guint current)
{
    gboolean follow = current == session->current_before_move;
    if (follow && current != (guint) session->plan->active) {
        send_request(session, session->root, session->atoms.current,
                     session->plan->active, CurrentTime);
        wait_for(session, SWITCHING);
    } else {
        finish_moves(session, count, current, follow);
    }
}

static void
request_moves(Session *session, guint count, guint current)
{
    SpacePlan *plan = session->plan;
    if (current != session->current_before_move ||
        (plan->restore_focus && plan->restore_focus != focused_window(session))) {
        /* Focus or the selected desktop changed while Xfwm4 was growing the row. */
        plan->active = (gint) MIN(current, plan->order->len - 1);
        plan->restore_focus = None;
        if (current < session->order->len) {
            SpaceId id = g_array_index(session->order, SpaceId, current);
            for (guint i = 0; i < plan->order->len; ++i) {
                if (g_array_index(plan->order, SpaceId, i) == id) {
                    plan->active = (gint) i;
                    break;
                }
            }
        }
    }
    session->count_before_move = count;
    session->current_before_move = current;

    /* Validate every source before sending a batch, so an external move is never replayed. */
    g_autoptr(GPtrArray) moves = g_ptr_array_new();
    for (guint i = 0; i < plan->placements->len; ++i) {
        SpacePlacement *placement = &g_array_index(plan->placements, SpacePlacement, i);
        if (placement->to < 0 || !find_client(session, placement->xid))
            continue;
        gint found = window_workspace(session, placement->xid);
        if (found < 0 || found == placement->to)
            continue;
        if (found != placement->from) {
            clear_plan(session);
            if (session->stopping)
                g_main_loop_quit(session->loop);
            else
                schedule(session);
            return;
        }
        g_ptr_array_add(moves, placement);
    }
    for (guint i = 0; i < moves->len; ++i) {
        const SpacePlacement *placement = g_ptr_array_index(moves, i);
        send_request(session, placement->xid, session->atoms.desktop, placement->to, 2);
    }
    if (moves->len) {
        wait_for(session, MOVING);
    } else {
        after_moves(session, count, current);
    }
}

static gboolean
is_xfwm4(Session *session, Window manager)
{
    unsigned long length;
    unsigned char *name = read_property(session, manager, session->atoms.wm_name,
                                        session->atoms.utf8, 8, 64, &length, NULL);
    gboolean known = name && length == 5 && g_ascii_strncasecmp((char *) name, "Xfwm4", 5) == 0;
    if (name)
        XFree(name);
    return known;
}

static gboolean
reconcile(gpointer data)
{
    Session *session = data;
    if (session->scheduled) {
        g_source_remove(session->scheduled);
        session->scheduled = 0;
    }
    Window manager = read_number(session, session->root, session->atoms.wm_check, XA_WINDOW, None);
    if (!manager)
        return G_SOURCE_REMOVE;
    if (manager != session->manager) {
        if (!is_xfwm4(session, manager) || session->manager) {
            g_warning("This daemon requires a stable Xfwm4 session");
            session->status = 1;
            g_main_loop_quit(session->loop);
            return G_SOURCE_REMOVE;
        }
        session->manager = manager;
    }

    guint count = read_number(session, session->root, session->atoms.number, XA_CARDINAL, 0);
    guint current = read_number(session, session->root, session->atoms.current, XA_CARDINAL, 0);
    if (!count || count > MAX_WORKSPACES || current >= count)
        return G_SOURCE_REMOVE;

    if ((session->phase == MOVING || session->phase == SWITCHING) && count != session->count_before_move) {
        resync(session, count);
        schedule(session);
        return G_SOURCE_REMOVE;
    }
    switch (session->phase) {
    case GROWING:
        if (count >= session->plan->order->len)
            request_moves(session, count, current);
        return G_SOURCE_REMOVE;
    case MOVING:
        if (moves_confirmed(session))
            after_moves(session, count, current);
        return G_SOURCE_REMOVE;
    case SWITCHING:
        if (current == (guint) session->plan->active)
            finish_moves(session, count, current, TRUE);
        return G_SOURCE_REMOVE;
    case SHRINKING:
        if (count == session->plan->order->len)
            commit_plan(session, count);
        return G_SOURCE_REMOVE;
    case IDLE:
        break;
    }

    if (session->placement_delay)
        return G_SOURCE_REMOVE;
    g_autoptr(GArray) windows = snapshot(session, current);
    if (!windows || session->placement_delay)
        return G_SOURCE_REMOVE;
    if (!session->initialized) {
        space_order_reset(session->order, count, &session->next_id);
        session->initialized = TRUE;
        g_message("Managing Xfwm4 workspaces");
    } else {
        space_order_resize(session->order, count, &session->next_id);
    }

    session->plan = space_plan_new(session->order, windows, current, focused_window(session),
                                   &session->next_id);
    session->current_before_move = current;
    if (session->plan->order->len > count) {
        if (session->plan->order->len > MAX_WORKSPACES) {
            g_warning("Workspace limit reached");
            resync(session, count);
        } else {
            send_request(session, session->root, session->atoms.number, session->plan->order->len, 0);
            wait_for(session, GROWING);
        }
    } else {
        request_moves(session, count, current);
    }
    return G_SOURCE_REMOVE;
}

static gboolean
reconcile_idle(gpointer data)
{
    Session *session = data;
    session->scheduled = 0;
    return reconcile(data);
}

static void
schedule(Session *session)
{
    if (!session->scheduled && (!session->stopping || session->plan))
        session->scheduled = g_idle_add_full(G_PRIORITY_LOW, reconcile_idle, session, NULL);
}

static GdkFilterReturn
xevent_filter(GdkXEvent *raw, GdkEvent *event, gpointer data)
{
    Session *session = data;
    XEvent *xevent = raw;
    (void) event;
    if (xevent->type == SelectionClear && xevent->xselectionclear.window == session->owner) {
        g_main_loop_quit(session->loop);
    } else if (xevent->type == MapNotify || xevent->type == UnmapNotify) {
        observe_window_visibility(session, xevent);
    } else if (xevent->type == ClientMessage) {
        observe_state_request(session, &xevent->xclient);
    } else if (xevent->type == PropertyNotify) {
        const XPropertyEvent *property = &xevent->xproperty;
        session->event_time = property->time;
        if (property->window == session->root) {
            if (property->atom == session->atoms.number || property->atom == session->atoms.wm_check ||
                property->atom == session->atoms.clients ||
                (session->plan && property->atom == session->atoms.current))
                schedule(session);
        } else if (property->atom == XA_WM_TRANSIENT_FOR) {
            Client *client = find_client(session, property->window);
            if (client) {
                refresh_parent(session, client);
                schedule(session);
            }
        } else if (property->atom == session->atoms.type) {
            Client *client = find_client(session, property->window);
            if (client) {
                client->type = window_type(session, client->xid);
                schedule(session);
            }
        } else if (property->atom == session->atoms.state) {
            Client *client = find_client(session, property->window);
            if (client) {
                guint state = window_state(session, client->xid);
                guint changed = state ^ client->state;
                if (state & TEMPORARY_MODE) {
                    clear_deferred_restore(client);
                } else if ((changed & TEMPORARY_MODE) && client->unmapped_at &&
                           g_get_monotonic_time() - client->unmapped_at <=
                               VISIBILITY_SETTLE_MS * G_TIME_SPAN_MILLISECOND) {
                    /* A hidden client can clear its state until it is mapped again. */
                    client->restore_deferred = TRUE;
                }
                client->state = state;
                /* Xfwm4 can publish maximize and fullscreen changes separately. */
                if (changed & TEMPORARY_MODE)
                    settle_window_updates(session);
                if (changed & SKIP_PAGER)
                    schedule(session);
            }
        } else if (property->atom == session->atoms.desktop) {
            Client *client = find_client(session, property->window);
            if (session->plan || (client && (client->temporary || (client->state & TEMPORARY_MODE))))
                schedule(session);
        }
    }
    return GDK_FILTER_CONTINUE;
}

static gboolean
stop(gpointer data)
{
    Session *session = data;
    session->stopping = TRUE;
    if (!session->plan)
        g_main_loop_quit(session->loop);
    return G_SOURCE_CONTINUE;
}

static Atoms
intern_atoms(Display *display, int screen)
{
    g_autofree gchar *selection = g_strdup_printf("_XFCE_SPACES_S%d", screen);
    return (Atoms) {
        .number = XInternAtom(display, "_NET_NUMBER_OF_DESKTOPS", False),
        .current = XInternAtom(display, "_NET_CURRENT_DESKTOP", False),
        .active = XInternAtom(display, "_NET_ACTIVE_WINDOW", False),
        .clients = XInternAtom(display, "_NET_CLIENT_LIST", False),
        .desktop = XInternAtom(display, "_NET_WM_DESKTOP", False),
        .state = XInternAtom(display, "_NET_WM_STATE", False),
        .fullscreen = XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False),
        .maximized_horz = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_HORZ", False),
        .maximized_vert = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", False),
        .skip_pager = XInternAtom(display, "_NET_WM_STATE_SKIP_PAGER", False),
        .type = XInternAtom(display, "_NET_WM_WINDOW_TYPE", False),
        .normal = XInternAtom(display, "_NET_WM_WINDOW_TYPE_NORMAL", False),
        .dock = XInternAtom(display, "_NET_WM_WINDOW_TYPE_DOCK", False),
        .desktop_type = XInternAtom(display, "_NET_WM_WINDOW_TYPE_DESKTOP", False),
        .wm_check = XInternAtom(display, "_NET_SUPPORTING_WM_CHECK", False),
        .wm_name = XInternAtom(display, "_NET_WM_NAME", False),
        .utf8 = XInternAtom(display, "UTF8_STRING", False),
        .owner = XInternAtom(display, selection, False),
    };
}

static gboolean
claim_selection(Session *session)
{
    /* Keep the ownership check and acquisition atomic across concurrent starts. */
    XGrabServer(session->xdisplay);
    if (XGetSelectionOwner(session->xdisplay, session->atoms.owner) == None) {
        session->owner = XCreateSimpleWindow(session->xdisplay, session->root, 0, 0, 1, 1, 0, 0, 0);
        XSetSelectionOwner(session->xdisplay, session->atoms.owner, session->owner, CurrentTime);
    }
    XUngrabServer(session->xdisplay);
    XFlush(session->xdisplay);
    return session->owner != None;
}

static gboolean
read_config(const gchar *path, gboolean optional, gboolean *fullscreen, GError **error)
{
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_autoptr(GError) load_error = NULL;
    if (!g_key_file_load_from_file(config, path, G_KEY_FILE_NONE, &load_error)) {
        if (optional && g_error_matches(load_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            return TRUE;
        g_propagate_error(error, g_steal_pointer(&load_error));
        return FALSE;
    }
    if (g_key_file_has_key(config, "workspaces", "fullscreen", NULL)) {
        gboolean enabled = g_key_file_get_boolean(config, "workspaces", "fullscreen", &load_error);
        if (load_error) {
            g_propagate_error(error, g_steal_pointer(&load_error));
            return FALSE;
        }
        *fullscreen = enabled;
    }
    return TRUE;
}

int
main(int argc, char **argv)
{
    gboolean check = FALSE;
    gboolean version = FALSE;
    g_autofree gchar *config_path = NULL;
    g_autoptr(GError) error = NULL;
    GOptionEntry options[] = {
        { "check", 0, 0, G_OPTION_ARG_NONE, &check, "Check the configuration and Xfwm4 session", NULL },
        { "config", 0, 0, G_OPTION_ARG_FILENAME, &config_path, "Use the specified configuration", "FILE" },
        { "version", 0, 0, G_OPTION_ARG_NONE, &version, "Print the version", NULL },
        { NULL, 0, 0, 0, NULL, NULL, NULL },
    };
    g_autoptr(GOptionContext) context = g_option_context_new("- dynamic workspaces for Xfwm4");
    g_option_context_add_main_entries(context, options, NULL);
    if (!g_option_context_parse(context, &argc, &argv, &error) || argc != 1) {
        g_printerr("xfce-spaces: %s\n", error ? error->message : "unexpected positional argument");
        return 1;
    }
    if (version) {
        g_print("xfce-spaces 0.1.6\n");
        return 0;
    }
    gboolean optional_config = !config_path;
    if (!config_path)
        config_path = g_build_filename(g_get_user_config_dir(), "xfce-spaces", "config.ini", NULL);
    Session session = { .fullscreen = TRUE };
    if (!read_config(config_path, optional_config, &session.fullscreen, &error)) {
        g_printerr("xfce-spaces: %s: %s\n", config_path, error->message);
        return 1;
    }
    gdk_set_allowed_backends("x11");
    if (!gdk_init_check(NULL, NULL) || !GDK_IS_X11_DISPLAY(gdk_display_get_default())) {
        g_printerr("xfce-spaces: could not connect to an X11 display\n");
        return 1;
    }

    session.display = gdk_display_get_default();
    session.xdisplay = gdk_x11_display_get_xdisplay(session.display);
    int screen_number = DefaultScreen(session.xdisplay);
    session.root = RootWindow(session.xdisplay, screen_number);
    session.atoms = intern_atoms(session.xdisplay, screen_number);

    Window manager = read_number(&session, session.root, session.atoms.wm_check, XA_WINDOW, None);
    if ((manager && !is_xfwm4(&session, manager)) || (!manager && check)) {
        g_printerr("xfce-spaces: Xfwm4 is not running on this X11 screen\n");
        return 1;
    }
    if (check) {
        g_print("Xfwm4 / X11. Fullscreen workspaces: %s.\n", session.fullscreen ? "on" : "off");
        return 0;
    }
    if (!claim_selection(&session)) {
        g_message("xfce-spaces is already running on this X11 screen");
        return 0;
    }

    session.loop = g_main_loop_new(NULL, FALSE);
    session.clients = g_ptr_array_new_with_free_func(free_client);
    session.order = g_array_new(FALSE, FALSE, sizeof(SpaceId));
    XWindowAttributes root_attributes;
    XGetWindowAttributes(session.xdisplay, session.root, &root_attributes);
    XSelectInput(session.xdisplay, session.root,
                 root_attributes.your_event_mask | PropertyChangeMask | SubstructureNotifyMask);
    gdk_window_add_filter(NULL, xevent_filter, &session);

    guint sigint = g_unix_signal_add(SIGINT, stop, &session);
    guint sigterm = g_unix_signal_add(SIGTERM, stop, &session);
    schedule(&session);
    g_main_loop_run(session.loop);

    g_source_remove(sigint);
    g_source_remove(sigterm);
    if (session.scheduled)
        g_source_remove(session.scheduled);
    if (session.placement_delay)
        g_source_remove(session.placement_delay);
    clear_plan(&session);
    gdk_window_remove_filter(NULL, xevent_filter, &session);
    g_ptr_array_unref(session.clients);
    g_array_unref(session.order);
    g_main_loop_unref(session.loop);
    XDestroyWindow(session.xdisplay, session.owner);
    XFlush(session.xdisplay);
    return session.status;
}
