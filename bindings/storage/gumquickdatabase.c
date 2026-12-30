/*
 * Copyright (C) 2020-2021 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickdatabase.h"

#include "gumquickmacros.h"
#include "gumquickresource.h"

#include <string.h>

#define GUM_SQLITE_ALLOWED_OPEN_FLAGS \
    (SQLITE_OPEN_READONLY | SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)

typedef struct _GumDatabase GumDatabase;
typedef struct _GumStatement GumStatement;
typedef guint GumStorage;

struct _GumDatabase
{
  sqlite3 * handle;
  gchar * path;
  GumStorage storage;
  GumQuickDatabase * parent;
};

struct _GumStatement
{
  sqlite3_stmt * handle;
  GumDatabase * db; /* non-owning: stmt GumQuickResource owns a C ref on parent db resource */
};

enum _GumStorage
{
  GUM_STORAGE_FILESYSTEM,
  GUM_STORAGE_MEMORY
};

GUMJS_DECLARE_FUNCTION (gumjs_database_open)
GUMJS_DECLARE_FUNCTION (gumjs_database_open_inline)

static gboolean gum_database_get_resource (JSContext * ctx, JSValueConst val,
    GumQuickCore * core, gboolean require_open, GumQuickResource ** out_res,
    GumDatabase ** out_db);
GUMJS_DECLARE_CONSTRUCTOR (gumjs_database_construct)
GUMJS_DECLARE_FUNCTION (gumjs_database_close)
GUMJS_DECLARE_FUNCTION (gumjs_database_busy_timeout)
GUMJS_DECLARE_FUNCTION (gumjs_database_exec)
GUMJS_DECLARE_FUNCTION (gumjs_database_prepare)
GUMJS_DECLARE_FUNCTION (gumjs_database_dump)

static JSValue gum_database_new (JSContext * ctx, GumQuickCore * core,
    sqlite3 * handle, const gchar * path, GumStorage storage,
    GumQuickDatabase * parent);
static gboolean gum_database_close_sync (gpointer handle, GError ** error);
static void gum_database_destroy (gpointer handle);

GUMJS_DECLARE_GETTER (gumjs_statement_get_column_names)
GUMJS_DECLARE_GETTER (gumjs_statement_get_column_types)
GUMJS_DECLARE_GETTER (gumjs_statement_get_declared_types)
GUMJS_DECLARE_GETTER (gumjs_statement_get_params_count)
GUMJS_DECLARE_FUNCTION (gumjs_statement_bind_integer)
GUMJS_DECLARE_FUNCTION (gumjs_statement_bind_float)
GUMJS_DECLARE_FUNCTION (gumjs_statement_bind_text)
GUMJS_DECLARE_FUNCTION (gumjs_statement_bind_blob)
GUMJS_DECLARE_FUNCTION (gumjs_statement_bind_null)
GUMJS_DECLARE_FUNCTION (gumjs_statement_step)
GUMJS_DECLARE_FUNCTION (gumjs_statement_reset)
GUMJS_DECLARE_FUNCTION (gumjs_statement_close)

static JSValue gum_statement_new (JSContext * ctx, GumQuickCore * core,
    sqlite3_stmt * handle, GumQuickResource * db_res, GumQuickDatabase * parent);
static gboolean gum_statement_close_sync (gpointer handle, GError ** error);
static void gum_statement_destroy (gpointer handle);

static JSValue gum_parse_row (JSContext * ctx, sqlite3_stmt * statement);
static JSValue gum_parse_column (JSContext * ctx, sqlite3_stmt * statement,
    guint index);
static const char * gum_column_type_to_string (int type);

static const GumQuickResourceOps gum_database_resource_ops =
{
  .close_sync = gum_database_close_sync,
  .destroy = gum_database_destroy,
};

static const GumQuickResourceOps gum_statement_resource_ops =
{
  .close_sync = gum_statement_close_sync,
  .destroy = gum_statement_destroy,
};

