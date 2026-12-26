/* nd-bplist.c: added by LapCast. GPL-3.0-or-later, like the rest of GNOME Network Displays.
 *
 * A small "bplist00" writer and reader. Every object is written once, in order, with 2-byte
 * object references and 4-byte offsets, which is plenty for control messages.
 */

#include <string.h>
#include <gio/gio.h>
#include "nd-bplist.h"

#define REF_SIZE 2
#define OFFSET_SIZE 4

typedef struct
{
  GByteArray *objects;  /* the object data, after the 8-byte header */
  GArray     *offsets;  /* guint32 offset of each object from the start of the file */
} Writer;

static void
put_be (GByteArray *out, guint64 value, guint size)
{
  for (gint i = size - 1; i >= 0; i--)
    {
      guint8 b = (value >> (8 * i)) & 0xff;
      g_byte_array_append (out, &b, 1);
    }
}

/* A marker byte with a 4-bit length, or 0xF and a following integer for longer lengths. */
static void
put_marker (GByteArray *out, guint8 type, gsize len)
{
  guint8 m = (type << 4) | (len < 15 ? len : 0xf);

  g_byte_array_append (out, &m, 1);
  if (len >= 15)
    {
      guint8 int_marker = len <= 0xff ? 0x10 : len <= 0xffff ? 0x11 : 0x12;
      guint size = 1 << (int_marker & 0xf);

      g_byte_array_append (out, &int_marker, 1);
      put_be (out, len, size);
    }
}

static guint
count_objects (GVariant *v)
{
  guint n = 1;

  if (g_variant_is_of_type (v, G_VARIANT_TYPE_VARIANT))
    {
      g_autoptr(GVariant) inner = g_variant_get_variant (v);
      return count_objects (inner);
    }
  if (g_variant_is_of_type (v, G_VARIANT_TYPE ("a{sv}")))
    {
      GVariantIter iter;
      const char *key;
      GVariant *value;

      g_variant_iter_init (&iter, v);
      while (g_variant_iter_next (&iter, "{&sv}", &key, &value))
        {
          n += 1 + count_objects (value);
          g_variant_unref (value);
        }
    }
  else if (g_variant_is_of_type (v, G_VARIANT_TYPE ("av")))
    {
      for (gsize i = 0; i < g_variant_n_children (v); i++)
        {
          g_autoptr(GVariant) child = g_variant_get_child_value (v, i);
          n += count_objects (child);
        }
    }
  return n;
}

static guint write_object (Writer *w, GVariant *v);

static guint
write_string (Writer *w, const char *s)
{
  guint index = w->offsets->len;
  guint32 offset = 8 + w->objects->len;
  gsize len = strlen (s);

  g_array_append_val (w->offsets, offset);
  put_marker (w->objects, 0x5, len); /* ASCII; AirPlay keys and values are */
  g_byte_array_append (w->objects, (const guint8 *) s, len);
  return index;
}

/* Containers need their children's indexes before their own bytes, but objects must be laid
 * out with known indexes. So a container reserves its index, writes its children after it,
 * and then fills its reference list in place. */
