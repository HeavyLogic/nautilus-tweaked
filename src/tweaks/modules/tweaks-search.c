#define G_LOG_DOMAIN "tweaks-search"

#include <config.h>
#include "tweaks-search.h"
#include "nautilus-search-hit.h"
#include "nautilus-ui-utilities.h"
#include "nautilus-file-utilities.h"
#include "nautilus-search-popover.h"
#include "../utils/tweaks-config.h"
#include "../utils/tweaks-remote.h"
#include "../utils/tweaks-log.h"

#include <string.h>
#include <gio/gio.h>

typedef struct {
    NautilusSearchProvider *provider;
    NautilusQuery          *query;
    GFile                  *toplevel;
    GHashTable             *seen_uris;
    guint                   pending_tasks;
} AsyncSearchContext;

typedef struct {
    gchar   *fd_bin; /* "fd", "fdfind" или NULL */
    gboolean has_rg;
} RemoteCaps;

static GHashTable *g_remote_caps_cache = NULL;

/* -------------------------------------------------------------------------- */
/* Remote Capabilities Probe & Cache                                          */
/* -------------------------------------------------------------------------- */

static RemoteCaps *
get_remote_caps (const gchar *host)
{
    if (g_remote_caps_cache == NULL)
    {
        g_remote_caps_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
    }

    RemoteCaps *caps = g_hash_table_lookup (g_remote_caps_cache, host);
    if (caps != NULL)
        return caps;

    log_debug ("[SEARCH] Probing remote host '%s' for fd/rg...", host);

    g_autofree gchar *stdout_buf = NULL;
    g_autofree gchar *stderr_buf = NULL;
    g_autoptr (GError) error = NULL;
    gint exit_code = 0;

    gboolean ok = tweaks_remote_ssh_exec_sync (
        host,
        "command -v fd || command -v fdfind; command -v rg",
        3,
        &stdout_buf,
        &stderr_buf,
        &exit_code,
        &error
    );

    if (!ok || stdout_buf == NULL)
    {
        log_debug ("[SEARCH] SSH probe failed for host '%s': %s (exit=%d)",
                   host, error ? error->message : "unknown", exit_code);
        return NULL;
    }

    caps = g_new0 (RemoteCaps, 1);
    if (strstr (stdout_buf, "fdfind") != NULL)
        caps->fd_bin = g_strdup ("fdfind");
    else if (strstr (stdout_buf, "fd") != NULL)
        caps->fd_bin = g_strdup ("fd");

    if (strstr (stdout_buf, "rg") != NULL)
        caps->has_rg = TRUE;

    log_debug ("[SEARCH] Host '%s' probed: fd_bin='%s', has_rg=%d",
               host, caps->fd_bin ? caps->fd_bin : "none", caps->has_rg);

    g_hash_table_insert (g_remote_caps_cache, g_strdup (host), caps);
    return caps;
}

/* -------------------------------------------------------------------------- */
/* Output Processing & Hit Emitting                                           */
/* -------------------------------------------------------------------------- */

