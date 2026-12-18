#include "tweaks-rsync.h"
#include "../utils/tweaks-remote.h"
#include "../utils/tweaks-log.h"
#include "nautilus-progress-info.h"

#define GETTEXT_PACKAGE "nautilus-tweaked"
#include <glib/gi18n-lib.h>
#include <nautilus-extension.h>

#include <sys/stat.h>
#include <pwd.h>
#include <grp.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* In-Memory Clipboard Storage (SSOT)                                         */
/* -------------------------------------------------------------------------- */

typedef struct {
    GList           *paths;       /* GList of gchar* */
    gchar           *remote_host; /* NULL if local, or SSH Host alias */
    TweaksMountInfo *mount_info;
} RsyncClipboard;

static RsyncClipboard g_clipboard = { NULL, NULL, NULL };

static void
clear_clipboard (void)
{
    g_list_free_full (g_clipboard.paths, g_free);
    g_clipboard.paths = NULL;
    g_clear_pointer (&g_clipboard.remote_host, g_free);
    g_clear_pointer (&g_clipboard.mount_info, tweaks_mount_info_free);
}

G_MODULE_EXPORT void
tweaks_rsync_copy (GList *file_info_list)
{
    clear_clipboard ();

    if (!file_info_list)
        return;

    for (GList *l = file_info_list; l != NULL; l = l->next)
    {
        g_autoptr (GFile) loc = nautilus_file_info_get_location (NAUTILUS_FILE_INFO (l->data));
        if (!loc)
            continue;

        if (!g_clipboard.mount_info)
        {
            g_clipboard.mount_info = tweaks_mount_info_get_for_location (loc);
            if (g_clipboard.mount_info->mode == TWEAKS_FS_SSHFS && g_clipboard.mount_info->ssh_host)
                g_clipboard.remote_host = g_strdup (g_clipboard.mount_info->ssh_host);
        }

        gchar *res_path = tweaks_remote_resolve_location_path (loc);
        gchar *final_path = res_path ? res_path : g_file_get_path (loc);

        if (final_path)
        {
            gsize len = strlen (final_path);
            if (len > 1 && final_path[len - 1] == '/')
                final_path[len - 1] = '\0';

            g_clipboard.paths = g_list_append (g_clipboard.paths, final_path);
        }
    }

    log_debug ("[RSYNC COPY] Copied %u items. Host: %s",
               g_list_length (g_clipboard.paths),
               g_clipboard.remote_host ? g_clipboard.remote_host : "local");
}

G_MODULE_EXPORT gboolean
tweaks_rsync_can_paste_to_location (GFile *target_location)
{
    if (!g_clipboard.paths || !target_location)
        return FALSE;

    TweaksMountInfo *dest_mount = tweaks_mount_info_get_for_location (target_location);
    const gchar *dest_host = (dest_mount->mode == TWEAKS_FS_SSHFS) ? dest_mount->ssh_host : NULL;

    /* Если хосты источника и приемника совпадают */
    if (g_strcmp0 (g_clipboard.remote_host, dest_host) == 0)
    {
        gchar *res_dest = tweaks_remote_resolve_location_path (target_location);
        g_autofree gchar *dest_path = res_dest ? res_dest : g_file_get_path (target_location);

        if (dest_path)
        {
            const gchar *first_src = (const gchar *) g_clipboard.paths->data;
            g_autofree gchar *src_parent = g_path_get_dirname (first_src);

            /* Запрещаем вставку в ту же самую родительскую папку */
            if (g_strcmp0 (src_parent, dest_path) == 0)
            {
                tweaks_mount_info_free (dest_mount);
                return FALSE;
            }
        }
    }

    tweaks_mount_info_free (dest_mount);
    return TRUE;
}

/* -------------------------------------------------------------------------- */
/* Progress & Execution Engine                                                */
/* -------------------------------------------------------------------------- */

