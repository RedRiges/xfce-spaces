"""Exercise workspace moves against Xfwm4 in a disposable X11 session."""

import os
import subprocess
import tempfile
import time

from Xlib import X, Xatom, display
from Xlib.protocol.event import ClientMessage


connection = display.Display()
root = connection.screen().root


def atom(name):
    return connection.intern_atom(name)


def property_values(window, name):
    prop = window.get_full_property(atom(name), X.AnyPropertyType)
    return prop.value if prop is not None else ()


def first(window, name):
    return next(iter(property_values(window, name)), None)


def desktops():
    return first(root, "_NET_NUMBER_OF_DESKTOPS"), first(root, "_NET_CURRENT_DESKTOP")


def workspace(window):
    return first(window, "_NET_WM_DESKTOP")


def wait(label, condition):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if condition():
            print(label, flush=True)
            return
        time.sleep(0.02)
    clients = [connection.create_resource_object("window", xid)
               for xid in property_values(root, "_NET_CLIENT_LIST")]
    managed = [(window.get_wm_name(), workspace(window),
                [connection.get_atom_name(value) for value in property_values(window, "_NET_WM_STATE")])
               for window in clients]
    raise AssertionError(f"{label}: workspaces={desktops()}, windows={managed}")


def request(window, name, *values):
    data = list(values) + [0] * (5 - len(values))
    event = ClientMessage(window=window, client_type=atom(name), data=(32, data))
    root.send_event(event, event_mask=X.SubstructureRedirectMask | X.SubstructureNotifyMask)
    connection.flush()


def open_window(name):
    screen = connection.screen()
    window = root.create_window(
        10, 15, 350, 220, 0, screen.root_depth,
        X.InputOutput, X.CopyFromParent, background_pixel=screen.white_pixel,
    )
    window.set_wm_name(name)
    window.set_wm_class(name, name)
    window.set_wm_hints(flags=1, input=1)
    window.change_property(atom("_NET_WM_WINDOW_TYPE"), Xatom.ATOM, 32, [
        atom("_NET_WM_WINDOW_TYPE_NORMAL"),
    ])
    window.map()
    connection.flush()
    return window


def exercise_without_stacking(window):
    wait("Daemon ready for a window missing from the stacking list", lambda: desktops() == (2, 0))
    request(window, "_NET_WM_STATE", 1, atom("_NET_WM_STATE_MAXIMIZED_HORZ"),
            atom("_NET_WM_STATE_MAXIMIZED_VERT"))
    wait("Managed window is isolated even without a stacking list",
         lambda: desktops() == (3, 2) and workspace(window) == 2)
    window.destroy()
    connection.flush()
    wait("Closing the window removes its temporary desktop",
         lambda: desktops()[0] == 2 and not property_values(root, "_NET_CLIENT_LIST"))


def exercise_state_loss_on_unmap():
    request(root, "_NET_CURRENT_DESKTOP", 0)
    wait("Ready to test fullscreen state loss", lambda: desktops() == (2, 0))
    window = open_window("Fullscreen client that clears its state on unmap")
    wait("Fullscreen test window has focus",
         lambda: workspace(window) == 0 and first(root, "_NET_ACTIVE_WINDOW") == window.id)
    state = atom("_NET_WM_STATE")
    fullscreen = atom("_NET_WM_STATE_FULLSCREEN")
    request(window, "_NET_WM_STATE", 1, fullscreen)
    wait("Fullscreen test window has its own workspace",
         lambda: desktops() == (3, 2) and workspace(window) == 2
         and window.get_attributes().map_state == X.IsViewable)

    request(root, "_NET_CURRENT_DESKTOP", 0)
    wait("Fullscreen window is hidden by the workspace switch",
         lambda: desktops() == (3, 0) and window.get_attributes().map_state == X.IsUnmapped)
    # Emulate an X11 client that rewrites the hint once the window is unmapped.
    window.change_property(state, Xatom.ATOM, 32, [])
    connection.sync()
    time.sleep(0.4)
    assert fullscreen not in property_values(window, "_NET_WM_STATE")
    assert desktops() == (3, 0) and workspace(window) == 2
    assert window.id in property_values(root, "_NET_CLIENT_LIST")

    request(root, "_NET_CURRENT_DESKTOP", 2)
    wait("The same temporary workspace can be revisited",
         lambda: desktops() == (3, 2) and window.get_attributes().map_state == X.IsViewable
         and fullscreen in property_values(window, "_NET_WM_STATE"))

    request(window, "_NET_WM_STATE", 0, fullscreen)
    wait("Exiting fullscreen returns the window to its original workspace",
         lambda: desktops() == (2, 0) and workspace(window) == 0)
    window.destroy()
    connection.flush()


