/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * GumQJS / gqjs — standalone QuickJS-NG + GLib/GIO scripting runtime
 * Licence: wxWindows Library Licence, Version 3.1 (see LICENSE and NOTICE)
 */

#include "gumquickdbus-priv.h"

#define GUM_QUICK_DBUS_MAX_CUSTOM_ERRORS 4096

typedef struct _GumQuickDBusExport GumQuickDBusExport;
typedef struct _GumQuickDBusAsyncInv GumQuickDBusAsyncInv;

struct _GumQuickDBusExport
{
  GumQuickDBusSlot base;
  guint export_id;
  GDBusNodeInfo * node;
  GArray * reg_ids;
  JSValue handlers;
};

struct _GumQuickDBusAsyncInv
{
  GumQuickDBus * module;
  GDBusMethodInvocation * invocation;
  gboolean done;
};

static void gum_quick_dbus_async_inv_box_finalize (JSRuntime * rt, JSValue val);

GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_export_object)
GUMJS_DECLARE_FUNCTION (gumjs_dbus_connection_unexport_object)

static const JSCFunctionListEntry gumjs_dbus_export_entries[] =
{
  JS_CFUNC_DEF ("exportObject", 3, gumjs_dbus_connection_export_object),
  JS_CFUNC_DEF ("unexportObject", 1, gumjs_dbus_connection_unexport_object),
};

static const JSClassDef gumjs_dbus_async_inv_box_def =
{
  .class_name = "DBusAsyncInvBox",
  .finalizer = gum_quick_dbus_async_inv_box_finalize,
};

void
_gum_quick_dbus_export_register (JSContext * ctx,
                                 JSValueConst proto)
{
  JS_SetPropertyFunctionList (ctx, proto, gumjs_dbus_export_entries,
      G_N_ELEMENTS (gumjs_dbus_export_entries));
}

void
_gum_quick_dbus_export_init_classes (GumQuickDBus * self,
                                     JSContext * ctx,
                                     GumQuickCore * core)
{
  JSValue proto;

  _gum_quick_create_class (ctx, &gumjs_dbus_async_inv_box_def, core,
      &self->async_inv_box_class, &proto);
}

void
_gum_quick_dbus_export_flush_invocations (GumQuickDBus * self)
{
  if (self->pending_invocations == NULL)
    return;

  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init (&iter, self->pending_invocations);
  while (g_hash_table_iter_next (&iter, &key, NULL))
  {
    GumQuickDBusAsyncInv * ai = key;
    ai->module = NULL;
    if (!ai->done && ai->invocation != NULL)
    {
      ai->done = TRUE;
      g_dbus_method_invocation_return_dbus_error (ai->invocation,
          "org.gumqjs.Error.Unloaded", "Script unloaded");
    }
    g_clear_object (&ai->invocation);
  }
  g_hash_table_remove_all (self->pending_invocations);
}

/* ---- Export slot callbacks ---- */

static void
dbus_export_detach_impl (GumQuickDBusSlot * slot,
                         GumQuickDBus * module)
{
  GumQuickDBusExport * ex = (GumQuickDBusExport *) slot;
  if (ex->reg_ids != NULL && slot->conn != NULL)
  {
    for (guint i = 0; i < ex->reg_ids->len; i++)
    {
      g_dbus_connection_unregister_object (slot->conn,
          g_array_index (ex->reg_ids, guint, i));
    }
    g_array_set_size (ex->reg_ids, 0);
  }
  if (!JS_IsUndefined (ex->handlers))
  {
    JS_FreeValue (module->core->ctx, ex->handlers);
    ex->handlers = JS_UNDEFINED;
  }
}

static void
dbus_export_free_impl (GumQuickDBusSlot * slot)
{
  GumQuickDBusExport * ex = (GumQuickDBusExport *) slot;
  g_clear_pointer (&ex->reg_ids, g_array_unref);
  g_clear_pointer (&ex->node, g_dbus_node_info_unref);
}

/* ---- Reply marshaling & JS error mapping ---- */

