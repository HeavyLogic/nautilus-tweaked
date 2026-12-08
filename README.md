# Nautilus Tweaked

A tailored fork of GNOME Files (Nautilus) built for developers, system administrators, and power users.  
Combines deep core engine patches (ripgrep search, session restore, uncapped starring) with built-in native C extensions for server management and remote workflows.

<a href="screenshots/1.webp" target="_blank">
  <img src="screenshots/1.webp" width="300" alt="screenshot">
</a>

## Why this fork exists

- **Broken default search:** Upstream Nautilus relies either on a heavy, delayed background indexer (Tracker / LocalSearch) that completely ignores hidden directories and dotfiles, or a slow single-threaded filesystem crawler.
- **Lost tabs:** Native Nautilus has no session restoration; closing a window loses your opened workspaces and server tabs.
- **Arbitrary limits:** In upstream Nautilus, you cannot star files or directories outside your `$HOME`.
- **Sluggish extensions:** Python-based extensions add perceptible UI lag, while standard Nautilus scripts cannot conditionally show/hide actions based on selection or protocol.


## Core Engine Patches

1. **Instant `ripgrep` Search Engine:**
   - **Local search:** Completely bypasses Tracker and slow directory crawlers. Uses `ripgrep` directly for both file name globbing (`rg --files`) and full-text content search (`rg -l -F`).
   - **Full hidden folder support:** Searches inside dotfolders (`.config`, `.local`, hidden repos) without choking.
   - **Blacklist protection:** Uses configurable glob blacklists (`blacklist[]`) to skip infinite loops and cache directories (`.snapshots`, `node_modules`, `.cache`, `.venv`, etc.).
   - **Remote SFTP search:** When browsing `sftp://`, search requests are transparently executed on the remote server via SSH using the server's `ripgrep`. Returns results in milliseconds without pulling gigabytes over the network.
2. **Tab Session Restore:**
   - Automatically saves all open tabs and restores them in exact sequential order upon restart or cold boot.
   - Redirects folder launches from external tools (terminals, IDEs) into tabs of existing windows instead of spawning duplicate windows.
3. **Star Anything:**
   - Removes the upstream `$HOME` restriction. Star folders and files on root partitions, secondary NVMe drives, and external mounts.


## Built-in Extension Features

4. **Copy Path:** Automatically replaces `$HOME` with `~/` (configurable), resolves symlinks to real targets, and translates mounted server paths into their actual remote paths (respects `# RemotePath:` in `~/.ssh/config` and `remote_path` in `rclone.conf`).
5. **Open / Edit as Root:**
   - Open folders with elevated privileges via GNOME's native `admin://` backend (automatically hidden on remote mounts).
   - Edit files as root using customizable TUI editor commands (`root_editor_cmd`, e.g. `ghostty -e sudo micro %f`) or GUI editors (`admin://`).
6. **Mount & Open Servers (SFTP & FTP):**
   - **GVfs mode (default):** Connects to servers directly as native tabs in Nautilus (`sftp://` and `ftp://`) from the background menu. Remotes unmount cleanly via sidebar eject buttons.
   - **SSHFS / Rclone mode:** Mounts servers directly into local directories (defaults to `/mnt/Remote`).
   - Reads SFTP hosts from `~/.ssh/config` and FTP hosts from `~/.config/rclone/rclone.conf`.
7. **Open in Terminal:** Launches your preferred terminal (`ghostty`, `ptyxis`, `kgx`, etc.). When executed on an SSH/SFTP server, automatically opens an interactive SSH shell inside that remote directory.
8. **Open in IDE:** Opens any folder as a project in your preferred editor (`code`, `zed`, `pycharm`, `subl`).
9. **Manage Permissions (chmod / chown):** Works seamlessly on local files and remote SSH/SFTP servers. Full real-time sync between checkboxes, octal (`0755`), and symbolic (`rwxr-xr-x`) notation. Supports recursive applying with a separate `+X` for directories.


## TODO:

- Remove mount icons on Nautilus start
- Disableable actions
- Copying paths such as `admin://` does not work
- "Edit as Root" also does not work with this type of path
- The "Open as Root" menu does not hide when we are already browsing via `admin://`
- Increase and decrease permissions
- Nautilus does not detect (or distinguish) symlinks on a remote server via `admin://`
- Extract archives as a proper remote operation
- rsync -rpvt user@old_server_address:/path/ /path_on_new_server --ignore-existing
- mysqldump -u db --password="db" db --no-tablespaces --single-transaction --quick > "/var/www/html/.sql"
- mysql -u db --password="db" db < "/var/www/html/.sql"
- Access Control List (ACL)


