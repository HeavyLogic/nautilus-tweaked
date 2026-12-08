# extensions/tweaks/meson.build

# Общие исходники (конфиг, лог, remote-хелперы)
tweaks_common_sources = files(
  'tweaks-config.c',
  'tweaks-log.c',
  'tweaks-remote.c',
)

# Собираем вспомогательную статическую библиотеку
tweaks_common_lib = static_library(
  'nautilus-tweaks-common',
  tweaks_common_sources,
  dependencies: [
    glib,
    gio,
    gtk,
    libnautilus_extension_dep,
  ],
)

tweaks_common_dep = declare_dependency(
  link_with: tweaks_common_lib,
  include_directories: include_directories('.'),
)

# 1. Модуль: Actions (Copy Paths, IDE, Root)
shared_module(
  'nautilus-tweaks-actions',
  files('nautilus-tweaks-actions.c'),
  dependencies: [
    glib,
    gio,
    gtk,
    libnautilus_extension_dep,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 2. Модуль: Mount (SFTP, FTP, GVfs)
shared_module(
  'nautilus-tweaks-mount',
  files(
    'nautilus-tweaks-mount.c',
    'nautilus-tweaks-mount-gvfs.c',
  ),
  dependencies: [
    glib,
    gio,
    gtk,
    libnautilus_extension_dep,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 3. Модуль: Permissions (chmod / chown)
shared_module(
  'nautilus-tweaks-permissions',
  files('nautilus-tweaks-permissions.c'),
  dependencies: [
    glib,
    gio,
    gtk,
    libnautilus_extension_dep,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 4. Установка переводов gettext (если папка po существует)
if fs.is_dir('po')
  i18n.gettext('nautilus-tweaks',
    preset: 'glib',
    data_dirs: 'po'
  )
endif