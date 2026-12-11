#pragma once

#include <gio/gio.h>
#include "nautilus-search-provider.h"
#include "nautilus-query.h"

G_BEGIN_DECLS

/* Возвращает TRUE, если поиск был перехвачен ripgrep (локально или SFTP) */
gboolean nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                                        GFile                  *toplevel,
                                        NautilusQuery          *query);

/* Проверяет флаг [Remote] -> search_with_ripgrep в tweaks-config.ini */
gboolean nautilus_search_ripgrep_is_remote_enabled (void);

G_END_DECLS