def exercise_already_enlarged(maximized, fullscreen, normal):
    wait("Two windows enlarged before startup receive separate temporary desktops",
         lambda: desktops()[0] == 4 and {workspace(maximized), workspace(fullscreen)} == {2, 3}
         and workspace(normal) == 0)
    request(root, "_NET_CURRENT_DESKTOP", 0)
    wait("First permanent desktop remains available", lambda: desktops() == (4, 0))
    new_app = open_window("Ordinary window during fullscreen use")
    wait("An ordinary window shares the permanent desktop",
         lambda: workspace(new_app) == 0 and first(root, "_NET_ACTIVE_WINDOW") == new_app.id)
    time.sleep(0.15)
    assert desktops() == (4, 0) and {workspace(maximized), workspace(fullscreen)} == {2, 3}

    request(maximized, "_NET_WM_STATE", 0, atom("_NET_WM_STATE_MAXIMIZED_HORZ"),
            atom("_NET_WM_STATE_MAXIMIZED_VERT"))
    request(fullscreen, "_NET_WM_STATE", 0, atom("_NET_WM_STATE_FULLSCREEN"))
    wait("The windows return to their original desktop and both temporary desktops disappear",
         lambda: desktops() == (2, 0) and workspace(maximized) == workspace(fullscreen) == 0)
    for window in (maximized, fullscreen, new_app):
        window.destroy()
    connection.flush()
    wait("Only the normal startup window remains",
         lambda: tuple(property_values(root, "_NET_CLIENT_LIST")) == (normal.id,))


def exercise():
    wait("Two permanent desktops at startup", lambda: desktops()[0] == 2)
    request(root, "_NET_CURRENT_DESKTOP", 0)
    wait("First desktop selected", lambda: desktops() == (2, 0))
    first_app = open_window("First")
    second_app = open_window("Second")
    wait("New applications share the current desktop",
         lambda: workspace(first_app) == workspace(second_app) == 0
         and first(root, "_NET_ACTIVE_WINDOW") == second_app.id)
    request(root, "_NET_CURRENT_DESKTOP", 1)
    wait("Second desktop selected", lambda: desktops() == (2, 1))
    second_desk_app = open_window("Second desk app")
    browser = open_window("Browser")
    wait("New window opens on the second desktop",
         lambda: workspace(browser) == workspace(second_desk_app) == 1
         and first(root, "_NET_ACTIVE_WINDOW") == browser.id)

    vert = atom("_NET_WM_STATE_MAXIMIZED_VERT")
    horz = atom("_NET_WM_STATE_MAXIMIZED_HORZ")
    fullscreen = atom("_NET_WM_STATE_FULLSCREEN")
    request(browser, "_NET_WM_STATE", 1, vert)
    wait("Single-axis maximization applied",
         lambda: vert in property_values(browser, "_NET_WM_STATE"))
    time.sleep(0.15)
    assert desktops() == (2, 1) and workspace(browser) == 1

    request(browser, "_NET_WM_STATE", 0, vert)
    request(browser, "_NET_WM_STATE", 1, horz, vert)
    wait("Both maximization flags applied",
         lambda: {horz, vert}.issubset(property_values(browser, "_NET_WM_STATE")))
    wait("Full maximization moves the window after both permanent desktops",
         lambda: desktops() == (3, 2) and workspace(browser) == 2
         and first(root, "_NET_ACTIVE_WINDOW") == browser.id)
    assert workspace(first_app) == workspace(second_app) == 0

    # This is the workspace move that the Xfce miniature pager sends on drop.
    request(browser, "_NET_WM_DESKTOP", 1, 2)
    wait("Drop inserts the temporary desktop between the two permanent desktops",
         lambda: desktops() == (3, 1) and workspace(browser) == 1
         and workspace(second_desk_app) == 2 and workspace(first_app) == 0)

    request(browser, "_NET_WM_STATE", 1, fullscreen)
    wait("Fullscreen applied to the maximized window",
         lambda: fullscreen in property_values(browser, "_NET_WM_STATE"))
    time.sleep(0.15)
    assert desktops() == (3, 1) and workspace(browser) == 1

    request(root, "_NET_CURRENT_DESKTOP", 0)
    wait("First desktop selected while browser remains enlarged", lambda: desktops() == (3, 0))
    request(browser, "_NET_WM_STATE", 0, fullscreen)
    request(browser, "_NET_WM_STATE", 0, horz, vert)
    wait("Restore returns the browser to its original desktop without switching",
         lambda: desktops() == (2, 0) and workspace(browser) == workspace(second_desk_app) == 1)

    request(first_app, "_NET_WM_STATE", 1, fullscreen)
    wait("Fullscreen alone creates a new temporary desktop at the right end",
         lambda: desktops()[0] == 3 and workspace(first_app) == 2)

    for window in (first_app, second_app, second_desk_app, browser):
        window.destroy()
    connection.flush()
    wait("Two desktops remain after closing all windows",
         lambda: desktops()[0] == 2 and not property_values(root, "_NET_CLIENT_LIST"))


