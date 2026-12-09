#define G_LOG_DOMAIN "nautilus-search-ripgrep"

#include <config.h>
#include "nautilus-search-ripgrep.h"
#include "nautilus-search-hit.h"
#include "nautilus-ui-utilities.h"
#include "nautilus-file-utilities.h"
#include "nautilus-search-popover.h"

#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <glib.h>
#include <gio/gio.h>

#define FLUSH_TIME_SPAN (250 * G_TIME_SPAN_MILLISECOND)

#define STD_ATTRIBUTES \
        G_FILE_ATTRIBUTE_STANDARD_NAME "," \
        G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," \
        G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP "," \
        G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN "," \
        G_FILE_ATTRIBUTE_STANDARD_TYPE "," \
        G_FILE_ATTRIBUTE_TIME_MODIFIED "," \
        G_FILE_ATTRIBUTE_TIME_ACCESS "," \
        G_FILE_ATTRIBUTE_TIME_CREATED "," \
        G_FILE_ATTRIBUTE_ID_FILE

#define STD_ATTRIBUTES_WITH_CONTENT_TYPE \
        STD_ATTRIBUTES "," \
        G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE "," \
        G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE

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

static void
process_search_output (NautilusSearchProvider *provider,
                       int                     stdout_fd,
                       GPid                    pid,
                       const char             *uri_prefix,
                       NautilusQuery          *query,
                       GHashTable             *seen_uris)
{
    GCancellable *cancellable = nautilus_search_provider_get_cancellable (provider);
    GIOChannel *channel = g_io_channel_unix_new (stdout_fd);
    g_io_channel_set_encoding (channel, NULL, NULL);

    const char *attributes = nautilus_query_has_mime_types (query)
                             ? STD_ATTRIBUTES_WITH_CONTENT_TYPE : STD_ATTRIBUTES;
    NautilusSearchTimeType type = nautilus_query_get_search_type (query);
    g_autoptr (GPtrArray) date_range = nautilus_query_get_date_range (query);

    char *line = NULL;
    gsize length = 0;
    gint64 last_saved_time = g_get_monotonic_time ();

    while (!nautilus_search_provider_should_stop (provider) &&
           g_io_channel_read_line (channel, &line, &length, NULL, NULL) == G_IO_STATUS_NORMAL)
    {
        if (line != NULL)
        {
            g_strchomp (line);
            if (line[0] != '\0')
            {
                g_autoptr (GFile) file = NULL;
                if (uri_prefix != NULL)
                {
                    g_autofree char *full_uri = g_strconcat (uri_prefix, line, NULL);
                    file = g_file_new_for_uri (full_uri);
                }
                else
                {
                    file = g_file_new_for_path (line);
                }

                g_autofree char *uri = g_file_get_uri (file);

                /* ДЕДУПЛИКАЦИЯ: если файл уже был найден fd, пропускаем */
                if (!g_hash_table_contains (seen_uris, uri))
                {
                    g_autoptr (GFileInfo) info = g_file_query_info (file,
                                                                    attributes,
                                                                    G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                                    cancellable,
                                                                    NULL);
                    if (info != NULL)
                    {
                        gboolean matched = TRUE;

                        if (nautilus_query_has_mime_types (query))
                        {
                            const char *mime = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
                            if (!mime)
                                mime = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
                            matched = nautilus_query_matches_mime_type (query, mime);
                        }

                        g_autoptr (GDateTime) mtime = g_file_info_get_modification_date_time (info);
                        g_autoptr (GDateTime) atime = g_file_info_get_access_date_time (info);
                        g_autoptr (GDateTime) ctime = g_file_info_get_creation_date_time (info);

                        if (matched && date_range != NULL)
                        {
                            GDateTime *target_date = (type == NAUTILUS_SEARCH_TIME_TYPE_LAST_ACCESS) ? atime :
                                                     (type == NAUTILUS_SEARCH_TIME_TYPE_LAST_MODIFIED) ? mtime : ctime;
                            matched = nautilus_date_time_is_between_dates (target_date,
                                                                           g_ptr_array_index (date_range, 0),
                                                                           g_ptr_array_index (date_range, 1));
                        }

                        if (matched)
                        {
                            g_hash_table_add (seen_uris, g_strdup (uri));

                            NautilusSearchHit *hit = nautilus_search_hit_new (uri);
                            nautilus_search_hit_set_fts_rank (hit, 1.0);
                            nautilus_search_hit_set_modification_time (hit, mtime);
                            nautilus_search_hit_set_access_time (hit, atime);
                            nautilus_search_hit_set_creation_time (hit, ctime);

                            nautilus_search_provider_add_hit (provider, hit);
                        }
                    }
                }
            }
            g_free (line);
            line = NULL;
        }

        gint64 current_time = g_get_monotonic_time ();
        if (current_time - last_saved_time >= FLUSH_TIME_SPAN)
        {
            last_saved_time = current_time;
            nautilus_search_provider_flush_hits (provider);
        }
    }

    g_io_channel_shutdown (channel, FALSE, NULL);
    g_io_channel_unref (channel);
    close (stdout_fd);

    if (pid > 0)
    {
        kill (pid, SIGKILL);
        g_spawn_close_pid (pid);
    }

    nautilus_search_provider_flush_hits (provider);
}

