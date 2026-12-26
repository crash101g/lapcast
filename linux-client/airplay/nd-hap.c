/* nd-hap.c: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * HomeKit-style pairing for AirPlay 2 receivers, on OpenSSL:
 *
 * - pair-setup: SRP-6a (3072-bit group from RFC 5054, SHA-512, user "Pair-Setup") proves we
 *   know the code on the TV's screen, then each side signs its Ed25519 identity key, which the
 *   other keeps. "Transient" pairing stops after SRP, with the fixed code 3939, for receivers
 *   set to let anyone on the network cast; its SRP key is the session secret.
 * - pair-verify: an X25519 exchange, each side signing it with the identity key from
 *   pair-setup. Its result is the session secret, so no code is needed again.
 *
 * Messages are TLV8: a type byte, a length byte and up to 255 bytes, longer values split
 * into consecutive pieces of the same type.
 */

#include <gio/gio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <string.h>
#include "nd-hap.h"

G_DEFINE_QUARK (nd-hap-error-quark, nd_hap_error)

enum {
  TLV_METHOD = 0x00,
  TLV_IDENTIFIER = 0x01,
  TLV_SALT = 0x02,
  TLV_PUBLIC_KEY = 0x03,
  TLV_PROOF = 0x04,
  TLV_ENCRYPTED = 0x05,
  TLV_STATE = 0x06,
  TLV_ERROR = 0x07,
  TLV_SIGNATURE = 0x0a,
  TLV_NAME = 0x11,
  TLV_FLAGS = 0x13,
};

#define FLAG_TRANSIENT 0x10
#define TRANSIENT_CODE "3939"
#define SRP_USER "Pair-Setup"
#define N_BYTES 384

/* RFC 5054's 3072-bit group; g = 5 */
static const char srp_n_hex[] =
  "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A0879"
  "8E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B"
  "0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA4836"
  "1C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804"
  "F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6"
  "955817183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64"
  "ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D226"
  "1AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E2"
  "08E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";

void
nd_hap_credentials_free (NdHapCredentials *c)
{
  if (!c)
    return;
  OPENSSL_cleanse (c->ltsk, sizeof c->ltsk);
  g_free (c->pairing_id);
  g_free (c->receiver_id);
  g_free (c);
}

/* ------------------------------------------------------------------- TLV8 */

static void
tlv_add (GByteArray *out, guint8 type, const void *value, gsize len)
{
  const guint8 *p = value;

  do
    {
      guint8 head[2] = { type, MIN (len, 255) };

      g_byte_array_append (out, head, 2);
      g_byte_array_append (out, p, head[1]);
      p += head[1];
      len -= head[1];
    }
  while (len > 0);
}

static GBytes *
tlv_end (GByteArray *out)
{
  return g_byte_array_free_to_bytes (out);
}

/* type -> GByteArray, pieces of one value joined */
static GHashTable *
tlv_parse (GBytes *bytes)
{
  GHashTable *t = g_hash_table_new_full (NULL, NULL, NULL, (GDestroyNotify) g_byte_array_unref);
  gsize len, i = 0;
  const guint8 *d = g_bytes_get_data (bytes, &len);
  gint last = -1;

  while (i + 2 <= len)
    {
      guint8 type = d[i], n = d[i + 1];
      GByteArray *value;

      if (i + 2 + n > len)
        break;
      value = g_hash_table_lookup (t, GUINT_TO_POINTER (type));
      if (!value || last != type)
        {
          value = g_byte_array_new ();
          g_hash_table_insert (t, GUINT_TO_POINTER (type), value);
        }
      g_byte_array_append (value, d + i + 2, n);
      last = type;
      i += 2 + n;
    }
  return t;
}

static GByteArray *
tlv_get (GHashTable *t, guint8 type, gsize min_len, GError **error)
{
  GByteArray *v = g_hash_table_lookup (t, GUINT_TO_POINTER (type));

  if (!v || v->len < min_len)
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN, "the receiver's pairing reply is missing part %u", type);
      return NULL;
    }
  return v;
}

