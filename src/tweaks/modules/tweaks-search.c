#define G_LOG_DOMAIN "tweaks-search"

#include <config.h>
#include "tweaks-search.h"
#include "nautilus-search-hit.h"
#include "nautilus-ui-utilities.h"
#include "nautilus-file-utilities.h"
#include "nautilus-search-popover.h"
#include "../utils/tweaks-config.h"
#include "../utils/tweaks-remote.h"

#include <string.h>
#include <gio/gio.h>

typedef struct {
    NautilusSearchProvider *provider;
    NautilusQuery          *query;
    GHashTable             *seen_uris;
    char                   *uri_prefix;
    guint                  *pending_tasks;
} AsyncSearchContext;

static void
process_output_buffer (NautilusSearchProvider *provider,
                       const char             *stdout_buf,
                       const char             *uri_prefix,
                       NautilusQuery          *query,
                       GHashTable             *seen_uris)
{
    if (stdout_buf == NULL || *stdout_buf == '\0')
        return;

    g_auto (GStrv) lines = g_strsplit (stdout_buf, "\n", -1);
    gboolean check_filters = (nautilus_query_has_mime_types (query) ||
                              nautilus_query_get_date_range (query) != NULL);

    GCancellable *cancellable = nautilus_search_provider_get_cancellable (provider);

    for (int i = 0; lines[i] != NULL; i++)
    {
        char *line = g_strstrip (lines[i]);
        if (line[0] == '\0')
            continue;

        g_autoptr (GFile) file = NULL;
        g_autofree char *uri = NULL;

        if (uri_prefix != NULL)
        {
            uri = g_strconcat (uri_prefix, line, NULL);
            file = g_file_new_for_uri (uri);
        }
        else
        {
            file = g_file_new_for_path (line);
            uri = g_file_get_uri (file);
        }

        if (g_hash_table_contains (seen_uris, uri))
            continue;

        if (check_filters)
        {
            g_autoptr (GFileInfo) info = g_file_query_info (file,
                                                            "standard::content-type,time::*",
                                                            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                            cancellable, NULL);
            if (info != NULL)
            {
                if (nautilus_query_has_mime_types (query))
                {
                    const char *mime = g_file_info_get_content_type (info);
                    if (!nautilus_query_matches_mime_type (query, mime))
                        continue;
                }

                g_autoptr (GPtrArray) date_range = nautilus_query_get_date_range (query);
                if (date_range != NULL)
                {
                    NautilusSearchTimeType type = nautilus_query_get_search_type (query);
                    GDateTime *target_date = (type == NAUTILUS_SEARCH_TIME_TYPE_LAST_ACCESS) ?
                                             g_file_info_get_access_date_time (info) :
                                             g_file_info_get_modification_date_time (info);
                    if (!nautilus_date_time_is_between_dates (target_date,
                                                             g_ptr_array_index (date_range, 0),
                                                             g_ptr_array_index (date_range, 1)))
                    {
                        continue;
                    }
                }
            }
        }

        g_hash_table_add (seen_uris, g_strdup (uri));

        NautilusSearchHit *hit = nautilus_search_hit_new (uri);
        nautilus_search_hit_set_fts_rank (hit, 1.0);
        nautilus_search_provider_add_hit (provider, hit);
    }

    nautilus_search_provider_flush_hits (provider);
}

static void
on_subprocess_communicated (GObject      *source_object,
                            GAsyncResult *res,
                            gpointer      user_data)
{
    AsyncSearchContext *ctx = (AsyncSearchContext *) user_data;
    GSubprocess *proc = G_SUBPROCESS (source_object);
    g_autofree char *stdout_buf = NULL;
    g_autoptr (GError) error = NULL;

    /* Отписываемся от сигнала отмены, так как процесс уже завершился */
    GCancellable *cancellable = nautilus_search_provider_get_cancellable (ctx->provider);
    gulong handler_id = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (proc), "cancel-handler-id"));
    if (handler_id > 0 && cancellable != NULL)
    {
        g_cancellable_disconnect (cancellable, handler_id);
    }

    g_subprocess_communicate_utf8_finish (proc, res, &stdout_buf, NULL, &error);

    /*
     * ЕСЛИ ПОИСК БЫЛ ОТМЕНЕН (Esc или новый запрос):
     * Игнорируем остаточный вывод и ничего не добавляем в окно!
     */
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) && stdout_buf != NULL)
    {
        process_output_buffer (ctx->provider, stdout_buf, ctx->uri_prefix, ctx->query, ctx->seen_uris);
    }

    *(ctx->pending_tasks) -= 1;
    if (*(ctx->pending_tasks) == 0)
    {
        nautilus_search_provider_finished (ctx->provider);
        g_hash_table_destroy (ctx->seen_uris);
        g_free (ctx->uri_prefix);
        g_free (ctx->pending_tasks);
        g_object_unref (ctx->provider);
        g_object_unref (ctx->query);
        g_free (ctx);
    }
}

