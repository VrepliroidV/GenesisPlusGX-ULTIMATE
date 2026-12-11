/****************************************************************************
 *  Genesis Plus GX ULTIMATE
 *
 *  Sega 32X games, emulated by PicoDrive (picodrive/, its libretro core,
 *  linked as picodrive_core.o, see picodrive/Makefile.gx). Genesis Plus GX keeps
 *  the menus, the controllers, the video output (bezels, filters, auto crop)
 *  and the sound output; PicoDrive runs the game, with its SH-2 recompiler.
 *
 *  Copyright (c) 2026 VrepliroidV
 *  Same license as Genesis Plus GX and PicoDrive: non-commercial use, the
 *  source code with any modified version.
 ****************************************************************************/

#include <stdarg.h>
#include <strings.h>
#include "shared.h"
#include "../picodrive/platform/libretro/libretro-common/include/libretro.h"
#include "pico32x.h"
#include "file_load.h"
#include "gx_audio.h"
#include <ogc/lwp_watchdog.h>

/* PicoDrive: the 32X BIOS images, NULL for its built-in replacement */
extern void *p32x_bios_g, *p32x_bios_m, *p32x_bios_s;

/* PicoDrive (picodrive/pico/32x/32x.c): SH-2 clocks, and the time each SH-2
   ran and the 68k cycle count, for the automatic overclock */
extern void Pico32xSetClocks(int msh2_hz, int ssh2_hz);
extern unsigned int gx_sh2_run_cycles[2];
extern unsigned int gx_32x_cycles(void);

/* PicoDrive (picodrive/pico/32x/32x.c, platform/libretro/libretro.c): the
   68k cycles run and waited and its overclock, and the cheats */
extern unsigned int gx_m68k_cycles, gx_m68k_idle;
extern unsigned int gx_m68k_vint_cycles, gx_m68k_vint_idle;
extern void gx_m68k_set_overclock(int percent);
extern int gx_cheat_rom(unsigned int addr, unsigned int data);
extern void gx_cheat_code_changed(void);
extern void gx_cheat_ram(unsigned int addr, unsigned int data, int word);
extern int gx_fm_gain, gx_psg_gain;  /* FM and PSG volumes, 256 = PicoDrive's levels */

int pico32x_active = 0;

#ifdef PICO32X_PROF
static void prof_reset(void);  /* diagnostic build, below */
#endif

static int core_ready = 0;
static int vars_changed = 1;
static struct retro_system_av_info av;
static char game_path[MAXPATHLEN];
static char system_dir[MAXPATHLEN];
static char save_dir[MAXPATHLEN];
static char sound_rate_text[16] = "48000";
static char last_error[128];
static u32 pad_bits[2];

/* the 32X BIOS files (68000, master SH-2, slave SH-2) */
static u8 bios_g[0x100] ATTRIBUTE_ALIGN(32);
static u8 bios_m[0x800] ATTRIBUTE_ALIGN(32);
static u8 bios_s[0x400] ATTRIBUTE_ALIGN(32);

/* backup RAM of the game, mirrored in sram.sram for file_slot.c */
static u8 *sram_data = NULL;
static int sram_size = 0;

/* the samples of the last frames, waiting for gx_audio_Update */
#define FIFO_FRAMES 4096
static int16 fifo[FIFO_FRAMES * 2];
static int fifo_len = 0;
static double out_frac = 0.0;   /* samples owed to the next frame */
static double read_pos = 0.0;   /* position in the FIFO, between two samples */

/* Core options: the 32X settings of the menu (config.p32x_*, also per game),
   the sound settings of the Audio menu (chip, high-quality FM; the filter is
   applied to the output, see pico32x_audio), the sound rate the video needs
   and the region of the settings */
static char opt_text[4][16];

static const char *option_value(const char *key)
{
  static const char *renderer[] = { "good", "accurate", "fast" };

  if (!strcmp(key, "picodrive_drc"))
    return config.p32x_drc ? "enabled" : "disabled";
  if (!strcmp(key, "picodrive_renderer"))
    return renderer[(config.p32x_renderer < 3) ? config.p32x_renderer : 0];
  if (!strcmp(key, "picodrive_sprlim"))
    return config.p32x_sprlim ? "enabled" : "disabled";
  if (!strcmp(key, "picodrive_overclk68k"))
  {
    /* the level in use with the automatic overclock */
    int oc = pico32x_m68k_overclock();
    if (oc <= 0)
      return "disabled";
    snprintf(opt_text[0], sizeof(opt_text[0]), "+%d%%", oc);
    return opt_text[0];
  }
  if (!strcmp(key, "picodrive_fmchip"))
    /* YM2612 Type: DISCRETE is the model 1 chip, the others have no ladder
       effect, as the YM3438 */
    return (config.ym2612 == YM2612_DISCRETE) ? "ym2612" : "ym3438";
  if (!strcmp(key, "picodrive_fm_filter"))
    /* High-Quality FM: PicoDrive's FM resampling filter */
    return config.hq_fm ? "on" : "off";
  if (!strcmp(key, "picodrive_audio_filter"))
    /* Filtering: Genesis Plus GX's own, on the output */
    return "disabled";
  if (!strcmp(key, "picodrive_lowpass_range"))
    return "60";
  if (!strcmp(key, "picodrive_gx_pwm"))
    return config.p32x_pwm ? "enabled" : "disabled";
  if (!strcmp(key, "picodrive_gx_pwm_irq_opt"))
    return config.p32x_pwm_irq_opt ? "enabled" : "disabled";
  if (!strcmp(key, "picodrive_gx_idle_det"))
    return config.p32x_idle ? "enabled" : "disabled";
  if (!strcmp(key, "picodrive_gx_msh2_khz"))
  {
    snprintf(opt_text[2], sizeof(opt_text[2]), "%d", PICO32X_SH2_KHZ * pico32x_sh2_speed(0) / 100);
    return opt_text[2];
  }
  if (!strcmp(key, "picodrive_gx_ssh2_khz"))
  {
    snprintf(opt_text[3], sizeof(opt_text[3]), "%d", PICO32X_SH2_KHZ * pico32x_sh2_speed(1) / 100);
    return opt_text[3];
  }
  if (!strcmp(key, "picodrive_sound_rate"))
    return sound_rate_text;
  if (!strcmp(key, "picodrive_frameskip"))
    /* the frames to skip are chosen here (see Frame skip) */
    return config.p32x_frameskip ? "auto" : "disabled";
  if (!strcmp(key, "picodrive_region"))
  {
    switch (config.region_detect)
    {
      case 1: return "US";
      case 2: return "Europe";
      case 3: return "Japan NTSC";
      case 4: return "Japan PAL";
      default: return "Auto";
    }
  }
  return NULL;
}

