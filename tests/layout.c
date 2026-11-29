#include "layout.h"

static SpacePlan *
plan(const GArray *order, SpaceId *next, const SpaceWindow *windows, guint count,
     guint current, gulong focused, gboolean preserve_empty)
{
    g_autoptr(GArray) rows = g_array_sized_new(FALSE, FALSE, sizeof(SpaceWindow), count);
    if (count)
        g_array_append_vals(rows, windows, count);
    return space_plan_new(order, rows, current, focused, preserve_empty, next);
}

static GArray *
order_new(guint count, SpaceId *next)
{
    GArray *order = g_array_new(FALSE, FALSE, sizeof(SpaceId));
    space_order_resize(order, count, next);
    return order;
}

static SpacePlacement
placement(const SpacePlan *result, guint index)
{
    return g_array_index(result->placements, SpacePlacement, index);
}

static void
assert_placement(const SpacePlan *result, guint index, gint expected)
{
    g_assert_cmpint(placement(result, index).to, ==, expected);
}

static void
firefox_profiles(void)
{
    g_autofree gchar *work = space_application_key("firefox", "Navigator", 100, 4);
    g_autofree gchar *work_new = space_application_key("Firefox", "Navigator", 100, 5);
    g_autofree gchar *personal = space_application_key("firefox", "Navigator", 101, 6);
    g_assert_cmpstr(work, ==, work_new);
    g_assert_cmpstr(work, !=, personal);

    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(1, &next);
    SpaceWindow windows[] = {
        { .xid = 4, .workspace = 0, .application = work },
        { .xid = 5, .workspace = 0, .application = work_new, .needs_placement = TRUE },
        { .xid = 6, .workspace = 0, .application = personal, .needs_placement = TRUE },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 0, 6, FALSE);
    g_assert_cmpuint(result->order->len, ==, 2);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 0);
    assert_placement(result, 2, 1);
    g_assert_cmpint(result->active, ==, 1);
    g_assert_cmpuint(result->restore_focus, ==, 6);
    space_plan_free(result);
}

static void
background_window_and_dialog(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(1, &next);
    const SpaceWindow windows[] = {
        { .xid = 1, .workspace = 0, .application = "terminal" },
        { .xid = 3, .workspace = 0, .parent = 4, .needs_placement = TRUE },
        { .xid = 4, .workspace = 0, .parent = 2, .needs_placement = TRUE },
        { .xid = 2, .workspace = 0, .application = "editor", .needs_placement = TRUE },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 0, 1, FALSE);
    g_assert_cmpuint(result->order->len, ==, 2);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 1);
    assert_placement(result, 2, 1);
    assert_placement(result, 3, 1);
    g_assert_cmpint(result->active, ==, 0);
    g_assert_cmpuint(result->restore_focus, ==, 0);
    space_plan_free(result);
}

static void
fullscreen_round_trip(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(3, &next);
    SpaceWindow windows[] = {
        { .xid = 10, .workspace = 0, .application = "terminal" },
        { .xid = 11, .workspace = 1, .application = "firefox", .fullscreen = TRUE },
        { .xid = 12, .workspace = 2, .application = "editor" },
    };
    SpacePlan *entered = plan(order, &next, windows, G_N_ELEMENTS(windows), 1, 11, FALSE);
    g_assert_cmpuint(entered->order->len, ==, 4);
    g_assert_cmpint(entered->active, ==, 2);
    assert_placement(entered, 1, 2);
    assert_placement(entered, 2, 3);
    SpacePlacement video = placement(entered, 1);
    g_assert_cmpuint(video.return_to, ==, g_array_index(order, SpaceId, 1));
    g_assert_cmpuint(video.temporary, ==, g_array_index(entered->order, SpaceId, 2));

    windows[1].workspace = 2;
    windows[1].return_to = video.return_to;
    windows[1].temporary = video.temporary;
    windows[1].fullscreen = FALSE;
    windows[2].workspace = 3;
    SpacePlan *exited = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 2, 11, FALSE);
    SpacePlan *background = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 3, 12, FALSE);
    g_assert_cmpuint(exited->order->len, ==, 3);
    g_assert_cmpint(exited->active, ==, 1);
    g_assert_cmpint(background->active, ==, 2);
    g_assert_cmpuint(background->restore_focus, ==, 12);
    assert_placement(exited, 1, 1);
    assert_placement(exited, 2, 2);
    g_assert_cmpuint(placement(exited, 1).temporary, ==, 0);
    for (guint i = 0; i < order->len; ++i)
        g_assert_cmpuint(g_array_index(exited->order, SpaceId, i), ==, g_array_index(order, SpaceId, i));
    space_plan_free(background);
    space_plan_free(exited);
    space_plan_free(entered);
}

