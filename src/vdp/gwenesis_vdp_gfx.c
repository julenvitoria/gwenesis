/*
Gwenesis : Genesis & megadrive Emulator.

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.
This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
You should have received a copy of the GNU General Public License along with
this program. If not, see <http://www.gnu.org/licenses/>.

__author__ = "bzhxx"
__contact__ = "https://github.com/bzhxx"
__license__ = "GPLv3"

*/

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include "m68k.h"
#include "gwenesis_vdp.h"
#include "gwenesis_io.h"
#include "gwenesis_bus.h"
#include "gwenesis_savestate.h"

//#include <assert.h>

#ifdef TARGET_GNW
  #pragma GCC optimize("Ofast")
#endif

#ifdef TARGET_GNW
extern unsigned char *VRAM;
#else
extern unsigned char VRAM[];
#endif

extern unsigned short CRAM[];            // CRAM - Palettes
extern unsigned char SAT_CACHE[]__attribute__((aligned(4)));        // Sprite cache
extern unsigned char gwenesis_vdp_regs[]; // Registers

extern unsigned short CRAM565[];    // CRAM - Palettes

extern unsigned short VSRAM[];        // VSRAM - Scrolling

// Define screen buffers: original and scaled for host RGB
unsigned char *screen, *scaled_screen;

// Define screen buffers for embedded 565 format
static unsigned short *screen_buffer_line=0;
static unsigned short *screen_buffer=0;

    // Overflow is the maximum size we can draw outside to avoid
    // wasting time and code in clipping. The maximum object is a 4x4 sprite,
    // so 32 pixels (on both side) is enough.

enum { PIX_OVERFLOW = 32 };

static uint8_t render_buffer[SCREEN_WIDTH + PIX_OVERFLOW*2] __attribute__((aligned(4)));
static uint8_t sprite_buffer[SCREEN_WIDTH + PIX_OVERFLOW*2] __attribute__((aligned(4)));

// Define VIDEO MODE
static int mode_h40;
int mode_pal;

// Define screen W/H
int screen_width;
int screen_height;

int gwenesis_H32upscaler;

int sprite_overflow;
bool sprite_collision;

// Window Plane and A plane spearation
static int base_w;
static int PlanA_firstcol;
static int PlanA_lastcol;

static int Window_firstcol;
static int Window_lastcol;

/* Window / Plane A split latched at scanline start (before H-INT/CPU).  Games
 * rewrite reg17 mid-frame through H-INT; like the scroll state below, the new
 * split must only take effect on the *next* line (GPGX renders a line before
 * running that line's CPU), otherwise the Window band is shifted/cropped by one
 * line. */
static int latched_PlanA_firstcol;
static int latched_PlanA_lastcol;
static int latched_Window_firstcol;
static int latched_Window_lastcol;
/* One additional line of history: a reg17 write done by line L's H-INT must only
 * affect rendering from line L+2 (matches Genesis Plus GX raster timing for this
 * HUD/window split, e.g. ISS Deluxe goal banner). */
static int prev_PlanA_firstcol;
static int prev_PlanA_lastcol;
static int prev_Window_firstcol;
static int prev_Window_lastcol;
static int latched_window_line = -1;

/* Scroll state latched at scanline start (before H-INT/CPU).  VRAM/VSRAM
 * updates during the line apply to the next line (GPGX / hardware). */
static uint16_t latched_scroll_a;
static uint16_t latched_scroll_b;
static uint16_t latched_vsram[VSRAM_MAX_SIZE];
static int latched_scroll_line = -1;

#ifdef GWENESIS_MCD
typedef uint16_t __attribute__((may_alias)) gfx_u16;
typedef uint32_t __attribute__((may_alias)) gfx_u32;
/* four dots at any address. The port builds with -mno-unaligned-access, that
 * would do them byte by byte; the M7 does them well in plain RAM, not in the
 * screen's (a fault). */
static inline __attribute__((always_inline)) uint32_t dots_get(const uint8_t *at)
{
  uint32_t v;
#ifdef __ARM_FEATURE_DSP
  __asm__("ldr %0, %1" : "=r"(v) : "m"(*(const uint8_t (*)[4])at));
#else
  __builtin_memcpy(&v, at, 4);
#endif
  return v;
}
static inline __attribute__((always_inline)) void dots_put(uint8_t *at, uint32_t v)
{
#ifdef __ARM_FEATURE_DSP
  __asm__("str %1, %0" : "=m"(*(uint8_t (*)[4])at) : "r"(v));
#else
  __builtin_memcpy(at, &v, 4);
#endif
}

/* each byte: a >= b ? x : y */
static inline __attribute__((always_inline)) uint32_t dots_ge(uint32_t a, uint32_t b, uint32_t x, uint32_t y)
{
#ifdef __ARM_FEATURE_DSP
  uint32_t r;
  __asm__("usub8 %0, %1, %2\n\tsel %0, %3, %4" : "=&r"(r) : "r"(a), "r"(b), "r"(x), "r"(y) : "cc");
  return r;
#else
  uint32_t r = 0;
  for (int i = 0; i < 32; i += 8)
    r |= ((a >> i & 0xFF) >= (b >> i & 0xFF) ? x : y) & (0xFFu << i);
  return r;
#endif
}
#endif
// 16 bits access to VRAM
#define FETCH16VRAM(A)  ( (VRAM[(A)+1]) | (VRAM[(A)] << 8) )

#define VDP_GFX_DISABLE_LOGGING 1

#if !VDP_GFX_DISABLE_LOGGING
#include <stdarg.h>
void vdpg_log(const char *subs, const char *fmt, ...) {
  extern int frame_counter;
  extern int scan_line;

  va_list va;

  printf("%06d:%03d :[%s] vc:%03x hc:%03x", frame_counter, scan_line, subs,gwenesis_vdp_vcounter(),gwenesis_vdp_hcounter());

  va_start(va, fmt);
  vfprintf(stdout, fmt, va);
  va_end(va);
  printf("\n");
}
#else
	#define vdpg_log(...)  do {} while(0)
#endif
/******************************************************************************
 *
 *  set screen buffers in which the rendering occurs
 *  Set original and scaled screen buffer for host
 *
 ******************************************************************************/
//host
void gwenesis_vdp_set_buffers(unsigned char *screen_buffer, unsigned char *scaled_buffer)
{
    screen = screen_buffer;
    scaled_screen = scaled_buffer;
}
//embedded
void gwenesis_vdp_set_buffer(unsigned short *ptr_screen_buffer)
{
    screen_buffer_line = ptr_screen_buffer;
    screen_buffer = ptr_screen_buffer;
}

#ifdef GWENESIS_LUT8
/* 8-bit indexed output (the LCD's LUT8 mode; the Mega-CD core needs the RAM
 * it frees). A colour c of CRAM (0-63) is drawn as index
 *   normal    = c                  (0x00-0x3f)
 *   highlight = c | 0x40           (0x40-0x7f)
 *   shadow    = c | 0x80           (0x80-0xbf)
 * gwenesis_vdp_lut8_clut() fills normal and highlight from CRAM: the port
 * uploads those 128 (lcd_set_clut(clut, 128)) and the firmware makes the
 * darkened twins at 128+i itself, which serve as the shadow colours. A
 * 128-colour CLUT keeps the firmware's darkening a table lookup (with 256
 * it searched the nearest colour for each entry on every upload). The
 * clut still gets exact shadows at 0x80-0xbf, for a PC dump.
 * The overlay theme of the firmware (fps, menus) uses 0x40-0x48 while it is
 * drawn: the highlights of colours 0-8. LUT8_BLACK (the highlight of colour
 * 63) is always black: borders, display off.
 * CRAM changes in the middle of the picture: a colour that gets another value
 * is drawn from there on with an index that has that value, or with one of the
 * highlight indices, taken from 0x7e down (Night Trap: a palette for the film
 * and another for its frame; Jaguar XJ220: the stripes of the road are a
 * colour that changes every few lines). In such a frame those highlights are
 * lost. With no index left, the nearest colour. A non-NULL 8-bit buffer
 * selects this output. */
unsigned char gwenesis_cram_touched;
static unsigned short lut8_pal[128];            /* CRAM value of each index: 0-63 the first line's */
static uint8_t lut8_free;                       /* highest index not taken */
static uint8_t lut8_mapped;                     /* colours not drawn with their own index */
static uint8_t lut8_map[192];                   /* index as drawn -> index on the screen */

static void lut8_first_line(void)
{
    for (unsigned c = 0; c < 64; c++) lut8_pal[c] = CRAM[c] & 0xeee;
    for (unsigned i = 0; i < 192; i++) lut8_map[i] = i;
    lut8_free = 0x7e;
    lut8_mapped = 0;
}

static unsigned lut8_find(unsigned v)
{
    for (unsigned i = lut8_free + 1; i < 0x7f; i++) if (lut8_pal[i] == v) return i;
    for (unsigned i = 0; i < 64; i++) if (lut8_pal[i] == v) return i;
    if (lut8_free >= 0x40) {
        lut8_pal[lut8_free] = v;
        return lut8_free--;
    }
    unsigned best = 0, dist = ~0u;
    for (unsigned i = 0; i < 0x7f; i++) {
        int r = ((lut8_pal[i] >> 1) & 7) - ((v >> 1) & 7), g = ((lut8_pal[i] >> 5) & 7) - ((v >> 5) & 7),
            b = ((lut8_pal[i] >> 9) & 7) - ((v >> 9) & 7);
        unsigned d = r * r * 3 + g * g * 4 + b * b;
        if (d < dist) dist = d, best = i;
    }
    return best;
}

