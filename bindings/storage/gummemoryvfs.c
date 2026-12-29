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
#define GUM_MEMORY_VFS_MAX_ENCODED_SIZE \
    (((GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE / 3) * 4) + 4096)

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
  gint lock_level;
};

struct _GumMemoryFileEntry
{
  gint ref_count;
  GMutex mutex;
  guint8 * data;
  gsize size;
  gsize capacity;
  guint shared_count;
  GumMemoryFile * reserved_owner;
  GumMemoryFile * exclusive_owner;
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

static guint gum_vfs_next_id = 1;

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

  self->name = g_strdup_printf ("gum-%u",
      (guint) g_atomic_int_add ((gint *) &gum_vfs_next_id, 1));
  self->default_vfs = sqlite3_vfs_find (NULL);
  g_assert (self->default_vfs != NULL);
  self->entries = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) gum_memory_file_entry_unref);
  self->next_entry_id = 1;

  vfs = &self->vfs;

  vfs->iVersion = MIN (2, self->default_vfs->iVersion);
  vfs->szOsFile = sizeof (GumMemoryFile);
  vfs->mxPathname = self->default_vfs->mxPathname;
  vfs->zName = self->name;

  vfs->xOpen = gum_memory_vfs_open;
  vfs->xDelete = gum_memory_vfs_delete;
  vfs->xAccess = gum_memory_vfs_access;
  vfs->xFullPathname = gum_memory_vfs_full_pathname;
  if (self->default_vfs->xDlOpen != NULL)
    vfs->xDlOpen = gum_memory_vfs_dlopen;
  if (self->default_vfs->xDlError != NULL)
    vfs->xDlError = gum_memory_vfs_dlerror;
  if (self->default_vfs->xDlSym != NULL)
    vfs->xDlSym = gum_memory_vfs_dlsym;
  if (self->default_vfs->xDlClose != NULL)
    vfs->xDlClose = gum_memory_vfs_dlclose;
  vfs->xRandomness = gum_memory_vfs_randomness;
  vfs->xSleep = gum_memory_vfs_sleep;
  vfs->xCurrentTime = gum_memory_vfs_current_time;

  if (vfs->iVersion >= 2 && self->default_vfs->xCurrentTimeInt64 != NULL)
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

gchar *
gum_memory_vfs_add_file (GumMemoryVfs * self,
                         gpointer contents,
                         gsize size)
{
  gchar * path;
  gchar * owned_copy;

  g_mutex_lock (&self->mutex);
  path = g_strdup_printf ("/f%u.db", self->next_entry_id++);
  owned_copy = g_strdup (path);
  gum_memory_vfs_add_entry (self, path, contents, size);
  g_mutex_unlock (&self->mutex);

  return owned_copy;
}

void
gum_memory_vfs_remove_file (GumMemoryVfs * self,
                            const gchar * path)
{
  self->vfs.xDelete (&self->vfs, path, FALSE);
}

static GumMemoryFileEntry *
gum_memory_vfs_add_entry (GumMemoryVfs * self,
                          gchar * path,
                          guint8 * data,
                          gsize size)
{
  GumMemoryFileEntry * entry;

  entry = g_new0 (GumMemoryFileEntry, 1);
  entry->ref_count = 1;
  g_mutex_init (&entry->mutex);
  entry->data = data;
  entry->size = size;
  entry->capacity = (data != NULL) ? size : 0;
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
  if (name == NULL)
    return SQLITE_IOERR_DELETE_NOENT;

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
  if (name == NULL)
  {
    *res_out = 0;
    return SQLITE_OK;
  }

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
  gint written;

  (void) vfs;
  if (name == NULL || z_out == NULL || n_out <= 0)
    return SQLITE_CANTOPEN;

  written = g_snprintf (z_out, (gulong) n_out, "%s%s",
      (name[0] == '/') ? "" : "/", name);
  return (written < 0 || written >= n_out) ? SQLITE_CANTOPEN : SQLITE_OK;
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
    g_mutex_clear (&self->mutex);
    g_free (self->data);
    g_free (self);
  }
}

