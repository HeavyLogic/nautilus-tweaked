#include "tweaks-config.h"

#define GETTEXT_PACKAGE "nautilus-tweaked"
#include <glib/gi18n-lib.h>
#include <libintl.h>

#include <gio/gio.h>
#include <string.h>

#define LOCALEDIR "/usr/share/locale"

void
tweaks_i18n_init (void)
{
    static gsize initialized = 0;

    /* Thread-safe one-time initialization */
    if (g_once_init_enter (&initialized))
    {
        bindtextdomain (GETTEXT_PACKAGE, LOCALEDIR);
        bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
        g_once_init_leave (&initialized, 1);
    }
}

static const gchar default_config_content[] =
    "[General]\n"
    "# Terminal emulator (kgx, ptyxis, ghostty, alacritty, kitty, foot; supports wrappers)\n"
    "terminal = kgx\n\n"
    "# IDE / code editor for opening projects (code, zed, pycharm, subl)\n"
    "ide = code\n\n"
    "# Shorten $HOME to ~ when copying paths (true / false)\n"
    "shorten_home = true\n\n"
    "# Resolve symlinks to the real target file path (true / false)\n"
    "resolve_symlinks = true\n\n"
    "# Mode for editing files as root: \"tui\" (terminal editor) or \"admin\" (GUI editor via admin://)\n"
    "root_editor_mode = tui\n\n"
    "# Command template for editing files as root in TUI mode (%f will be replaced by quoted path)\n"
    "root_editor_cmd = kgx -e sudo micro %f\n\n"
    "# GUI text editor for editing files as root in \"admin\" mode\n"
    "root_editor_gui = gnome-text-editor\n\n"
    "# Maximum file size for content search (20M, 50M, 100M, 0 - unlimited)\n"
    "max_filesize = 20M\n\n"
    "# Blacklist directories for search\n"
    "blacklist[] = \"!**/.snapshots/**\"\n"
    "blacklist[] = \"!**/.snapshot/**\"\n"
    "blacklist[] = \"!**/.Trash-*/**\"\n"
    "blacklist[] = \"!**/Trash/**\"\n"
    "blacklist[] = \"!**/.git/**\"\n"
    "blacklist[] = \"!**/.hg/**\"\n"
    "blacklist[] = \"!**/.svn/**\"\n"
    "blacklist[] = \"!**/.cache/**\"\n"
    "blacklist[] = \"!**/.var/**\"\n"
    "blacklist[] = \"!**/node_modules/**\"\n"
    "blacklist[] = \"!**/.npm/**\"\n"
    "blacklist[] = \"!**/.yarn/**\"\n"
    "blacklist[] = \"!**/.venv/**\"\n"
    "blacklist[] = \"!**/venv/**\"\n"
    "blacklist[] = \"!**/__pycache__/**\"\n"
    "blacklist[] = \"!**/.cargo/**\"\n"
    "blacklist[] = \"!**/.rustup/**\"\n"
    "blacklist[] = \"!**/.wine/**\"\n"
    "blacklist[] = \"!**/.steam/**\"\n"
    "blacklist[] = \"!**/lost+found/**\"\n\n"
    "# Extensions excluded from content grep\n"
    "content_blacklist[] = \"!*.exe\"\n"
    "content_blacklist[] = \"!*.dll\"\n"
    "content_blacklist[] = \"!*.so\"\n"
    "content_blacklist[] = \"!*.dylib\"\n"
    "content_blacklist[] = \"!*.bin\"\n"
    "content_blacklist[] = \"!*.o\"\n"
    "content_blacklist[] = \"!*.a\"\n"
    "content_blacklist[] = \"!*.iso\"\n"
    "content_blacklist[] = \"!*.img\"\n"
    "content_blacklist[] = \"!*.qcow2\"\n"
    "content_blacklist[] = \"!*.vmdk\"\n"
    "content_blacklist[] = \"!*.zip\"\n"
    "content_blacklist[] = \"!*.tar*\"\n"
    "content_blacklist[] = \"!*.7z\"\n"
    "content_blacklist[] = \"!*.rar\"\n"
    "content_blacklist[] = \"!*.gz\"\n"
    "content_blacklist[] = \"!*.xz\"\n"
    "content_blacklist[] = \"!*.bz2\"\n"
    "content_blacklist[] = \"!*.deb\"\n"
    "content_blacklist[] = \"!*.rpm\"\n"
    "content_blacklist[] = \"!*.jar\"\n"
    "content_blacklist[] = \"!*.png\"\n"
    "content_blacklist[] = \"!*.jpg\"\n"
    "content_blacklist[] = \"!*.jpeg\"\n"
    "content_blacklist[] = \"!*.gif\"\n"
    "content_blacklist[] = \"!*.webp\"\n"
    "content_blacklist[] = \"!*.ico\"\n"
    "content_blacklist[] = \"!*.mp4\"\n"
    "content_blacklist[] = \"!*.mkv\"\n"
    "content_blacklist[] = \"!*.avi\"\n"
    "content_blacklist[] = \"!*.mov\"\n"
    "content_blacklist[] = \"!*.mp3\"\n"
    "content_blacklist[] = \"!*.ogg\"\n"
    "content_blacklist[] = \"!*.flac\"\n"
    "content_blacklist[] = \"!*.wav\"\n"
    "content_blacklist[] = \"!*.pdf\"\n"
    "content_blacklist[] = \"!*.ttf\"\n"
    "content_blacklist[] = \"!*.otf\"\n"
    "content_blacklist[] = \"!*.woff*\"\n"
    "content_blacklist[] = \"!*.sqlite*\"\n"
    "content_blacklist[] = \"!*.db\"\n\n"
    "[Remote]\n"
    "# Resolve paths on mounted remote servers to real remote server paths (true / false)\n"
    "resolve_remotes = true\n\n"
    "# SFTP backend: \"gvfs\" or \"sshfs\"\n"
    "sftp_backend = gvfs\n\n"
    "# Allowed directories for sshfs\n"
    "remote_dirs = /mnt/Remote\n\n"
    "# Emblem for mounted directories\n"
    "emblem = globe\n\n"
    "# Pre-calculate total size for accurate rsync progress (true / false)\n"
    "rsync_no_inc_recursive = true\n\n"
    "# Compress data during network rsync transfers (true / false)\n"
    "rsync_compress_remote = true\n\n"
    "# Exclude directories and patterns from rsync\n"
    "rsync_exclude[] = \".git\"\n"
    "rsync_exclude[] = \".vscode\"\n\n"
    "[Debug]\n"
    "debug = false\n";