typedef struct {
    GSubprocess          *proc;
    NautilusProgressInfo *progress;
    GCancellable         *cancellable;
    GDataInputStream     *data_stream;
} RsyncJob;

static void
on_sync_cancelled (GCancellable *cancellable, gpointer user_data)
{
    GSubprocess *proc = G_SUBPROCESS (user_data);
    log_debug ("[RSYNC CANCEL] Cancel requested by user, sending SIGINT");
    g_subprocess_send_signal (proc, SIGINT);
}

static void read_rsync_stdout_line (RsyncJob *job);

/* -------------------------------------------------------------------------- */
/* Progress Parsing & Execution Engine                                        */
/* -------------------------------------------------------------------------- */

typedef struct {
    GSubprocess          *proc;
    NautilusProgressInfo *progress;
    GCancellable         *cancellable;
    GDataInputStream     *data_stream;
    int                   last_pct;
} RsyncJob;

static void
on_sync_cancelled (GCancellable *cancellable, gpointer user_data)
{
    GSubprocess *proc = G_SUBPROCESS (user_data);
    log_debug ("[RSYNC CANCEL] Cancel requested by user, sending SIGINT");
    g_subprocess_send_signal (proc, SIGINT);
}

static void read_rsync_stdout (RsyncJob *job);

static void
on_stdout_data_read (GObject *source, GAsyncResult *res, gpointer user_data)
{
    RsyncJob *job = (RsyncJob *) user_data;
    gsize length = 0;
    g_autoptr (GError) err = NULL;

    gchar *line = g_data_input_stream_read_line_finish_utf8 (job->data_stream, res, &length, &err);

    if (line)
    {
        /* Пример строки rsync:
         *   418.383.002B  42%  112.45MB/s    0:00:04 (xfr#142, to-chk=231/1500) */
        char *pct_ptr = strchr (line, '%');
        if (pct_ptr && pct_ptr > line)
        {
            char *num_start = pct_ptr - 1;
            while (num_start > line && g_ascii_isdigit (*(num_start - 1)))
                num_start--;

            int pct = atoi (num_start);
            if (pct >= 0 && pct <= 100 && pct != job->last_pct)
            {
                job->last_pct = pct;
                /* Выставляем РЕАЛЬНЫЙ процент в круговой индикатор и progress bar */
                nautilus_progress_info_set_progress (job->progress, (double) pct / 100.0, 1.0);

                /* Извлекаем скорость и время (например: "112.45MB/s  0:00:04") */
                char *speed_start = pct_ptr + 1;
                while (*speed_start == ' ') speed_start++;

                char *bracket = strchr (speed_start, '(');
                if (bracket)
                    *bracket = '\0';

                gchar *details = g_strstrip (speed_start);
                if (strlen (details) > 0)
                    nautilus_progress_info_set_details (job->progress, details);
            }
        }

        g_free (line);
        read_rsync_stdout (job);
    }
    else
    {
        /* Процесс завершился (EOF) */
        g_subprocess_wait (job->proc, NULL, NULL);

        gint exit_code = g_subprocess_get_exit_status (job->proc);
        log_debug ("[RSYNC FINISH] Exit code: %d", exit_code);

        /* Фиксируем 100% перед закрытием */
        nautilus_progress_info_set_progress (job->progress, 1.0, 1.0);
        nautilus_progress_info_finish (job->progress);

        NautilusProgressInfoManager *mgr = nautilus_progress_info_manager_dup_singleton ();
        nautilus_progress_info_manager_remove_finished_or_cancelled_infos (mgr);

        g_object_unref (job->data_stream);
        g_object_unref (job->progress);
        g_object_unref (job->proc);
        g_free (job);
    }
}

static void
read_rsync_stdout (RsyncJob *job)
{
    g_data_input_stream_read_line_async (
        job->data_stream,
        G_PRIORITY_DEFAULT,
        job->cancellable,
        on_stdout_data_read,
        job
    );
}