static const JSClassDef gumjs_database_def =
{
  .class_name = "SqliteDatabase",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_database_module_entries[] =
{
  JS_CFUNC_DEF ("_open", 2, gumjs_database_open),
  JS_CFUNC_DEF ("openInline", 1, gumjs_database_open_inline),
};

static const JSCFunctionListEntry gumjs_database_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_database_close),
  JS_ALIAS_DEF ("[Symbol.dispose]", "close"),
  JS_CFUNC_DEF ("busyTimeout", 1, gumjs_database_busy_timeout),
  JS_CFUNC_DEF ("exec", 1, gumjs_database_exec),
  JS_CFUNC_DEF ("prepare", 1, gumjs_database_prepare),
  JS_CFUNC_DEF ("dump", 0, gumjs_database_dump),
};

static const JSClassDef gumjs_statement_def =
{
  .class_name = "SqliteStatement",
  .finalizer = gum_quick_resource_finalizer,
};

static const JSCFunctionListEntry gumjs_statement_entries[] =
{
  JS_CGETSET_DEF ("columnNames", gumjs_statement_get_column_names, NULL),
  JS_CGETSET_DEF ("columnTypes", gumjs_statement_get_column_types, NULL),
  JS_CGETSET_DEF ("declaredTypes", gumjs_statement_get_declared_types, NULL),
  JS_CGETSET_DEF ("paramsCount", gumjs_statement_get_params_count, NULL),
  JS_CFUNC_DEF ("bindInteger", 2, gumjs_statement_bind_integer),
  JS_CFUNC_DEF ("bindFloat", 2, gumjs_statement_bind_float),
  JS_CFUNC_DEF ("bindText", 2, gumjs_statement_bind_text),
  JS_CFUNC_DEF ("bindBlob", 2, gumjs_statement_bind_blob),
  JS_CFUNC_DEF ("bindNull", 1, gumjs_statement_bind_null),
  JS_CFUNC_DEF ("step", 0, gumjs_statement_step),
  JS_CFUNC_DEF ("reset", 0, gumjs_statement_reset),
  JS_CFUNC_DEF ("close", 0, gumjs_statement_close),
  JS_ALIAS_DEF ("[Symbol.dispose]", "close"),
};