void pico32x_config_default(void)
{
  config.p32x_drc = 1;              /* as tested on the Wii: full speed */
  config.p32x_renderer = PICO32X_RENDERER_GOOD;
  config.p32x_msh2 = 100;
  config.p32x_ssh2 = 100;
  config.p32x_m68k_overclock = 0;
  config.p32x_idle = 1;
  config.p32x_pwm = 1;
  config.p32x_pwm_irq_opt = 0;
  config.p32x_sprlim = 0;
  config.p32x_ym2612 = 0;           /* YM3438, as PicoDrive's libretro core */
  config.p32x_fm_filter = 0;
  config.p32x_lowpass = 0;
  config.p32x_auto_oc = 0;
  config.p32x_frameskip = PICO32X_FRAMESKIP_OFF;
  config.p32x_m68k_auto_oc = 0;
}

void pico32x_config_check(void)
{
  if ((config.p32x_drc > 1) || (config.p32x_renderer > PICO32X_RENDERER_FAST) ||
      (config.p32x_msh2 < 25) || (config.p32x_msh2 > 300) ||
      (config.p32x_ssh2 < 25) || (config.p32x_ssh2 > 300) ||
      (config.p32x_m68k_overclock > 400) || (config.p32x_idle > 1) || (config.p32x_pwm > 1) ||
      (config.p32x_pwm_irq_opt > 1) || (config.p32x_sprlim > 1) || (config.p32x_ym2612 > 1) ||
      (config.p32x_fm_filter > 1) || (config.p32x_lowpass > 95) || (config.p32x_auto_oc > 1))
  {
    pico32x_config_default();
  }
  if (config.p32x_frameskip > PICO32X_FRAMESKIP_MAX)
  {
    config.p32x_frameskip = PICO32X_FRAMESKIP_OFF;
  }
  if (config.p32x_m68k_auto_oc > 1)
  {
    config.p32x_m68k_auto_oc = 0;
  }
}

void pico32x_options_changed(void)
{
  vars_changed = 1;
}

/****************************************************************************
 * Automatic overclock of the SH-2s and of the 68k
 *
 * The slowdowns of 32X games come from the two SH-2s, or from the 68k when
 * the game runs on it. Each frame PicoDrive counts the time each SH-2 ran
 * and the time the 68k ran and waited: the rest of the frame they waited
 * (PicoDrive recognises an SH-2 polling a register, the VDP or memory and
 * puts it to sleep; the 68k waits stopped, polling the 32X registers, or on
 * an idle loop found by the idle loop detection). When the busier SH-2 did
 * not wait at all in a frame, or the 68k did not wait before the vertical
 * interrupt (the game's next frame was due), the game is running late, and
 * when that happens again its speed goes up one level; when the frames would
 * still have time left at the level below, it goes down again. The levels go
 * from no overclock to the speeds of the settings, as the automatic 68k
 * overclock of Genesis Plus GX (core/autooc.c), with the same thresholds. A
 * level is never taken when the Wii itself would not make the frame in time
 * (the time each frame took to emulate is measured), and the overclock
 * starts only once the CPU was seen waiting: a 68k whose waiting is not
 * recognised (idle loop detection off, a loop it does not know) is left
 * alone.
 ****************************************************************************/
#define AOC_LEVELS        4
#define AOC_LAG_BUSY      985   /* per mille of the frame the CPU ran: late */
#define AOC_WAIT_BUSY     950   /* at most this: the game waited */
#define AOC_DOWN_BUSY     850   /* at most this at the level below: go down */
#define AOC_CALIBRATE     30    /* frames the CPU must be seen waiting */
#define AOC_UP_WAIT       10    /* frames between two steps up */
#define AOC_DOWN_FRAMES   120   /* frames with time left before a step down */
#define AOC_DOWN_HOLD     180   /* frames without a step down after a step up */
#define AOC_DOWN_HOLD_MAX 1800
#define AOC_BOUNCE        300
#define AOC_HOLD_START    180   /* frames off after a load, a reset or a state */
#define AOC_HOST_MAX      900   /* per mille of the frame time the Wii may use */
#define AOC_HOST_FRAMES   30    /* frames over it before a step down */

typedef struct
{
  int level;
  int pct[AOC_LEVELS][2];        /* speeds of each level in percent: master
                                    and slave SH-2, or the 68k (twice) */
  int busy;                      /* per mille of the last frame the CPU ran */
  int hold, up_wait, down_wait, down_hold, since_down, roomy, waited, host_late;
  unsigned int lag_history;
} t_aoc;

static t_aoc aoc_sh2, aoc_68k;
static int aoc_host;             /* per mille of the frame time the last frame took */
static unsigned int aoc_last_cycles, aoc_last_m68k, aoc_last_m68k_idle;
static int aoc_have_cycles;

static int aoc_pct(float max, int i)
{
  if (max < 1.0)
    max = 1.0;
  return (int)(powf(max, (float)i / (AOC_LEVELS - 1)) * 100.0 + 0.5);
}

static void aoc_levels(void)
{
  int i;
  for (i = 0; i < AOC_LEVELS; i++)
  {
    aoc_sh2.pct[i][0] = aoc_pct(config.p32x_msh2 / 100.0, i);
    aoc_sh2.pct[i][1] = aoc_pct(config.p32x_ssh2 / 100.0, i);
    aoc_68k.pct[i][0] = aoc_68k.pct[i][1] = aoc_pct((100 + config.p32x_m68k_overclock) / 100.0, i);
  }
}

static int aoc_level(const t_aoc *oc)
{
  return (oc->level < AOC_LEVELS) ? oc->level : 0;
}

int pico32x_sh2_speed(int slave)
{
  if (config.p32x_auto_oc)
  {
    aoc_levels();
    return aoc_sh2.pct[aoc_level(&aoc_sh2)][slave ? 1 : 0];
  }
  return slave ? config.p32x_ssh2 : config.p32x_msh2;
}

int pico32x_m68k_overclock(void)
{
  if (config.p32x_m68k_auto_oc)
  {
    aoc_levels();
    return aoc_68k.pct[aoc_level(&aoc_68k)][0] - 100;
  }
  return config.p32x_m68k_overclock;
}

static void aoc_set_level(t_aoc *oc, int level)
{
  oc->level = level;
  oc->lag_history = 0;
  oc->roomy = 0;
  oc->host_late = 0;
  if (!core_ready)
    return;
  if (oc == &aoc_sh2)
    Pico32xSetClocks(PICO32X_SH2_KHZ * pico32x_sh2_speed(0) * 10, PICO32X_SH2_KHZ * pico32x_sh2_speed(1) * 10);
  else
    gx_m68k_set_overclock(pico32x_m68k_overclock());
}