static guint
write_object (Writer *w, GVariant *v)
{
  guint index;
  guint32 offset;

  if (g_variant_is_of_type (v, G_VARIANT_TYPE_VARIANT))
    {
      g_autoptr(GVariant) inner = g_variant_get_variant (v);
      return write_object (w, inner);
    }

  index = w->offsets->len;
  offset = 8 + w->objects->len;
  g_array_append_val (w->offsets, offset);

  if (g_variant_is_of_type (v, G_VARIANT_TYPE ("a{sv}")) || g_variant_is_of_type (v, G_VARIANT_TYPE ("av")))
    {
      gboolean dict = g_variant_is_of_type (v, G_VARIANT_TYPE ("a{sv}"));
      gsize n = g_variant_n_children (v);
      gsize refs_at;
      g_autofree guint *keys = g_new0 (guint, n);
      g_autofree guint *values = g_new0 (guint, n);

      put_marker (w->objects, dict ? 0xd : 0xa, n);
      refs_at = w->objects->len;
      g_byte_array_set_size (w->objects, refs_at + (dict ? 2 : 1) * n * REF_SIZE);

      for (gsize i = 0; i < n; i++)
        {
          g_autoptr(GVariant) child = g_variant_get_child_value (v, i);

          if (dict)
            {
              const char *key;
              g_autoptr(GVariant) value = NULL;

              g_variant_get (child, "{&sv}", &key, &value);
              keys[i] = write_string (w, key);
              values[i] = write_object (w, value);
            }
          else
            {
              values[i] = write_object (w, child);
            }
        }
      for (gsize i = 0; i < n; i++)
        {
          guint8 *p = w->objects->data + refs_at;

          if (dict)
            {
              p[2 * i] = keys[i] >> 8;
              p[2 * i + 1] = keys[i] & 0xff;
              p += n * REF_SIZE;
            }
          p[2 * i] = values[i] >> 8;
          p[2 * i + 1] = values[i] & 0xff;
        }
    }
  else if (g_variant_is_of_type (v, G_VARIANT_TYPE_STRING))
    {
      const char *s = g_variant_get_string (v, NULL);

      put_marker (w->objects, 0x5, strlen (s));
      g_byte_array_append (w->objects, (const guint8 *) s, strlen (s));
    }
  else if (g_variant_is_of_type (v, G_VARIANT_TYPE_BYTESTRING))
    {
      gsize len;
      const guint8 *data = g_variant_get_fixed_array (v, &len, 1);

      put_marker (w->objects, 0x4, len);
      g_byte_array_append (w->objects, data, len);
    }
  else if (g_variant_is_of_type (v, G_VARIANT_TYPE_BOOLEAN))
    {
      guint8 b = g_variant_get_boolean (v) ? 0x09 : 0x08;

      g_byte_array_append (w->objects, &b, 1);
    }
  else if (g_variant_is_of_type (v, G_VARIANT_TYPE_DOUBLE))
    {
      gdouble d = g_variant_get_double (v);
      guint64 bits;
      guint8 m = 0x23;

      memcpy (&bits, &d, sizeof bits);
      g_byte_array_append (w->objects, &m, 1);
      put_be (w->objects, bits, 8);
    }
  else
    {
      /* Integers: unsigned ones are written as signed 8-byte values when they don't fit in 4
       * unsigned bytes, as Apple's writer does. */
      gint64 value = 0;
      guint8 m;

      if (g_variant_is_of_type (v, G_VARIANT_TYPE_UINT64))
        value = (gint64) g_variant_get_uint64 (v);
      else if (g_variant_is_of_type (v, G_VARIANT_TYPE_INT64))
        value = g_variant_get_int64 (v);
      else if (g_variant_is_of_type (v, G_VARIANT_TYPE_UINT32))
        value = g_variant_get_uint32 (v);
      else if (g_variant_is_of_type (v, G_VARIANT_TYPE_INT32))
        value = g_variant_get_int32 (v);
      else
        g_warning ("bplist: can't write a %s", g_variant_get_type_string (v));

      if (value >= 0 && value <= 0xff)
        m = 0x10;
      else if (value >= 0 && value <= 0xffff)
        m = 0x11;
      else if (value >= 0 && value <= 0xffffffffLL)
        m = 0x12;
      else
        m = 0x13;
      g_byte_array_append (w->objects, &m, 1);
      put_be (w->objects, (guint64) value, 1 << (m & 0xf));
    }
  return index;
}

GBytes *
nd_bplist_write (GVariant *value)
{
  Writer w = { .objects = g_byte_array_new (), .offsets = g_array_new (FALSE, FALSE, sizeof (guint32)) };
  GByteArray *out = g_byte_array_new ();
  guint32 table_at;
  guint n;

  g_variant_ref_sink (value);
  g_return_val_if_fail (count_objects (value) < 0xffff, NULL);
  write_object (&w, value);
  n = w.offsets->len;

  g_byte_array_append (out, (const guint8 *) "bplist00", 8);
  g_byte_array_append (out, w.objects->data, w.objects->len);
  table_at = out->len;
  for (guint i = 0; i < n; i++)
    put_be (out, g_array_index (w.offsets, guint32, i), OFFSET_SIZE);

  /* trailer: 6 unused bytes, offset size, ref size, object count, top object, table offset */
  put_be (out, 0, 6);
  put_be (out, OFFSET_SIZE, 1);
  put_be (out, REF_SIZE, 1);
  put_be (out, n, 8);
  put_be (out, 0, 8);
  put_be (out, table_at, 8);

  g_byte_array_unref (w.objects);
  g_array_unref (w.offsets);
  g_variant_unref (value);
  return g_byte_array_free_to_bytes (out);
}

typedef struct
{
  const guint8 *data;
  gsize         len;
  guint         offset_size;
  guint         ref_size;
  guint64       count;
  guint64       table_at;
  guint         depth;
} Reader;

static gboolean
get_be (const Reader *r, gsize at, guint size, guint64 *value)
{
  if (size == 0 || size > 8 || at > r->len || r->len - at < size)
    return FALSE;
  *value = 0;
  for (guint i = 0; i < size; i++)
    *value = (*value << 8) | r->data[at + i];
  return TRUE;
}

static GVariant *read_object (Reader *r, guint64 index, GError **error);

/* The length that follows a marker: its low 4 bits, or an integer object after it. */
static gboolean
read_length (const Reader *r, gsize *at, guint8 marker, guint64 *len)
{
  guint64 size_marker;

  if ((marker & 0xf) != 0xf)
    {
      *len = marker & 0xf;
      return TRUE;
    }
  if (!get_be (r, *at, 1, &size_marker) || (size_marker & 0xf0) != 0x10)
    return FALSE;
  if (!get_be (r, *at + 1, 1 << (size_marker & 0xf), len))
    return FALSE;
  *at += 1 + (1 << (size_marker & 0xf));
  return TRUE;
}