static void
complete_dbus_reply (JSContext * ctx,
                     GumQuickCore * core,
                     GDBusMethodInvocation * inv,
                     const GDBusMethodInfo * minfo,
                     JSValueConst val)
{
  GString * sig;
  int n_out = 0;
  JSValue wrapped = JS_UNDEFINED;
  JSValueConst target = val;
  GError * err = NULL;
  GVariant * ret;

  if (minfo == NULL || minfo->out_args == NULL || minfo->out_args[0] == NULL)
  {
    g_dbus_method_invocation_return_value (inv, NULL);
    return;
  }

  sig = g_string_new ("(");
  for (; minfo->out_args[n_out] != NULL; n_out++)
    g_string_append (sig, minfo->out_args[n_out]->signature);
  g_string_append_c (sig, ')');

  if (n_out == 1)
  {
    wrapped = JS_NewArray (ctx);
    if (JS_IsException (wrapped) ||
        JS_DefinePropertyValueUint32 (ctx, wrapped, 0,
            JS_DupValue (ctx, val), JS_PROP_C_W_E) < 0)
    {
      if (JS_HasException (ctx))
        JS_FreeValue (ctx, JS_GetException (ctx));
      JS_FreeValue (ctx, wrapped);
      g_string_free (sig, TRUE);
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Marshal", "out of memory");
      return;
    }
    target = wrapped;
  }

  ret = _gum_quick_js_to_variant_typed (ctx, target, G_VARIANT_TYPE (sig->str),
      core, &err);
  if (!JS_IsUndefined (wrapped))
    JS_FreeValue (ctx, wrapped);
  g_string_free (sig, TRUE);

  if (err != NULL)
  {
    gchar * msg = _gum_quick_dbus_sanitize_utf8_message (err->message,
        err->message != NULL ? strlen (err->message) : 0, "Marshal error");
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Marshal", msg);
    g_free (msg);
    g_error_free (err);
    return;
  }

  if (!_gum_quick_variant_is_dbus_compatible (ret, TRUE))
  {
    g_variant_unref (ret);
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Marshal",
        "D-Bus reply contains a GVariant type unsupported by the D-Bus wire protocol");
    return;
  }

  g_dbus_method_invocation_return_value (inv, ret);
  g_variant_unref (ret);
}

static void
gum_quick_dbus_async_inv_box_finalize (JSRuntime * rt,
                                       JSValue val)
{
  GumQuickDBusAsyncInv * ai = JS_GetOpaque (val, JS_GetClassID (val));

  (void) rt;
  if (ai == NULL)
    return;

  JS_SetOpaque (val, NULL);
  if (ai->module != NULL && ai->module->pending_invocations != NULL)
    g_hash_table_remove (ai->module->pending_invocations, ai);
  ai->module = NULL;
  if (!ai->done && ai->invocation != NULL)
  {
    ai->done = TRUE;
    g_dbus_method_invocation_return_dbus_error (ai->invocation,
        "org.gumqjs.Error.Unloaded", "Async D-Bus method did not settle");
  }
  g_clear_object (&ai->invocation);
  g_free (ai);
}

static void
dbus_extract_js_error (JSContext * ctx,
                       JSValueConst val,
                       const gchar * fallback_msg,
                       gchar ** out_name,
                       gchar ** out_msg)
{
  gchar * err_name = NULL;
  gchar * err_msg = NULL;

  if (JS_IsObject (val))
  {
    JSValue dn = JS_GetPropertyStr (ctx, val, "dbusName");
    if (JS_IsException (dn))
    {
      JS_FreeValue (ctx, JS_GetException (ctx));
    }
    else
    {
      if (JS_IsString (dn))
      {
        size_t nlen = 0;
        const char * ns = JS_ToCStringLen (ctx, &nlen, dn);
        if (ns != NULL)
        {
          if (nlen > 0 && memchr (ns, '\0', nlen) == NULL &&
              g_dbus_is_interface_name (ns))
            err_name = g_strdup (ns);
          JS_FreeCString (ctx, ns);
        }
        else if (JS_HasException (ctx))
        {
          JS_FreeValue (ctx, JS_GetException (ctx));
        }
      }
      JS_FreeValue (ctx, dn);
    }

    {
      JSValue mv = JS_GetPropertyStr (ctx, val, "message");
      if (JS_IsException (mv))
      {
        JS_FreeValue (ctx, JS_GetException (ctx));
      }
      else
      {
        if (JS_IsString (mv))
        {
          size_t mlen = 0;
          const char * ms = JS_ToCStringLen (ctx, &mlen, mv);
          if (ms != NULL)
          {
            if (mlen > 0)
              err_msg = _gum_quick_dbus_sanitize_utf8_message (ms, mlen,
                  fallback_msg);
            JS_FreeCString (ctx, ms);
          }
          else if (JS_HasException (ctx))
          {
            JS_FreeValue (ctx, JS_GetException (ctx));
          }
        }
        JS_FreeValue (ctx, mv);
      }
    }
  }

  *out_name = (err_name != NULL) ? err_name : g_strdup ("org.gumqjs.Error.Failed");
  *out_msg = (err_msg != NULL) ? err_msg
                               : _gum_quick_dbus_js_value_to_utf8_message (ctx,
                                     val, fallback_msg);
}

static GQuark
gum_quick_dbus_custom_error_quark (void)
{
  return g_quark_from_static_string ("gum-quick-dbus-custom-error-quark");
}