/* CRAM written since the line before */
static __attribute__((noinline)) void lut8_new_colours(void)
{
    for (unsigned c = 0; c < 64; c++) {
        unsigned v = CRAM[c] & 0xeee, i = lut8_map[c];
        if (lut8_pal[i] == v) continue;
        lut8_mapped -= i != c;
        i = lut8_pal[c] == v ? c : lut8_find(v);
        lut8_mapped += i != c;
        lut8_map[c] = i;
        lut8_map[c | 0x40] = i == c ? c | 0x40 : i;
        lut8_map[c | 0x80] = i | 0x80;
    }
}

static uint8_t *screen_buffer8;
#define LUT8_BLACK GWENESIS_LUT8_BLACK
void gwenesis_vdp_set_buffer8(uint8_t *ptr)
{
    screen_buffer8 = ptr;
}

static inline uint8_t lut8_normal(unsigned c)
{
    c &= 0x3f;
    return c;
}

/* n: 128, or 256 for the shadows too */
void gwenesis_vdp_lut8_clut(unsigned int *clut, unsigned int n)
{
    /* the colours of the picture, not those that the vertical blanking has set
       by now for the next one */
    for (unsigned c = 0; c < 128; c++) {
        int high = c >= 64 && c <= lut8_free;
        unsigned v = lut8_pal[high ? c - 64 : c];
        unsigned r = (v >> 1) & 7, g = (v >> 5) & 7, b = (v >> 9) & 7;
#define LUT8_RGB(R, G, B) (((unsigned)(R) << 16) | ((unsigned)(G) << 8) | (unsigned)(B))
        clut[c] = high ? LUT8_RGB((7 + r) * 255 / 14, (7 + g) * 255 / 14, (7 + b) * 255 / 14)
                       : LUT8_RGB(r * 255 / 7, g * 255 / 7, b * 255 / 7);
        if (n > 128) clut[c | 0x80] = LUT8_RGB(r * 255 / 14, g * 255 / 14, b * 255 / 14);
#undef LUT8_RGB
    }
    clut[LUT8_BLACK] = 0;
    if (n > 128) clut[LUT8_BLACK | 0x80] = 0;
}

#ifdef GWENESIS_MCD
/* four dots with shadow and highlight: the plane's, or the sprite's if it has
 * more priority. The sprite's colours 0x3e and 0x3f are no colours: they
 * highlight or shade the plane's. */
static inline __attribute__((always_inline)) uint32_t dots_shi(uint32_t plane, uint32_t sprite)
{
    uint32_t below = plane & 0x3F3F3F3F, dots = below | (~plane & 0x80808080);
    if (sprite) {
        uint32_t above = sprite & 0x3F3F3F3F;
        above = dots_ge(above, 0x3E3E3E3E, below | (0x40404040 + ((above & 0x01010101) << 6)), above);
        dots = dots_ge(plane & 0xC0C0C0C0, sprite & 0xC0C0C0C0, dots, above);
    }
    return dots;
}

/* one rendered line (render_buffer / sprite_buffer) to the 8-bit screen; H32
 * is stretched to 320 pixels (nearest: one column in four twice). In whole
 * words: the screen's RAM is slow, and it faults on an unaligned one. */
static void lut8_output(int line, const uint8_t *pb, const uint8_t *ps)
{
    uint32_t dots[80];
    const gfx_u32 *plane = (const gfx_u32 *)pb, *sprite = (const gfx_u32 *)ps;
    gfx_u32 *out = (gfx_u32 *)&screen_buffer8[line * SCREEN_WIDTH];
    int n = screen_width / 4;

    if (MODE_SHI)
        for (int x = 0; x < n; x++) dots[x] = dots_shi(plane[x], sprite[x]);
    else
        for (int x = 0; x < n; x++) dots[x] = plane[x] & 0x3F3F3F3F;
    if (lut8_mapped)
        for (int x = 0; x < n; x++) {
            uint32_t v = dots[x];
            dots[x] = lut8_map[v & 0xff] | lut8_map[(v >> 8) & 0xff] << 8 |
                      lut8_map[(v >> 16) & 0xff] << 16 | (uint32_t)lut8_map[v >> 24] << 24;
        }
    if (n == 80)
        for (int x = 0; x < 80; x++) out[x] = dots[x];
    else    /* abcd efgh ijkl mnop -> aabc deef ghii jklm mnop */
        for (int x = 0; x < 64; x += 4, out += 5) {
            uint32_t a = dots[x], b = dots[x + 1], c = dots[x + 2], d = dots[x + 3];
            out[0] = a << 8 | (a & 0xFF);
            out[1] = a >> 24 | (b & 0xFF) << 8 | b << 16;
            out[2] = b >> 16 | (c & 0xFF) << 16 | c << 24;
            out[3] = c >> 8 | d << 24;
            out[4] = d;
        }
}
#else
/* one rendered line (render_buffer / sprite_buffer) to the 8-bit screen; H32
 * is stretched to 320 pixels (nearest: one column in four twice) */
static void lut8_output(int line, const uint8_t *pb, const uint8_t *ps)
{
    uint8_t px[320];
    uint8_t *out = &screen_buffer8[line * SCREEN_WIDTH];
    uint8_t *dst = (screen_width == 320) ? out : px;

    if (MODE_SHI) {
        for (int x = 0; x < screen_width; x++) {
            uint8_t plane = pb[x], sprite = ps[x];
            if ((plane & 0xC0) < (sprite & 0xC0)) {
                switch (sprite & 0x3F) {
                case 0x3E: dst[x] = lut8_normal(plane) | 0x40; break;  /* highlight */
                case 0x3F: dst[x] = lut8_normal(plane) | 0x80; break;  /* shadow */
                default:   dst[x] = lut8_normal(sprite); break;
                }
            } else {
                dst[x] = lut8_normal(plane) | ((plane & PIXATTR_HIPRI) ? 0 : 0x80);
            }
        }
    } else {
        for (int x = 0; x < screen_width; x++)
            dst[x] = lut8_normal(pb[x]);
    }
    if (screen_width != 320)
        for (int x = 0; x < 320; x++)
            out[x] = px[x * 4 / 5];
}
#endif
#endif

/******************************************************************************
 *
 *  Draw  Sprite character /8pixels in row
 *  without checking overdraw for pixels collision detection
 *  with Horizontal flip variation
 *  for Shadow/highlight :
 *    draw in fresh line buffer using draw_pattern_xxfliph_sprite(..)
 *  otherwise:
 *   draw over dirty planes using draw_pattern_xxfliph_sprite_over_planes(..)
 *
 ******************************************************************************/

 #define PIX0(P) ( ((P) & 0x000000F0 ) >>   4 )
 #define PIX1(P) ( ((P) & 0x0000000F ) >>   0 )
 #define PIX2(P) ( ((P) & 0x0000F000 ) >>  12 )
 #define PIX3(P) ( ((P) & 0x00000F00 ) >>   8 )
 #define PIX4(P) ( ((P) & 0x00F00000 ) >>  20 )
 #define PIX5(P) ( ((P) & 0x000F0000 ) >>  16 )
 #define PIX6(P) ( ((P) & 0xF0000000 ) >>  28 )
 #define PIX7(P) ( ((P) & 0x0F000000 ) >>  24 )

#ifdef GWENESIS_MCD
/* Four dots at a time: a byte for each in a word, as in the line buffers */

/* dots 0-3 of a row of a tile (the 4 bytes of the VRAM as they are read) */
static inline __attribute__((always_inline)) uint32_t dots_4(uint32_t p)
{
  uint32_t two = (p & 0xFF) | (p & 0xFF00) << 8;
  return (two >> 4 & 0x000F000F) | (two & 0x000F000F) << 8;
}

/* the row of a tile: its dots in *left and *right, flipped if the name says so; 0: all transparent */
static inline __attribute__((always_inline)) int tile_row(const uint8_t *vram, uint32_t name, uint32_t row4,
                                                          uint32_t *left, uint32_t *right)
{
  if (name & 0x1000) row4 ^= 28;
  uint32_t p = *(const gfx_u32 *)(vram + ((name & 0x07FF) << 5) + row4);
  if (!p) return 0;
  if (name & 0x0800) {
    *left = __builtin_bswap32(dots_4(p >> 16));
    *right = __builtin_bswap32(dots_4(p));
  } else {
    *left = dots_4(p);
    *right = dots_4(p >> 16);
  }
  return 1;
}

/* dots that are not transparent, where the line has none of the bits of block */
static inline __attribute__((always_inline)) void dots_over(uint8_t *scr, uint32_t dots, uint32_t attrs, uint32_t block)
{
  uint32_t old = dots_get(scr), no = old & block;
  if (no) dots = dots_ge(0, no, dots, 0);
  dots_put(scr, dots_ge(dots, 0x01010101, dots | attrs, old));
}

/* a tile of a sprite. Above the planes and behind the sprites there are; with
 * low priority (over: in the line of the planes) behind their high dots too */
static __attribute__((noinline)) void sprite_tile(uint8_t *scr, uint32_t name, int paty, int over)
{
  uint32_t l, r;
  if (!tile_row(VRAM, name, paty * 4, &l, &r)) return;
  uint32_t attrs = (((name & 0x6000) >> 9) + ((name & 0x8000) >> 8) + PIXATTR_SPRITE) * 0x01010101u;
  uint32_t block = over && !(name & 0x8000) ? 0xC0C0C0C0 : 0x40404040;
  uint32_t there = dots_get(scr) & 0x40404040, there2 = dots_get(scr + 4) & 0x40404040;
  if (there | there2) {
    if (dots_ge(0, there, 0, l) | dots_ge(0, there2, 0, r)) sprite_collision = true;
  }
  dots_over(scr, l, attrs, block);
  dots_over(scr + 4, r, attrs, block);
}