static void
execute_rsync_transfer (RsyncDialogWidgets *w)
{
    GPtrArray *args = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (args, g_strdup ("rsync"));

    gboolean inherit_perms = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_inherit_perms));
    gboolean update = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_update));
    gboolean ignore_existing = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_ignore_existing));
    gboolean delete_extra = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_delete));
    gboolean partial = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_partial));
    gboolean compress = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_compress));

    if (inherit_perms)
        g_ptr_array_add (args, g_strdup ("-rlt"));
    else
        g_ptr_array_add (args, g_strdup ("-a"));

    /* КЛЮЧЕВОЙ МОМЕНТ: отключаем буферизацию rsync, чтобы данные шли мгновенно */
    g_ptr_array_add (args, g_strdup ("--outbuf=N"));
    g_ptr_array_add (args, g_strdup ("--info=progress2"));

    if (update)
        g_ptr_array_add (args, g_strdup ("-u"));
    if (ignore_existing)
        g_ptr_array_add (args, g_strdup ("--ignore-existing"));
    if (delete_extra)
        g_ptr_array_add (args, g_strdup ("--delete"));
    if (partial)
        g_ptr_array_add (args, g_strdup ("--partial"));
    if (compress)
        g_ptr_array_add (args, g_strdup ("-z"));

    /* Предварительный stat целевой папки */
    if (inherit_perms)
    {
        mode_t target_mode = 0755;
        g_autofree gchar *target_user = NULL;
        g_autofree gchar *target_group = NULL;

        if (w->dest_host)
        {
            g_autofree gchar *quoted_dest = g_shell_quote (w->dest_path);
            g_autofree gchar *cmd = g_strdup_printf ("stat -c '%%a:%%U:%%G' %s 2>/dev/null", quoted_dest);
            g_autofree gchar *out = NULL;
            if (tweaks_remote_ssh_exec_sync (w->dest_host, cmd, 5, &out, NULL, NULL, NULL) && out)
            {
                gchar **toks = g_strsplit (g_strstrip (out), ":", 3);
                if (toks[0] && toks[1] && toks[2])
                {
                    target_mode = (mode_t) strtol (toks[0], NULL, 8);
                    target_user = g_strdup (toks[1]);
                    target_group = g_strdup (toks[2]);
                }
                g_strfreev (toks);
            }
        }
        else
        {
            struct stat st;
            if (stat (w->dest_path, &st) == 0)
            {
                target_mode = st.st_mode & 07777;
                struct passwd *pw = getpwuid (st.st_uid);
                if (pw) target_user = g_strdup (pw->pw_name);
                struct group *gr = getgrgid (st.st_gid);
                if (gr) target_group = g_strdup (gr->gr_name);
            }
        }

        mode_t file_mode = target_mode & ~07111;
        g_ptr_array_add (args, g_strdup_printf ("--chmod=D%04o,F%04o", (guint) target_mode, (guint) file_mode));

        if (target_user && target_group && (w->dest_host != NULL || getuid () == 0))
            g_ptr_array_add (args, g_strdup_printf ("--chown=%s:%s", target_user, target_group));
    }

    /* Источники */
    for (GList *l = g_clipboard.paths; l != NULL; l = l->next)
    {
        const gchar *src_path = (const gchar *) l->data;
        if (g_clipboard.remote_host)
            g_ptr_array_add (args, g_strdup_printf ("%s:%s", g_clipboard.remote_host, src_path));
        else
            g_ptr_array_add (args, g_strdup (src_path));
    }

    /* Приемник */
    if (w->dest_host)
        g_ptr_array_add (args, g_strdup_printf ("%s:%s/", w->dest_host, w->dest_path));
    else
        g_ptr_array_add (args, g_strdup_printf ("%s/", w->dest_path));

    g_ptr_array_add (args, NULL);

    /* Запуск GSubprocess с открытым пайпом на stdout */
    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE
    );
    g_autoptr (GError) spawn_err = NULL;
    GSubprocess *proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) args->pdata, &spawn_err);
    g_ptr_array_free (args, TRUE);

    if (!proc)
    {
        log_debug ("[RSYNC ERROR] Failed to spawn rsync: %s", spawn_err->message);
        return;
    }

    RsyncJob *job = g_new0 (RsyncJob, 1);
    job->proc = proc;
    job->last_pct = -1;
    job->progress = nautilus_progress_info_new ();
    job->cancellable = nautilus_progress_info_get_cancellable (job->progress);

    nautilus_progress_info_set_destination (job->progress, w->dest_loc);
    nautilus_progress_info_set_status (job->progress, _("Copying files with rsync"), _("Syncing"));

    /* БАЗОВЫЙ СВИТЧ (ШАГ 1): Сразу выставляем 0% */
    nautilus_progress_info_set_progress (job->progress, 0.0, 1.0);
    nautilus_progress_info_set_details (job->progress, _("Preparing..."));
    nautilus_progress_info_start (job->progress);

    g_cancellable_connect (job->cancellable, G_CALLBACK (on_sync_cancelled), job->proc, NULL);

    /* Запускаем чтение unbuffered потока с поддержкой \r */
    GInputStream *raw_in = g_subprocess_get_stdout_pipe (proc);
    job->data_stream = g_data_input_stream_new (raw_in);
    g_data_input_stream_set_newline_type (job->data_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);

    read_rsync_stdout (job);
}
/* -------------------------------------------------------------------------- */
/* Dialog & Options                                                           */
/* -------------------------------------------------------------------------- */

