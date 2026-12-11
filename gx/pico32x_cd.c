/****************************************************************************
 *  Genesis Plus GX ULTIMATE
 *
 *  Read-ahead of the Mega CD image files of the 32X core (PicoDrive): the
 *  data track (.bin, .iso) and the CD audio tracks (.bin, .wav) of a .cue.
 *
 *  PicoDrive reads a CD sector when the game asks for it, at 75 sectors a
 *  second, and the SD card (or USB) answers by blocks: the read that needs a
 *  new block stops the emulation for some milliseconds, enough to miss the
 *  frame (Mega CD + 32X games are busy). Here a thread reads the files ahead
 *  of the game in blocks of 64 KB, while the emulation runs (the Wii waits
 *  for the SD card in the IOS), and PicoDrive's reads (pm_read, pm_seek in
 *  picodrive/pico/cart.c) take the sectors from these blocks. A seek of the
 *  game starts the thread at once: the drive takes some frames to seek
 *  (cdd.latency), and the data is there when the game reads it.
 *
 *  A read the blocks do not have yet is read at once from PicoDrive's own
 *  file (as before, by its read function: PicoDrive's files are libretro
 *  file streams), or waits for the block the thread is reading.
 *
 *  Copyright (c) 2026 VrepliroidV
 *  Same license as Genesis Plus GX and PicoDrive: non-commercial use, the
 *  source code with any modified version.
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef GEKKO
#include <gccore.h>
#include <ogc/lwp.h>
#include <ogc/mutex.h>
#include <ogc/cond.h>
typedef mutex_t ra_mutex_t;
typedef cond_t ra_cond_t;
typedef lwp_t ra_thread_t;
#define RA_PRIORITY   80      /* above the main thread (64), as the music player */
#define RA_STACK      (16 * 1024)
static u8 ra_stack[RA_STACK] ATTRIBUTE_ALIGN(32);
#define mutex_init(m)     LWP_MutexInit(m, false)
#define mutex_lock(m)     LWP_MutexLock(*(m))
#define mutex_unlock(m)   LWP_MutexUnlock(*(m))
#define cond_init(c)      LWP_CondInit(c)
#define cond_wait(c, m)   LWP_CondWait(*(c), *(m))
#define cond_broadcast(c) LWP_CondBroadcast(*(c))
#else
#include <pthread.h>
typedef pthread_mutex_t ra_mutex_t;
typedef pthread_cond_t ra_cond_t;
typedef pthread_t ra_thread_t;
#define mutex_init(m)     pthread_mutex_init(m, NULL)
#define mutex_lock(m)     pthread_mutex_lock(m)
#define mutex_unlock(m)   pthread_mutex_unlock(m)
#define cond_init(c)      pthread_cond_init(c, NULL)
#define cond_wait(c, m)   pthread_cond_wait(c, m)
#define cond_broadcast(c) pthread_cond_broadcast(c)
#endif

#define RA_BLOCK_SHIFT 16
#define RA_BLOCK       (1L << RA_BLOCK_SHIFT)   /* 64 KB */
#define RA_SLOTS       12                       /* 768 KB for all the files */
#define RA_AHEAD       4                        /* blocks ahead of a file being read */
#define RA_ACTIVE      2                        /* files read ahead: data track, audio track */

enum { SLOT_FREE, SLOT_LOADING, SLOT_READY };

/* PicoDrive's read of its own file: len bytes at pos, the bytes read */
typedef long (*ra_direct_t)(void *file, long pos, void *dst, long len);

typedef struct ra_file
{
  char *path;
  ra_direct_t direct; /* PicoDrive's read, for what the blocks do not have */
  void *main_f;       /* its file */
  FILE *f;            /* the thread's own file, opened when it first reads */
  long size;
  long pos;           /* PicoDrive's position in the file */
  unsigned use;       /* stamp of its last read or seek */
  int failed;         /* the thread could not read it: no read-ahead */
  int closing;
  struct ra_file *next;
} ra_file;

typedef struct
{
  ra_file *file;
  long start;         /* offset of the block in the file */
  long len;           /* bytes read (less at the end of the file) */
  int state;
  unsigned use;
  unsigned char *data;
} ra_slot;

/* reads the blocks did not have (read at once) and reads that waited for
   the thread (the diagnostic build counts them, gx/pico32x.c) */
unsigned int pico32x_cd_misses, pico32x_cd_waits;

static struct
{
  int init;
  int thread_on;
  ra_mutex_t mutex;
  ra_cond_t work;     /* something to read */
  ra_cond_t done;     /* a block read */
  ra_thread_t thread;
  ra_file *files;
  ra_slot slot[RA_SLOTS];
  unsigned char *pool;
  unsigned stamp;
} ra;

