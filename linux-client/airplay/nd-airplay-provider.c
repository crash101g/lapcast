/* nd-airplay-provider.c: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Finds AirPlay receivers on the local network with mDNS. Only those LapCast can cast to are
 * listed: receivers that mirror with the original AirPlay protocol (source version below 300,
 * as UxPlay, RPiPlay and AirShow report) and don't ask for a password. AirPlay 2 receivers,
 * such as TVs, need a pairing step LapCast doesn't have yet.
 */

#include <avahi-common/address.h>
#include <avahi-common/malloc.h>
#include <avahi-gobject/ga-service-browser.h>
#include <avahi-gobject/ga-service-resolver.h>
#include <string.h>
#include "gnome-network-displays-config.h"
#include "nd-airplay-provider.h"
#include "nd-airplay-sink.h"

#define FEATURE_SCREEN (1 << 7)
#define FEATURE_FAIRPLAY_AUTH (1 << 14)  /* in the low half of "features", which is what is read */
#define LAST_CLASSIC_VERSION 299
#define LOOKUP_FIRST_RETRY_SECONDS 3
#define LOOKUP_LAST_RETRY_SECONDS 60

struct _NdAirplayProvider
{
  GObject           parent_instance;

  GPtrArray        *sinks;
  GaClient         *avahi_client;
  GaServiceBrowser *browser;
  GHashTable       *advertised; /* lookup keys of the receivers mDNS lists now */
};

static void nd_airplay_provider_provider_iface_init (NdProviderIface *iface);

G_DEFINE_TYPE_EXTENDED (NdAirplayProvider, nd_airplay_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER, nd_airplay_provider_provider_iface_init))

static gchar *
txt_value (AvahiStringList *txt, const char *key)
{
  AvahiStringList *item = avahi_string_list_find (txt, key);
  char *k = NULL, *v = NULL;
  gchar *res;

  if (!item || avahi_string_list_get_pair (item, &k, &v, NULL) < 0)
    return NULL;
  res = g_strdup (v);
  avahi_free (k);
  avahi_free (v);
  return res;
}

/* Whether LapCast can mirror to this receiver, from what it advertises. */
static gboolean
can_mirror (const char *name, AvahiStringList *txt)
{
  g_autofree gchar *version = txt_value (txt, "srcvers");
  g_autofree gchar *features = txt_value (txt, "features");
  g_autofree gchar *pw = txt_value (txt, "pw");
  guint64 feature_bits = features ? g_ascii_strtoull (features, NULL, 16) : 0;
  guint64 major = version ? g_ascii_strtoull (version, NULL, 10) : 0;

  if (major == 0)
    {
      g_debug ("NdAirplayProvider: Leaving out \"%s\": it gives no AirPlay version", name);
      return FALSE;
    }
  /* AirPlay 2 receivers pair, which LapCast does, unless they want FairPlay too (Apple TVs) */
  if (major > LAST_CLASSIC_VERSION && (feature_bits & FEATURE_FAIRPLAY_AUTH))
    {
      g_debug ("NdAirplayProvider: Leaving out \"%s\": it wants FairPlay authentication", name);
      return FALSE;
    }
  if (!(feature_bits & FEATURE_SCREEN))
    {
      g_debug ("NdAirplayProvider: Leaving out \"%s\": it doesn't mirror screens", name);
      return FALSE;
    }
  if (pw && g_ascii_strcasecmp (pw, "true") == 0)
    {
      g_debug ("NdAirplayProvider: Leaving out \"%s\": it needs a password", name);
      return FALSE;
    }
  return TRUE;
}

static NdAirplaySink *
find_sink (NdAirplayProvider *self, const char *name, gint interface, guint *index)
{
  for (guint i = 0; i < self->sinks->len; i++)
    {
      NdAirplaySink *sink = g_ptr_array_index (self->sinks, i);
      g_autofree gchar *sink_name = NULL;
      gint sink_interface = 0;

      g_object_get (sink, "name", &sink_name, "interface", &sink_interface, NULL);
      if (g_strcmp0 (sink_name, name) == 0 && sink_interface == interface)
        {
          if (index)
            *index = i;
          return sink;
        }
    }
  return NULL;
}