static void
process_output_buffer (AsyncSearchContext *ctx,
                       const char         *stdout_buf)
{
    if (stdout_buf == NULL || *stdout_buf == '\0')
        return;

    g_auto (GStrv) lines = g_strsplit (stdout_buf, "\n", -1);
    gboolean check_filters = (nautilus_query_has_mime_types (ctx->query) ||
                              nautilus_query_get_date_range (ctx->query) != NULL);
    GCancellable *cancellable = nautilus_search_provider_get_cancellable (ctx->provider);
    guint added_count = 0;

    for (int i = 0; lines[i] != NULL; i++)
    {
        char *line = g_strstrip (lines[i]);
        if (line[0] == '\0')
            continue;

        /* Убираем префикс ./ при наличии */
        while (g_str_has_prefix (line, "./"))
            line += 2;

        g_autoptr (GFile) file = NULL;
        if (g_path_is_absolute (line))
        {
            file = g_file_new_for_path (line);
        }
        else
        {
            file = g_file_resolve_relative_path (ctx->toplevel, line);
        }

        if (file == NULL)
            continue;

        g_autofree char *uri = g_file_get_uri (file);
        if (uri == NULL || g_hash_table_contains (ctx->seen_uris, uri))
            continue;

        if (check_filters)
        {
            g_autoptr (GFileInfo) info = g_file_query_info (file,
                                                            "standard::content-type,time::*",
                                                            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                            cancellable, NULL);
            if (info != NULL)
            {
                if (nautilus_query_has_mime_types (ctx->query))
                {
                    const char *mime = g_file_info_get_content_type (info);
                    if (!nautilus_query_matches_mime_type (ctx->query, mime))
                        continue;
                }

                g_autoptr (GPtrArray) date_range = nautilus_query_get_date_range (ctx->query);
                if (date_range != NULL)
                {
                    NautilusSearchTimeType type = nautilus_query_get_search_type (ctx->query);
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

        g_hash_table_add (ctx->seen_uris, g_strdup (uri));

        NautilusSearchHit *hit = nautilus_search_hit_new (uri);
        nautilus_search_hit_set_fts_rank (hit, 1.0);
        nautilus_search_provider_add_hit (ctx->provider, hit);
        added_count++;
    }

    log_debug ("[SEARCH] Buffer processed: +%u hits (unique total: %u)",
               added_count, g_hash_table_size (ctx->seen_uris));

    nautilus_search_provider_flush_hits (ctx->provider);
}

/* -------------------------------------------------------------------------- */
/* Subprocess Lifecycle & Async Communication                                 */
/* -------------------------------------------------------------------------- */

static void
on_subprocess_communicated (GObject      *source_object,
                            GAsyncResult *res,
                            gpointer      user_data)
{
    AsyncSearchContext *ctx = (AsyncSearchContext *) user_data;
    GSubprocess *proc = G_SUBPROCESS (source_object);
    g_autofree char *stdout_buf = NULL;
    g_autoptr (GError) error = NULL;

    GCancellable *cancellable = nautilus_search_provider_get_cancellable (ctx->provider);
    gulong handler_id = (gulong) GPOINTER_TO_SIZE (g_object_get_data (G_OBJECT (proc), "cancel-handler-id"));
    if (handler_id > 0 && cancellable != NULL)
    {
        g_cancellable_disconnect (cancellable, handler_id);
    }

    g_subprocess_communicate_utf8_finish (proc, res, &stdout_buf, NULL, &error);

    gboolean is_cancelled = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    gint exit_code = g_subprocess_get_if_exited (proc) ? g_subprocess_get_exit_status (proc) : -1;

    log_debug ("[SEARCH] Subprocess finished: cancelled=%d, exit_code=%d, error=%s",
               is_cancelled, exit_code, error ? error->message : "none");

    if (!is_cancelled && stdout_buf != NULL)
    {
        process_output_buffer (ctx, stdout_buf);
    }

    ctx->pending_tasks -= 1;
    if (ctx->pending_tasks == 0)
    {
        log_debug ("[SEARCH] All search tasks completed. Total unique hits: %u",
                   g_hash_table_size (ctx->seen_uris));

        nautilus_search_provider_finished (ctx->provider);
        g_hash_table_destroy (ctx->seen_uris);
        g_object_unref (ctx->toplevel);
        g_object_unref (ctx->provider);
        g_object_unref (ctx->query);
        g_free (ctx);
    }
}

static void
on_search_cancelled (GCancellable *cancellable,
                     GSubprocess  *proc)
{
    log_debug ("[SEARCH] Search cancelled by user -> Force killing subprocess");
    g_subprocess_force_exit (proc);
}

static void
spawn_async_task (GSubprocess        *proc,
                  AsyncSearchContext *ctx)
{
    GCancellable *cancellable = nautilus_search_provider_get_cancellable (ctx->provider);
    gulong cancel_handler_id = 0;

    if (g_cancellable_is_cancelled (cancellable))
    {
        log_debug ("[SEARCH] Task cancelled before launch");
        g_subprocess_force_exit (proc);
        ctx->pending_tasks -= 1;
        if (ctx->pending_tasks == 0)
        {
            nautilus_search_provider_finished (ctx->provider);
            g_hash_table_destroy (ctx->seen_uris);
            g_object_unref (ctx->toplevel);
            g_object_unref (ctx->provider);
            g_object_unref (ctx->query);
            g_free (ctx);
        }
        return;
    }

    if (cancellable != NULL)
    {
        cancel_handler_id = g_cancellable_connect (cancellable,
                                                   G_CALLBACK (on_search_cancelled),
                                                   g_object_ref (proc),
                                                   g_object_unref);
    }

    g_object_set_data (G_OBJECT (proc), "cancel-handler-id", GSIZE_TO_POINTER ((gsize) cancel_handler_id));

    g_subprocess_communicate_utf8_async (proc, NULL, cancellable,
                                         on_subprocess_communicated, ctx);
}

/* -------------------------------------------------------------------------- */
/* Local Search Spawners                                                      */
/* -------------------------------------------------------------------------- */

static void
launch_local_fd (GFile              *toplevel,
                 NautilusQuery      *query,
                 TweaksConfig       *config,
                 AsyncSearchContext *ctx)
{
    g_autofree char *top_path = g_file_get_path (toplevel);
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!top_path || !search_text || *search_text == '\0')
    {
        ctx->pending_tasks -= 1;
        return;
    }

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("fd"));
    g_ptr_array_add (argv, g_strdup ("-F"));
    g_ptr_array_add (argv, g_strdup ("-i"));

    if (show_hidden)
        g_ptr_array_add (argv, g_strdup ("--hidden"));

    if (show_hidden && config->blacklist)
    {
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
    g_ptr_array_add (argv, NULL);

    log_debug ("[SEARCH] Spawning local fd in '%s' for '%s'", top_path, search_text);

    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE
    );

    g_autoptr (GError) error = NULL;
    GSubprocess *proc = g_subprocess_launcher_spawnv (
        launcher, (const gchar * const *) argv->pdata, &error
    );
    g_ptr_array_free (argv, TRUE);

    if (error != NULL)
    {
        log_debug ("[SEARCH] Failed to spawn local fd: %s", error->message);
        ctx->pending_tasks -= 1;
        return;
    }

    spawn_async_task (proc, ctx);
    g_object_unref (proc);
}

static void
launch_local_rg (GFile              *toplevel,
                 NautilusQuery      *query,
                 TweaksConfig       *config,
                 AsyncSearchContext *ctx)
{
    g_autofree char *top_path = g_file_get_path (toplevel);
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!top_path || !search_text || *search_text == '\0')
    {
        ctx->pending_tasks -= 1;
        return;
    }

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("rg"));
    g_ptr_array_add (argv, g_strdup ("-l"));
    g_ptr_array_add (argv, g_strdup ("-i"));
    g_ptr_array_add (argv, g_strdup ("-F"));
    g_ptr_array_add (argv, g_strdup ("--no-messages"));

    if (show_hidden)
        g_ptr_array_add (argv, g_strdup ("--hidden"));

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
    g_ptr_array_add (argv, NULL);

    log_debug ("[SEARCH] Spawning local rg in '%s' for content '%s'", top_path, search_text);

    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE
    );

    g_autoptr (GError) error = NULL;
    GSubprocess *proc = g_subprocess_launcher_spawnv (
        launcher, (const gchar * const *) argv->pdata, &error
    );
    g_ptr_array_free (argv, TRUE);

    if (error != NULL)
    {
        log_debug ("[SEARCH] Failed to spawn local rg: %s", error->message);
        ctx->pending_tasks -= 1;
        return;
    }

    spawn_async_task (proc, ctx);
    g_object_unref (proc);
}

