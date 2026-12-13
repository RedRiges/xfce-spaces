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
        if (g_array_index(order, Space, i).id == id)
            return (gint) i;
    }
    return -1;
}

static SpaceId
space_at(const GArray *order, gint index)
{
    if (index < 0 || (guint) index >= order->len)
        return 0;
    return g_array_index(order, Space, index).id;
}

void
space_order_resize(GArray *order, guint count, SpaceId *next_id)
{
    if (order->len > count)
        g_array_set_size(order, count);
    while (order->len < count) {
        Space extra = { ++*next_id, PERMANENT_WORKSPACES };
        g_array_append_val(order, extra);
    }
}

void
space_order_reset(GArray *order, guint count, SpaceId *next_id)
{
    g_array_set_size(order, 0);
    for (SpaceId id = 1; id <= MIN(count, PERMANENT_WORKSPACES); ++id) {
        Space permanent = { id, id };
        g_array_append_val(order, permanent);
    }
    *next_id = MAX(*next_id, PERMANENT_WORKSPACES);
    space_order_resize(order, count, next_id);
}

static gboolean
is_permanent(SpaceId id)
{
    return id > 0 && id <= PERMANENT_WORKSPACES;
}

static SpaceId
permanent_home(const GArray *order, SpaceId workspace)
{
    if (is_permanent(workspace))
        return workspace;
    gint index = index_of(order, workspace);
    return index >= 0 ? g_array_index(order, Space, index).home : PERMANENT_WORKSPACES;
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
    plan->order = g_array_sized_new(FALSE, FALSE, sizeof(Space), order->len);
    g_array_append_vals(plan->order, order->data, order->len);
    for (SpaceId id = 1; id <= PERMANENT_WORKSPACES; ++id) {
        if (index_of(order, id) < 0) {
            Space permanent = { id, id };
            g_array_append_val(plan->order, permanent);
        }
    }
    plan->placements = g_array_sized_new(FALSE, FALSE, sizeof(SpacePlacement), windows->len);
    g_autoptr(GArray) destinations = g_array_sized_new(FALSE, FALSE, sizeof(Destination), windows->len);
    g_autoptr(GHashTable) temporary_spaces = g_hash_table_new(g_direct_hash, g_direct_equal);
    SpaceId current_id = space_at(order, (gint) current);
    SpaceId active_id = current_id;
    SpaceId return_from_active = 0;

    SpaceId current_home = permanent_home(order, current_id);

    for (guint i = 0; i < windows->len; ++i) {
        const SpaceWindow *window = &g_array_index(windows, SpaceWindow, i);
        Destination destination = {
            .window = window,
            .target = space_at(order, window->workspace),
        };
        if (destination.target) {
            /* Xfwm4 chooses the workspace at map time, before the user can switch. */
            if (window->new_window)
                destination.target = permanent_home(order, destination.target);
            if (is_permanent(window->return_to))
                destination.target = window->return_to;

            if (window->temporary_mode) {
                destination.return_to = permanent_home(order, destination.target);
                destination.temporary = window->temporary;
                if (!destination.temporary || index_of(order, destination.temporary) < 0) {
                    destination.temporary = ++*next_id;
                    Space added = { destination.temporary, destination.return_to };
                    g_array_append_val(plan->order, added);
                } else if (space_at(order, window->workspace) != destination.temporary) {
                    /* A pager drop moves the owner to the slot where its desk belongs. */
                    gint old = index_of(plan->order, destination.temporary);
                    Space moved = g_array_index(plan->order, Space, old);
                    g_array_remove_index(plan->order, old);
                    g_array_insert_val(plan->order, window->workspace, moved);
                }
                destination.target = destination.temporary;
                g_hash_table_add(temporary_spaces, GUINT_TO_POINTER(destination.temporary));
            }
        }
        g_array_append_val(destinations, destination);
    }

    for (guint i = plan->order->len; i > 0; --i) {
        SpaceId id = space_at(plan->order, (gint) i - 1);
        if (!is_permanent(id) && !g_hash_table_contains(temporary_spaces, GUINT_TO_POINTER(id)))
            g_array_remove_index(plan->order, i - 1);
    }
    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        if (destination->target && index_of(plan->order, destination->target) < 0)
            destination->target = permanent_home(order, destination->target);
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
