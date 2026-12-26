/* nd-airplay-sink.c: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Casts to one AirPlay receiver. Connecting happens in a thread, since it waits on the
 * network. Then the screen is encoded to H.264 and each frame goes to the receiver from the
 * pipeline's own thread: see nd-airplay.c for the protocol.
 *
 * Sound: the laptop's sound, as GNOME Network Displays captures it, goes to the receiver as
 * 16-bit stereo at 44.1 kHz from a second branch of the pipeline.
 *
 * Pairing: an AirPlay 2 TV wants the code it shows the first time. A dialog asks for it, on
 * the main thread while the connecting thread waits; the keys then go in the app's data
 * folder, so later casts need no code.
 *
 * Colours: the picture is converted with BT.709 limited-range colours and the encoder
 * marks the stream that way, which is what the receivers decode with. A stream without
 * those marks can be decoded with the wrong colours.
 */

#include <adwaita.h>
#include <glib/gi18n.h>
#include <gst/app/gstappsink.h>
#include "gnome-network-displays-config.h"
#include "nd-airplay.h"
#include "nd-airplay-sink.h"
#include "nd-enum-types.h"
#include "nd-uri-helpers.h"

#define MAX_WIDTH 1920
#define MAX_HEIGHT 1080
#define KBITS 8000

struct _NdAirplaySink
{
  GObject        parent_instance;

  NdSinkState    state;
  GtkStringList *missing_video_codec;
  GtkStringList *missing_audio_codec;
  gchar         *missing_firewall_zone;

  gchar         *uuid;
  gchar         *name;
  gchar         *ip;
  gint           port;
  gchar         *display_name;
  gint           interface;

  GCancellable  *cancellable;
  GstElement    *pipeline;
  guint          bus_watch;
  guint          started_id;

  GMutex         lock;    /* guards session, which the pipeline's thread sends with */
  NdAirplay     *session;
};

enum {
  PROP_NAME = 1,
  PROP_IP,
  PROP_PORT,
  PROP_DISPLAY_NAME,
  PROP_INTERFACE,

  PROP_UUID,
  PROP_MATCHES,
  PROP_PRIORITY,
  PROP_STATE,
  PROP_PROTOCOL,
  PROP_MISSING_VIDEO_CODEC,
  PROP_MISSING_AUDIO_CODEC,
  PROP_MISSING_FIREWALL_ZONE,

  PROP_LAST = PROP_UUID,
};

static const NdSinkProtocol protocol = ND_SINK_PROTOCOL_AIRPLAY;

static void nd_airplay_sink_sink_iface_init (NdSinkIface *iface);
static void stop_stream_int (NdAirplaySink *self);

G_DEFINE_TYPE_EXTENDED (NdAirplaySink, nd_airplay_sink, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, nd_airplay_sink_sink_iface_init))

static GParamSpec *props[PROP_LAST] = { NULL, };

static void
set_state (NdAirplaySink *self, NdSinkState state)
{
  if (self->state == state)
    return;
  self->state = state;
  g_object_notify (G_OBJECT (self), "state");
}

static void
nd_airplay_sink_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      g_value_set_string (value, self->name);
      break;

    case PROP_IP:
      g_value_set_string (value, self->ip);
      break;

    case PROP_PORT:
      g_value_set_int (value, self->port);
      break;

    case PROP_DISPLAY_NAME:
      g_value_set_string (value, self->display_name);
      break;

    case PROP_INTERFACE:
      g_value_set_int (value, self->interface);
      break;

    case PROP_UUID:
      g_value_set_string (value, self->uuid);
      break;

    case PROP_MATCHES:
      {
        GPtrArray *res = g_ptr_array_new_with_free_func (g_free);

        /* Not just the address: the same computer can have a Miracast receiver too. */
        g_ptr_array_add (res, g_strdup_printf ("airplay://%s:%d", self->ip, self->port));
        g_value_take_boxed (value, res);
        break;
      }

    case PROP_PRIORITY:
      g_value_set_int (value, 50);
      break;

    case PROP_STATE:
      g_value_set_enum (value, self->state);
      break;

    case PROP_PROTOCOL:
      g_value_set_enum (value, protocol);
      break;

    case PROP_MISSING_VIDEO_CODEC:
      g_value_set_object (value, self->missing_video_codec);
      break;

    case PROP_MISSING_AUDIO_CODEC:
      g_value_set_object (value, self->missing_audio_codec);
      break;

    case PROP_MISSING_FIREWALL_ZONE:
      g_value_set_string (value, self->missing_firewall_zone);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