static gboolean
gum_quick_dbus_ensure_custom_error (const gchar * err_name,
                                    gint * out_code)
{
  static GMutex lock;
  static GHashTable * name_to_code = NULL;
  static gint next_code = 1;
  gpointer found;
  gint code = 0;

  g_mutex_lock (&lock);
  if (name_to_code == NULL)
    name_to_code = g_hash_table_new (g_str_hash, g_str_equal);

  found = g_hash_table_lookup (name_to_code, err_name);
  if (found != NULL)
  {
    code = GPOINTER_TO_INT (found);
  }
  else if (g_hash_table_size (name_to_code) < GUM_QUICK_DBUS_MAX_CUSTOM_ERRORS)
  {
    const gchar * interned = g_intern_string (err_name);
    code = next_code++;
    if (g_dbus_error_register_error (gum_quick_dbus_custom_error_quark (),
        code, interned))
    {
      g_hash_table_insert (name_to_code, (gpointer) interned,
          GINT_TO_POINTER (code));
    }
    else
    {
      code = 0;
    }
  }
  g_mutex_unlock (&lock);

  if (code == 0)
    return FALSE;
  *out_code = code;
  return TRUE;
}

static void
dbus_set_property_gerror (GError ** error,
                          const gchar * err_name,
                          const gchar * err_msg)
{
  GError * tmp = g_dbus_error_new_for_dbus_error (err_name, err_msg);

  /* Registered D-Bus error names map to a non-G_IO_ERROR_DBUS_ERROR domain,
   * where GDBus sends error->message verbatim without stripping the prefix. */
  if (tmp->domain != G_IO_ERROR || tmp->code != G_IO_ERROR_DBUS_ERROR)
  {
    g_dbus_error_strip_remote_error (tmp);
    g_propagate_error (error, tmp);
    return;
  }

  g_error_free (tmp);

  /* Register custom D-Bus error name with GDBus so property vtable GErrors
   * serialize with the exact custom name on the wire instead of UnmappedGError. */
  {
    gint custom_code = 0;
    if (gum_quick_dbus_ensure_custom_error (err_name, &custom_code))
    {
      g_set_error_literal (error, gum_quick_dbus_custom_error_quark (),
          custom_code, err_msg);
      return;
    }
  }

  g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, err_msg);
}

static void
dbus_take_js_exception (JSContext * ctx,
                        const gchar * fallback_msg,
                        gchar ** out_name,
                        gchar ** out_msg)
{
  JSValue exc = JS_GetException (ctx);
  dbus_extract_js_error (ctx, exc, fallback_msg, out_name, out_msg);
  JS_FreeValue (ctx, exc);
}

static gchar *
dbus_take_js_exception_message (JSContext * ctx,
                                const gchar * fallback)
{
  JSValue exc = JS_GetException (ctx);
  gchar * msg = _gum_quick_dbus_js_value_to_utf8_message (ctx, exc, fallback);
  JS_FreeValue (ctx, exc);
  return msg;
}