/* tiles of a row of names, from scr to end */
static inline __attribute__((always_inline)) uint8_t *plane_tiles(uint8_t *scr, uint8_t *end, unsigned int names,
                                                                  unsigned int col, unsigned int mask, unsigned int paty, const int plane_b)
{
  const uint8_t *vram = VRAM;
  const uint32_t back = plane_b ? gwenesis_vdp_regs[7] * 0x01010101u : 0;
  for (; scr < end; scr += 8) {
    uint32_t name = *(const gfx_u16 *)(vram + names + col * 2), l, r;
    name = __builtin_bswap16(name);
    col = (col + 1) & mask;
    if (!tile_row(vram, name, paty * 4, &l, &r)) {
      if (plane_b) {
        dots_put(scr, back);
        dots_put(scr + 4, back);
      }
      continue;
    }
    uint32_t attrs = (((name & 0x6000) >> 9) + ((name & 0x8000) >> 8)) * 0x01010101u;
    if (plane_b) {
      dots_put(scr, dots_ge(l, 0x01010101, l | attrs, back));
      dots_put(scr + 4, dots_ge(r, 0x01010101, r | attrs, back));
    } else {
      uint32_t block = name & 0x8000 ? 0 : 0x80808080;
      dots_over(scr, l, attrs, block);
      dots_over(scr + 4, r, attrs, block);
    }
  }
  return scr;
}

static __attribute__((noinline)) uint8_t *plane_tiles_b(uint8_t *scr, uint8_t *end, unsigned int names, unsigned int col, unsigned int mask, unsigned int paty)
{
  return plane_tiles(scr, end, names, col, mask, paty, 1);
}

static __attribute__((noinline)) uint8_t *plane_tiles_a(uint8_t *scr, uint8_t *end, unsigned int names, unsigned int col, unsigned int mask, unsigned int paty)
{
  return plane_tiles(scr, end, names, col, mask, paty, 0);
}
#endif

static inline __attribute__((always_inline))
void sprite_plot_hipri(uint8_t *dst, uint8_t pix, uint8_t attrs)
{
  if (!pix)
    return;
  if ((*dst & PIXATTR_SPRITE) != 0) {
    sprite_collision = true;
    return;
  }
  *dst = attrs | pix;
}

static inline __attribute__((always_inline))
void sprite_plot_lopri(uint8_t *dst, uint8_t pix, uint8_t attrs)
{
  if (!pix)
    return;
  if ((*dst & PIXATTR_SPRITE) != 0) {
    sprite_collision = true;
    if ((*dst & PIXATTR_SPRITE_HIPRI) != 0)
      return;
  }
  /* Low priority sprites are drawn behind high priority plane pixels. */
  if ((attrs & PIXATTR_HIPRI) == 0 && (*dst & PIXATTR_HIPRI) != 0)
    return;
  *dst = attrs | pix;
}

static inline __attribute__((always_inline))
void draw_pattern_nofliph_sprite(uint8_t *scr, uint32_t p, uint8_t attrs)
{
  if (p == 0) return;

  sprite_plot_hipri(&scr[0], PIX0(p), attrs);
  sprite_plot_hipri(&scr[1], PIX1(p), attrs);
  sprite_plot_hipri(&scr[2], PIX2(p), attrs);
  sprite_plot_hipri(&scr[3], PIX3(p), attrs);
  sprite_plot_hipri(&scr[4], PIX4(p), attrs);
  sprite_plot_hipri(&scr[5], PIX5(p), attrs);
  sprite_plot_hipri(&scr[6], PIX6(p), attrs);
  sprite_plot_hipri(&scr[7], PIX7(p), attrs);
}

static inline __attribute__((always_inline))
void draw_pattern_fliph_sprite(uint8_t *scr, uint32_t p, uint8_t attrs)
{
  if (p == 0) return;

  sprite_plot_hipri(&scr[0], PIX7(p), attrs);
  sprite_plot_hipri(&scr[1], PIX6(p), attrs);
  sprite_plot_hipri(&scr[2], PIX5(p), attrs);
  sprite_plot_hipri(&scr[3], PIX4(p), attrs);
  sprite_plot_hipri(&scr[4], PIX3(p), attrs);
  sprite_plot_hipri(&scr[5], PIX2(p), attrs);
  sprite_plot_hipri(&scr[6], PIX1(p), attrs);
  sprite_plot_hipri(&scr[7], PIX0(p), attrs);
}

static inline __attribute__((always_inline))
void draw_pattern_nofliph_sprite_over_planes(uint8_t *scr, uint32_t p, uint8_t attrs)
{
  if (p == 0) return; 

  if (attrs & PIXATTR_HIPRI) {
    sprite_plot_hipri(&scr[0], PIX0(p), attrs);
    sprite_plot_hipri(&scr[1], PIX1(p), attrs);
    sprite_plot_hipri(&scr[2], PIX2(p), attrs);
    sprite_plot_hipri(&scr[3], PIX3(p), attrs);
    sprite_plot_hipri(&scr[4], PIX4(p), attrs);
    sprite_plot_hipri(&scr[5], PIX5(p), attrs);
    sprite_plot_hipri(&scr[6], PIX6(p), attrs);
    sprite_plot_hipri(&scr[7], PIX7(p), attrs);
  } else {
    sprite_plot_lopri(&scr[0], PIX0(p), attrs);
    sprite_plot_lopri(&scr[1], PIX1(p), attrs);
    sprite_plot_lopri(&scr[2], PIX2(p), attrs);
    sprite_plot_lopri(&scr[3], PIX3(p), attrs);
    sprite_plot_lopri(&scr[4], PIX4(p), attrs);
    sprite_plot_lopri(&scr[5], PIX5(p), attrs);
    sprite_plot_lopri(&scr[6], PIX6(p), attrs);
    sprite_plot_lopri(&scr[7], PIX7(p), attrs);
  }
}

static inline __attribute__((always_inline))
void draw_pattern_fliph_sprite_over_planes(uint8_t *scr, uint32_t p, uint8_t attrs)
{
  if (p == 0) return;

  if (attrs & PIXATTR_HIPRI) {
    sprite_plot_hipri(&scr[0], PIX7(p), attrs);
    sprite_plot_hipri(&scr[1], PIX6(p), attrs);
    sprite_plot_hipri(&scr[2], PIX5(p), attrs);
    sprite_plot_hipri(&scr[3], PIX4(p), attrs);
    sprite_plot_hipri(&scr[4], PIX3(p), attrs);
    sprite_plot_hipri(&scr[5], PIX2(p), attrs);
    sprite_plot_hipri(&scr[6], PIX1(p), attrs);
    sprite_plot_hipri(&scr[7], PIX0(p), attrs);
  } else {
    sprite_plot_lopri(&scr[0], PIX7(p), attrs);
    sprite_plot_lopri(&scr[1], PIX6(p), attrs);
    sprite_plot_lopri(&scr[2], PIX5(p), attrs);
    sprite_plot_lopri(&scr[3], PIX4(p), attrs);
    sprite_plot_lopri(&scr[4], PIX3(p), attrs);
    sprite_plot_lopri(&scr[5], PIX2(p), attrs);
    sprite_plot_lopri(&scr[6], PIX1(p), attrs);
    sprite_plot_lopri(&scr[7], PIX0(p), attrs);
  }
}

/******************************************************************************
 *
 *  Draw  characters/8pixels in row
 *  without checking overdraw for pixels collision detection
 *  with Horizontal flip variation for plane A & B
 *
 ******************************************************************************/


static inline __attribute__((always_inline)) void
draw_pattern_nofliph_planeB(uint8_t *scr, uint32_t p, uint8_t attrs) {

  const uint8_t back = gwenesis_vdp_regs[7];

  if (p == 0) {

    scr[0] = back;
    scr[1] = back;
    scr[2] = back;
    scr[3] = back;
    scr[4] = back;
    scr[5] = back;
    scr[6] = back;
    scr[7] = back;

    return;
  }

  scr[0] = PIX0(p) ? attrs | (PIX0(p)) : back;
  scr[1] = PIX1(p) ? attrs | (PIX1(p)) : back;
  scr[2] = PIX2(p) ? attrs | (PIX2(p)) : back;
  scr[3] = PIX3(p) ? attrs | (PIX3(p)) : back;
  scr[4] = PIX4(p) ? attrs | (PIX4(p)) : back;
  scr[5] = PIX5(p) ? attrs | (PIX5(p)) : back;
  scr[6] = PIX6(p) ? attrs | (PIX6(p)) : back;
  scr[7] = PIX7(p) ? attrs | (PIX7(p)) : back;
}

static inline __attribute__((always_inline)) void
draw_pattern_fliph_planeB(uint8_t *scr, uint32_t p, uint8_t attrs) {

  const uint8_t back = gwenesis_vdp_regs[7];
  if (p == 0) {

    scr[0] = back;
    scr[1] = back;
    scr[2] = back;
    scr[3] = back;
    scr[4] = back;
    scr[5] = back;
    scr[6] = back;
    scr[7] = back;

    return;
  }

  scr[0] = PIX7(p) ? attrs | (PIX7(p)) : back;
  scr[1] = PIX6(p) ? attrs | (PIX6(p)) : back;
  scr[2] = PIX5(p) ? attrs | (PIX5(p)) : back;
  scr[3] = PIX4(p) ? attrs | (PIX4(p)) : back;
  scr[4] = PIX3(p) ? attrs | (PIX3(p)) : back;
  scr[5] = PIX2(p) ? attrs | (PIX2(p)) : back;
  scr[6] = PIX1(p) ? attrs | (PIX1(p)) : back;
  scr[7] = PIX0(p) ? attrs | (PIX0(p)) : back;


}