## Configuration

Configuration is automatically created on first launch at:  
`~/.config/nautilus-tweaked/config.ini`

```ini
[General]
# Terminal emulator (kgx, ptyxis, ghostty, alacritty, kitty, foot)
terminal = kgx

# IDE / code editor for opening projects (code, zed, pycharm, subl)
ide = code

# Shorten $HOME to ~ when copying paths (true / false)
shorten_home = true

# Resolve symlinks to the real target file path (true / false)
resolve_symlinks = true

# Resolve paths on mounted remote servers to real remote server paths (true / false)
resolve_remotes = true

# Mode for editing files as root: "tui" (terminal editor) or "admin" (GUI editor via admin://)
root_editor_mode = tui

# Command template for editing files as root in TUI mode (%f will be replaced by path)
root_editor_cmd = kgx -e sudo micro %f

# GUI text editor for editing files as root in "admin" mode
root_editor_gui = gnome-text-editor

# Search blacklist for ripgrep (PHP-style array syntax)
blacklist[] = "!**/.snapshots/**"
blacklist[] = "!**/.snapshot/**"
blacklist[] = "!**/.Trash-*/**"
blacklist[] = "!**/Trash/**"
blacklist[] = "!**/.git/**"
blacklist[] = "!**/.hg/**"
blacklist[] = "!**/.svn/**"
blacklist[] = "!**/.cache/**"
blacklist[] = "!**/.var/**"
blacklist[] = "!**/node_modules/**"
blacklist[] = "!**/.npm/**"
blacklist[] = "!**/.yarn/**"
blacklist[] = "!**/.venv/**"
blacklist[] = "!**/venv/**"
blacklist[] = "!**/__pycache__/**"
blacklist[] = "!**/.cargo/**"
blacklist[] = "!**/.rustup/**"
blacklist[] = "!**/.wine/**"
blacklist[] = "!**/.steam/**"
blacklist[] = "!**/lost+found/**"

[Remote]
# SFTP connection backend: "gvfs" (native network location) or "sshfs" (mount into folder)
sftp_backend = gvfs

# Comma-separated list of allowed mount directories for sshfs mode
remote_dirs = /mnt/Remote

# Emblem for mounted directories in sshfs mode
emblem = globe

# Server-side search execution via ripgrep over SSH (true / false)
search_with_ripgrep = true

[Debug]
# Enable debug logging to ~/.config/nautilus-tweaked/debug.log (true / false)
debug = false
```

### Example FTP configuration in `~/.config/rclone/rclone.conf`:
```ini
[old-shop]
type = ftp
host = 194.58.112.15
user = shop_admin
pass = zK19U8Gg-mUqZ89Q-ObscuredPass...
# Custom extension option: starting directory (defaults to /)
remote_path = /home/c/cl11917
```
*(In `gvfs` mode, passwords saved in GNOME Keyring are used automatically. In `sshfs` mode, `rclone` uses the `pass` field).*

### Example SSH configuration in `~/.ssh/config`:
```ssh
Host ruweb
    HostName 185.11.246.104
    User root
    IdentityFile "/mnt/Data/Work/SSH keys/ruweb_vds/id_rsa"
    # RemotePath: /var/www/site
```

## Installation

### Arch Linux (Recommended)

Build and install cleanly via `makepkg`:

```bash
git clone https://github.com/your-username/nautilus-tweaked.git
cd nautilus-tweaked/pkg
makepkg -sric
```
*This replaces the stock `nautilus` package, registers all extension `.so` modules, and tracks all files inside `pacman`.*

### Manual Build (Meson)

```bash
meson setup build \
  --prefix=/usr \
  --wrap-mode=default \
  -D selinux=disabled \
  -D docs=false \
  -D tests=none

meson compile -C build
sudo meson install -C build
```


## Dependencies

- **ripgrep (`rg`)** — Required for the fast search engine.
- **Runtime:** `glib2`, `gtk4`, `libadwaita`, `gvfs`, `gvfs-sftp`, `gvfs-ftp`.
- **Optional (for `sshfs` mount mode):** `sshfs`, `rclone`, `fuse3`.