static JSValue
on_exported_promise_settled (JSContext * ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst * argv,
                             int magic,
                             JSValue * func_data)
{
  GumQuickCore * core = JS_GetContextOpaque (ctx);
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GumQuickDBusAsyncInv * ai = JS_GetOpaque (func_data[0],
      parent->async_inv_box_class);

  (void) this_val;
  if (ai == NULL || ai->done)
    return JS_UNDEFINED;

  ai->done = TRUE;
  if (ai->module != NULL && ai->module->pending_invocations != NULL)
    g_hash_table_remove (ai->module->pending_invocations, ai);
  ai->module = NULL;

  if (parent->flushing)
  {
    g_dbus_method_invocation_return_dbus_error (ai->invocation,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
  }
  else
  {
    JSValueConst arg = (argc > 0) ? argv[0] : JS_UNDEFINED;
    if (magic == 0)
    {
      const GDBusMethodInfo * minfo =
          g_dbus_method_invocation_get_method_info (ai->invocation);
      complete_dbus_reply (ctx, core, ai->invocation, minfo, arg);
    }
    else
    {
      gchar * err_name = NULL, * msg = NULL;
      dbus_extract_js_error (ctx, arg, "Rejected", &err_name, &msg);
      g_dbus_method_invocation_return_dbus_error (ai->invocation,
          err_name, msg);
      g_free (err_name);
      g_free (msg);
    }
  }

  g_clear_object (&ai->invocation);
  g_free (ai);
  JS_SetOpaque (func_data[0], NULL);
  return JS_UNDEFINED;
}

/* ---- Handler lookup & GDBusInterfaceVTable dispatch ---- */

/* Looks up a handler property on obj or its user-defined class prototype chain,
 * explicitly stopping before Object.prototype (any prototype whose own
 * prototype is null) so remote callers cannot invoke toString/constructor/etc. */
static JSValue
dbus_get_handler_property (JSContext * ctx,
                           JSValueConst obj,
                           const gchar * name,
                           gboolean * out_found)
{
  JSAtom atom;
  JSValue cur;
  gboolean found = FALSE;
  int depth = 0;

  if (out_found != NULL)
    *out_found = FALSE;

  if (!JS_IsObject (obj))
    return JS_UNDEFINED;

  atom = JS_NewAtom (ctx, name);
  if (atom == JS_ATOM_NULL)
    return JS_EXCEPTION;

  cur = JS_DupValue (ctx, obj);
  while (JS_IsObject (cur) && depth < 32)
  {
    JSValue next = JS_GetPrototype (ctx, cur);
    int own;

    if (JS_IsException (next))
    {
      JS_FreeValue (ctx, cur);
      JS_FreeAtom (ctx, atom);
      return JS_EXCEPTION;
    }

    /* Stop before Object.prototype (prototype chain terminator with null proto),
     * while still checking depth==0 so Object.create(null) handlers work. */
    if (depth > 0 && JS_IsNull (next))
    {
      JS_FreeValue (ctx, next);
      break;
    }

    own = JS_GetOwnProperty (ctx, NULL, cur, atom);
    if (own < 0)
    {
      JS_FreeValue (ctx, next);
      JS_FreeValue (ctx, cur);
      JS_FreeAtom (ctx, atom);
      return JS_EXCEPTION;
    }
    if (own > 0)
    {
      JS_FreeValue (ctx, next);
      found = TRUE;
      break;
    }

    JS_FreeValue (ctx, cur);
    cur = next;
    depth++;
  }
  JS_FreeValue (ctx, cur);

  if (!found)
  {
    JS_FreeAtom (ctx, atom);
    return JS_UNDEFINED;
  }

  if (out_found != NULL)
    *out_found = TRUE;

  {
    JSValue val = JS_GetProperty (ctx, obj, atom);
    JS_FreeAtom (ctx, atom);
    return val;
  }
}

static JSValue
find_iface_handlers (JSContext * ctx,
                     JSValueConst root,
                     const gchar * iface)
{
  gboolean found = FALSE;
  JSValue sub = dbus_get_handler_property (ctx, root, iface, &found);
  if (JS_IsException (sub))
    return JS_EXCEPTION;
  if (found && JS_IsObject (sub))
    return sub;
  JS_FreeValue (ctx, sub);
  return JS_DupValue (ctx, root);
}

static void
on_dbus_method_call (GDBusConnection * conn,
                     const gchar * sender,
                     const gchar * path,
                     const gchar * iface,
                     const gchar * method,
                     GVariant * params,
                     GDBusMethodInvocation * inv,
                     gpointer user_data)
{
  GumQuickDBusExport * ex = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  JSClassID async_box_class;
  const GDBusMethodInfo * minfo;
  GumQuickScope scope;
  GumQuickDBusInvocationContext inv_ctx;
  const GumQuickDBusInvocationContext * prev_inv;
  JSValue cont = JS_UNDEFINED, methods = JS_UNDEFINED, fn = JS_UNDEFINED;
  JSValue ret = JS_UNDEFINED, then_fn = JS_UNDEFINED;
  gboolean has_methods = FALSE, has_fn = FALSE;
  gsize n_args;
  JSValue * argv;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
    _gum_quick_dbus_slot_unref (ex);
    return;
  }

  core = parent->core;
  async_box_class = parent->async_inv_box_class;
  minfo = g_dbus_method_invocation_get_method_info (inv);
  _gum_quick_scope_enter (&scope, core);

  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    _gum_quick_scope_leave (&scope);
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Unloaded", "Script unloaded");
    _gum_quick_dbus_slot_unref (ex);
    return;
  }

  ctx = core->ctx;
  inv_ctx.sender = sender;
  inv_ctx.path = path;
  inv_ctx.iface = iface;
  inv_ctx.member = method;
  prev_inv = parent->current_invocation;
  parent->current_invocation = &inv_ctx;

  cont = find_iface_handlers (ctx, ex->handlers, iface);
  if (JS_IsException (cont))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error resolving interface handlers",
        &err_name, &msg);
    g_dbus_method_invocation_return_dbus_error (inv, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto out;
  }

  methods = dbus_get_handler_property (ctx, cont, "methods", &has_methods);
  if (JS_IsException (methods))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error reading methods table",
        &err_name, &msg);
    g_dbus_method_invocation_return_dbus_error (inv, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto out;
  }

  fn = (has_methods && JS_IsObject (methods))
      ? dbus_get_handler_property (ctx, methods, method, &has_fn)
      : dbus_get_handler_property (ctx, cont, method, &has_fn);
  JS_FreeValue (ctx, methods);
  methods = JS_UNDEFINED;
  if (JS_IsException (fn))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error resolving method handler",
        &err_name, &msg);
    g_dbus_method_invocation_return_dbus_error (inv, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto out;
  }

  if (!has_fn || !JS_IsFunction (ctx, fn))
  {
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.freedesktop.DBus.Error.UnknownMethod", "Method not implemented");
    goto out;
  }

  n_args = (params != NULL) ? g_variant_n_children (params) : 0;
  argv = (n_args > 0) ? g_new0 (JSValue, n_args) : NULL;
  for (gsize i = 0; i < n_args; i++)
  {
    GVariant * c = g_variant_get_child_value (params, i);
    argv[i] = gum_quick_variant_to_js (ctx, c);
    g_variant_unref (c);
    if (JS_IsException (argv[i]))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Failed to unmarshal D-Bus arguments");
      for (gsize j = 0; j < i; j++)
        JS_FreeValue (ctx, argv[j]);
      g_free (argv);
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Failed", msg);
      g_free (msg);
      goto out;
    }
  }

  ret = JS_Call (ctx, fn, cont, (int) n_args, (JSValueConst *) argv);
  for (gsize i = 0; i < n_args; i++)
    JS_FreeValue (ctx, argv[i]);
  g_free (argv);

  if (JS_IsException (ret))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error", &err_name, &msg);
    g_dbus_method_invocation_return_dbus_error (inv, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto out;
  }

  then_fn = JS_IsObject (ret) ? JS_GetPropertyStr (ctx, ret, "then")
                              : JS_UNDEFINED;
  if (JS_IsException (then_fn))
  {
    gchar * msg = dbus_take_js_exception_message (ctx, "Error reading .then");
    g_dbus_method_invocation_return_dbus_error (inv,
        "org.gumqjs.Error.Failed", msg);
    g_free (msg);
    goto out;
  }
  if (JS_IsFunction (ctx, then_fn))
  {
    JSValue box = JS_NewObjectClass (ctx, async_box_class);
    JSValue on_ok = JS_UNDEFINED;
    JSValue on_err = JS_UNDEFINED;
    GumQuickDBusAsyncInv * ai;

    if (JS_IsException (box))
    {
      gchar * msg = dbus_take_js_exception_message (ctx, "Out of memory");
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.gumqjs.Error.Failed", msg);
      g_free (msg);
      goto out;
    }

    ai = g_new0 (GumQuickDBusAsyncInv, 1);
    ai->module = parent;
    ai->invocation = g_object_ref (inv);
    JS_SetOpaque (box, ai);
    if (parent->pending_invocations != NULL)
      g_hash_table_add (parent->pending_invocations, ai);

    on_ok = JS_NewCFunctionData (ctx, on_exported_promise_settled,
        1, 0, 1, &box);
    on_err = JS_NewCFunctionData (ctx, on_exported_promise_settled,
        1, 1, 1, &box);
    if (JS_IsException (on_ok) || JS_IsException (on_err))
    {
      gchar * msg = dbus_take_js_exception_message (ctx, "Out of memory");
      GumQuickDBusAsyncInv * cur = JS_GetOpaque (box, async_box_class);
      if (cur != NULL && !cur->done)
      {
        cur->done = TRUE;
        if (cur->module != NULL && cur->module->pending_invocations != NULL)
          g_hash_table_remove (cur->module->pending_invocations, cur);
        cur->module = NULL;
        g_dbus_method_invocation_return_dbus_error (cur->invocation,
            "org.gumqjs.Error.Failed", msg);
        g_clear_object (&cur->invocation);
      }
      g_free (msg);
    }
    else
    {
      JSValue targs[2] = { on_ok, on_err };
      JSValue chained = JS_Call (ctx, then_fn, ret, 2, targs);
      if (JS_IsException (chained))
      {
        gchar * msg = dbus_take_js_exception_message (ctx,
            "Error attaching .then");
        /* Re-fetch opaque: synchronous settle inside .then() may have already freed ai. */
        GumQuickDBusAsyncInv * cur = JS_GetOpaque (box, async_box_class);
        if (cur != NULL && !cur->done)
        {
          cur->done = TRUE;
          if (cur->module != NULL && cur->module->pending_invocations != NULL)
            g_hash_table_remove (cur->module->pending_invocations, cur);
          cur->module = NULL;
          g_dbus_method_invocation_return_dbus_error (cur->invocation,
              "org.gumqjs.Error.Failed", msg);
          g_clear_object (&cur->invocation);
        }
        g_free (msg);
      }
      JS_FreeValue (ctx, chained);
    }
    JS_FreeValue (ctx, on_ok);
    JS_FreeValue (ctx, on_err);
    JS_FreeValue (ctx, box);
    goto out;
  }

  complete_dbus_reply (ctx, core, inv, minfo, ret);