/* The receiver's error code, if it sent one. */
static gboolean
tlv_check (GHashTable *t, GError **error)
{
  GByteArray *e = g_hash_table_lookup (t, GUINT_TO_POINTER (TLV_ERROR));

  if (!e || e->len == 0)
    return TRUE;
  switch (e->data[0])
    {
    case 2:
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_WRONG_CODE, "the receiver didn't accept the code");
      break;
    case 3:
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED, "the receiver wants a pause before the next try");
      break;
    case 5:
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED, "too many wrong codes: the receiver needs a restart before trying again");
      break;
    case 7:
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED, "the receiver is busy pairing with something else");
      break;
    default:
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED, "the receiver refused to pair (error %u)", e->data[0]);
    }
  return FALSE;
}

static GHashTable *
exchange (NdHapPost post, gpointer conn, const char *path, guint hkp, GByteArray *msg, GError **error)
{
  g_autoptr(GBytes) body = tlv_end (msg);
  g_autoptr(GBytes) reply = post (conn, path, hkp, body, error);
  GHashTable *t;

  if (!reply)
    return NULL;
  t = tlv_parse (reply);
  if (!tlv_check (t, error))
    {
      g_hash_table_unref (t);
      return NULL;
    }
  return t;
}

/* ----------------------------------------------------------------- crypto */

void
nd_hap_hkdf (const guint8 *secret, gsize secret_len, const char *salt, const char *info, guint8 out[32])
{
  EVP_KDF *kdf = EVP_KDF_fetch (NULL, "HKDF", NULL);
  EVP_KDF_CTX *ctx = EVP_KDF_CTX_new (kdf);
  OSSL_PARAM params[] = {
    OSSL_PARAM_construct_utf8_string (OSSL_KDF_PARAM_DIGEST, (char *) "SHA512", 0),
    OSSL_PARAM_construct_octet_string (OSSL_KDF_PARAM_KEY, (void *) secret, secret_len),
    OSSL_PARAM_construct_octet_string (OSSL_KDF_PARAM_SALT, (void *) salt, strlen (salt)),
    OSSL_PARAM_construct_octet_string (OSSL_KDF_PARAM_INFO, (void *) info, strlen (info)),
    OSSL_PARAM_construct_end (),
  };

  if (!ctx || EVP_KDF_derive (ctx, out, 32, params) <= 0)
    g_error ("NdHap: HKDF failed");
  EVP_KDF_CTX_free (ctx);
  EVP_KDF_free (kdf);
}

void
nd_hap_nonce (guint64 counter, guint8 nonce[12])
{
  memset (nonce, 0, 12);
  for (int i = 0; i < 8; i++)
    nonce[4 + i] = counter >> (8 * i);
}

static void
label_nonce (const char *label, guint8 nonce[12])
{
  memset (nonce, 0, 12);
  memcpy (nonce + 4, label, MIN (strlen (label), 8));
}

static gboolean
aead (gboolean seal, const guint8 key[32], const guint8 nonce[12], const guint8 *aad, gsize aad_len,
      guint8 *data, gsize len, guint8 *tag)
{
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new ();
  int n = 0;
  gboolean ok;

  ok = EVP_CipherInit_ex (ctx, EVP_chacha20_poly1305 (), NULL, key, nonce, seal) > 0;
  if (ok && !seal)
    ok = EVP_CIPHER_CTX_ctrl (ctx, EVP_CTRL_AEAD_SET_TAG, 16, tag) > 0;
  if (ok && aad_len)
    ok = EVP_CipherUpdate (ctx, NULL, &n, aad, aad_len) > 0;
  if (ok && len)
    ok = EVP_CipherUpdate (ctx, data, &n, data, len) > 0;
  if (ok)
    ok = EVP_CipherFinal_ex (ctx, data + len, &n) > 0;
  if (ok && seal)
    ok = EVP_CIPHER_CTX_ctrl (ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) > 0;
  EVP_CIPHER_CTX_free (ctx);
  return ok;
}

gboolean
nd_hap_seal (const guint8 key[32], const guint8 nonce[12], const guint8 *aad, gsize aad_len,
             guint8 *data, gsize len, guint8 tag[16])
{
  return aead (TRUE, key, nonce, aad, aad_len, data, len, tag);
}

gboolean
nd_hap_open (const guint8 key[32], const guint8 nonce[12], const guint8 *aad, gsize aad_len,
             guint8 *data, gsize len, const guint8 tag[16])
{
  return aead (FALSE, key, nonce, aad, aad_len, data, len, (guint8 *) tag);
}

