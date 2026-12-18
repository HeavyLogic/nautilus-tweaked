# extensions/tweaks/meson.build

fs = import('fs')
i18n = import('i18n')

# Путь к общим утилитам в ядре
utils_inc = include_directories('../../src/tweaks/utils')

# Общие исходники утилит для расширений
tweaks_common_sources = files(
  '../../src/tweaks/utils/tweaks-config.c',
  '../../src/tweaks/utils/tweaks-log.c',
  '../../src/tweaks/utils/tweaks-remote.c',
)

tweaks_common_lib = static_library(
  'nautilus-tweaked-common',
  tweaks_common_sources,
  include_directories: utils_inc,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
  ],
)

tweaks_common_dep = declare_dependency(
  link_with: tweaks_common_lib,
  include_directories: [include_directories('.'), utils_inc],
)

# 1. Actions
shared_module(
  'nautilus-tweaked-actions',
  files('tweaks-actions.c'),
  include_directories: utils_inc,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 2. Mount
shared_module(
  'nautilus-tweaked-mount',
  files(
    'tweaks-mount.c',
    'tweaks-mount-gvfs.c',
  ),
  include_directories: utils_inc,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 3. Permissions
shared_module(
  'nautilus-tweaked-permissions',
  files('tweaks-permissions.c'),
  include_directories: utils_inc,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

# 4. Rsync (Menu frontend)
shared_module(
  'nautilus-tweaked-rsync',
  files('tweaks-actions-rsync.c'),
  include_directories: utils_inc,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

if fs.is_dir('po')
  subdir('po')
endif