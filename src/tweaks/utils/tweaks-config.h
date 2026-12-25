#ifndef TWEAKS_CONFIG_H
#define TWEAKS_CONFIG_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct {
    /* Action settings */
    gchar    *ide;
    gchar    *terminal;
    gboolean  shorten_home;
    gboolean  resolve_symlinks;
    gboolean  resolve_remotes;
    gchar    *root_editor_mode;   /* "tui" or "admin" */
    gchar    *root_editor_cmd;
    gchar    *root_editor_gui;

    /* Search settings */
    gchar    *max_filesize;
    gchar   **blacklist;
    gchar   **content_blacklist;

    /* Mount & Remote settings */
    gchar    *sftp_backend;       /* "gvfs" or "sshfs" */
    gchar   **remote_dirs;
    gchar    *emblem;

    /* Remote / Rsync */
    gboolean  rsync_compress_remote;
    gboolean  rsync_no_inc_recursive;
    char    **rsync_exclude;

    /* Debug */
    gboolean  debug;
} TweaksConfig;

void          tweaks_i18n_init   (void);
TweaksConfig *tweaks_config_load (void);
void          tweaks_config_free (TweaksConfig *config);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (TweaksConfig, tweaks_config_free)

G_END_DECLS

#endif /* TWEAKS_CONFIG_H */