/* Seals a whole message with a label nonce, as pairing does: ciphertext then tag. */
static GByteArray *
seal_message (const guint8 key[32], const char *label, GByteArray *plain)
{
  guint8 nonce[12], tag[16];

  label_nonce (label, nonce);
  if (!nd_hap_seal (key, nonce, NULL, 0, plain->data, plain->len, tag))
    g_error ("NdHap: sealing failed");
  g_byte_array_append (plain, tag, 16);
  return plain;
}

static GBytes *
open_message (const guint8 key[32], const char *label, GByteArray *sealed, GError **error)
{
  guint8 nonce[12];
  g_autoptr(GByteArray) copy = NULL;

  if (sealed->len < 16)
    goto broken;
  copy = g_byte_array_sized_new (sealed->len);
  g_byte_array_append (copy, sealed->data, sealed->len - 16);
  label_nonce (label, nonce);
  if (!nd_hap_open (key, nonce, NULL, 0, copy->data, copy->len, sealed->data + sealed->len - 16))
    goto broken;
  return g_byte_array_free_to_bytes (g_steal_pointer (&copy));

broken:
  g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN, "the receiver's pairing reply didn't decrypt");
  return NULL;
}

static EVP_PKEY *
ed25519_private (const guint8 sk[32])
{
  return EVP_PKEY_new_raw_private_key (EVP_PKEY_ED25519, NULL, sk, 32);
}

static void
ed25519_sign (const guint8 sk[32], const guint8 *msg, gsize len, guint8 sig[64])
{
  EVP_PKEY *key = ed25519_private (sk);
  EVP_MD_CTX *ctx = EVP_MD_CTX_new ();
  size_t sig_len = 64;

  if (!key || EVP_DigestSignInit (ctx, NULL, NULL, NULL, key) <= 0 ||
      EVP_DigestSign (ctx, sig, &sig_len, msg, len) <= 0)
    g_error ("NdHap: signing failed");
  EVP_MD_CTX_free (ctx);
  EVP_PKEY_free (key);
}

static gboolean
ed25519_verify (const guint8 pk[32], const guint8 *msg, gsize len, const guint8 *sig, gsize sig_len)
{
  EVP_PKEY *key = EVP_PKEY_new_raw_public_key (EVP_PKEY_ED25519, NULL, pk, 32);
  EVP_MD_CTX *ctx = EVP_MD_CTX_new ();
  gboolean ok = key && sig_len == 64 && EVP_DigestVerifyInit (ctx, NULL, NULL, NULL, key) > 0 &&
                EVP_DigestVerify (ctx, sig, sig_len, msg, len) == 1;

  EVP_MD_CTX_free (ctx);
  EVP_PKEY_free (key);
  return ok;
}

/* ------------------------------------------------------------------- SRP */

static void
sha512 (guint8 out[64], ...)
{
  EVP_MD_CTX *ctx = EVP_MD_CTX_new ();
  unsigned int n;
  va_list ap;
  const guint8 *p;

  EVP_DigestInit_ex (ctx, EVP_sha512 (), NULL);
  va_start (ap, out);
  while ((p = va_arg (ap, const guint8 *)))
    {
      gsize len = va_arg (ap, gsize);
      EVP_DigestUpdate (ctx, p, len);
    }
  va_end (ap);
  EVP_DigestFinal_ex (ctx, out, &n);
  EVP_MD_CTX_free (ctx);
}

/* minimal big-endian bytes */
static GByteArray *
bn_bytes (const BIGNUM *x)
{
  GByteArray *b = g_byte_array_sized_new (N_BYTES);

  g_byte_array_set_size (b, MAX (BN_num_bytes (x), 1));
  if (BN_is_zero (x))
    b->data[0] = 0;
  else
    BN_bn2bin (x, b->data);
  return b;
}

static GByteArray *
bn_padded (const BIGNUM *x)
{
  GByteArray *b = g_byte_array_sized_new (N_BYTES);

  g_byte_array_set_size (b, N_BYTES);
  BN_bn2binpad (x, b->data, N_BYTES);
  return b;
}

static BIGNUM *
bn_hash (const guint8 h[64])
{
  return BN_bin2bn (h, 64, NULL);
}

/* SRP-6a, as HomeKit uses it. Returns K (64 bytes) and fills a_out (A) and m1_out (our proof),
 * or NULL if the receiver's B is unusable. */
