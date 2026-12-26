/* nd-airplay-provider.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays. */

#pragma once

#include <avahi-gobject/ga-client.h>
#include "nd-provider.h"

G_BEGIN_DECLS

#define ND_TYPE_AIRPLAY_PROVIDER (nd_airplay_provider_get_type ())
G_DECLARE_FINAL_TYPE (NdAirplayProvider, nd_airplay_provider, ND, AIRPLAY_PROVIDER, GObject)

NdAirplayProvider *nd_airplay_provider_new    (GaClient          *client);
gboolean           nd_airplay_provider_browse (NdAirplayProvider *provider,
                                               GError           **error);

G_END_DECLS