static char **
parse_ini_array_from_content (const char *ini_data, const char *section, const char *key)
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

static void
ensure_default_config_exists (const gchar *config_path)
{
    if (g_file_test (config_path, G_FILE_TEST_EXISTS))
        return;

    g_autofree gchar *dir = g_path_get_dirname (config_path);
    g_mkdir_with_parents (dir, 0700);
    g_file_set_contents (config_path, default_config_content, -1, NULL);
}

TweaksConfig *
tweaks_config_load (void)
{
    tweaks_i18n_init ();

    TweaksConfig *config = g_new0 (TweaksConfig, 1);
    config->ide                 = g_strdup ("code");
    config->terminal            = g_strdup ("kgx");
    config->shorten_home        = TRUE;
    config->resolve_symlinks    = TRUE;
    config->resolve_remotes     = TRUE;
    config->root_editor_mode    = g_strdup ("tui");
    config->root_editor_cmd     = g_strdup ("kgx -e sudo micro %f");
    config->root_editor_gui     = g_strdup ("gnome-text-editor");
    config->max_filesize        = g_strdup ("20M");
    config->sftp_backend        = g_strdup ("gvfs");
    config->emblem              = g_strdup ("globe");
    config->remote_dirs         = g_strsplit ("/mnt/Remote", ",", -1);
    config->debug               = FALSE;
    config->rsync_no_inc_recursive = TRUE;
    config->rsync_compress_remote = TRUE;

    /* Правильный путь: ~/.config/nautilus/tweaks-config.ini */
    const gchar *config_dir = g_get_user_config_dir ();
    g_autofree gchar *config_path = g_build_filename (config_dir, "nautilus", "tweaks-config.ini", NULL);

    ensure_default_config_exists (config_path);

    char *contents = NULL;
    if (g_file_get_contents (config_path, &contents, NULL, NULL))
    {
        config->blacklist = parse_ini_array_from_content (contents, "General", "blacklist");
        config->content_blacklist = parse_ini_array_from_content (contents, "General", "content_blacklist");
        config->rsync_exclude = parse_ini_array_from_content (contents, "Remote", "rsync_exclude");
        g_free (contents);
    }

    g_autoptr (GKeyFile) keyfile = g_key_file_new ();
    if (g_key_file_load_from_file (keyfile, config_path, G_KEY_FILE_NONE, NULL))
    {
        gchar *val = NULL;

        val = g_key_file_get_string (keyfile, "General", "ide", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->ide); config->ide = val; } else { g_free (val); }

        val = g_key_file_get_string (keyfile, "General", "terminal", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->terminal); config->terminal = val; } else { g_free (val); }

        val = g_key_file_get_string (keyfile, "General", "max_filesize", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->max_filesize); config->max_filesize = val; } else { g_free (val); }

        GError *err = NULL;
        gboolean b = g_key_file_get_boolean (keyfile, "General", "shorten_home", &err);
        if (!err) config->shorten_home = b;
        g_clear_error (&err);

        b = g_key_file_get_boolean (keyfile, "General", "resolve_symlinks", &err);
        if (!err) config->resolve_symlinks = b;
        g_clear_error (&err);

        b = g_key_file_get_boolean (keyfile, "Remote", "resolve_remotes", &err);
        if (!err) config->resolve_remotes = b;
        g_clear_error (&err);

        val = g_key_file_get_string (keyfile, "General", "root_editor_mode", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->root_editor_mode); config->root_editor_mode = val; } else { g_free (val); }

        val = g_key_file_get_string (keyfile, "General", "root_editor_cmd", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->root_editor_cmd); config->root_editor_cmd = val; } else { g_free (val); }

        val = g_key_file_get_string (keyfile, "General", "root_editor_gui", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->root_editor_gui); config->root_editor_gui = val; } else { g_free (val); }

        val = g_key_file_get_string (keyfile, "Remote", "sftp_backend", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->sftp_backend); config->sftp_backend = val; } else { g_free (val); }

        b = g_key_file_get_boolean (keyfile, "Remote", "rsync_no_inc_recursive", &err);
        if (!err) config->rsync_no_inc_recursive = b;
        g_clear_error (&err);

        b = g_key_file_get_boolean (keyfile, "Remote", "rsync_compress_remote", &err);
        if (!err) config->rsync_compress_remote = b;
        g_clear_error (&err);

        gchar *rd = g_key_file_get_string (keyfile, "Remote", "remote_dirs", NULL);
        if (rd && strlen (g_strstrip (rd)) > 0)
        {
            g_strfreev (config->remote_dirs);
            config->remote_dirs = g_strsplit (rd, ",", -1);
            for (int i = 0; config->remote_dirs[i] != NULL; i++)
                g_strstrip (config->remote_dirs[i]);
            g_free (rd);
        }
        else { g_free (rd); }

        val = g_key_file_get_string (keyfile, "Remote", "emblem", NULL);
        if (val && strlen (g_strstrip (val)) > 0) { g_free (config->emblem); config->emblem = val; } else { g_free (val); }

        b = g_key_file_get_boolean (keyfile, "Debug", "debug", &err);
        if (!err) config->debug = b;
        g_clear_error (&err);
    }

    return config;
}

void
tweaks_config_free (TweaksConfig *config)
{
    if (!config)
        return;
    g_free (config->ide);
    g_free (config->terminal);
    g_free (config->root_editor_mode);
    g_free (config->root_editor_cmd);
    g_free (config->root_editor_gui);
    g_free (config->max_filesize);
    g_strfreev (config->blacklist);
    g_strfreev (config->content_blacklist);
    g_free (config->sftp_backend);
    g_free (config->emblem);
    g_strfreev (config->remote_dirs);
    g_strfreev (config->rsync_exclude);
    g_free (config);
}