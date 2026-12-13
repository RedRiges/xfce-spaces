#ifndef XFCE_SPACES_LAYOUT_H
#define XFCE_SPACES_LAYOUT_H

#include <glib.h>

/* A logical workspace keeps its ID across changes to its X11 index. */
typedef guint SpaceId;

enum { PERMANENT_WORKSPACES = 2 };

/* Keep the home with the desk until it is removed, even if its owner closes. */
typedef struct {
    SpaceId id;
    SpaceId home;
} Space;

typedef struct {
    gulong xid;
    gulong parent;
    gint workspace;
    gboolean new_window;
    gboolean temporary_mode;
    SpaceId return_to;
    SpaceId temporary;
} SpaceWindow;

typedef struct {
    gulong xid;
    gint from;
    gint to;
    SpaceId return_to;
    SpaceId temporary;
} SpacePlacement;

typedef struct {
    GArray *order;
    GArray *placements;
    gint active;
    gulong restore_focus;
} SpacePlan;

void space_order_resize(GArray *order, guint count, SpaceId *next_id);
void space_order_reset(GArray *order, guint count, SpaceId *next_id);
SpacePlan *space_plan_new(const GArray *order, const GArray *windows,
                          guint current, gulong focused, SpaceId *next_id);
void space_plan_free(SpacePlan *plan);

#endif