static gboolean
srp_client (const char *code, GByteArray *salt, GByteArray *b_bytes,
            GByteArray **a_out, guint8 m1[64], guint8 k_out[64])
{
  BN_CTX *bn = BN_CTX_new ();
  BIGNUM *n = NULL, *g = BN_new (), *a = BN_new (), *A = BN_new (), *B, *k, *x, *u;
  BIGNUM *gx = BN_new (), *kgx = BN_new (), *base = BN_new (), *exp = BN_new (), *S = BN_new ();
  g_autoptr(GByteArray) n_pad = NULL, g_pad = NULL, A_pad = NULL, B_pad = NULL, n_min = NULL, A_min = NULL, B_min = NULL, S_min = NULL;
  guint8 h[64], inner[64], hn[64], hg[64], huser[64], g_byte = 5;
  guint8 a_bytes[32];
  gboolean ok = FALSE;

  BN_hex2bn (&n, srp_n_hex);
  BN_set_word (g, 5);
  RAND_bytes (a_bytes, sizeof a_bytes);
  BN_bin2bn (a_bytes, sizeof a_bytes, a);
  OPENSSL_cleanse (a_bytes, sizeof a_bytes);
  BN_mod_exp (A, g, a, n, bn);

  B = BN_bin2bn (b_bytes->data, b_bytes->len, NULL);
  BN_mod (B, B, n, bn);
  if (BN_is_zero (B))
    goto out;

  n_pad = bn_padded (n);
  g_pad = bn_padded (g);
  sha512 (h, n_pad->data, (gsize) N_BYTES, g_pad->data, (gsize) N_BYTES, NULL);
  k = bn_hash (h);

  sha512 (inner, SRP_USER, strlen (SRP_USER), ":", (gsize) 1, code, strlen (code), NULL);
  sha512 (h, salt->data, (gsize) salt->len, inner, (gsize) 64, NULL);
  x = bn_hash (h);

  A_pad = bn_padded (A);
  B_pad = bn_padded (B);
  sha512 (h, A_pad->data, (gsize) N_BYTES, B_pad->data, (gsize) N_BYTES, NULL);
  u = bn_hash (h);

  /* S = (B - k g^x) ^ (a + u x) mod N */
  BN_mod_exp (gx, g, x, n, bn);
  BN_mod_mul (kgx, k, gx, n, bn);
  BN_mod_sub (base, B, kgx, n, bn);
  BN_mul (exp, u, x, bn);
  BN_add (exp, exp, a);
  BN_mod_exp (S, base, exp, n, bn);
  S_min = bn_bytes (S);
  sha512 (k_out, S_min->data, (gsize) S_min->len, NULL);

  /* M1 = H(H(N) xor H(g) | H(user) | salt | A | B | K) */
  n_min = bn_bytes (n);
  A_min = bn_bytes (A);
  B_min = bn_bytes (B);
  sha512 (hn, n_min->data, (gsize) n_min->len, NULL);
  sha512 (hg, &g_byte, (gsize) 1, NULL);
  for (int i = 0; i < 64; i++)
    hn[i] ^= hg[i];
  sha512 (huser, SRP_USER, strlen (SRP_USER), NULL);
  sha512 (m1, hn, (gsize) 64, huser, (gsize) 64, salt->data, (gsize) salt->len,
          A_min->data, (gsize) A_min->len, B_min->data, (gsize) B_min->len, k_out, (gsize) 64, NULL);
  *a_out = g_steal_pointer (&A_min);
  ok = TRUE;

  BN_free (k);
  BN_free (x);
  BN_free (u);
out:
  BN_clear_free (a);
  BN_clear_free (S);
  BN_clear_free (exp);
  BN_free (n);
  BN_free (g);
  BN_free (A);
  BN_free (B);
  BN_free (gx);
  BN_free (kgx);
  BN_free (base);
  BN_CTX_free (bn);
  return ok;
}

