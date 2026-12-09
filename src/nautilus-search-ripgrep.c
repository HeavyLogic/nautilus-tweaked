#define G_LOG_DOMAIN "nautilus-search-ripgrep"

#include <config.h>
#include "nautilus-search-ripgrep.h"
#include "nautilus-search-hit.h"
#include "nautilus-ui-utilities.h"
#include "nautilus-file-utilities.h"
#include "nautilus-search-popover.h"

#include <string.h>
#include <gio/gio.h>

typedef struct {
    NautilusSearchProvider *provider;
    NautilusQuery          *query;
    GHashTable             *seen_uris;
    char                   *uri_prefix;
    guint                  *pending_tasks;
} AsyncSearchContext;

static char *
load_config_content (void)
{
    g_autofree char *conf_path = g_build_filename (g_get_user_config_dir (), "nautilus-tweaked", "config.ini", NULL);
    char *contents = NULL;

    if (g_file_get_contents (conf_path, &contents, NULL, NULL))
        return contents;

    return NULL;
}

static char **
parse_ini_array (const char *ini_data, const char *section, const char *key)
{
    if (!ini_data || !section || !key)
        return NULL;

    g_autoptr (GPtrArray) results = g_ptr_array_new_with_free_func (g_free);
    g_autofree char *target_section = g_strdup_printf ("[%s]", section);
    g_autofree char *target_prefix = g_strdup_printf ("%s[]", key);
    g_auto (GStrv) lines = g_strsplit (ini_data, "\n", -1);
    gboolean in_target = FALSE;

    for (int i = 0; lines[i] != NULL; i++)
    {
        char *line = g_strstrip (lines[i]);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#')
            continue;

        if (line[0] == '[')
        {
            if (g_str_has_prefix (line, target_section))
                in_target = TRUE;
            else if (in_target)
                break;
            continue;
        }

        if (!in_target)
            continue;

        if (g_str_has_prefix (line, target_prefix))
        {
            char *eq = strchr (line, '=');
            if (eq != NULL)
            {
                char *val = g_strstrip (eq + 1);
                gsize len = strlen (val);
                if (len >= 2 && ((val[0] == '"' && val[len - 1] == '"') ||
                                 (val[0] == '\'' && val[len - 1] == '\'')))
                {
                    val[len - 1] = '\0';
                    val++;
                }
                if (val[0] != '\0')
                    g_ptr_array_add (results, g_strdup (val));
            }
        }
    }

    if (results->len == 0)
        return NULL;

    g_ptr_array_add (results, NULL);
    return (char **) g_ptr_array_free (g_steal_pointer (&results), FALSE);
}

static char *
parse_ini_string (const char *ini_data, const char *section, const char *key, const char *def)
{
    if (!ini_data || !section || !key)
        return g_strdup (def);

    g_autofree char *target_section = g_strdup_printf ("[%s]", section);
    g_auto (GStrv) lines = g_strsplit (ini_data, "\n", -1);
    gboolean in_target = FALSE;

    for (int i = 0; lines[i] != NULL; i++)
    {
        char *line = g_strstrip (lines[i]);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#')
            continue;

        if (line[0] == '[')
        {
            in_target = g_str_has_prefix (line, target_section);
            continue;
        }

        if (in_target && g_str_has_prefix (line, key))
        {
            char *eq = strchr (line, '=');
            if (eq != NULL)
            {
                char *val = g_strstrip (eq + 1);
                gsize len = strlen (val);
                if (len >= 2 && ((val[0] == '"' && val[len - 1] == '"') ||
                                 (val[0] == '\'' && val[len - 1] == '\'')))
                {
                    val[len - 1] = '\0';
                    val++;
                }
                if (val[0] != '\0')
                    return g_strdup (val);
            }
        }
    }

    return g_strdup (def);
}

gboolean
nautilus_search_ripgrep_is_remote_enabled (void)
{
    g_autofree char *ini_data = load_config_content ();
    if (!ini_data)
        return TRUE;

    g_autofree char *val = parse_ini_string (ini_data, "Remote", "search_with_ripgrep", "true");
    return (g_ascii_strcasecmp (val, "true") == 0 || g_strcmp0 (val, "1") == 0);
}

/* Парсинг буфера в памяти без блокировок интерфейса */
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

    g_subprocess_communicate_utf8_finish (proc, res, &stdout_buf, NULL, NULL);

    if (stdout_buf != NULL)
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

    g_subprocess_communicate_utf8_async (proc, NULL,
                                         nautilus_search_provider_get_cancellable (ctx->provider),
                                         on_subprocess_communicated, ctx);
    g_object_unref (proc);
}