nd_airplay_sink_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      self->name = g_value_dup_string (value);
      break;

    case PROP_IP:
      self->ip = g_value_dup_string (value);
      break;

    case PROP_PORT:
      self->port = g_value_get_int (value);
      break;

    case PROP_DISPLAY_NAME:
      self->display_name = g_value_dup_string (value);
      break;

    case PROP_INTERFACE:
      self->interface = g_value_get_int (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
nd_airplay_sink_finalize (GObject *object)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (object);

  stop_stream_int (self);
  g_clear_object (&self->missing_video_codec);
  g_clear_object (&self->missing_audio_codec);
  g_clear_pointer (&self->missing_firewall_zone, g_free);
  g_clear_pointer (&self->uuid, g_free);
  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->ip, g_free);
  g_clear_pointer (&self->display_name, g_free);
  g_mutex_clear (&self->lock);

  G_OBJECT_CLASS (nd_airplay_sink_parent_class)->finalize (object);
}

static void
nd_airplay_sink_class_init (NdAirplaySinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_airplay_sink_get_property;
  object_class->set_property = nd_airplay_sink_set_property;
  object_class->finalize = nd_airplay_sink_finalize;

  props[PROP_NAME] = g_param_spec_string ("name", "Name", "The receiver's mDNS service name", NULL,
                                          G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  props[PROP_IP] = g_param_spec_string ("ip", "IP Address", "The receiver's address", NULL,
                                        G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  props[PROP_PORT] = g_param_spec_int ("port", "Port", "The receiver's AirPlay port", 1, 65535, 7000,
                                       G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  props[PROP_DISPLAY_NAME] = g_param_spec_string ("display-name", "Display Name", "The name to show", NULL,
                                                  G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  props[PROP_INTERFACE] = g_param_spec_int ("interface", "Network Interface", "Where Avahi found the receiver",
                                            0, G_MAXINT, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_UUID, "uuid");
  g_object_class_override_property (object_class, PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, PROP_STATE, "state");
  g_object_class_override_property (object_class, PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");
}

static void
nd_airplay_sink_init (NdAirplaySink *self)
{
  self->uuid = g_uuid_string_random ();
  self->state = ND_SINK_STATE_DISCONNECTED;
  self->port = 7000;
  g_mutex_init (&self->lock);
}

/* ------------------------------------------------------------------ video */

static gboolean
streaming_started (gpointer data)
{
  NdAirplaySink *self = data;

  self->started_id = 0;
  if (self->state == ND_SINK_STATE_WAIT_STREAMING)
    set_state (self, ND_SINK_STATE_STREAMING);
  return G_SOURCE_REMOVE;
}

static gboolean
streaming_failed (gpointer data)
{
  NdAirplaySink *self = data;

  if (self->state != ND_SINK_STATE_DISCONNECTED)
    {
      g_warning ("NdAirplaySink: Lost the connection to %s", self->display_name);
      stop_stream_int (self);
      set_state (self, ND_SINK_STATE_ERROR);
    }
  return G_SOURCE_REMOVE;
}

/* The pipeline's thread: send each encoded frame. */
static GstFlowReturn
new_sample (GstAppSink *appsink, gpointer data)
{
  NdAirplaySink *self = data;
  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);
  g_autoptr(GError) error = NULL;
  GstBuffer *buffer;
  GstStructure *s;
  GstMapInfo map;
  gint width = 0, height = 0;
  gboolean ok = TRUE, first = FALSE;

  if (!sample)
    return GST_FLOW_EOS;
  s = gst_caps_get_structure (gst_sample_get_caps (sample), 0);
  gst_structure_get_int (s, "width", &width);
  gst_structure_get_int (s, "height", &height);
  buffer = gst_sample_get_buffer (sample);
  if (!gst_buffer_map (buffer, &map, GST_MAP_READ))
    return GST_FLOW_ERROR;

  g_mutex_lock (&self->lock);
  if (self->session)
    {
      ok = nd_airplay_send_h264 (self->session, map.data, map.size, width, height, &error);
      first = ok && self->started_id == 0 && self->state == ND_SINK_STATE_WAIT_STREAMING;
    }
  g_mutex_unlock (&self->lock);
  gst_buffer_unmap (buffer, &map);

  if (!ok)
    {
      g_message ("NdAirplaySink: %s", error->message);
      g_idle_add_full (G_PRIORITY_DEFAULT, streaming_failed, g_object_ref (self), g_object_unref);
      return GST_FLOW_ERROR;
    }
  if (first)
    g_idle_add_full (G_PRIORITY_DEFAULT, streaming_started, g_object_ref (self), g_object_unref);
  return GST_FLOW_OK;
}

/* The sound branch's thread. The session outlives the pipeline (it's set before the pipeline
 * starts and taken after it stops), so this needs no lock, and doesn't wait behind a slow
 * video frame. */
static GstFlowReturn
new_audio_sample (GstAppSink *appsink, gpointer data)
{
  NdAirplaySink *self = data;
  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);
  GstBuffer *buffer;
  GstMapInfo map;

  if (!sample)
    return GST_FLOW_EOS;
  buffer = gst_sample_get_buffer (sample);
  if (self->session && gst_buffer_map (buffer, &map, GST_MAP_READ))
    {
      nd_airplay_send_audio (self->session, (const gint16 *) map.data, map.size / (2 * sizeof (gint16)));
      gst_buffer_unmap (buffer, &map);
    }
  return GST_FLOW_OK;
}

/* Adds the sound branch, if there's sound to send. Without it the cast goes on, silent. */
static void
add_audio (NdAirplaySink *self)
{
  GstElement *src = NULL, *queue, *convert, *resample, *caps, *out;
  g_autoptr(GstCaps) raw = NULL;
  GstAppSinkCallbacks callbacks = { .new_sample = new_audio_sample };

  if (!nd_airplay_has_audio (self->session))
    return;
  g_signal_emit_by_name (self, "create-audio-source", &src);
  if (!src)
    {
      g_message ("NdAirplaySink: No sound to send");
      return;
    }
  queue = gst_element_factory_make ("queue", NULL);
  convert = gst_element_factory_make ("audioconvert", NULL);
  resample = gst_element_factory_make ("audioresample", NULL);
  caps = gst_element_factory_make ("capsfilter", NULL);
  out = gst_element_factory_make ("appsink", NULL);
  if (!queue || !convert || !resample || !caps || !out)
    {
      g_warning ("NdAirplaySink: No sound: a GStreamer element is missing");
      gst_object_unref (src);
      g_clear_object (&queue);
      g_clear_object (&convert);
      g_clear_object (&resample);
      g_clear_object (&caps);
      g_clear_object (&out);
      return;
    }

  /* little delay: drop old sound rather than fall behind */
  g_object_set (queue, "max-size-buffers", 0, "max-size-bytes", 0, "max-size-time", (guint64) 100 * GST_MSECOND, "leaky", 2, NULL);
  raw = gst_caps_from_string ("audio/x-raw,format=S16LE,rate=44100,channels=2,layout=interleaved");
  g_object_set (caps, "caps", raw, NULL);
  g_object_set (out, "sync", FALSE, NULL);
  gst_app_sink_set_callbacks (GST_APP_SINK (out), &callbacks, self, NULL);

  gst_bin_add_many (GST_BIN (self->pipeline), src, queue, convert, resample, caps, out, NULL);
  if (!gst_element_link_many (src, queue, convert, resample, caps, out, NULL))
    {
      g_warning ("NdAirplaySink: No sound: couldn't build the sound pipeline");
      gst_bin_remove_many (GST_BIN (self->pipeline), src, queue, convert, resample, caps, out, NULL);
    }
}

static gboolean
bus_cb (GstBus *bus, GstMessage *msg, gpointer data)
{
  NdAirplaySink *self = data;

  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR)
    {
      g_autoptr(GError) error = NULL;
      g_autofree gchar *debug = NULL;

      gst_message_parse_error (msg, &error, &debug);
      g_warning ("NdAirplaySink: The video pipeline failed: %s (%s)", error->message, debug ? debug : "");
      self->bus_watch = 0;
      streaming_failed (self);
      return G_SOURCE_REMOVE;
    }
  return G_SOURCE_CONTINUE;
}

/* The encoder, set for low delay. x264 first: its colour marks and its output are known to
 * suit these receivers; the graphics card's encoder if x264 isn't there. */
static GstElement *
make_encoder (void)
{
  GstElement *enc = gst_element_factory_make ("x264enc", "airplay-encoder");

  if (enc)
    {
      gst_util_set_object_arg (G_OBJECT (enc), "tune", "zerolatency");
      gst_util_set_object_arg (G_OBJECT (enc), "speed-preset", "superfast");
      /* keyframes only every 2 seconds: one at each big change in the picture would make
       * them big and frequent, which shows as delay */
      g_object_set (enc, "bitrate", KBITS, "key-int-max", 60, "insert-vui", TRUE, "option-string", "scenecut=0", NULL);
      return enc;
    }
  enc = gst_element_factory_make ("vah264enc", "airplay-encoder");
  if (enc)
    {
      gst_util_set_object_arg (G_OBJECT (enc), "rate-control", "cbr");
      g_object_set (enc, "bitrate", KBITS, "key-int-max", 60, "b-frames", 0, NULL);
    }
  return enc;
}

static gboolean
start_pipeline (NdAirplaySink *self, GError **error)
{
  GstElement *src = NULL, *queue, *convert, *scale, *rawcaps, *enc, *parse, *h264caps, *out;
  g_autoptr(GstCaps) raw = NULL;
  g_autoptr(GstCaps) h264 = NULL;
  GstAppSinkCallbacks callbacks = { .new_sample = new_sample };
  g_autoptr(GstBus) bus = NULL;

  g_signal_emit_by_name (self, "create-source", &src);
  if (!src)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "no screen to cast");
      return FALSE;
    }

  self->pipeline = gst_pipeline_new ("airplay");
  queue = gst_element_factory_make ("queue", NULL);
  convert = gst_element_factory_make ("videoconvert", NULL);
  scale = gst_element_factory_make ("videoscale", NULL);
  rawcaps = gst_element_factory_make ("capsfilter", NULL);
  enc = make_encoder ();
  parse = gst_element_factory_make ("h264parse", NULL);
  h264caps = gst_element_factory_make ("capsfilter", NULL);
  out = gst_element_factory_make ("appsink", NULL);
  if (!queue || !convert || !scale || !rawcaps || !enc || !parse || !h264caps || !out)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "a GStreamer element is missing (an H.264 encoder, h264parse or appsink)");
      gst_object_unref (src);
      g_clear_pointer (&self->pipeline, gst_object_unref);
      return FALSE;
    }

  /* At most 1080p, the screen's shape kept, with BT.709 limited-range colours. */
  g_object_set (queue, "max-size-buffers", 2, "max-size-time", (guint64) 0, "max-size-bytes", 0, "leaky", 2, NULL);
  g_object_set (scale, "add-borders", TRUE, NULL);
  raw = gst_caps_from_string ("video/x-raw,format=I420,pixel-aspect-ratio=1/1,colorimetry=bt709,chroma-site=mpeg2");
  gst_caps_set_simple (raw, "width", GST_TYPE_INT_RANGE, 16, MAX_WIDTH, "height", GST_TYPE_INT_RANGE, 16, MAX_HEIGHT, NULL);
  g_object_set (rawcaps, "caps", raw, NULL);
  g_object_set (parse, "config-interval", -1, NULL);
  h264 = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,alignment=au,profile=(string){ high, main, constrained-baseline }");
  g_object_set (h264caps, "caps", h264, NULL);
  g_object_set (out, "sync", FALSE, "max-buffers", 4, "drop", FALSE, NULL);
  gst_app_sink_set_callbacks (GST_APP_SINK (out), &callbacks, self, NULL);

  gst_bin_add_many (GST_BIN (self->pipeline), src, queue, convert, scale, rawcaps, enc, parse, h264caps, out, NULL);
  if (!gst_element_link_many (src, queue, convert, scale, rawcaps, enc, parse, h264caps, out, NULL))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "couldn't build the video pipeline");
      g_clear_pointer (&self->pipeline, gst_object_unref);
      return FALSE;
    }

  add_audio (self);

  bus = gst_pipeline_get_bus (GST_PIPELINE (self->pipeline));
  self->bus_watch = gst_bus_add_watch (bus, bus_cb, self);
  if (gst_element_set_state (self->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "couldn't start the video pipeline");
      return FALSE;
    }
  return TRUE;
}