/* the block of the file at offset start, any state, or NULL */
static ra_slot *find_slot(ra_file *f, long start)
{
  int i;
  for (i = 0; i < RA_SLOTS; i++)
    if (ra.slot[i].state != SLOT_FREE && ra.slot[i].file == f && ra.slot[i].start == start)
      return &ra.slot[i];
  return NULL;
}

/* the files read ahead: the RA_ACTIVE ones read last */
static int active_files(ra_file **act)
{
  ra_file *f;
  int n = 0, i, j;
  for (f = ra.files; f; f = f->next)
  {
    if (f->closing || f->failed || !f->use)
      continue;
    for (i = 0; i < n && act[i]->use >= f->use; i++);
    if (i >= RA_ACTIVE)
      continue;
    for (j = (n < RA_ACTIVE) ? n : RA_ACTIVE - 1; j > i; j--)
      act[j] = act[j - 1];
    act[i] = f;
    if (n < RA_ACTIVE)
      n++;
  }
  return n;
}

/* a block a file being read still needs (its block or the ones ahead) */
static int needed(const ra_slot *s, ra_file **act, int n)
{
  int i;
  for (i = 0; i < n; i++)
  {
    long first = act[i]->pos & ~(RA_BLOCK - 1);
    if (s->file == act[i] && s->start >= first && s->start < first + RA_AHEAD * RA_BLOCK)
      return 1;
  }
  return 0;
}

/* the next block to read (file, offset) and a slot for it, or 0 */
static int next_job(ra_file **jf, long *jstart, ra_slot **js)
{
  ra_file *act[RA_ACTIVE];
  int n = active_files(act), i, k;
  ra_slot *best = NULL;

  for (i = 0; i < n; i++)
  {
    long first = act[i]->pos & ~(RA_BLOCK - 1);
    for (k = 0; k < RA_AHEAD; k++)
    {
      long start = first + k * RA_BLOCK;
      if (start >= act[i]->size)
        break;
      if (!find_slot(act[i], start))
      {
        /* a free slot, or the one used least long ago that no file needs */
        int s;
        for (s = 0; s < RA_SLOTS; s++)
        {
          ra_slot *c = &ra.slot[s];
          if (c->state == SLOT_FREE)
          {
            best = c;
            break;
          }
          if ((c->state == SLOT_READY) && !needed(c, act, n) && (!best || c->use < best->use))
            best = c;
        }
        if (!best)
          return 0;
        *jf = act[i];
        *jstart = start;
        *js = best;
        return 1;
      }
    }
  }
  return 0;
}

static void *ra_thread(void *arg)
{
  mutex_lock(&ra.mutex);
  for (;;)
  {
    ra_file *f;
    long start, len, got = 0;
    ra_slot *s;
    FILE *fp;

    if (!ra.pool || !next_job(&f, &start, &s))
    {
      /* nothing to read: the files not read any more give their handle
         back (a disc can have many audio tracks), then the thread sleeps */
      ra_file *act[RA_ACTIVE];
      int n = active_files(act), i;
      fp = NULL;
      for (f = ra.files; f && !fp; f = f->next)
      {
        for (i = 0; i < n && act[i] != f; i++);
        if (f->f && i == n)
        {
          fp = f->f;
          f->f = NULL;
        }
      }
      if (fp)
      {
        mutex_unlock(&ra.mutex);
        fclose(fp);
        mutex_lock(&ra.mutex);
        continue;
      }
      cond_wait(&ra.work, &ra.mutex);
      continue;
    }
    s->file = f;
    s->start = start;
    s->len = 0;
    s->state = SLOT_LOADING;
    len = f->size - start;
    if (len > RA_BLOCK)
      len = RA_BLOCK;
    fp = f->f;
    mutex_unlock(&ra.mutex);

    /* the reading, while the emulation runs */
    if (!fp)
    {
      fp = fopen(f->path, "rb");
      if (fp)
        setvbuf(fp, NULL, _IONBF, 0);
    }
    if (fp && !fseek(fp, start, SEEK_SET))
      got = fread(s->data, 1, len, fp);

    mutex_lock(&ra.mutex);
    f->f = fp;
    if (got > 0)
    {
      s->len = got;
      s->state = SLOT_READY;
      s->use = ra.stamp;
    }
    else
    {
      s->state = SLOT_FREE;
      s->file = NULL;
      f->failed = 1;
    }
    cond_broadcast(&ra.done);
  }
  return arg;
}

