#pragma once

#include <glib.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <gmodule.h>

G_BEGIN_DECLS

G_MODULE_EXPORT void     tweaks_rsync_copy                  (GList *file_info_list);
G_MODULE_EXPORT gboolean tweaks_rsync_can_paste_to_location (GFile *target_location);
G_MODULE_EXPORT void     tweaks_rsync_paste_show_dialog     (GtkWindow *parent, GFile *target_location);

G_END_DECLS