/* --------------------------------------------------------------- the code */

typedef struct
{
  GMutex        lock;
  GCond         answered;
  gboolean      done;
  gchar        *code;
  gchar        *receiver;
  GCancellable *cancellable;
  AdwDialog    *dialog;
  GtkWidget    *entry;
} CodeAsk;

static void
code_answer (CodeAsk *ask, const char *code)
{
  g_mutex_lock (&ask->lock);
  if (!ask->done)
    {
      ask->code = g_strdup (code);
      ask->done = TRUE;
      g_cond_signal (&ask->answered);
    }
  g_mutex_unlock (&ask->lock);
}

static void
code_response (AdwAlertDialog *dialog, const char *response, CodeAsk *ask)
{
  code_answer (ask, g_strcmp0 (response, "pair") == 0 ? gtk_editable_get_text (GTK_EDITABLE (ask->entry)) : NULL);
}

static void
code_activate (GtkEntry *entry, CodeAsk *ask)
{
  code_answer (ask, gtk_editable_get_text (GTK_EDITABLE (entry)));
  adw_dialog_force_close (ask->dialog);
}

/* On the main thread. The stream process isn't a GTK application, so GTK may not be up yet. */
static gboolean
code_show (gpointer data)
{
  CodeAsk *ask = data;
  g_autofree gchar *body = NULL;

  if (!gtk_is_initialized () && !gtk_init_check ())
    {
      code_answer (ask, NULL);
      return G_SOURCE_REMOVE;
    }
  adw_init ();
  body = g_strdup_printf (_("Type the code %s shows on its screen. LapCast keeps the keys, so this is only needed once."), ask->receiver);
  ask->dialog = ADW_DIALOG (adw_alert_dialog_new (_("Pair with the TV"), body));
  ask->entry = gtk_entry_new ();
  gtk_entry_set_input_purpose (GTK_ENTRY (ask->entry), GTK_INPUT_PURPOSE_DIGITS);
  gtk_entry_set_placeholder_text (GTK_ENTRY (ask->entry), _("Code"));
  adw_alert_dialog_set_extra_child (ADW_ALERT_DIALOG (ask->dialog), ask->entry);
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (ask->dialog), "cancel", _("_Cancel"), "pair", _("_Pair"), NULL);
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (ask->dialog), "pair", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (ask->dialog), "pair");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (ask->dialog), "cancel");
  g_signal_connect (ask->dialog, "response", G_CALLBACK (code_response), ask);
  g_signal_connect (ask->entry, "activate", G_CALLBACK (code_activate), ask);
  g_object_ref (ask->dialog);
  adw_dialog_present (ask->dialog, NULL);
  gtk_widget_grab_focus (ask->entry);
  return G_SOURCE_REMOVE;
}

