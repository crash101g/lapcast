/* nd-airplay.c: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * Screen mirroring to AirPlay receivers that use the original (AirPlay 1) mirroring protocol
 * without pairing, such as UxPlay. The session:
 *
 * 1. FairPlay setup over the RTSP control connection. The receiver's two answers are fixed,
 *    and it keeps our second message to unwrap the stream key later.
 * 2. SETUP with an encrypted key ("ekey"). The receiver unwraps it with the same playfair
 *    algorithm we run here, so we know the key it gets without having to wrap one.
 * 3. SETUP for a mirroring stream (type 110), then RECORD.
 * 4. Video over its own TCP connection: a 128-byte header per frame, then the frame as
 *    length-prefixed H.264 NAL units, AES-128-CTR encrypted as one continuous stream. A
 *    codec packet with the SPS and PPS goes before each keyframe, unencrypted.
 *
 * The receiver also asks for our time over UDP, NTP style, to place frames on its clock.
 *
 * Sound is a second stream (type 96): RTP over UDP, one ALAC frame of 352 samples per packet,
 * AES-128-CBC encrypted afresh in each packet. The frames are ALAC's uncompressed kind, which
 * any ALAC decoder plays, so no encoder is needed and none adds delay. Once a second a sync
 * packet tells the receiver which of our times goes with which sample.
 *
 * AirPlay 2 TVs (Samsung's, Amazon's Fire TVs) start differently: they pair instead of using
 * FairPlay (nd-hap.c), once with a code on the TV's screen and after that with the keys both
 * sides kept. From then on the control connection is encrypted, and the stream keys come from
 * the pairing: ChaCha20-Poly1305 for video, frame by frame, and for sound, packet by packet.
 * The TV also opens an event connection we answer on, and wants a heartbeat on the video
 * connection when there's nothing new to show.
 */

#include <errno.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "nd-airplay.h"
#include "nd-bplist.h"
#include "nd-hap.h"
#include "playfair/playfair.h"

#define USER_AGENT_1 "AirPlay/550.10"
#define SOURCE_VERSION_2 "935.7.1"
#define SECONDS_1900_TO_1970 2208988800ULL
#define FEEDBACK_SECONDS 2
#define AUDIO_RATE 44100
#define AUDIO_FRAMES 352                  /* samples per channel in each packet, as the receivers expect */
#define AUDIO_FORMAT_ALAC_44100_16_2 0x40000
#define ALAC_FRAME_BYTES 1412             /* 23 header bits, 352 x 2 x 16 sample bits, 3 end bits */
#define V2_VIDEO_LATENCY_MS 75
#define V2_AUDIO_LATENCY_MS 300
#define STATUS_PIN_REQUIRED 0x200
#define STATUS_ACCESS_CONTROL 0x400

struct _NdAirplay
{
  gchar          *host;
  guint16         port;
  gchar          *url;
  int             control;
  int             video;
  int             timing;
  GMutex          control_lock;
  guint           cseq;
  gint            stop;
  GThread        *timing_thread;
  GThread        *feedback_thread;

  guint           width;
  guint           height;
  guint8          aeskey[16];
  guint8          video_key[16];
  guint8          video_iv[16];
  EVP_CIPHER_CTX *ctr;

  GByteArray     *sps;
  GByteArray     *pps;
  gboolean        sent_codec;

  guint8          eiv[16];
  int             audio;                  /* -1 without sound */
  struct sockaddr_in6 audio_data;
  struct sockaddr_in6 audio_control;
  EVP_CIPHER_CTX *cbc;
  gint16          pcm[AUDIO_FRAMES * 2];
  guint           pcm_frames;
  guint16         audio_seq;
  guint32         audio_rtp;
  gboolean        audio_started;
  gint64          next_sync;

  /* AirPlay 2 */
  gboolean        v2;
  gboolean        encrypted;              /* the control connection, once paired */
  NdHapChannel    channel;
  GByteArray     *raw_in;                 /* encrypted bytes not yet whole frames */
  GByteArray     *plain_in;               /* received, not yet read */
  GBytes         *shared;                 /* the pairing's secret */
  gchar          *session_uuid;
  guint64         stream_id;
  guint8          video_chacha[32];
  guint64         video_nonce;
  guint64         last_ts;
  GMutex          video_lock;             /* frames and heartbeats */
  gint64          last_video;             /* when we last sent on the video connection */
  GByteArray     *sent_sps;
  GByteArray     *sent_pps;
  guint8          shk[32];
  guint64         audio_nonce;
  int             events;
  GThread        *events_thread;
};

/* ------------------------------------------------------------------ clock */

/* Our clock in nanoseconds. Monotonic: the receiver works out its offset from it. */
static guint64
now_ns (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (guint64) ts.tv_sec * G_GUINT64_CONSTANT (1000000000) + ts.tv_nsec;
}

/* NTP's 32.32 fixed point. The timing replies count from 1900; video timestamps don't. */
static guint64
to_ntp (guint64 ns, gboolean from_1900)
{
  guint64 secs = ns / 1000000000 + (from_1900 ? SECONDS_1900_TO_1970 : 0);
  guint64 frac = ((ns % 1000000000) << 32) / 1000000000;

  return (secs << 32) | frac;
}

static void
put_be64 (guint8 *p, guint64 v)
{
  for (int i = 0; i < 8; i++)
    p[i] = v >> (56 - 8 * i);
}

static void
put_le32 (guint8 *p, guint32 v)
{
  for (int i = 0; i < 4; i++)
    p[i] = v >> (8 * i);
}

static void
put_le64 (guint8 *p, guint64 v)
{
  for (int i = 0; i < 8; i++)
    p[i] = v >> (8 * i);
}

static void
put_le_float (guint8 *p, gfloat f)
{
  guint32 bits;

  memcpy (&bits, &f, sizeof bits);
  put_le32 (p, bits);
}

/* ---------------------------------------------------------------- sockets */

static int
tcp_connect (const char *host, guint16 port, GError **error)
{
  struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res = NULL;
  g_autofree char *service = g_strdup_printf ("%u", port);
  int fd = -1, err;

  if ((err = getaddrinfo (host, service, &hints, &res)) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND, "can't find %s: %s", host, gai_strerror (err));
      return -1;
    }
  for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next)
    {
      struct timeval timeout = { 5, 0 };
      int one = 1;

      fd = socket (ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
      if (fd < 0)
        continue;
      setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
      setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
      setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      if (connect (fd, ai->ai_addr, ai->ai_addrlen) < 0)
        {
          close (fd);
          fd = -1;
        }
    }
  freeaddrinfo (res);
  if (fd < 0)
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED, "can't connect to %s port %u", host, port);
  return fd;
}

static gboolean
send_all (int fd, const void *data, gsize len, GError **error)
{
  const guint8 *p = data;

  while (len > 0)
    {
      ssize_t n = send (fd, p, len, MSG_NOSIGNAL);

      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        {
          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno), "the receiver stopped listening: %s", g_strerror (errno));
          return FALSE;
        }
      p += n;
      len -= n;
    }
  return TRUE;
}

/* ------------------------------------------------------------------- RTSP */

/* Sends on the control connection, sealed once paired. */
static gboolean
control_send (NdAirplay *ap, const guint8 *data, gsize len, GError **error)
{
  if (ap->encrypted)
    {
      g_autoptr(GByteArray) sealed = nd_hap_channel_seal (&ap->channel, data, len);

      return send_all (ap->control, sealed->data, sealed->len, error);
    }
  return send_all (ap->control, data, len, error);
}

/* Adds what arrives next to plain_in. */
static gboolean
control_receive (NdAirplay *ap, const char *method, const char *url, GError **error)
{
  guint8 buf[4096];
  ssize_t n = recv (ap->control, buf, sizeof buf, 0);

  if (n <= 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED, "no answer to %s %s", method, url);
      return FALSE;
    }
  if (!ap->encrypted)
    {
      g_byte_array_append (ap->plain_in, buf, n);
      return TRUE;
    }
  g_byte_array_append (ap->raw_in, buf, n);
  if (!nd_hap_channel_open (&ap->channel, ap->raw_in, ap->plain_in))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "the answer to %s %s didn't decrypt", method, url);
      return FALSE;
    }
  return TRUE;
}

/* Sends a request on the control connection and returns the reply's body. extra_headers are
 * whole lines, each ending in \r\n. */