static inline __attribute__((always_inline)) void
draw_pattern_nofliph_planeAoverB(uint8_t *scr, uint32_t p, uint8_t attrs) {

  if (p == 0) return;

  if (attrs & PIXATTR_HIPRI) {

    if (PIX0(p)) scr[0] = attrs | (PIX0(p));
    if (PIX1(p)) scr[1] = attrs | (PIX1(p));
    if (PIX2(p)) scr[2] = attrs | (PIX2(p));
    if (PIX3(p)) scr[3] = attrs | (PIX3(p));
    if (PIX4(p)) scr[4] = attrs | (PIX4(p));
    if (PIX5(p)) scr[5] = attrs | (PIX5(p));
    if (PIX6(p)) scr[6] = attrs | (PIX6(p));
    if (PIX7(p)) scr[7] = attrs | (PIX7(p));

  } else {

    if (PIX0(p) && ((scr[0] & PIXATTR_HIPRI) == 0)) scr[0] = attrs | (PIX0(p));
    if (PIX1(p) && ((scr[1] & PIXATTR_HIPRI) == 0)) scr[1] = attrs | (PIX1(p));
    if (PIX2(p) && ((scr[2] & PIXATTR_HIPRI) == 0)) scr[2] = attrs | (PIX2(p));
    if (PIX3(p) && ((scr[3] & PIXATTR_HIPRI) == 0)) scr[3] = attrs | (PIX3(p));
    if (PIX4(p) && ((scr[4] & PIXATTR_HIPRI) == 0)) scr[4] = attrs | (PIX4(p));
    if (PIX5(p) && ((scr[5] & PIXATTR_HIPRI) == 0)) scr[5] = attrs | (PIX5(p));
    if (PIX6(p) && ((scr[6] & PIXATTR_HIPRI) == 0)) scr[6] = attrs | (PIX6(p));
    if (PIX7(p) && ((scr[7] & PIXATTR_HIPRI) == 0)) scr[7] = attrs | (PIX7(p));

  }
}

static inline __attribute__((always_inline)) void
draw_pattern_fliph_planeAoverB(uint8_t *scr, uint32_t p, uint8_t attrs) {

    if (p == 0) return;

    if (attrs & PIXATTR_HIPRI) {

    if (PIX7(p)) scr[0] = attrs | (PIX7(p));
    if (PIX6(p)) scr[1] = attrs | (PIX6(p));
    if (PIX5(p)) scr[2] = attrs | (PIX5(p));
    if (PIX4(p)) scr[3] = attrs | (PIX4(p));
    if (PIX3(p)) scr[4] = attrs | (PIX3(p));
    if (PIX2(p)) scr[5] = attrs | (PIX2(p));
    if (PIX1(p)) scr[6] = attrs | (PIX1(p));
    if (PIX0(p)) scr[7] = attrs | (PIX0(p));

  } else {

    if (PIX7(p) && ((scr[0] & PIXATTR_HIPRI) == 0)) scr[0] = attrs | (PIX7(p));
    if (PIX6(p) && ((scr[1] & PIXATTR_HIPRI) == 0)) scr[1] = attrs | (PIX6(p));
    if (PIX5(p) && ((scr[2] & PIXATTR_HIPRI) == 0)) scr[2] = attrs | (PIX5(p));
    if (PIX4(p) && ((scr[3] & PIXATTR_HIPRI) == 0)) scr[3] = attrs | (PIX4(p));
    if (PIX3(p) && ((scr[4] & PIXATTR_HIPRI) == 0)) scr[4] = attrs | (PIX3(p));
    if (PIX2(p) && ((scr[5] & PIXATTR_HIPRI) == 0)) scr[5] = attrs | (PIX2(p));
    if (PIX1(p) && ((scr[6] & PIXATTR_HIPRI) == 0)) scr[6] = attrs | (PIX1(p));
    if (PIX0(p) && ((scr[7] & PIXATTR_HIPRI) == 0)) scr[7] = attrs | (PIX0(p));

  }

}

/******************************************************************************
 *
 *  Draw  characters/8pixels in row
 *  with/without checking overdraw for pixels collision detection
 *  used for sprites and planes drawing
 *
 ******************************************************************************/
static inline __attribute__((always_inline))
void draw_pattern_sprite(uint8_t *scr, uint16_t name, int paty) {
#ifdef GWENESIS_MCD
  sprite_tile(scr, name, paty, 0);
  return;
#endif

  // uint16_t pat_addr = name << 5; //name * 32;
  // uint8_t pat_palette = BITS(name, 13, 2);
  // //unsigned int is_pat_pri = name & 0x8000;
  // uint8_t *pattern = VRAM + pat_addr;
 // uint8_t attrs = (pat_palette << 4) | ((name & 0x8000) ? PIXATTR_SPRITE_HIPRI : PIXATTR_SPRITE);
  uint8_t attrs = ( (name & 0x6000 ) >> 9 ) + ((name & 0x8000) >> 8) + PIXATTR_SPRITE;

  unsigned int  pattern;

  // Vertical flip ?
  // if (name & 0x1000)
  //   pattern += (7 - paty) * 4;
  // else
  //   pattern += paty * 4;

  // unsigned int  pattern;

  // Vertical flip ?
  if (name & 0x1000)
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + ((7 - paty) * 4)); //) pat_addr;
  else
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + (paty * 4));

  // Horizontal flip ?
  if (name & 0x0800)
    draw_pattern_fliph_sprite(scr, pattern, attrs);
  else
    draw_pattern_nofliph_sprite(scr, pattern, attrs);
}

static inline __attribute__((always_inline))
void draw_pattern_sprite_over_planes(uint8_t *scr, uint16_t name, int paty) {
#ifdef GWENESIS_MCD
  sprite_tile(scr, name, paty, 1);
  return;
#endif

  // uint16_t pat_addr = name << 5 ; //* 32;
  // int pat_palette = BITS(name, 13, 2);
  // int is_pat_pri = name & 0x8000;
  // uint8_t *pattern = VRAM + pat_addr;
  // uint8_t attrs = (pat_palette << 4) | (is_pat_pri ? PIXATTR_SPRITE_HIPRI : PIXATTR_SPRITE);

  // Vertical flip ?
  // if (name & 0x1000)
  //   pattern += (7 - paty) * 4;
  // else
  //   pattern += paty * 4;

  //uint8_t attrs = ( (name & 0x6000 ) >> 9 ) | ((name & 0x8000) ? PIXATTR_SPRITE_HIPRI : PIXATTR_SPRITE);
  uint8_t attrs = ( (name & 0x6000 ) >> 9 ) + ((name & 0x8000) >> 8) + PIXATTR_SPRITE;
  //uint8_t attrs = ( (name >>9) & 0x70 ) | PIXATTR_SPRITE;

  unsigned int  pattern;

  // Vertical flip ?
  if (name & 0x1000)
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + ((7 - paty) * 4)); //) pat_addr;
  else
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + (paty * 4));

  // Horizontal flip ?
  if (name & 0x0800)
    draw_pattern_fliph_sprite_over_planes (scr, pattern, attrs);
  else
    draw_pattern_nofliph_sprite_over_planes (scr, pattern, attrs);
}

static inline __attribute__((always_inline))
void draw_pattern_planeB(uint8_t *scr, uint16_t name, int paty) {
 // uint16_t pat_addr = name  << 5; // * 32;
 // uint8_t pat_palette = BITS(name, 13, 2);
 // unsigned int is_pat_pri = name & 0x8000;
  //uint8_t *pattern = VRAM + pat_addr;

  uint8_t attrs = ( (name & 0x6000 ) >> 9 ) + ((name & 0x8000) >> 8);

  unsigned int  pattern;

  // Vertical flip ?
  if (name & 0x1000)
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + ((7 - paty) * 4)); //) pat_addr;
  else
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + (paty * 4));

//  if ((*(unsigned int *)pattern) == 0 ) return;
 // uint8_t *pattern = VRAM + ((name << 5) & 0xFFFF); //) pat_addr;
  //uint32_t pattern = VRAM[(name & 0x07FF) << 5]; //) pat_addr;

  // Horizontal flip ?
  if (name & 0x0800)
    draw_pattern_fliph_planeB(scr, pattern, attrs);

  else
    draw_pattern_nofliph_planeB(scr, pattern, attrs);

}

static inline __attribute__((always_inline))
void draw_pattern_planeA(uint8_t *scr, uint16_t name, int paty) {
  // uint16_t pat_addr = name << 5; //* 32;
  // uint8_t pat_palette = BITS(name, 13, 2);
  // unsigned int is_pat_pri = name & 0x8000;
  // uint8_t *pattern = VRAM + pat_addr;

    uint8_t attrs = ( (name & 0x6000 ) >> 9 ) + ((name & 0x8000) >> 8);




  unsigned int  pattern;

  // Vertical flip ?
  // if (name & 0x1000)
  //   pattern += (7 - paty) * 4;
  // else
  //   pattern += paty * 4;

  // Vertical flip ?
  if (name & 0x1000)
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + ((7 - paty) * 4)); //) pat_addr;
  else
    pattern = *(unsigned int *)(VRAM + ((name & 0x07FF) << 5) + (paty * 4));

  // Horizontal flip ?
  if (name & 0x0800)
    draw_pattern_fliph_planeAoverB(scr, pattern, attrs);

  else
    draw_pattern_nofliph_planeAoverB(scr, pattern, attrs);

}

static  uint16_t ntwidth_x2;
static  uint16_t ntw_mask, nth_mask;