static gboolean
code_close (gpointer data)
{
  CodeAsk *ask = data;

  if (ask->dialog)
    {
      g_signal_handlers_disconnect_by_data (ask->dialog, ask);
      g_signal_handlers_disconnect_by_data (ask->entry, ask);
      adw_dialog_force_close (ask->dialog);
      g_object_unref (ask->dialog);
    }
  g_mutex_clear (&ask->lock);
  g_cond_clear (&ask->answered);
  g_free (ask->receiver);
  g_free (ask->code);
  g_free (ask);
  return G_SOURCE_REMOVE;
}

/* In the connecting thread: shows the dialog and waits for it, or for the cast to be stopped. */
static gchar *
ask_code (const char *receiver, gpointer data)
{
  CodeAsk *ask = g_new0 (CodeAsk, 1);
  gchar *code;

  g_mutex_init (&ask->lock);
  g_cond_init (&ask->answered);
  ask->receiver = g_strdup (receiver);
  ask->cancellable = data;
  g_main_context_invoke (NULL, code_show, ask);

  g_mutex_lock (&ask->lock);
  while (!ask->done && !g_cancellable_is_cancelled (ask->cancellable))
    g_cond_wait_until (&ask->answered, &ask->lock, g_get_monotonic_time () + G_USEC_PER_SEC / 4);
  code = g_steal_pointer (&ask->code);
  ask->done = TRUE;
  g_mutex_unlock (&ask->lock);

  g_main_context_invoke (NULL, code_close, ask);
  return code;
}

