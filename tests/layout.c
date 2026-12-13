#include "layout.h"

static SpacePlan *
plan(const GArray *order, SpaceId *next, const SpaceWindow *windows, guint count,
     guint current, gulong focused)
{
    g_autoptr(GArray) rows = g_array_sized_new(FALSE, FALSE, sizeof(SpaceWindow), count);
    if (count)
        g_array_append_vals(rows, windows, count);
    return space_plan_new(order, rows, current, focused, next);
}

static GArray *
order_new(guint count, SpaceId *next)
{
    GArray *order = g_array_new(FALSE, FALSE, sizeof(Space));
    space_order_reset(order, count, next);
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
assert_permanent_order(const SpacePlan *result, const GArray *before)
{
    for (guint i = 0; i < PERMANENT_WORKSPACES; ++i)
        g_assert_cmpuint(g_array_index(result->order, Space, i).id, ==,
                         g_array_index(before, Space, i).id);
}

static void
empty_session_has_two_desktops(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(1, &next);
    SpacePlan *result = plan(order, &next, NULL, 0, 0, 0);
    g_assert_cmpuint(result->order->len, ==, 2);
    g_assert_cmpint(result->active, ==, 0);

    SpacePlan *settled = plan(result->order, &next, NULL, 0, 1, 0);
    g_assert_cmpuint(settled->order->len, ==, 2);
    g_assert_cmpint(settled->active, ==, 1);
    assert_permanent_order(settled, result->order);
    space_plan_free(settled);
    space_plan_free(result);
}

static void
new_windows_share_current_desktop(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(2, &next);
    const SpaceWindow windows[] = {
        { .xid = 1, .workspace = 0 },
        { .xid = 2, .workspace = 1 },
        { .xid = 3, .workspace = 1, .new_window = TRUE },
        { .xid = 4, .workspace = 1, .new_window = TRUE },
        { .xid = 5, .workspace = 0, .parent = 2 },
        { .xid = 6, .workspace = 0, .new_window = TRUE },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 1, 2);
    g_assert_cmpuint(result->order->len, ==, 2);
    assert_permanent_order(result, order);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 1);
    assert_placement(result, 2, 1);
    assert_placement(result, 3, 1);
    assert_placement(result, 4, 1);
    assert_placement(result, 5, 0);
    g_assert_cmpint(result->active, ==, 1);
    space_plan_free(result);
}

static void
temporary_mode_round_trip(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(2, &next);
    SpaceWindow windows[] = {
        { .xid = 10, .workspace = 0, .temporary_mode = TRUE },
        { .xid = 11, .workspace = 1 },
        { .xid = 12, .workspace = 0, .parent = 10 },
    };
    SpacePlan *entered = plan(order, &next, windows, G_N_ELEMENTS(windows), 0, 10);
    g_assert_cmpuint(entered->order->len, ==, 3);
    assert_permanent_order(entered, order);
    g_assert_cmpint(entered->active, ==, 2);
    g_assert_cmpuint(entered->restore_focus, ==, 10);
    assert_placement(entered, 0, 2);
    assert_placement(entered, 1, 1);
    assert_placement(entered, 2, 2);
    SpacePlacement enlarged = placement(entered, 0);
    g_assert_cmpuint(enlarged.return_to, ==, g_array_index(order, Space, 0).id);

    windows[0].workspace = 2;
    windows[0].return_to = enlarged.return_to;
    windows[0].temporary = enlarged.temporary;
    windows[2].workspace = 2;
    SpacePlan *still_enlarged = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 2, 10);
    g_assert_cmpuint(still_enlarged->order->len, ==, 3);
    g_assert_cmpuint(placement(still_enlarged, 0).temporary, ==, enlarged.temporary);
    space_plan_free(still_enlarged);

    windows[0].temporary_mode = FALSE;
    SpacePlan *restored = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 2, 10);
    SpacePlan *background = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 1, 11);
    g_assert_cmpuint(restored->order->len, ==, 2);
    assert_permanent_order(restored, order);
    assert_placement(restored, 0, 0);
    assert_placement(restored, 2, 0);
    g_assert_cmpint(restored->active, ==, 0);
    g_assert_cmpint(background->active, ==, 1);
    g_assert_cmpuint(background->restore_focus, ==, 0);
    g_assert_cmpuint(placement(restored, 0).temporary, ==, 0);
    space_plan_free(background);
    space_plan_free(restored);
    space_plan_free(entered);
}

