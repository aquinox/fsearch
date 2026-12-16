#pragma once

#include <glib.h>
#include <stdbool.h>

G_BEGIN_DECLS

// Whether FSearch is set up to start (hidden, in the background) when the user logs in.
// Respects entries that were disabled through the desktop's own "Startup Applications" settings.
bool
fsearch_autostart_is_enabled(void);

// Creates or removes the XDG autostart entry ($XDG_CONFIG_HOME/autostart/<app-id>.desktop)
bool
fsearch_autostart_set_enabled(bool enabled, GError **error);

G_END_DECLS