/* One receiver to look up. mDNS answers get lost on Wi-Fi, and a receiver can be asleep, so
 * lookups that time out are tried again, less and less often, while it's still listed. */
typedef struct
{
  GWeakRef     provider;
  AvahiIfIndex iface;
  GaProtocol   proto;
  gchar       *name;
  gchar       *type;
  gchar       *domain;
  guint        tries;
} Lookup;

static gchar *
lookup_key (AvahiIfIndex iface, GaProtocol proto, const char *name)
{
  return g_strdup_printf ("%d/%d/%s", iface, proto, name);
}

static void
lookup_free (gpointer data)
{
  Lookup *l = data;

  g_weak_ref_clear (&l->provider);
  g_free (l->name);
  g_free (l->type);
  g_free (l->domain);
  g_free (l);
}

static void start_lookup (NdAirplayProvider *self, Lookup *l);

static gboolean
retry_lookup (gpointer data)
{
  Lookup *l = data;
  g_autoptr(NdAirplayProvider) self = g_weak_ref_get (&l->provider);
  g_autofree gchar *key = lookup_key (l->iface, l->proto, l->name);

  if (self && g_hash_table_contains (self->advertised, key))
    start_lookup (self, l);
  else
    lookup_free (l);
  return G_SOURCE_REMOVE;
}

/* What to call it in the list: AirPlay in the name, to tell it from the same device's Miracast
 * or Chromecast entry. */
static gchar *
list_name (const char *name)
{
  g_autofree gchar *lower = g_utf8_strdown (name, -1);

  if (strstr (lower, "airplay"))
    return g_strdup (name);
  return g_strdup_printf ("%s (AirPlay)", name);
}

static void
resolver_found_cb (GaServiceResolver  *resolver,
                   AvahiIfIndex        iface,
                   GaProtocol          proto,
                   gchar              *name,
                   gchar              *type,
                   gchar              *domain,
                   gchar              *hostname,
                   AvahiAddress       *addr,
                   gint                port,
                   AvahiStringList    *txt,
                   GaLookupResultFlags flags,
                   NdAirplayProvider  *self)
{
  gchar ip[AVAHI_ADDRESS_STR_MAX];
  NdAirplaySink *sink;

  if (avahi_address_snprint (ip, sizeof ip, addr) == NULL)
    goto out;
  g_debug ("NdAirplayProvider: Found \"%s\" at %s port %d on interface %d", name, ip, port, iface);
  if (find_sink (self, name, iface, NULL) || !can_mirror (name, txt))
    goto out;

  {
    g_autofree gchar *display_name = list_name (name);

    sink = nd_airplay_sink_new (name, ip, port, display_name, iface);
  }
  g_ptr_array_add (self->sinks, sink);
  g_signal_emit_by_name (self, "sink-added", sink);

out:
  /* found once is enough: an address change shows up as the service going and coming back */
  g_object_unref (resolver);
}

static void
resolver_failure_cb (GaServiceResolver *resolver, GError *error, NdAirplayProvider *self)
{
  Lookup *l = g_object_steal_data (G_OBJECT (resolver), "lookup");
  g_autofree gchar *key = l ? lookup_key (l->iface, l->proto, l->name) : NULL;

  if (l && g_hash_table_contains (self->advertised, key) && !find_sink (self, l->name, l->iface, NULL))
    {
      guint delay = MIN (LOOKUP_FIRST_RETRY_SECONDS << MIN (l->tries - 1, 5), LOOKUP_LAST_RETRY_SECONDS);

      g_debug ("NdAirplayProvider: No answer from \"%s\" (%s); asking again in %u s", l->name, error->message, delay);
      g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, delay, retry_lookup, l, NULL);
    }
  else
    {
      g_clear_pointer (&l, lookup_free);
    }
  g_object_unref (resolver);
}

static void
service_added_cb (GaServiceBrowser   *browser,
                  AvahiIfIndex        iface,
                  GaProtocol          proto,
                  gchar              *name,
                  gchar              *type,
                  gchar              *domain,
                  GaLookupResultFlags flags,
                  NdAirplayProvider  *self)
{
  Lookup *l = g_new0 (Lookup, 1);

  g_hash_table_add (self->advertised, lookup_key (iface, proto, name));
  g_weak_ref_init (&l->provider, self);
  l->iface = iface;
  l->proto = proto;
  l->name = g_strdup (name);
  l->type = g_strdup (type);
  l->domain = g_strdup (domain);
  start_lookup (self, l);
}