out:
  parent->current_invocation = prev_inv;
  JS_FreeValue (ctx, then_fn);
  JS_FreeValue (ctx, ret);
  JS_FreeValue (ctx, fn);
  JS_FreeValue (ctx, methods);
  JS_FreeValue (ctx, cont);
  _gum_quick_scope_leave (&scope);
  _gum_quick_dbus_slot_unref (ex);
}

static GVariant *
on_dbus_get_property (GDBusConnection * conn,
                      const gchar * sender,
                      const gchar * path,
                      const gchar * iface,
                      const gchar * prop,
                      GError ** error,
                      gpointer user_data)
{
  GumQuickDBusExport * ex = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  GDBusInterfaceInfo * ii;
  const GDBusPropertyInfo * pi;
  GumQuickScope scope;
  GumQuickDBusInvocationContext inv_ctx;
  const GumQuickDBusInvocationContext * prev_inv;
  JSValue cont = JS_UNDEFINED, props = JS_UNDEFINED, val = JS_UNDEFINED;
  gboolean found = FALSE;
  gboolean write_only = FALSE;
  gboolean has_props = FALSE;
  GVariant * res = NULL;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_dbus_slot_unref (ex);
    return NULL;
  }

  ii = g_dbus_node_info_lookup_interface (ex->node, iface);
  pi = (ii != NULL) ? g_dbus_interface_info_lookup_property (ii, prop) : NULL;
  if (pi != NULL && (pi->flags & G_DBUS_PROPERTY_INFO_FLAGS_READABLE) == 0)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Property '%s' is not readable", prop);
    _gum_quick_dbus_slot_unref (ex);
    return NULL;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_scope_leave (&scope);
    _gum_quick_dbus_slot_unref (ex);
    return NULL;
  }

  ctx = core->ctx;
  inv_ctx.sender = sender;
  inv_ctx.path = path;
  inv_ctx.iface = iface;
  inv_ctx.member = prop;
  prev_inv = parent->current_invocation;
  parent->current_invocation = &inv_ctx;

  cont = find_iface_handlers (ctx, ex->handlers, iface);
  if (JS_IsException (cont))
  {
    found = TRUE;
    val = JS_EXCEPTION;
    goto handle_result;
  }

  props = dbus_get_handler_property (ctx, cont, "properties", &has_props);
  if (JS_IsException (props))
  {
    found = TRUE;
    val = JS_EXCEPTION;
    goto handle_result;
  }

  if (has_props && JS_IsObject (props))
  {
    gboolean has_entry = FALSE;
    JSValue entry = dbus_get_handler_property (ctx, props, prop, &has_entry);
    if (JS_IsException (entry))
    {
      found = TRUE;
      val = JS_EXCEPTION;
    }
    else if (has_entry && !JS_IsUndefined (entry))
    {
      found = TRUE;
      if (JS_IsObject (entry))
      {
        gboolean has_get = FALSE;
        JSValue getter = dbus_get_handler_property (ctx, entry, "get", &has_get);
        if (JS_IsException (getter))
        {
          val = JS_EXCEPTION;
        }
        else if (has_get && JS_IsFunction (ctx, getter))
        {
          val = JS_Call (ctx, getter, cont, 0, NULL);
        }
        else
        {
          gboolean has_set = FALSE;
          JSValue setter = dbus_get_handler_property (ctx, entry, "set",
              &has_set);
          if (JS_IsException (setter))
            val = JS_EXCEPTION;
          else if (has_set && JS_IsFunction (ctx, setter))
            write_only = TRUE;
          else
            val = JS_DupValue (ctx, entry);
          JS_FreeValue (ctx, setter);
        }
        JS_FreeValue (ctx, getter);
      }
      else
      {
        val = JS_DupValue (ctx, entry);
      }
    }
    JS_FreeValue (ctx, entry);
  }