static GBytes *
request_full (NdAirplay   *ap,
              const char  *method,
              const char  *url,
              const char  *extra_headers,
              const char  *content_type,
              GBytes      *body,
              GError     **error)
{
  g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&ap->control_lock);
  g_autoptr(GByteArray) out = g_byte_array_new ();
  g_autoptr(GString) head = g_string_new (NULL);
  gsize body_len = body ? g_bytes_get_size (body) : 0;
  const char *end = NULL;
  gsize head_len;
  g_auto(GStrv) lines = NULL;
  guint status = 0;
  gsize content_length = 0;

  g_string_append_printf (head, "%s %s RTSP/1.0\r\nCSeq: %u\r\nUser-Agent: %s\r\n", method, url, ++ap->cseq,
                          ap->v2 ? "AirPlay/" SOURCE_VERSION_2 : USER_AGENT_1);
  if (extra_headers)
    g_string_append (head, extra_headers);
  if (body_len)
    g_string_append_printf (head, "Content-Type: %s\r\n", content_type);
  g_string_append_printf (head, "Content-Length: %" G_GSIZE_FORMAT "\r\n\r\n", body_len);
  g_byte_array_append (out, (const guint8 *) head->str, head->len);
  if (body_len)
    g_byte_array_append (out, g_bytes_get_data (body, NULL), body_len);
  if (!control_send (ap, out->data, out->len, error))
    return NULL;

  /* the reply's head, then as many bytes as Content-Length says */
  while (!(end = ap->plain_in->len == 0 ? NULL : g_strstr_len ((const char *) ap->plain_in->data, ap->plain_in->len, "\r\n\r\n")))
    {
      if (ap->plain_in->len > 65536)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bad answer to %s %s", method, url);
          return NULL;
        }
      if (!control_receive (ap, method, url, error))
        return NULL;
    }
  head_len = end + 4 - (const char *) ap->plain_in->data;
  {
    g_autofree char *head_text = g_strndup ((const char *) ap->plain_in->data, head_len - 4);

    lines = g_strsplit (head_text, "\r\n", -1);
  }
  if (!lines[0] || sscanf (lines[0], "RTSP/1.0 %u", &status) != 1)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bad answer to %s %s", method, url);
      return NULL;
    }
  for (guint i = 1; lines[i]; i++)
    if (g_ascii_strncasecmp (lines[i], "Content-Length:", 15) == 0)
      content_length = g_ascii_strtoull (lines[i] + 15, NULL, 10);
  if (content_length > 1 << 20)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "too long an answer to %s %s", method, url);
      return NULL;
    }
  while (ap->plain_in->len < head_len + content_length)
    if (!control_receive (ap, method, url, error))
      return NULL;
  {
    GBytes *reply = g_bytes_new (ap->plain_in->data + head_len, content_length);

    g_byte_array_remove_range (ap->plain_in, 0, head_len + content_length);
    if (status != 200)
      {
        g_bytes_unref (reply);
        g_set_error (error, G_IO_ERROR, status == 470 ? G_IO_ERROR_PERMISSION_DENIED : G_IO_ERROR_FAILED,
                     "the receiver refused %s %s: %s", method, url, lines[0] + 9);
        return NULL;
      }
    return reply;
  }
}

static GBytes *
request (NdAirplay *ap, const char *method, const char *url, const char *content_type, GBytes *body, GError **error)
{
  return request_full (ap, method, url, NULL, content_type, body, error);
}

static GVariant *
request_plist (NdAirplay *ap, const char *method, const char *url, GVariant *body, GError **error)
{
  g_autoptr(GBytes) out = nd_bplist_write (body);
  g_autoptr(GBytes) reply = request (ap, method, url, "application/x-apple-binary-plist", out, error);

  if (!reply)
    return NULL;
  if (g_bytes_get_size (reply) == 0)
    return g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0));
  return nd_bplist_read (g_bytes_get_data (reply, NULL), g_bytes_get_size (reply), error);
}

/* --------------------------------------------------------------- FairPlay */

/* Our half of the FairPlay handshake. The receiver doesn't check it: it answers with a fixed
 * message for the mode we pick, and keeps our second message to unwrap the stream key. */
static gboolean
fairplay_setup (NdAirplay *ap, guint8 keymsg[164], GError **error)
{
  static const guint8 hello[16] = { 'F', 'P', 'L', 'Y', 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x02, 0x00, 0x01, 0xbb };
  static const guint8 keymsg_head[12] = { 'F', 'P', 'L', 'Y', 0x03, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x98 };
  g_autoptr(GBytes) out1 = g_bytes_new_static (hello, sizeof hello);
  g_autoptr(GBytes) reply1 = NULL;
  g_autoptr(GBytes) out2 = NULL;
  g_autoptr(GBytes) reply2 = NULL;

  reply1 = request (ap, "POST", "/fp-setup", "application/octet-stream", out1, error);
  if (!reply1)
    return FALSE;
  if (g_bytes_get_size (reply1) != 142)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "unexpected FairPlay answer (%" G_GSIZE_FORMAT " bytes)", g_bytes_get_size (reply1));
      return FALSE;
    }

  memcpy (keymsg, keymsg_head, sizeof keymsg_head);
  RAND_bytes (keymsg + sizeof keymsg_head, 164 - sizeof keymsg_head);
  keymsg[12] = hello[14]; /* the mode, as in the first message */
  out2 = g_bytes_new (keymsg, 164);
  reply2 = request (ap, "POST", "/fp-setup", "application/octet-stream", out2, error);
  if (!reply2)
    return FALSE;
  if (g_bytes_get_size (reply2) != 32 || memcmp (g_bytes_get_data (reply2, NULL) + 12, keymsg + 144, 20) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "unexpected FairPlay handshake answer");
      return FALSE;
    }
  return TRUE;
}

static void
sha512_16 (const char *label, const guint8 key[16], guint8 out[16])
{
  guint8 digest[64];
  unsigned int len = 0;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new ();

  EVP_DigestInit_ex (ctx, EVP_sha512 (), NULL);
  EVP_DigestUpdate (ctx, label, strlen (label));
  EVP_DigestUpdate (ctx, key, 16);
  EVP_DigestFinal_ex (ctx, digest, &len);
  EVP_MD_CTX_free (ctx);
  memcpy (out, digest, 16);
}

/* ----------------------------------------------------------------- timing */

static gpointer
timing_thread (gpointer data)
{
  NdAirplay *ap = data;

  while (!g_atomic_int_get (&ap->stop))
    {
      struct pollfd pfd = { .fd = ap->timing, .events = POLLIN };
      struct sockaddr_storage from;
      socklen_t from_len = sizeof from;
      guint8 req[128], reply[32] = { 0x80, 0xd3, 0x00, 0x07 };
      ssize_t n;
      guint64 received;

      if (poll (&pfd, 1, 500) <= 0)
        continue;
      n = recvfrom (ap->timing, req, sizeof req, 0, (struct sockaddr *) &from, &from_len);
      received = now_ns ();
      if (n < 32 || (req[1] & 0x7f) != 0x52)
        continue;
      memcpy (reply + 8, req + 24, 8);                 /* their send time, as the reference */
      put_be64 (reply + 16, to_ntp (received, TRUE));  /* when we got it */
      put_be64 (reply + 24, to_ntp (now_ns (), TRUE)); /* when we answer */
      sendto (ap->timing, reply, sizeof reply, 0, (struct sockaddr *) &from, from_len);
    }
  return NULL;
}

/* The receiver asks for our time unprompted, which a firewall such as ufw turns away. One
 * empty packet from our timing port to the receiver's makes its requests replies to that, which
 * firewalls let in. The receiver ignores an empty packet. */
/* The receiver's address with another port, for our IPv6 UDP sockets: these reach IPv4
 * addresses mapped into IPv6. */
static gboolean
receiver_udp_address (NdAirplay *ap, guint64 port, struct sockaddr_in6 *to)
{
  struct sockaddr_storage peer;
  socklen_t len = sizeof peer;

  memset (to, 0, sizeof *to);
  to->sin6_family = AF_INET6;
  if (port == 0 || port > 65535 || getpeername (ap->control, (struct sockaddr *) &peer, &len) < 0)
    return FALSE;
  if (peer.ss_family == AF_INET)
    {
      to->sin6_addr.s6_addr[10] = to->sin6_addr.s6_addr[11] = 0xff;
      memcpy (&to->sin6_addr.s6_addr[12], &((struct sockaddr_in *) &peer)->sin_addr, 4);
    }
  else if (peer.ss_family == AF_INET6)
    {
      to->sin6_addr = ((struct sockaddr_in6 *) &peer)->sin6_addr;
      to->sin6_scope_id = ((struct sockaddr_in6 *) &peer)->sin6_scope_id;
    }
  else
    {
      return FALSE;
    }
  to->sin6_port = htons (port);
  return TRUE;
}

static void
open_timing_path (NdAirplay *ap, GVariant *setup_reply)
{
  struct sockaddr_in6 to;
  guint64 port = 0;

  if (g_variant_lookup (setup_reply, "timingPort", "t", &port) && receiver_udp_address (ap, port, &to))
    sendto (ap->timing, "", 0, 0, (struct sockaddr *) &to, sizeof to);
}

