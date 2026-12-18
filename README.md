# Nautilus Tweaked

A tailored fork of GNOME Files (Nautilus) built for developers, system administrators, and power users.  
Combines deep core engine patches (ripgrep search, rsync copying, session restore, uncapped starring) with built-in native C extensions for server management and remote workflows.

> Note: This fork is under heavy development. Some things may be broken. See the TODO list below.

<a href="screenshots/1.webp" target="_blank">
  <img src="screenshots/1.webp" width="300" alt="screenshot">
</a>

## Why this fork exists

- **Broken default search:** Upstream Nautilus relies either on a heavy, delayed background indexer (Tracker / LocalSearch) that completely ignores hidden directories and dotfiles, or a slow single-threaded filesystem crawler.
- **Painful remote transfers & broken permissions:** Standard GVfs file transfers over SFTP/SSHFS are slow on high-latency links and completely ignore server-side permission conventions, breaking web server file ownership and SGID bits (`www-data`, `2770`, `0660`) upon upload
- **No typeahead search:** Upstream Nautilus has no incremental type-to-filter in the current view. Searching always opens a separate search mode.
- **Lost tabs:** Native Nautilus has no session restoration; closing a window loses your opened workspaces and server tabs.
- **Arbitrary limits:** In upstream Nautilus, you cannot star files or directories outside your `$HOME`.
- **Sluggish extensions:** Python-based extensions add perceptible UI lag, while standard Nautilus scripts cannot conditionally show/hide actions based on selection or protocol.


## Core Engine Patches

1. **In-place filter (Ctrl+E):**
    Type-to-filter the current folder view without leaving it (similar to FilePilot / Superfile). Activated with Ctrl+E.
2. **Instant `ripgrep` & `fd` Search:**
   - **Local search:** Completely bypasses Tracker and slow directory crawlers. Uses `ripgrep` directly for both file name globbing (`rg --files`) and full-text content search (`rg -l -F`). Uses `fd` to search folders.
   - **Full hidden folder support:** Searches inside dotfolders (`.config`, `.local`, hidden repos) without choking.
   - **Blacklist protection:** Uses configurable glob blacklists (`blacklist[]`) to skip infinite loops and cache directories (`.snapshots`, `node_modules`, `.cache`, `.venv`, etc.).
   - **Remote SFTP search:** When browsing `sftp://`, search requests are transparently executed on the remote server via SSH using the server's `ripgrep`. Returns results in milliseconds without pulling gigabytes over the network.
3. **Tab Session Restore:**
   - Automatically saves all open tabs and restores them in exact sequential order upon restart or cold boot.
   - Redirects folder launches from external tools (terminals, IDEs) into tabs of existing windows instead of spawning duplicate windows.
4. **Star Anything:**
   - Removes the upstream `$HOME` restriction. Star folders and files on root partitions, secondary NVMe drives, and external mounts.


## Built-in Extension Features

5. **Copy Path:** Automatically replaces `$HOME` with `~/` (configurable), resolves symlinks to real targets, and translates mounted server paths into their actual remote paths (respects `# RemotePath:` in `~/.ssh/config` and `remote_path` in `rclone.conf`).
6. **Open / Edit as Root:**
   - Open folders with elevated privileges via GNOME's native `admin://` backend (automatically hidden on remote mounts).
   - Edit files as root using customizable TUI editor commands (`root_editor_cmd`, e.g. `ghostty -e sudo micro %f`) or GUI editors (`admin://`).
7. **Mount & Open Servers (SFTP & FTP):**
   - **GVfs mode (default):** Connects to servers directly as native tabs in Nautilus (`sftp://` and `ftp://`) from the background menu. Remotes unmount cleanly via sidebar eject buttons.
   - **SSHFS / Rclone mode:** Mounts servers directly into local directories (defaults to `/mnt/Remote`).
   - Reads SFTP hosts from `~/.ssh/config` and FTP hosts from `~/.config/rclone/rclone.conf`.
8. **Open in Terminal:** Launches your preferred terminal (`ghostty`, `ptyxis`, `kgx`, etc.). When executed on an SSH/SFTP server, automatically opens an interactive SSH shell inside that remote directory.
9. **Open in IDE:** Opens any folder as a project in your preferred editor (`code`, `zed`, `pycharm`, `subl`).
10. **Manage Permissions (chmod / chown):** Works seamlessly on local files and remote SSH/SFTP servers. Full real-time sync between checkboxes, octal (`0755`), and symbolic (`rwxr-xr-x`) notation. Supports recursive applying with a separate `+X` for directories.
11. **rsync Copy & Paste:**
    - Transfers files between local paths, `sftp://` locations, and SSHFS mounts using rsync over SSH (bypassing FUSE).
    - On paste, optionally inherits destination directory ownership and permissions (`--chmod` / `--chown`), stripping execute bits from files.
    - Dialog options: `--delete`, `--ignore-existing`, `-u`, `--partial`, `-z`.
    - Progress shown in sidebar (percentage, speed, ETA).


## TODO:

- Search in `sftp://` doesn't work
- Remove mount icons on Nautilus start
- Disableable actions
- Copying paths such as `admin://` does not work
- "Edit as Root" also does not work with this type of path
- The "Open as Root" menu does not hide when we are already browsing via `admin://`
- Increase and decrease permissions
- Nautilus does not detect (or distinguish) symlinks on a remote server via `admin://`
- Extract archives as a proper remote operation
- mysqldump -u db --password="db" db --no-tablespaces --single-transaction --quick > "/var/www/html/.sql"
- mysql -u db --password="db" db < "/var/www/html/.sql"
- Access Control List (ACL)


## Configuration

Configuration is automatically created on first launch at:  
`~/.config/nautilus/tweaks-config.ini`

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
git clone https://github.com/heavylogic/nautilus-tweaked.git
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

- **ripgrep (`rg`), `fd`**: Required for the fast search engine.
- **Runtime:** `glib2`, `gtk4`, `libadwaita`, `gvfs`, `gvfs-sftp`, `gvfs-ftp`, `rsync`.
- **`sshfs`, `rclone`, `fuse3`**: optional for `sshfs` mount mode.
