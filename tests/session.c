/* Drive the real session and GLib sources with a small in-memory X11 transport. */
#include "session.h"

#include <stdlib.h>
#include <string.h>

enum { OWNER = 1, APP, ROOT, MANAGER };
enum { WM_CHECK = 100, NUMBER, CURRENT, ACTIVE, CLIENTS, DESKTOP, STATE, TYPE,
       NORMAL, FULLSCREEN, HORZ, VERT, SKIP, DOCK, BACKGROUND };

typedef struct {
    Session session;
    Window clients[2];
    guint count;
    gulong number, current, active;
    gint desktop[3];
    Atom state[3];
    guint requests;
    Window target;
    Atom property;
    long value;
} Fixture;

unsigned char *
read_property(Session *session, Window window, Atom property, Atom type,
              int format, long length, unsigned long *items, gboolean *missing)
{
    Fixture *wm = (Fixture *) session;
    gulong value = 0;
    const gulong *values = &value;
    const Atom maximized[] = { HORZ, VERT };
    (void) type;
    g_assert_cmpint(format, ==, 32);
    *items = 1;
    switch (property) {
    case WM_CHECK: value = MANAGER; break;
    case NUMBER: value = wm->number; break;
    case CURRENT: value = wm->current; break;
    case ACTIVE: value = wm->active; break;
    case CLIENTS:
        *items = wm->count;
        values = wm->clients;
        break;
    case TYPE: value = NORMAL; break;
    case DESKTOP:
        if (wm->desktop[window] < 0)
            *items = 0;
        else
            value = wm->desktop[window];
        break;
    case STATE:
        if (wm->state[window] == HORZ) {
            values = maximized;
            *items = 2;
        } else if (wm->state[window]) {
            value = wm->state[window];
        } else {
            *items = 0;
        }
        break;
    default: g_assert_not_reached();
    }
    if (missing)
        *missing = !*items;
    if (!*items)
        return NULL;
    g_assert_cmpuint(*items, <=, (gulong) length);
    size_t bytes = *items * sizeof(*values);
    return memcpy(malloc(bytes), values, bytes);
}

void
watch_window(Session *session, Window xid)
{
    (void) session;
    (void) xid;
}

Window
transient_parent(Session *session, Window xid)
{
    (void) session;
    (void) xid;
    return None;
}

void
flush_requests(Session *session)
{
    (void) session;
}

void
send_request(Session *session, Window window, Atom property, long value, long second)
{
    Fixture *wm = (Fixture *) session;
    (void) second;
    wm->requests++;
    wm->target = window;
    wm->property = property;
    wm->value = value;
}

static void
expect_request(Fixture *wm, Window target, Atom property, long value)
{
    g_assert_cmpuint(wm->requests, ==, 1);
    g_assert_cmpuint(wm->target, ==, target);
    g_assert_cmpuint(wm->property, ==, property);
    g_assert_cmpint(wm->value, ==, value);
    wm->requests = 0;
}

static void
notify(Fixture *wm, Window window, Atom atom)
{
    XEvent event = { .xproperty = { .type = PropertyNotify, .window = window, .atom = atom } };
    session_handle_event(&wm->session, &event);
}

static void
drain(void)
{
    while (g_main_context_iteration(NULL, FALSE))
        ;
}

/* Make a deadline due without sleeping or depending on scheduler latency. */
static GSource *
source(guint id)
{
    g_assert_cmpuint(id, !=, 0);
    GSource *timer = g_main_context_find_source_by_id(NULL, id);
    g_assert_nonnull(timer);
    return timer;
}

static void
fire(guint id)
{
    g_source_set_ready_time(source(id), 0);
    drain();
}

static void
setup(Fixture *wm, gconstpointer data)
{
    (void) data;
    wm->session = (Session) {
        .root = ROOT, .manager = MANAGER, .fullscreen = TRUE,
        .atoms = {
            .wm_check = WM_CHECK, .number = NUMBER, .current = CURRENT, .active = ACTIVE,
            .clients = CLIENTS, .desktop = DESKTOP, .state = STATE, .type = TYPE,
            .normal = NORMAL, .fullscreen = FULLSCREEN, .maximized_horz = HORZ,
            .maximized_vert = VERT, .skip_pager = SKIP, .dock = DOCK, .desktop_type = BACKGROUND,
        },
    };
    wm->number = 2;
    wm->active = OWNER;
    wm->clients[wm->count++] = OWNER;
    wm->state[OWNER] = FULLSCREEN;
    session_start(&wm->session);
    drain();
    expect_request(wm, ROOT, NUMBER, 3);
    wm->number = 3;
    notify(wm, ROOT, NUMBER);
    drain();
    expect_request(wm, OWNER, DESKTOP, 2);
    wm->desktop[OWNER] = 2;
    notify(wm, OWNER, DESKTOP);
    drain();
    expect_request(wm, ROOT, CURRENT, 2);
    wm->current = 2;
    notify(wm, ROOT, CURRENT);
    drain();
    expect_request(wm, OWNER, ACTIVE, 2);
    g_assert_cmpint(wm->session.phase, ==, IDLE);
}

static void
teardown(Fixture *wm, gconstpointer data)
{
    (void) data;
    session_clear(&wm->session);
}

static void
open_app(Fixture *wm, gint desktop)
{
    wm->clients[wm->count++] = APP;
    wm->desktop[APP] = desktop;
    notify(wm, ROOT, CLIENTS);
    drain();
}