/* The sound stream. Without it the cast goes on, silent. */
static void
setup_audio (NdAirplay *ap, const char *url)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariant) streams = NULL;
  GVariantBuilder stream, list;
  GVariantDict d;
  guint64 data_port = 0, control_port = 0;

  g_variant_builder_init (&stream, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&stream, "{sv}", "type", g_variant_new_uint64 (96));
  g_variant_builder_add (&stream, "{sv}", "ct", g_variant_new_uint64 (2)); /* ALAC */
  g_variant_builder_add (&stream, "{sv}", "spf", g_variant_new_uint64 (AUDIO_FRAMES));
  g_variant_builder_add (&stream, "{sv}", "audioFormat", g_variant_new_uint64 (AUDIO_FORMAT_ALAC_44100_16_2));
  g_variant_builder_add (&stream, "{sv}", "controlPort", g_variant_new_uint64 (0)); /* no resends: they'd add delay */
  g_variant_builder_add (&stream, "{sv}", "latencyMin", g_variant_new_uint64 (AUDIO_RATE / 4));
  g_variant_builder_add (&stream, "{sv}", "latencyMax", g_variant_new_uint64 (AUDIO_RATE * 2));
  g_variant_builder_add (&stream, "{sv}", "usingScreen", g_variant_new_boolean (TRUE));
  g_variant_builder_add (&stream, "{sv}", "isMedia", g_variant_new_boolean (TRUE));
  g_variant_builder_add (&stream, "{sv}", "audioMode", g_variant_new_string ("default"));
  g_variant_builder_init (&list, G_VARIANT_TYPE ("av"));
  g_variant_builder_add (&list, "v", g_variant_builder_end (&stream));
  g_variant_dict_init (&d, NULL);
  g_variant_dict_insert_value (&d, "streams", g_variant_builder_end (&list));

  reply = request_plist (ap, "SETUP", url, g_variant_dict_end (&d), &error);
  if (reply)
    streams = g_variant_lookup_value (reply, "streams", G_VARIANT_TYPE ("av"));
  if (streams && g_variant_n_children (streams) > 0)
    {
      g_autoptr(GVariant) first = g_variant_get_child_value (streams, 0);
      g_autoptr(GVariant) info = g_variant_get_variant (first);

      g_variant_lookup (info, "dataPort", "t", &data_port);
      g_variant_lookup (info, "controlPort", "t", &control_port);
    }
  if (!receiver_udp_address (ap, data_port, &ap->audio_data) ||
      !receiver_udp_address (ap, control_port, &ap->audio_control))
    {
      g_message ("NdAirplay: No sound: the receiver didn't set it up (%s)", error ? error->message : "no ports");
      return;
    }

  ap->audio = socket (AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (ap->audio < 0)
    {
      g_message ("NdAirplay: No sound: %s", g_strerror (errno));
      return;
    }
  ap->cbc = EVP_CIPHER_CTX_new ();
  RAND_bytes ((guint8 *) &ap->audio_seq, sizeof ap->audio_seq);
  RAND_bytes ((guint8 *) &ap->audio_rtp, sizeof ap->audio_rtp);
}

/* Keeps the session alive, as Apple's senders do. */
static gpointer
feedback_thread (gpointer data)
{
  NdAirplay *ap = data;
  gint64 next = g_get_monotonic_time () + FEEDBACK_SECONDS * G_USEC_PER_SEC;

  while (!g_atomic_int_get (&ap->stop))
    {
      g_autoptr(GBytes) reply = NULL;
      g_autoptr(GError) error = NULL;

      if (ap->v2 && ap->video >= 0)
        {
          g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&ap->video_lock);

          /* nothing new on screen: tell the TV we're still here */
          if (g_get_monotonic_time () - ap->last_video > G_USEC_PER_SEC)
            {
              guint8 heartbeat[128] = { 0 };

              heartbeat[4] = 0x02;
              heartbeat[6] = 0x1e;
              send_all (ap->video, heartbeat, sizeof heartbeat, NULL);
              ap->last_video = g_get_monotonic_time ();
            }
        }
      if (g_get_monotonic_time () < next)
        {
          g_usleep (100000);
          continue;
        }
      next += FEEDBACK_SECONDS * G_USEC_PER_SEC;
      reply = request (ap, "POST", "/feedback", NULL, NULL, &error);
      if (!reply)
        {
          g_message ("NdAirplay: The receiver stopped answering: %s", error->message);
          g_atomic_int_set (&ap->stop, 1);
        }
    }
  return NULL;
}

/* ---------------------------------------------------------------- session */

static gchar *
random_device_id (void)
{
  guint8 b[6];

  RAND_bytes (b, sizeof b);
  b[0] = (b[0] & 0xfe) | 0x02; /* locally administered, unicast */
  return g_strdup_printf ("%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
}

/* --------------------------------------------------------------- AirPlay 2 */

static guint64
lookup_uint (GVariant *dict, const char *key)
{
  g_autoptr(GVariant) v = g_variant_lookup_value (dict, key, NULL);

  if (v && g_variant_is_of_type (v, G_VARIANT_TYPE_UINT64))
    return g_variant_get_uint64 (v);
  if (v && g_variant_is_of_type (v, G_VARIANT_TYPE_INT64))
    return g_variant_get_int64 (v);
  return 0;
}

static guint16
lookup_port (GVariant *dict, const char *key)
{
  guint64 port = lookup_uint (dict, key);

  return port <= 65535 ? port : 0;
}

/* The receiver's description. AirPlay 1 receivers may not give one. */
static GVariant *
get_info (NdAirplay *ap)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) reply = request (ap, "GET", "/info", NULL, NULL, &error);
  GVariant *info;

  if (!reply || g_bytes_get_size (reply) == 0)
    return NULL;
  info = nd_bplist_read (g_bytes_get_data (reply, NULL), g_bytes_get_size (reply), &error);
  if (info && !g_variant_is_of_type (info, G_VARIANT_TYPE_VARDICT))
    g_clear_pointer (&info, g_variant_unref);
  return info;
}

/* AirPlay 2 receivers report a source version of 300 or more; UxPlay reports less. */
static gboolean
info_is_airplay2 (GVariant *info)
{
  const char *version = NULL;

  return info && g_variant_lookup (info, "sourceVersion", "&s", &version) &&
         g_ascii_strtoull (version, NULL, 10) >= 300;
}

static GBytes *
hap_post (gpointer conn, const char *path, guint hkp, GBytes *body, GError **error)
{
  g_autofree gchar *header = g_strdup_printf ("X-Apple-HKP: %u\r\n", hkp);

  return request_full (conn, "POST", path, header, "application/octet-stream", body, error);
}

typedef struct
{
  NdAirplayAskCode ask;
  gpointer         data;
  const char      *receiver;
} AskCode;

static gchar *
ask_code (gpointer data)
{
  AskCode *a = data;

  return a->ask (a->receiver, a->data);
}

/* A fresh control connection, for a new start at pairing. */
static gboolean
reconnect (NdAirplay *ap, GError **error)
{
  close (ap->control);
  g_byte_array_set_size (ap->plain_in, 0);
  g_byte_array_set_size (ap->raw_in, 0);
  ap->control = tcp_connect (ap->host, ap->port, error);
  return ap->control >= 0;
}

/* ----- the keys kept from pairing: one key file per TV, readable only by us */

static gchar *
keys_path (const char *keys_dir, GVariant *info, const char *host)
{
  const char *id = NULL;
  g_autofree gchar *name = NULL;

  if (!g_variant_lookup (info, "deviceID", "&s", &id) && !g_variant_lookup (info, "pi", "&s", &id))
    id = host;
  name = g_strdup_printf ("%s.keys", id);
  g_strcanon (name, G_CSET_a_2_z G_CSET_A_2_Z G_CSET_DIGITS ".-_", '-');
  return g_build_filename (keys_dir, name, NULL);
}

static gboolean
hex_to (const char *hex, guint8 *out, gsize len)
{
  if (!hex || strlen (hex) != len * 2)
    return FALSE;
  for (gsize i = 0; i < len; i++)
    {
      int hi = g_ascii_xdigit_value (hex[2 * i]), lo = g_ascii_xdigit_value (hex[2 * i + 1]);

      if (hi < 0 || lo < 0)
        return FALSE;
      out[i] = hi << 4 | lo;
    }
  return TRUE;
}

static gchar *
to_hex (const guint8 *data, gsize len)
{
  GString *s = g_string_sized_new (len * 2);

  for (gsize i = 0; i < len; i++)
    g_string_append_printf (s, "%02x", data[i]);
  return g_string_free (s, FALSE);
}

