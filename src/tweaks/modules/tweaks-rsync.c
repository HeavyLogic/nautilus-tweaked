#include <config.h>
#include <glib/gi18n.h>

#include "tweaks-rsync.h"
#include "../utils/tweaks-remote.h"
#include "../utils/tweaks-config.h"
#include "../utils/tweaks-log.h"
#include "nautilus-progress-info.h"

#include <nautilus-extension.h>
#include <gmodule.h>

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
    GList           *paths;
    gchar           *remote_host;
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

    if (g_strcmp0 (g_clipboard.remote_host, dest_host) == 0)
    {
        gchar *res_dest = tweaks_remote_resolve_location_path (target_location);
        g_autofree gchar *dest_path = res_dest ? res_dest : g_file_get_path (target_location);

        if (dest_path)
        {
            const gchar *first_src = (const gchar *) g_clipboard.paths->data;
            g_autofree gchar *src_parent = g_path_get_dirname (first_src);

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
/* Progress Parsing & Execution Engine                                        */
/* -------------------------------------------------------------------------- */

typedef struct {
    GSubprocess          *proc;
    NautilusProgressInfo *progress;
    GCancellable         *cancellable;
    gulong                cancel_handler_id;
    GDataInputStream     *data_stream;
    int                   last_pct;
    gint64                start_time;
    gint64                last_ui_update_time;

    /* Данные задачи из диалога */
    GFile        *dest_loc;
    gchar        *dest_path;
    gchar        *dest_host;
    TweaksConfig *cfg;
    gboolean      inherit_perms;
    gboolean      update;
    gboolean      ignore_existing;
    gboolean      delete_extra;
    gboolean      partial;
    gboolean      exclude;
    GList        *src_paths;
    gchar        *src_host;
} RsyncJob;

static void
rsync_job_free (RsyncJob *job)
{
    if (!job)
        return;

    if (job->cancellable && job->cancel_handler_id > 0)
    {
        g_cancellable_disconnect (job->cancellable, job->cancel_handler_id);
        job->cancel_handler_id = 0;
    }

    g_clear_object (&job->cancellable);
    g_clear_object (&job->data_stream);
    g_clear_object (&job->progress);
    g_clear_object (&job->proc);
    g_clear_object (&job->dest_loc);
    g_free (job->dest_path);
    g_free (job->dest_host);
    g_free (job->src_host);
    g_list_free_full (job->src_paths, g_free);
    g_clear_pointer (&job->cfg, tweaks_config_free);
    g_free (job);
}

static void
fail_job (RsyncJob *job, const gchar *error_message)
{
    log_debug ("[RSYNC ERROR] %s", error_message);
    if (job->progress)
        nautilus_progress_info_finish (job->progress);

    const gchar *notify_argv[] = {
        "notify-send", "-u", "critical", "-i", "dialog-error",
        _("Rsync Error"), error_message, NULL
    };
    g_spawn_async (NULL, (gchar **) notify_argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);

    rsync_job_free (job);
}

static void
on_sync_cancelled (GCancellable *cancellable, gpointer user_data)
{
    RsyncJob *job = (RsyncJob *) user_data;
    log_debug ("[RSYNC CANCEL] Cancel requested by user, sending SIGINT");
    if (job->proc)
        g_subprocess_send_signal (job->proc, SIGINT);
}

static void read_rsync_stdout (RsyncJob *job);

static void
on_rsync_process_wait_finished (GObject *source, GAsyncResult *res, gpointer user_data)
{
    RsyncJob *job = (RsyncJob *) user_data;
    g_autoptr (GError) err = NULL;

    g_subprocess_wait_finish (job->proc, res, &err);

    /* Корректное получение кода выхода без GLib critical при убийстве сигналом */
    gint exit_code = g_subprocess_get_if_exited (job->proc)
                     ? g_subprocess_get_exit_status (job->proc) : -1;
    gboolean success = g_subprocess_get_successful (job->proc);
    gint64 elapsed = (g_get_monotonic_time () - job->start_time) / G_USEC_PER_SEC;

    log_debug ("[RSYNC FINISH] Exit code: %d, success: %d, elapsed: %ld s", exit_code, success, (long) elapsed);

    if (g_cancellable_is_cancelled (job->cancellable))
    {
        log_debug ("[RSYNC FINISH] Operation was cancelled by user");
        nautilus_progress_info_finish (job->progress);
        rsync_job_free (job);
    }
    else if (success)
    {
        nautilus_progress_info_set_progress (job->progress, 1.0, 1.0);
        nautilus_progress_info_finish (job->progress);
        rsync_job_free (job);
    }
    else
    {
        fail_job (job, _("Transfer failed. Check logs for details."));
    }
}

static void
on_stdout_data_read (GObject *source, GAsyncResult *res, gpointer user_data)
{
    RsyncJob *job = (RsyncJob *) user_data;
    gsize length = 0;
    g_autoptr (GError) err = NULL;

    /* Читаем без принудительной валидации UTF-8, чтобы не спотыкаться на произвольных байтах */
    gchar *line = g_data_input_stream_read_line_finish (job->data_stream, res, &length, &err);

    if (line)
    {
        gchar *trimmed = g_strstrip (line);
        gint64 now = g_get_monotonic_time ();

        /* Логируем ошибки и служебный вывод rsync (всё, где нет знака %) */
        if (*trimmed && !strchr (trimmed, '%'))
            log_debug ("[RSYNC OUT] %s", trimmed);

        if (strlen (trimmed) > 0 && (now - job->last_ui_update_time >= 150 * 1000))
        {
            char *pct_ptr = strchr (trimmed, '%');
            if (pct_ptr && pct_ptr > trimmed)
            {
                char *num_start = pct_ptr - 1;
                while (num_start > trimmed && g_ascii_isdigit (*(num_start - 1)))
                    num_start--;

                int pct = atoi (num_start);

                char *speed_start = pct_ptr + 1;
                while (*speed_start == ' ') speed_start++;

                char *bracket = strchr (speed_start, '(');
                if (bracket)
                    *bracket = '\0';

                gchar *details = g_strstrip (speed_start);

                char *colon = strchr (details, ':');
                if (colon && colon > details)
                {
                    char *time_start = colon - 1;
                    while (time_start > details && g_ascii_isdigit (*(time_start - 1)))
                        time_start--;

                    int h = 0, m = 0, s = 0;
                    int num_parsed = sscanf (time_start, "%d:%d:%d", &h, &m, &s);
                    double remaining_sec = 0.0;

                    if (num_parsed == 3)
                        remaining_sec = (double)(h * 3600 + m * 60 + s);
                    else if (num_parsed == 2)
                        remaining_sec = (double)(h * 60 + m);

                    if (num_parsed >= 2)
                        nautilus_progress_info_set_remaining_time (job->progress, remaining_sec);
                }

                if (pct >= 0 && pct <= 100)
                {
                    if (pct != job->last_pct)
                    {
                        job->last_pct = pct;
                        nautilus_progress_info_set_progress (job->progress, (double) pct / 100.0, 1.0);
                    }

                    job->last_ui_update_time = now;
                    if (strlen (details) > 0)
                        nautilus_progress_info_set_details (job->progress, details);

                    log_debug ("[RSYNC] %d%% %s", pct, details);
                }
            }
        }

        g_free (line);
        read_rsync_stdout (job);
    }
    else
    {
        /* EOF на потоке вывода — ожидаем выхода процесса */
        g_subprocess_wait_async (job->proc, NULL, on_rsync_process_wait_finished, job);
    }
}

static void
read_rsync_stdout (RsyncJob *job)
{
    g_data_input_stream_read_line_async (
        job->data_stream,
        G_PRIORITY_DEFAULT,
        NULL,
        on_stdout_data_read,
        job
    );
}

/* -------------------------------------------------------------------------- */
/* Асинхронный запуск rsync                                                   */
/* -------------------------------------------------------------------------- */

static gchar *
build_quoted_command_string (GPtrArray *args)
{
    GString *cmd = g_string_new (NULL);
    for (guint i = 0; i < args->len; i++)
    {
        const gchar *token = (const gchar *) g_ptr_array_index (args, i);
        g_autofree gchar *quoted_tok = g_shell_quote (token);
        if (i > 0)
            g_string_append_c (cmd, ' ');
        g_string_append (cmd, quoted_tok);
    }
    return g_string_free (cmd, FALSE);
}

static void
launch_rsync_subprocess (RsyncJob *job, mode_t target_mode, const gchar *target_user, const gchar *target_group)
{
    if (g_cancellable_is_cancelled (job->cancellable))
    {
        log_debug ("[RSYNC CANCEL] Cancelled before launching rsync");
        nautilus_progress_info_finish (job->progress);
        rsync_job_free (job);
        return;
    }

    GPtrArray *args = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (args, g_strdup ("rsync"));

    gboolean is_same_server = (job->src_host != NULL &&
                               job->dest_host != NULL &&
                               g_strcmp0 (job->src_host, job->dest_host) == 0);

    gboolean is_cross_server = (job->src_host != NULL &&
                                job->dest_host != NULL &&
                                g_strcmp0 (job->src_host, job->dest_host) != 0);

    gboolean is_network = (job->src_host != NULL || job->dest_host != NULL) && !is_same_server;

    if (job->inherit_perms)
        g_ptr_array_add (args, g_strdup ("-rlt"));
    else
        g_ptr_array_add (args, g_strdup ("-a"));

    g_ptr_array_add (args, g_strdup ("--outbuf=N"));
    g_ptr_array_add (args, g_strdup ("--info=progress2"));

    if (job->cfg && job->cfg->rsync_no_inc_recursive)
        g_ptr_array_add (args, g_strdup ("--no-inc-recursive"));

    if (job->update)
        g_ptr_array_add (args, g_strdup ("-u"));
    else if (job->ignore_existing)
        g_ptr_array_add (args, g_strdup ("--ignore-existing"));

    if (job->delete_extra)
        g_ptr_array_add (args, g_strdup ("--delete"));
    if (job->partial)
        g_ptr_array_add (args, g_strdup ("--partial"));

    if (is_network && job->cfg && job->cfg->rsync_compress_remote)
        g_ptr_array_add (args, g_strdup ("-z"));

    if (job->exclude && job->cfg && job->cfg->rsync_exclude)
    {
        for (int i = 0; job->cfg->rsync_exclude[i] != NULL; i++)
        {
            if (strlen (job->cfg->rsync_exclude[i]) > 0)
                g_ptr_array_add (args, g_strdup_printf ("--exclude=%s", job->cfg->rsync_exclude[i]));
        }
    }

    if (job->inherit_perms)
    {
        mode_t file_mode = target_mode & ~07111;
        g_ptr_array_add (args, g_strdup_printf ("--chmod=D%04o,F%04o", (guint) target_mode, (guint) file_mode));

        /* chown добавляем только если на целевой стороне мы root */
        gboolean can_chown = FALSE;
        if (job->dest_host)
        {
            TweaksRemoteServer *target_check = tweaks_remote_get_server_by_name (job->dest_host);
            if (target_check)
            {
                can_chown = (g_strcmp0 (target_check->user, "root") == 0);
                tweaks_remote_server_free (target_check);
            }
        }
        else
        {
            can_chown = (getuid () == 0);
        }

        if (target_user && target_group && can_chown)
            g_ptr_array_add (args, g_strdup_printf ("--chown=%s:%s", target_user, target_group));
    }

    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE
    );
    g_autoptr (GError) spawn_err = NULL;

    if (is_same_server)
    {
        /* СЦЕНАРИЙ 4: Внутри одного сервера (с флагом -tt для надёжной отмены процессов) */
        for (GList *l = job->src_paths; l != NULL; l = l->next)
            g_ptr_array_add (args, g_strdup ((const gchar *) l->data));

        g_ptr_array_add (args, g_strdup_printf ("%s/", job->dest_path));

        g_autofree gchar *remote_cmd = build_quoted_command_string (args);

        GPtrArray *ssh_args = g_ptr_array_new_with_free_func (g_free);
        g_ptr_array_add (ssh_args, g_strdup ("ssh"));
        g_ptr_array_add (ssh_args, g_strdup ("-tt"));
        g_ptr_array_add (ssh_args, g_strdup ("-o"));
        g_ptr_array_add (ssh_args, g_strdup ("BatchMode=yes"));
        g_ptr_array_add (ssh_args, g_strdup ("-o"));
        g_ptr_array_add (ssh_args, g_strdup ("StrictHostKeyChecking=accept-new"));
        g_ptr_array_add (ssh_args, g_strdup (job->dest_host));
        g_ptr_array_add (ssh_args, g_steal_pointer (&remote_cmd));
        g_ptr_array_add (ssh_args, NULL);

        g_autofree gchar *full_ssh_cmd = g_strjoinv (" ", (gchar **) ssh_args->pdata);
        log_debug ("[RSYNC INTRA-SERVER EXEC] %s", full_ssh_cmd);

        job->proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) ssh_args->pdata, &spawn_err);
        g_ptr_array_free (ssh_args, TRUE);
    }
    else if (is_cross_server)
    {
        /* СЦЕНАРИЙ 5: С сервера А на сервер Б (с флагом -tt для отмены и -A для ключей) */
        TweaksRemoteServer *target_srv = tweaks_remote_get_server_by_name (job->dest_host);
        if (!target_srv)
        {
            g_ptr_array_free (args, TRUE);
            fail_job (job, _("Target server not found in configuration"));
            return;
        }

        /* Внутренний транспорт rsync (тут -tt категорически нельзя) */
        if (target_srv->port > 0 && target_srv->port != 22)
        {
            g_ptr_array_add (args, g_strdup ("-e"));
            g_ptr_array_add (args, g_strdup_printf ("ssh -p %u -o BatchMode=yes -o StrictHostKeyChecking=accept-new", target_srv->port));
        }
        else
        {
            g_ptr_array_add (args, g_strdup ("-e"));
            g_ptr_array_add (args, g_strdup ("ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new"));
        }

        for (GList *l = job->src_paths; l != NULL; l = l->next)
            g_ptr_array_add (args, g_strdup ((const gchar *) l->data));

        g_ptr_array_add (args, g_strdup_printf ("%s@%s:%s/", target_srv->user, target_srv->host, job->dest_path));
        tweaks_remote_server_free (target_srv);

        g_autofree gchar *remote_cmd = build_quoted_command_string (args);

        /* Внешний лаунчер SSH с PTY (-tt) */
        GPtrArray *ssh_args = g_ptr_array_new_with_free_func (g_free);
        g_ptr_array_add (ssh_args, g_strdup ("ssh"));
        g_ptr_array_add (ssh_args, g_strdup ("-tt"));
        g_ptr_array_add (ssh_args, g_strdup ("-A"));
        g_ptr_array_add (ssh_args, g_strdup ("-o"));
        g_ptr_array_add (ssh_args, g_strdup ("BatchMode=yes"));
        g_ptr_array_add (ssh_args, g_strdup ("-o"));
        g_ptr_array_add (ssh_args, g_strdup ("StrictHostKeyChecking=accept-new"));
        g_ptr_array_add (ssh_args, g_strdup (job->src_host));
        g_ptr_array_add (ssh_args, g_steal_pointer (&remote_cmd));
        g_ptr_array_add (ssh_args, NULL);

        g_autofree gchar *full_ssh_cmd = g_strjoinv (" ", (gchar **) ssh_args->pdata);
        log_debug ("[RSYNC CROSS-SERVER EXEC] %s", full_ssh_cmd);

        job->proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) ssh_args->pdata, &spawn_err);
        g_ptr_array_free (ssh_args, TRUE);
    }
    else
    {
        /* СЦЕНАРИИ 1-3: Локально или ПК <-> Сервер */
        for (GList *l = job->src_paths; l != NULL; l = l->next)
        {
            const gchar *src_path = (const gchar *) l->data;
            if (job->src_host)
                g_ptr_array_add (args, g_strdup_printf ("%s:%s", job->src_host, src_path));
            else
                g_ptr_array_add (args, g_strdup (src_path));
        }

        if (job->dest_host)
            g_ptr_array_add (args, g_strdup_printf ("%s:%s/", job->dest_host, job->dest_path));
        else
            g_ptr_array_add (args, g_strdup_printf ("%s/", job->dest_path));

        g_ptr_array_add (args, NULL);

        g_autofree gchar *full_cmd = g_strjoinv (" ", (gchar **) args->pdata);
        log_debug ("[RSYNC EXEC] %s", full_cmd);

        job->proc = g_subprocess_launcher_spawnv (launcher, (const gchar * const *) args->pdata, &spawn_err);
    }

    g_ptr_array_free (args, TRUE);

    if (!job->proc)
    {
        fail_job (job, spawn_err ? spawn_err->message : _("Failed to spawn rsync process"));
        return;
    }

    job->start_time = g_get_monotonic_time ();

    GInputStream *raw_in = g_subprocess_get_stdout_pipe (job->proc);
    job->data_stream = g_data_input_stream_new (raw_in);
    g_data_input_stream_set_newline_type (job->data_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);

    read_rsync_stdout (job);
}