static GVariant *
read_ref (Reader *r, gsize at, GError **error)
{
  guint64 ref;

  if (!get_be (r, at, r->ref_size, &ref))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bplist: truncated reference");
      return NULL;
    }
  {
    GVariant *v = read_object (r, ref, error);

    return v ? g_variant_ref_sink (v) : NULL; /* a full reference: the caller unrefs it */
  }
}

static GVariant *
read_object (Reader *r, guint64 index, GError **error)
{
  guint64 offset, len;
  gsize at;
  guint8 marker;

  if (index >= r->count || r->depth > 32 ||
      !get_be (r, r->table_at + index * r->offset_size, r->offset_size, &offset) || offset >= r->len)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bplist: bad object reference");
      return NULL;
    }
  marker = r->data[offset];
  at = offset + 1;

  switch (marker >> 4)
    {
    case 0x0:
      if (marker == 0x08 || marker == 0x09)
        return g_variant_new_boolean (marker == 0x09);
      break;

    case 0x1:
      {
        guint size = 1 << (marker & 0xf);
        guint64 value;

        if (!get_be (r, at, size, &value))
          break;
        if (size == 8 && (gint64) value < 0)
          return g_variant_new_int64 ((gint64) value);
        return g_variant_new_uint64 (value);
      }

    case 0x2:
      {
        guint size = 1 << (marker & 0xf);
        guint64 bits;

        if (!get_be (r, at, size, &bits))
          break;
        if (size == 8)
          {
            gdouble d;
            memcpy (&d, &bits, sizeof d);
            return g_variant_new_double (d);
          }
        if (size == 4)
          {
            guint32 b32 = bits;
            gfloat f;
            memcpy (&f, &b32, sizeof f);
            return g_variant_new_double (f);
          }
        break;
      }

    case 0x4:
    case 0x5:
    case 0x6:
      {
        guint unit = (marker >> 4) == 0x6 ? 2 : 1;

        if (!read_length (r, &at, marker, &len) || len > r->len || at > r->len || (r->len - at) / unit < len)
          break;
        if ((marker >> 4) == 0x4)
          return g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, r->data + at, len, 1);
        if ((marker >> 4) == 0x5)
          {
            g_autofree char *s = g_strndup ((const char *) r->data + at, len);
            return g_variant_new_string (g_utf8_validate (s, -1, NULL) ? s : "");
          }
        else
          {
            g_autofree gunichar2 *u = g_new0 (gunichar2, len + 1);
            g_autofree char *s = NULL;

            for (guint64 i = 0; i < len; i++)
              u[i] = (r->data[at + 2 * i] << 8) | r->data[at + 2 * i + 1];
            s = g_utf16_to_utf8 (u, len, NULL, NULL, NULL);
            return g_variant_new_string (s ? s : "");
          }
      }

    case 0xa:
    case 0xd:
      {
        gboolean dict = (marker >> 4) == 0xd;
        GVariantBuilder b;

        if (!read_length (r, &at, marker, &len) || len > r->count ||
            at > r->len || (r->len - at) / r->ref_size < (dict ? 2 : 1) * len)
          break;
        r->depth++;
        g_variant_builder_init (&b, dict ? G_VARIANT_TYPE ("a{sv}") : G_VARIANT_TYPE ("av"));
        for (guint64 i = 0; i < len; i++)
          {
            g_autoptr(GVariant) value = read_ref (r, at + (dict ? len + i : i) * r->ref_size, error);

            if (!value)
              {
                g_variant_builder_clear (&b);
                r->depth--;
                return NULL;
              }
            if (dict)
              {
                g_autoptr(GVariant) key = read_ref (r, at + i * r->ref_size, error);

                if (!key || !g_variant_is_of_type (key, G_VARIANT_TYPE_STRING))
                  {
                    g_variant_builder_clear (&b);
                    r->depth--;
                    if (key || !error || !*error)
                      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bplist: non-string key");
                    return NULL;
                  }
                g_variant_builder_add (&b, "{sv}", g_variant_get_string (key, NULL), value);
              }
            else
              {
                g_variant_builder_add (&b, "v", value);
              }
          }
        r->depth--;
        return g_variant_builder_end (&b);
      }
    }

  g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "bplist: unsupported or broken object 0x%02x", marker);
  return NULL;
}

GVariant *
nd_bplist_read (const guint8 *data, gsize len, GError **error)
{
  Reader r = { .data = data, .len = len };
  guint64 top;
  const guint8 *t;

  if (len < 8 + 32 || memcmp (data, "bplist00", 8) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "not a binary plist");
      return NULL;
    }
  t = data + len - 32;
  r.offset_size = t[6];
  r.ref_size = t[7];
  if (!get_be (&r, len - 24, 8, &r.count) || !get_be (&r, len - 16, 8, &top) ||
      !get_be (&r, len - 8, 8, &r.table_at) || r.offset_size == 0 || r.offset_size > 8 ||
      r.ref_size == 0 || r.ref_size > 8 || r.table_at >= len ||
      r.count > (len - r.table_at) / r.offset_size)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "binary plist: bad trailer");
      return NULL;
    }
  {
    GVariant *v = read_object (&r, top, error);

    return v ? g_variant_ref_sink (v) : NULL;
  }
}