/* -------------------------------------------------------------------------- */
/* Remote Search Spawners (over SSH)                                          */
/* -------------------------------------------------------------------------- */

static void
launch_remote_fd (const gchar        *host,
                  const gchar        *fd_bin,
                  const gchar        *remote_path,
                  NautilusQuery      *query,
                  TweaksConfig       *config,
                  AsyncSearchContext *ctx)
{
    g_autofree char *search_text = nautilus_query_get_text (query);
    g_autofree char *quoted_text = g_shell_quote (search_text);
    g_autofree char *quoted_path = g_shell_quote (remote_path);

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GString *cmd = g_string_new ("");
    g_string_append_printf (cmd, "cd %s && %s -F -i", quoted_path, fd_bin);

    if (show_hidden)
        g_string_append (cmd, " --hidden");

    if (!recursive)
        g_string_append (cmd, " --max-depth 1");

    if (show_hidden && config->blacklist)
    {
        for (int i = 0; config->blacklist[i] != NULL; i++)
        {
            if (config->blacklist[i][0] != '\0')
            {
                const char *pat = (config->blacklist[i][0] == '!') ? config->blacklist[i] + 1 : config->blacklist[i];
                g_autofree char *qpat = g_shell_quote (pat);
                g_string_append_printf (cmd, " -E %s", qpat);
            }
        }
    }

    g_string_append_printf (cmd, " -- %s", quoted_text);

    log_debug ("[SEARCH] Remote fd on '%s': %s", host, cmd->str);

    g_autoptr (GError) error = NULL;
    GSubprocess *proc = tweaks_remote_ssh_spawn (
        host,
        cmd->str,
        15,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
        &error
    );
    g_string_free (cmd, TRUE);

    if (error != NULL)
    {
        log_debug ("[SEARCH] Failed to spawn remote fd: %s", error->message);
        ctx->pending_tasks -= 1;
        return;
    }

    spawn_async_task (proc, ctx);
    g_object_unref (proc);
}