static void
on_remote_stat_finished (GObject *source, GAsyncResult *res, gpointer user_data)
{
    RsyncJob *job = (RsyncJob *) user_data;
    GSubprocess *proc = G_SUBPROCESS (source);
    g_autofree gchar *out = NULL;
    g_autoptr (GError) err = NULL;

    g_subprocess_communicate_utf8_finish (proc, res, &out, NULL, &err);

    if (g_cancellable_is_cancelled (job->cancellable))
    {
        g_subprocess_force_exit (proc);
        log_debug ("[RSYNC CANCEL] Cancelled during remote stat");
        nautilus_progress_info_finish (job->progress);
        rsync_job_free (job);
        return;
    }

    if (err != NULL || !g_subprocess_get_successful (proc))
    {
        fail_job (job, _("Could not read remote folder permissions via SSH"));
        return;
    }

    mode_t target_mode = 0755;
    g_autofree gchar *target_user = NULL;
    g_autofree gchar *target_group = NULL;

    if (out)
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

    launch_rsync_subprocess (job, target_mode, target_user, target_group);
}

static void
start_rsync_pipeline (RsyncJob *job)
{
    nautilus_progress_info_set_destination (job->progress, job->dest_loc);
    nautilus_progress_info_set_status (job->progress, _("Copying files with rsync"), _("Syncing"));
    nautilus_progress_info_set_progress (job->progress, 0.0, 1.0);
    nautilus_progress_info_set_details (job->progress, _("Preparing..."));
    nautilus_progress_info_start (job->progress);

    job->cancel_handler_id = g_cancellable_connect (job->cancellable, G_CALLBACK (on_sync_cancelled), job, NULL);

    if (job->inherit_perms)
    {
        if (job->dest_host)
        {
            g_autofree gchar *quoted_dest = g_shell_quote (job->dest_path);
            g_autofree gchar *cmd = g_strdup_printf ("stat -c '%%a:%%U:%%G' %s 2>/dev/null", quoted_dest);
            g_autoptr (GError) err = NULL;

            GSubprocess *stat_proc = tweaks_remote_ssh_spawn (
                job->dest_host, cmd, 5,
                G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                &err
            );

            if (stat_proc)
            {
                g_subprocess_communicate_utf8_async (stat_proc, NULL, job->cancellable, on_remote_stat_finished, job);
                g_object_unref (stat_proc);
                return;
            }
            else
            {
                fail_job (job, _("Failed to spawn SSH process for destination stat"));
                return;
            }
        }
        else
        {
            struct stat st;
            mode_t target_mode = 0755;
            g_autofree gchar *target_user = NULL;
            g_autofree gchar *target_group = NULL;

            if (stat (job->dest_path, &st) == 0)
            {
                target_mode = st.st_mode & 07777;
                struct passwd *pw = getpwuid (st.st_uid);
                if (pw) target_user = g_strdup (pw->pw_name);
                struct group *gr = getgrgid (st.st_gid);
                if (gr) target_group = g_strdup (gr->gr_name);
            }

            launch_rsync_subprocess (job, target_mode, target_user, target_group);
            return;
        }
    }

    launch_rsync_subprocess (job, 0755, NULL, NULL);
}