static void
open_while_on_temporary_desktop(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(2, &next);
    const SpaceWindow owner = { .xid = 20, .workspace = 0, .temporary_mode = TRUE };
    SpacePlan *entered = plan(order, &next, &owner, 1, 0, 20);
    SpacePlacement enlarged = placement(entered, 0);
    const SpaceWindow windows[] = {
        { .xid = 20, .workspace = 2, .temporary_mode = TRUE,
          .return_to = enlarged.return_to, .temporary = enlarged.temporary },
        { .xid = 21, .workspace = 2, .new_window = TRUE },
        { .xid = 22, .workspace = 2 },
    };
    SpacePlan *result = plan(entered->order, &next, windows, G_N_ELEMENTS(windows), 2, 21);
    g_assert_cmpuint(result->order->len, ==, 3);
    assert_permanent_order(result, order);
    assert_placement(result, 0, 2);
    assert_placement(result, 1, 0);
    assert_placement(result, 2, 2);
    g_assert_cmpint(result->active, ==, 0);
    g_assert_cmpuint(result->restore_focus, ==, 21);
    space_plan_free(result);
    space_plan_free(entered);
}

static void
reorder_and_restore_temporary_desktop(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(3, &next);
    SpaceWindow windows[] = {
        { .xid = 30, .workspace = 0 },
        { .xid = 31, .workspace = 1 },
        { .xid = 32, .workspace = 1, .temporary_mode = TRUE, .return_to = 2, .temporary = 3 },
        { .xid = 33, .workspace = 2, .parent = 32 },
    };
    SpacePlan *reordered = plan(order, &next, windows, G_N_ELEMENTS(windows), 2, 0);
    g_assert_cmpuint(reordered->order->len, ==, 3);
    g_assert_cmpuint(g_array_index(reordered->order, Space, 1).id, ==, 3);
    g_assert_cmpuint(g_array_index(reordered->order, Space, 2).id, ==, 2);
    g_assert_cmpint(reordered->active, ==, 1);
    assert_placement(reordered, 0, 0);
    assert_placement(reordered, 1, 2);
    assert_placement(reordered, 2, 1);
    assert_placement(reordered, 3, 1);

    windows[1].workspace = 2;
    windows[3].workspace = 1;
    windows[0].temporary_mode = TRUE;
    SpacePlan *appended = plan(reordered->order, &next, windows, G_N_ELEMENTS(windows), 0, 30);
    g_assert_cmpuint(appended->order->len, ==, 4);
    assert_placement(appended, 0, 3);
    assert_placement(appended, 1, 2);
    assert_placement(appended, 2, 1);
    space_plan_free(appended);

    windows[0].temporary_mode = FALSE;
    windows[2].temporary_mode = FALSE;
    SpacePlan *restored = plan(reordered->order, &next, windows, G_N_ELEMENTS(windows), 1, 32);
    g_assert_cmpuint(restored->order->len, ==, 2);
    assert_permanent_order(restored, order);
    g_assert_cmpint(restored->active, ==, 1);
    assert_placement(restored, 0, 0);
    assert_placement(restored, 1, 1);
    assert_placement(restored, 2, 1);
    assert_placement(restored, 3, 1);
    space_plan_free(restored);
    space_plan_free(reordered);
}

static void
compact_only_temporary_desktops(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(4, &next);
    const SpaceWindow windows[] = {
        { .xid = 2, .workspace = 0 },
        { .xid = 4, .workspace = 3, .temporary_mode = TRUE, .return_to = 2, .temporary = 4 },
        { .xid = 5, .workspace = -1 },
    };
    /* The owner of the third desktop has closed. */
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 3, 4);
    g_assert_cmpuint(result->order->len, ==, 3);
    assert_permanent_order(result, order);
    g_assert_cmpuint(g_array_index(result->order, Space, 2).id, ==, 4);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 2);
    assert_placement(result, 2, -1);
    g_assert_cmpint(result->active, ==, 2);
    g_assert_cmpuint(result->restore_focus, ==, 4);
    space_plan_free(result);
}

static void
retain_windows_on_extra_desktops_at_startup(void)
{
    SpaceId next = 0;
    g_autoptr(GArray) order = order_new(4, &next);
    const SpaceWindow windows[] = {
        { .xid = 1, .workspace = 0 },
        { .xid = 2, .workspace = 2 },
        { .xid = 3, .workspace = 3 },
    };
    SpacePlan *result = plan(order, &next, windows, G_N_ELEMENTS(windows), 3, 3);
    g_assert_cmpuint(result->order->len, ==, 2);
    assert_permanent_order(result, order);
    assert_placement(result, 0, 0);
    assert_placement(result, 1, 1);
    assert_placement(result, 2, 1);
    g_assert_cmpint(result->active, ==, 1);
    g_assert_cmpuint(result->restore_focus, ==, 3);
    space_plan_free(result);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/layout/empty-session", empty_session_has_two_desktops);
    g_test_add_func("/layout/new-windows-share-current", new_windows_share_current_desktop);
    g_test_add_func("/layout/temporary-mode-round-trip", temporary_mode_round_trip);
    g_test_add_func("/layout/open-while-temporary", open_while_on_temporary_desktop);
    g_test_add_func("/layout/reorder-and-restore", reorder_and_restore_temporary_desktop);
    g_test_add_func("/layout/compact-temporary-desktops", compact_only_temporary_desktops);
    g_test_add_func("/layout/startup-with-extra-desktops", retain_windows_on_extra_desktops_at_startup);
    return g_test_run();
}
