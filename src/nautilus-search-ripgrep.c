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
    const char             *uri_prefix;
} SearchTaskData;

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

gboolean
nautilus_search_ripgrep_is_remote_enabled (void)
{
    g_autofree char *ini_data = load_config_content ();
    if (!ini_data)
        return TRUE;

    g_auto (GStrv) lines = g_strsplit (ini_data, "\n", -1);
    gboolean in_remote = FALSE;

    for (int i = 0; lines[i] != NULL; i++)
    {
        char *line = g_strstrip (lines[i]);
        if (line[0] == '[')
        {
            in_remote = g_str_has_prefix (line, "[Remote]");
            continue;
        }
        if (in_remote && g_str_has_prefix (line, "search_with_ripgrep"))
        {
            char *eq = strchr (line, '=');
            if (eq != NULL)
            {
                char *val = g_strstrip (eq + 1);
                return (g_ascii_strcasecmp (val, "true") == 0 || g_strcmp0 (val, "1") == 0);
            }
        }
    }
    return TRUE;
}

/*
 * БЫСТРЫЙ ПАРСИНГ БУФЕРА В ПАМЯТИ
 * Никаких дисковых stat(), если фильтры по дате/MIME не включены!
 */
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
    g_autoptr (GPtrArray) hits = g_ptr_array_new_with_free_func (g_object_unref);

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

        /* Дедупликация на лету */
        if (g_hash_table_contains (seen_uris, uri))
            continue;

        /* Если включены тяжелые фильтры — опрашиваем метаданные, иначе FAST PATH */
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
run_subprocess_collector (GPtrArray              *argv,
                          NautilusSearchProvider *provider,
                          const char             *uri_prefix,
                          NautilusQuery          *query,
                          GHashTable             *seen_uris)
{
    g_ptr_array_add (argv, NULL);

    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE
    );

    g_autoptr (GError) error = NULL;
    g_autoptr (GSubprocess) proc = g_subprocess_launcher_spawnv (
        launcher, (const gchar * const *) argv->pdata, &error
    );

    if (error != NULL)
    {
        g_debug ("Failed to spawn search command: %s", error->message);
        return;
    }

    g_autofree gchar *stdout_buf = NULL;
    g_subprocess_communicate_utf8 (proc, NULL, NULL, &stdout_buf, NULL, NULL);

    process_output_buffer (provider, stdout_buf, uri_prefix, query, seen_uris);
}

/* Формирование команды FD */
static void
execute_fd (NautilusSearchProvider *provider,
            GFile                  *toplevel,
            NautilusQuery          *query,
            const char             *ini_data,
            GHashTable             *seen_uris,
            gboolean                force_depth_one)
{
    g_autofree char *top_path = g_file_get_path (toplevel);
    g_autofree char *search_text = nautilus_query_get_text (query);
    if (!top_path || !search_text || *search_text == '\0')
        return;

    gboolean recursive = force_depth_one ? FALSE : nautilus_query_recursive (query);
    gboolean show_hidden = nautilus_query_get_show_hidden_files (query);

    GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
    g_ptr_array_add (argv, g_strdup ("fd"));
    g_ptr_array_add (argv, g_strdup ("-F")); /* Искать точную подстроку */
    g_ptr_array_add (argv, g_strdup ("-i")); /* Регистронезависимо */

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

    run_subprocess_collector (argv, provider, NULL, query, seen_uris);
    g_ptr_array_free (argv, TRUE);
}

/* Формирование команды RIPGREP */
static void
execute_rg (NautilusSearchProvider *provider,
            GFile                  *toplevel,
            NautilusQuery          *query,
            const char             *ini_data,
            GHashTable             *seen_uris)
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

    run_subprocess_collector (argv, provider, NULL, query, seen_uris);
    g_ptr_array_free (argv, TRUE);
}

/* Удаленный поиск по SFTP */
static void
execute_remote_sftp (NautilusSearchProvider *provider,
                     GFile                  *toplevel,
                     NautilusQuery          *query,
                     GHashTable             *seen_uris)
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

    g_autofree char *uri_prefix = g_string_free (prefix, FALSE);

    run_subprocess_collector (argv, provider, uri_prefix, query, seen_uris);
    g_ptr_array_free (argv, TRUE);
}

/*
 * ДИСПЕТЧЕР ПОИСКА
 */
gboolean
nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                               GFile                  *toplevel,
                               NautilusQuery          *query)
{
    g_autofree char *uri = g_file_get_uri (toplevel);
    g_autofree char *ini_data = load_config_content ();

    g_autoptr (GHashTable) seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    gboolean is_current_folder_only = nautilus_query_get_current_folder_only (query);
    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);

    if (g_file_is_native (toplevel))
    {
        /*
         * РЕЖИМ 1: «Быстрый фильтр папки» (Ctrl+E включен)
         * СТРОГО ПО ИМЕНАМ! Никакого grep по содержимому .sql или видеофайлов!
         */
        if (is_current_folder_only)
        {
            execute_fd (provider, toplevel, query, ini_data, seen_uris, TRUE);
        }
        /*
         * РЕЖИМ 2: Глубокий поиск
         */
        else
        {
            if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
            {
                execute_fd (provider, toplevel, query, ini_data, seen_uris, FALSE);
            }
            else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME)
            {
                execute_fd (provider, toplevel, query, ini_data, seen_uris, FALSE);
                execute_rg (provider, toplevel, query, ini_data, seen_uris);
            }
            else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
            {
                execute_rg (provider, toplevel, query, ini_data, seen_uris);
            }
        }

        g_idle_add_once ((GSourceOnceFunc) nautilus_search_provider_finished, provider);
        return TRUE;
    }

    if (g_str_has_prefix (uri, "sftp://") && nautilus_search_ripgrep_is_remote_enabled ())
    {
        execute_remote_sftp (provider, toplevel, query, seen_uris);
        g_idle_add_once ((GSourceOnceFunc) nautilus_search_provider_finished, provider);
        return TRUE;
    }

    return FALSE;
}