typedef struct {
    GtkWidget *dialog;
    GFile     *dest_loc;
    gchar     *dest_path;
    gchar     *dest_host;

    GtkWidget *chk_inherit_perms;
    GtkWidget *chk_update;
    GtkWidget *chk_ignore_existing;
    GtkWidget *chk_delete;
    GtkWidget *chk_partial;
    GtkWidget *chk_compress;
} RsyncDialogWidgets;

static void
on_paste_confirm_clicked (GtkButton *btn, gpointer user_data)
{
    RsyncDialogWidgets *w = (RsyncDialogWidgets *) user_data;
    execute_rsync_transfer (w);
    gtk_window_destroy (GTK_WINDOW (w->dialog));
}

G_MODULE_EXPORT void
tweaks_rsync_paste_show_dialog (GtkWindow *parent, GFile *target_location)
{
    if (!tweaks_rsync_can_paste_to_location (target_location))
        return;

    RsyncDialogWidgets *w = g_new0 (RsyncDialogWidgets, 1);
    w->dest_loc = g_object_ref (target_location);

    TweaksMountInfo *dest_mount = tweaks_mount_info_get_for_location (target_location);
    if (dest_mount->mode == TWEAKS_FS_SSHFS && dest_mount->ssh_host)
        w->dest_host = g_strdup (dest_mount->ssh_host);

    gchar *res_dest = tweaks_remote_resolve_location_path (target_location);
    w->dest_path = res_dest ? res_dest : g_file_get_path (target_location);
    tweaks_mount_info_free (dest_mount);

    w->dialog = gtk_window_new ();
    gtk_window_set_title (GTK_WINDOW (w->dialog), _("Paste (rsync)"));
    gtk_window_set_resizable (GTK_WINDOW (w->dialog), FALSE);
    gtk_window_set_default_size (GTK_WINDOW (w->dialog), 420, -1);

    if (parent)
    {
        gtk_window_set_transient_for (GTK_WINDOW (w->dialog), parent);
        gtk_window_set_modal (GTK_WINDOW (w->dialog), TRUE);
    }

    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start (box, 16);
    gtk_widget_set_margin_end (box, 16);
    gtk_widget_set_margin_top (box, 16);
    gtk_widget_set_margin_bottom (box, 16);
    gtk_window_set_child (GTK_WINDOW (w->dialog), box);

    const gchar *first_src = (const gchar *) g_clipboard.paths->data;
    g_autofree gchar *from_str = g_strdup_printf (_("From: %s%s%s"),
        g_clipboard.remote_host ? g_clipboard.remote_host : "",
        g_clipboard.remote_host ? ":" : "",
        first_src);

    g_autofree gchar *to_str = g_strdup_printf (_("To:   %s%s%s"),
        w->dest_host ? w->dest_host : "",
        w->dest_host ? ":" : "",
        w->dest_path);

    GtkWidget *lbl_from = gtk_label_new (from_str);
    gtk_widget_set_halign (lbl_from, GTK_ALIGN_START);
    gtk_label_set_ellipsize (GTK_LABEL (lbl_from), PANGO_ELLIPSIZE_START);
    gtk_widget_add_css_class (lbl_from, "dim-label");
    gtk_box_append (GTK_BOX (box), lbl_from);

    GtkWidget *lbl_to = gtk_label_new (to_str);
    gtk_widget_set_halign (lbl_to, GTK_ALIGN_START);
    gtk_label_set_ellipsize (GTK_LABEL (lbl_to), PANGO_ELLIPSIZE_START);
    gtk_widget_add_css_class (lbl_to, "dim-label");
    gtk_box_append (GTK_BOX (box), lbl_to);

    gtk_box_append (GTK_BOX (box), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));

    w->chk_inherit_perms = gtk_check_button_new_with_label (_("Inherit target folder permissions"));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_inherit_perms), TRUE);
    gtk_box_append (GTK_BOX (box), w->chk_inherit_perms);

    w->chk_update = gtk_check_button_new_with_label (_("Overwrite only if source is newer (-u)"));
    gtk_box_append (GTK_BOX (box), w->chk_update);

    w->chk_ignore_existing = gtk_check_button_new_with_label (_("Skip already existing files (--ignore-existing)"));
    gtk_box_append (GTK_BOX (box), w->chk_ignore_existing);

    w->chk_delete = gtk_check_button_new_with_label (_("Mirror target (delete files removed from source)"));
    gtk_box_append (GTK_BOX (box), w->chk_delete);

    w->chk_partial = gtk_check_button_new_with_label (_("Resume partially transferred files (--partial)"));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_partial), TRUE);
    gtk_box_append (GTK_BOX (box), w->chk_partial);

    gboolean is_network = (g_clipboard.remote_host != NULL || w->dest_host != NULL);
    w->chk_compress = gtk_check_button_new_with_label (_("Compress data during network transfer (-z)"));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_compress), is_network);
    gtk_box_append (GTK_BOX (box), w->chk_compress);

    GtkWidget *btn_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign (btn_box, GTK_ALIGN_END);
    gtk_widget_set_margin_top (btn_box, 8);

    GtkWidget *btn_cancel = gtk_button_new_with_label (_("Cancel"));
    GtkWidget *btn_paste  = gtk_button_new_with_label (_("Paste"));
    gtk_widget_add_css_class (btn_paste, "suggested-action");

    g_signal_connect_swapped (btn_cancel, "clicked", G_CALLBACK (gtk_window_destroy), w->dialog);
    g_signal_connect (btn_paste, "clicked", G_CALLBACK (on_paste_confirm_clicked), w);

    gtk_box_append (GTK_BOX (btn_box), btn_cancel);
    gtk_box_append (GTK_BOX (btn_box), btn_paste);
    gtk_box_append (GTK_BOX (box), btn_box);

    g_signal_connect_swapped (w->dialog, "destroy", G_CALLBACK (g_object_unref), w->dest_loc);
    g_signal_connect_swapped (w->dialog, "destroy", G_CALLBACK (g_free), w->dest_path);
    g_signal_connect_swapped (w->dialog, "destroy", G_CALLBACK (g_free), w->dest_host);
    g_signal_connect_swapped (w->dialog, "destroy", G_CALLBACK (g_free), w);

    gtk_window_present (GTK_WINDOW (w->dialog));
}