static void aoc_reset(t_aoc *oc)
{
  oc->hold = AOC_HOLD_START;
  oc->up_wait = oc->down_wait = 0;
  oc->down_hold = AOC_DOWN_HOLD;
  oc->since_down = AOC_BOUNCE;
  oc->waited = 0;
  oc->busy = 0;
  aoc_set_level(oc, 0);
}

void pico32x_autooc_reset(void)
{
  aoc_host = 0;
  aoc_have_cycles = 0;
  gx_sh2_run_cycles[0] = gx_sh2_run_cycles[1] = 0;
  aoc_reset(&aoc_sh2);
  aoc_reset(&aoc_68k);
}

int pico32x_autooc_text(char *text, int size)
{
  int len = 0;

  if (!pico32x_active)
  {
    return 0;
  }
  if (config.p32x_auto_oc)
  {
    len += snprintf(text + len, size - len, "SH-2 %d%% %d%%", pico32x_sh2_speed(0), (aoc_sh2.busy + 5) / 10);
  }
  if (config.p32x_m68k_auto_oc && (len < size))
  {
    len += snprintf(text + len, size - len, "%s68K +%d%% %d%%", len ? "\n" : "", pico32x_m68k_overclock(), (aoc_68k.busy + 5) / 10);
  }
  return (len < size) ? len : size - 1;
}

/* one frame of a controller: busy per mille of the frame its CPU ran,
   late when it did not wait in time, waited when it was seen waiting */
static void aoc_step(t_aoc *oc, int busy, int late, int waited, int enabled)
{
  int host_room;

  oc->busy = busy;
  if (!enabled)
  {
    return;
  }
  if (oc->hold > 0)
  {
    oc->hold--;
    oc->lag_history = 0;
    oc->roomy = 0;
    return;
  }

  /* the Wii does not make it: one level down */
  if (aoc_host > AOC_HOST_MAX)
  {
    if ((oc->level > 0) && (++oc->host_late >= AOC_HOST_FRAMES))
    {
      aoc_set_level(oc, oc->level - 1);
      oc->since_down = 0;
      oc->up_wait = AOC_DOWN_HOLD;
    }
    return;
  }
  oc->host_late = 0;

  if (waited && (oc->waited < AOC_CALIBRATE))
    oc->waited++;
  oc->lag_history = (oc->lag_history << 1) | (late ? 1 : 0);
  if (oc->up_wait > 0)
    oc->up_wait--;
  if (oc->down_wait > 0)
    oc->down_wait--;
  if (oc->since_down < AOC_BOUNCE)
    oc->since_down++;

  /* the next level would still leave the Wii time (counted on the whole
     frame, to be safe) */
  host_room = (oc->level < AOC_LEVELS - 1) &&
              ((long long)aoc_host * oc->pct[oc->level + 1][0] <= (long long)AOC_HOST_MAX * oc->pct[oc->level][0]);

  /* late again: one level up */
  if (late && host_room && (oc->waited >= AOC_CALIBRATE) && (oc->up_wait == 0))
  {
    int late_frames = 0;
    unsigned int bits;
    for (bits = oc->lag_history & 0xff; bits; bits &= bits - 1)
      late_frames++;
    if (late_frames >= 2)
    {
      if (oc->since_down < AOC_BOUNCE)
        oc->down_hold = (oc->down_hold * 2 > AOC_DOWN_HOLD_MAX) ? AOC_DOWN_HOLD_MAX : oc->down_hold * 2;
      else
        oc->down_hold = AOC_DOWN_HOLD;
      aoc_set_level(oc, oc->level + 1);
      oc->up_wait = AOC_UP_WAIT;
      oc->down_wait = oc->down_hold;
      return;
    }
  }

  /* enough time left for the level below */
  if (oc->level > 0)
  {
    int slower = (int)((long long)oc->pct[oc->level][0] * 1100 / oc->pct[oc->level - 1][0]);
    if ((long long)busy * slower <= (long long)AOC_DOWN_BUSY * 1000)
      oc->roomy++;
    else
      oc->roomy = 0;
    if ((oc->roomy >= AOC_DOWN_FRAMES) && (oc->down_wait == 0))
    {
      aoc_set_level(oc, oc->level - 1);
      oc->since_down = 0;
    }
  }
}

/* one emulated frame: host_us microseconds to emulate */
static void aoc_end_frame(int host_us)
{
  unsigned int now = gx_32x_cycles();
  unsigned int frame = now - aoc_last_cycles;
  unsigned int m68k = gx_m68k_cycles - aoc_last_m68k;
  unsigned int m68k_idle = gx_m68k_idle - aoc_last_m68k_idle;
  unsigned int run = (gx_sh2_run_cycles[0] > gx_sh2_run_cycles[1]) ? gx_sh2_run_cycles[0] : gx_sh2_run_cycles[1];
  int fps = vdp_pal ? 50 : 60;
  int busy_sh2, busy_68k, late_68k;

  gx_sh2_run_cycles[0] = gx_sh2_run_cycles[1] = 0;
  aoc_last_cycles = now;
  aoc_last_m68k = gx_m68k_cycles;
  aoc_last_m68k_idle = gx_m68k_idle;
  if (!aoc_have_cycles || !frame || (frame > 0x1000000) || !m68k || (m68k > 0x1000000))
  {
    aoc_have_cycles = 1;
    return;
  }

  busy_sh2 = (int)((long long)run * 1000 / frame);
  if (busy_sh2 > 1000)
    busy_sh2 = 1000;
  if (m68k_idle > m68k)
    m68k_idle = m68k;
  busy_68k = 1000 - (int)((long long)m68k_idle * 1000 / m68k);
  aoc_host = host_us * fps / 1000;   /* per mille of 1/fps s */

  /* the SH-2s: late when they did not wait in the frame; the 68k: when it
     did not wait (at most 1.5% of the time) before the vertical interrupt */
  late_68k = ((long long)gx_m68k_vint_idle * 1000 < (long long)(1000 - AOC_LAG_BUSY) * gx_m68k_vint_cycles);
  aoc_step(&aoc_sh2, busy_sh2, busy_sh2 >= AOC_LAG_BUSY, busy_sh2 <= AOC_WAIT_BUSY, config.p32x_auto_oc);
  aoc_step(&aoc_68k, busy_68k, late_68k, !late_68k, config.p32x_m68k_auto_oc);
}

