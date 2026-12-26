/* nd-hap.h: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * HomeKit-style pairing, which AirPlay 2 receivers such as Samsung TVs ask for: pair-setup
 * with the code on the TV's screen (or the fixed code of "transient" pairing), pair-verify
 * with the keys that leaves, and the encrypted framing the control connection then uses.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define ND_HAP_HKP_PIN       3
#define ND_HAP_HKP_TRANSIENT 4

/* What pairing with a receiver leaves, for later pair-verify. */
typedef struct
{
  guint8  ltsk[32];       /* our Ed25519 private key: a secret */
  guint8  ltpk[32];       /* our Ed25519 public key */
  gchar  *pairing_id;     /* our name for ourselves */
  gchar  *receiver_id;
  guint8  receiver_ltpk[32];
} NdHapCredentials;

void nd_hap_credentials_free (NdHapCredentials *c);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdHapCredentials, nd_hap_credentials_free)

/* Sends a pairing POST with the X-Apple-HKP header and returns the reply's body. */
typedef GBytes *(*NdHapPost) (gpointer     conn,
                              const char  *path,
                              guint        hkp,
                              GBytes      *body,
                              GError     **error);

/* Asks the person for the code on the receiver's screen. Returns NULL if they don't give one. */
typedef gchar *(*NdHapAskCode) (gpointer data);

/* Errors that mean the receiver wants a code from its screen. */
#define ND_HAP_ERROR (nd_hap_error_quark ())
GQuark nd_hap_error_quark (void);
typedef enum {
  ND_HAP_ERROR_WRONG_CODE,   /* the receiver refused the code */
  ND_HAP_ERROR_NO_CODE,      /* nobody gave one */
  ND_HAP_ERROR_REFUSED,      /* refused for another reason, such as too many tries */
  ND_HAP_ERROR_BROKEN,       /* a reply we can't use */
} NdHapError;

GBytes           *nd_hap_pair_transient (NdHapPost      post,
                                         gpointer       conn,
                                         GError       **error);
NdHapCredentials *nd_hap_pair_setup     (NdHapPost      post,
                                         gpointer       conn,
                                         const char    *our_name,
                                         NdHapAskCode   ask,
                                         gpointer       ask_data,
                                         GError       **error);
GBytes           *nd_hap_pair_verify    (NdHapPost      post,
                                         gpointer       conn,
                                         const NdHapCredentials *c,
                                         GError       **error);

/* Crypto helpers the session uses too. */
void     nd_hap_hkdf      (const guint8 *secret,
                           gsize         secret_len,
                           const char   *salt,
                           const char   *info,
                           guint8        out[32]);
void     nd_hap_nonce     (guint64       counter,
                           guint8        nonce[12]);
gboolean nd_hap_seal      (const guint8  key[32],
                           const guint8  nonce[12],
                           const guint8 *aad,
                           gsize         aad_len,
                           guint8       *data,       /* encrypted in place */
                           gsize         len,
                           guint8        tag[16]);
gboolean nd_hap_open      (const guint8  key[32],
                           const guint8  nonce[12],
                           const guint8 *aad,
                           gsize         aad_len,
                           guint8       *data,       /* decrypted in place */
                           gsize         len,
                           const guint8  tag[16]);

/* The control connection's framing: blocks of at most 1024 bytes, each sealed with its
 * 2-byte little-endian length as associated data, and a counter for the nonce. */
typedef struct
{
  guint8  write_key[32];
  guint8  read_key[32];
  guint64 write_count;
  guint64 read_count;
} NdHapChannel;

void       nd_hap_channel_init (NdHapChannel *ch,
                                const guint8 *shared,
                                gsize         shared_len,
                                const char   *salt,
                                const char   *write_info,
                                const char   *read_info);
GByteArray *nd_hap_channel_seal (NdHapChannel *ch,
                                 const guint8 *data,
                                 gsize         len);
/* Takes whole frames from the front of in, adding their contents to out. FALSE if one is forged. */
gboolean   nd_hap_channel_open  (NdHapChannel *ch,
                                 GByteArray   *in,
                                 GByteArray   *out);

G_END_DECLS
