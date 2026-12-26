/*
 * Copyright (C) 2017 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#include "gummemoryvfs.h"

#include <gio/gio.h>
#include <string.h>

#define GUM_MEMORY_VFS(vfs) ((GumMemoryVfs *) (vfs))
#define GUM_MEMORY_FILE(f) ((GumMemoryFile *) (f))
#define GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE (100 * 1024 * 1024)

typedef struct _GumMemoryFile GumMemoryFile;
typedef struct _GumMemoryFileEntry GumMemoryFileEntry;

typedef void (* GumDlFunc) (void);

struct _GumMemoryFile
{
  sqlite3_file file;
  GumMemoryVfs * vfs;
  GumMemoryFileEntry * entry;
  gchar * path;
  gboolean delete_on_close;
};

struct _GumMemoryFileEntry
{
  gint ref_count;
  guint8 * data;
  gsize size;
  gint lock_level;
};

static GumMemoryFileEntry * gum_memory_vfs_add_entry (GumMemoryVfs * self,
    gchar * path, guint8 * data, gsize size);
static int gum_memory_vfs_open (sqlite3_vfs * vfs, const char * name,
    sqlite3_file * file, int flags, int * out_flags);
static int gum_memory_vfs_delete (sqlite3_vfs * vfs, const char * name,
    int sync_dir);
static int gum_memory_vfs_access (sqlite3_vfs * vfs, const char * name,
    int flags, int * res_out);
static int gum_memory_vfs_full_pathname (sqlite3_vfs * vfs, const char * name,
    int n_out, char * z_out);
static void * gum_memory_vfs_dlopen (sqlite3_vfs * vfs, const char * filename);
static void gum_memory_vfs_dlerror (sqlite3_vfs * vfs, int n_bytes,
    char * error_message);
static GumDlFunc gum_memory_vfs_dlsym (sqlite3_vfs * vfs, void * module,
    const char * symbol);
static void gum_memory_vfs_dlclose (sqlite3_vfs * vfs, void * module);
static int gum_memory_vfs_randomness (sqlite3_vfs * vfs, int n_bytes,
    char * z_out);
static int gum_memory_vfs_sleep (sqlite3_vfs * vfs, int microseconds);
static int gum_memory_vfs_current_time (sqlite3_vfs * vfs, double * t);
static int gum_memory_vfs_current_time_int64 (sqlite3_vfs * vfs,
    sqlite3_int64 * t);

static GumMemoryFileEntry * gum_memory_file_entry_ref (
    GumMemoryFileEntry * self);
static void gum_memory_file_entry_unref (GumMemoryFileEntry * self);
static int gum_memory_file_close (sqlite3_file * file);
static int gum_memory_file_read (sqlite3_file * file, void * buffer, int amount,
    sqlite3_int64 offset);
static int gum_memory_file_write (sqlite3_file * file, const void * buffer,
    int amount, sqlite3_int64 offset);
static int gum_memory_file_truncate (sqlite3_file * file, sqlite3_int64 size);
static int gum_memory_file_sync (sqlite3_file * file, int flags);
static int gum_memory_file_size (sqlite3_file * file, sqlite3_int64 * size);
static int gum_memory_file_lock (sqlite3_file * file, int level);
static int gum_memory_file_unlock (sqlite3_file * file, int level);
static int gum_memory_file_check_reserved_lock (sqlite3_file * file,
    int * result);
static int gum_memory_file_control (sqlite3_file * file, int op, void * arg);
static int gum_memory_file_sector_size (sqlite3_file * file);
static int gum_memory_file_device_characteristics (sqlite3_file * file);

static gint gum_vfs_next_id = 1;

static const sqlite3_io_methods gum_memory_file_methods = {
  1,

  gum_memory_file_close,
  gum_memory_file_read,
  gum_memory_file_write,
  gum_memory_file_truncate,
  gum_memory_file_sync,
  gum_memory_file_size,
  gum_memory_file_lock,
  gum_memory_file_unlock,
  gum_memory_file_check_reserved_lock,
  gum_memory_file_control,
  gum_memory_file_sector_size,
  gum_memory_file_device_characteristics
};

GumMemoryVfs *
gum_memory_vfs_new (void)
{
  GumMemoryVfs * self;
  sqlite3_vfs * vfs;

  sqlite3_initialize ();

  self = g_new0 (GumMemoryVfs, 1);
  g_mutex_init (&self->mutex);

  self->name = g_strdup_printf ("gum-%d",
      g_atomic_int_add (&gum_vfs_next_id, 1));
  self->default_vfs = sqlite3_vfs_find (NULL);
  g_assert (self->default_vfs != NULL);
  self->entries = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) gum_memory_file_entry_unref);
  self->next_entry_id = 1;

  vfs = &self->vfs;

  vfs->iVersion = 3;
  vfs->szOsFile = sizeof (GumMemoryFile);
  vfs->mxPathname = self->default_vfs->mxPathname;
  vfs->zName = self->name;

  vfs->xOpen = gum_memory_vfs_open;
  vfs->xDelete = gum_memory_vfs_delete;
  vfs->xAccess = gum_memory_vfs_access;
  vfs->xFullPathname = gum_memory_vfs_full_pathname;
  vfs->xDlOpen = gum_memory_vfs_dlopen;
  vfs->xDlError = gum_memory_vfs_dlerror;
  vfs->xDlSym = gum_memory_vfs_dlsym;
  vfs->xDlClose = gum_memory_vfs_dlclose;
  vfs->xRandomness = gum_memory_vfs_randomness;
  vfs->xSleep = gum_memory_vfs_sleep;
  vfs->xCurrentTime = gum_memory_vfs_current_time;

  vfs->xCurrentTimeInt64 = gum_memory_vfs_current_time_int64;

  return self;
}

void
gum_memory_vfs_free (GumMemoryVfs * self)
{
  g_hash_table_unref (self->entries);
  g_free (self->name);
  g_mutex_clear (&self->mutex);

  g_free (self);
}

const gchar *
gum_memory_vfs_add_file (GumMemoryVfs * self,
                         gpointer contents,
                         gsize size)
{
  gchar * path;

  g_mutex_lock (&self->mutex);
  path = g_strdup_printf ("/f%u.db", self->next_entry_id++);
  gum_memory_vfs_add_entry (self, path, contents, size);
  g_mutex_unlock (&self->mutex);

  return path;
}

void
gum_memory_vfs_remove_file (GumMemoryVfs * self,
                            const gchar * path)
{
  self->vfs.xDelete (&self->vfs, path, FALSE);
}

gboolean
gum_memory_vfs_get_file_contents (GumMemoryVfs * self,
                                  const gchar * path,
                                  gpointer * contents,
                                  gsize * size)
{
  GumMemoryFileEntry * entry;
  gboolean found = FALSE;

  g_mutex_lock (&self->mutex);
  entry = g_hash_table_lookup (self->entries, path);
  if (entry != NULL)
  {
    *contents = entry->data;
    *size = entry->size;
    found = TRUE;
  }
  g_mutex_unlock (&self->mutex);

  return found;
}

static GumMemoryFileEntry *
gum_memory_vfs_add_entry (GumMemoryVfs * self,
                          gchar * path,
                          guint8 * data,
                          gsize size)
{
  GumMemoryFileEntry * entry;

  entry = g_new (GumMemoryFileEntry, 1);
  entry->ref_count = 1;
  entry->data = data;
  entry->size = size;
  entry->lock_level = SQLITE_LOCK_NONE;
  g_hash_table_replace (self->entries, path, entry);

  return entry;
}

static int
gum_memory_vfs_open (sqlite3_vfs * vfs,
                     const char * name,
                     sqlite3_file * file,
                     int flags,
                     int * out_flags)
{
  GumMemoryVfs * self = GUM_MEMORY_VFS (vfs);
  GumMemoryFile * f = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry;
  gchar * owned_path = NULL;
  const char * lookup_name;

  memset (f, 0, sizeof (GumMemoryFile));

  g_mutex_lock (&self->mutex);

  if (name == NULL)
  {
    owned_path = g_strdup_printf ("/tmp-%u.db", self->next_entry_id++);
    lookup_name = owned_path;
    f->delete_on_close = TRUE;
  }
  else
  {
    lookup_name = name;
    f->delete_on_close = (flags & SQLITE_OPEN_DELETEONCLOSE) != 0;
  }

  entry = g_hash_table_lookup (self->entries, lookup_name);
  if (entry != NULL)
  {
    if ((flags & SQLITE_OPEN_EXCLUSIVE) != 0)
    {
      g_mutex_unlock (&self->mutex);
      g_free (owned_path);
      return SQLITE_CANTOPEN;
    }
  }
  else if ((flags & SQLITE_OPEN_CREATE) != 0)
  {
    entry = gum_memory_vfs_add_entry (self,
        owned_path != NULL ? g_strdup (owned_path) : g_strdup (lookup_name),
        NULL, 0);
  }
  else
  {
    g_mutex_unlock (&self->mutex);
    g_free (owned_path);
    return SQLITE_CANTOPEN;
  }

  file->pMethods = &gum_memory_file_methods;

  f->vfs = self;
  f->entry = gum_memory_file_entry_ref (entry);
  f->path = (owned_path != NULL) ? owned_path : g_strdup (lookup_name);

  g_mutex_unlock (&self->mutex);

  if (out_flags != NULL)
    *out_flags = flags;

  return SQLITE_OK;
}

static int
gum_memory_vfs_delete (sqlite3_vfs * vfs,
                       const char * name,
                       int sync_dir)
{
  GumMemoryVfs * self = GUM_MEMORY_VFS (vfs);
  gboolean removed;

  (void) sync_dir;

  g_mutex_lock (&self->mutex);
  removed = g_hash_table_remove (self->entries, name);
  g_mutex_unlock (&self->mutex);

  return removed ? SQLITE_OK : SQLITE_IOERR_DELETE_NOENT;
}

static int
gum_memory_vfs_access (sqlite3_vfs * vfs,
                       const char * name,
                       int flags,
                       int * res_out)
{
  GumMemoryVfs * self = GUM_MEMORY_VFS (vfs);

  (void) flags;

  g_mutex_lock (&self->mutex);
  *res_out = g_hash_table_contains (self->entries, name);
  g_mutex_unlock (&self->mutex);
  return SQLITE_OK;
}

static int
gum_memory_vfs_full_pathname (sqlite3_vfs * vfs,
                              const char * name,
                              int n_out,
                              char * z_out)
{
  gchar * full_path;
  gboolean buffer_too_small;

  full_path = (name[0] == '/')
      ? g_strdup (name)
      : g_strconcat ("/", name, NULL);

  g_strlcpy (z_out, full_path, n_out);
  buffer_too_small = strlen (full_path) >= (gsize) n_out;

  g_free (full_path);

  return buffer_too_small ? SQLITE_CANTOPEN : SQLITE_OK;
}

static void *
gum_memory_vfs_dlopen (sqlite3_vfs * vfs,
                       const char * filename)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xDlOpen (dvfs, filename);
}

static void
gum_memory_vfs_dlerror (sqlite3_vfs * vfs,
                        int n_bytes,
                        char * error_message)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  dvfs->xDlError (dvfs, n_bytes, error_message);
}

static GumDlFunc
gum_memory_vfs_dlsym (sqlite3_vfs * vfs,
                      void * module,
                      const char * symbol)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xDlSym (dvfs, module, symbol);
}

static void
gum_memory_vfs_dlclose (sqlite3_vfs * vfs,
                        void * module)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  dvfs->xDlClose (dvfs, module);
}

static int
gum_memory_vfs_randomness (sqlite3_vfs * vfs,
                           int n_bytes,
                           char * z_out)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xRandomness (dvfs, n_bytes, z_out);
}

static int
gum_memory_vfs_sleep (sqlite3_vfs * vfs,
                      int microseconds)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xSleep (dvfs, microseconds);
}

static int
gum_memory_vfs_current_time (sqlite3_vfs * vfs,
                             double * t)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xCurrentTime (dvfs, t);
}

static int
gum_memory_vfs_current_time_int64 (sqlite3_vfs * vfs,
                                   sqlite3_int64 * t)
{
  sqlite3_vfs * dvfs = GUM_MEMORY_VFS (vfs)->default_vfs;

  return dvfs->xCurrentTimeInt64 (dvfs, t);
}

static GumMemoryFileEntry *
gum_memory_file_entry_ref (GumMemoryFileEntry * self)
{
  g_atomic_int_inc (&self->ref_count);
  return self;
}

static void
gum_memory_file_entry_unref (GumMemoryFileEntry * self)
{
  if (g_atomic_int_dec_and_test (&self->ref_count))
  {
    g_free (self->data);
    g_free (self);
  }
}

static int
gum_memory_file_close (sqlite3_file * file)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);

  if (self->delete_on_close && self->vfs != NULL && self->path != NULL)
    gum_memory_vfs_delete (&self->vfs->vfs, self->path, FALSE);

  g_clear_pointer (&self->path, g_free);
  g_clear_pointer (&self->entry, gum_memory_file_entry_unref);
  self->vfs = NULL;

  return SQLITE_OK;
}

static int
gum_memory_file_read (sqlite3_file * file,
                      void * buffer,
                      int amount,
                      sqlite3_int64 offset)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;
  gsize available, n;

  if (offset < 0 || amount < 0)
    return SQLITE_IOERR_READ;

  if ((gsize) offset >= entry->size)
  {
    memset (buffer, 0, (gsize) amount);
    return SQLITE_IOERR_SHORT_READ;
  }

  available = entry->size - (gsize) offset;
  n = MIN ((gsize) amount, available);

  if (n > 0)
    memcpy (buffer, entry->data + offset, n);

  if (n < (gsize) amount)
  {
    memset ((guint8 *) buffer + n, 0, (gsize) amount - n);
    return SQLITE_IOERR_SHORT_READ;
  }

  return SQLITE_OK;
}

static int
gum_memory_file_write (sqlite3_file * file,
                       const void * buffer,
                       int amount,
                       sqlite3_int64 offset)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;
  gsize required_size;

  if (offset < 0 || amount < 0)
    return SQLITE_IOERR_WRITE;
  if ((guint64) offset > G_MAXSIZE - (gsize) amount)
    return SQLITE_IOERR_NOMEM;

  required_size = (gsize) offset + (gsize) amount;
  if (required_size > entry->size)
  {
    guint8 * grown = g_try_realloc (entry->data, required_size);
    if (grown == NULL)
      return SQLITE_IOERR_NOMEM;
    if ((gsize) offset > entry->size)
      memset (grown + entry->size, 0, (gsize) offset - entry->size);
    entry->data = grown;
    entry->size = required_size;
  }

  if (amount > 0)
    memcpy (entry->data + offset, buffer, (gsize) amount);

  return SQLITE_OK;
}

static int
gum_memory_file_truncate (sqlite3_file * file,
                          sqlite3_int64 size)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;

  if (size < 0)
    return SQLITE_IOERR_TRUNCATE;

  if ((gsize) size == 0)
  {
    g_clear_pointer (&entry->data, g_free);
    entry->size = 0;
  }
  else if ((gsize) size < entry->size)
  {
    guint8 * shrunk = g_try_realloc (entry->data, (gsize) size);
    if (shrunk != NULL)
      entry->data = shrunk;
    entry->size = (gsize) size;
  }

  return SQLITE_OK;
}

static int
gum_memory_file_sync (sqlite3_file * file,
                      int flags)
{
  return SQLITE_OK;
}

static int
gum_memory_file_size (sqlite3_file * file,
                      sqlite3_int64 * size)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);

  *size = self->entry->size;
  return SQLITE_OK;
}

static int
gum_memory_file_lock (sqlite3_file * file,
                      int level)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);

  self->entry->lock_level = level;

  return SQLITE_OK;
}

static int
gum_memory_file_unlock (sqlite3_file * file,
                        int level)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;

  if (entry->lock_level < level)
    return SQLITE_OK;

  entry->lock_level = level;

  return SQLITE_OK;
}

static int
gum_memory_file_check_reserved_lock (sqlite3_file * file,
                                     int * result)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);

  *result = self->entry->lock_level > SQLITE_LOCK_SHARED;
  return SQLITE_OK;
}

static int
gum_memory_file_control (sqlite3_file * file,
                         int op,
                         void * arg)
{
  return SQLITE_NOTFOUND;
}

static int
gum_memory_file_sector_size (sqlite3_file * file)
{
  return 4096;
}

static int
gum_memory_file_device_characteristics (sqlite3_file * file)
{
  (void) file;
  return SQLITE_IOCAP_ATOMIC |
      SQLITE_IOCAP_SAFE_APPEND |
      SQLITE_IOCAP_SEQUENTIAL |
      SQLITE_IOCAP_POWERSAFE_OVERWRITE;
}

gchar *
gum_memory_vfs_contents_to_string (gconstpointer contents,
                                   gsize size)
{
  GInputStream * uncompressed_input;
  GOutputStream * compressed_output;
  GMemoryOutputStream * compressed_output_memory;
  GConverter * converter;
  GOutputStream * uncompressed_output;
  gssize spliced;
  gchar * encoded_contents = NULL;

  uncompressed_input =
      g_memory_input_stream_new_from_data (contents, size, NULL);

  compressed_output = g_memory_output_stream_new_resizable ();
  compressed_output_memory = G_MEMORY_OUTPUT_STREAM (compressed_output);

  converter = G_CONVERTER (
      g_zlib_compressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP, -1));
  uncompressed_output =
      g_converter_output_stream_new (compressed_output, converter);
  g_object_unref (converter);

  spliced = g_output_stream_splice (uncompressed_output,
      uncompressed_input, G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
      G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET, NULL, NULL);

  g_object_unref (uncompressed_output);
  g_object_unref (uncompressed_input);

  if (spliced >= 0)
  {
    encoded_contents = g_base64_encode (
        g_memory_output_stream_get_data (compressed_output_memory),
        g_memory_output_stream_get_data_size (compressed_output_memory));
  }

  g_object_unref (compressed_output);

  return encoded_contents;
}

gboolean
gum_memory_vfs_contents_from_string (const gchar * str,
                                     gpointer * contents,
                                     gsize * size)
{
  guchar * data;
  gsize data_size;
  gboolean is_compressed;

  data = g_base64_decode (str, &data_size);

  is_compressed = data_size >= 2 && data[0] == 0x1f && data[1] == 0x8b;
  if (is_compressed)
  {
    GInputStream * compressed_input, * uncompressed_input;
    GConverter * converter;
    GByteArray * out;
    guint8 chunk[8192];
    gssize n;

    compressed_input =
        g_memory_input_stream_new_from_data (data, data_size, g_free);
    converter = G_CONVERTER (
        g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP));
    uncompressed_input =
        g_converter_input_stream_new (compressed_input, converter);
    g_object_unref (converter);
    g_object_unref (compressed_input);

    out = g_byte_array_new ();
    while ((n = g_input_stream_read (uncompressed_input, chunk, sizeof (chunk),
        NULL, NULL)) > 0)
    {
      if (out->len + (gsize) n > GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE)
      {
        n = -1;
        break;
      }
      g_byte_array_append (out, chunk, (guint) n);
    }

    g_object_unref (uncompressed_input);
    if (n < 0)
    {
      g_byte_array_unref (out);
      return FALSE;
    }

    *size = out->len;
    *contents = g_byte_array_free (out, FALSE);
  }
  else
  {
    *contents = data;
    *size = data_size;
  }

  return TRUE;
}