static inline __attribute__((always_inline))
void update_playfield_size(void)
{
  int ntwidth = BITS(gwenesis_vdp_regs[16], 0, 2);
  int ntheight = BITS(gwenesis_vdp_regs[16], 4, 2);
  ntwidth = (ntwidth + 1) * 32;
  ntheight = (ntheight + 1) * 32;
  ntw_mask = (uint16_t)(ntwidth - 1);
  nth_mask = (uint16_t)(ntheight - 1);
  ntwidth_x2 = (uint16_t)(ntwidth * 2);

  if (mode_h40)
    base_w = ((REG3_NAMETABLE_W & 0x1e) << 11);
  else
    base_w = ((REG3_NAMETABLE_W & 0x1f) << 11);
}

/******************************************************************************
 *
 *  Return the Horizontal scrolling
 *
 ******************************************************************************/

static inline __attribute__((always_inline))
unsigned int get_hscroll_vram(int line)
{

    int mode = REG11_HSCROLL_MODE;
    unsigned int table = REG13_HSCROLL_ADDRESS ;
    int idx;

    switch (mode)
    {
    case 0: // Full screen scrolling
        idx = 0;
        break;
    case 1: // First 8 lines
        idx = (line & 7);
        break;
    case 2: // Every row
        idx = (line & ~7);
        break;
    case 3: // Every line
        idx = line;
        break;
    }

    return table + idx*4;
}

void gwenesis_vdp_latch_line_scroll(int line)
{
  unsigned int base = get_hscroll_vram(line);
  latched_scroll_a = (uint16_t)(FETCH16VRAM(base + 0) & 0x3FF);
  latched_scroll_b = (uint16_t)(FETCH16VRAM(base + 2) & 0x3FF);
  memcpy(latched_vsram, VSRAM, sizeof(latched_vsram));
  latched_scroll_line = line;

  /* Latch the Window/Plane A split. We keep two lines of history: the split used
   * to render this line is the one captured two lines earlier, so a reg17 write
   * done by line L's H-INT only takes effect from line L+2 (matches GPGX). */
  prev_PlanA_firstcol = latched_PlanA_firstcol;
  prev_PlanA_lastcol = latched_PlanA_lastcol;
  prev_Window_firstcol = latched_Window_firstcol;
  prev_Window_lastcol = latched_Window_lastcol;

  latched_PlanA_firstcol = PlanA_firstcol;
  latched_PlanA_lastcol = PlanA_lastcol;
  latched_Window_firstcol = Window_firstcol;
  latched_Window_lastcol = Window_lastcol;
  latched_window_line = line;
}

/******************************************************************************
 *
 *  Render PLANE B on screen line
 *
 ******************************************************************************/
 //__attribute__((optimize("unroll-loops")))
static inline __attribute__((always_inline))
void draw_line_b(int line)
{
  uint8_t *scr  = &render_buffer[PIX_OVERFLOW];

  unsigned int ntaddr = REG4_NAMETABLE_B;
  uint16_t scrollx = (latched_scroll_line == line)
                         ? latched_scroll_b
                         : (uint16_t)(FETCH16VRAM(get_hscroll_vram(line) + 2) &
                                      0x3FF);
  uint16_t *vsram = (latched_scroll_line == line) ? &latched_vsram[1] : &VSRAM[1];
  uint8_t *end = scr + screen_width;

  //bool column_scrolling = BIT(gwenesis_vdp_regs[11], 2);
  const unsigned int column_scrolling = gwenesis_vdp_regs[11] & 0x4;

  // Invert horizontal scrolling (because it goes right, but we need to offset
  // of the first screen pixel)
  scrollx = -scrollx;
  uint8_t col = (scrollx >> 3) & ntw_mask;
  uint8_t patx = scrollx & 7;

  unsigned int numcell = 0;
  scr -= patx;
#ifdef GWENESIS_MCD
  /* as many tiles at a time as have the same vertical scroll */
  do {
    uint16_t scrolly = *vsram + line;
    uint8_t *to = column_scrolling && scr + 16 < end ? scr + 16 : end;
    plane_tiles_b(scr, to, ntaddr + ((scrolly >> 3) & nth_mask) * ntwidth_x2, col, ntw_mask, scrolly & 7);
    col = (col + 2) & ntw_mask;
    scr += 16;
    vsram += 2;
  } while (column_scrolling && scr < end);
#else
  while (scr < end) {
    // Calculate vertical scrolling for the current line
    uint16_t scrolly = *vsram + line;
    uint8_t row = (scrolly >> 3) & nth_mask;
    uint8_t paty = scrolly & 7;

   // unsigned int nt = ntaddr + row * (2 * ntwidth);
    unsigned int nt = ntaddr + row * ntwidth_x2;

    draw_pattern_planeB(scr, FETCH16VRAM(nt + col * 2), paty);
    col = (col + 1) & ntw_mask;
    scr += 8;
    numcell++;

    // If per-column scrolling is active, increment VSRAM pointer
    if (column_scrolling && (numcell & 1) == 0)
      vsram += 2;
    }
#endif
}
/******************************************************************************
 *
 *  Compute Window / Plane A horizontal split from the *current* value of
 *  register 17.  Games such as International Superstar Soccer Deluxe rewrite
 *  reg17 mid-frame (via H-INT) to confine the Window plane to the top/bottom
 *  HUD bands and expose Plane A in the middle of the screen.  Otherwise the
 *  Window plane would cover the whole frame and leak stale tiles (e.g. a
 *  pause / "ball out" overlay that is never cleared from the Window nametable).
 *
 *  Recomputed only when reg17 is written (see gwenesis_vdp_register_w) and once
 *  per frame in gwenesis_vdp_render_config(), mirroring GPGX's window_clip().
 *
 ******************************************************************************/
void gwenesis_vdp_compute_window_split(void)
{
  bool window_right = BIT(gwenesis_vdp_regs[17], 7);

  PlanA_firstcol = 0;
  PlanA_lastcol = screen_width;
  Window_firstcol = 0;
  Window_lastcol = 0;

  if (window_right) {
    Window_firstcol = REG17_WINDOW_HPOS * 16;
    Window_lastcol = screen_width;
    if (Window_firstcol > Window_lastcol)
      Window_firstcol = Window_lastcol;
    PlanA_firstcol = 0;
    PlanA_lastcol = Window_firstcol;
  } else {
    Window_firstcol = 0;
    Window_lastcol = REG17_WINDOW_HPOS * 16;
    if (Window_lastcol > screen_width)
      Window_lastcol = screen_width;
    PlanA_firstcol = Window_lastcol;
    PlanA_lastcol = screen_width;
  }
}

/******************************************************************************
 *
 *  Render PLANE A and Window on screen line
 *
 ******************************************************************************/
//_attribute__((optimize("unroll-loops")))
static inline __attribute__((always_inline))
void draw_line_aw(int line) {

  uint8_t *scr  = &render_buffer[PIX_OVERFLOW];

  unsigned int ntaddr = REG2_NAMETABLE_A;
  uint16_t scrollx = (latched_scroll_line == line)
                         ? latched_scroll_a
                         : (uint16_t)(FETCH16VRAM(get_hscroll_vram(line) + 0) &
                                      0x3FF);
  uint16_t *vsram = (latched_scroll_line == line) ? &latched_vsram[0] : &VSRAM[0];

  // Check if we are in the window region only
  // if it's the case, we cancel the plane A drawing
  int Window_line = REG18_WINDOW_VPOS * 8;
  //bool window_down = BIT(gwenesis_vdp_regs[18], 7);
  int window_down = gwenesis_vdp_regs[18] & 0x80;

  /* Use the split latched two lines earlier (honours the GPGX render-before-CPU
   * ordering plus the H-INT IRQ latency: a reg17 write by line L's H-INT only
   * takes effect from line L+2). Fall back to the live split if this line was
   * not latched (e.g. host-driven full-frame repaint). */
  int use_latched = (latched_window_line == line);
  int PlanA_first = use_latched ? prev_PlanA_firstcol : PlanA_firstcol;
  int PlanA_last  = use_latched ? prev_PlanA_lastcol  : PlanA_lastcol;
  int Window_last = use_latched ? prev_Window_lastcol : Window_lastcol;
  int Window_first = use_latched ? prev_Window_firstcol : Window_firstcol;

  if (window_down) {
    /* GPGX: window occupies line >= boundary when DOWN=1. */
    if (line >= Window_line) {
      PlanA_first = PlanA_last = 0;
      Window_last = screen_width;
      Window_first = 0;
    }
  } else {

    if (line < Window_line) {
      PlanA_first = PlanA_last = 0;
      Window_last = screen_width;
      Window_first = 0;
    }
  }

  // First draw A plane
  uint8_t *pos = scr + PlanA_first; // scr + screen_width;
  uint8_t *end = scr + PlanA_last;  // scr + screen_width

   //bool column_scrolling = BIT(gwenesis_vdp_regs[11], 2);
  const unsigned int column_scrolling = gwenesis_vdp_regs[11] & 0x4;

  // Invert horizontal scrolling (because it goes right, but we need to offset
  // of the first screen pixel).
  // When the Window plane occupies the left side (PlanA_first > 0), adjust the
  // starting column to match screen position PlanA_first, not position 0.
  scrollx = -scrollx;
  uint16_t adjusted_scrollx_a = (uint16_t)(scrollx + PlanA_first);
  uint8_t col = (adjusted_scrollx_a >> 3) & ntw_mask;
  uint8_t patx = adjusted_scrollx_a & 7;

  unsigned int numcell = 0;
  pos -= patx;
#ifdef GWENESIS_MCD
  /* as many tiles at a time as have the same vertical scroll */
  do {
    uint16_t scrolly = *vsram + line;
    uint8_t *to = column_scrolling && pos + 16 < end ? pos + 16 : end;
    plane_tiles_a(pos, to, ntaddr + ((scrolly >> 3) & nth_mask) * ntwidth_x2, col, ntw_mask, scrolly & 7);
    col = (col + 2) & ntw_mask;
    pos += 16;
    vsram += 2;
  } while (column_scrolling && pos < end);
#else
  while (pos < end) {
    // Calculate vertical scrolling for the current line
    uint16_t scrolly = *vsram + line;
    uint8_t row = (scrolly >> 3) & nth_mask;
    uint8_t paty = scrolly & 7;

   // unsigned int nt = ntaddr + row * (2 * ntwidth);
    unsigned int nt = ntaddr + row * ntwidth_x2;

    draw_pattern_planeA(pos, FETCH16VRAM(nt + col * 2), paty);

    col = (col + 1) & ntw_mask;
    pos += 8;
    numcell++;

    // If per-column scrolling is active, increment VSRAM pointer
    if (column_scrolling && (numcell & 1) == 0)
      vsram += 2;
  }
#endif

  // Second Draw Window Plane
  int row = line >> 3;
  int paty = line & 7;
  //int wdwidth = (screen_width == 320 ? 64 : 32);
  //unsigned int nt = base_w + row * 2 * wdwidth + Window_first / 4;

  int wdwidth_x2 = (screen_width == 320 ? 128 : 64);

  unsigned int nt = base_w + row * wdwidth_x2 + Window_first / 4;
  uint8_t *wpos = scr + Window_first;

#ifdef GWENESIS_MCD
  plane_tiles_a(wpos, wpos + (Window_last / 8 - Window_first / 8) * 8, nt, 0, 0x7F, paty);
#else
  for (int i = Window_first / 8; i < Window_last / 8; ++i) {
    draw_pattern_planeA(wpos, FETCH16VRAM(nt), paty);
    nt += 2;
    wpos += 8;
  }
#endif
}