static void
same_app_while_fullscreen(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(2, &next);
    SpaceWindow windows[] = {
        { .xid = 20, .workspace = 1, .application = "firefox", .fullscreen = TRUE,
          .return_to = 1, .temporary = 2 },
        { .xid = 21, .workspace = 1, .application = "firefox", .needs_placement = TRUE },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 1, 21, FALSE);
    g_assert_cmpuint(result->order->len, ==, 2);
    assert_placement(result, 0, 1);
    assert_placement(result, 1, 0);
    g_assert_cmpint(result->active, ==, 0);
    space_plan_free(result);

    windows[1].fullscreen = TRUE;
    result = plan(order, &next, windows, G_N_ELEMENTS(windows), 1, 21, FALSE);
    g_assert_cmpuint(result->order->len, ==, 3);
    assert_placement(result, 0, 1);
    assert_placement(result, 1, 2);
    g_assert_cmpuint(placement(result, 1).return_to, ==, 1);
    space_plan_free(result);
}

static void
compact_after_closing(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(3, &next);
    const SpaceWindow windows[] = {
        { .xid = 1, .workspace = 0, .application = "first" },
        { .xid = 3, .workspace = 2, .application = "last" },
        { .xid = 4, .workspace = -1 },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 1, 0, FALSE);
    g_assert_cmpuint(result->order->len, ==, 2);
    g_assert_cmpuint(g_array_index(result->order, SpaceId, 1), ==, 3);
    g_assert_cmpint(result->active, ==, 0);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 1);
    assert_placement(result, 2, -1);
    space_plan_free(result);
}

static void
startup_and_empty_session(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(4, &next);
    SpaceWindow browser = { .xid = 1, .workspace = 1, .application = "browser" };
    SpacePlan *result = plan(order, &next, &browser, 1, 1, 1, TRUE);
    g_assert_cmpuint(result->order->len, ==, 4);
    assert_placement(result, 0, 1);
    space_plan_free(result);

    result = plan(order, &next, NULL, 0, 1, 0, FALSE);
    g_assert_cmpuint(result->order->len, ==, 1);
    g_assert_cmpuint(g_array_index(result->order, SpaceId, 0), ==, 2);
    SpacePlan *empty = result;
    browser.workspace = 0;
    browser.needs_placement = TRUE;
    result = plan(empty->order, &next, &browser, 1, 0, 1, FALSE);
    g_assert_cmpuint(result->order->len, ==, 1);
    assert_placement(result, 0, 0);
    space_plan_free(result);
    space_plan_free(empty);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/layout/firefox-profiles", firefox_profiles);
    g_test_add_func("/layout/background-and-transients", background_window_and_dialog);
    g_test_add_func("/layout/fullscreen-round-trip", fullscreen_round_trip);
    g_test_add_func("/layout/same-app-while-fullscreen", same_app_while_fullscreen);
    g_test_add_func("/layout/close-and-compact", compact_after_closing);
    g_test_add_func("/layout/startup-and-empty", startup_and_empty_session);
    return g_test_run();
}