/* 1. Поиск по ИМЕНАМ файлов и папок через FD */
static void
run_fd_search (NautilusSearchProvider *provider,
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
    g_ptr_array_add (argv, g_strdup ("fd"));
    g_ptr_array_add (argv, g_strdup ("-F")); /* Fixed string, не regex */
    g_ptr_array_add (argv, g_strdup ("-i")); /* Игнорировать регистр */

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
                    /* Убираем восклицательный знак для флага -E у fd */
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
    g_ptr_array_add (argv, NULL);

    gint stdout_fd = -1;
    GPid pid = 0;

    if (g_spawn_async_with_pipes (NULL, (char **) argv->pdata, NULL,
                                  G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                                  NULL, NULL, &pid, NULL, &stdout_fd, NULL, NULL))
    {
        process_search_output (provider, stdout_fd, pid, NULL, query, seen_uris);
    }
    g_ptr_array_free (argv, TRUE);
}

/* 2. Поиск по СОДЕРЖИМОМУ файлов через RIPGREP */
static void
run_ripgrep_search (NautilusSearchProvider *provider,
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
    g_ptr_array_add (argv, NULL);

    gint stdout_fd = -1;
    GPid pid = 0;

    if (g_spawn_async_with_pipes (NULL, (char **) argv->pdata, NULL,
                                  G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                                  NULL, NULL, &pid, NULL, &stdout_fd, NULL, NULL))
    {
        process_search_output (provider, stdout_fd, pid, NULL, query, seen_uris);
    }
    g_ptr_array_free (argv, TRUE);
}

/* 3. Удаленный поиск SFTP по SSH */
static void
run_remote_sftp_search (NautilusSearchProvider *provider,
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
        /* Пытаемся запустить fd на сервере, если есть, иначе find */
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
    g_ptr_array_add (argv, NULL);

    GString *prefix = g_string_new ("sftp://");
    if (user && *user != '\0')
        g_string_append_printf (prefix, "%s@", user);
    g_string_append (prefix, host);
    if (port > 0)
        g_string_append_printf (prefix, ":%d", port);

    g_autofree char *uri_prefix = g_string_free (prefix, FALSE);

    gint stdout_fd = -1;
    GPid pid = 0;

    if (g_spawn_async_with_pipes (NULL, (char **) argv->pdata, NULL,
                                  G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                                  NULL, NULL, &pid, NULL, &stdout_fd, NULL, NULL))
    {
        process_search_output (provider, stdout_fd, pid, uri_prefix, query, seen_uris);
    }
    g_ptr_array_free (argv, TRUE);
}

/* Главный диспетчер */
gboolean
nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                               GFile                  *toplevel,
                               NautilusQuery          *query)
{
    g_autofree char *uri = g_file_get_uri (toplevel);
    g_autofree char *ini_data = load_config_content ();

    g_autoptr (GHashTable) seen_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    NautilusSearchMatchMode match_mode = nautilus_query_get_match_mode (query);

    if (g_file_is_native (toplevel))
    {
        /* Режим 1: Только имя файла -> стреляет FD */
        if (match_mode == NAUTILUS_SEARCH_MATCH_FILENAME_ONLY)
        {
            run_fd_search (provider, toplevel, query, ini_data, seen_uris);
        }
        /* Режим 2: Имя и содержимое -> стреляют FD, затем RIPGREP */
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_AND_FILENAME)
        {
            run_fd_search (provider, toplevel, query, ini_data, seen_uris);
            run_ripgrep_search (provider, toplevel, query, ini_data, seen_uris);
        }
        /* Режим 3: Только содержимое -> стреляет RIPGREP */
        else if (match_mode == NAUTILUS_SEARCH_MATCH_CONTENT_ONLY)
        {
            run_ripgrep_search (provider, toplevel, query, ini_data, seen_uris);
        }

        g_idle_add_once ((GSourceOnceFunc) nautilus_search_provider_finished, provider);
        return TRUE;
    }

    if (g_str_has_prefix (uri, "sftp://") && nautilus_search_ripgrep_is_remote_enabled ())
    {
        run_remote_sftp_search (provider, toplevel, query, seen_uris);
        g_idle_add_once ((GSourceOnceFunc) nautilus_search_provider_finished, provider);
        return TRUE;
    }

    return FALSE;
}