static NdHapCredentials *
load_keys (const char *path)
{
  g_autoptr(GKeyFile) kf = g_key_file_new ();
  g_autoptr(NdHapCredentials) c = g_new0 (NdHapCredentials, 1);
  g_autofree gchar *ltsk = NULL, *ltpk = NULL, *receiver_ltpk = NULL;

  if (!g_key_file_load_from_file (kf, path, G_KEY_FILE_NONE, NULL))
    return NULL;
  c->pairing_id = g_key_file_get_string (kf, "pairing", "our-id", NULL);
  c->receiver_id = g_key_file_get_string (kf, "pairing", "receiver-id", NULL);
  ltsk = g_key_file_get_string (kf, "pairing", "our-secret-key", NULL);
  ltpk = g_key_file_get_string (kf, "pairing", "our-public-key", NULL);
  receiver_ltpk = g_key_file_get_string (kf, "pairing", "receiver-public-key", NULL);
  if (!c->pairing_id || !c->receiver_id || !hex_to (ltsk, c->ltsk, 32) || !hex_to (ltpk, c->ltpk, 32) ||
      !hex_to (receiver_ltpk, c->receiver_ltpk, 32))
    return NULL;
  return g_steal_pointer (&c);
}

static void
save_keys (const char *path, const NdHapCredentials *c)
{
  g_autoptr(GKeyFile) kf = g_key_file_new ();
  g_autofree gchar *dir = g_path_get_dirname (path);
  g_autofree gchar *ltsk = to_hex (c->ltsk, 32), *ltpk = to_hex (c->ltpk, 32), *receiver_ltpk = to_hex (c->receiver_ltpk, 32);
  g_autofree gchar *data = NULL;
  g_autoptr(GError) error = NULL;
  gsize len;

  g_key_file_set_string (kf, "pairing", "our-id", c->pairing_id);
  g_key_file_set_string (kf, "pairing", "our-secret-key", ltsk);
  g_key_file_set_string (kf, "pairing", "our-public-key", ltpk);
  g_key_file_set_string (kf, "pairing", "receiver-id", c->receiver_id);
  g_key_file_set_string (kf, "pairing", "receiver-public-key", receiver_ltpk);
  data = g_key_file_to_data (kf, &len, NULL);
  if (g_mkdir_with_parents (dir, 0700) < 0 ||
      !g_file_set_contents_full (path, data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
    g_warning ("NdAirplay: Can't keep the pairing keys in %s: %s", path, error ? error->message : g_strerror (errno));
  OPENSSL_cleanse (data, len);
}

/* Pairs with the TV: with the keys from last time if it still knows them, else with no code
 * if it lets anyone cast, else with the code on its screen. Returns the session secret. */
static GBytes *
pair (NdAirplay *ap, GVariant *info, const char *keys_dir, NdAirplayAskCode ask, gpointer ask_data, GError **error)
{
  g_autofree gchar *path = keys_path (keys_dir, info, ap->host);
  g_autoptr(NdHapCredentials) keys = load_keys (path);
  g_autoptr(GError) local = NULL;
  guint64 flags = lookup_uint (info, "statusFlags");
  const char *name = ap->host;
  AskCode a = { ask, ask_data, NULL };
  GBytes *shared;

  g_variant_lookup (info, "name", "&s", &name);
  a.receiver = name;

  if (keys)
    {
      shared = nd_hap_pair_verify (hap_post, ap, keys, &local);
      if (shared)
        return shared;
      if (!g_error_matches (local, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED) &&
          !g_error_matches (local, ND_HAP_ERROR, ND_HAP_ERROR_WRONG_CODE) &&
          !g_error_matches (local, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN))
        {
          g_propagate_error (error, g_steal_pointer (&local));
          return NULL;
        }
      /* the TV forgot us, or was reset */
      g_message ("NdAirplay: %s didn't accept the keys from last time (%s): pairing again", name, local->message);
      g_unlink (path);
      g_clear_error (&local);
      if (!reconnect (ap, error))
        return NULL;
    }

  if (!(flags & (STATUS_PIN_REQUIRED | STATUS_ACCESS_CONTROL)))
    {
      shared = nd_hap_pair_transient (hap_post, ap, &local);
      if (shared || !g_error_matches (local, ND_HAP_ERROR, ND_HAP_ERROR_WRONG_CODE))
        {
          if (!shared)
            g_propagate_error (error, g_steal_pointer (&local));
          return shared;
        }
      g_clear_error (&local);
      if (!reconnect (ap, error))
        return NULL;
    }

  if (!ask)
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_NO_CODE, "%s wants the code it shows, and nothing here can ask for it", name);
      return NULL;
    }
  g_message ("NdAirplay: Pairing with %s with the code on its screen", name);
  g_clear_pointer (&keys, nd_hap_credentials_free);
  keys = nd_hap_pair_setup (hap_post, ap, "LapCast", ask_code, &a, error);
  if (!keys)
    return NULL;
  save_keys (path, keys);
  return nd_hap_pair_verify (hap_post, ap, keys, error);
}

/* ----- the event connection: the TV sends requests, we say OK */

static gpointer
events_thread (gpointer data)
{
  NdAirplay *ap = data;
  NdHapChannel channel;
  g_autoptr(GByteArray) raw = g_byte_array_new ();
  g_autoptr(GByteArray) plain = g_byte_array_new ();

  /* the TV is the client here, so the labels swap */
  nd_hap_channel_init (&channel, g_bytes_get_data (ap->shared, NULL), g_bytes_get_size (ap->shared),
                       "Events-Salt", "Events-Read-Encryption-Key", "Events-Write-Encryption-Key");
  while (!g_atomic_int_get (&ap->stop))
    {
      struct pollfd pfd = { .fd = ap->events, .events = POLLIN };
      guint8 buf[4096];
      const char *end;
      ssize_t n;

      if (poll (&pfd, 1, 500) <= 0)
        continue;
      n = recv (ap->events, buf, sizeof buf, 0);
      if (n <= 0)
        break;
      g_byte_array_append (raw, buf, n);
      if (!nd_hap_channel_open (&channel, raw, plain))
        break;
      while (plain->len > 0 && (end = g_strstr_len ((const char *) plain->data, plain->len, "\r\n\r\n")))
        {
          gsize head_len = end + 4 - (const char *) plain->data, body_len = 0;
          g_autofree gchar *head = g_strndup ((const char *) plain->data, head_len);
          g_auto(GStrv) lines = g_strsplit (head, "\r\n", -1);
          g_autofree gchar *reply = NULL;
          g_autoptr(GByteArray) sealed = NULL;
          guint cseq = 0;

          for (guint i = 0; lines[i]; i++)
            {
              if (g_ascii_strncasecmp (lines[i], "Content-Length:", 15) == 0)
                body_len = g_ascii_strtoull (lines[i] + 15, NULL, 10);
              else if (g_ascii_strncasecmp (lines[i], "CSeq:", 5) == 0)
                cseq = g_ascii_strtoull (lines[i] + 5, NULL, 10);
            }
          if (plain->len < head_len + body_len)
            break;
          g_debug ("NdAirplay: Event from the TV: %s", lines[0]);
          g_byte_array_remove_range (plain, 0, head_len + body_len);
          reply = g_strdup_printf ("RTSP/1.0 200 OK\r\nCSeq: %u\r\nContent-Length: 0\r\n\r\n", cseq);
          sealed = nd_hap_channel_seal (&channel, (const guint8 *) reply, strlen (reply));
          send_all (ap->events, sealed->data, sealed->len, NULL);
        }
    }
  return NULL;
}

static GVariant *
streams_plist (GVariant *stream)
{
  GVariantBuilder list;
  GVariantDict d;

  g_variant_builder_init (&list, G_VARIANT_TYPE ("av"));
  g_variant_builder_add (&list, "v", stream);
  g_variant_dict_init (&d, NULL);
  g_variant_dict_insert_value (&d, "streams", g_variant_builder_end (&list));
  return g_variant_dict_end (&d);
}

/* The first stream in a SETUP reply's list. */
static GVariant *
first_stream (GVariant *reply)
{
  g_autoptr(GVariant) streams = reply ? g_variant_lookup_value (reply, "streams", G_VARIANT_TYPE ("av")) : NULL;
  g_autoptr(GVariant) first = NULL;

  if (!streams || g_variant_n_children (streams) == 0)
    return NULL;
  first = g_variant_get_child_value (streams, 0);
  return g_variant_get_variant (first);
}

static guint64
random_id (void)
{
  guint64 id;

  RAND_bytes ((guint8 *) &id, sizeof id);
  return id & G_MAXINT64; /* positive, so it reads the same as signed or unsigned */
}