/* -------------------------------------------------------------------------- */
/* Dialog & UI                                                                */
/* -------------------------------------------------------------------------- */

typedef struct {
    GtkWidget    *dialog;
    GFile        *dest_loc;
    gchar        *dest_path;
    gchar        *dest_host;
    TweaksConfig *cfg;

    GtkWidget *chk_inherit_perms;
    GtkWidget *radio_overwrite;
    GtkWidget *radio_update;
    GtkWidget *radio_ignore;
    GtkWidget *chk_delete;
    GtkWidget *chk_partial;
    GtkWidget *chk_exclude;
} RsyncDialogWidgets;

static void
on_dialog_destroy (GtkWidget *dialog, gpointer user_data)
{
    RsyncDialogWidgets *w = (RsyncDialogWidgets *) user_data;
    if (!w)
        return;

    g_clear_object (&w->dest_loc);
    g_free (w->dest_path);
    g_free (w->dest_host);
    g_clear_pointer (&w->cfg, tweaks_config_free);
    g_free (w);
}

static void
on_paste_confirm_clicked (GtkButton *btn, gpointer user_data)
{
    RsyncDialogWidgets *w = (RsyncDialogWidgets *) user_data;

    RsyncJob *job = g_new0 (RsyncJob, 1);
    job->last_pct = -1;
    job->progress = nautilus_progress_info_new ();
    job->cancellable = nautilus_progress_info_get_cancellable (job->progress);

    job->dest_loc = g_object_ref (w->dest_loc);
    job->dest_path = g_strdup (w->dest_path);
    job->dest_host = g_strdup (w->dest_host);
    job->src_host = g_strdup (g_clipboard.remote_host);

    job->cfg = g_steal_pointer (&w->cfg);

    for (GList *l = g_clipboard.paths; l != NULL; l = l->next)
        job->src_paths = g_list_append (job->src_paths, g_strdup ((const gchar *) l->data));

    job->inherit_perms = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_inherit_perms));
    job->update = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->radio_update));
    job->ignore_existing = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->radio_ignore));
    job->delete_extra = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_delete));
    job->partial = gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_partial));
    job->exclude = (w->chk_exclude != NULL) && gtk_check_button_get_active (GTK_CHECK_BUTTON (w->chk_exclude));

    gtk_window_destroy (GTK_WINDOW (w->dialog));
    start_rsync_pipeline (job);
}

