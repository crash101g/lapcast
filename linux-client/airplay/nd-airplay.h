/* nd-airplay.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Screen mirroring to AirPlay receivers: those that use the original (AirPlay 1) mirroring
 * protocol without pairing, such as UxPlay, and AirPlay 2 TVs such as Samsung's and Amazon's
 * Fire TVs, which pair with a code shown on the TV once and keep the keys.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _NdAirplay NdAirplay;

/* Asks the person for the code the TV shows, blocking until they answer. NULL if they don't. */
typedef gchar *(*NdAirplayAskCode) (const char *receiver,
                                    gpointer    data);

/* keys_dir: where pairing keys are kept, one file per TV. ask may be NULL: then a TV that
 * wants a code fails to connect. */
NdAirplay *nd_airplay_connect   (const char       *host,
                                 guint16           port,
                                 const char       *keys_dir,
                                 NdAirplayAskCode  ask,
                                 gpointer          ask_data,
                                 GError          **error);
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
gboolean   nd_airplay_is_airplay2 (NdAirplay  *ap);
void       nd_airplay_close     (NdAirplay    *ap);

/* For tests: the video key and IV a receiver derives for this session (AirPlay 1). */
void       nd_airplay_get_video_key (NdAirplay *ap,
                                     guint8     key[16],
                                     guint8     iv[16]);

G_END_DECLS