/* Sound, keyed with shk. Without it the cast goes on, silent. */
static void
setup_audio_v2 (NdAirplay *ap, const char *url)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariant) info = NULL;
  struct sockaddr_in6 local = { .sin6_family = AF_INET6 };
  socklen_t local_len = sizeof local;
  GVariantBuilder stream;

  /* our end first: its port goes in the request, for the TV's resend requests (ignored) */
  ap->audio = socket (AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (ap->audio < 0 || bind (ap->audio, (struct sockaddr *) &local, sizeof local) < 0 ||
      getsockname (ap->audio, (struct sockaddr *) &local, &local_len) < 0)
    goto no_sound;

  RAND_bytes (ap->shk, sizeof ap->shk);
  g_variant_builder_init (&stream, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&stream, "{sv}", "type", g_variant_new_uint64 (96));
  g_variant_builder_add (&stream, "{sv}", "streamConnectionID", g_variant_new_uint64 (random_id ()));
  g_variant_builder_add (&stream, "{sv}", "ct", g_variant_new_uint64 (2)); /* ALAC */
  g_variant_builder_add (&stream, "{sv}", "spf", g_variant_new_uint64 (AUDIO_FRAMES));
  g_variant_builder_add (&stream, "{sv}", "sr", g_variant_new_uint64 (AUDIO_RATE));
  g_variant_builder_add (&stream, "{sv}", "audioFormat", g_variant_new_uint64 (AUDIO_FORMAT_ALAC_44100_16_2));
  g_variant_builder_add (&stream, "{sv}", "audioMode", g_variant_new_string ("default"));
  g_variant_builder_add (&stream, "{sv}", "usingScreen", g_variant_new_boolean (TRUE));
  g_variant_builder_add (&stream, "{sv}", "latencyMin", g_variant_new_uint64 (0));
  g_variant_builder_add (&stream, "{sv}", "latencyMax", g_variant_new_uint64 (AUDIO_RATE * V2_AUDIO_LATENCY_MS / 1000));
  g_variant_builder_add (&stream, "{sv}", "controlPort", g_variant_new_uint64 (ntohs (local.sin6_port)));
  g_variant_builder_add (&stream, "{sv}", "shk", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, ap->shk, sizeof ap->shk, 1));

  reply = request_plist (ap, "SETUP", url, streams_plist (g_variant_builder_end (&stream)), &error);
  info = first_stream (reply);
  if (info && receiver_udp_address (ap, lookup_uint (info, "dataPort"), &ap->audio_data) &&
      receiver_udp_address (ap, lookup_uint (info, "controlPort"), &ap->audio_control))
    {
      RAND_bytes ((guint8 *) &ap->audio_seq, sizeof ap->audio_seq);
      RAND_bytes ((guint8 *) &ap->audio_rtp, sizeof ap->audio_rtp);
      return;
    }

no_sound:
  g_message ("NdAirplay: No sound: the TV didn't set it up (%s)", error ? error->message : g_strerror (errno));
  if (ap->audio >= 0)
    close (ap->audio);
  ap->audio = -1;
}

static gboolean
start_timing (NdAirplay *ap, guint16 *port, GError **error)
{
  struct sockaddr_in6 local = { .sin6_family = AF_INET6 };
  socklen_t local_len = sizeof local;

  ap->timing = socket (AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (ap->timing < 0 || bind (ap->timing, (struct sockaddr *) &local, sizeof local) < 0 ||
      getsockname (ap->timing, (struct sockaddr *) &local, &local_len) < 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno), "can't open a timing port: %s", g_strerror (errno));
      return FALSE;
    }
  *port = ntohs (local.sin6_port);
  ap->timing_thread = g_thread_new ("airplay-timing", timing_thread, ap);
  return TRUE;
}

static gboolean
connect_v2 (NdAirplay *ap, GVariant *info, const char *keys_dir, NdAirplayAskCode ask, gpointer ask_data, GError **error)
{
  g_autofree gchar *device_id = random_device_id ();
  g_autofree gchar *video_url = NULL;
  g_autofree gchar *record_headers = NULL;
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariant) video = NULL;
  GVariantDict d;
  GVariantBuilder stream, stamps;
  guint16 timing_port = 0, event_port, data_port;
  guint8 shk[16], shiv[16];
  static const char *stamp_names[] = { "SubSu", "BePxT", "AfPxT", "BefEn", "EmEnc" };

  ap->v2 = TRUE;
  ap->shared = pair (ap, info, keys_dir, ask, ask_data, error);
  if (!ap->shared)
    return FALSE;
  nd_hap_channel_init (&ap->channel, g_bytes_get_data (ap->shared, NULL), g_bytes_get_size (ap->shared),
                       "Control-Salt", "Control-Write-Encryption-Key", "Control-Read-Encryption-Key");
  ap->encrypted = TRUE;

  if (!start_timing (ap, &timing_port, error))
    return FALSE;

  {
    g_autofree gchar *uuid = g_uuid_string_random ();

    ap->session_uuid = g_ascii_strup (uuid, -1);
  }
  ap->url = g_strdup_printf ("rtsp://%s/%" G_GUINT64_FORMAT, ap->host, random_id ());
  g_variant_dict_init (&d, NULL);
  g_variant_dict_insert (&d, "deviceID", "s", device_id);
  g_variant_dict_insert (&d, "macAddress", "s", device_id);
  g_variant_dict_insert (&d, "sessionUUID", "s", ap->session_uuid);
  g_variant_dict_insert (&d, "sourceVersion", "s", SOURCE_VERSION_2);
  g_variant_dict_insert (&d, "isScreenMirroringSession", "b", TRUE);
  g_variant_dict_insert (&d, "timingProtocol", "s", "NTP");
  g_variant_dict_insert (&d, "osBuildVersion", "s", "13F69");
  g_variant_dict_insert (&d, "model", "s", "LapCast");
  g_variant_dict_insert (&d, "name", "s", "LapCast");
  g_variant_dict_insert (&d, "updateSessionRequest", "b", FALSE);
  g_variant_dict_insert (&d, "combinedGetInfoWithControlSetup", "b", TRUE);
  g_variant_dict_insert (&d, "timingPort", "t", (guint64) timing_port);
  reply = request_plist (ap, "SETUP", ap->url, g_variant_dict_end (&d), error);
  if (!reply)
    return FALSE;
  open_timing_path (ap, reply);

  event_port = lookup_port (reply, "eventPort");
  if (event_port)
    {
      g_autoptr(GError) local = NULL;

      ap->events = tcp_connect (ap->host, event_port, &local);
      if (ap->events >= 0)
        ap->events_thread = g_thread_new ("airplay-events", events_thread, ap);
      else
        g_message ("NdAirplay: No event connection: %s", local->message);
    }

  if (!lookup_uint (reply, "skipRecord"))
    {
      g_autoptr(GBytes) record = NULL;

      record_headers = g_strdup_printf ("Session: %s\r\nRange: npt=0-\r\nRTP-Info: seq=0;rtptime=0\r\n", ap->session_uuid);
      record = request_full (ap, "RECORD", ap->url, record_headers, NULL, NULL, error);
      if (!record)
        return FALSE;
    }

  setup_audio_v2 (ap, ap->url);

  /* the mirroring stream: shk and shiv are only there for the form; the keys come from the pairing */
  ap->stream_id = random_id ();
  memcpy (shk, ap->channel.write_key, 16);
  memcpy (shiv, ap->channel.read_key, 16);
  g_variant_builder_init (&stamps, G_VARIANT_TYPE ("av"));
  for (guint i = 0; i < G_N_ELEMENTS (stamp_names); i++)
    {
      GVariantDict stamp;

      g_variant_dict_init (&stamp, NULL);
      g_variant_dict_insert (&stamp, "name", "s", stamp_names[i]);
      g_variant_builder_add (&stamps, "v", g_variant_dict_end (&stamp));
    }
  g_variant_builder_init (&stream, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&stream, "{sv}", "type", g_variant_new_uint64 (110));
  g_variant_builder_add (&stream, "{sv}", "streamConnectionID", g_variant_new_uint64 (ap->stream_id));
  g_variant_builder_add (&stream, "{sv}", "latencyMs", g_variant_new_uint64 (V2_VIDEO_LATENCY_MS));
  g_variant_builder_add (&stream, "{sv}", "timestampInfo", g_variant_builder_end (&stamps));
  g_variant_builder_add (&stream, "{sv}", "shk", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, shk, 16, 1));
  g_variant_builder_add (&stream, "{sv}", "shiv", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, shiv, 16, 1));
  video_url = g_strdup_printf ("rtsp://%s/%" G_GUINT64_FORMAT, ap->host, ap->stream_id);
  g_clear_pointer (&reply, g_variant_unref);
  reply = request_plist (ap, "SETUP", video_url, streams_plist (g_variant_builder_end (&stream)), error);
  if (!reply)
    return FALSE;
  video = first_stream (reply);
  data_port = video ? lookup_port (video, "dataPort") : 0;
  if (!data_port)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "the TV didn't open a video port");
      return FALSE;
    }

  ap->video = tcp_connect (ap->host, data_port, error);
  if (ap->video < 0)
    return FALSE;
  {
    g_autofree gchar *salt = g_strdup_printf ("DataStream-Salt%" G_GUINT64_FORMAT, ap->stream_id);

    nd_hap_hkdf (g_bytes_get_data (ap->shared, NULL), g_bytes_get_size (ap->shared), salt,
                 "DataStream-Output-Encryption-Key", ap->video_chacha);
  }
  ap->sps = g_byte_array_new ();
  ap->pps = g_byte_array_new ();
  ap->sent_sps = g_byte_array_new ();
  ap->sent_pps = g_byte_array_new ();
  ap->last_video = g_get_monotonic_time ();
  ap->feedback_thread = g_thread_new ("airplay-feedback", feedback_thread, ap);
  g_message ("NdAirplay: Mirroring to AirPlay 2 receiver %s (video port %u, %s)", ap->host, data_port,
             ap->audio >= 0 ? "with sound" : "without sound");
  return TRUE;
}

