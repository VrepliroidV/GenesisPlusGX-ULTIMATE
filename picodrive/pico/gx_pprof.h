/*
 * Genesis Plus GX ULTIMATE: PicoDrive's profiler points (pprof_start and
 * pprof_end in the cores) for a diagnostic build, compiled with PPROF and
 * GPGX_ULTIMATE (pico_int.h includes this file instead of PicoDrive's
 * platform/linux/pprof.h, which is not in this copy).
 *
 * Each point is pushed on a small stack, and the time goes to the point on
 * top of it: a point run inside another (the sub 68k run from a write of the
 * main 68k, the SH-2s from a 68k access to the 32X) takes its time out of
 * the one it was run from. The time is read from the PowerPC time base
 * (60.75 MHz on the Wii). gx/pico32x.c reads the totals once per frame.
 */
#ifndef GX_PPROF_H
#define GX_PPROF_H

enum gx_pprof_point
{
  pp_frame,    /* the rest of the frame (VDP, events, Mega CD hardware...) */
  pp_m68k,     /* main 68k */
  pp_s68k,     /* sub 68k (Mega CD) */
  pp_z80,
  pp_msh2,     /* master SH-2 */
  pp_ssh2,     /* slave SH-2 */
  pp_drc,      /* SH-2 code translated by the dynamic recompiler */
  pp_sync32x,  /* the SH-2s kept in step with the 68k (32X events) */
  pp_draw,     /* Mega Drive VDP picture */
  pp_draw32x,  /* 32X picture over it */
  pp_sound,
  pp_cdread,   /* CD image read (sectors, CD audio, CHD hunks) */
  pp_count
};

enum gx_pprof_counter
{
  pc_translate,   /* SH-2 blocks translated */
  pc_smc,         /* SH-2 blocks dropped because the game wrote over them */
  pc_unbalanced,  /* frames whose points did not end as they started */
  pc_count
};

#define GX_PPROF_DEPTH 16

extern unsigned int gx_pprof_ticks[pp_count];
extern unsigned int gx_pprof_count[pc_count];
extern unsigned int gx_pprof_last;
extern int gx_pprof_sp;
extern unsigned char gx_pprof_stack[GX_PPROF_DEPTH];

#if defined(GEKKO) || defined(__powerpc__) || defined(__PPC__)
static inline unsigned int gx_pprof_now(void)
{
  unsigned int t;
  __asm__ __volatile__ ("mftb %0" : "=r" (t));
  return t;
}
#else
#include <time.h>
static inline unsigned int gx_pprof_now(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned int)(ts.tv_sec * 1000000000ull + ts.tv_nsec);
}
#endif

static inline void gx_pprof_push(int point)
{
  unsigned int now = gx_pprof_now();
  int sp = gx_pprof_sp;
  if (sp > 0 && sp <= GX_PPROF_DEPTH)
    gx_pprof_ticks[gx_pprof_stack[sp - 1]] += now - gx_pprof_last;
  if (sp < GX_PPROF_DEPTH)
    gx_pprof_stack[sp] = point;
  gx_pprof_sp = sp + 1;
  gx_pprof_last = now;
}

static inline void gx_pprof_pop(void)
{
  unsigned int now = gx_pprof_now();
  int sp = gx_pprof_sp;
  if (sp > 0)
  {
    if (sp <= GX_PPROF_DEPTH)
      gx_pprof_ticks[gx_pprof_stack[sp - 1]] += now - gx_pprof_last;
    gx_pprof_sp = sp - 1;
  }
  gx_pprof_last = now;
}

/* the frame is the bottom of the stack: it starts empty and ends empty */
static inline void gx_pprof_frame_start(void)
{
  if (gx_pprof_sp != 0)
    gx_pprof_count[pc_unbalanced]++;
  gx_pprof_sp = 0;
  gx_pprof_push(pp_frame);
}

static inline void gx_pprof_frame_end(void)
{
  if (gx_pprof_sp != 1)
    gx_pprof_count[pc_unbalanced]++;
  gx_pprof_pop();
  gx_pprof_sp = 0;
}

#define pprof_init()
#define pprof_finish()
#define pprof_start(x) ((pp_##x == pp_frame) ? gx_pprof_frame_start() : gx_pprof_push(pp_##x))
#define pprof_end(x) ((pp_##x == pp_frame) ? gx_pprof_frame_end() : gx_pprof_pop())
#define pprof_end_sub(x) gx_pprof_pop()
#define pprof_count(x) (gx_pprof_count[pc_##x]++)

#endif