/****************************************************************************
 * Frame skip (config.p32x_frameskip)
 *
 * A skipped frame is emulated without drawing its picture: PicoDrive skips
 * the Mega Drive and 32X layers, the game runs and sounds the same. The last
 * picture stays on the screen, and the frame does not wait for the VSYNC,
 * only for the sound. PicoDrive skips a frame when its frontend says the
 * sound is about to run out (libretro's audio buffer status), which is
 * decided here:
 * - AUTO: when the next frame, drawn, would not be ready before the sound
 *   already handed to the audio DMA runs out (by the time the last two
 *   frames drawn took, the faster one: a frame slow once, by a CD read or a
 *   new picture mode, does not make the next ones skip), so the game keeps
 *   its speed and its sound does not stutter;
 * - 1 to 4: that many frames skipped after each frame drawn.
 * AUTO skips at most FS_MAX_SKIP frames in a row, and the first frame after
 * the menu is always drawn (the audio DMA starts again with it).
 ****************************************************************************/
#define FS_MAX_SKIP  4      /* frames skipped in a row at most (AUTO) */
#define FS_MARGIN    1000   /* microseconds: the sound and the VSYNC are not exactly in step */

static retro_audio_buffer_status_callback_t audio_status_cb = NULL;
static struct
{
  int skipped;   /* frames skipped in a row */
  int draw_us;   /* time a frame drawn takes (emulation, sound and picture) */
  int last_us;   /* time the last frame drawn took */
  int drawn;     /* the frame running was drawn (core_video got a picture) */
  int draw_host; /* emulation time of the last frame drawn */
  int resized;   /* the picture changed size: its frame waits for the VSYNC */
  u64 start;     /* when the frame started */
} fs;

static int fs_skip(void)
{
  int queued;

  if (!config.p32x_frameskip || !audio_status_cb)
  {
    fs.skipped = 0;
    return 0;
  }

  queued = gx_audio_Queued();
  if (queued >= 0)
  {
    if (config.p32x_frameskip == PICO32X_FRAMESKIP_AUTO)
    {
      if ((fs.skipped < FS_MAX_SKIP) && (fs.draw_us + FS_MARGIN > queued))
      {
        fs.skipped++;
        return 1;
      }
    }
    else if (fs.skipped < config.p32x_frameskip - 1)
    {
      fs.skipped++;
      return 1;
    }
  }

  fs.skipped = 0;
  return 0;
}

void pico32x_frame_end(void)
{
  if (fs.drawn && !fs.resized)
  {
    /* the faster of the last two frames drawn: two slow frames in a row
       to skip the next ones, a fast one to stop */
    int us = diff_usec(fs.start, gettime());
    fs.draw_us = (fs.last_us && fs.last_us < us) ? fs.last_us : us;
    fs.last_us = us;
  }
}

static void core_log(enum retro_log_level level, const char *fmt, ...)
{
  if (level == RETRO_LOG_ERROR)
  {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_error, sizeof(last_error), fmt, ap);
    va_end(ap);
    char *nl = strchr(last_error, '\n');
    if (nl) *nl = 0;
  }
}

static bool core_environment(unsigned cmd, void *data)
{
  switch (cmd)
  {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
      ((struct retro_log_callback *) data)->log = core_log;
      return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      return *(const enum retro_pixel_format *) data == RETRO_PIXEL_FORMAT_RGB565;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
      *(const char **) data = system_dir;
      return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
      *(const char **) data = save_dir;
      return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE:
    {
      struct retro_variable *v = (struct retro_variable *) data;
      v->value = option_value(v->key);
      return v->value != NULL;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
      *(bool *) data = vars_changed;
      vars_changed = 0;
      return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
      *(bool *) data = true;
      return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
      return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
      *(unsigned *) data = 0;
      return true;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
      av = *(const struct retro_system_av_info *) data;
      return true;
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
      av.geometry = *(const struct retro_game_geometry *) data;
      return true;
    case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
      /* the frame skip (picodrive_frameskip "auto"): told before each frame */
      audio_status_cb = data ? ((const struct retro_audio_buffer_status_callback *) data)->callback : NULL;
      return true;
    case RETRO_ENVIRONMENT_SET_VARIABLES:
    case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
    case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
    case RETRO_ENVIRONMENT_SET_MESSAGE:
    case RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY:
    case RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE:
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
      return true;
    default:
      return false;
  }
}

/* The picture goes into the texture of gx_video.c, in 4x4 tiles of RGB565
   pixels like the line renderer writes them (gx_video.h), without borders */
static void core_video(const void *data, unsigned w, unsigned h, size_t pitch)
{
  unsigned line, x, tiles;

  if (!data)
    return; /* the same picture again (a skipped frame) */
  fs.drawn = 1;

  if (w > 320) w = 320;
  if (h > 240) h = 240;
  w &= ~3u;

  if ((bitmap.viewport.w != (int)w) || (bitmap.viewport.h != (int)h) || bitmap.viewport.x || bitmap.viewport.y)
  {
    bitmap.viewport.w = w;
    bitmap.viewport.h = h;
    bitmap.viewport.x = 0;
    bitmap.viewport.y = 0;
    bitmap.viewport.changed |= 1;
  }

  tiles = w >> 2;
  for (line = 0; line < h; line++)
  {
    u16 *out = (u16 *)(bitmap.data + ((tiles << 5) * (line >> 2)) + ((line & 3) << 3));
    const u16 *in = (const u16 *)((const u8 *)data + line * pitch);
    for (x = 0; x < tiles; x++)
    {
      out[0] = in[0];
      out[1] = in[1];
      out[2] = in[2];
      out[3] = in[3];
      in += 4;
      out += 16;
    }
  }
}

/* Samples into the FIFO; the Wii audio interface takes them right channel
   first (as BLIP_INVERT does for Genesis Plus GX) */
static size_t core_audio_batch(const int16_t *data, size_t frames)
{
  size_t i, space = FIFO_FRAMES - fifo_len;
  if (frames > space)
    frames = space;
  int16 *out = fifo + fifo_len * 2;
  for (i = 0; i < frames; i++)
  {
    out[i * 2] = data[i * 2 + 1];
    out[i * 2 + 1] = data[i * 2];
  }
  fifo_len += frames;
  return frames;
}

static void core_audio_sample(int16_t left, int16_t right)
{
  int16_t s[2] = { left, right };
  core_audio_batch(s, 1);
}

static void core_input_poll(void)
{
}

static int16_t core_input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
  (void) index;
  if (port > 1 || (device & RETRO_DEVICE_MASK) != RETRO_DEVICE_JOYPAD)
    return 0;
  if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
    return (int16_t) pad_bits[port];
  return (pad_bits[port] >> id) & 1;
}