static void
launch_remote_rg (const gchar        *host,
                  const gchar        *remote_path,
                  NautilusQuery      *query,
                  TweaksConfig       *config,
                  AsyncSearchContext *ctx)
{
    g_autofree char *search_text = nautilus_query_get_text (query);
    g_autofree char *quoted_text = g_shell_quote (search_text);
    g_autofree char *quoted_path = g_shell_quote (remote_path);

    gboolean recursive = nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GString *cmd = g_string_new ("");
    g_string_append_printf (cmd, "cd %s && rg -l -i -F --no-messages", quoted_path);

    if (show_hidden)
        g_string_append (cmd, " --hidden");

    if (!recursive)
        g_string_append (cmd, " --max-depth 1");

    if (config->max_filesize && g_strcmp0 (config->max_filesize, "0") != 0 && *config->max_filesize != '\0')
    {
        g_autofree char *qsize = g_shell_quote (config->max_filesize);
        g_string_append_printf (cmd, " --max-filesize %s", qsize);
    }

    if (config->content_blacklist)
    {
        for (int i = 0; config->content_blacklist[i] != NULL; i++)
        {
            if (config->content_blacklist[i][0] != '\0')
            {
                g_autofree char *qpat = g_shell_quote (config->content_blacklist[i]);
                g_string_append_printf (cmd, " -g %s", qpat);
            }
        }
    }

    if (show_hidden && config->blacklist)
    {
        for (int i = 0; config->blacklist[i] != NULL; i++)
        {
            if (config->blacklist[i][0] != '\0')
            {
                g_autofree char *qpat = g_shell_quote (config->blacklist[i]);
                g_string_append_printf (cmd, " -g %s", qpat);
            }
        }
    }

    g_string_append_printf (cmd, " -- %s", quoted_text);

    log_debug ("[SEARCH] Remote rg on '%s': %s", host, cmd->str);

    g_autoptr (GError) error = NULL;
    GSubprocess *proc = tweaks_remote_ssh_spawn (
        host,
        cmd->str,
        15,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
        &error
    );
    g_string_free (cmd, TRUE);

    if (error != NULL)
    {
        log_debug ("[SEARCH] Failed to spawn remote rg: %s", error->message);
        ctx->pending_tasks -= 1;
        return;
    }

    spawn_async_task (proc, ctx);
    g_object_unref (proc);
}

/* -------------------------------------------------------------------------- */
/* Main Search Dispatcher                                                     */
/* -------------------------------------------------------------------------- */