/******************************************************************************
 *
 *  Render SPRITES on screen line
 *
 ******************************************************************************/

//__attribute__((optimize("unroll-loops")))
static inline __attribute__((always_inline)) 
void draw_sprites_over_planes(int line)
{
    uint8_t *scr;

    scr = &render_buffer[PIX_OVERFLOW];

   // uint8_t mask = mode_h40 ? 0x7E : 0x7F;
   // uint8_t *start_table = VRAM + ((gwenesis_vdp_regs[5] & mask) << 9);

    uint8_t *start_table = VRAM + REG5_SAT_ADDRESS;

    // This is both the size of the table as seen by the VDP
    // *and* the maximum number of sprites that are processed
    // (important in case of infinite loops in links).
    const int SPRITE_TABLE_SIZE     = (screen_width == 320) ?  80 :  64;
    const int MAX_SPRITES_PER_LINE  = (screen_width == 320) ?  20 :  16;
    const int MAX_PIXELS_PER_LINE   = (screen_width == 320) ? 320 : 256;

    bool masking = false, one_sprite_nonzero = false; // overdraw = false;
    int sidx = 0, num_sprites = 0, num_pixels = 0;
    for (int i = 0; (i < SPRITE_TABLE_SIZE) && sidx < (SPRITE_TABLE_SIZE); ++i)
    {
        uint8_t *table = start_table + sidx*8;
        uint8_t *cache = SAT_CACHE + sidx*8;
        //uint8_t *cache = start_table + sidx*8;
        

        int sy = (((cache[0] & 0x3) << 8) | cache[1]) & 0x1ff;
        int sx = (((table[6] & 0x3) << 8) | table[7]) & 0x1ff;
        uint16_t name = (table[4] << 8) | table[5];


        int sh = BITS(cache[2], 0, 2) + 1;
        int link = BITS(cache[3], 0, 7);

        int isflipv = table[4] & 0x10;
        int isfliph = table[4] & 0x8;

        int sw = BITS(table[2], 2, 2) + 1;

        sy -= 128;
        if ((line >= sy) && (line < sy+sh*8))
        {
            // Sprite masking: a sprite on column 0 masks
            // any lower-priority sprite, but with the following conditions
            //   * it only works from the second visible sprite on each line
            //   * if the previous line had a sprite pixel overflow, it
            //     works even on the first sprite
            // Notice that we need to continue parsing the table after masking
            // to see if we reach a pixel overflow (because it would affect masking
            // on next line).
            if (sx == 0)
            {
                if (one_sprite_nonzero || (sprite_overflow == line-1))
                    masking = true;
            }
            else
                one_sprite_nonzero = true;

            int row = (line - sy) >> 3;
            int paty = (line - sy) & 7;
            if (isflipv)
                row = sh - row - 1;

            sx -= 128;
            if ((sx > (-sw * 8)) && (sx < screen_width) && !masking) {

              name += row;

              if (isfliph) {
                name += sh * (sw - 1);
                for (int p = 0; (p < sw) && (num_pixels < MAX_PIXELS_PER_LINE); p++) {

                  draw_pattern_sprite_over_planes(scr + sx + p * 8, name, paty);
                  name -= sh;
                  num_pixels += 8;

                }
              } else {
                for (int p = 0; (p < sw) && (num_pixels < MAX_PIXELS_PER_LINE); p++) {

                  draw_pattern_sprite_over_planes(scr + sx + p * 8, name, paty);
                  name += sh;
                  num_pixels += 8;

                }
              }
            }
            else
                num_pixels += sw*8;

            if (num_pixels >= MAX_PIXELS_PER_LINE)
            {
                sprite_overflow = line;
                break;
            }
            if (++num_sprites >= MAX_SPRITES_PER_LINE)
                break;
        }

        if (link == 0) break;
        sidx = link;
    }

  //  if (overdraw)
  //      sprite_collision = true;
}
static inline __attribute__((always_inline)) 
void draw_sprites(int line)
{
  uint8_t *scr;

  scr = &sprite_buffer[PIX_OVERFLOW];

  // uint8_t mask = mode_h40 ? 0x7E : 0x7F;
  // uint8_t *start_table = VRAM + ((gwenesis_vdp_regs[5] & mask) << 9);

  uint8_t *start_table = VRAM + REG5_SAT_ADDRESS;

  // This is both the size of the table as seen by the VDP
  // *and* the maximum number of sprites that are processed
  // (important in case of infinite loops in links).
  const int SPRITE_TABLE_SIZE = (screen_width == 320) ? 80 : 64;
  const int MAX_SPRITES_PER_LINE = (screen_width == 320) ? 20 : 16;
  const int MAX_PIXELS_PER_LINE = (screen_width == 320) ? 320 : 256;

  bool masking = false, one_sprite_nonzero = false; // overdraw = false;
  int sidx = 0, num_sprites = 0, num_pixels = 0;
  for (int i = 0; i < SPRITE_TABLE_SIZE && sidx < SPRITE_TABLE_SIZE; ++i) {
    uint8_t *table = start_table + sidx * 8;
    uint8_t *cache = start_table + sidx * 8;

    //uint8_t *cache = SAT_CACHE + sidx * 8;

    int sy = (((cache[0] & 0x3) << 8) | cache[1]) & 0x1ff;
    int sx = (((table[6] & 0x3) << 8) | table[7]) & 0x1ff;
    uint16_t name = (table[4] << 8) | table[5];

    int sh = BITS(cache[2], 0, 2) + 1;
    int link = BITS(cache[3], 0, 7);

    int isflipv = table[4] & 0x10;
    int isfliph = table[4] & 0x8;

    int sw = BITS(table[2], 2, 2) + 1;

    sy -= 128;
    if (line >= sy && line < sy + sh * 8) {
      // Sprite masking: a sprite on column 0 masks
      // any lower-priority sprite, but with the following conditions
      //   * it only works from the second visible sprite on each line
      //   * if the previous line had a sprite pixel overflow, it
      //     works even on the first sprite
      // Notice that we need to continue parsing the table after masking
      // to see if we reach a pixel overflow (because it would affect masking
      // on next line).
      if (sx == 0) {
        if (one_sprite_nonzero || sprite_overflow == line - 1)
          masking = true;
      } else
        one_sprite_nonzero = true;

      int row = (line - sy) >> 3;
      int paty = (line - sy) & 7;
      if (isflipv)
        row = sh - row - 1;

      sx -= 128;
      if (sx > -sw * 8 && sx < screen_width && !masking) {

        name += row;

        if (isfliph) {
          name += sh * (sw - 1);
          for (int p = 0; p < sw && num_pixels < MAX_PIXELS_PER_LINE; p++) {

            draw_pattern_sprite(scr + sx + p * 8, name, paty);
            name -= sh;
            num_pixels += 8;
          }
        } else {
          for (int p = 0; p < sw && num_pixels < MAX_PIXELS_PER_LINE; p++) {

            draw_pattern_sprite(scr + sx + p * 8, name, paty);
            name += sh;
            num_pixels += 8;
          }
        }
      } else
        num_pixels += sw * 8;

      if (num_pixels >= MAX_PIXELS_PER_LINE) {
        sprite_overflow = line;
        break;
      }
      if (++num_sprites >= MAX_SPRITES_PER_LINE)
        break;
    }

    if (link == 0)
      break;
    sidx = link;
    }

  //  if (overdraw)
  //      sprite_collision = true;
}
/******************************************************************************
 *
 *  Parse PLANE A/B size,scrolling at the start of image rendering
 *
 ******************************************************************************/
//static unsigned short current_line[320];

void gwenesis_vdp_render_config()
{
#ifdef GWENESIS_MCD
    /* new frame: frame-relative FIFO read-out cycles start over (GPGX system.c) */
    extern unsigned int gwenesis_vdp_fifo_cycles[4];
    gwenesis_vdp_fifo_cycles[0] = gwenesis_vdp_fifo_cycles[1] = gwenesis_vdp_fifo_cycles[2] = gwenesis_vdp_fifo_cycles[3] = 0;
    /* a fill may go on into this frame */
    extern int gwenesis_vdp_dma_end;
    extern unsigned int lines_per_frame;
    gwenesis_vdp_dma_end -= (int)(lines_per_frame * VDP_CYCLES_PER_LINE);
    if (gwenesis_vdp_dma_end < 0) gwenesis_vdp_dma_end = 0;
#endif
    mode_h40 = REG12_MODE_H40;
    update_playfield_size();

    /* Initial Window/Plane A split for the frame.  It is then recomputed on
     * each reg17 write (gwenesis_vdp_register_w) so mid-frame reg17 changes
     * done through H-INT are honoured. */
    gwenesis_vdp_compute_window_split();
}