/* Mega Drive buttons of Genesis Plus GX (input.pad) to PicoDrive's libretro
   buttons: retro B = B, A = C, Y = A, X = Y, L = X, R = Z, Select = Mode */
#define RB(id) (1u << RETRO_DEVICE_ID_JOYPAD_##id)
static u32 md_to_retro(u16 p)
{
  u32 b = 0;
  if (p & INPUT_UP)    b |= RB(UP);
  if (p & INPUT_DOWN)  b |= RB(DOWN);
  if (p & INPUT_LEFT)  b |= RB(LEFT);
  if (p & INPUT_RIGHT) b |= RB(RIGHT);
  if (p & INPUT_A)     b |= RB(Y);
  if (p & INPUT_B)     b |= RB(B);
  if (p & INPUT_C)     b |= RB(A);
  if (p & INPUT_X)     b |= RB(L);
  if (p & INPUT_Y)     b |= RB(X);
  if (p & INPUT_Z)     b |= RB(R);
  if (p & INPUT_MODE)  b |= RB(SELECT);
  if (p & INPUT_START) b |= RB(START);
  return b;
}

static void core_init(void)
{
  if (core_ready)
    return;
  snprintf(system_dir, sizeof(system_dir), "%s/bios", DEFAULT_PATH);
  snprintf(save_dir, sizeof(save_dir), "%s/saves/32x", DEFAULT_PATH);
  retro_set_environment(core_environment);
  retro_set_video_refresh(core_video);
  retro_set_audio_sample(core_audio_sample);
  retro_set_audio_sample_batch(core_audio_batch);
  retro_set_input_poll(core_input_poll);
  retro_set_input_state(core_input_state);
  retro_init();
  core_ready = 1;
}

static int read_file(const char *path, u8 *buf, int size)
{
  FILE *f = fopen(path, "rb");
  int n;
  if (!f)
    return 0;
  n = fread(buf, 1, size, f);
  fclose(f);
  return n == size;
}

/* The header of a Mega CD disc (0x200 bytes from "SEGADISCSYSTEM"; at 0x100
   the Mega Drive-like header, "SEGA 32X" for a disc that needs the 32X too),
   at the start of a sector of 2048 bytes or after the 16 bytes of sync and
   address of a raw one (2352 bytes) */
static int disc_header_at(const u8 *data, size_t size, u8 *header)
{
  if ((size >= 0x200) && !memcmp(data, "SEGADISCSYSTEM", 14))
  {
    memcpy(header, data, 0x200);
    return 1;
  }
  if ((size >= 0x210) && !memcmp(data + 0x10, "SEGADISCSYSTEM", 14))
  {
    memcpy(header, data + 0x10, 0x200);
    return 1;
  }
  return 0;
}

/* The disc header of a Mega CD image: a .cue sheet (its first file, the data
   track), an .iso, .bin or .img image, or a .chd. 0 when the file is not one
   (a .bin can be a Mega Drive game). Only the start of the data track is read:
   Genesis Plus GX's own CD drive (cdd) is not touched. */