with tempfile.TemporaryFile() as log:
    manager = subprocess.Popen(
        ["xfwm4", "--compositor=off", "--sm-client-disable"], stdout=log, stderr=log,
    )
    daemon = None
    try:
        wait("Xfwm4 ready", lambda: first(root, "_NET_SUPPORTING_WM_CHECK"))
        request(root, "_NET_NUMBER_OF_DESKTOPS", 4)
        wait("Xfwm4 starts with four desktops", lambda: desktops()[0] == 4)
        request(root, "_NET_CURRENT_DESKTOP", 0)
        wait("First desktop selected", lambda: desktops()[1] == 0)
        maximized = open_window("Already maximized at startup")
        fullscreen = open_window("Already fullscreen at startup")
        wait("Both startup windows are managed on the same desktop",
             lambda: workspace(maximized) == workspace(fullscreen) == 0)
        horz = atom("_NET_WM_STATE_MAXIMIZED_HORZ")
        vert = atom("_NET_WM_STATE_MAXIMIZED_VERT")
        fullscreen_state = atom("_NET_WM_STATE_FULLSCREEN")
        request(maximized, "_NET_WM_STATE", 1, horz, vert)
        request(fullscreen, "_NET_WM_STATE", 1, fullscreen_state)
        wait("The windows are enlarged before the daemon starts",
             lambda: {horz, vert}.issubset(property_values(maximized, "_NET_WM_STATE"))
             and fullscreen_state in property_values(fullscreen, "_NET_WM_STATE"))
        # Xfwm4 may focus an existing fullscreen window over the next one we map.
        request(root, "_NET_CURRENT_DESKTOP", 1)
        wait("Second desktop selected for the normal startup window", lambda: desktops()[1] == 1)
        unstacked = open_window("Managed window without a stacking entry")
        wait("Window present in the managed list",
             lambda: unstacked.id in property_values(root, "_NET_CLIENT_LIST")
             and first(root, "_NET_ACTIVE_WINDOW") == unstacked.id)
        request(unstacked, "_NET_WM_DESKTOP", 0, 2)
        wait("Normal startup window joins the enlarged windows",
             lambda: workspace(unstacked) == 0)
        root.delete_property(atom("_NET_CLIENT_LIST_STACKING"))
        connection.sync()
        daemon = subprocess.Popen(
            ["./xfce-spaces"], stdout=log, stderr=log,
            env={**os.environ, "G_DEBUG": "fatal-warnings"},
        )
        exercise_already_enlarged(maximized, fullscreen, unstacked)
        exercise_without_stacking(unstacked)
        exercise()
        exercise_state_loss_on_unmap()
    except Exception:
        log.seek(0)
        print(log.read().decode(errors="replace"), flush=True)
        raise
    finally:
        for process in (daemon, manager):
            if process is not None and process.poll() is None:
                process.terminate()
                process.wait(timeout=8)