NdAirplay *
nd_airplay_connect (const char       *host,
                    guint16           port,
                    const char       *keys_dir,
                    NdAirplayAskCode  ask,
                    gpointer          ask_data,
                    GError          **error)
{
  g_autofree NdAirplay *ap = g_new0 (NdAirplay, 1);
  g_autofree gchar *device_id = random_device_id ();
  g_autofree gchar *session_uuid = g_uuid_string_random ();
  const gchar *url = NULL;
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariant) streams = NULL;
  g_autoptr(GVariant) info = NULL;
  guint8 keymsg[164], ekey[72] = { 'F', 'P', 'L', 'Y', 0x01, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x3c };
  guint8 eiv[16];
  guint64 stream_id, data_port = 0;
  guint16 timing_port = 0;
  GVariantDict d;

  ap->host = g_strdup (host);
  ap->port = port;
  ap->control = ap->video = ap->timing = ap->audio = ap->events = -1;
  g_mutex_init (&ap->control_lock);
  g_mutex_init (&ap->video_lock);
  ap->plain_in = g_byte_array_new ();
  ap->raw_in = g_byte_array_new ();

  ap->control = tcp_connect (host, port, error);
  if (ap->control < 0)
    goto fail;

  info = get_info (ap);
  if (info_is_airplay2 (info))
    {
      if (!connect_v2 (ap, info, keys_dir, ask, ask_data, error))
        goto fail;
      return g_steal_pointer (&ap);
    }

  if (!fairplay_setup (ap, keymsg, error))
    goto fail;

  /* Any wrapped key will do: we unwrap it the way the receiver will. */
  RAND_bytes (ekey + 16, sizeof ekey - 16);
  RAND_bytes (eiv, sizeof eiv);
  memcpy (ap->eiv, eiv, sizeof eiv);
  playfair_decrypt (keymsg, ekey, ap->aeskey);

  /* the UDP port the receiver asks for our time on */
  if (!start_timing (ap, &timing_port, error))
    goto fail;

  ap->url = g_strdup_printf ("rtsp://%s/%u", host, g_random_int ());
  url = ap->url;
  g_variant_dict_init (&d, NULL);
  g_variant_dict_insert (&d, "deviceID", "s", device_id);
  g_variant_dict_insert (&d, "macAddress", "s", device_id);
  g_variant_dict_insert (&d, "sessionUUID", "s", session_uuid);
  g_variant_dict_insert (&d, "model", "s", "LapCast");
  g_variant_dict_insert (&d, "name", "s", "LapCast");
  g_variant_dict_insert (&d, "sourceVersion", "s", "550.10");
  g_variant_dict_insert (&d, "isScreenMirroringSession", "b", TRUE);
  g_variant_dict_insert (&d, "timingProtocol", "s", "NTP");
  g_variant_dict_insert (&d, "timingPort", "t", (guint64) timing_port);
  g_variant_dict_insert_value (&d, "ekey", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, ekey, sizeof ekey, 1));
  g_variant_dict_insert_value (&d, "eiv", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, eiv, sizeof eiv, 1));
  reply = request_plist (ap, "SETUP", url, g_variant_dict_end (&d), error);
  if (!reply)
    goto fail;
  open_timing_path (ap, reply);
  g_clear_pointer (&reply, g_variant_unref);

  /* the mirroring stream */
  RAND_bytes ((guint8 *) &stream_id, sizeof stream_id);
  stream_id &= G_MAXINT64; /* positive, so it reads the same as signed or unsigned */
  {
    GVariantBuilder stream, list;

    g_variant_builder_init (&stream, G_VARIANT_TYPE ("a{sv}"));
    g_variant_builder_add (&stream, "{sv}", "type", g_variant_new_uint64 (110));
    g_variant_builder_add (&stream, "{sv}", "streamConnectionID", g_variant_new_uint64 (stream_id));
    g_variant_builder_add (&stream, "{sv}", "latencyMs", g_variant_new_uint64 (90));
    g_variant_builder_init (&list, G_VARIANT_TYPE ("av"));
    g_variant_builder_add (&list, "v", g_variant_builder_end (&stream));
    g_variant_dict_init (&d, NULL);
    g_variant_dict_insert_value (&d, "streams", g_variant_builder_end (&list));
  }
  reply = request_plist (ap, "SETUP", url, g_variant_dict_end (&d), error);
  if (!reply)
    goto fail;
  streams = g_variant_lookup_value (reply, "streams", G_VARIANT_TYPE ("av"));
  if (streams && g_variant_n_children (streams) > 0)
    {
      g_autoptr(GVariant) first = g_variant_get_child_value (streams, 0);
      g_autoptr(GVariant) stream = g_variant_get_variant (first);

      g_variant_lookup (stream, "dataPort", "t", &data_port);
    }
  if (data_port == 0 || data_port > 65535)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "the receiver didn't open a video port");
      goto fail;
    }

  setup_audio (ap, url);

  {
    g_autoptr(GBytes) record = request (ap, "RECORD", url, NULL, NULL, error);
    if (!record)
      goto fail;
  }

  ap->video = tcp_connect (host, data_port, error);
  if (ap->video < 0)
    goto fail;

  {
    g_autofree gchar *key_label = g_strdup_printf ("AirPlayStreamKey%" G_GUINT64_FORMAT, stream_id);
    g_autofree gchar *iv_label = g_strdup_printf ("AirPlayStreamIV%" G_GUINT64_FORMAT, stream_id);

    sha512_16 (key_label, ap->aeskey, ap->video_key);
    sha512_16 (iv_label, ap->aeskey, ap->video_iv);
  }
  ap->ctr = EVP_CIPHER_CTX_new ();
  EVP_EncryptInit_ex (ap->ctr, EVP_aes_128_ctr (), NULL, ap->video_key, ap->video_iv);
  ap->sps = g_byte_array_new ();
  ap->pps = g_byte_array_new ();

  ap->feedback_thread = g_thread_new ("airplay-feedback", feedback_thread, ap);
  g_message ("NdAirplay: Mirroring to %s (video port %" G_GUINT64_FORMAT ")", host, data_port);
  return g_steal_pointer (&ap);

fail:
  nd_airplay_close (g_steal_pointer (&ap));
  return NULL;
}

/* ------------------------------------------------------------------ video */

/* Calls fn for each NAL unit in an Annex B byte stream. */
static void
for_each_nal (const guint8 *p, gsize len, void (*fn) (const guint8 *nal, gsize len, gpointer data), gpointer data)
{
  gsize i = 0, start = 0;
  gboolean in_nal = FALSE;

  while (i + 3 <= len)
    {
      if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
        {
          if (in_nal)
            {
              gsize end = i;

              while (end > start && p[end - 1] == 0) /* a 4-byte start code's leading zero */
                end--;
              fn (p + start, end - start, data);
            }
          i += 3;
          start = i;
          in_nal = TRUE;
          continue;
        }
      i++;
    }
  if (in_nal && start < len)
    fn (p + start, len - start, data);
}

typedef struct
{
  NdAirplay  *ap;
  GByteArray *frame;
  gboolean    idr;
} FrameBuilder;