static int disc_header(const char *filename, u8 *header)
{
  const char *dot = strrchr(filename, '.');
  char path[MAXPATHLEN];
  u8 data[0x210];
  size_t n;
  FILE *f;

  if (!dot)
    return 0;

#if defined(USE_LIBCHDR)
  if (!strcasecmp(dot, ".chd"))
  {
    chd_file *chd = NULL;
    const chd_header *head;
    u8 *hunk = NULL;
    int found = 0;

    if (chd_open(filename, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE)
      return 0;
    head = chd_get_header(chd);
    if (head && (head->hunkbytes >= 0x210))
      hunk = (u8 *) malloc(head->hunkbytes);
    if (hunk && (chd_read(chd, 0, hunk) == CHDERR_NONE))
      found = disc_header_at(hunk, head->hunkbytes, header);
    free(hunk);
    chd_close(chd);
    return found;
  }
#endif

  snprintf(path, sizeof(path), "%s", filename);
  if (!strcasecmp(dot, ".cue"))
  {
    /* the first FILE line: FILE "name.bin" BINARY (or a name without quotes),
       in the folder of the sheet */
    char line[MAXPATHLEN], *p, *end, *slash;
    int found = 0;

    f = fopen(filename, "r");
    if (!f)
      return 0;
    while (!found && fgets(line, sizeof(line), f))
    {
      p = line;
      if (((u8) p[0] == 0xef) && ((u8) p[1] == 0xbb) && ((u8) p[2] == 0xbf))
        p += 3; /* UTF-8 byte order mark */
      while ((*p == ' ') || (*p == '\t'))
        p++;
      if (strncasecmp(p, "FILE", 4) || ((p[4] != ' ') && (p[4] != '\t')))
        continue;
      p += 5;
      while ((*p == ' ') || (*p == '\t'))
        p++;
      if (*p == '"')
      {
        p++;
        end = strchr(p, '"');
      }
      else
      {
        end = strpbrk(p, " \t\r\n");
      }
      if (!end || (end == p))
        break;
      *end = 0;
      slash = strrchr(path, '/');
      if (strchr(p, ':') || (p[0] == '/'))
        snprintf(path, sizeof(path), "%s", p);
      else if (slash && ((size_t)(slash + 1 - path) + strlen(p) < sizeof(path)))
        strcpy(slash + 1, p);
      else
        snprintf(path, sizeof(path), "%s", p);
      found = 1;
    }
    fclose(f);
    if (!found)
      return 0;
  }
  else if (strcasecmp(dot, ".iso") && strcasecmp(dot, ".bin") && strcasecmp(dot, ".img"))
  {
    return 0;
  }

  f = fopen(path, "rb");
  if (!f)
    return 0;
  n = fread(data, 1, sizeof(data), f);
  fclose(f);
  return disc_header_at(data, n, header);
}

/* A Mega CD disc that needs the 32X too (Mega CD 32X / Sega CD 32X): its
   header says "SEGA 32X" where a Mega CD disc says "SEGA MEGA DRIVE" or
   "SEGA GENESIS". PicoDrive runs both machines. */
static int is_32x_disc(const char *filename)
{
  u8 header[0x200];
  return disc_header(filename, header) && !memcmp(header + 0x100, "SEGA 32X", 8);
}

/* the Mega CD BIOS files of the System ROM Paths, which PicoDrive's Mega CD
   tries first (find_bios in picodrive/platform/libretro/libretro.c):
   0 USA, 1 Europe, 2 Japan */
const char *gx_cd_bios_path(int region)
{
  return ((region >= 0) && (region <= 2)) ? config.sys_rom[region] : NULL;
}

/* a .32x file, a .zip whose first file is a .32x one (PicoDrive opens zip
   files itself; the Mega Drive loader would take it as a Mega Drive game) or
   a Mega CD 32X disc (.cue, .iso, .bin, .img or .chd) */
int pico32x_is_32x_file(const char *filename)
{
  const char *dot = strrchr(filename, '.');
  unsigned char h[30 + 256];
  size_t n, len;
  FILE *f;

  if (!dot)
    return 0;
  if (!strcasecmp(dot, ".32x"))
    return 1;
  if (strcasecmp(dot, ".zip"))
    return is_32x_disc(filename);

  /* zip local file header: "PK\3\4", name length at 26 (little endian), name at 30 */
  f = fopen(filename, "rb");
  if (!f)
    return 0;
  n = fread(h, 1, sizeof(h), f);
  fclose(f);
  if ((n < 30) || memcmp(h, "PK\3\4", 4))
    return 0;
  len = h[26] | (h[27] << 8);
  return (len >= 4) && ((30 + len) <= n) && !strncasecmp((const char *)&h[30 + len - 4], ".32x", 4);
}

int pico32x_load(const char *filename)
{
  struct retro_game_info info;
  char header[0x200];
  FILE *f;

  int was_active = pico32x_active;

  core_init();
  pico32x_unload();

  /* a Paprium game left: its music file and tile cache (load_rom does it
     for the other games) */
  punchium_shutdown();

  /* the 32X BIOS files, if there are any (PicoDrive has its own otherwise) */
  p32x_bios_g = read_file(config.sys_rom_32x[PICO32X_BIOS_68K], bios_g, sizeof(bios_g)) ? bios_g : NULL;
  p32x_bios_m = read_file(config.sys_rom_32x[PICO32X_BIOS_MASTER], bios_m, sizeof(bios_m)) ? bios_m : NULL;
  p32x_bios_s = read_file(config.sys_rom_32x[PICO32X_BIOS_SLAVE], bios_s, sizeof(bios_s)) ? bios_s : NULL;

  snprintf(game_path, sizeof(game_path), "%s", filename);
  memset(&info, 0, sizeof(info));
  info.path = game_path;
  vars_changed = 1;
  last_error[0] = 0;
  if (!retro_load_game(&info))
  {
    /* the 32X game that was loaded is gone too */
    if (was_active)
      system_hw = 0;
    return 0;
  }
  retro_get_system_av_info(&av);
  pico32x_active = 1;
#ifdef PICO32X_PROF
  /* a new game: a new header in the log */
  prof_reset();
#endif

  /* for the menus, a Mega Drive game: no cartridge patches, the header of
     the ROM for the game information, no hot swap into a 32X game */
  ggenie_shutdown();
  areplay_shutdown();
  system_hw = SYSTEM_MD;
  romtype = SYSTEM_MD;
  vdp_pal = (av.timing.fps < 55.0) ? 1 : 0;
  interlaced = 0;
  odd_frame = 0;
  config.hot_swap &= 1;
  memset(header, 0xff, sizeof(header));
  if (!disc_header(filename, (u8 *) header))
  {
    /* a cartridge: the start of the ROM (a Mega CD disc: its disc header) */
    f = fopen(filename, "rb");
    if (f)
    {
      fread(header, 1, sizeof(header), f);
      fclose(f);
    }
  }
  cart.special = 0;
  cart.romsize = sizeof(header);
  memcpy(cart.rom, header, sizeof(header));
  getrominfo(header);
  cart.romsize = 0;

  /* backup RAM (its size is known right after loading) */
  sram_data = (u8 *) retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
  sram_size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
  if (!sram_data || sram_size > 0x10000)
    sram_size = 0;
  memset(sram.sram, 0xff, sizeof(sram.sram));
  if (sram_size)
    memcpy(sram.sram, sram_data, sram_size);
  sram.on = sram_size ? 1 : 0;
  sram.crc = crc32(0, sram.sram, 0x10000);
  return 1;
}

void pico32x_unload(void)
{
  if (!pico32x_active)
    return;
  retro_unload_game();
  pico32x_active = 0;
  sram_data = NULL;
  sram_size = 0;
  /* the next Genesis Plus GX game starts from a full system init */
  config.hot_swap &= 1;
}

void pico32x_start(void)
{
  double fps = get_framerate();
  double rate = vdp_pal ? 50.0 : 60.0;
  int i;

  /* as many samples per frame as the video needs: PicoDrive makes
     rate / (50 or 60) samples per frame, gx_audio plays 48 kHz */
  if (fps > 0.0)
    snprintf(sound_rate_text, sizeof(sound_rate_text), "%d", (int)(48000.0 * rate / fps + 0.5));
  else
    snprintf(sound_rate_text, sizeof(sound_rate_text), "48000");
  vars_changed = 1;
  fifo_len = 0;
  out_frac = 0.0;
  read_pos = 0.0;

  /* the sound engine of Genesis Plus GX is not used, but gx_video.c sets its
     output rate at every VSYNC (snd.sample_rate, read by pico32x_audio) */
  audio_init(48000, fps);

  /* controllers of the settings (3 or 6 buttons) */
  input_init();
  for (i = 0; i < 2; i++)
  {
    int dev = input.dev[i * 4];
    retro_set_controller_port_device(i, (dev == DEVICE_PAD6B) ? RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 1)
                                        : (dev == NO_DEVICE) ? RETRO_DEVICE_NONE : RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0));
  }
  /* the automatic SH-2 overclock starts again from 100%, the frame skip
     measures the frames again */
  pico32x_autooc_reset();
  memset(&fs, 0, sizeof(fs));
}

/****************************************************************************
 * Diagnostic build (PICO32X_PROF, PicoDrive built with PPROF): where the time
 * of the frames goes, per second, in milliseconds per frame. With Show FPS,
 * on the screen under the FPS; and one line per second in
 * genplusultimate/pico32x_profile.txt, written when the menu opens.
 *  EMU  the frame emulated (retro_run), MAX the slowest one of the second,
 *       LATE how many took longer than a frame (out of how many frames)
 *  68K, SUB, Z80, SH2 (master, slave): the CPUs; DRC the SH-2 code translated
 *  VDP, 32X: the pictures; SND the sound chips; CD the CD image read
 *  SYNC the SH-2s kept in step with the 68k; ETC the rest of the emulation
 *  GX   the rest of the frame: picture and sound out, the wait for the VSYNC
 ****************************************************************************/