/* M1 to M4: proves both sides know the code. Returns K. */
static GBytes *
srp_exchange (NdHapPost post, gpointer conn, guint hkp, gboolean transient,
              NdHapAskCode ask, gpointer ask_data, GError **error)
{
  g_autoptr(GHashTable) m2 = NULL;
  g_autoptr(GHashTable) m4 = NULL;
  g_autoptr(GByteArray) A = NULL;
  g_autofree gchar *code = NULL;
  g_autoptr(GBytes) start = NULL;
  GByteArray *salt, *B, *proof, *msg;
  guint8 m1[64], k[64], expected[64];
  guint8 one = 1, three = 3, method = 0, flags = FLAG_TRANSIENT;

  /* puts the code on the TV's screen; its answer doesn't matter */
  start = post (conn, "/pair-pin-start", hkp, NULL, NULL);

  msg = g_byte_array_new ();
  tlv_add (msg, TLV_METHOD, &method, 1);
  tlv_add (msg, TLV_STATE, &one, 1);
  if (transient)
    tlv_add (msg, TLV_FLAGS, &flags, 1);
  m2 = exchange (post, conn, "/pair-setup", hkp, msg, error);
  if (!m2 || !(salt = tlv_get (m2, TLV_SALT, 1, error)) || !(B = tlv_get (m2, TLV_PUBLIC_KEY, 1, error)))
    return NULL;

  /* the person reads the code now, on this same connection: the receiver keeps it per connection */
  code = transient ? g_strdup (TRANSIENT_CODE) : ask (ask_data);
  if (!code || !*code)
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_NO_CODE, "no code was given");
      return NULL;
    }
  g_strstrip (code);
  if (!srp_client (code, salt, B, &A, m1, k))
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN, "the receiver's pairing key is unusable");
      return NULL;
    }

  msg = g_byte_array_new ();
  tlv_add (msg, TLV_STATE, &three, 1);
  tlv_add (msg, TLV_PUBLIC_KEY, A->data, A->len);
  tlv_add (msg, TLV_PROOF, m1, 64);
  m4 = exchange (post, conn, "/pair-setup", hkp, msg, error);
  if (!m4 || !(proof = tlv_get (m4, TLV_PROOF, 64, error)))
    return NULL;
  sha512 (expected, A->data, (gsize) A->len, m1, (gsize) 64, k, (gsize) 64, NULL);
  if (CRYPTO_memcmp (expected, proof->data, 64) != 0)
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_WRONG_CODE, "the receiver didn't accept the code");
      return NULL;
    }
  return g_bytes_new (k, 64);
}

GBytes *
nd_hap_pair_transient (NdHapPost post, gpointer conn, GError **error)
{
  return srp_exchange (post, conn, ND_HAP_HKP_TRANSIENT, TRUE, NULL, NULL, error);
}

/* OPACK for {"name": our_name}, as Apple's senders put in the name field */
static void
add_name (GByteArray *msg, const char *name)
{
  g_autoptr(GByteArray) v = g_byte_array_new ();
  gsize len = MIN (strlen (name), 0x20);
  guint8 head[] = { 0xe1, 0x44, 'n', 'a', 'm', 'e', 0x40 + len };

  g_byte_array_append (v, head, sizeof head);
  g_byte_array_append (v, (const guint8 *) name, len);
  tlv_add (msg, TLV_NAME, v->data, v->len);
}

