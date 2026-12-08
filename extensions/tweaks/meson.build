# extensions/tweaks/meson.build

fs = import('fs')
i18n = import('i18n')

tweaks_common_sources = files(
  'tweaks-config.c',
  'tweaks-log.c',
  'tweaks-remote.c',
)

tweaks_common_lib = static_library(
  'nautilus-tweaks-common',
  tweaks_common_sources,
  dependencies: [
    glib,
    gio,
    gtk,
    nautilus_extension,
  ],
)

tweaks_common_dep = declare_dependency(
  link_with: tweaks_common_lib,
  include_directories: include_directories('.'),
)

shared_module(
  'nautilus-tweaks-actions',
  files('nautilus-tweaks-actions.c'),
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
    nautilus_extension,
    tweaks_common_dep,
  ],
  install: true,
  install_dir: extensiondir,
)

shared_module(
  'nautilus-tweaks-permissions',
  files('nautilus-tweaks-permissions.c'),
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
  i18n.gettext('nautilus-tweaks',
    preset: 'glib',
    data_dirs: 'po'
  )
endif