/* Команда FD */
static void
launch_fd (GFile *toplevel, NautilusQuery *query, const char *ini_data, AsyncSearchContext *ctx)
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

    if (show_hidden)
    {
        g_ptr_array_add (argv, g_strdup ("--hidden"));
        g_auto (GStrv) blacklist = parse_ini_array (ini_data, "General", "blacklist");
        if (blacklist)
        {
            for (int i = 0; blacklist[i] != NULL; i++)
            {
                if (blacklist[i][0] != '\0')
                {
                    const char *pat = (blacklist[i][0] == '!') ? blacklist[i] + 1 : blacklist[i];
                    g_ptr_array_add (argv, g_strdup ("-E"));
                    g_ptr_array_add (argv, g_strdup (pat));
                }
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

/* Команда RIPGREP */
static void
launch_rg (GFile *toplevel, NautilusQuery *query, const char *ini_data, AsyncSearchContext *ctx)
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

    /* Ограничение по размеру файла (по умолчанию 20M) */
    g_autofree char *max_filesize = parse_ini_string (ini_data, "General", "max_filesize", "20M");
    if (g_strcmp0 (max_filesize, "0") != 0 && *max_filesize != '\0')
    {
        g_ptr_array_add (argv, g_strdup ("--max-filesize"));
        g_ptr_array_add (argv, g_strdup (max_filesize));
    }

    /* 1. Черный список бинарных расширений для поиска по контенту */
    g_auto (GStrv) content_blacklist = parse_ini_array (ini_data, "General", "content_blacklist");
    if (content_blacklist)
    {
        for (int i = 0; content_blacklist[i] != NULL; i++)
        {
            if (content_blacklist[i][0] != '\0')
            {
                g_ptr_array_add (argv, g_strdup ("-g"));
                g_ptr_array_add (argv, g_strdup (content_blacklist[i]));
            }
        }
    }

    /* 2. Черный список папок (при поиске со скрытыми файлами) */
    if (show_hidden)
    {
        g_ptr_array_add (argv, g_strdup ("--hidden"));
        g_auto (GStrv) blacklist = parse_ini_array (ini_data, "General", "blacklist");
        if (blacklist)
        {
            for (int i = 0; blacklist[i] != NULL; i++)
            {
                if (blacklist[i][0] != '\0')
                {
                    g_ptr_array_add (argv, g_strdup ("-g"));
                    g_ptr_array_add (argv, g_strdup (blacklist[i]));
                }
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

/* Удаленный поиск SFTP по SSH */
static void
launch_remote_sftp (GFile *toplevel, NautilusQuery *query, AsyncSearchContext *ctx)
{
    g_autofree char *uri_str = g_file_get_uri (toplevel);
    g_autoptr (GUri) uri = g_uri_parse (uri_str, G_URI_FLAGS_NONE, NULL);
    if (!uri)
        return;

    const char *host = g_uri_get_host (uri);
    const char *user = g_uri_get_user (uri);
    int port = g_uri_get_port (uri);
    const char *path = g_uri_get_path (uri);

    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!host || !path || !search_text || *search_text == '\0')
        return;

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
        g_string_append_printf (remote_cmd, "command -v fd >/dev/null && fd -F -i '%s'", search_text);
    }

    if (show_hidden)
        g_string_append (remote_cmd, " --hidden");

    if (!recursive)
        g_string_append (remote_cmd, " --max-depth 1");

    g_string_append_printf (remote_cmd, " '%s'", path);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("ssh"));
    if (port > 0)
    {
        g_ptr_array_add (argv, g_strdup ("-p"));
        g_ptr_array_add (argv, g_strdup_printf ("%d", port));
    }

    if (user && *user != '\0')
        g_ptr_array_add (argv, g_strdup_printf ("%s@%s", user, host));
    else
        g_ptr_array_add (argv, g_strdup (host));

    g_ptr_array_add (argv, g_string_free (remote_cmd, FALSE));

    GString *prefix = g_string_new ("sftp://");
    if (user && *user != '\0')
        g_string_append_printf (prefix, "%s@", user);
    g_string_append (prefix, host);
    if (port > 0)
        g_string_append_printf (prefix, ":%d", port);

    ctx->uri_prefix = g_string_free (prefix, FALSE);

    spawn_async_search_task (argv, ctx);
    g_ptr_array_free (argv, TRUE);
}

/* Главная точка входа для глубокого поиска */
gboolean
nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                               GFile                  *toplevel,
                               NautilusQuery          *query)
{
    g_autofree char *uri = g_file_get_uri (toplevel);
    g_autofree char *ini_data = load_config_content ();

    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);

    AsyncSearchContext *ctx = g_new0 (AsyncSearchContext, 1);
    ctx->provider = g_object_ref (provider);
    ctx->query = g_object_ref (query);
    ctx->seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    ctx->uri_prefix = NULL;
    ctx->pending_tasks = g_new0 (guint, 1);

    if (g_file_is_native (toplevel))
    {
        if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
        {
            *(ctx->pending_tasks) = 1;
            launch_fd (toplevel, query, ini_data, ctx);
        }
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME)
        {
            *(ctx->pending_tasks) = 2;
            launch_fd (toplevel, query, ini_data, ctx);
            launch_rg (toplevel, query, ini_data, ctx);
        }
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
        {
            *(ctx->pending_tasks) = 1;
            launch_rg (toplevel, query, ini_data, ctx);
        }
        return TRUE;
    }

    if (g_str_has_prefix (uri, "sftp://") && nautilus_search_ripgrep_is_remote_enabled ())
    {
        *(ctx->pending_tasks) = 1;
        launch_remote_sftp (toplevel, query, ctx);
        return TRUE;
    }

    g_hash_table_destroy (ctx->seen_uris);
    g_free (ctx->pending_tasks);
    g_object_unref (ctx->provider);
    g_object_unref (ctx->query);
    g_free (ctx);

    return FALSE;
}