static void
on_search_cancelled (GCancellable *cancellable,
                     GSubprocess  *proc)
{
    /* Посылаем процессу немедленный сигнал на уничтожение (аналог kill -9) */
    g_subprocess_force_exit (proc);
}

static void
spawn_async_search_task (GPtrArray          *argv,
                         AsyncSearchContext *ctx)
{
    g_ptr_array_add (argv, NULL);

    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE
    );

    g_autoptr (GError) error = NULL;
    GSubprocess *proc = g_subprocess_launcher_spawnv (
        launcher, (const gchar * const *) argv->pdata, &error
    );

    if (error != NULL)
    {
        g_debug ("Failed to spawn async command: %s", error->message);
        *(ctx->pending_tasks) -= 1;
        return;
    }

    GCancellable *cancellable = nautilus_search_provider_get_cancellable (ctx->provider);
    gulong cancel_handler_id = 0;

    /*
     * Если отмена уже произошла до запуска — сразу убиваем
     */
    if (g_cancellable_is_cancelled (cancellable))
    {
        g_subprocess_force_exit (proc);
        *(ctx->pending_tasks) -= 1;
        g_object_unref (proc);
        return;
    }

    /*
     * Подписываемся на отмену: при Esc или новом поиске сработает on_search_cancelled
     */
    if (cancellable != NULL)
    {
        cancel_handler_id = g_cancellable_connect (cancellable,
                                                   G_CALLBACK (on_search_cancelled),
                                                   g_object_ref (proc),
                                                   g_object_unref);
    }

    /* Сохраняем handler_id, чтобы отписаться по нормальному завершению */
    g_object_set_data (G_OBJECT (proc), "cancel-handler-id", GUINT_TO_POINTER (cancel_handler_id));

    g_subprocess_communicate_utf8_async (proc, NULL,
                                         cancellable,
                                         on_subprocess_communicated, ctx);
    g_object_unref (proc);
}

static void
launch_fd (GFile *toplevel, NautilusQuery *query, TweaksConfig *config, AsyncSearchContext *ctx)
{
    g_autofree char *top_path = g_file_get_path (toplevel);
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!top_path || !search_text || *search_text == '\0')
        return;

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("fd"));
    g_ptr_array_add (argv, g_strdup ("-F"));
    g_ptr_array_add (argv, g_strdup ("-i"));

    if (show_hidden && config->blacklist)
    {
        g_ptr_array_add (argv, g_strdup ("--hidden"));
        for (int i = 0; config->blacklist[i] != NULL; i++)
        {
            if (config->blacklist[i][0] != '\0')
            {
                const char *pat = (config->blacklist[i][0] == '!') ? config->blacklist[i] + 1 : config->blacklist[i];
                g_ptr_array_add (argv, g_strdup ("-E"));
                g_ptr_array_add (argv, g_strdup (pat));
            }
        }
    }

    if (!recursive)
    {
        g_ptr_array_add (argv, g_strdup ("--max-depth"));
        g_ptr_array_add (argv, g_strdup ("1"));
    }

    g_ptr_array_add (argv, g_strdup ("--"));
    g_ptr_array_add (argv, g_strdup (search_text));
    g_ptr_array_add (argv, g_strdup (top_path));

    spawn_async_search_task (argv, ctx);
    g_ptr_array_free (argv, TRUE);
}

static void
launch_rg (GFile *toplevel, NautilusQuery *query, TweaksConfig *config, AsyncSearchContext *ctx)
{
    g_autofree char *top_path = g_file_get_path (toplevel);
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!top_path || !search_text || *search_text == '\0')
        return;

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("rg"));
    g_ptr_array_add (argv, g_strdup ("-l"));
    g_ptr_array_add (argv, g_strdup ("-i"));
    g_ptr_array_add (argv, g_strdup ("-F"));
    g_ptr_array_add (argv, g_strdup ("--no-messages"));

    if (config->max_filesize && g_strcmp0 (config->max_filesize, "0") != 0 && *config->max_filesize != '\0')
    {
        g_ptr_array_add (argv, g_strdup ("--max-filesize"));
        g_ptr_array_add (argv, g_strdup (config->max_filesize));
    }

    if (config->content_blacklist)
    {
        for (int i = 0; config->content_blacklist[i] != NULL; i++)
        {
            if (config->content_blacklist[i][0] != '\0')
            {
                g_ptr_array_add (argv, g_strdup ("-g"));
                g_ptr_array_add (argv, g_strdup (config->content_blacklist[i]));
            }
        }
    }

    if (show_hidden && config->blacklist)
    {
        g_ptr_array_add (argv, g_strdup ("--hidden"));
        for (int i = 0; config->blacklist[i] != NULL; i++)
        {
            if (config->blacklist[i][0] != '\0')
            {
                g_ptr_array_add (argv, g_strdup ("-g"));
                g_ptr_array_add (argv, g_strdup (config->blacklist[i]));
            }
        }
    }

    if (!recursive)
    {
        g_ptr_array_add (argv, g_strdup ("--max-depth"));
        g_ptr_array_add (argv, g_strdup ("1"));
    }

    g_ptr_array_add (argv, g_strdup ("--"));
    g_ptr_array_add (argv, g_strdup (search_text));
    g_ptr_array_add (argv, g_strdup (top_path));

    spawn_async_search_task (argv, ctx);
    g_ptr_array_free (argv, TRUE);
}