/* the blocks and the thread, at the first file (ra.mutex held) */
static int ra_start(void)
{
  int i;
  if (!ra.pool)
  {
    ra.pool = malloc(RA_SLOTS * RA_BLOCK);
    if (!ra.pool)
      return 0;
    for (i = 0; i < RA_SLOTS; i++)
    {
      memset(&ra.slot[i], 0, sizeof(ra.slot[i]));
      ra.slot[i].data = ra.pool + i * RA_BLOCK;
    }
  }
  if (!ra.thread_on)
  {
#ifdef GEKKO
    if (LWP_CreateThread(&ra.thread, ra_thread, NULL, ra_stack, RA_STACK, RA_PRIORITY) != 0)
      return 0;
#else
    if (pthread_create(&ra.thread, NULL, ra_thread, NULL) != 0)
      return 0;
#endif
    ra.thread_on = 1;
  }
  return 1;
}

/* PicoDrive opened a track file (main_file, read by direct): NULL when it
   is read as before */
void *gx_cdra_open(const char *path, long size, ra_direct_t direct, void *main_file)
{
  ra_file *f;

  if (!path || !direct || !main_file || size <= 0)
    return NULL;
  f = calloc(1, sizeof(*f));
  if (!f)
    return NULL;
  f->path = strdup(path);
  if (!f->path)
  {
    free(f);
    return NULL;
  }
  f->direct = direct;
  f->main_f = main_file;
  f->size = size;

  if (!ra.init)
  {
    mutex_init(&ra.mutex);
    cond_init(&ra.work);
    cond_init(&ra.done);
    ra.init = 1;
  }
  mutex_lock(&ra.mutex);
  if (!ra_start())
  {
    mutex_unlock(&ra.mutex);
    free(f->path);
    free(f);
    return NULL;
  }
  f->next = ra.files;
  ra.files = f;
  mutex_unlock(&ra.mutex);
  return f;
}

size_t gx_cdra_read(void *h, void *dst, size_t len)
{
  ra_file *f = h;
  unsigned char *out = dst;
  size_t done = 0;

  mutex_lock(&ra.mutex);
  f->use = ++ra.stamp;
  while (len > 0 && f->pos < f->size)
  {
    long start = f->pos & ~(RA_BLOCK - 1);
    long off = f->pos - start, n;
    ra_slot *s = find_slot(f, start);

    if (s && s->state == SLOT_LOADING)
    {
      /* the thread is reading it */
      pico32x_cd_waits++;
      cond_broadcast(&ra.work);
      cond_wait(&ra.done, &ra.mutex);
      continue;
    }
    if (s && s->state == SLOT_READY && off < s->len)
    {
      n = s->len - off;
      if (n > (long) len)
        n = len;
      memcpy(out + done, s->data + off, n);
      s->use = ra.stamp;
    }
    else
    {
      /* not read yet: from PicoDrive's file, up to the end of the block, and
         the thread goes on from there */
      long pos = f->pos;
      pico32x_cd_misses++;
      n = start + RA_BLOCK - pos;
      if (n > (long) len)
        n = len;
      cond_broadcast(&ra.work);
      mutex_unlock(&ra.mutex);
      n = f->direct(f->main_f, pos, out + done, n);
      mutex_lock(&ra.mutex);
      if (n <= 0)
        break;
    }
    f->pos += n;
    done += n;
    len -= n;
  }
  cond_broadcast(&ra.work);
  mutex_unlock(&ra.mutex);
  return done;
}

long gx_cdra_seek(void *h, long offset, int whence)
{
  ra_file *f = h;
  long pos;

  mutex_lock(&ra.mutex);
  pos = (whence == SEEK_CUR) ? f->pos + offset : (whence == SEEK_END) ? f->size + offset : offset;
  if (pos < 0)
    pos = 0;
  if (pos > f->size)
    pos = f->size;
  f->pos = pos;
  f->use = ++ra.stamp;
  cond_broadcast(&ra.work);
  mutex_unlock(&ra.mutex);
  return pos;
}

/* PicoDrive closes the file (it closes main_file itself) */
void gx_cdra_close(void *h)
{
  ra_file *f = h, **p;
  int i, busy;

  mutex_lock(&ra.mutex);
  f->closing = 1;
  do
  {
    busy = 0;
    for (i = 0; i < RA_SLOTS; i++)
    {
      ra_slot *s = &ra.slot[i];
      if (s->file != f)
        continue;
      if (s->state == SLOT_LOADING)
        busy = 1;
      else
      {
        s->state = SLOT_FREE;
        s->file = NULL;
      }
    }
    if (busy)
      cond_wait(&ra.done, &ra.mutex);
  } while (busy);
  for (p = &ra.files; *p; p = &(*p)->next)
    if (*p == f)
    {
      *p = f->next;
      break;
    }
  /* no CD game left: the memory goes back (the thread sleeps) */
  if (!ra.files && ra.pool)
  {
    free(ra.pool);
    ra.pool = NULL;
    for (i = 0; i < RA_SLOTS; i++)
      memset(&ra.slot[i], 0, sizeof(ra.slot[i]));
  }
  mutex_unlock(&ra.mutex);
  if (f->f)
    fclose(f->f);
  free(f->path);
  free(f);
}
