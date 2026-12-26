/* nd-bplist.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Apple binary property lists ("bplist00") to and from GVariant, for AirPlay's control messages.
 * Dictionaries are a{sv}, arrays av, integers t (or x when negative), strings s, data ay and
 * booleans b. That covers what AirPlay mirroring sends and receives.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

GBytes   *nd_bplist_write (GVariant *value);
GVariant *nd_bplist_read  (const guint8 *data,
                           gsize         len,
                           GError      **error);

G_END_DECLS