/* Универсальный запуск поиска на сервере через SSH (работает для sftp:// и для /mnt/Remote/) */
static void
launch_remote_ssh (GFile *toplevel, NautilusQuery *query, TweaksMountInfo *mount_info, AsyncSearchContext *ctx)
{
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!mount_info->ssh_host || !search_text || *search_text == '\0')
        return;

    /* Определяем реальный путь на сервере (например, /var/www) */
    g_autofree char *remote_path = tweaks_remote_resolve_location_path (toplevel);
    if (!remote_path)
        remote_path = g_strdup ("/");

    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);
    gboolean recursive = nautilus_query_recursive (query);

    GString *remote_cmd = g_string_new ("");
    if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
    {
        g_string_append_printf (remote_cmd, "rg --no-messages -l -i -F -- '%s'", search_text);
    }
    else
    {
        /* Если на сервере есть fd — используем его, иначе быстрый find */
        g_string_append_printf (remote_cmd,
                                "if command -v fd >/dev/null 2>&1; then fd -F -i '%s'; "
                                "else find . -iname '*%s*'; fi",
                                search_text, search_text);
    }

    if (show_hidden)
        g_string_append (remote_cmd, " --hidden");

    if (!recursive)
        g_string_append (remote_cmd, " --max-depth 1");

    g_string_append_printf (remote_cmd, " '%s'", remote_path);

    /*
     * Префикс для обратной склейки:
     * Если это GVfs (sftp://host/path) -> префикс sftp://host
     * Если это SSHFS папка (/mnt/Remote/host/path) -> префикс /mnt/Remote/host
     */
    g_autofree char *toplevel_uri = g_file_get_uri (toplevel);
    if (g_str_has_prefix (toplevel_uri, "sftp://"))
    {
        ctx->uri_prefix = g_strdup_printf ("sftp://%s", mount_info->ssh_host);
    }
    else if (mount_info->mount_point)
    {
        ctx->uri_prefix = g_strdup (mount_info->mount_point);
    }

    /* Запускаем SSH-команду через наш хелпер из tweaks-remote! */
    g_autoptr (GError) error = NULL;
    GSubprocess *proc = tweaks_remote_ssh_spawn (
        mount_info->ssh_host,
        remote_cmd->str,
        15,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
        &error
    );

    g_string_free (remote_cmd, TRUE);

    if (error != NULL)
    {
        g_debug ("Failed to spawn remote search: %s", error->message);
        *(ctx->pending_tasks) -= 1;
        return;
    }

    g_subprocess_communicate_utf8_async (proc, NULL,
                                         nautilus_search_provider_get_cancellable (ctx->provider),
                                         on_subprocess_communicated, ctx);
    g_object_unref (proc);
}

/* Главный диспетчер глубокого поиска */
gboolean
nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                               GFile                  *toplevel,
                               NautilusQuery          *query)
{
    g_autoptr (TweaksConfig) config = tweaks_config_load ();
    g_autoptr (TweaksMountInfo) mount_info = tweaks_mount_info_get_for_location (toplevel);

    gboolean is_ssh = (mount_info != NULL &&
                       mount_info->mode == TWEAKS_FS_SSHFS &&
                       mount_info->ssh_host != NULL);
    gboolean is_real_local = (g_file_is_native (toplevel) && !is_ssh);

    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);

    AsyncSearchContext *ctx = g_new0 (AsyncSearchContext, 1);
    ctx->provider = g_object_ref (provider);
    ctx->query = g_object_ref (query);
    ctx->seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    ctx->uri_prefix = NULL;
    ctx->pending_tasks = g_new0 (guint, 1);

    /* 1. Честный локальный SSD */
    if (is_real_local)
    {
        if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
        {
            *(ctx->pending_tasks) = 1;
            launch_fd (toplevel, query, config, ctx);
        }
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME)
        {
            *(ctx->pending_tasks) = 2;
            launch_fd (toplevel, query, config, ctx);
            launch_rg (toplevel, query, config, ctx);
        }
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
        {
            *(ctx->pending_tasks) = 1;
            launch_rg (toplevel, query, config, ctx);
        }
        return TRUE;
    }

    /* 2. Удаленный SSH-сервер (sftp:// или смонтированный через sshfs) */
    if (is_ssh && config->search_with_ripgrep)
    {
        *(ctx->pending_tasks) = 1;
        launch_remote_ssh (toplevel, query, mount_info, ctx);
        return TRUE;
    }

    g_hash_table_destroy (ctx->seen_uris);
    g_free (ctx->pending_tasks);
    g_object_unref (ctx->provider);
    g_object_unref (ctx->query);
    g_free (ctx);

    return FALSE;
}