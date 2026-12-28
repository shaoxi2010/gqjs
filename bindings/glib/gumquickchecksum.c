/*
 * Copyright (C) 2022 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickchecksum.h"

#include "gumquickmacros.h"

#include <errno.h>
#include <string.h>

#if defined (G_OS_WIN32)
# include <windows.h>
# include <bcrypt.h>
#elif defined (__APPLE__) || defined (__FreeBSD__) || defined (__OpenBSD__) || defined (__NetBSD__)
# include <stdlib.h>
#else
# include <fcntl.h>
# include <unistd.h>
# ifdef __linux__
#  include <sys/random.h>
# endif
#endif

#define GUM_CRYPTO_MAX_GET_RANDOM_BYTES 65536

typedef struct _GumChecksum GumChecksum;

struct _GumChecksum
{
  GChecksum * handle;
  GChecksumType type;
  gboolean closed;
};

GUMJS_DECLARE_FUNCTION (gumjs_checksum_compute)
GUMJS_DECLARE_FUNCTION (gumjs_crypto_hmac)
GUMJS_DECLARE_FUNCTION (gumjs_crypto_random_uuid)
GUMJS_DECLARE_FUNCTION (gumjs_crypto_random_bytes)
GUMJS_DECLARE_FUNCTION (gumjs_crypto_get_random_values)

GUMJS_DECLARE_CONSTRUCTOR (gumjs_checksum_construct)
GUMJS_DECLARE_FINALIZER (gumjs_checksum_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_update)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_copy)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_get_string)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_peek_string)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_get_digest)
GUMJS_DECLARE_FUNCTION (gumjs_checksum_peek_digest)

static GumChecksum * gum_checksum_new (GChecksumType type);
static void gum_checksum_free (GumChecksum * self);

static GumChecksum * gum_checksum_copy (GumChecksum * self);

static gboolean gum_quick_checksum_type_get (JSContext * ctx,
    const gchar * name, GChecksumType * type);

static const JSClassDef gumjs_checksum_def =
{
  .class_name = "Checksum",
  .finalizer = gumjs_checksum_finalize,
};

static const JSCFunctionListEntry gumjs_checksum_module_entries[] =
{
  JS_CFUNC_DEF ("compute", 2, gumjs_checksum_compute),
};

static const JSCFunctionListEntry gumjs_crypto_entries[] =
{
  JS_CFUNC_DEF ("randomUUID", 0, gumjs_crypto_random_uuid),
  JS_CFUNC_DEF ("randomBytes", 1, gumjs_crypto_random_bytes),
  JS_CFUNC_DEF ("getRandomValues", 1, gumjs_crypto_get_random_values),
  JS_CFUNC_DEF ("hash", 2, gumjs_checksum_compute),
  JS_CFUNC_DEF ("hmac", 3, gumjs_crypto_hmac),
};

static const JSCFunctionListEntry gumjs_checksum_entries[] =
{
  JS_CFUNC_DEF ("update", 1, gumjs_checksum_update),
  JS_CFUNC_DEF ("copy", 0, gumjs_checksum_copy),
  JS_CFUNC_DEF ("getString", 0, gumjs_checksum_get_string),
  JS_CFUNC_DEF ("peekString", 0, gumjs_checksum_peek_string),
  JS_CFUNC_DEF ("getDigest", 0, gumjs_checksum_get_digest),
  JS_CFUNC_DEF ("peekDigest", 0, gumjs_checksum_peek_digest),
};

void
_gum_quick_checksum_init (GumQuickChecksum * self,
                          JSValue ns,
                          GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;

  _gum_quick_core_store_module_data (core, "checksum", self);

  _gum_quick_create_class (ctx, &gumjs_checksum_def, core,
      &self->checksum_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_checksum_construct,
      gumjs_checksum_def.class_name, 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_checksum_module_entries,
      G_N_ELEMENTS (gumjs_checksum_module_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_checksum_entries,
      G_N_ELEMENTS (gumjs_checksum_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_checksum_def.class_name, ctor,
      JS_PROP_C_W_E);

  JSValue crypto = JS_NewObject (ctx);
  JS_SetPropertyFunctionList (ctx, crypto, gumjs_crypto_entries,
      G_N_ELEMENTS (gumjs_crypto_entries));
  JS_DefinePropertyValueStr (ctx, ns, "Crypto", crypto, JS_PROP_C_W_E);
}

void
_gum_quick_checksum_dispose (GumQuickChecksum * self)
{
  (void) self;
}

void
_gum_quick_checksum_finalize (GumQuickChecksum * self)
{
  (void) self;
}

static GumQuickChecksum *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "checksum");
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_compute)
{
  JSValue result;
  const gchar * type_str;
  GChecksumType type;
  gchar * result_str;

  if (args->count >= 2 && JS_IsString (args->elements[1]))
  {
    size_t str_len = 0;
    const char * str;

    if (!_gum_quick_args_parse (args, "s", &type_str))
      return JS_EXCEPTION;
    if (!gum_quick_checksum_type_get (ctx, type_str, &type))
      return JS_EXCEPTION;

    str = JS_ToCStringLen (ctx, &str_len, args->elements[1]);
    if (str == NULL)
      return JS_EXCEPTION;
    result_str = g_compute_checksum_for_string (type, str, (gssize) str_len);
    JS_FreeCString (ctx, str);
  }
  else
  {
    GBytes * bytes;

    if (!_gum_quick_args_parse (args, "sB", &type_str, &bytes))
      return JS_EXCEPTION;
    if (!gum_quick_checksum_type_get (ctx, type_str, &type))
      return JS_EXCEPTION;

    result_str = g_compute_checksum_for_bytes (type, bytes);
  }

  result = JS_NewString (ctx, result_str);
  g_free (result_str);

  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_crypto_hmac)
{
  const gchar * type_str;
  GBytes * key_bytes, * data_bytes;
  GChecksumType type;
  gchar * result_str;
  JSValue result;

  if (!_gum_quick_args_parse (args, "sB~B~", &type_str, &key_bytes,
      &data_bytes))
    return JS_EXCEPTION;
  if (!gum_quick_checksum_type_get (ctx, type_str, &type))
    return JS_EXCEPTION;

  result_str = g_compute_hmac_for_bytes (type, key_bytes, data_bytes);
  result = JS_NewString (ctx, result_str);
  g_free (result_str);

  return result;
}

static gboolean
gum_fill_random_bytes (guint8 * buf,
                       gsize len,
                       GError ** error)
{
  if (len == 0)
    return TRUE;

#if defined (G_OS_WIN32)
  {
    gsize offset = 0;

    while (offset < len)
    {
      gsize rem = len - offset;
      ULONG chunk = (rem > (gsize) G_MAXULONG) ? G_MAXULONG : (ULONG) rem;
      NTSTATUS st = BCryptGenRandom (NULL, buf + offset, chunk,
          BCRYPT_USE_SYSTEM_PREFERRED_RNG);
      if (!BCRYPT_SUCCESS (st))
      {
        g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
            "BCryptGenRandom() failed: 0x%08lx", (unsigned long) st);
        return FALSE;
      }
      offset += chunk;
    }
    return TRUE;
  }
#elif defined (__APPLE__) || defined (__FreeBSD__) || defined (__OpenBSD__) || defined (__NetBSD__)
  (void) error;
  arc4random_buf (buf, len);
  return TRUE;
#else
  gsize offset = 0;

# ifdef __linux__
  while (offset < len)
  {
    ssize_t n = getrandom (buf + offset, len - offset, 0);
    if (n > 0)
    {
      offset += (gsize) n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == ENOSYS)
      break;
    g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
        "getrandom() failed: %s",
        n < 0 ? g_strerror (errno) : "unexpected EOF");
    return FALSE;
  }
  if (offset == len)
    return TRUE;
# endif

  {
    int fd;

    do
    {
      fd = open ("/dev/urandom", O_RDONLY | O_CLOEXEC);
    }
    while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
          "failed to open /dev/urandom: %s", g_strerror (errno));
      return FALSE;
    }

    while (offset < len)
    {
      ssize_t n = read (fd, buf + offset, len - offset);
      if (n > 0)
      {
        offset += (gsize) n;
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      int saved_errno = errno;
      close (fd);
      g_set_error (error, GUM_ERROR, GUM_ERROR_FAILED,
          "failed reading /dev/urandom: %s",
          n < 0 ? g_strerror (saved_errno) : "unexpected EOF");
      return FALSE;
    }

    close (fd);
    return TRUE;
  }
#endif
}

GUMJS_DEFINE_FUNCTION (gumjs_crypto_random_uuid)
{
  gchar * uuid = g_uuid_string_random ();
  JSValue res = JS_NewString (ctx, uuid);
  g_free (uuid);
  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_crypto_random_bytes)
{
  gsize size;
  size_t actual_len = 0;
  uint8_t * buf;
  GError * error = NULL;
  JSValue res;

  if (!_gum_quick_args_parse (args, "Z", &size))
    return JS_EXCEPTION;
  if (size > (gsize) G_MAXINT32)
    return _gum_quick_throw_literal (ctx, "size too large");

  res = JS_NewUint8ArrayCopy (ctx, NULL, size);
  if (JS_IsException (res) || size == 0)
    return res;

  buf = JS_GetUint8Array (ctx, &actual_len, res);
  if (buf == NULL || actual_len < size)
  {
    JS_FreeValue (ctx, res);
    return JS_HasException (ctx) ? JS_EXCEPTION
        : _gum_quick_throw_literal (ctx, "failed to allocate randomBytes buffer");
  }

  if (!gum_fill_random_bytes (buf, size, &error))
  {
    JS_FreeValue (ctx, res);
    return _gum_quick_throw_error (ctx, &error);
  }

  return res;
}

GUMJS_DEFINE_FUNCTION (gumjs_crypto_get_random_values)
{
  JSValueConst target;
  int ta_type;
  GumQuickBufferSpan span;
  GError * error = NULL;

  if (args->count < 1)
    return JS_ThrowTypeError (ctx, "getRandomValues requires 1 argument");

  target = args->elements[0];
  ta_type = JS_GetTypedArrayType (target);
  if (ta_type < 0 || ta_type >= JS_TYPED_ARRAY_FLOAT16)
    return JS_ThrowTypeError (ctx, "argument must be an integer TypedArray");

  if (!_gum_quick_buffer_span_get (ctx, target, core, &span))
  {
    if (!JS_HasException (ctx))
      JS_ThrowTypeError (ctx, "TypedArray buffer is detached");
    return JS_EXCEPTION;
  }

  if (span.size > GUM_CRYPTO_MAX_GET_RANDOM_BYTES)
  {
    _gum_quick_buffer_span_release (ctx, &span);
    return JS_ThrowRangeError (ctx,
        "getRandomValues() byteLength exceeds 65536 bytes");
  }

  if (span.size > 0 && !gum_fill_random_bytes (span.data, span.size, &error))
  {
    _gum_quick_buffer_span_release (ctx, &span);
    return _gum_quick_throw_error (ctx, &error);
  }

  _gum_quick_buffer_span_release (ctx, &span);
  return JS_DupValue (ctx, target);
}

static gboolean
gum_checksum_get (JSContext * ctx,
                  JSValueConst val,
                  GumQuickCore * core,
                  GumChecksum ** checksum)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->checksum_class, core,
      (gpointer *) checksum);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_checksum_construct)
{
  JSValue wrapper = JS_NULL;
  const gchar * type_str;
  GChecksumType type;
  JSValue proto;

  if (!_gum_quick_args_parse (args, "s", &type_str))
    return JS_EXCEPTION;

  if (!gum_quick_checksum_type_get (ctx, type_str, &type))
    return JS_EXCEPTION;

  proto = JS_GetProperty (ctx, new_target,
      GUM_QUICK_CORE_ATOM (core, prototype));
  if (JS_IsException (proto))
    return JS_EXCEPTION;
  wrapper = JS_NewObjectProtoClass (ctx, proto,
      gumjs_get_parent_module (core)->checksum_class);
  JS_FreeValue (ctx, proto);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;

  JS_SetOpaque (wrapper, gum_checksum_new (type));

  return wrapper;
}

GUMJS_DEFINE_FINALIZER (gumjs_checksum_finalize)
{
  GumChecksum * checksum;

  checksum = JS_GetOpaque (val, gumjs_get_parent_module (core)->checksum_class);
  if (checksum == NULL)
    return;

  gum_checksum_free (checksum);
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_update)
{
  GumChecksum * self;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (self->closed)
    goto invalid_operation;

  if (args->count >= 1 && JS_IsString (args->elements[0]))
  {
    size_t str_len = 0;
    const char * str = JS_ToCStringLen (ctx, &str_len, args->elements[0]);
    if (str == NULL)
      return JS_EXCEPTION;
    g_checksum_update (self->handle, (const guchar *) str, (gssize) str_len);
    JS_FreeCString (ctx, str);
  }
  else
  {
    GBytes * bytes;
    gconstpointer data;
    gsize size;

    if (!_gum_quick_args_parse (args, "B", &bytes))
      return JS_EXCEPTION;

    data = g_bytes_get_data (bytes, &size);
    g_checksum_update (self->handle, data, (gssize) size);
  }

  return JS_DupValue (ctx, this_val);

invalid_operation:
  {
    _gum_quick_throw_literal (ctx, "checksum is closed");
    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_copy)
{
  GumChecksum * self;
  JSValue wrapper;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  wrapper = JS_NewObjectClass (ctx,
      gumjs_get_parent_module (core)->checksum_class);
  if (JS_IsException (wrapper))
    return JS_EXCEPTION;
  JS_SetOpaque (wrapper, gum_checksum_copy (self));

  return wrapper;
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_get_string)
{
  GumChecksum * self;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  self->closed = TRUE;

  return JS_NewString (ctx, g_checksum_get_string (self->handle));
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_peek_string)
{
  JSValue result;
  GumChecksum * self;
  GChecksum * clone;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  clone = g_checksum_copy (self->handle);
  result = JS_NewString (ctx, g_checksum_get_string (clone));
  g_checksum_free (clone);

  return result;
}

static JSValue
gum_checksum_digest_to_ab (JSContext * ctx,
                           GChecksum * handle,
                           GChecksumType type)
{
  gsize length = g_checksum_type_get_length (type);
  guint8 * data = g_malloc (length);
  JSValue result;

  g_checksum_get_digest (handle, data, &length);
  result = JS_NewArrayBuffer (ctx, data, length, _gum_quick_array_buffer_free,
      data, FALSE);
  if (JS_IsException (result))
    g_free (data);
  return result;
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_get_digest)
{
  GumChecksum * self;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  self->closed = TRUE;

  return gum_checksum_digest_to_ab (ctx, self->handle, self->type);
}

GUMJS_DEFINE_FUNCTION (gumjs_checksum_peek_digest)
{
  JSValue result;
  GumChecksum * self;
  GChecksum * clone;

  if (!gum_checksum_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  clone = g_checksum_copy (self->handle);
  result = gum_checksum_digest_to_ab (ctx, clone, self->type);
  g_checksum_free (clone);

  return result;
}

static GumChecksum *
gum_checksum_new (GChecksumType type)
{
  GumChecksum * cs;

  cs = g_slice_new (GumChecksum);
  cs->handle = g_checksum_new (type);
  cs->type = type;
  cs->closed = FALSE;

  return cs;
}

static GumChecksum *
gum_checksum_copy (GumChecksum * self)
{
  GumChecksum * cs;

  cs = g_slice_new (GumChecksum);
  cs->handle = g_checksum_copy (self->handle);
  cs->type = self->type;
  cs->closed = self->closed;

  return cs;
}

static void
gum_checksum_free (GumChecksum * self)
{
  g_checksum_free (self->handle);

  g_slice_free (GumChecksum, self);
}

static gboolean
gum_quick_checksum_type_get (JSContext * ctx,
                             const gchar * name,
                             GChecksumType * type)
{
  if (strcmp (name, "sha256") == 0)
    *type = G_CHECKSUM_SHA256;
  else if (strcmp (name, "sha384") == 0)
    *type = G_CHECKSUM_SHA384;
  else if (strcmp (name, "sha512") == 0)
    *type = G_CHECKSUM_SHA512;
  else if (strcmp (name, "sha1") == 0)
    *type = G_CHECKSUM_SHA1;
  else if (strcmp (name, "md5") == 0)
    *type = G_CHECKSUM_MD5;
  else
    goto invalid_type;

  return TRUE;

invalid_type:
  _gum_quick_throw_literal (ctx, "unsupported checksum type");
  return FALSE;
}