#ifdef PICO32X_PROF
#include "../picodrive/pico/gx_pprof.h"

unsigned int gx_pprof_ticks[pp_count];
unsigned int gx_pprof_count[pc_count];
unsigned int gx_pprof_last;
int gx_pprof_sp;
unsigned char gx_pprof_stack[GX_PPROF_DEPTH];

/* gx/pico32x_cd.c: CD reads the read-ahead did not have, reads that waited */
extern unsigned int pico32x_cd_misses, pico32x_cd_waits;

#define PR_LOG_SIZE (128 * 1024)
#define PR_MS (TB_TIMER_CLOCK)          /* time base ticks per millisecond */

static struct
{
  unsigned int last[pp_count];  /* the totals at the end of the last frame */
  unsigned int cnt_last[pc_count];
  unsigned int miss_last, wait_last;
  u64 sum[pp_count];            /* over the second */
  u64 host, period;
  u32 max_host, cnt[pc_count];
  int frames, drawn, late, secs;
  int periods;                  /* frames whose period (to the next frame) is in period */
  u64 sec_start, frame_start;
  char text[256];
  char *log;
  int log_len;
} pr;

static void prof_reset(void)
{
  char *log = pr.log;
  int log_len = pr.log_len;
  memset(&pr, 0, sizeof(pr));
  memcpy(pr.last, gx_pprof_ticks, sizeof(pr.last));
  memcpy(pr.cnt_last, gx_pprof_count, sizeof(pr.cnt_last));
  pr.miss_last = pico32x_cd_misses;
  pr.wait_last = pico32x_cd_waits;
  pr.log = log;
  pr.log_len = log_len;
}

static void prof_log(const char *fmt, ...)
{
  va_list ap;
  int n;
  if (!pr.log)
  {
    pr.log = malloc(PR_LOG_SIZE);
    pr.log_len = 0;
    if (!pr.log)
      return;
  }
  if (pr.log_len >= PR_LOG_SIZE - 256)
    return;
  va_start(ap, fmt);
  n = vsnprintf(pr.log + pr.log_len, PR_LOG_SIZE - pr.log_len, fmt, ap);
  va_end(ap);
  if (n > 0)
    pr.log_len += (n < PR_LOG_SIZE - pr.log_len) ? n : PR_LOG_SIZE - pr.log_len - 1;
}

/* the start of a game in the log: its settings */
static void prof_log_start(void)
{
  const char *name = strrchr(game_path, '/');
  prof_log("\n== %s\n", name ? name + 1 : game_path);
  prof_log("settings: drc %d renderer %d msh2 %d%% ssh2 %d%% m68k +%d%% idle %d pwm %d pwm_irq %d "
           "auto_oc %d m68k_auto_oc %d frameskip %d fps %.2f\n",
           config.p32x_drc, config.p32x_renderer, config.p32x_msh2, config.p32x_ssh2,
           config.p32x_m68k_overclock, config.p32x_idle, config.p32x_pwm, config.p32x_pwm_irq_opt,
           config.p32x_auto_oc, config.p32x_m68k_auto_oc, config.p32x_frameskip, av.timing.fps);
  prof_log("ms per frame:\n  s frames drawn late   emu   max |  68k  sub  z80 msh2 ssh2  drc sync |  vdp  32x  snd   cd  etc |   gx | translated smc bad | cd: miss wait\n");
}

/* a frame emulated, host_ticks the time of retro_run */
static void prof_frame(u64 start, u32 host_ticks, int drawn)
{
  int i;
  u32 budget = (u32)(PR_MS * 1000.0 / (vdp_pal ? 50.0 : 60.0));

  for (i = 0; i < pp_count; i++)
  {
    pr.sum[i] += gx_pprof_ticks[i] - pr.last[i];
    pr.last[i] = gx_pprof_ticks[i];
  }
  for (i = 0; i < pc_count; i++)
  {
    pr.cnt[i] += gx_pprof_count[i] - pr.cnt_last[i];
    pr.cnt_last[i] = gx_pprof_count[i];
  }
  if (pr.frame_start)
  {
    pr.period += start - pr.frame_start;
    pr.periods++;
  }
  else
    pr.sec_start = start;
  pr.frame_start = start;
  pr.host += host_ticks;
  if (host_ticks > pr.max_host)
    pr.max_host = host_ticks;
  if (host_ticks > budget)
    pr.late++;
  pr.frames++;
  pr.drawn += drawn ? 1 : 0;

  /* one second (from the start of the first frame to the start of this one) */
  if (pr.frames > 1 && (start - pr.sec_start) >= (u64)PR_MS * 1000)
  {
    double k = 1.0 / ((double)pr.frames * PR_MS);
    double v[pp_count], emu, gx, etc, sum = 0.0;
    unsigned int miss = pico32x_cd_misses - pr.miss_last, wait = pico32x_cd_waits - pr.wait_last;
    pr.miss_last = pico32x_cd_misses;
    pr.wait_last = pico32x_cd_waits;
    for (i = 0; i < pp_count; i++)
    {
      v[i] = pr.sum[i] * k;
      sum += v[i];
    }
    emu = pr.host * k;
    gx = (pr.periods ? pr.period / (double)pr.periods : 0.0) - pr.host / (double)pr.frames;
    gx = (gx > 0.0) ? gx / PR_MS : 0.0;
    etc = v[pp_frame] + ((emu > sum) ? emu - sum : 0.0);

    snprintf(pr.text, sizeof(pr.text),
             "EMU %.1f MAX %.1f LATE %d/%d\n"
             "68K %.1f SUB %.1f Z80 %.1f\n"
             "SH2 %.1f %.1f DRC %.1f SYNC %.1f\n"
             "VDP %.1f 32X %.1f SND %.1f CD %.1f M%u W%u\n"
             "ETC %.1f GX %.1f",
             emu, pr.max_host / (double)PR_MS, pr.late, pr.frames,
             v[pp_m68k], v[pp_s68k], v[pp_z80],
             v[pp_msh2], v[pp_ssh2], v[pp_drc], v[pp_sync32x],
             v[pp_draw], v[pp_draw32x], v[pp_sound], v[pp_cdread], miss, wait,
             etc, gx);

    if (!pr.secs)
      prof_log_start();
    pr.secs++;
    prof_log("%3d %6d %5d %4d %5.1f %5.1f | %4.1f %4.1f %4.1f %4.1f %4.1f %4.1f %4.1f | %4.1f %4.1f %4.1f %4.1f %4.1f | %5.1f | %10u %3u %3u | %8u %4u\n",
             pr.secs, pr.frames, pr.drawn, pr.late, emu, pr.max_host / (double)PR_MS,
             v[pp_m68k], v[pp_s68k], v[pp_z80], v[pp_msh2], v[pp_ssh2], v[pp_drc], v[pp_sync32x],
             v[pp_draw], v[pp_draw32x], v[pp_sound], v[pp_cdread], etc, gx,
             pr.cnt[pc_translate], pr.cnt[pc_smc], pr.cnt[pc_unbalanced], miss, wait);

    /* the next second starts with this frame */
    memset(pr.sum, 0, sizeof(pr.sum));
    memset(pr.cnt, 0, sizeof(pr.cnt));
    pr.host = pr.period = 0;
    pr.periods = 0;
    pr.max_host = 0;
    pr.frames = pr.drawn = pr.late = 0;
    pr.sec_start = start;
  }
}

