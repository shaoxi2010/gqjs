/*
 * Copyright (C) 2020-2021 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gumquickdatabase.h"

#include "gumquickmacros.h"

typedef struct _GumDatabase GumDatabase;
typedef struct _GumStatement GumStatement;
typedef guint GumStorage;

struct _GumDatabase
{
  gint ref_count;
  sqlite3 * handle;
  gchar * path;
  GumStorage storage;
  GumQuickDatabase * parent;
  GHashTable * statements;
};

struct _GumStatement
{
  sqlite3_stmt * handle;
  GumDatabase * db;
};

enum _GumStorage
{
  GUM_STORAGE_FILESYSTEM,
  GUM_STORAGE_MEMORY
};

GUMJS_DECLARE_FUNCTION (gumjs_database_open)
GUMJS_DECLARE_FUNCTION (gumjs_database_open_inline)

static gboolean gum_database_get_unchecked (JSContext * ctx, JSValueConst val,
    GumQuickCore * core, GumDatabase ** database);
GUMJS_DECLARE_CONSTRUCTOR (gumjs_database_construct)
GUMJS_DECLARE_FINALIZER (gumjs_database_finalize)
GUMJS_DECLARE_FUNCTION (gumjs_database_close)
GUMJS_DECLARE_FUNCTION (gumjs_database_exec)
GUMJS_DECLARE_FUNCTION (gumjs_database_prepare)
GUMJS_DECLARE_FUNCTION (gumjs_database_dump)

static JSValue gum_database_new (JSContext * ctx, sqlite3 * handle,
    const gchar * path, GumStorage storage, GumQuickDatabase * parent);
static GumDatabase * gum_database_ref (GumDatabase * self);
static void gum_database_unref (GumDatabase * self);
static void gum_database_close (GumDatabase * self);

GUMJS_DECLARE_FINALIZER (gumjs_statement_finalize)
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

static JSValue gum_statement_new (JSContext * ctx, sqlite3_stmt * handle,
    GumDatabase * db, GumQuickDatabase * parent);

static JSValue gum_parse_row (JSContext * ctx, sqlite3_stmt * statement);
static JSValue gum_parse_column (JSContext * ctx, sqlite3_stmt * statement,
    guint index);
static const char * gum_column_type_to_string (int type);

static const JSClassDef gumjs_database_def =
{
  .class_name = "SqliteDatabase",
  .finalizer = gumjs_database_finalize,
};

static const JSCFunctionListEntry gumjs_database_module_entries[] =
{
  JS_CFUNC_DEF ("_open", 2, gumjs_database_open),
  JS_CFUNC_DEF ("openInline", 1, gumjs_database_open_inline),
};

static const JSCFunctionListEntry gumjs_database_entries[] =
{
  JS_CFUNC_DEF ("close", 0, gumjs_database_close),
  JS_CFUNC_DEF ("exec", 1, gumjs_database_exec),
  JS_CFUNC_DEF ("prepare", 1, gumjs_database_prepare),
  JS_CFUNC_DEF ("dump", 0, gumjs_database_dump),
};

static const JSClassDef gumjs_statement_def =
{
  .class_name = "SqliteStatement",
  .finalizer = gumjs_statement_finalize,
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
  sqlite3 * handle = NULL;
  gint status;

  self = gumjs_get_parent_module (core);

  if (!_gum_quick_args_parse (args, "si", &path, &flags))
    return JS_EXCEPTION;

  status = sqlite3_open_v2 (path, &handle, flags, NULL);
  if (status != SQLITE_OK)
    goto invalid_database;

  return gum_database_new (ctx, handle, path, GUM_STORAGE_FILESYSTEM, self);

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
  const gchar * path;
  sqlite3 * handle = NULL;
  gint status;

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

  status = sqlite3_open_v2 (path, &handle, SQLITE_OPEN_READWRITE,
      self->memory_vfs->name);
  if (status != SQLITE_OK)
    goto invalid_database;

  return gum_database_new (ctx, handle, path, GUM_STORAGE_MEMORY, self);

invalid_database:
  {
    gchar * msg = g_strdup (handle != NULL
        ? sqlite3_errmsg (handle)
        : sqlite3_errstr (status));
    sqlite3_close_v2 (handle);
    gum_memory_vfs_remove_file (self->memory_vfs, path);
    _gum_quick_throw_literal (ctx, msg);
    g_free (msg);
    return JS_EXCEPTION;
  }
}

static gboolean
gum_database_get (JSContext * ctx,
                  JSValueConst val,
                  GumQuickCore * core,
                  GumDatabase ** database)
{
  GumDatabase * db;

  if (!gum_database_get_unchecked (ctx, val, core, &db))
    return FALSE;

  if (db->handle == NULL)
  {
    _gum_quick_throw_literal (ctx, "database is closed");
    return FALSE;
  }

  *database = db;
  return TRUE;
}

static gboolean
gum_database_get_unchecked (JSContext * ctx,
                            JSValueConst val,
                            GumQuickCore * core,
                            GumDatabase ** database)
{
  return _gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->database_class, core,
      (gpointer *) database);
}

GUMJS_DEFINE_CONSTRUCTOR (gumjs_database_construct)
{
  return _gum_quick_throw_literal (ctx, "not user-instantiable");
}

GUMJS_DEFINE_FINALIZER (gumjs_database_finalize)
{
  GumDatabase * db;

  db = JS_GetOpaque (val, JS_GetClassID (val));
  if (db == NULL)
    return;

  gum_database_unref (db);
}

GUMJS_DEFINE_FUNCTION (gumjs_database_close)
{
  GumDatabase * self;

  if (!gum_database_get_unchecked (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  gum_database_close (self);

  return JS_UNDEFINED;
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
  GumDatabase * self;
  const gchar * sql;
  sqlite3_stmt * statement = NULL;
  gint status;

  if (!gum_database_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (!_gum_quick_args_parse (args, "s", &sql))
    return JS_EXCEPTION;

  status = sqlite3_prepare_v2 (self->handle, sql, -1, &statement, NULL);
  if (statement == NULL)
  {
    if (status == SQLITE_OK)
      _gum_quick_throw_literal (ctx, "invalid statement");
    else
      _gum_quick_throw_literal (ctx, sqlite3_errmsg (self->handle));
    return JS_EXCEPTION;
  }

  return gum_statement_new (ctx, statement, self,
      gumjs_get_parent_module (core));
}

GUMJS_DEFINE_FUNCTION (gumjs_database_dump)
{
  JSValue result;
  GumDatabase * self;
  gconstpointer data = NULL;
  GBytes * snapshot = NULL;
  gchar * malloc_data = NULL;
  gsize size = 0;
  GError * error = NULL;
  gchar * data_str;

  if (!gum_database_get (ctx, this_val, core, &self))
    return JS_EXCEPTION;

  if (self->storage == GUM_STORAGE_MEMORY)
  {
    snapshot = gum_memory_vfs_dup_file_contents (self->parent->memory_vfs,
        self->path);
    if (snapshot == NULL)
      return _gum_quick_throw_literal (ctx, "failed to read in-memory database");
    data = g_bytes_get_data (snapshot, &size);
  }
  else
  {
    if (g_strcmp0 (self->path, ":memory:") == 0)
      return _gum_quick_throw_literal (ctx, "cannot dump ':memory:' database");

    if (!g_file_get_contents (self->path, &malloc_data, &size, &error))
      return _gum_quick_throw_error (ctx, &error);

    data = malloc_data;
  }

  data_str = gum_memory_vfs_contents_to_string (data, size);
  g_clear_pointer (&snapshot, g_bytes_unref);
  g_free (malloc_data);
  if (data_str == NULL)
    return _gum_quick_throw_literal (ctx, "failed to compress database");

  result = JS_NewString (ctx, data_str);
  g_free (data_str);

  return result;
}

static JSValue
gum_database_new (JSContext * ctx,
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
  db->ref_count = 1;
  db->handle = handle;
  db->path = g_strdup (path);
  db->storage = storage;
  db->parent = parent;
  db->statements = g_hash_table_new (NULL, NULL);

  JS_SetOpaque (wrapper, db);

  return wrapper;
}

static GumDatabase *
gum_database_ref (GumDatabase * self)
{
  g_atomic_int_inc (&self->ref_count);
  return self;
}

static void
gum_database_unref (GumDatabase * self)
{
  if (!g_atomic_int_dec_and_test (&self->ref_count))
    return;

  gum_database_close (self);
  g_clear_pointer (&self->statements, g_hash_table_unref);
  g_free (self->path);
  g_slice_free (GumDatabase, self);
}

static void
gum_database_close (GumDatabase * self)
{
  GHashTableIter iter;
  gpointer key;

  if (self->handle == NULL)
    return;

  if (self->statements != NULL)
  {
    g_hash_table_iter_init (&iter, self->statements);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      GumStatement * stmt = key;
      g_clear_pointer (&stmt->handle, sqlite3_finalize);
    }
  }

  sqlite3_close_v2 (self->handle);
  self->handle = NULL;

  if (self->storage == GUM_STORAGE_MEMORY && self->parent->memory_vfs != NULL)
  {
    gchar * journal_path = g_strconcat (self->path, "-journal", NULL);
    gum_memory_vfs_remove_file (self->parent->memory_vfs, journal_path);
    g_free (journal_path);
    gum_memory_vfs_remove_file (self->parent->memory_vfs, self->path);
  }
}

static gboolean
gum_statement_get (JSContext * ctx,
                   JSValueConst val,
                   GumQuickCore * core,
                   GumStatement ** statement)
{
  GumStatement * s;

  if (!_gum_quick_unwrap (ctx, val,
      gumjs_get_parent_module (core)->statement_class, core, (gpointer *) &s))
    return FALSE;

  if (s->handle == NULL)
  {
    _gum_quick_throw_literal (ctx, "database is closed");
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

GUMJS_DEFINE_FINALIZER (gumjs_statement_finalize)
{
  GumStatement * s = JS_GetOpaque (val, JS_GetClassID (val));
  if (s == NULL)
    return;

  if (s->db != NULL)
  {
    if (s->db->statements != NULL)
      g_hash_table_remove (s->db->statements, s);
    g_clear_pointer (&s->handle, sqlite3_finalize);
    gum_database_unref (s->db);
    s->db = NULL;
  }
  else
  {
    g_clear_pointer (&s->handle, sqlite3_finalize);
  }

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
      return JS_NULL;
    default:
      return gum_statement_throw_status (ctx, self, status);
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

static JSValue
gum_statement_new (JSContext * ctx,
                   sqlite3_stmt * handle,
                   GumDatabase * db,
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
  stmt->db = gum_database_ref (db);
  g_hash_table_add (db->statements, stmt);

  JS_SetOpaque (wrapper, stmt);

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
      return JS_NewInt64 (ctx, sqlite3_column_int64 (statement, index));
    case SQLITE_FLOAT:
      return JS_NewFloat64 (ctx, sqlite3_column_double (statement, index));
    case SQLITE_TEXT:
    {
      const char * txt = (const char *) sqlite3_column_text (statement, index);
      int nbytes = sqlite3_column_bytes (statement, index);
      return (txt != NULL) ? JS_NewStringLen (ctx, txt, (size_t) nbytes)
                           : JS_NewString (ctx, "");
    }
    case SQLITE_BLOB:
    {
      const void * blob = sqlite3_column_blob (statement, index);
      int nbytes = sqlite3_column_bytes (statement, index);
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
