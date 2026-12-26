/* nd-airplay.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Screen mirroring to AirPlay receivers that use the original (AirPlay 1) mirroring protocol
 * without pairing, such as UxPlay.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _NdAirplay NdAirplay;

NdAirplay *nd_airplay_connect   (const char   *host,
                                 guint16       port,
                                 GError      **error);
gboolean   nd_airplay_send_h264 (NdAirplay    *ap,
                                 const guint8 *annexb,
                                 gsize         len,
                                 guint         width,
                                 guint         height,
                                 GError      **error);
gboolean   nd_airplay_send_audio (NdAirplay   *ap,
                                  const gint16 *pcm,
                                  gsize        frames);
gboolean   nd_airplay_has_audio (NdAirplay    *ap);
gboolean   nd_airplay_alive     (NdAirplay    *ap);
void       nd_airplay_close     (NdAirplay    *ap);

/* For tests: the video key and IV a receiver derives for this session. */
void       nd_airplay_get_video_key (NdAirplay *ap,
                                     guint8     key[16],
                                     guint8     iv[16]);

G_END_DECLS