gboolean
nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                               GFile                  *toplevel,
                               NautilusQuery          *query)
{
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!search_text || *search_text == '\0')
        return FALSE;

    g_autofree char *toplevel_uri = g_file_get_uri (toplevel);
    log_debug ("[SEARCH] Query '%s' initiated at '%s'", search_text, toplevel_uri);

    g_autoptr (TweaksConfig) config = tweaks_config_load ();

    TweaksMountInfo *mount_info = tweaks_mount_info_get_for_location (toplevel);
    gboolean is_ssh = (mount_info != NULL &&
                       mount_info->mode == TWEAKS_FS_SSHFS &&
                       mount_info->ssh_host != NULL &&
                       strlen (mount_info->ssh_host) > 0);
    gboolean is_real_local = (g_file_is_native (toplevel) && !is_ssh);

    log_debug ("[SEARCH] Location evaluated: is_real_local=%d, is_ssh=%d (host=%s)",
               is_real_local, is_ssh, is_ssh ? mount_info->ssh_host : "none");

    /* 1. Если не локальный диск и не SSH (FTP, SMB, Google Drive) -> Нативный поиск Nautilus */
    if (!is_real_local && !is_ssh)
    {
        log_debug ("[SEARCH] Location is not native local nor SSH -> Fallback to native search");
        tweaks_mount_info_free (mount_info);
        return FALSE;
    }

    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);

    /* 2. Локальный SSD */
    if (is_real_local)
    {
        tweaks_mount_info_free (mount_info);

        AsyncSearchContext *ctx = g_new0 (AsyncSearchContext, 1);
        ctx->provider = g_object_ref (provider);
        ctx->query = g_object_ref (query);
        ctx->toplevel = g_object_ref (toplevel);
        ctx->seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

        if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
        {
            ctx->pending_tasks = 1;
            launch_local_fd (toplevel, query, config, ctx);
        }
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
        {
            ctx->pending_tasks = 1;
            launch_local_rg (toplevel, query, config, ctx);
        }
        else /* NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME */
        {
            ctx->pending_tasks = 2;
            launch_local_fd (toplevel, query, config, ctx);
            launch_local_rg (toplevel, query, config, ctx);
        }
        return TRUE;
    }

    /* 3. Удаленный SSH-сервер (sftp:// или смонтированный через sshfs) */
    RemoteCaps *caps = get_remote_caps (mount_info->ssh_host);
    if (caps == NULL)
    {
        log_debug ("[SEARCH] Remote host '%s' probe failed -> Fallback to native search",
                   mount_info->ssh_host);
        tweaks_mount_info_free (mount_info);
        return FALSE;
    }

    guint tasks = 0;
    if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
    {
        tasks = (caps->fd_bin != NULL) ? 1 : 0;
    }
    else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
    {
        tasks = caps->has_rg ? 1 : 0;
    }
    else /* NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME */
    {
        tasks = (caps->fd_bin != NULL ? 1 : 0) + (caps->has_rg ? 1 : 0);
    }

    if (tasks == 0)
    {
        log_debug ("[SEARCH] Host '%s' lacks required tools (fd=%s, rg=%d) for mode %d -> Fallback to native search",
                   mount_info->ssh_host, caps->fd_bin ? caps->fd_bin : "none", caps->has_rg, match_mode);
        tweaks_mount_info_free (mount_info);
        return FALSE;
    }

    g_autofree char *remote_path = tweaks_remote_resolve_location_path (toplevel);
    if (!remote_path || *remote_path == '\0')
        remote_path = g_strdup ("/");

    AsyncSearchContext *ctx = g_new0 (AsyncSearchContext, 1);
    ctx->provider = g_object_ref (provider);
    ctx->query = g_object_ref (query);
    ctx->toplevel = g_object_ref (toplevel);
    ctx->seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    ctx->pending_tasks = tasks;

    log_debug ("[SEARCH] Starting fast remote search on '%s' (path: '%s', tasks: %u)",
               mount_info->ssh_host, remote_path, tasks);

    if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
    {
        launch_remote_fd (mount_info->ssh_host, caps->fd_bin, remote_path, query, config, ctx);
    }
    else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
    {
        launch_remote_rg (mount_info->ssh_host, remote_path, query, config, ctx);
    }
    else
    {
        if (caps->fd_bin != NULL)
            launch_remote_fd (mount_info->ssh_host, caps->fd_bin, remote_path, query, config, ctx);
        if (caps->has_rg)
            launch_remote_rg (mount_info->ssh_host, remote_path, query, config, ctx);
    }

    tweaks_mount_info_free (mount_info);
    return TRUE;
}