static int
gum_memory_file_close (sqlite3_file * file)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);

  if (self->entry != NULL && self->lock_level != SQLITE_LOCK_NONE)
    gum_memory_file_unlock (file, SQLITE_LOCK_NONE);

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
  int rc = SQLITE_OK;

  if (offset < 0 || amount < 0)
    return SQLITE_IOERR_READ;
  if (amount == 0)
    return SQLITE_OK;

  g_mutex_lock (&entry->mutex);

  if ((guint64) offset >= (guint64) entry->size)
  {
    memset (buffer, 0, (gsize) amount);
    rc = SQLITE_IOERR_SHORT_READ;
    goto done;
  }

  available = entry->size - (gsize) offset;
  n = MIN ((gsize) amount, available);

  if (n > 0)
    memcpy (buffer, entry->data + offset, n);

  if (n < (gsize) amount)
  {
    memset ((guint8 *) buffer + n, 0, (gsize) amount - n);
    rc = SQLITE_IOERR_SHORT_READ;
  }

done:
  g_mutex_unlock (&entry->mutex);
  return rc;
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
  if (amount == 0)
    return SQLITE_OK;
  if ((guint64) offset > (guint64) G_MAXSIZE - (guint64) amount)
    return SQLITE_IOERR_NOMEM;

  required_size = (gsize) offset + (gsize) amount;

  g_mutex_lock (&entry->mutex);

  if (required_size > entry->capacity)
  {
    gsize next_cap = (entry->capacity == 0) ? 4096
        : ((entry->capacity <= G_MAXSIZE / 2) ? entry->capacity * 2
                                              : G_MAXSIZE);
    gsize new_cap = MAX (required_size, next_cap);
    guint8 * grown = g_try_realloc (entry->data, new_cap);
    if (grown == NULL && new_cap > required_size)
    {
      new_cap = required_size;
      grown = g_try_realloc (entry->data, new_cap);
    }
    if (grown == NULL)
    {
      g_mutex_unlock (&entry->mutex);
      return SQLITE_IOERR_NOMEM;
    }
    entry->data = grown;
    entry->capacity = new_cap;
  }

  if (required_size > entry->size)
  {
    if ((gsize) offset > entry->size)
      memset (entry->data + entry->size, 0, (gsize) offset - entry->size);
    entry->size = required_size;
  }

  memcpy (entry->data + offset, buffer, (gsize) amount);

  g_mutex_unlock (&entry->mutex);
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

  g_mutex_lock (&entry->mutex);

  if (size == 0)
  {
    g_clear_pointer (&entry->data, g_free);
    entry->size = 0;
    entry->capacity = 0;
  }
  else if ((guint64) size < (guint64) entry->size)
  {
    gsize new_size = (gsize) size;
    entry->size = new_size;
    if (entry->capacity > new_size * 2)
    {
      guint8 * shrunk = g_try_realloc (entry->data, new_size);
      if (shrunk != NULL)
      {
        entry->data = shrunk;
        entry->capacity = new_size;
      }
    }
  }

  g_mutex_unlock (&entry->mutex);
  return SQLITE_OK;
}

static int
gum_memory_file_sync (sqlite3_file * file,
                      int flags)
{
  (void) file;
  (void) flags;
  return SQLITE_OK;
}

static int
gum_memory_file_size (sqlite3_file * file,
                      sqlite3_int64 * size)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;

  g_mutex_lock (&entry->mutex);
  *size = (sqlite3_int64) entry->size;
  g_mutex_unlock (&entry->mutex);
  return SQLITE_OK;
}

