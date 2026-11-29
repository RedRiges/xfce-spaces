#include "layout.h"

typedef struct {
    const SpaceWindow *window;
    SpaceId target;
    SpaceId return_to;
    SpaceId temporary;
} Destination;

static gint
index_of(const GArray *order, SpaceId id)
{
    for (guint i = 0; i < order->len; ++i) {
        if (g_array_index(order, SpaceId, i) == id)
            return (gint) i;
    }
    return -1;
}

static SpaceId
space_at(const GArray *order, gint index)
{
    if (index < 0 || (guint) index >= order->len)
        return 0;
    return g_array_index(order, SpaceId, index);
}

void
space_order_resize(GArray *order, guint count, SpaceId *next_id)
{
    if (order->len > count)
        g_array_set_size(order, count);
    while (order->len < count) {
        SpaceId id = ++*next_id;
        g_array_append_val(order, id);
    }
}

static gboolean
is_permanent(const GArray *order, SpaceId id)
{
    for (guint i = 0; i < PERMANENT_WORKSPACES; ++i) {
        if (space_at(order, (gint) i) == id)
            return TRUE;
    }
    return FALSE;
}

static SpaceId
permanent_home(const GArray *order, GHashTable *origins, SpaceId workspace)
{
    if (is_permanent(order, workspace))
        return workspace;
    SpaceId origin = GPOINTER_TO_UINT(g_hash_table_lookup(origins, GUINT_TO_POINTER(workspace)));
    return origin ? origin : space_at(order, PERMANENT_WORKSPACES - 1);
}

static void
place_transients(GArray *destinations)
{
    g_autoptr(GHashTable) by_xid = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        g_hash_table_insert(by_xid, GSIZE_TO_POINTER(destination->window->xid), destination);
    }
    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        if (!destination->target || !destination->window->parent)
            continue;

        const Destination *parent = destination;
        for (guint depth = 0; depth < destinations->len && parent->window->parent; ++depth) {
            const Destination *next = g_hash_table_lookup(
                by_xid, GSIZE_TO_POINTER(parent->window->parent));
            if (!next || !next->target)
                break;
            parent = next;
        }
        if (!parent->window->parent)
            destination->target = parent->target;
    }
}

SpacePlan *
space_plan_new(const GArray *order, const GArray *windows, guint current, gulong focused,
               SpaceId *next_id)
{
    g_assert(current < order->len);
    SpacePlan *plan = g_new0(SpacePlan, 1);
    plan->order = g_array_sized_new(FALSE, FALSE, sizeof(SpaceId), order->len);
    g_array_append_vals(plan->order, order->data, order->len);
    if (plan->order->len < PERMANENT_WORKSPACES)
        space_order_resize(plan->order, PERMANENT_WORKSPACES, next_id);
    plan->placements = g_array_sized_new(FALSE, FALSE, sizeof(SpacePlacement), windows->len);
    g_autoptr(GArray) destinations = g_array_sized_new(FALSE, FALSE, sizeof(Destination), windows->len);
    g_autoptr(GHashTable) origins = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_autoptr(GHashTable) temporary_spaces = g_hash_table_new(g_direct_hash, g_direct_equal);
    SpaceId current_id = space_at(order, (gint) current);
    SpaceId active_id = current_id;
    SpaceId return_from_active = 0;

    for (guint i = 0; i < windows->len; ++i) {
        const SpaceWindow *window = &g_array_index(windows, SpaceWindow, i);
        if (index_of(order, window->temporary) >= PERMANENT_WORKSPACES &&
            is_permanent(plan->order, window->return_to))
            g_hash_table_insert(origins, GUINT_TO_POINTER(window->temporary),
                                GUINT_TO_POINTER(window->return_to));
    }
    SpaceId current_home = permanent_home(plan->order, origins, current_id);

    for (guint i = 0; i < windows->len; ++i) {
        const SpaceWindow *window = &g_array_index(windows, SpaceWindow, i);
        Destination destination = {
            .window = window,
            .target = space_at(order, window->workspace),
        };
        if (destination.target) {
            if (window->place_on_current)
                destination.target = current_home;
            if (is_permanent(plan->order, window->return_to))
                destination.target = window->return_to;

            if (window->temporary_mode) {
                destination.return_to = permanent_home(plan->order, origins, destination.target);
                destination.temporary = window->temporary;
                if (!g_hash_table_contains(origins, GUINT_TO_POINTER(destination.temporary))) {
                    destination.temporary = ++*next_id;
                    g_array_append_val(plan->order, destination.temporary);
                }
                destination.target = destination.temporary;
                g_hash_table_add(temporary_spaces, GUINT_TO_POINTER(destination.temporary));
            }
        }
        g_array_append_val(destinations, destination);
    }

    /* Keep the first two X11 desktop numbers invariant and compact only the tail. */
    for (guint i = plan->order->len; i > PERMANENT_WORKSPACES; --i) {
        SpaceId id = space_at(plan->order, (gint) i - 1);
        if (!g_hash_table_contains(temporary_spaces, GUINT_TO_POINTER(id)))
            g_array_remove_index(plan->order, i - 1);
    }
    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        if (destination->target && index_of(plan->order, destination->target) < 0)
            destination->target = permanent_home(plan->order, origins, destination->target);
    }
    place_transients(destinations);

    for (guint i = 0; i < destinations->len; ++i) {
        const Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        if (destination->target && window->workspace == (gint) current) {
            if (window->xid == focused)
                active_id = destination->target;
            if (window->temporary == current_id && !window->temporary_mode)
                return_from_active = destination->target;
        }
    }

    plan->active = index_of(plan->order, return_from_active ? return_from_active : active_id);
    if (plan->active < 0)
        plan->active = index_of(plan->order, current_home);
    for (guint i = 0; i < destinations->len; ++i) {
        const Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        SpacePlacement placement = {
            .xid = window->xid,
            .from = window->workspace,
            .to = index_of(plan->order, destination->target),
            .return_to = destination->return_to,
            .temporary = destination->temporary,
        };
        if (window->xid == focused && placement.from == (gint) current &&
            placement.to == plan->active && placement.from != placement.to)
            plan->restore_focus = window->xid;
        g_array_append_val(plan->placements, placement);
    }
    return plan;
}

void
space_plan_free(SpacePlan *plan)
{
    g_array_unref(plan->order);
    g_array_unref(plan->placements);
    g_free(plan);
}