G_MODULE_EXPORT void
tweaks_rsync_paste_show_dialog (GtkWindow *parent, GFile *target_location)
{
    if (!tweaks_rsync_can_paste_to_location (target_location))
        return;

    RsyncDialogWidgets *w = g_new0 (RsyncDialogWidgets, 1);
    w->dest_loc = g_object_ref (target_location);
    w->cfg = tweaks_config_load ();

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

    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start (box, 16);
    gtk_widget_set_margin_end (box, 16);
    gtk_widget_set_margin_top (box, 16);
    gtk_widget_set_margin_bottom (box, 16);
    gtk_window_set_child (GTK_WINDOW (w->dialog), box);

    /* Заголовки путей */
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

    /* 1. Блок взаимоисключающего разрешения конфликтов (Radio Group) */
    w->radio_overwrite = gtk_check_button_new_with_label (_("Overwrite if modified"));
    w->radio_update    = gtk_check_button_new_with_label (_("Overwrite only if source is newer (-u)"));
    w->radio_ignore    = gtk_check_button_new_with_label (_("Skip existing files (--ignore-existing)"));

    gtk_check_button_set_group (GTK_CHECK_BUTTON (w->radio_update), GTK_CHECK_BUTTON (w->radio_overwrite));
    gtk_check_button_set_group (GTK_CHECK_BUTTON (w->radio_ignore), GTK_CHECK_BUTTON (w->radio_overwrite));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->radio_overwrite), TRUE);

    gtk_box_append (GTK_BOX (box), w->radio_overwrite);
    gtk_box_append (GTK_BOX (box), w->radio_update);
    gtk_box_append (GTK_BOX (box), w->radio_ignore);

    gtk_box_append (GTK_BOX (box), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));

    /* 2. Дополнительные опции */
    w->chk_inherit_perms = gtk_check_button_new_with_label (_("Inherit target folder permissions"));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_inherit_perms), TRUE);
    gtk_box_append (GTK_BOX (box), w->chk_inherit_perms);

    w->chk_delete = gtk_check_button_new_with_label (_("Mirror target (delete files removed from source)"));
    gtk_box_append (GTK_BOX (box), w->chk_delete);

    w->chk_partial = gtk_check_button_new_with_label (_("Resume partially transferred files (--partial)"));
    gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_partial), TRUE);
    gtk_box_append (GTK_BOX (box), w->chk_partial);

    /* 3. Галочка Exclude с подсказкой шаблонов из конфига */
    if (w->cfg && w->cfg->rsync_exclude && w->cfg->rsync_exclude[0] != NULL)
    {
        GString *patterns = g_string_new (NULL);
        for (int i = 0; w->cfg->rsync_exclude[i] != NULL; i++)
        {
            if (i > 0)
                g_string_append (patterns, ", ");
            g_string_append (patterns, w->cfg->rsync_exclude[i]);
            if (patterns->len > 35)
            {
                g_string_append (patterns, "...");
                break;
            }
        }

        g_autofree gchar *exclude_lbl = g_strdup_printf (_("Exclude patterns (%s)"), patterns->str);
        g_string_free (patterns, TRUE);

        w->chk_exclude = gtk_check_button_new_with_label (exclude_lbl);
        gtk_check_button_set_active (GTK_CHECK_BUTTON (w->chk_exclude), TRUE);
        gtk_box_append (GTK_BOX (box), w->chk_exclude);
    }

    /* Кнопки действий с мнемониками */
    GtkWidget *btn_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign (btn_box, GTK_ALIGN_END);
    gtk_widget_set_margin_top (btn_box, 6);

    GtkWidget *btn_cancel = gtk_button_new_with_mnemonic (_("_Cancel"));
    GtkWidget *btn_paste  = gtk_button_new_with_mnemonic (_("_Paste"));
    gtk_widget_add_css_class (btn_paste, "suggested-action");

    g_signal_connect_swapped (btn_cancel, "clicked", G_CALLBACK (gtk_window_destroy), w->dialog);
    g_signal_connect (btn_paste, "clicked", G_CALLBACK (on_paste_confirm_clicked), w);

    gtk_box_append (GTK_BOX (btn_box), btn_cancel);
    gtk_box_append (GTK_BOX (btn_box), btn_paste);
    gtk_box_append (GTK_BOX (box), btn_box);

    g_signal_connect (w->dialog, "destroy", G_CALLBACK (on_dialog_destroy), w);

    gtk_window_present (GTK_WINDOW (w->dialog));
}