handle_result:
  parent->current_invocation = prev_inv;
  JS_FreeValue (ctx, props);
  JS_FreeValue (ctx, cont);

  if (!found)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
        "Property '%s' not implemented", prop);
  }
  else if (write_only)
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Property '%s' is write-only", prop);
  }
  else if (JS_IsException (val))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Property getter threw", &err_name, &msg);
    dbus_set_property_gerror (error, err_name, msg);
    g_free (err_name);
    g_free (msg);
  }
  else
  {
    GError * marshal_err = NULL;
    res = _gum_quick_js_to_variant_typed (ctx, val,
        pi ? G_VARIANT_TYPE (pi->signature) : G_VARIANT_TYPE_VARIANT,
        core, &marshal_err);
    JS_FreeValue (ctx, val);
    if (marshal_err != NULL)
    {
      gchar * msg = _gum_quick_dbus_sanitize_utf8_message (marshal_err->message,
          marshal_err->message != NULL ? strlen (marshal_err->message) : 0,
          "Marshal error");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
      g_error_free (marshal_err);
    }
    else if (res != NULL && !_gum_quick_variant_is_dbus_compatible (res, FALSE))
    {
      g_clear_pointer (&res, g_variant_unref);
      g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
          "D-Bus property contains a GVariant type unsupported by the D-Bus wire protocol");
    }
  }
  _gum_quick_scope_leave (&scope);
  _gum_quick_dbus_slot_unref (ex);
  return res;
}

