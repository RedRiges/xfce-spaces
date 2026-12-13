#include "session.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <gdk/gdkx.h>
#include <glib-unix.h>
#include <signal.h>

unsigned char *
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

void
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

void
flush_requests(Session *session)
{
    XFlush(session->xdisplay);
}

Window
transient_parent(Session *session, Window xid)
{
    Window parent = None;
    gdk_x11_display_error_trap_push(session->display);
    XGetTransientForHint(session->xdisplay, xid, &parent);
    gdk_x11_display_error_trap_pop_ignored(session->display);
    return parent;
}

void
watch_window(Session *session, Window xid)
{
    XWindowAttributes attributes;
    gdk_x11_display_error_trap_push(session->display);
    if (XGetWindowAttributes(session->xdisplay, xid, &attributes))
        XSelectInput(session->xdisplay, xid,
                     attributes.your_event_mask | PropertyChangeMask | StructureNotifyMask);
    gdk_x11_display_error_trap_pop_ignored(session->display);
}

static GdkFilterReturn
xevent_filter(GdkXEvent *raw, GdkEvent *event, gpointer data)
{
    (void) event;
    session_handle_event(data, raw);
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
        g_print("xfce-spaces 0.1.7\n");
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

    if (!session_check_manager(&session, check)) {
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

    session_start(&session);
    XWindowAttributes root_attributes;
    XGetWindowAttributes(session.xdisplay, session.root, &root_attributes);
    XSelectInput(session.xdisplay, session.root,
                 root_attributes.your_event_mask | PropertyChangeMask | SubstructureNotifyMask);
    gdk_window_add_filter(NULL, xevent_filter, &session);

    guint sigint = g_unix_signal_add(SIGINT, stop, &session);
    guint sigterm = g_unix_signal_add(SIGTERM, stop, &session);
    g_main_loop_run(session.loop);

    g_source_remove(sigint);
    g_source_remove(sigterm);
    gdk_window_remove_filter(NULL, xevent_filter, &session);
    session_clear(&session);
    XDestroyWindow(session.xdisplay, session.owner);
    XFlush(session.xdisplay);
    return session.status;
}