int pico32x_prof_text(char *text, int size)
{
  if (!pico32x_active || !config.fps || !pr.text[0])
    return 0;
  snprintf(text, size, "%s", pr.text);
  return strlen(text);
}

/* the menu opens: the lines of the log so far go to the file */
void pico32x_prof_save(void)
{
  FILE *f;
  int secs = pr.secs;
  if (pr.log && pr.log_len)
  {
    f = fopen(DEFAULT_PATH "/pico32x_profile.txt", "a");
    if (f)
    {
      fwrite(pr.log, 1, pr.log_len, f);
      fclose(f);
    }
    pr.log_len = 0;
  }
  /* back from the menu: the time in the menu is not counted, the seconds
     go on (a new header only for a new game) */
  prof_reset();
  pr.secs = secs;
}
#else
int pico32x_prof_text(char *text, int size)
{
  return 0;
}

void pico32x_prof_save(void)
{
}
#endif

int pico32x_frame(void)
{
  int skip, host;

  osd_input_update();
  pad_bits[0] = md_to_retro(input.pad[0]);
  pad_bits[1] = md_to_retro(input.pad[4]);

  /* FM and PSG volumes of the Audio menu, at their defaults the levels of
     PicoDrive (FM 1.00, PSG 1.50) */
  gx_fm_gain = config.fm_preamp * 256 / 100;
  gx_psg_gain = config.psg_preamp * 256 / 150;

  /* skip the picture of this frame? (PicoDrive asks it in retro_run) */
  skip = fs_skip();
  if (audio_status_cb)
    audio_status_cb(true, skip ? 0 : 100, skip);

  fs.drawn = 0;
  fs.start = gettime();
  retro_run();
#ifdef PICO32X_PROF
  {
    u64 end = gettime();
    prof_frame(fs.start, (u32)(end - fs.start), fs.drawn);
    host = diff_usec(fs.start, end);
  }
#else
  host = diff_usec(fs.start, gettime());
#endif
  fs.resized = bitmap.viewport.changed & 1;

  /* the automatic overclock goes by the frames drawn: it never takes more
     than the Wii can do drawing every frame */
  if (fs.drawn || !fs.draw_host)
    fs.draw_host = host;
  aoc_end_frame((host > fs.draw_host) ? host : fs.draw_host);
  return fs.drawn;
}

/* The samples of one frame for the audio DMA. Like audio_update(), it
   follows the output rate gx_video.c asks for in snd.sample_rate (a little
   above or below 48 kHz, to stay in sync with the video): PicoDrive makes
   48000 samples per second of video, read here a little faster or slower.
   A multiple of 8 samples (32 bytes), at most 1024. */
int pico32x_audio(int16 *out)
{
  double fps = (snd.frame_rate > 0.0) ? snd.frame_rate : (vdp_pal ? 50.0 : 60.0);
  double rate = snd.sample_rate ? snd.sample_rate : 48000;
  double step = 48000.0 / rate;
  double want = out_frac + rate / fps;
  int n = ((int) want) & ~7, i, used;

  if (n < 8) n = 8;
  if (n > 1024) n = 1024;
  out_frac = want - n;
  if (out_frac < -64.0 || out_frac > 64.0)
    out_frac = 0.0;

  for (i = 0; i < n; i++)
  {
    int k = (int) read_pos;
    if (k >= fifo_len)
      k = fifo_len - 1; /* running short: the last sample again */
    if (k < 0)
    {
      out[i * 2] = out[i * 2 + 1] = 0;
    }
    else
    {
      out[i * 2] = fifo[k * 2];
      out[i * 2 + 1] = fifo[k * 2 + 1];
    }
    read_pos += step;
  }

  /* drop what was read; keep at most about two frames waiting */
  used = (int) read_pos;
  if (used > fifo_len)
    used = fifo_len;
  read_pos -= used;
  if (read_pos > 1.0)
    read_pos = 0.0;
  if (fifo_len - used > 2048)
    used = fifo_len - 1024;
  fifo_len -= used;
  if (fifo_len > 0)
    memmove(fifo, fifo + used * 2, fifo_len * 4);

  /* the filter (low-pass or 3-band EQ) and mono output of the Audio menu */
  audio_filter(out, n);
  return n;
}

void pico32x_reset(void)
{
  retro_reset();
  pico32x_autooc_reset();
}

int pico32x_state_size(void)
{
  return (int) retro_serialize_size();
}

int pico32x_state_save(uint8 *buffer, int size)
{
  return retro_serialize(buffer, size) ? size : 0;
}

int pico32x_state_load(const uint8 *buffer, int size)
{
  int ok = retro_unserialize(buffer, size) ? 1 : 0;
  pico32x_autooc_reset();
  return ok;
}

void pico32x_sram_to_gpgx(void)
{
  if (sram_size && sram_data)
    memcpy(sram.sram, sram_data, sram_size);
}

void pico32x_sram_from_gpgx(void)
{
  if (sram_size && sram_data)
    memcpy(sram_data, sram.sram, sram_size);
}

const char *pico32x_last_error(void)
{
  return last_error;
}

/* Cheats of the cheat menu (gx/gui/cheats.c) on the 32X game, done by
   PicoDrive (gx_cheat_* in picodrive/platform/libretro/libretro.c) */
int pico32x_cheat_rom(uint32 address, uint16 data)
{
  return pico32x_active ? gx_cheat_rom(address, data) : -1;
}

void pico32x_cheat_rom_done(void)
{
  if (pico32x_active)
    gx_cheat_code_changed();
}

void pico32x_cheat_ram(uint32 address, uint16 data)
{
  /* a word when the high byte is set, as the cheats of Genesis Plus GX */
  if (pico32x_active)
    gx_cheat_ram(address, data, (data & 0xff00) != 0);
}