/******************************************************************************
 *
 *  Render a line on screen
 *  Get selected line and render it on screen processing each plane.
 *
 ******************************************************************************/

//#define CONV(b)   ((0b11 1110 0000 0000 0000 0000 0000 & b)>>10) | ((0b00000 1111 1100 0000 0000 & b)>>5) | ((0b0000000000011111 & b))
//#define SPACE(c)  ((0b00 0000 0000 1111 1000 0000 0000 & c)<<10) | ((0b00000 0000 0111 1110 0000 & c)<<5) | ((0b0000000000011111 & c))

#define CONV(b)   ((0x3e00000 & b)>>10) | ((0xfc00 & b)>>5) | ((0x1f & b))
#define SPACE(c)  ((0xe800 & c)<<10) | ((0x7e0 & c)<<5) | ((0x1f & c))

__attribute__((optimize("unroll-loops"))) static void
blit_4to5_line(uint16_t *in, uint16_t *out) {

  uint16_t *src_row = in;
  uint16_t *dest_row = out;
  for (int x_src = 0, x_dst = 0; x_src < 256; x_src += 4, x_dst += 5) {
    uint32_t b0 = SPACE(src_row[x_src]);
    uint32_t b1 = SPACE(src_row[x_src + 1]);
    uint32_t b2 = SPACE(src_row[x_src + 2]);
    uint32_t b3 = SPACE(src_row[x_src + 3]);

    dest_row[x_dst] = CONV(b0);
    dest_row[x_dst + 1] = CONV((b0 + b0 + b0 + b1) >> 2);
    dest_row[x_dst + 2] = CONV((b1 + b2) >> 1);
    dest_row[x_dst + 3] = CONV((b2 + b2 + b2 + b3) >> 2);
    dest_row[x_dst + 4] = CONV(b3);
  }
}

void gwenesis_vdp_render_line(int line)
{
  mode_h40 = REG12_MODE_H40;
  update_playfield_size();
  //mode_pal = REG1_PAL;

  vdpg_log(__FUNCTION__,": %3d",line);

  //unsigned int line = scan_line;
  //  if (line == 0) gwenesis_vdp_render_config();

  // interlace mode not implemented
  if (BITS(gwenesis_vdp_regs[12], 1, 2) != 0)
    return;

  if (line >= (REG1_PAL ? 240 : 224))
    return;


#ifdef GWENESIS_LUT8
  if (screen_buffer8) {
    uint8_t *out = &screen_buffer8[line * SCREEN_WIDTH];
    if (line == 0) lut8_first_line();
    else if (gwenesis_cram_touched) lut8_new_colours();
    gwenesis_cram_touched = 0;
    if (REG0_DISABLE_DISPLAY || REG1_DISP_ENABLED == 0) {
      /* black, or the background colour */
      memset(out, REG0_DISABLE_DISPLAY ? LUT8_BLACK : lut8_map[0], SCREEN_WIDTH);
      return;
    }
    if (MODE_SHI)
      memset(&sprite_buffer[PIX_OVERFLOW], 0, 320);
    draw_line_b(line);
    draw_line_aw(line);
    if (MODE_SHI)
      draw_sprites(line);
    else
      draw_sprites_over_planes(line);
    lut8_output(line, &render_buffer[PIX_OVERFLOW], &sprite_buffer[PIX_OVERFLOW]);
#ifndef GWENESIS_MCD
    if (lut8_mapped)
      for (int x = 0; x < SCREEN_WIDTH; x += 4) {
        uint32_t v = *(uint32_t *)(out + x);
        *(uint32_t *)(out + x) = lut8_map[v & 0xff] | lut8_map[(v >> 8) & 0xff] << 8 |
                                 lut8_map[(v >> 16) & 0xff] << 16 | (uint32_t)lut8_map[v >> 24] << 24;
      }
#endif
    return;
  }
#endif

    #ifdef TARGET_GNW
  
  screen_buffer_line = &screen_buffer[line * SCREEN_WIDTH];

  // Disable display >> black screen
  if (REG0_DISABLE_DISPLAY){
    memset(screen_buffer_line, 0, SCREEN_WIDTH*2);
    return;
  }

  // Display is not enabled. fill with background colour
  if (REG1_DISP_ENABLED == 0) {
    for (int px=0; px < 320;px++) 
      screen_buffer_line[px]=CRAM565[0];
    return;
  }
  #else

  // Disable display >> black screen
  if (REG0_DISABLE_DISPLAY){
    memset(screen, 0, SCREEN_WIDTH*3);
    return;
  }

  // Dsiaply is not enabled. fill with background colour
  if (REG1_DISP_ENABLED == 0) {
      uint16_t rgb565 = CRAM565[0];
      uint8_t r, g, b;
      r = (rgb565 & 0xF800) >> 8;
      g = (rgb565 & 0X07E0) >> 3;
      b = (rgb565 & 0x001F) << 3;

    for (int px=0; px < 320;px++) {
      screen[3*px]=r;
      screen[3*px+1]=g;
      screen[3*px+2]=b;
    }
    return;
  }

#endif

  uint8_t *pb = &render_buffer[PIX_OVERFLOW];
  uint8_t *ps = &sprite_buffer[PIX_OVERFLOW];

  if (MODE_SHI)
    memset(ps, 0, 320);

  draw_line_b(line);
  draw_line_aw(line);

  if (MODE_SHI)
    draw_sprites(line);
  else
    draw_sprites_over_planes(line);

#ifdef TARGET_GNW

  if (screen_width == 320) {
    /* Mode Highlight/shadow is enabled */
    if (MODE_SHI) {
      for (int x = 0; x < screen_width; x++) {
        uint8_t plane = pb[x];
        uint8_t sprite = ps[x];

        if ((plane & 0xC0) < (sprite & 0xC0)) {
          switch (sprite & 0x3F) {
          // Palette=3, Sprite=14 :> draw plane, force highlight
          case 0x3E:
            screen_buffer_line[x] = 0x8410 | CRAM565[plane] >> 1;
            break;
          // Palette=3, Sprite=15 :> draw plane, force shadow
          case 0x3F:
            screen_buffer_line[x] = CRAM565[plane] >> 1;
            break;
          // draw sprite, normal
          default:
            screen_buffer_line[x] = CRAM565[sprite];
            break;
          }
        } else {
          screen_buffer_line[x] = (plane & PIXATTR_HIPRI)
                                      ? CRAM565[plane]
                                      : (CRAM565[plane] >> 1);
        }
      }

      /* Normal mode*/
    } else {

      uint32_t *video_out = (uint32_t *)&screen_buffer_line[0];

      for (int x = 0; x < screen_width; x += 2) {

        // screen_buffer_line[x] = CRAM565[pb[x]];
        //  2 pixels : 32 bits write  access is faster
        *video_out++ = CRAM565[pb[x]] | CRAM565[pb[x + 1]] << 16;
      }
    }
    /* upscale mode H32 to H40 */
  } else {

    uint16_t buffer_line_H32[256];

    /* Mode Highlight/shadow is enabled */
    if (MODE_SHI) {
      for (int x = 0; x < screen_width; x++) {
        uint8_t plane = pb[x];
        uint8_t sprite = ps[x];

        if ((plane & 0xC0) < (sprite & 0xC0)) {
          switch (sprite & 0x3F) {
          // Palette=3, Sprite=14 :> draw plane, force highlight
          case 0x3E:
            buffer_line_H32[x] = 0x8410 | CRAM565[plane] >> 1;
            break;
          // Palette=3, Sprite=15 :> draw plane, force shadow
          case 0x3F:
            buffer_line_H32[x] = CRAM565[plane] >> 1;
            break;
          // draw sprite, normal
          default:
            buffer_line_H32[x] = CRAM565[sprite];
            break;
          }
        } else {
          buffer_line_H32[x] = (plane & PIXATTR_HIPRI)
                                   ? CRAM565[plane]
                                   : (CRAM565[plane] >> 1);
        }
      }

      /* Normal mode*/
    } else {

      for (int x = 0; x < screen_width; x++)
        buffer_line_H32[x] = CRAM565[pb[x]];
    }

    uint16_t scaled_buffer_line[320];
    
    blit_4to5_line(buffer_line_H32, scaled_buffer_line);

    uint32_t *video_out = (uint32_t *)&screen_buffer_line[0];

    for (int x = 0; x < 320; x += 2) {

      // screen_buffer_line[x] = CRAM565[pb[x]];
      //  2 pixels : 32 bits write  access is faster
      *video_out++ = scaled_buffer_line[x] | scaled_buffer_line[x + 1] << 16;
    }
  }
#else
  uint16_t rgb565;
  uint16_t tmp_line[320];
  uint16_t scaled_line[320];

  /* Mode Highlight/shadow is enabled */
  if (MODE_SHI) {
    for (int x = 0; x < screen_width; x++) {
      uint8_t plane = pb[x];
      uint8_t sprite = ps[x];

      if ((plane & 0xC0) < (sprite & 0xC0) ) {
        switch (sprite & 0x3F) {
        // Palette=3, Sprite=14 :> draw plane, force highlight
        case 0x3E:
          rgb565 = 0x8410 | CRAM565[plane] >> 1;
          break;
        // Palette=3, Sprite=15 :> draw plane, force shadow
        case 0x3F:
          rgb565 = CRAM565[plane] >> 1;
          break;
        // draw sprite, normal
        default:
          rgb565 = CRAM565[sprite];
          break;
        }
      } else {
        rgb565 = (plane & PIXATTR_HIPRI) ? CRAM565[plane]
                                         : (CRAM565[plane] >> 1);
      }
      tmp_line[x]=rgb565;
      /*
      uint8_t r, g, b;
      r = (rgb565 & 0xF800) >> 8;
      g = (rgb565 & 0X07E0) >> 3;
      b = (rgb565 & 0x001F) << 3;
      int pixel = ((240 - screen_height) / 2 + (line)) * 320 + (x) +
                  (320 - screen_width) / 2;
      screen[pixel * 4 + 2] = r;
      screen[pixel * 4 + 1] = g;
      screen[pixel * 4 + 0] = b;
      */
    }

    /* Normal mode*/
  } else {
    for (int x = 0; x < screen_width; x++) {
      tmp_line[x]=CRAM565[pb[x]];

      /*
      rgb565 = CRAM565[pb[x]];
      uint8_t r, g, b;
      r = (rgb565 & 0xF800) >> 8;
      g = (rgb565 & 0X07E0) >> 3;
      b = (rgb565 & 0x001F) << 3;

      int pixel = ((240 - screen_height) / 2 + (line)) * 320 + (x) +
                  (320 - screen_width) / 2;
      screen[pixel * 4 + 2] = r;
      screen[pixel * 4 + 1] = g;
      screen[pixel * 4 + 0] = b;
      */
    }
  }
  // Mode H32  horizontal upscale 256 >>> 320
  if ( screen_width == 256) {

  blit_4to5_line(tmp_line,scaled_line);

  // RGB565 to RGB24
  for (int x = 0; x < 320; x++) {
    uint8_t r, g, b;
    r = (scaled_line[x] & 0xF800) >> 8;
    g = (scaled_line[x] & 0X07E0) >> 3;
    b = (scaled_line[x] & 0x001F) << 3;
    int pixel = ((240 - screen_height) / 2 + (line)) * 320 + (x); // + (320 - screen_width) / 2;
    screen[pixel * 4 + 2] = r;
    screen[pixel * 4 + 1] = g;
    screen[pixel * 4 + 0] = b;
  }
  // Mode H40
  } else {

  // RGB565 to RGB24
  for (int x = 0; x < 320; x++) {
    uint8_t r, g, b;
    r = (tmp_line[x] & 0xF800) >> 8;
    g = (tmp_line[x] & 0X07E0) >> 3;
    b = (tmp_line[x] & 0x001F) << 3;
    int pixel = ((240 - screen_height) / 2 + (line)) * 320 + (x);// + (320 - screen_width) / 2;
    screen[pixel * 4 + 2] = r;
    screen[pixel * 4 + 1] = g;
    screen[pixel * 4 + 0] = b;
  }
  }


#endif
}


