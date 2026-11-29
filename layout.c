#include "layout.h"

#include <string.h>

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

static SpaceId
nearest_kept(const GArray *before, const GArray *after, guint current)
{
    for (guint i = current + 1; i > 0; --i) {
        SpaceId id = space_at(before, (gint) i - 1);
        if (index_of(after, id) >= 0)
            return id;
    }
    return space_at(after, 0);
}

static void
place_application_windows(GArray *destinations, GArray *order, SpaceId current,
                          SpaceId *next_id)
{
    g_autoptr(GHashTable) homes = g_hash_table_new(g_str_hash, g_str_equal);
    gboolean occupied = FALSE;

    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        if (!destination->target || window->needs_placement)
            continue;
        occupied = TRUE;
        if (window->application && !window->parent) {
            SpaceId home = destination->return_to ? destination->return_to : destination->target;
            if (!g_hash_table_contains(homes, window->application))
                g_hash_table_insert(homes, (gpointer) window->application, GUINT_TO_POINTER(home));
        }
    }

    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        if (!destination->target || !window->needs_placement || !window->application ||
            window->parent)
            continue;

        SpaceId home = GPOINTER_TO_UINT(g_hash_table_lookup(homes, window->application));
        if (!home) {
            if (occupied) {
                home = ++*next_id;
                g_array_append_val(order, home);
            } else {
                home = current;
            }
            g_hash_table_insert(homes, (gpointer) window->application, GUINT_TO_POINTER(home));
        }
        destination->target = home;
        occupied = TRUE;
    }
}

static void
place_fullscreen_windows(GArray *destinations, GArray *order, SpaceId *next_id)
{
    g_autoptr(GHashTable) origins = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (guint i = 0; i < destinations->len; ++i) {
        const Destination *destination = &g_array_index(destinations, Destination, i);
        if (destination->temporary && destination->return_to && destination->window->fullscreen)
            g_hash_table_insert(origins, GUINT_TO_POINTER(destination->temporary),
                                GUINT_TO_POINTER(destination->return_to));
    }

    for (guint i = 0; i < destinations->len; ++i) {
        Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        if (!destination->target)
            continue;
        if (!window->fullscreen) {
            if (destination->return_to)
                destination->target = destination->return_to;
            destination->return_to = 0;
            destination->temporary = 0;
            continue;
        }
        if (destination->temporary && destination->return_to) {
            destination->target = destination->temporary;
            continue;
        }

        SpaceId home = destination->return_to ? destination->return_to : destination->target;
        guint position = (guint) index_of(order, home) + 1;
        while (position < order->len &&
               GPOINTER_TO_UINT(g_hash_table_lookup(
                   origins, GUINT_TO_POINTER(space_at(order, (gint) position)))) == home)
            ++position;
        SpaceId temporary = ++*next_id;
        g_array_insert_val(order, position, temporary);
        g_hash_table_insert(origins, GUINT_TO_POINTER(temporary), GUINT_TO_POINTER(home));
        destination->target = temporary;
        destination->temporary = temporary;
        destination->return_to = home;
    }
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
               gboolean preserve_empty, SpaceId *next_id)
{
    g_assert(current < order->len);
    SpacePlan *plan = g_new0(SpacePlan, 1);
    plan->order = g_array_sized_new(FALSE, FALSE, sizeof(SpaceId), order->len);
    g_array_append_vals(plan->order, order->data, order->len);
    plan->placements = g_array_sized_new(FALSE, FALSE, sizeof(SpacePlacement), windows->len);
    g_autoptr(GArray) destinations = g_array_sized_new(FALSE, FALSE, sizeof(Destination), windows->len);
    SpaceId current_id = space_at(order, (gint) current);
    SpaceId active_id = current_id;
    SpaceId return_from_active = 0;

    for (guint i = 0; i < windows->len; ++i) {
        const SpaceWindow *window = &g_array_index(windows, SpaceWindow, i);
        SpaceId target = space_at(order, window->workspace);
        Destination destination = {
            .window = window,
            .target = target,
            .return_to = target && index_of(order, window->return_to) >= 0 ? window->return_to : 0,
            .temporary = target && index_of(order, window->temporary) >= 0 ? window->temporary : 0,
        };
        if (!destination.return_to)
            destination.temporary = 0;
        g_array_append_val(destinations, destination);
    }

    place_application_windows(destinations, plan->order, current_id, next_id);
    place_fullscreen_windows(destinations, plan->order, next_id);
    if (!preserve_empty)
        place_transients(destinations);

    g_autoptr(GHashTable) used = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (guint i = 0; i < destinations->len; ++i) {
        const Destination *destination = &g_array_index(destinations, Destination, i);
        const SpaceWindow *window = destination->window;
        if (destination->target)
            g_hash_table_add(used, GUINT_TO_POINTER(destination->target));
        if (destination->return_to)
            g_hash_table_add(used, GUINT_TO_POINTER(destination->return_to));
        if (destination->target && window->workspace == (gint) current) {
            if (window->xid == focused)
                active_id = destination->target;
            if (window->temporary == current_id && !window->fullscreen)
                return_from_active = destination->target;
        }
    }
    if (!preserve_empty) {
        if (!g_hash_table_size(used))
            g_hash_table_add(used, GUINT_TO_POINTER(current_id));
        for (guint i = plan->order->len; i > 0; --i) {
            SpaceId id = space_at(plan->order, (gint) i - 1);
            if (!g_hash_table_contains(used, GUINT_TO_POINTER(id)))
                g_array_remove_index(plan->order, i - 1);
        }
    }

    plan->active = index_of(plan->order, return_from_active ? return_from_active : active_id);
    if (plan->active < 0)
        plan->active = index_of(plan->order, nearest_kept(order, plan->order, current));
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

char *
space_application_key(const char *class_name, const char *instance, gulong pid, gulong xid)
{
    g_autofree char *normalized_class = class_name ? g_ascii_strdown(class_name, -1) : NULL;
    g_autofree char *normalized_instance = instance ? g_ascii_strdown(instance, -1) : NULL;
    const char *identity = normalized_class && *normalized_class ? normalized_class : normalized_instance;

    /* A running Firefox profile has its own browser process, even when WM_CLASS is shared. */
    if ((identity && strstr(identity, "firefox")) ||
        (normalized_instance && g_str_equal(normalized_instance, "navigator"))) {
        if (pid)
            return g_strdup_printf("firefox:pid:%lu", pid);
        if (identity && *identity && !g_str_equal(identity, "firefox") &&
            !g_str_equal(identity, "firefox-esr") && !g_str_equal(identity, "org.mozilla.firefox") &&
            !g_str_equal(identity, "navigator"))
            return g_strdup_printf("firefox:class:%s", identity);
        return g_strdup_printf("firefox:window:%lu", xid);
    }
    if (identity && *identity)
        return g_strdup_printf("class:%s", identity);
    if (pid)
        return g_strdup_printf("pid:%lu", pid);
    return g_strdup_printf("window:%lu", xid);
}