static gboolean
on_dbus_set_property (GDBusConnection * conn,
                      const gchar * sender,
                      const gchar * path,
                      const gchar * iface,
                      const gchar * prop,
                      GVariant * value,
                      GError ** error,
                      gpointer user_data)
{
  GumQuickDBusExport * ex = _gum_quick_dbus_slot_ref (user_data);
  GumQuickDBus * parent;
  GumQuickCore * core;
  JSContext * ctx;
  GumQuickScope scope;
  GumQuickDBusInvocationContext inv_ctx;
  const GumQuickDBusInvocationContext * prev_inv;
  JSValue cont = JS_UNDEFINED, props = JS_UNDEFINED;
  JSValue entry = JS_UNDEFINED, setter = JS_UNDEFINED;
  gboolean has_props = FALSE, has_entry = FALSE, has_set = FALSE;
  gboolean ok = FALSE;

  (void) conn;
  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_dbus_slot_unref (ex);
    return FALSE;
  }

  core = parent->core;
  _gum_quick_scope_enter (&scope, core);
  if (!_gum_quick_dbus_slot_is_live (&ex->base, &parent))
  {
    g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
        "Script unloaded");
    _gum_quick_scope_leave (&scope);
    _gum_quick_dbus_slot_unref (ex);
    return FALSE;
  }

  ctx = core->ctx;
  inv_ctx.sender = sender;
  inv_ctx.path = path;
  inv_ctx.iface = iface;
  inv_ctx.member = prop;
  prev_inv = parent->current_invocation;
  parent->current_invocation = &inv_ctx;

  cont = find_iface_handlers (ctx, ex->handlers, iface);
  if (JS_IsException (cont))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error resolving interface handlers",
        &err_name, &msg);
    dbus_set_property_gerror (error, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto done;
  }

  props = dbus_get_handler_property (ctx, cont, "properties", &has_props);
  if (JS_IsException (props))
  {
    gchar * err_name = NULL, * msg = NULL;
    dbus_take_js_exception (ctx, "Error reading properties", &err_name, &msg);
    dbus_set_property_gerror (error, err_name, msg);
    g_free (err_name);
    g_free (msg);
    goto done;
  }
  if (has_props && JS_IsObject (props))
  {
    entry = dbus_get_handler_property (ctx, props, prop, &has_entry);
    if (JS_IsException (entry))
    {
      gchar * err_name = NULL, * msg = NULL;
      dbus_take_js_exception (ctx, "Error reading property descriptor",
          &err_name, &msg);
      dbus_set_property_gerror (error, err_name, msg);
      g_free (err_name);
      g_free (msg);
      goto done;
    }
  }
  if (has_entry && JS_IsObject (entry))
  {
    setter = dbus_get_handler_property (ctx, entry, "set", &has_set);
    if (JS_IsException (setter))
    {
      gchar * err_name = NULL, * msg = NULL;
      dbus_take_js_exception (ctx, "Error reading property setter",
          &err_name, &msg);
      dbus_set_property_gerror (error, err_name, msg);
      g_free (err_name);
      g_free (msg);
      goto done;
    }
  }
  if (has_set && JS_IsFunction (ctx, setter))
  {
    JSValue arg = gum_quick_variant_to_js (ctx, value);
    if (JS_IsException (arg))
    {
      gchar * msg = dbus_take_js_exception_message (ctx,
          "Failed to unmarshal D-Bus property value");
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", msg);
      g_free (msg);
    }
    else
    {
      JSValue ret = JS_Call (ctx, setter, cont, 1, &arg);
      JS_FreeValue (ctx, arg);
      if (JS_IsException (ret))
      {
        gchar * err_name = NULL, * msg = NULL;
        dbus_take_js_exception (ctx, "Property setter threw", &err_name, &msg);
        dbus_set_property_gerror (error, err_name, msg);
        g_free (err_name);
        g_free (msg);
      }
      else
      {
        JS_FreeValue (ctx, ret);
        ok = TRUE;
      }
    }
  }
  else
  {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY,
        "Property '%s' is not writable", prop);
  }

done:
  parent->current_invocation = prev_inv;
  JS_FreeValue (ctx, setter);
  JS_FreeValue (ctx, entry);
  JS_FreeValue (ctx, props);
  JS_FreeValue (ctx, cont);
  _gum_quick_scope_leave (&scope);
  _gum_quick_dbus_slot_unref (ex);
  return ok;
}

/* ---- Introspection XML validation & object registration ---- */

static gboolean
gum_dbus_validate_args (GDBusArgInfo * const * arg_list,
                        const gchar * kind,
                        GError ** error)
{
  if (arg_list == NULL)
    return TRUE;
  for (int i = 0; arg_list[i] != NULL; i++)
  {
    if (!_gum_quick_dbus_is_valid_single_signature (arg_list[i]->signature))
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus %s argument signature '%s'",
          kind, arg_list[i]->signature ? arg_list[i]->signature : "");
      return FALSE;
    }
  }
  return TRUE;
}