void
_gum_quick_database_init (GumQuickDatabase * self,
                          JSValue ns,
                          GumQuickCore * core)
{
  JSContext * ctx = core->ctx;
  JSValue proto, ctor;

  self->core = core;

  _gum_quick_core_store_module_data (core, "database", self);

  _gum_quick_create_class (ctx, &gumjs_database_def, core,
      &self->database_class, &proto);
  ctor = JS_NewCFunction2 (ctx, gumjs_database_construct,
      gumjs_database_def.class_name, 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor (ctx, ctor, proto);
  JS_SetPropertyFunctionList (ctx, ctor, gumjs_database_module_entries,
      G_N_ELEMENTS (gumjs_database_module_entries));
  JS_SetPropertyFunctionList (ctx, proto, gumjs_database_entries,
      G_N_ELEMENTS (gumjs_database_entries));
  JS_DefinePropertyValueStr (ctx, ns, gumjs_database_def.class_name, ctor,
      JS_PROP_C_W_E);

  _gum_quick_create_class (ctx, &gumjs_statement_def, core,
      &self->statement_class, &proto);
  JS_SetPropertyFunctionList (ctx, proto, gumjs_statement_entries,
      G_N_ELEMENTS (gumjs_statement_entries));

  self->memory_vfs = gum_memory_vfs_new ();
  if (sqlite3_vfs_register (&self->memory_vfs->vfs, FALSE) != SQLITE_OK)
    g_clear_pointer (&self->memory_vfs, gum_memory_vfs_free);
}

void
_gum_quick_database_dispose (GumQuickDatabase * self)
{
  (void) self;
}

void
_gum_quick_database_finalize (GumQuickDatabase * self)
{
  if (self->memory_vfs != NULL)
  {
    sqlite3_vfs_unregister (&self->memory_vfs->vfs);
    g_clear_pointer (&self->memory_vfs, gum_memory_vfs_free);
  }
}

static GumQuickDatabase *
gumjs_get_parent_module (GumQuickCore * core)
{
  return _gum_quick_core_load_module_data (core, "database");
}

GUMJS_DEFINE_FUNCTION (gumjs_database_open)
{
  GumQuickDatabase * self;
  const gchar * path;
  gint flags;
  gint rw_bits;
  sqlite3 * handle = NULL;
  gint status;

  self = gumjs_get_parent_module (core);

  if (!_gum_quick_args_parse (args, "si", &path, &flags))
    return JS_EXCEPTION;

  /* Strictly whitelist open flags: block SQLITE_OPEN_URI (cross-VM VFS access)
   * and SQLITE_OPEN_MEMORY or unknown flag bits. */
  if ((flags & ~GUM_SQLITE_ALLOWED_OPEN_FLAGS) != 0)
    return _gum_quick_throw_literal (ctx, "unsupported SQLite open flags");

  rw_bits = flags & (SQLITE_OPEN_READONLY | SQLITE_OPEN_READWRITE);
  if (rw_bits == 0 ||
      rw_bits == (SQLITE_OPEN_READONLY | SQLITE_OPEN_READWRITE) ||
      ((flags & SQLITE_OPEN_CREATE) != 0 &&
          (flags & SQLITE_OPEN_READWRITE) == 0))
    return _gum_quick_throw_literal (ctx, "invalid SQLite open flags combination");

  status = sqlite3_open_v2 (path, &handle, flags | SQLITE_OPEN_NOMUTEX, NULL);
  if (status != SQLITE_OK)
    goto invalid_database;

  return gum_database_new (ctx, core, handle, path, GUM_STORAGE_FILESYSTEM,
      self);

invalid_database:
  {
    gchar * msg = g_strdup (handle != NULL
        ? sqlite3_errmsg (handle)
        : sqlite3_errstr (status));
    sqlite3_close_v2 (handle);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_database_open_inline)
{
  GumQuickDatabase * self;
  const gchar * encoded_contents;
  gpointer contents;
  gsize size;
  gboolean valid;
  gchar * path;
  sqlite3 * handle = NULL;
  gint status;
  JSValue result;

  self = gumjs_get_parent_module (core);

  if (!_gum_quick_args_parse (args, "s", &encoded_contents))
    return JS_EXCEPTION;
  if (self->memory_vfs == NULL)
    return _gum_quick_throw_literal (ctx, "in-memory SQLite VFS unavailable");

  valid =
      gum_memory_vfs_contents_from_string (encoded_contents, &contents, &size);
  if (!valid)
    return _gum_quick_throw_literal (ctx, "invalid data");

  path = gum_memory_vfs_add_file (self->memory_vfs, contents, size);

  status = sqlite3_open_v2 (path, &handle,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, self->memory_vfs->name);
  if (status != SQLITE_OK)
    goto invalid_database;

  result = gum_database_new (ctx, core, handle, path, GUM_STORAGE_MEMORY, self);
  g_free (path);
  return result;

invalid_database:
  {
    gchar * msg = g_strdup (handle != NULL
        ? sqlite3_errmsg (handle)
        : sqlite3_errstr (status));
    sqlite3_close_v2 (handle);
    gum_memory_vfs_remove_file (self->memory_vfs, path);
    g_free (path);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }
}

static gboolean
gum_database_get_resource (JSContext * ctx,
                           JSValueConst val,
                           GumQuickCore * core,
                           gboolean require_open,
                           GumQuickResource ** out_res,
                           GumDatabase ** out_db)
{
  GumQuickResource * res = NULL;
  GumDatabase * db = NULL;

  if (!_gum_quick_resource_unwrap (ctx, val,
      gumjs_get_parent_module (core)->database_class, core, FALSE,
      &res, (gpointer *) &db))
    return FALSE;

  if (require_open && (!gum_quick_resource_is_open (res) || db->handle == NULL))
  {
    _gum_quick_throw_literal (ctx, "database is closed");
    return FALSE;
  }

  if (out_res != NULL)
    *out_res = res;
  if (out_db != NULL)
    *out_db = db;
  return TRUE;
}

static gboolean
gum_database_get (JSContext * ctx,
                  JSValueConst val,
                  GumQuickCore * core,
                  GumDatabase ** database)
{
  return gum_database_get_resource (ctx, val, core, TRUE, NULL, database);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_database_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FUNCTION (gumjs_database_close)
{
  GumQuickResource * res;

  if (!gum_database_get_resource (ctx, this_val, core, FALSE, &res, NULL))
    return JS_EXCEPTION;

  gum_quick_resource_close_sync (res, NULL);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_database_busy_timeout)
{
  GumDatabase * self;
  gint ms;
  gint status;

  if (!gum_database_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "i", &ms))
    return JS_EXCEPTION;

  if (ms < 0)
    return JS_ThrowRangeError (ctx, "busyTimeout must be >= 0");

  status = sqlite3_busy_timeout (self->handle, ms);
  if (status != SQLITE_OK)
    return _gum_quick_throw_literal (ctx, sqlite3_errmsg (self->handle));

  return JS_DupValue (ctx, this_val);
}

GUMJS_DEFINE_FUNCTION (gumjs_database_exec)
{
  GumDatabase * self;
  const gchar * sql;
  gchar * error_message = NULL;
  gint status;

  if (!gum_database_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "s", &sql))
    return JS_EXCEPTION;

  status = sqlite3_exec (self->handle, sql, NULL, NULL, &error_message);
  if (status != SQLITE_OK)
  {
    const gchar * msg = (error_message != NULL)
        ? error_message
        : sqlite3_errstr (status);
    _gum_quick_throw_literal (ctx, msg);
    sqlite3_free (error_message);
    return JS_EXCEPTION;
  }

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_database_prepare)
{
  GumQuickResource * db_res;
  GumDatabase * self;
  JSValue sql_val;
  const char * sql;
  size_t sql_len = 0;
  const char * tail = NULL;
  sqlite3_stmt * statement = NULL;
  gint status;

  if (!gum_database_get_resource (ctx, this_val, core, TRUE, &db_res, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "v", &sql_val))
    return JS_EXCEPTION;
  if (!JS_IsString (sql_val))
    return _gum_quick_throw_literal (ctx, "expected a string");

  sql = JS_ToCStringLen (ctx, &sql_len, sql_val);
  if (sql == NULL)
    return JS_EXCEPTION;

  if (sql_len > (size_t) G_MAXINT || memchr (sql, '\0', sql_len) != NULL)
  {
    JS_FreeCString (ctx, sql);
    return _gum_quick_throw_literal (ctx, "invalid SQL statement");
  }

  status = sqlite3_prepare_v2 (self->handle, sql, (int) sql_len, &statement,
      &tail);
  if (statement == NULL)
  {
    JS_FreeCString (ctx, sql);
    if (status == SQLITE_OK)
      _gum_quick_throw_literal (ctx, "invalid statement");
    else
      _gum_quick_throw_literal (ctx, sqlite3_errmsg (self->handle));
    return JS_EXCEPTION;
  }

  /* Reject trailing multi-statement SQL instead of silently dropping it. */
  if (tail != NULL)
  {
    const char * end = sql + sql_len;
    const char * cur = tail;
    while (cur < end)
    {
      sqlite3_stmt * extra = NULL;
      const char * next_tail = NULL;
      gint extra_rc;

      while (cur < end && g_ascii_isspace ((guchar) *cur))
        cur++;
      if (cur >= end)
        break;

      extra_rc = sqlite3_prepare_v2 (self->handle, cur, (int) (end - cur),
          &extra, &next_tail);
      if (extra != NULL || extra_rc != SQLITE_OK)
      {
        g_clear_pointer (&extra, sqlite3_finalize);
        sqlite3_finalize (statement);
        JS_FreeCString (ctx, sql);
        return _gum_quick_throw_literal (ctx,
            "prepare() only accepts a single SQL statement");
      }
      if (next_tail == NULL || next_tail <= cur)
        break;
      cur = next_tail;
    }
  }

  JS_FreeCString (ctx, sql);

  return gum_statement_new (ctx, core, statement, db_res,
      gumjs_get_parent_module (core));
}

GUMJS_DEFINE_FUNCTION (gumjs_database_dump)
{
  JSValue result;
  GumDatabase * self;
  sqlite3 * mem_db = NULL;
  sqlite3_backup * backup = NULL;
  gint status, step_rc, finish_rc;
  sqlite3_int64 serialized_size = 0;
  unsigned char * serialized = NULL;
  gchar * data_str;

  if (!gum_database_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  /* Use SQLite's online backup API into a transient :memory: DB followed by
   * sqlite3_serialize() so WAL frames, rollback journals, and :memory: DBs all
   * produce a consistent single-file snapshot. */
  status = sqlite3_open_v2 (":memory:", &mem_db,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL);
  if (status != SQLITE_OK)
  {
    gchar * msg = g_strdup (mem_db != NULL
        ? sqlite3_errmsg (mem_db)
        : sqlite3_errstr (status));
    sqlite3_close_v2 (mem_db);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }

  backup = sqlite3_backup_init (mem_db, "main", self->handle, "main");
  if (backup == NULL)
  {
    gchar * msg = g_strdup (sqlite3_errmsg (mem_db));
    sqlite3_close_v2 (mem_db);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }

  step_rc = sqlite3_backup_step (backup, -1);
  finish_rc = sqlite3_backup_finish (backup);
  if (step_rc != SQLITE_DONE || finish_rc != SQLITE_OK)
  {
    gchar * msg = g_strdup (sqlite3_errmsg (mem_db));
    sqlite3_close_v2 (mem_db);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }

  /* Reset WAL format version bytes (header offsets 18/19: 2 -> 1) on the
   * self-contained backup snapshot so openInline() and non-SHM VFSes can open
   * images dumped from WAL-mode databases cleanly. */
  sqlite3_exec (mem_db, "PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);

  serialized = sqlite3_serialize (mem_db, "main", &serialized_size, 0);
  sqlite3_close_v2 (mem_db);

  if (serialized == NULL || serialized_size <= 0)
  {
    if (serialized != NULL)
      sqlite3_free (serialized);
    return _gum_quick_throw_literal (ctx, "cannot dump empty database");
  }

  if (serialized_size >= 20 && (serialized[18] == 2 || serialized[19] == 2))
  {
    serialized[18] = 1;
    serialized[19] = 1;
  }

  data_str = gum_memory_vfs_contents_to_string (serialized,
      (gsize) serialized_size);
  sqlite3_free (serialized);
  if (data_str == NULL)
    return _gum_quick_throw_literal (ctx, "failed to compress database");

  result = JS_NewString (ctx, data_str);
  g_free (data_str);

  return result;
}

static JSValue
gum_database_new (JSContext * ctx,
                  GumQuickCore * core,
                  sqlite3 * handle,
                  const gchar * path,
                  GumStorage storage,
                  GumQuickDatabase * parent)
{
  JSValue wrapper;
  GumDatabase * db;

  wrapper = JS_NewObjectClass (ctx, parent->database_class);
  if (JS_IsException (wrapper))
  {
    sqlite3_close_v2 (handle);
    if (storage == GUM_STORAGE_MEMORY && parent->memory_vfs != NULL)
      gum_memory_vfs_remove_file (parent->memory_vfs, path);
    return JS_EXCEPTION;
  }

  db = g_slice_new (GumDatabase);
  db->handle = handle;
  db->path = g_strdup (path);
  db->storage = storage;
  db->parent = parent;

  _gum_quick_resource_new (core, wrapper, db, &gum_database_resource_ops,
      NULL, GUM_QUICK_RESOURCE_FLAG_NONE);

  return wrapper;
}

static gboolean
gum_database_close_sync (gpointer handle,
                         GError ** error)
{
  GumDatabase * self = handle;
  (void) error;

  if (self->handle == NULL)
    return TRUE;

  sqlite3_close_v2 (self->handle);
  self->handle = NULL;

  if (self->storage == GUM_STORAGE_MEMORY && self->parent->memory_vfs != NULL)
  {
    gchar * journal_path = g_strconcat (self->path, "-journal", NULL);
    gum_memory_vfs_remove_file (self->parent->memory_vfs, journal_path);
    g_free (journal_path);
    gum_memory_vfs_remove_file (self->parent->memory_vfs, self->path);
  }

  return TRUE;
}

static void
gum_database_destroy (gpointer handle)
{
  GumDatabase * self = handle;
  g_free (self->path);
  g_slice_free (GumDatabase, self);
}

static gboolean
gum_statement_get (JSContext * ctx,
                   JSValueConst val,
                   GumQuickCore * core,
                   GumStatement ** statement)
{
  GumQuickResource * res = NULL;
  GumStatement * s = NULL;

  if (!_gum_quick_resource_unwrap (ctx, val,
      gumjs_get_parent_module (core)->statement_class, core, FALSE,
      &res, (gpointer *) &s))
    return FALSE;

  if (!gum_quick_resource_is_open (res) || s->handle == NULL)
  {
    _gum_quick_throw_literal (ctx, "statement is closed");
    return FALSE;
  }

  *statement = s;
  return TRUE;
}

static JSValue
gum_statement_throw_status (JSContext * ctx,
                            GumStatement * self,
                            gint status)
{
  const gchar * msg = (self->db != NULL && self->db->handle != NULL)
      ? sqlite3_errmsg (self->db->handle)
      : sqlite3_errstr (status);
  return _gum_quick_throw_literal (ctx, msg);
}

static gboolean
gum_statement_close_sync (gpointer handle,
                          GError ** error)
{
  GumStatement * s = handle;
  (void) error;
  g_clear_pointer (&s->handle, sqlite3_finalize);
  return TRUE;
}

static void
gum_statement_destroy (gpointer handle)
{
  GumStatement * s = handle;
  s->db = NULL;
  g_slice_free (GumStatement, s);
}

GUMJS_DEFINE_GETTER (gumjs_statement_get_column_names)
{
  GumStatement * self;
  JSValue result;
  gint num_columns, i;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  num_columns = sqlite3_column_count (self->handle);

  result = JS_NewArray (ctx);
  if (JS_IsException (result))
    return JS_EXCEPTION;

  for (i = 0; i != num_columns; i++)
  {
    const char * name = sqlite3_column_name (self->handle, i);
    JSValue val = JS_NewString (ctx, name != NULL ? name : "");
    if (JS_IsException (val) ||
        JS_DefinePropertyValueUint32 (ctx, result, (uint32_t) i, val,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, result);
      return JS_EXCEPTION;
    }
  }

  return result;
}

GUMJS_DEFINE_GETTER (gumjs_statement_get_column_types)
{
  GumStatement * self;
  JSValue result;
  gint num_columns, i;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  num_columns = sqlite3_column_count (self->handle);

  result = JS_NewArray (ctx);
  if (JS_IsException (result))
    return JS_EXCEPTION;

  for (i = 0; i != num_columns; i++)
  {
    JSValue val = JS_NewString (ctx,
        gum_column_type_to_string (sqlite3_column_type (self->handle, i)));
    if (JS_IsException (val) ||
        JS_DefinePropertyValueUint32 (ctx, result, (uint32_t) i, val,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, result);
      return JS_EXCEPTION;
    }
  }

  return result;
}

GUMJS_DEFINE_GETTER (gumjs_statement_get_declared_types)
{
  GumStatement * self;
  JSValue result;
  gint num_columns, i;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  num_columns = sqlite3_column_count (self->handle);

  result = JS_NewArray (ctx);
  if (JS_IsException (result))
    return JS_EXCEPTION;

  for (i = 0; i != num_columns; i++)
  {
    const char * decl_type = sqlite3_column_decltype (self->handle, i);
    JSValue val = (decl_type != NULL) ? JS_NewString (ctx, decl_type)
                                      : JS_NULL;
    if (JS_IsException (val) ||
        JS_DefinePropertyValueUint32 (ctx, result, (uint32_t) i, val,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, result);
      return JS_EXCEPTION;
    }
  }

  return result;
}

GUMJS_DEFINE_GETTER (gumjs_statement_get_params_count)
{
  GumStatement * self;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  return JS_NewInt32 (ctx, sqlite3_bind_parameter_count (self->handle));
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_bind_integer)
{
  GumStatement * self;
  gint index;
  gint64 value;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "iq", &index, &value))
    return JS_EXCEPTION;

  status = sqlite3_bind_int64 (self->handle, index, value);
  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_bind_float)
{
  GumStatement * self;
  gint index;
  gdouble value;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "in", &index, &value))
    return JS_EXCEPTION;

  status = sqlite3_bind_double (self->handle, index, value);
  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_bind_text)
{
  GumStatement * self;
  gint index;
  JSValue text_val;
  const char * value;
  size_t len = 0;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "iv", &index, &text_val))
    return JS_EXCEPTION;
  if (!JS_IsString (text_val))
    return _gum_quick_throw_literal (ctx, "expected a string");

  value = JS_ToCStringLen (ctx, &len, text_val);
  if (value == NULL)
    return JS_EXCEPTION;

  status = sqlite3_bind_text64 (self->handle, index, value, len,
      SQLITE_TRANSIENT, SQLITE_UTF8);
  JS_FreeCString (ctx, value);
  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_bind_blob)
{
  GumStatement * self;
  gint index;
  GBytes * bytes;
  gpointer data;
  gsize size;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "iB~", &index, &bytes))
    return JS_EXCEPTION;

  data = g_bytes_unref_to_data (_gum_quick_args_steal_bytes (args, bytes),
      &size);

  if (size == 0)
  {
    /* Passing NULL to sqlite3_bind_blob64 binds SQL NULL instead of empty X''. */
    g_free (data);
    status = sqlite3_bind_blob64 (self->handle, index, "", 0, SQLITE_STATIC);
  }
  else
  {
    status = sqlite3_bind_blob64 (self->handle, index, data, size, g_free);
  }

  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_bind_null)
{
  GumStatement * self;
  gint index, status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "i", &index))
    return JS_EXCEPTION;

  status = sqlite3_bind_null (self->handle, index);
  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_step)
{
  GumStatement * self;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  status = sqlite3_step (self->handle);

  switch (status)
  {
    case SQLITE_ROW:
      return gum_parse_row (ctx, self->handle);
    case SQLITE_DONE:
      /* Release read-marks / SHARED locks immediately upon completion. */
      sqlite3_reset (self->handle);
      return JS_NULL;
    default:
    {
      gchar * msg = g_strdup (
          (self->db != NULL && self->db->handle != NULL)
              ? sqlite3_errmsg (self->db->handle)
              : sqlite3_errstr (status));
      sqlite3_reset (self->handle);
      _gum_quick_throw_literal (ctx, msg);
      g_free (msg);
      return JS_EXCEPTION;
    }
  }
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_reset)
{
  GumStatement * self;
  gint status;

  if (!gum_statement_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  status = sqlite3_reset (self->handle);
  if (status != SQLITE_OK)
    return gum_statement_throw_status (ctx, self, status);

  return JS_UNDEFINED;
}

GUMJS_DEFINE_FUNCTION (gumjs_statement_close)
{
  GumQuickResource * res = NULL;

  if (!_gum_quick_resource_unwrap (ctx, this_val,
      gumjs_get_parent_module (core)->statement_class, core, FALSE,
      &res, NULL))
    return JS_EXCEPTION;

  gum_quick_resource_close_sync (res, NULL);

  return JS_UNDEFINED;
}

static JSValue
gum_statement_new (JSContext * ctx,
                   GumQuickCore * core,
                   sqlite3_stmt * handle,
                   GumQuickResource * db_res,
                   GumQuickDatabase * parent)
{
  JSValue wrapper = JS_NewObjectClass (ctx, parent->statement_class);
  GumStatement * stmt;

  if (JS_IsException (wrapper))
  {
    sqlite3_finalize (handle);
    return JS_EXCEPTION;
  }

  stmt = g_slice_new (GumStatement);
  stmt->handle = handle;
  stmt->db = gum_quick_resource_get_handle (db_res);

  _gum_quick_resource_new (core, wrapper, stmt, &gum_statement_resource_ops,
      db_res, GUM_QUICK_RESOURCE_FLAG_NONE);

  return wrapper;
}

static JSValue
gum_parse_row (JSContext * ctx,
               sqlite3_stmt * statement)
{
  JSValue row;
  gint num_columns, i;

  row = JS_NewArray (ctx);
  if (JS_IsException (row))
    return JS_EXCEPTION;

  num_columns = sqlite3_column_count (statement);

  for (i = 0; i != num_columns; i++)
  {
    JSValue col = gum_parse_column (ctx, statement, (guint) i);
    if (JS_IsException (col) ||
        JS_DefinePropertyValueUint32 (ctx, row, (uint32_t) i, col,
            JS_PROP_C_W_E) < 0)
    {
      JS_FreeValue (ctx, row);
      return JS_EXCEPTION;
    }
  }

  return row;
}

static JSValue
gum_parse_column (JSContext * ctx,
                  sqlite3_stmt * statement,
                  guint index)
{
  switch (sqlite3_column_type (statement, index))
  {
    case SQLITE_INTEGER:
    {
      sqlite3_int64 v = sqlite3_column_int64 (statement, index);
      if (v < -9007199254740991LL || v > 9007199254740991LL)
        return JS_NewBigInt64 (ctx, v);
      return JS_NewInt64 (ctx, v);
    }
    case SQLITE_FLOAT:
      return JS_NewFloat64 (ctx, sqlite3_column_double (statement, index));
    case SQLITE_TEXT:
    {
      const char * txt = (const char *) sqlite3_column_text (statement, index);
      int nbytes = sqlite3_column_bytes (statement, index);
      if (txt == NULL)
      {
        sqlite3 * db = sqlite3_db_handle (statement);
        if (db != NULL && sqlite3_errcode (db) == SQLITE_NOMEM)
          return JS_ThrowOutOfMemory (ctx);
        return JS_NewString (ctx, "");
      }
      return JS_NewStringLen (ctx, txt, (size_t) nbytes);
    }
    case SQLITE_BLOB:
    {
      const void * blob = sqlite3_column_blob (statement, index);
      int nbytes = sqlite3_column_bytes (statement, index);
      if (blob == NULL)
      {
        sqlite3 * db = sqlite3_db_handle (statement);
        if ((db != NULL && sqlite3_errcode (db) == SQLITE_NOMEM) || nbytes > 0)
          return JS_ThrowOutOfMemory (ctx);
        return JS_NewArrayBufferCopy (ctx, NULL, 0);
      }
      return JS_NewArrayBufferCopy (ctx, blob, (size_t) nbytes);
    }
    case SQLITE_NULL:
      return JS_NULL;
    default:
      g_assert_not_reached ();
  }
}

static const char *
gum_column_type_to_string (int type)
{
  switch (type)
  {
    case SQLITE_INTEGER: return "integer";
    case SQLITE_FLOAT:   return "float";
    case SQLITE_TEXT:    return "text";
    case SQLITE_BLOB:    return "blob";
    case SQLITE_NULL:    return "null";
    default:
      g_assert_not_reached ();
  }
}
