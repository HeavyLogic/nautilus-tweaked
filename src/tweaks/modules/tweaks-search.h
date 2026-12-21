#pragma once

#include <gio/gio.h>
#include "nautilus-search-provider.h"
#include "nautilus-query.h"

G_BEGIN_DECLS

/* 
 * Главная точка входа поиска.
 * Возвращает TRUE, если поиск перехвачен быстрым акселератором (локальный SSD или SSH с fd/rg).
 * Возвращает FALSE, если нужен штатный откат на стандартный поиск Nautilus (FTP, WebDAV, нет утилит).
 */
gboolean nautilus_search_ripgrep_start (NautilusSearchProvider *provider,
                                        GFile                  *toplevel,
                                        NautilusQuery          *query);

G_END_DECLS