/* --------------------------------------------------------------- sessions */

static void
connect_thread (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  NdAirplaySink *self = source;
  GError *error = NULL;
  g_autofree gchar *keys_dir = g_build_filename (g_get_user_data_dir (), "lapcast", "airplay-keys", NULL);
  NdAirplay *session = nd_airplay_connect (self->ip, self->port, keys_dir, ask_code, cancellable, &error);

  if (session)
    g_task_return_pointer (task, session, (GDestroyNotify) nd_airplay_close);
  else
    g_task_return_error (task, error);
}

static void
connected (GObject *source, GAsyncResult *result, gpointer data)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (source);
  g_autoptr(GError) error = NULL;
  NdAirplay *session = g_task_propagate_pointer (G_TASK (result), &error);

  if (g_task_get_cancellable (G_TASK (result)) != self->cancellable ||
      g_cancellable_is_cancelled (g_task_get_cancellable (G_TASK (result))))
    {
      /* stopped while connecting */
      if (session)
        nd_airplay_close (session);
      return;
    }
  if (!session)
    {
      g_warning ("NdAirplaySink: Couldn't connect to %s: %s", self->display_name, error->message);
      stop_stream_int (self);
      set_state (self, ND_SINK_STATE_ERROR);
      return;
    }

  g_mutex_lock (&self->lock);
  self->session = session;
  g_mutex_unlock (&self->lock);
  set_state (self, ND_SINK_STATE_WAIT_STREAMING);
  if (!start_pipeline (self, &error))
    {
      g_warning ("NdAirplaySink: %s", error->message);
      stop_stream_int (self);
      set_state (self, ND_SINK_STATE_ERROR);
    }
}