/* Takes l. */
static void
start_lookup (NdAirplayProvider *self, Lookup *l)
{
  g_autoptr(GError) error = NULL;
  GaServiceResolver *resolver = ga_service_resolver_new (l->iface, l->proto, l->name, l->type, l->domain,
                                                         GA_PROTOCOL_INET, GA_LOOKUP_NO_FLAGS);

  l->tries++;
  g_object_set_data_full (G_OBJECT (resolver), "lookup", l, lookup_free);
  g_signal_connect_object (resolver, "found", G_CALLBACK (resolver_found_cb), self, 0);
  g_signal_connect_object (resolver, "failure", G_CALLBACK (resolver_failure_cb), self, 0);
  if (!ga_service_resolver_attach (resolver, self->avahi_client, &error))
    {
      g_warning ("NdAirplayProvider: Couldn't look up \"%s\": %s", l->name, error->message);
      g_object_unref (resolver);
    }
}

static void
service_removed_cb (GaServiceBrowser   *browser,
                    AvahiIfIndex        iface,
                    GaProtocol          proto,
                    gchar              *name,
                    gchar              *type,
                    gchar              *domain,
                    GaLookupResultFlags flags,
                    NdAirplayProvider  *self)
{
  guint index;
  g_autofree gchar *key = lookup_key (iface, proto, name);

  g_hash_table_remove (self->advertised, key);
  if (find_sink (self, name, iface, &index))
    {
      g_autoptr(NdAirplaySink) sink = g_ptr_array_steal_index (self->sinks, index);

      g_debug ("NdAirplayProvider: \"%s\" left", name);
      g_signal_emit_by_name (self, "sink-removed", sink);
    }
}

static GList *
nd_airplay_provider_get_sinks (NdProvider *provider)
{
  NdAirplayProvider *self = ND_AIRPLAY_PROVIDER (provider);
  GList *res = NULL;

  for (guint i = 0; i < self->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (self->sinks, i));
  return res;
}

static void
nd_airplay_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_airplay_provider_get_sinks;
}

static void
nd_airplay_provider_finalize (GObject *object)
{
  NdAirplayProvider *self = ND_AIRPLAY_PROVIDER (object);

  g_clear_object (&self->browser);
  g_clear_pointer (&self->sinks, g_ptr_array_unref);
  g_clear_pointer (&self->advertised, g_hash_table_unref);
  g_clear_object (&self->avahi_client);
  G_OBJECT_CLASS (nd_airplay_provider_parent_class)->finalize (object);
}

static void
nd_airplay_provider_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  /* "discover" is part of the provider interface: always on */
  if (g_strcmp0 (pspec->name, "discover") == 0)
    g_value_set_boolean (value, TRUE);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
}

static void
nd_airplay_provider_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
  if (g_strcmp0 (pspec->name, "discover") != 0)
    G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
}

static void
nd_airplay_provider_class_init (NdAirplayProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = nd_airplay_provider_finalize;
  object_class->get_property = nd_airplay_provider_get_property;
  object_class->set_property = nd_airplay_provider_set_property;
  g_object_class_override_property (object_class, 1, "discover");
}

static void
nd_airplay_provider_init (NdAirplayProvider *self)
{
  self->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  self->advertised = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}

NdAirplayProvider *
nd_airplay_provider_new (GaClient *client)
{
  NdAirplayProvider *self = g_object_new (ND_TYPE_AIRPLAY_PROVIDER, NULL);

  self->avahi_client = g_object_ref (client);
  return self;
}

gboolean
nd_airplay_provider_browse (NdAirplayProvider *self, GError **error)
{
  g_return_val_if_fail (self->browser == NULL, FALSE);

  self->browser = ga_service_browser_new ("_airplay._tcp");
  g_signal_connect_object (self->browser, "new-service", G_CALLBACK (service_added_cb), self, 0);
  g_signal_connect_object (self->browser, "removed-service", G_CALLBACK (service_removed_cb), self, 0);
  return ga_service_browser_attach (self->browser, self->avahi_client, error);
}