static void
expire_reply(Fixture *wm)
{
    g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*did not confirm*");
    fire(wm->session.deadline);
    g_test_assert_expected_messages();
    g_assert_cmpint(wm->session.phase, ==, IDLE);
    g_assert_cmpuint(wm->requests, ==, 0);
}

static void
timeout_keeps_origin(Fixture *wm, gconstpointer data)
{
    (void) data;
    open_app(wm, 2);
    fire(wm->session.placement_delay);
    expect_request(wm, APP, DESKTOP, 0);
    expire_reply(wm);
    /* The unrelated app eventually closes. Restore the original owner. */
    wm->count = 1;
    notify(wm, ROOT, CLIENTS);
    wm->state[OWNER] = None;
    notify(wm, OWNER, STATE);
    fire(wm->session.placement_delay);
    expect_request(wm, OWNER, DESKTOP, 0);
}

static void
timeout_during_isolation(Fixture *wm, gconstpointer data)
{
    Phase phase = GPOINTER_TO_INT(data);
    wm->current = 0;
    wm->active = APP;
    wm->state[APP] = FULLSCREEN;
    open_app(wm, 0);
    fire(wm->session.placement_delay);
    expect_request(wm, ROOT, NUMBER, 4);
    wm->number = 4;
    notify(wm, ROOT, NUMBER);
    drain();
    expect_request(wm, APP, DESKTOP, 3);

    if (phase == MOVING)
        expire_reply(wm);
    wm->desktop[APP] = 3;
    notify(wm, APP, DESKTOP);
    drain();
    if (phase == SWITCHING) {
        expect_request(wm, ROOT, CURRENT, 3);
        expire_reply(wm);
    }

    wm->state[APP] = None;
    notify(wm, APP, STATE);
    fire(wm->session.placement_delay);
    expect_request(wm, APP, DESKTOP, 0);
}

static void
mode_switch_restarts_timer(Fixture *wm, gconstpointer data)
{
    (void) data;
    SpaceId original = g_array_index(wm->session.order, Space, 2).id;
    open_app(wm, 0);
    g_source_set_ready_time(source(wm->session.placement_delay), 0);
    wm->state[OWNER] = None;
    notify(wm, OWNER, STATE);
    g_assert_cmpint(g_source_get_ready_time(source(wm->session.placement_delay)), >, 0);
    wm->state[OWNER] = HORZ;
    notify(wm, OWNER, STATE);
    fire(wm->session.placement_delay);
    g_assert_cmpuint(wm->requests, ==, 0);
    g_assert_cmpuint(wm->session.order->len, ==, 3);
    g_assert_cmpuint(g_array_index(wm->session.order, Space, 2).id, ==, original);
}

static void
owner_closes_during_open(Fixture *wm, gconstpointer data)
{
    (void) data;
    open_app(wm, 2);
    wm->clients[0] = APP;
    wm->active = APP;
    wm->count = 1;
    notify(wm, ROOT, CLIENTS);
    fire(wm->session.placement_delay);
    expect_request(wm, APP, DESKTOP, 0);
    wm->desktop[APP] = 0;
    notify(wm, APP, DESKTOP);
    drain();
    expect_request(wm, ROOT, CURRENT, 0);
}

static void
hidden_on_current_desktop(Fixture *wm, gconstpointer data)
{
    (void) data;
    XEvent unmap = { .xunmap = { .type = UnmapNotify, .event = OWNER, .window = OWNER } };
    session_handle_event(&wm->session, &unmap);
    wm->state[OWNER] = None;
    notify(wm, OWNER, STATE);
    fire(wm->session.placement_delay);
    g_assert_cmpuint(wm->requests, ==, 0);

    /* A deliberate restore while hidden must still take effect. */
    XEvent restore = { .xclient = { .type = ClientMessage, .window = OWNER,
        .message_type = STATE, .format = 32, .data.l = { 0, FULLSCREEN } } };
    session_handle_event(&wm->session, &restore);
    fire(wm->session.placement_delay);
    expect_request(wm, OWNER, DESKTOP, 0);
}

static void
late_desktop(Fixture *wm, gconstpointer data)
{
    (void) data;
    open_app(wm, -1);
    fire(wm->session.placement_delay);
    g_assert_cmpuint(wm->requests, ==, 0);
    wm->desktop[APP] = 2;
    notify(wm, APP, DESKTOP);
    drain();
    expect_request(wm, APP, DESKTOP, 0);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add("/session/timeout", Fixture, NULL, setup, timeout_keeps_origin, teardown);
    g_test_add("/session/late-move", Fixture, GINT_TO_POINTER(MOVING),
               setup, timeout_during_isolation, teardown);
    g_test_add("/session/timeout-switching", Fixture, GINT_TO_POINTER(SWITCHING),
               setup, timeout_during_isolation, teardown);
    g_test_add("/session/mode-switch", Fixture, NULL, setup, mode_switch_restarts_timer, teardown);
    g_test_add("/session/owner-closes", Fixture, NULL, setup, owner_closes_during_open, teardown);
    g_test_add("/session/hidden", Fixture, NULL, setup, hidden_on_current_desktop, teardown);
    g_test_add("/session/late-desktop", Fixture, NULL, setup, late_desktop, teardown);
    return g_test_run();
}