static gpointer
close_thread (gpointer session)
{
  nd_airplay_close (session);
  return NULL;
}

static void
stop_stream_int (NdAirplaySink *self)
{
  NdAirplay *session;

  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_handle_id (&self->bus_watch, g_source_remove);
  if (self->pipeline)
    {
      gst_element_set_state (self->pipeline, GST_STATE_NULL);
      g_clear_pointer (&self->pipeline, gst_object_unref);
    }

  g_mutex_lock (&self->lock);
  session = g_steal_pointer (&self->session);
  g_mutex_unlock (&self->lock);
  /* Saying goodbye waits on the network, so not here. */
  if (session)
    g_thread_unref (g_thread_new ("airplay-close", close_thread, session));
}

/* ------------------------------------------------------- NdSink interface */

static NdSink *
nd_airplay_sink_sink_start_stream (NdSink *sink)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (sink);
  g_autoptr(GstElementFactory) x264 = gst_element_factory_find ("x264enc");
  g_autoptr(GstElementFactory) va = gst_element_factory_find ("vah264enc");
  g_autoptr(GTask) task = NULL;

  g_return_val_if_fail (self->state == ND_SINK_STATE_DISCONNECTED || self->state == ND_SINK_STATE_ERROR, NULL);

  g_clear_object (&self->missing_video_codec);
  g_clear_object (&self->missing_audio_codec);
  if (!x264 && !va)
    {
      const char *needed[] = { "x264enc", "vah264enc", NULL };

      self->missing_video_codec = gtk_string_list_new (needed);
      self->missing_audio_codec = gtk_string_list_new (NULL);
      g_object_notify (G_OBJECT (self), "missing-video-codec");
      g_warning ("NdAirplaySink: No H.264 encoder");
      set_state (self, ND_SINK_STATE_ERROR);
      return g_object_ref (sink);
    }
  self->missing_video_codec = gtk_string_list_new (NULL);
  self->missing_audio_codec = gtk_string_list_new (NULL);

  g_debug ("NdAirplaySink: Connecting to %s at %s port %d", self->display_name, self->ip, self->port);
  self->cancellable = g_cancellable_new ();
  set_state (self, ND_SINK_STATE_WAIT_SOCKET);
  task = g_task_new (self, self->cancellable, connected, NULL);
  g_task_run_in_thread (task, connect_thread);
  return g_object_ref (sink);
}

