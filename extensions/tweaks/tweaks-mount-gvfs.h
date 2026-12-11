#ifndef NAUTILUS_TWEAKS_MOUNT_GVFS_H
#define NAUTILUS_TWEAKS_MOUNT_GVFS_H

#include <glib-object.h>
#include <gmodule.h>

G_BEGIN_DECLS

/* Прототип для GObject get_type */
GType nautilus_tweaks_mount_gvfs_get_type (void);

/* Публичные функции вашего модуля */
void  nautilus_tweaks_mount_gvfs_load (GTypeModule *module);
GType nautilus_tweaks_mount_gvfs_type (void);

G_END_DECLS

#endif /* NAUTILUS_TWEAKS_MOUNT_GVFS_H */