static int
gum_memory_file_lock (sqlite3_file * file,
                      int level)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;
  int orig_level = self->lock_level;
  int rc = SQLITE_OK;

  if (level <= orig_level)
    return SQLITE_OK;

  g_mutex_lock (&entry->mutex);

  if (self->lock_level == SQLITE_LOCK_NONE)
  {
    if (entry->exclusive_owner != NULL && entry->exclusive_owner != self)
    {
      rc = SQLITE_BUSY;
      goto done;
    }
    entry->shared_count++;
    self->lock_level = SQLITE_LOCK_SHARED;
    if (level == SQLITE_LOCK_SHARED)
      goto done;
  }

  if (level == SQLITE_LOCK_RESERVED)
  {
    if ((entry->reserved_owner != NULL && entry->reserved_owner != self) ||
        (entry->exclusive_owner != NULL && entry->exclusive_owner != self))
    {
      rc = SQLITE_BUSY;
      goto rollback;
    }
    entry->reserved_owner = self;
    self->lock_level = SQLITE_LOCK_RESERVED;
    goto done;
  }

  if (level == SQLITE_LOCK_PENDING || level == SQLITE_LOCK_EXCLUSIVE)
  {
    if ((entry->exclusive_owner != NULL && entry->exclusive_owner != self) ||
        (entry->reserved_owner != NULL && entry->reserved_owner != self))
    {
      rc = SQLITE_BUSY;
      goto rollback;
    }
    entry->exclusive_owner = self;
    if (self->lock_level < SQLITE_LOCK_PENDING)
      self->lock_level = SQLITE_LOCK_PENDING;

    if (level == SQLITE_LOCK_EXCLUSIVE)
    {
      if (entry->shared_count > 1)
      {
        rc = SQLITE_BUSY;
        /* Only keep PENDING lock if caller already held >= RESERVED (SQLite
         * pager contract); otherwise roll back to orig_level so pager state
         * and VFS state never diverge. */
        if (orig_level < SQLITE_LOCK_RESERVED)
          goto rollback;
        goto done;
      }
      self->lock_level = SQLITE_LOCK_EXCLUSIVE;
    }
  }

done:
  g_mutex_unlock (&entry->mutex);
  return rc;

rollback:
  if (orig_level < SQLITE_LOCK_PENDING && entry->exclusive_owner == self)
    entry->exclusive_owner = NULL;
  if (orig_level < SQLITE_LOCK_RESERVED && entry->reserved_owner == self)
    entry->reserved_owner = NULL;
  if (orig_level == SQLITE_LOCK_NONE && self->lock_level >= SQLITE_LOCK_SHARED &&
      entry->shared_count > 0)
    entry->shared_count--;
  self->lock_level = orig_level;
  g_mutex_unlock (&entry->mutex);
  return rc;
}

static int
gum_memory_file_unlock (sqlite3_file * file,
                        int level)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;

  if (level >= self->lock_level)
    return SQLITE_OK;

  g_mutex_lock (&entry->mutex);

  if (level < SQLITE_LOCK_PENDING && entry->exclusive_owner == self)
    entry->exclusive_owner = NULL;
  if (level < SQLITE_LOCK_RESERVED && entry->reserved_owner == self)
    entry->reserved_owner = NULL;
  if (level == SQLITE_LOCK_NONE && self->lock_level >= SQLITE_LOCK_SHARED &&
      entry->shared_count > 0)
    entry->shared_count--;

  self->lock_level = level;

  g_mutex_unlock (&entry->mutex);
  return SQLITE_OK;
}

static int
gum_memory_file_check_reserved_lock (sqlite3_file * file,
                                     int * result)
{
  GumMemoryFile * self = GUM_MEMORY_FILE (file);
  GumMemoryFileEntry * entry = self->entry;

  g_mutex_lock (&entry->mutex);
  *result = (entry->reserved_owner != NULL || entry->exclusive_owner != NULL)
      ? 1 : 0;
  g_mutex_unlock (&entry->mutex);
  return SQLITE_OK;
}

static int
gum_memory_file_control (sqlite3_file * file,
                         int op,
                         void * arg)
{
  (void) file;
  (void) op;
  (void) arg;
  return SQLITE_NOTFOUND;
}