static void
nd_airplay_sink_sink_stop_stream (NdSink *sink)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (sink);

  stop_stream_int (self);
  set_state (self, ND_SINK_STATE_DISCONNECTED);
}

static gchar *
nd_airplay_sink_sink_to_uri (NdSink *sink)
{
  NdAirplaySink *self = ND_AIRPLAY_SINK (sink);
  g_autoptr(GHashTable) params = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_free);

  g_hash_table_insert (params, "protocol", g_strdup_printf ("%d", protocol));
  g_hash_table_insert (params, "name", g_strdup (self->name));
  g_hash_table_insert (params, "display-name", g_strdup (self->display_name));
  g_hash_table_insert (params, "ip", g_strdup (self->ip));
  g_hash_table_insert (params, "port", g_strdup_printf ("%d", self->port));
  return nd_uri_helpers_generate_uri (params);
}

static void
nd_airplay_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_airplay_sink_sink_start_stream;
  iface->stop_stream = nd_airplay_sink_sink_stop_stream;
  iface->to_uri = nd_airplay_sink_sink_to_uri;
}

/* ----------------------------------------------------------------- public */

NdAirplaySink *
nd_airplay_sink_new (const gchar *name, const gchar *ip, gint port, const gchar *display_name, gint interface)
{
  return g_object_new (ND_TYPE_AIRPLAY_SINK,
                       "name", name,
                       "ip", ip,
                       "port", port,
                       "display-name", display_name,
                       "interface", interface,
                       NULL);
}

NdAirplaySink *
nd_airplay_sink_from_uri (gchar *uri)
{
  g_autoptr(GHashTable) params = nd_uri_helpers_parse_uri (uri);
  const gchar *name, *ip, *port, *display_name;
  gint64 port_number;

  if (!params || g_ascii_strtoll (g_hash_table_lookup (params, "protocol") ?: "-1", NULL, 10) != protocol)
    {
      g_warning ("NdAirplaySink: %s isn't an AirPlay receiver", uri);
      return NULL;
    }
  name = g_hash_table_lookup (params, "name");
  ip = g_hash_table_lookup (params, "ip");
  port = g_hash_table_lookup (params, "port");
  display_name = g_hash_table_lookup (params, "display-name");
  port_number = port ? g_ascii_strtoll (port, NULL, 10) : 0;
  if (!name || !ip || port_number < 1 || port_number > 65535)
    {
      g_warning ("NdAirplaySink: %s is missing the receiver's name, address or port", uri);
      return NULL;
    }
  return nd_airplay_sink_new (name, ip, port_number, display_name ? display_name : name, 0);
}
