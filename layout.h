#ifndef XFCE_SPACES_LAYOUT_H
#define XFCE_SPACES_LAYOUT_H

#include <glib.h>

/* A logical workspace keeps its ID across changes to its X11 index. */
typedef guint SpaceId;

typedef struct {
    gulong xid;
    gulong parent;
    const char *application;
    gint workspace;
    gboolean needs_placement;
    gboolean fullscreen;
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
SpacePlan *space_plan_new(const GArray *order, const GArray *windows,
                          guint current, gulong focused, gboolean preserve_empty,
                          SpaceId *next_id);
void space_plan_free(SpacePlan *plan);
char *space_application_key(const char *class_name, const char *instance,
                            gulong pid, gulong xid);

#endif