NdHapCredentials *
nd_hap_pair_setup (NdHapPost post, gpointer conn, const char *our_name,
                   NdHapAskCode ask, gpointer ask_data, GError **error)
{
  g_autoptr(NdHapCredentials) c = g_new0 (NdHapCredentials, 1);
  g_autoptr(GBytes) k = srp_exchange (post, conn, ND_HAP_HKP_PIN, FALSE, ask, ask_data, error);
  g_autoptr(GHashTable) m6 = NULL;
  g_autoptr(GHashTable) theirs = NULL;
  g_autoptr(GBytes) plain = NULL;
  g_autofree gchar *uuid = NULL;
  GByteArray *sub, *msg, *encrypted, *id, *ltpk, *sig;
  guint8 x[32], key[32], signature[64], five = 5;
  EVP_PKEY *pkey;
  size_t pk_len = 32;
  GByteArray *signed_msg;

  if (!k)
    return NULL;

  /* our identity */
  RAND_bytes (c->ltsk, 32);
  pkey = ed25519_private (c->ltsk);
  EVP_PKEY_get_raw_public_key (pkey, c->ltpk, &pk_len);
  EVP_PKEY_free (pkey);
  uuid = g_uuid_string_random ();
  c->pairing_id = g_ascii_strup (uuid, -1);

  nd_hap_hkdf (g_bytes_get_data (k, NULL), 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", x);
  signed_msg = g_byte_array_new ();
  g_byte_array_append (signed_msg, x, 32);
  g_byte_array_append (signed_msg, (const guint8 *) c->pairing_id, strlen (c->pairing_id));
  g_byte_array_append (signed_msg, c->ltpk, 32);
  ed25519_sign (c->ltsk, signed_msg->data, signed_msg->len, signature);
  g_byte_array_unref (signed_msg);

  sub = g_byte_array_new ();
  tlv_add (sub, TLV_IDENTIFIER, c->pairing_id, strlen (c->pairing_id));
  tlv_add (sub, TLV_PUBLIC_KEY, c->ltpk, 32);
  tlv_add (sub, TLV_SIGNATURE, signature, 64);
  add_name (sub, our_name);
  nd_hap_hkdf (g_bytes_get_data (k, NULL), 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", key);
  seal_message (key, "PS-Msg05", sub);

  msg = g_byte_array_new ();
  tlv_add (msg, TLV_STATE, &five, 1);
  tlv_add (msg, TLV_ENCRYPTED, sub->data, sub->len);
  g_byte_array_unref (sub);
  m6 = exchange (post, conn, "/pair-setup", ND_HAP_HKP_PIN, msg, error);
  if (!m6 || !(encrypted = tlv_get (m6, TLV_ENCRYPTED, 17, error)) ||
      !(plain = open_message (key, "PS-Msg06", encrypted, error)))
    return NULL;

  /* the receiver's identity, signed */
  theirs = tlv_parse (plain);
  if (!(id = tlv_get (theirs, TLV_IDENTIFIER, 1, error)) || !(ltpk = tlv_get (theirs, TLV_PUBLIC_KEY, 32, error)) ||
      !(sig = tlv_get (theirs, TLV_SIGNATURE, 64, error)))
    return NULL;
  nd_hap_hkdf (g_bytes_get_data (k, NULL), 64, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info", x);
  signed_msg = g_byte_array_new ();
  g_byte_array_append (signed_msg, x, 32);
  g_byte_array_append (signed_msg, id->data, id->len);
  g_byte_array_append (signed_msg, ltpk->data, 32);
  if (!ed25519_verify (ltpk->data, signed_msg->data, signed_msg->len, sig->data, sig->len))
    {
      g_byte_array_unref (signed_msg);
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN, "the receiver's identity signature is wrong");
      return NULL;
    }
  g_byte_array_unref (signed_msg);
  c->receiver_id = g_strndup ((const char *) id->data, id->len);
  memcpy (c->receiver_ltpk, ltpk->data, 32);
  return g_steal_pointer (&c);
}

GBytes *
nd_hap_pair_verify (NdHapPost post, gpointer conn, const NdHapCredentials *c, GError **error)
{
  EVP_PKEY *eph = NULL, *peer = NULL;
  EVP_PKEY_CTX *dctx = NULL;
  g_autoptr(GHashTable) m2 = NULL;
  g_autoptr(GHashTable) m4 = NULL;
  g_autoptr(GHashTable) inner = NULL;
  g_autoptr(GBytes) plain = NULL;
  GByteArray *msg, *their_eph, *encrypted, *id, *sig, *signed_msg, *sub;
  guint8 eph_sk[32], eph_pk[32], shared[32], key[32], signature[64], one = 1, three = 3;
  size_t len = 32;
  GBytes *result = NULL;

  RAND_bytes (eph_sk, 32);
  eph = EVP_PKEY_new_raw_private_key (EVP_PKEY_X25519, NULL, eph_sk, 32);
  OPENSSL_cleanse (eph_sk, 32);
  EVP_PKEY_get_raw_public_key (eph, eph_pk, &len);

  msg = g_byte_array_new ();
  tlv_add (msg, TLV_STATE, &one, 1);
  tlv_add (msg, TLV_PUBLIC_KEY, eph_pk, 32);
  m2 = exchange (post, conn, "/pair-verify", ND_HAP_HKP_PIN, msg, error);
  if (!m2 || !(their_eph = tlv_get (m2, TLV_PUBLIC_KEY, 32, error)) || !(encrypted = tlv_get (m2, TLV_ENCRYPTED, 17, error)))
    goto out;

  peer = EVP_PKEY_new_raw_public_key (EVP_PKEY_X25519, NULL, their_eph->data, 32);
  dctx = EVP_PKEY_CTX_new (eph, NULL);
  len = 32;
  if (!peer || EVP_PKEY_derive_init (dctx) <= 0 || EVP_PKEY_derive_set_peer (dctx, peer) <= 0 ||
      EVP_PKEY_derive (dctx, shared, &len) <= 0)
    {
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_BROKEN, "the receiver's verify key is unusable");
      goto out;
    }

  nd_hap_hkdf (shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", key);
  if (!(plain = open_message (key, "PV-Msg02", encrypted, error)))
    goto out;
  inner = tlv_parse (plain);
  if (!(id = tlv_get (inner, TLV_IDENTIFIER, 1, error)) || !(sig = tlv_get (inner, TLV_SIGNATURE, 64, error)))
    goto out;

  /* the receiver signs its key, its id and ours: it must be the one we paired with */
  signed_msg = g_byte_array_new ();
  g_byte_array_append (signed_msg, their_eph->data, 32);
  g_byte_array_append (signed_msg, id->data, id->len);
  g_byte_array_append (signed_msg, eph_pk, 32);
  if (!ed25519_verify (c->receiver_ltpk, signed_msg->data, signed_msg->len, sig->data, sig->len))
    {
      g_byte_array_unref (signed_msg);
      g_set_error (error, ND_HAP_ERROR, ND_HAP_ERROR_REFUSED, "the receiver isn't the one LapCast paired with: pair it again");
      goto out;
    }
  g_byte_array_unref (signed_msg);

  signed_msg = g_byte_array_new ();
  g_byte_array_append (signed_msg, eph_pk, 32);
  g_byte_array_append (signed_msg, (const guint8 *) c->pairing_id, strlen (c->pairing_id));
  g_byte_array_append (signed_msg, their_eph->data, 32);
  ed25519_sign (c->ltsk, signed_msg->data, signed_msg->len, signature);
  g_byte_array_unref (signed_msg);

  sub = g_byte_array_new ();
  tlv_add (sub, TLV_IDENTIFIER, c->pairing_id, strlen (c->pairing_id));
  tlv_add (sub, TLV_SIGNATURE, signature, 64);
  seal_message (key, "PV-Msg03", sub);
  msg = g_byte_array_new ();
  tlv_add (msg, TLV_STATE, &three, 1);
  tlv_add (msg, TLV_ENCRYPTED, sub->data, sub->len);
  g_byte_array_unref (sub);
  m4 = exchange (post, conn, "/pair-verify", ND_HAP_HKP_PIN, msg, error);
  if (m4)
    result = g_bytes_new (shared, 32);

out:
  OPENSSL_cleanse (shared, sizeof shared);
  EVP_PKEY_CTX_free (dctx);
  EVP_PKEY_free (peer);
  EVP_PKEY_free (eph);
  return result;
}

/* ---------------------------------------------------------------- channel */

void
nd_hap_channel_init (NdHapChannel *ch, const guint8 *shared, gsize shared_len,
                     const char *salt, const char *write_info, const char *read_info)
{
  memset (ch, 0, sizeof *ch);
  nd_hap_hkdf (shared, shared_len, salt, write_info, ch->write_key);
  nd_hap_hkdf (shared, shared_len, salt, read_info, ch->read_key);
}

GByteArray *
nd_hap_channel_seal (NdHapChannel *ch, const guint8 *data, gsize len)
{
  GByteArray *out = g_byte_array_new ();

  while (len > 0)
    {
      gsize n = MIN (len, 1024);
      guint8 head[2] = { n & 0xff, n >> 8 }, nonce[12], tag[16];
      guint at;

      g_byte_array_append (out, head, 2);
      at = out->len;
      g_byte_array_append (out, data, n);
      nd_hap_nonce (ch->write_count++, nonce);
      nd_hap_seal (ch->write_key, nonce, head, 2, out->data + at, n, tag);
      g_byte_array_append (out, tag, 16);
      data += n;
      len -= n;
    }
  return out;
}

gboolean
nd_hap_channel_open (NdHapChannel *ch, GByteArray *in, GByteArray *out)
{
  while (in->len >= 2)
    {
      gsize n = in->data[0] | (in->data[1] << 8);
      guint8 nonce[12];
      guint at;

      if (in->len < 2 + n + 16)
        break;
      at = out->len;
      g_byte_array_append (out, in->data + 2, n);
      nd_hap_nonce (ch->read_count++, nonce);
      if (!nd_hap_open (ch->read_key, nonce, in->data, 2, out->data + at, n, in->data + 2 + n))
        return FALSE;
      g_byte_array_remove_range (in, 0, 2 + n + 16);
    }
  return TRUE;
}