static void
add_nal (const guint8 *nal, gsize len, gpointer data)
{
  FrameBuilder *fb = data;
  guint8 type, size[4];

  if (len == 0)
    return;
  type = nal[0] & 0x1f;
  switch (type)
    {
    case 7:
      g_byte_array_set_size (fb->ap->sps, 0);
      g_byte_array_append (fb->ap->sps, nal, len);
      return;
    case 8:
      g_byte_array_set_size (fb->ap->pps, 0);
      g_byte_array_append (fb->ap->pps, nal, len);
      return;
    case 9:  /* access unit delimiters aren't sent */
      return;
    case 5:
      fb->idr = TRUE;
      break;
    }
  size[0] = len >> 24;
  size[1] = len >> 16;
  size[2] = len >> 8;
  size[3] = len;
  g_byte_array_append (fb->frame, size, 4);
  g_byte_array_append (fb->frame, nal, len);
}

/* The codec packet: the SPS and PPS in avcC form, and the picture size. */
static gboolean
send_codec (NdAirplay *ap, guint64 ts, GError **error)
{
  guint8 header[128] = { 0 };
  g_autoptr(GByteArray) avcc = g_byte_array_new ();
  guint8 fixed[8] = { 0x01, ap->sps->data[1], ap->sps->data[2], ap->sps->data[3], 0xff, 0xe1,
                      ap->sps->len >> 8, ap->sps->len & 0xff };
  guint8 pps_head[3] = { 0x01, ap->pps->len >> 8, ap->pps->len & 0xff };

  g_byte_array_append (avcc, fixed, sizeof fixed);
  g_byte_array_append (avcc, ap->sps->data, ap->sps->len);
  g_byte_array_append (avcc, pps_head, sizeof pps_head);
  g_byte_array_append (avcc, ap->pps->data, ap->pps->len);

  put_le32 (header, avcc->len);
  header[4] = 0x01;
  header[6] = 0x16;
  header[7] = 0x01;
  put_le64 (header + 8, ts);
  put_le_float (header + 16, ap->width);
  put_le_float (header + 20, ap->height);
  put_le_float (header + 40, ap->width);
  put_le_float (header + 44, ap->height);
  put_le_float (header + 56, ap->width);
  put_le_float (header + 60, ap->height);
  return send_all (ap->video, header, sizeof header, error) &&
         send_all (ap->video, avcc->data, avcc->len, error);
}

/* AirPlay 2: the codec packet only when the SPS or PPS change, with Apple's trailer and the
 * size in three places; each frame sealed with the header as associated data. */
static gboolean
send_h264_v2 (NdAirplay *ap, FrameBuilder *fb, GError **error)
{
  g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&ap->video_lock);
  g_autoptr(GByteArray) packet = g_byte_array_sized_new (128 + fb->frame->len + 16);
  guint8 header[128] = { 0 }, nonce[12], tag[16];
  /* when to show it: now, plus the latency we asked for, on the clock our timing replies give */
  guint64 ts = to_ntp (now_ns (), TRUE) + ((guint64) V2_VIDEO_LATENCY_MS << 32) / 1000;

  ts = MAX (ts, ap->last_ts + 1);
  ap->last_ts = ts;

  if (ap->sps->len >= 4 && ap->pps->len > 0 &&
      (!ap->sent_codec || ap->sps->len != ap->sent_sps->len || memcmp (ap->sps->data, ap->sent_sps->data, ap->sps->len) ||
       ap->pps->len != ap->sent_pps->len || memcmp (ap->pps->data, ap->sent_pps->data, ap->pps->len)))
    {
      g_autoptr(GByteArray) avcc = g_byte_array_new ();
      guint8 fixed[8] = { 0x01, ap->sps->data[1], ap->sps->data[2], ap->sps->data[3], 0xff, 0xe1,
                          ap->sps->len >> 8, ap->sps->len & 0xff };
      guint8 pps_head[3] = { 0x01, ap->pps->len >> 8, ap->pps->len & 0xff };
      static const guint8 trailer[4] = { 0x02, 0x00, 0x00, 0x00 };
      static const guint size_at[] = { 16, 40, 56 };

      g_byte_array_append (avcc, fixed, sizeof fixed);
      g_byte_array_append (avcc, ap->sps->data, ap->sps->len);
      g_byte_array_append (avcc, pps_head, sizeof pps_head);
      g_byte_array_append (avcc, ap->pps->data, ap->pps->len);
      g_byte_array_append (avcc, trailer, sizeof trailer);
      put_le32 (header, avcc->len);
      header[4] = 0x01;
      header[6] = 0x16;
      header[7] = 0x01;
      put_le64 (header + 8, ts);
      for (guint i = 0; i < G_N_ELEMENTS (size_at); i++)
        {
          put_le_float (header + size_at[i], ap->width);
          put_le_float (header + size_at[i] + 4, ap->height);
        }
      g_byte_array_append (packet, header, sizeof header);
      g_byte_array_append (packet, avcc->data, avcc->len);
      if (!send_all (ap->video, packet->data, packet->len, error))
        return FALSE;
      g_byte_array_set_size (packet, 0);
      g_byte_array_set_size (ap->sent_sps, 0);
      g_byte_array_append (ap->sent_sps, ap->sps->data, ap->sps->len);
      g_byte_array_set_size (ap->sent_pps, 0);
      g_byte_array_append (ap->sent_pps, ap->pps->data, ap->pps->len);
      ap->sent_codec = TRUE;
      ts = ++ap->last_ts;
    }
  if (!ap->sent_codec)
    return TRUE; /* nothing to show until the first keyframe with its SPS and PPS */

  memset (header, 0, sizeof header);
  put_le32 (header, fb->frame->len + 16);
  header[5] = fb->idr ? 0x10 : 0x00;
  put_le64 (header + 8, ts);
  nd_hap_nonce (ap->video_nonce++, nonce);
  nd_hap_seal (ap->video_chacha, nonce, header, sizeof header, fb->frame->data, fb->frame->len, tag);
  g_byte_array_append (packet, header, sizeof header);
  g_byte_array_append (packet, fb->frame->data, fb->frame->len);
  g_byte_array_append (packet, tag, sizeof tag);
  ap->last_video = g_get_monotonic_time ();
  return send_all (ap->video, packet->data, packet->len, error);
}

/**
 * nd_airplay_send_h264:
 * @annexb: one access unit, as an H.264 Annex B byte stream
 *
 * Sends a frame of @width by @height, stamped with the time now. Keyframes must carry their
 * SPS and PPS. Not thread safe: send from one thread at a time.
 */
gboolean
nd_airplay_send_h264 (NdAirplay *ap, const guint8 *annexb, gsize len, guint width, guint height, GError **error)
{
  FrameBuilder fb = { ap, g_byte_array_new (), FALSE };
  guint8 header[128] = { 0 };
  guint64 ts = to_ntp (now_ns (), FALSE);
  gboolean ok = FALSE;
  int out_len = 0;

  if (g_atomic_int_get (&ap->stop))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED, "the receiver stopped answering");
      goto out;
    }
  for_each_nal (annexb, len, add_nal, &fb);
  if (width != ap->width || height != ap->height)
    {
      ap->width = width;
      ap->height = height;
      ap->sent_codec = FALSE; /* the receiver learns the new size from the next codec packet */
    }
  if (fb.frame->len == 0)
    {
      ok = TRUE;
      goto out;
    }
  if (ap->v2)
    {
      ok = send_h264_v2 (ap, &fb, error);
      goto out;
    }
  if (fb.idr || !ap->sent_codec)
    {
      if (ap->sps->len < 4 || ap->pps->len == 0)
        {
          ok = TRUE; /* nothing to show until the first keyframe with its SPS and PPS */
          goto out;
        }
      if (!send_codec (ap, ts, error))
        goto out;
      ap->sent_codec = TRUE;
    }

  EVP_EncryptUpdate (ap->ctr, fb.frame->data, &out_len, fb.frame->data, fb.frame->len);
  put_le32 (header, fb.frame->len);
  header[4] = 0x00;
  header[5] = fb.idr ? 0x10 : 0x00;
  put_le64 (header + 8, ts);
  ok = send_all (ap->video, header, sizeof header, error) &&
       send_all (ap->video, fb.frame->data, fb.frame->len, error);

out:
  g_byte_array_unref (fb.frame);
  return ok;
}

/* ------------------------------------------------------------------ sound */

typedef struct
{
  guint8 *out;
  gsize   bit;
} BitWriter;

static void
put_bits (BitWriter *w, guint32 value, guint count)
{
  for (gint i = count - 1; i >= 0; i--)
    {
      if ((value >> i) & 1)
        w->out[w->bit / 8] |= 0x80 >> (w->bit % 8);
      w->bit++;
    }
}

/* An uncompressed ALAC frame: a stereo element marked "not compressed", each sample as a
 * 16-bit big-endian number, left then right, then the end mark. */