static int
gum_memory_file_sector_size (sqlite3_file * file)
{
  (void) file;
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

  if (size > (gsize) G_MAXSSIZE)
    return NULL;

  uncompressed_input =
      g_memory_input_stream_new_from_data (contents, (gssize) size, NULL);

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

static gboolean
gum_memory_vfs_validate_base64 (const gchar * str)
{
  gsize total = 0;
  gsize b64_chars = 0;
  gsize pad_chars = 0;

  if (str == NULL)
    return FALSE;

  for (const gchar * p = str; *p != '\0'; p++)
  {
    guchar c = (guchar) *p;
    total++;
    if (total > GUM_MEMORY_VFS_MAX_ENCODED_SIZE)
      return FALSE;

    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
      continue;

    if (c == '=')
    {
      pad_chars++;
      if (pad_chars > 2)
        return FALSE;
      b64_chars++;
      continue;
    }

    if (pad_chars > 0)
      return FALSE;

    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '+' || c == '/')
    {
      b64_chars++;
      continue;
    }

    return FALSE;
  }

  return b64_chars > 0 && (b64_chars % 4) == 0;
}

gboolean
gum_memory_vfs_contents_from_string (const gchar * str,
                                     gpointer * contents,
                                     gsize * size)
{
  static const guint8 sqlite3_magic[16] = "SQLite format 3";
  guchar * data;
  gsize data_size = 0;
  gboolean is_compressed;
  guint8 * out_buf = NULL;
  gsize out_size = 0;

  if (!gum_memory_vfs_validate_base64 (str))
    return FALSE;

  data = g_base64_decode (str, &data_size);
  if (data == NULL || data_size == 0)
  {
    g_free (data);
    return FALSE;
  }

  is_compressed = data_size >= 2 && data[0] == 0x1f && data[1] == 0x8b;
  if (is_compressed)
  {
    GInputStream * compressed_input, * uncompressed_input;
    GConverter * converter;
    guint8 chunk[8192];
    gsize out_cap = 0;
    gssize n;

    compressed_input =
        g_memory_input_stream_new_from_data (data, (gssize) data_size, g_free);
    converter = G_CONVERTER (
        g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP));
    uncompressed_input =
        g_converter_input_stream_new (compressed_input, converter);
    g_object_unref (converter);
    g_object_unref (compressed_input);

    while ((n = g_input_stream_read (uncompressed_input, chunk, sizeof (chunk),
        NULL, NULL)) > 0)
    {
      gsize needed;
      if ((gsize) n > GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE - out_size)
      {
        n = -1;
        break;
      }
      needed = out_size + (gsize) n;
      if (needed > out_cap)
      {
        gsize new_cap = (out_cap == 0) ? MAX ((gsize) 8192, needed)
            : MIN ((gsize) GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE,
                MAX (needed, out_cap <= G_MAXSIZE / 2 ? out_cap * 2 : needed));
        guint8 * grown = g_try_realloc (out_buf, new_cap);
        if (grown == NULL && new_cap > needed)
        {
          new_cap = needed;
          grown = g_try_realloc (out_buf, new_cap);
        }
        if (grown == NULL)
        {
          n = -1;
          break;
        }
        out_buf = grown;
        out_cap = new_cap;
      }
      memcpy (out_buf + out_size, chunk, (gsize) n);
      out_size = needed;
    }

    g_object_unref (uncompressed_input);
    if (n < 0)
    {
      g_free (out_buf);
      return FALSE;
    }
  }
  else
  {
    if (data_size > GUM_MEMORY_VFS_MAX_DECOMPRESSED_SIZE)
    {
      g_free (data);
      return FALSE;
    }
    out_buf = data;
    out_size = data_size;
  }

  /* Verify SQLite 3 database header (minimum 100 bytes starting with magic). */
  if (out_size < 100 || memcmp (out_buf, sqlite3_magic, 16) != 0)
  {
    g_free (out_buf);
    return FALSE;
  }

  *contents = out_buf;
  *size = out_size;
  return TRUE;
}
