/* nd-airplay-sink.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays. */

#pragma once

#include "nd-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_AIRPLAY_SINK (nd_airplay_sink_get_type ())
G_DECLARE_FINAL_TYPE (NdAirplaySink, nd_airplay_sink, ND, AIRPLAY_SINK, GObject)

NdAirplaySink *nd_airplay_sink_new      (const gchar *name,
                                         const gchar *ip,
                                         gint         port,
                                         const gchar *display_name,
                                         gint         interface);
NdAirplaySink *nd_airplay_sink_from_uri (gchar *uri);

G_END_DECLS
