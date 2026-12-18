#define GETTEXT_PACKAGE "nautilus-tweaked"
#include <glib/gi18n-lib.h>

#include <nautilus-extension.h>
#include <gtk/gtk.h>

/* Прототипы функций из ядра (nautilus executable) */
void     tweaks_rsync_copy                  (GList *file_info_list);
gboolean tweaks_rsync_can_paste_to_location (GFile *target_location);
void     tweaks_rsync_paste_show_dialog     (GtkWindow *parent, GFile *target_location);

static guint g_rsync_action_counter = 0;

typedef struct _NautilusTweaksRsyncMenu {
    GObject parent_instance;
} NautilusTweaksRsyncMenu;

typedef struct _NautilusTweaksRsyncMenuClass {
    GObjectClass parent_class;
} NautilusTweaksRsyncMenuClass;

static GType nautilus_tweaks_rsync_menu_get_type (void);
static void nautilus_tweaks_rsync_menu_provider_iface_init (NautilusMenuProviderInterface *iface);

G_DEFINE_DYNAMIC_TYPE_EXTENDED (NautilusTweaksRsyncMenu, nautilus_tweaks_rsync_menu, G_TYPE_OBJECT, 0,
    G_IMPLEMENT_INTERFACE_DYNAMIC (NAUTILUS_TYPE_MENU_PROVIDER,
                                   nautilus_tweaks_rsync_menu_provider_iface_init))

static void nautilus_tweaks_rsync_menu_class_init (NautilusTweaksRsyncMenuClass *klass) {}
static void nautilus_tweaks_rsync_menu_init (NautilusTweaksRsyncMenu *self) {}
static void nautilus_tweaks_rsync_menu_class_finalize (NautilusTweaksRsyncMenuClass *klass) {}

/* -------------------------------------------------------------------------- */
/* Callbacks                                                                  */
/* -------------------------------------------------------------------------- */

static void
on_copy_rsync_activated (NautilusMenuItem *item, gpointer user_data)
{
    GList *files = (GList *) user_data;
    tweaks_rsync_copy (files);
}

static void
on_paste_rsync_activated (NautilusMenuItem *item, gpointer user_data)
{
    GFile *location = G_FILE (user_data);
    GApplication *app = g_application_get_default ();
    GtkWindow *active_win = app ? gtk_application_get_active_window (GTK_APPLICATION (app)) : NULL;

    tweaks_rsync_paste_show_dialog (active_win, location);
}

/* -------------------------------------------------------------------------- */
/* File Selection Menu (Copy)                                                 */
/* -------------------------------------------------------------------------- */

static GList *
nautilus_tweaks_rsync_get_file_items (NautilusMenuProvider *provider, GList *files)
{
    if (!files)
        return NULL;

    GList *items = NULL;
    g_autofree gchar *action_id = g_strdup_printf ("NautilusTweaks::RsyncCopy_%u", ++g_rsync_action_counter);

    NautilusMenuItem *item = nautilus_menu_item_new (
        action_id,
        _("Copy (rsync)"),
        _("Copy files to rsync clipboard"),
        "edit-copy-symbolic"
    );

    g_signal_connect_data (item, "activate",
                           G_CALLBACK (on_copy_rsync_activated),
                           nautilus_file_info_list_copy (files),
                           (GClosureNotify) nautilus_file_info_list_free, 0);

    items = g_list_append (items, item);
    return items;
}

/* -------------------------------------------------------------------------- */
/* Background Menu (Paste)                                                    */
/* -------------------------------------------------------------------------- */
static GList *
nautilus_tweaks_rsync_get_background_items (NautilusMenuProvider *provider,
                                            NautilusFileInfo     *current_folder)
{
    if (!current_folder)
        return NULL;

    g_autoptr (GFile) location = nautilus_file_info_get_location (current_folder);
    if (!location)
        return NULL;

    /* Проверяем, есть ли что вставлять и не находимся ли мы в той же самой папке */
    if (!tweaks_rsync_can_paste_to_location (location))
        return NULL;

    GList *items = NULL;
    g_autofree gchar *action_id = g_strdup_printf ("NautilusTweaks::RsyncPaste_%u", ++g_rsync_action_counter);

    NautilusMenuItem *item = nautilus_menu_item_new (
        action_id,
        _("Paste (rsync)..."),
        _("Paste files using rsync with custom options"),
        "edit-paste-symbolic"
    );

    g_signal_connect_data (item, "activate",
                           G_CALLBACK (on_paste_rsync_activated),
                           g_object_ref (location),
                           (GClosureNotify) g_object_unref, 0);

    items = g_list_append (items, item);
    return items;
}

/* -------------------------------------------------------------------------- */
/* Extension Init                                                             */
/* -------------------------------------------------------------------------- */

static void
nautilus_tweaks_rsync_menu_provider_iface_init (NautilusMenuProviderInterface *iface)
{
    iface->get_file_items = nautilus_tweaks_rsync_get_file_items;
    iface->get_background_items = nautilus_tweaks_rsync_get_background_items;
}

void
nautilus_module_initialize (GTypeModule *module)
{
    nautilus_tweaks_rsync_menu_register_type (module);
}

void
nautilus_module_shutdown (void)
{
}

void
nautilus_module_list_types (const GType **types, int *num_types)
{
    static GType type_list[1];
    type_list[0] = nautilus_tweaks_rsync_menu_get_type ();
    *types = type_list;
    *num_types = 1;
}