static void
make_alac_frame (const gint16 *pcm, guint8 out[ALAC_FRAME_BYTES])
{
  BitWriter w = { out, 0 };

  memset (out, 0, ALAC_FRAME_BYTES);
  put_bits (&w, 1, 3);   /* a channel pair */
  put_bits (&w, 0, 4);   /* element instance */
  put_bits (&w, 0, 12);  /* unused */
  put_bits (&w, 0, 1);   /* a full frame: no sample count follows */
  put_bits (&w, 0, 2);   /* no shifted bytes */
  put_bits (&w, 1, 1);   /* not compressed */
  for (guint i = 0; i < AUDIO_FRAMES * 2; i++)
    put_bits (&w, (guint16) pcm[i], 16);
  put_bits (&w, 7, 3);   /* the end */
}

static void
send_audio_sync (NdAirplay *ap, guint64 ns)
{
  guint8 sync[20] = { ap->audio_started ? 0x80 : 0x90, 0xd4, 0x00, 0x04 };

  if (ap->v2)
    {
      /* the sample being sent now, less the latency, goes with this time; then the sample */
      guint32 latency = AUDIO_RATE * V2_AUDIO_LATENCY_MS / 1000, at = ap->audio_rtp - latency;

      sync[4] = at >> 24;
      sync[5] = at >> 16;
      sync[6] = at >> 8;
      sync[7] = at;
      put_be64 (sync + 8, to_ntp (ns, TRUE));
      sync[16] = ap->audio_rtp >> 24;
      sync[17] = ap->audio_rtp >> 16;
      sync[18] = ap->audio_rtp >> 8;
      sync[19] = ap->audio_rtp;
      sendto (ap->audio, sync, sizeof sync, 0, (struct sockaddr *) &ap->audio_control, sizeof ap->audio_control);
      return;
    }

  sync[4] = ap->audio_rtp >> 24;
  sync[5] = ap->audio_rtp >> 16;
  sync[6] = ap->audio_rtp >> 8;
  sync[7] = ap->audio_rtp;
  put_be64 (sync + 8, to_ntp (ns, TRUE)); /* counted from 1900, like the timing replies */
  sync[16] = (ap->audio_rtp + AUDIO_FRAMES) >> 24;
  sync[17] = (ap->audio_rtp + AUDIO_FRAMES) >> 16;
  sync[18] = (ap->audio_rtp + AUDIO_FRAMES) >> 8;
  sync[19] = ap->audio_rtp + AUDIO_FRAMES;
  sendto (ap->audio, sync, sizeof sync, 0, (struct sockaddr *) &ap->audio_control, sizeof ap->audio_control);
}

static void
send_audio_packet (NdAirplay *ap)
{
  guint8 packet[12 + ALAC_FRAME_BYTES + 16 + 8] = { 0x80, ap->audio_started ? 0x60 : 0xe0 };
  guint8 *frame = packet + 12;
  int len = 0;
  /* the time its first sample was taken: it has just been filled */
  guint64 ns = now_ns () - (guint64) AUDIO_FRAMES * G_GUINT64_CONSTANT (1000000000) / AUDIO_RATE;

  if (!ap->audio_started || g_get_monotonic_time () >= ap->next_sync)
    {
      send_audio_sync (ap, ns);
      ap->next_sync = g_get_monotonic_time () + G_USEC_PER_SEC;
    }

  packet[2] = ap->audio_seq >> 8;
  packet[3] = ap->audio_seq;
  packet[4] = ap->audio_rtp >> 24;
  packet[5] = ap->audio_rtp >> 16;
  packet[6] = ap->audio_rtp >> 8;
  packet[7] = ap->audio_rtp;
  make_alac_frame (ap->pcm, frame);

  if (ap->v2)
    {
      /* sealed with part of the RTP header, the nonce's counter after the tag */
      guint8 nonce[12];

      nd_hap_nonce (ap->audio_nonce, nonce);
      nd_hap_seal (ap->shk, nonce, packet + 4, 8, frame, ALAC_FRAME_BYTES, frame + ALAC_FRAME_BYTES);
      put_le64 (frame + ALAC_FRAME_BYTES + 16, ap->audio_nonce++);
      sendto (ap->audio, packet, sizeof packet, 0, (struct sockaddr *) &ap->audio_data, sizeof ap->audio_data);
      goto sent;
    }

  /* whole blocks only; the last few bytes go as they are */
  EVP_EncryptInit_ex (ap->cbc, EVP_aes_128_cbc (), NULL, ap->aeskey, ap->eiv);
  EVP_CIPHER_CTX_set_padding (ap->cbc, 0);
  EVP_EncryptUpdate (ap->cbc, frame, &len, frame, ALAC_FRAME_BYTES / 16 * 16);

  /* UDP: a packet the network can't take now is dropped, as a late one would be */
  sendto (ap->audio, packet, 12 + ALAC_FRAME_BYTES, 0, (struct sockaddr *) &ap->audio_data, sizeof ap->audio_data);
sent:
  ap->audio_started = TRUE;
  ap->audio_seq++;
  ap->audio_rtp += AUDIO_FRAMES;
}

/**
 * nd_airplay_send_audio:
 * @pcm: 16-bit stereo samples at 44.1 kHz, left and right interleaved, in host order
 * @frames: how many samples per channel
 *
 * Queues sound, sending each 352 samples as soon as they're in. Does nothing if the receiver
 * has no sound stream. Not thread safe: send from one thread at a time, which can be another
 * thread than the video's.
 */
gboolean
nd_airplay_send_audio (NdAirplay *ap, const gint16 *pcm, gsize frames)
{
  if (g_atomic_int_get (&ap->stop))
    return FALSE;
  if (ap->audio < 0)
    return TRUE;
  while (frames > 0)
    {
      gsize n = MIN (frames, AUDIO_FRAMES - ap->pcm_frames);

      memcpy (ap->pcm + ap->pcm_frames * 2, pcm, n * 2 * sizeof (gint16));
      ap->pcm_frames += n;
      pcm += n * 2;
      frames -= n;
      if (ap->pcm_frames == AUDIO_FRAMES)
        {
          send_audio_packet (ap);
          ap->pcm_frames = 0;
        }
    }
  return TRUE;
}

gboolean
nd_airplay_has_audio (NdAirplay *ap)
{
  return ap->audio >= 0;
}

gboolean
nd_airplay_alive (NdAirplay *ap)
{
  return !g_atomic_int_get (&ap->stop);
}

gboolean
nd_airplay_is_airplay2 (NdAirplay *ap)
{
  return ap->v2;
}

void
nd_airplay_get_video_key (NdAirplay *ap, guint8 key[16], guint8 iv[16])
{
  memcpy (key, ap->video_key, 16);
  memcpy (iv, ap->video_iv, 16);
}

void
nd_airplay_close (NdAirplay *ap)
{
  if (!ap)
    return;
  if (ap->control >= 0 && !g_atomic_int_get (&ap->stop) && ap->video >= 0 && ap->url)
    {
      g_autofree gchar *headers = ap->session_uuid ? g_strdup_printf ("Session: %s\r\n", ap->session_uuid) : NULL;
      g_autoptr(GBytes) reply = request_full (ap, "TEARDOWN", ap->url, headers, NULL, NULL, NULL);
    }
  g_atomic_int_set (&ap->stop, 1);
  if (ap->timing_thread)
    g_thread_join (ap->timing_thread);
  if (ap->feedback_thread)
    g_thread_join (ap->feedback_thread);
  if (ap->events_thread)
    g_thread_join (ap->events_thread);
  if (ap->events >= 0)
    close (ap->events);
  if (ap->video >= 0)
    close (ap->video);
  if (ap->timing >= 0)
    close (ap->timing);
  if (ap->audio >= 0)
    close (ap->audio);
  if (ap->cbc)
    EVP_CIPHER_CTX_free (ap->cbc);
  if (ap->control >= 0)
    close (ap->control);
  if (ap->ctr)
    EVP_CIPHER_CTX_free (ap->ctr);
  if (ap->sps)
    g_byte_array_unref (ap->sps);
  if (ap->pps)
    g_byte_array_unref (ap->pps);
  g_mutex_clear (&ap->control_lock);
  g_mutex_clear (&ap->video_lock);
  if (ap->sent_sps)
    g_byte_array_unref (ap->sent_sps);
  if (ap->sent_pps)
    g_byte_array_unref (ap->sent_pps);
  if (ap->plain_in)
    g_byte_array_unref (ap->plain_in);
  if (ap->raw_in)
    g_byte_array_unref (ap->raw_in);
  if (ap->shared)
    g_bytes_unref (ap->shared);
  OPENSSL_cleanse (&ap->channel, sizeof ap->channel);
  OPENSSL_cleanse (ap->video_chacha, sizeof ap->video_chacha);
  OPENSSL_cleanse (ap->shk, sizeof ap->shk);
  g_free (ap->session_uuid);
  g_free (ap->host);
  g_free (ap->url);
  g_free (ap);
}
