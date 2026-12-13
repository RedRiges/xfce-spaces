#include "session.h"

#include <X11/Xatom.h>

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
    Window parent = transient_parent(session, client->xid);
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
    /* A previous window's deadline may be just about to expire. */
    g_clear_handle_id(&session->placement_delay, g_source_remove);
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
    watch_window(session, xid);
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
snapshot(Session *session)
{
    unsigned long count;
    gboolean missing;
    unsigned char *value = read_property(session, session->root, session->atoms.clients,
                                         XA_WINDOW, 32, 65536, &count, &missing);
    if (!value) {
        if (!missing)
            return NULL;
        count = 0; /* Xfwm4 removes the property when the last window closes. */
    }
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
        /* Even on the selected desktop a minimized client can still be unmapped. */
        if (client->restore_deferred && (!application || !client->temporary || workspace < 0))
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
record_moves(Session *session)
{
    SpacePlan *plan = session->plan;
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
}

static void
resync(Session *session, guint count)
{
    /* A lost switch or shrink acknowledgement does not undo confirmed moves. */
    if (session->phase == SWITCHING || session->phase == SHRINKING) {
        record_moves(session);
    } else if (session->phase == MOVING) {
        /* Preserve the original home of windows entering isolation, even if
         * only part of the batch completed or a reply arrives late. */
        GArray *placements = session->plan->placements;
        for (guint i = 0; i < placements->len; ++i) {
            const SpacePlacement *p = &g_array_index(placements, SpacePlacement, i);
            Client *client = find_client(session, p->xid);
            if (client && p->temporary && !client->temporary)
                client->return_to = p->return_to;
        }
    }
    if (count)
        space_order_resize(session->order, count, &session->next_id);
    clear_plan(session);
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
    flush_requests(session);
}

static void
commit_plan(Session *session, guint count)
{
    gboolean changed = session->phase != IDLE;
    record_moves(session);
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
        flush_requests(session);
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
            SpaceId id = g_array_index(session->order, Space, current).id;
            for (guint i = 0; i < plan->order->len; ++i) {
                if (g_array_index(plan->order, Space, i).id == id) {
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
    g_autoptr(GArray) windows = snapshot(session);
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

gboolean
session_check_manager(Session *session, gboolean required)
{
    Window manager = read_number(session, session->root, session->atoms.wm_check, XA_WINDOW, None);
    return manager ? is_xfwm4(session, manager) : !required;
}

void
session_start(Session *session)
{
    session->loop = g_main_loop_new(NULL, FALSE);
    session->clients = g_ptr_array_new_with_free_func(free_client);
    session->order = g_array_new(FALSE, FALSE, sizeof(Space));
    schedule(session);
}

void
session_clear(Session *session)
{
    g_clear_handle_id(&session->scheduled, g_source_remove);
    g_clear_handle_id(&session->placement_delay, g_source_remove);
    clear_plan(session);
    g_ptr_array_unref(session->clients);
    g_array_unref(session->order);
    g_main_loop_unref(session->loop);
}

void
session_handle_event(Session *session, const XEvent *xevent)
{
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
            /* The first _NET_WM_DESKTOP can arrive after the initial snapshot. */
            if (session->plan || (client && (!client->placed || client->temporary ||
                                             (client->state & TEMPORARY_MODE))))
                schedule(session);
        }
    }
}