void gwenesis_vdp_gfx_save_state(FILE *file) {
  fwrite((unsigned char *)render_buffer, sizeof(render_buffer), 1, file);
  fwrite((unsigned char *)sprite_buffer, sizeof(sprite_buffer), 1, file);
  fwrite((unsigned char *)&mode_h40, SS_SIZE(mode_h40), 1, file);
  fwrite((unsigned char *)&mode_pal, SS_SIZE(mode_pal), 1, file);
  fwrite((unsigned char *)&screen_width, SS_SIZE(screen_width), 1, file);
  fwrite((unsigned char *)&screen_height, SS_SIZE(screen_height), 1, file);
  fwrite((unsigned char *)&sprite_overflow, SS_SIZE(sprite_overflow), 1, file);
  fwrite((unsigned char *)&sprite_collision, SS_SIZE(sprite_collision), 1, file);
  fwrite((unsigned char *)&base_w, SS_SIZE(base_w), 1, file);
  fwrite((unsigned char *)&PlanA_firstcol, SS_SIZE(PlanA_firstcol), 1, file);
  fwrite((unsigned char *)&PlanA_lastcol, SS_SIZE(PlanA_lastcol), 1, file);
  fwrite((unsigned char *)&Window_firstcol, SS_SIZE(Window_firstcol), 1, file);
  fwrite((unsigned char *)&Window_lastcol, SS_SIZE(Window_lastcol), 1, file);
}

void gwenesis_vdp_gfx_load_state(FILE *file, int ss_version) {
  (void)ss_version;
  fread((unsigned char *)render_buffer, sizeof(render_buffer), 1, file);
  fread((unsigned char *)sprite_buffer, sizeof(sprite_buffer), 1, file);
  fread((unsigned char *)&mode_h40, SS_SIZE(mode_h40), 1, file);
  fread((unsigned char *)&mode_pal, SS_SIZE(mode_pal), 1, file);
  fread((unsigned char *)&screen_width, SS_SIZE(screen_width), 1, file);
  fread((unsigned char *)&screen_height, SS_SIZE(screen_height), 1, file);
  fread((unsigned char *)&sprite_overflow, SS_SIZE(sprite_overflow), 1, file);
  fread((unsigned char *)&sprite_collision, SS_SIZE(sprite_collision), 1, file);
  fread((unsigned char *)&base_w, SS_SIZE(base_w), 1, file);
  fread((unsigned char *)&PlanA_firstcol, SS_SIZE(PlanA_firstcol), 1, file);
  fread((unsigned char *)&PlanA_lastcol, SS_SIZE(PlanA_lastcol), 1, file);
  fread((unsigned char *)&Window_firstcol, SS_SIZE(Window_firstcol), 1, file);
  fread((unsigned char *)&Window_lastcol, SS_SIZE(Window_lastcol), 1, file);
}

#ifdef GWENESIS_MCD
/******************************************************************************
 *
 *  Lines drawn late. A line is drawn with the VDP as its CPUs leave it, and
 *  with the scroll there was before them. While nobody writes to the VDP the
 *  lines can wait, and be drawn one after another: with the code in the cache
 *  each takes half the time (Game & Watch, code in external flash). Words for
 *  the VRAM wait too: some games write them the whole frame (Batman Returns).
 *
 ******************************************************************************/
#include "mcd_prof.h"
extern int scan_line;
unsigned char gwenesis_vdp_lines_wait;      /* a write to the VDP draws the lines that wait */
static int lines_from;                      /* the first of them */
unsigned char gwenesis_vdp_line_open;       /* the line of the CPUs is to be drawn, and is not yet */

unsigned int *gwenesis_vdp_queue;
int gwenesis_vdp_queue_n, gwenesis_vdp_queue_max, gwenesis_vdp_queue_line = -1;
static int queue_done;

void gwenesis_vdp_set_queue(unsigned int *room, int entries)
{
  gwenesis_vdp_queue = room;
  gwenesis_vdp_queue_max = entries - 1;     /* (a word may take two) */
}

/* the words of the queue written before a line */
static inline void queue_apply(int line)
{
  typedef uint16_t __attribute__((may_alias)) u16;
  int i = queue_done;
  unsigned int sat = REG5_SAT_ADDRESS;
  for (; i < gwenesis_vdp_queue_n; i++) {
    unsigned int e = gwenesis_vdp_queue[i], a;
    if (e & QUEUE_LINE) {
      if ((int)(e & 0xFFFF) >= line) break;
      continue;
    }
    a = e >> 16 << 1;
    *(u16 *)&VRAM[a] = (uint16_t)e;
    if (a - sat < REG5_SAT_SIZE) *(u16 *)((uint8_t *)SAT_CACHE + (a - sat)) = (uint16_t)e;
  }
  queue_done = i;
}

static void queue_empty(void)
{
  queue_apply(0xFFFF);
  queue_done = gwenesis_vdp_queue_n = 0;
  gwenesis_vdp_queue_line = -1;
}

static void lines_draw(int to)
{
  PROF_ENTER(PROF_VDP);
  for (; lines_from < to; lines_from++) {
    queue_apply(lines_from);
    gwenesis_vdp_latch_line_scroll(lines_from);
    queue_apply(lines_from + 1);
    gwenesis_vdp_render_line(lines_from);
  }
  PROF_LEAVE();
}

void gwenesis_vdp_line_start(int line)
{
  if (line == 0) lines_from = 0;
  gwenesis_vdp_lines_wait = 1;
  gwenesis_vdp_line_open = 1;
}

/* before a write that cannot wait: the lines above, and this one's scroll */
void gwenesis_vdp_lines_sync(void)
{
  gwenesis_vdp_lines_wait = 0;
  lines_draw(scan_line);
  queue_apply(scan_line);
  gwenesis_vdp_latch_line_scroll(scan_line);
  queue_empty();
}

/* before a colour, or the display off, that comes when the beam is already in
 * the line: it is for the next one, and this one is drawn without it. Mortal
 * Kombat's film changes the palette at every line, with the display off, from
 * the end of one to the start of the next. */
void gwenesis_vdp_line_now(void)
{
  if (gwenesis_vdp_lines_wait) gwenesis_vdp_lines_sync();
  gwenesis_vdp_line_open = 0;
  PROF_ENTER(PROF_VDP);
  gwenesis_vdp_render_line(scan_line);
  PROF_LEAVE();
}

void gwenesis_vdp_line_end(int line)
{
  if (!gwenesis_vdp_lines_wait) {           /* written to: it cannot wait */
    if (gwenesis_vdp_line_open) gwenesis_vdp_line_now();
    lines_from = line + 1;
  }
  gwenesis_vdp_lines_wait = 0;
  gwenesis_vdp_line_open = 0;
}

void gwenesis_vdp_lines_end(int height)
{
  lines_draw(height);
  queue_empty();
}
#endif