static gboolean
gum_dbus_validate_node_info (const GDBusNodeInfo * node,
                             GError ** error)
{
  if (node->interfaces == NULL || node->interfaces[0] == NULL)
  {
    g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
        "XML defines no interfaces");
    return FALSE;
  }

  for (int i = 0; node->interfaces[i] != NULL; i++)
  {
    const GDBusInterfaceInfo * iface = node->interfaces[i];

    if (iface->name == NULL || !g_dbus_is_interface_name (iface->name))
    {
      g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
          "invalid D-Bus interface name '%s'", iface->name ? iface->name : "");
      return FALSE;
    }

    if (iface->methods != NULL)
    {
      for (int m = 0; iface->methods[m] != NULL; m++)
      {
        const GDBusMethodInfo * mi = iface->methods[m];
        if (mi->name == NULL || !g_dbus_is_member_name (mi->name))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus method name '%s'", mi->name ? mi->name : "");
          return FALSE;
        }
        if (!gum_dbus_validate_args (mi->in_args, "in", error) ||
            !gum_dbus_validate_args (mi->out_args, "out", error))
          return FALSE;
      }
    }

    if (iface->signals != NULL)
    {
      for (int s = 0; iface->signals[s] != NULL; s++)
      {
        const GDBusSignalInfo * si = iface->signals[s];
        if (si->name == NULL || !g_dbus_is_member_name (si->name))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus signal name '%s'", si->name ? si->name : "");
          return FALSE;
        }
        if (!gum_dbus_validate_args (si->args, "signal", error))
          return FALSE;
      }
    }

    if (iface->properties != NULL)
    {
      for (int p = 0; iface->properties[p] != NULL; p++)
      {
        const GDBusPropertyInfo * pi = iface->properties[p];
        if (pi->name == NULL || pi->name[0] == '\0')
        {
          g_set_error_literal (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid empty D-Bus property name");
          return FALSE;
        }
        if (!_gum_quick_dbus_is_valid_single_signature (pi->signature))
        {
          g_set_error (error, GUM_ERROR, GUM_ERROR_INVALID_ARGUMENT,
              "invalid D-Bus property signature '%s'",
              pi->signature ? pi->signature : "");
          return FALSE;
        }
      }
    }
  }

  return TRUE;
}

static const GDBusInterfaceVTable gum_quick_dbus_vtable =
{
  .method_call = on_dbus_method_call,
  .get_property = on_dbus_get_property,
  .set_property = on_dbus_set_property,
};

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_export_object)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  const gchar * path, * xml;
  JSValue handlers;
  GError * error = NULL;
  GDBusNodeInfo * node;
  GumQuickDBusExport * ex;
  gboolean reg_ok = TRUE;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "ssO", &path, &xml, &handlers))
    return JS_EXCEPTION;
  if (!g_variant_is_object_path (path))
    return _gum_quick_throw (ctx, "invalid D-Bus object path '%s'", path);
  if (parent->flushing)
    return _gum_quick_throw_literal (ctx, "script is unloading");

  node = g_dbus_node_info_new_for_xml (xml, &error);
  if (node == NULL)
    return _gum_quick_throw_error (ctx, &error);

  if (!gum_dbus_validate_node_info (node, &error))
  {
    g_dbus_node_info_unref (node);
    return _gum_quick_throw_error (ctx, &error);
  }

  ex = g_new0 (GumQuickDBusExport, 1);
  _gum_quick_dbus_slot_init (&ex->base, parent, conn, dbus_export_detach_impl,
      dbus_export_free_impl);
  ex->node = node;
  ex->reg_ids = g_array_new (FALSE, FALSE, sizeof (guint));
  ex->handlers = JS_DupValue (ctx, handlers);

  GUM_DBUS_WITH_JS_MAIN_CONTEXT (core, {
    for (int i = 0; node->interfaces[i] != NULL; i++)
    {
      guint rid = g_dbus_connection_register_object (ex->base.conn, path,
          node->interfaces[i], &gum_quick_dbus_vtable,
          _gum_quick_dbus_slot_ref (ex), _gum_quick_dbus_slot_unref, &error);
      if (rid == 0)
      {
        _gum_quick_dbus_slot_unref (ex);
        reg_ok = FALSE;
        break;
      }
      g_array_append_val (ex->reg_ids, rid);
    }
  });

  if (!reg_ok)
  {
    _gum_quick_dbus_slot_detach (ex);
    if (error != NULL)
      return _gum_quick_throw_error (ctx, &error);
    return _gum_quick_throw_literal (ctx, "failed to register D-Bus object");
  }

  do
  {
    ex->export_id = ++parent->next_export_id;
  }
  while (ex->export_id == 0 ||
      g_hash_table_contains (parent->exports, GUINT_TO_POINTER (ex->export_id)));

  g_hash_table_insert (parent->exports, GUINT_TO_POINTER (ex->export_id), ex);
  return JS_NewUint32 (ctx, ex->export_id);
}

GUMJS_DEFINE_FUNCTION (gumjs_dbus_connection_unexport_object)
{
  GumQuickDBus * parent = _gum_quick_dbus_get_parent_module (core);
  GDBusConnection * conn;
  guint export_id;
  GumQuickDBusExport * ex;

  if (!_gum_quick_dbus_connection_get (ctx, this_val, core, &conn))
    return JS_EXCEPTION;
  if (!_gum_quick_args_parse (args, "u", &export_id))
    return JS_EXCEPTION;

  ex = g_hash_table_lookup (parent->exports, GUINT_TO_POINTER (export_id));
  if (ex != NULL && ex->base.conn == conn)
  {
    g_hash_table_remove (parent->exports, GUINT_TO_POINTER (export_id));
    return JS_TRUE;
  }
  return JS_FALSE;
}
