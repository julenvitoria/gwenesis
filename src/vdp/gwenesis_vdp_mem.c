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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "m68k.h"
#include "ym2612.h"
#include "gwenesis_vdp.h"
#include "gwenesis_io.h"
#include "gwenesis_bus.h"
#include "gwenesis_sn76489.h"
#include "gwenesis_savestate.h"

#ifdef LINUX_EMU
#include <assert.h>
#endif

#ifdef TARGET_GNW
#pragma GCC optimize("Ofast")
#endif

#define VDP_MEM_DISABLE_LOGGING 1

#if !VDP_MEM_DISABLE_LOGGING
#include <stdarg.h>
void vdpm_log(const char *subs, const char *fmt, ...) {
  extern int frame_counter;
  extern int scan_line;

  va_list va;

  printf("%06d:%03d :[%s] vc:%04x hc:%04x hv:%04x ", frame_counter, scan_line, subs,gwenesis_vdp_vcounter(),gwenesis_vdp_hcounter(),gwenesis_vdp_hvcounter());

  va_start(va, fmt);
  vfprintf(stdout, fmt, va);
  va_end(va);
  printf("\n");
}
#else
	#define vdpm_log(...)  do {} while(0)
#endif

//#define _DMA_TRACE_

/* Setup VDP Memories */


#if defined(TARGET_GNW) && defined(GWENESIS_MCD)
  /* Mega-CD: the platform sets VRAM (64 KB) before the first frame */
  unsigned char* VRAM;
#elif defined(TARGET_GNW)
  static uint8_t vram[1024*64] __attribute__((aligned(4)));
  unsigned char* VRAM = vram;
#else
  unsigned char VRAM[VRAM_MAX_SIZE];
#endif

unsigned short CRAM[CRAM_MAX_SIZE];           // CRAM - Palettes
#ifdef GWENESIS_LUT8
extern unsigned char gwenesis_cram_touched;   // a colour written: gwenesis_vdp_gfx.c, second palette
#define CRAM_TOUCHED() (gwenesis_cram_touched = 1)
#else
#define CRAM_TOUCHED() ((void)0)
#endif
#ifdef GWENESIS_MCD
/* what the picture gets after the first 860 cycles of a line (a colour, the
   display off or on) is for the next one, as in Genesis Plus GX, that draws a
   line before its CPUs run: this one is drawn first */
extern unsigned char gwenesis_vdp_line_open;  /* gwenesis_vdp_gfx.c */
void gwenesis_vdp_line_now(void);
#define LINE_BEGUN() do { if (gwenesis_vdp_line_open && m68k_cycles_master() > system_clock + 860) gwenesis_vdp_line_now(); } while (0)
#else
#define LINE_BEGUN() ((void)0)
#endif
unsigned char SAT_CACHE[SAT_CACHE_MAX_SIZE];  // Sprite cache
unsigned char gwenesis_vdp_regs[REG_SIZE];    // Registers
unsigned short fifo[FIFO_SIZE];               // Fifo
unsigned short CRAM565[CRAM_MAX_SIZE * 4];    // CRAM - Palettes
unsigned short VSRAM[VSRAM_MAX_SIZE];         // VSRAM - Scrolling

// Define VDP control code and set initial code
static unsigned char code_reg = 0;
// Define VDP control address and set initial address
static unsigned short address_reg = 0;
// Define VDP control pending and set initial state
int command_word_pending = 0;
// Define VDP status and set initial status value
unsigned short gwenesis_vdp_status = 0x3C00 | STATUS_FIFO_EMPTY;

extern int scan_line;

// Define DMA
//static unsigned int dma_length;
//static unsigned int dma_source;
// Define and set DMA FILL pending as initial state
 int dma_fill_pending = 0;

// Define HVCounter latch and set initial state
static int hvcounter_latch = 0;
static int hvcounter_latched = 0;

int hint_pending;

extern int system_clock;
extern unsigned int lines_per_frame;
extern unsigned int screen_height;
extern int frame_counter;

// Define VIDEO MODE
extern int mode_pal;

extern int sprite_overflow;
extern bool sprite_collision;

// Store last address r/w
//static unsigned int gwenesis_vdp_laddress_r=0;
//unsigned int gwenesis_vdp_laddress_w=0;

//static int DMA_RUN=0;

// 16 bits access to VRAM
#define FETCH16(A) ( ( (*(unsigned short *)&VRAM[(A)]) >> 8 ) | ( (*(unsigned short *)&VRAM[(A)]) << 8 ) )


/******************************************************************************
 *
 *  SEGA 315-5313 Reset
 *  Clear all volatile memory
 *
 ******************************************************************************/

int m68k_irq_acked(int irq) {

  /* VINT has higher priority (Fatal Rewind) */
  if (REG1_VBLANK_INTERRUPT && (gwenesis_vdp_status & STATUS_VIRQPENDING))
  {
    /* Clear VINT pending flag */
    gwenesis_vdp_status &= ~STATUS_VIRQPENDING;

    if (hint_pending && REG0_LINE_INTERRUPT)
      m68k_set_irq(4);
    else
      m68k_set_irq(0);

  }
  else
  {
  /* Clear HINT pending flag */
  hint_pending = 0;

   /* Update IRQ status */
   m68k_set_irq(0);
  }

  return M68K_INT_ACK_AUTOVECTOR;
}


void gwenesis_vdp_reset() {
  memset(VRAM, 0, VRAM_MAX_SIZE);
  memset(SAT_CACHE, 0, sizeof(SAT_CACHE));
  memset(CRAM, 0, sizeof(CRAM));
  memset(CRAM565, 0, sizeof(CRAM565));
  memset(VSRAM, 0, sizeof(VSRAM));
  memset(gwenesis_vdp_regs, 0, sizeof(gwenesis_vdp_regs));
  command_word_pending = 0;
  address_reg = 0;
  code_reg = 0;
  hint_pending = 0;
  // _vcounter = 0;
  gwenesis_vdp_status = 0x3C00 | STATUS_FIFO_EMPTY;
  if (mode_pal)
    gwenesis_vdp_status |= STATUS_PAL;
  // //line_counter_interrupt = 0;
  hvcounter_latched = 0;

  // register the M68K interrupt
  m68k_set_int_ack_callback(m68k_irq_acked);
}


/******************************************************************************
 *
 *  SEGA 315-5313 HCOUNTER
 *  Process SEGA 315-5313 HCOUNTER based on M68K Cycles
 *
 ******************************************************************************/
//static inline __attribute__((always_inline))
int gwenesis_vdp_hcounter()
{
    int elapsed = m68k_cycles_master() - system_clock;
    if (elapsed < 0)
        elapsed = 0;
    elapsed %= (int)VDP_CYCLES_PER_LINE;
    int pixclk;

    // Accurate 9-bit hcounter emulation, from timing posted here:
    // http://gendev.spritesmind.net/forum/viewtopic.php?p=17683#17683
    if (REG12_MODE_H40)
    {
        pixclk = elapsed * 420 / (int)VDP_CYCLES_PER_LINE;
        pixclk += 0xD;
        if (pixclk >= 0x16D)
            pixclk += 0x1C9 - 0x16D;
    }
    else
    {
        pixclk = elapsed * 342 / (int)VDP_CYCLES_PER_LINE;
        pixclk += 0xB;
        if (pixclk >= 0x128)
            pixclk += 0x1D2 - 0x128;
    }

    return pixclk & 0x1FF;
}

static int vdp_vc_from_phy_line(int phy_line)
{
  int vc = phy_line;
  int version_pal = mode_pal;

  if (version_pal && mode_pal && (vc > (REG1_PAL ? 0x10A : 0x102)))
    vc = phy_line - 57;
  else if (version_pal && (mode_pal == 0) && (vc >= 259))
    vc = phy_line - 42;
  else if ((version_pal == 0) && (vc >= 235))
        vc = phy_line - 6;
#ifdef LINUX_EMU
  assert(vc < 0x200);
#endif
  return vc;
}

/******************************************************************************
 *
 *  SEGA 315-5313 VCOUNTER
 *  Process SEGA 315-5313 VCOUNTER based on M68K Cycles
 *
 ******************************************************************************/
//static inline __attribute__((always_inline))
int gwenesis_vdp_vcounter()
{
    /* GPGX-style VC: anchored to scan_line, advanced when elapsed cycles reach
     * the next line (for HV-counter port reads during m68k_run). */
    int elapsed = m68k_cycles_master() - system_clock;
    if (elapsed < 0)
        elapsed = 0;
    int delta = elapsed / (int)VDP_CYCLES_PER_LINE;
    int phy_line = ((int)scan_line + delta) % (int)lines_per_frame;

    return vdp_vc_from_phy_line(phy_line);
}
/******************************************************************************
 *
 *  SEGA 315-5313 HVCOUNTER
 *  Process SEGA 315-5313 HVCOUNTER based on HCOUNTER and VCOUNTER
 *
 ******************************************************************************/
//static inline __attribute__((always_inline))
unsigned short gwenesis_vdp_hvcounter()
{
    /* H/V Counter */
    if (hvcounter_latched == 1)
        return hvcounter_latch;

    int hc = gwenesis_vdp_hcounter();
    int vc = gwenesis_vdp_vcounter();
#ifdef LINUX_EMU
    assert(vc < 512);
    assert(hc < 512);
#endif

    return ((vc & 0xFF) << 8) | (hc >> 1);

}

//static inline __attribute__((always_inline))
bool vblank(void)
{
    /* GPGX: VBLANK flag forced when display is blanked (reg1 bit 6 clear). */
    if (REG1_DISP_ENABLED == 0)
        return true;

    /* The frame loop sets and clears it, by lines. Not from the V counter: with
     * the cycles it comes one line early (Shadow of the Beast II, Formula One),
     * and in PAL it goes back below 0xE0 in the middle of the VBLANK. */
    return (gwenesis_vdp_status & STATUS_VBLANK) != 0;
}

/******************************************************************************
 *
 *   SEGA 315-5313 Set Register
 *   Write an value to specified register
 *
 ******************************************************************************/
static inline unsigned int vdp_dma_blank_stall_cycles(unsigned int dma_len_words)
{
  /* Genesis Plus GX dma_timing[]: blank / display-off = 166 (H32) or 204 (H40)
   * bytes per scanline for 68K→VDP.  VRAM transfers count length in words
   * (2 bytes); CRAM/VSRAM length is already in words with adjusted slot count. */
  unsigned int bytes_per_line = REG12_MODE_H40 ? 204u : 166u;
  int dest = code_reg & 0x0F;

  if (dest == 0 || dest == 4) {
    bytes_per_line = REG12_MODE_H40 ? 198u : 161u;
    return dma_len_words * (unsigned int)VDP_CYCLES_PER_LINE / bytes_per_line;
  }
  return dma_len_words * 2u * (unsigned int)VDP_CYCLES_PER_LINE / bytes_per_line;
}

static inline unsigned int vdp_dma_stall_cap(unsigned int stall)
{
  if (stall == 0)
    return 0;

  unsigned int frame_end =
      (unsigned int)lines_per_frame * (unsigned int)VDP_CYCLES_PER_LINE;
  unsigned int cpu_pos = (unsigned int)m68k_cycles_master();

  if (cpu_pos >= frame_end)
    return 0;
  {
    unsigned int max_stall = frame_end - cpu_pos;
    if (stall > max_stall)
      return max_stall;
  }
  return stall;
}

static inline void vdp_dma_apply_stall(unsigned int stall)
{
  stall = vdp_dma_stall_cap(stall);
  if (stall > 0)
    m68k.cycles += (int)stall;
}

/* The line interrupt and the vertical one stay pending until the 68000 takes
 * them. Their enable bits only say whether it sees them: one turned on with its
 * interrupt pending lets it in after the next instruction, one turned off takes
 * it away (Genesis Plus GX, vdp_reg_w()). The vertical one goes first. */
static __attribute__((noinline)) void vdp_irq_enable(int turned)
{
    int level = REG1_VBLANK_INTERRUPT && (gwenesis_vdp_status & STATUS_VIRQPENDING) ? 6
              : REG0_LINE_INTERRUPT && hint_pending ? 4 : 0;
    if (level == turned)
        m68k_set_irq_delay(level);
    else
        m68k_set_irq(level);
}

static inline __attribute__((always_inline)) void gwenesis_vdp_register_w(int reg, unsigned char value)
{
    // Mode4 is not emulated yet. Anyway, access to registers > 0xA is blocked.
    if ((BIT(gwenesis_vdp_regs[0x1], 2)==0) && reg > 0xA)
        return;

    unsigned char changed = gwenesis_vdp_regs[reg] ^ value;
    if (reg == 1 && (changed & 0x40)) LINE_BEGUN();
    gwenesis_vdp_regs[reg] = value;
    vdpm_log(__FUNCTION__, "reg:%02d <- %02x", reg, value);


    // Writing a register clear the first command word
    // (see sonic3d intro wrong colors, and vdpfifotesting)
    code_reg &= ~0x3;

    switch (reg)
    {
    case 0:

        if (REG0_HVLATCH && (hvcounter_latched == 0))
        {
            hvcounter_latch = gwenesis_vdp_hvcounter();
            hvcounter_latched = 1;
           //printf("HVcounter latched:%x\n",hvcounter_latch);
        }
        else if ((REG0_HVLATCH ==0) && (hvcounter_latched == 1)){
          //printf("HVcounter released\n");
          hvcounter_latched = 0;
        }

        if ((changed & 0x10) && hint_pending)
            vdp_irq_enable(4);

        break;

    case 1:
        if ((changed & 0x20) && (gwenesis_vdp_status & STATUS_VIRQPENDING))
            vdp_irq_enable(6);

        break;

    case 17:
        /* Window/Plane A horizontal split changes: recompute now so that
         * mid-frame reg17 rewrites (H-INT) take effect on the following lines
         * (e.g. ISS Deluxe HUD/pause overlay). Mirrors GPGX window_clip(). */
        gwenesis_vdp_compute_window_split();
        break;
    }
}

/******************************************************************************
 *
 *  Simulate FIFO
 *
 ******************************************************************************/
 static inline __attribute__((always_inline))
void push_fifo(unsigned int value)
{
    fifo[3] = fifo[2];
    fifo[2] = fifo[1];
    fifo[1] = fifo[0];
    fifo[0] = value;
}

/******************************************************************************
 *
 *   SEGA 315-5313 VRAM Write
 *   Write an value to VRAM on specified address
 *
 ******************************************************************************/
static inline __attribute__((always_inline))
void gwenesis_vdp_vram_write(unsigned int address, unsigned int value)
{
  VRAM[address] = value;

  // Update internal SAT Cache
  // used in Castlevania Bloodlines
  if (address >= REG5_SAT_ADDRESS && address < REG5_SAT_ADDRESS + REG5_SAT_SIZE)
    SAT_CACHE[address - REG5_SAT_ADDRESS] = value;
}

#ifdef GWENESIS_MCD
/* VRAM fill and VRAM copy: the bytes are written at once, but the VDP says "DMA
 * busy" for as long as they take. The 68000 is free meanwhile and games wait on
 * that bit: the Japanese Mega-CD BIOS 1.00 clears 64 KB and then uses the Word-RAM
 * that the sub CPU has had time to give back, and Chuck Rock's intro copies 25600
 * bytes for each drawing, five frames that set its pace. One byte per access slot:
 * 16/18 a line with the display on, 166/204 blanked; a copy, which reads and
 * writes, half of that (Genesis Plus GX dma_timing). */
int gwenesis_vdp_dma_end;                   /* 68000 cycle (frame-relative); <= 0: none */

/* the bytes a line from a cycle on, and for how many lines */
static int vdp_dma_rate(int at, int *lines)
{
  int n = (at / VDP_CYCLES_PER_LINE + (int)screen_height) % (int)lines_per_frame;   /* the frame starts at vblank */
  int shown = REG1_DISP_ENABLED && n < (int)screen_height;

  *lines = (!REG1_DISP_ENABLED ? 0x10000 : shown ? (int)screen_height : (int)lines_per_frame) - n;
  return (shown ? (REG12_MODE_H40 ? 18 : 16) : (REG12_MODE_H40 ? 204 : 166)) >> (REG23_DMA_TYPE == 3);
}

static __attribute__((noinline)) void vdp_dma_busy(int bytes)
{
  const int line = VDP_CYCLES_PER_LINE;
  int at = (int)m68k.cycles, lines, rate;

  while (rate = vdp_dma_rate(at, &lines), bytes > lines * rate) {
    bytes -= lines * rate;
    at += lines * line;
  }
  gwenesis_vdp_dma_end = at + bytes * line / rate;
}
#endif

#ifdef GWENESIS_MCD
/* When this frame's vertical interrupt comes (68000 clock; 0x7FFFFFFF: it has come).
 * Its flag goes up in the middle of an instruction. If that one is reading the
 * status it sees the flag, before the interrupt comes and clears it: a game that
 * waits for the flag with the interrupt on needs it (Genesis Plus GX: Ex-Mutants,
 * Tyrant, Marvel Land). */
int gwenesis_vdp_vint_at = 0x7FFFFFFF;
#ifdef CPU68K
#define READ_CYCLES (8 * 7)              /* of the instruction: not known, the shortest */
#else
extern int m68k_main_cycles(void);
#define READ_CYCLES m68k_main_cycles()
#endif
#endif

static inline __attribute__((always_inline)) 
unsigned short status_register_r(void)
{
    unsigned short status = gwenesis_vdp_status; // & 0xF800;
   // unsigned short status = gwenesis_vdp_status;// & 0xFC00;

    int hc = gwenesis_vdp_hcounter();
   // int vc = gwenesis_vdp_vcounter();

    // TODO: FIFO not emulated
    status |= STATUS_FIFO_EMPTY;

    /* Recompute VBLANK from beam position; do not inherit stale bit from
     * gwenesis_vdp_status (frame loop sets it during vblank only). */
    status &= (unsigned short)~STATUS_VBLANK;
    if (vblank())
        status |= STATUS_VBLANK;

    // HBLANK bit (see Nemesis doc, as linked in hcounter())
    if (REG12_MODE_H40)
    {
        if (hc < 0xA || hc >= 0x166)
            status |= STATUS_HBLANK;
    }
    else
    {
        if (hc < 0x9 || hc >= 0x126)
            status |= STATUS_HBLANK;
    }

    if (sprite_overflow)
        status |= STATUS_SPRITEOVERFLOW;
    if (sprite_collision)
        status |= STATUS_SPRITECOLLISION;

    /* Hardware clears sprite collision flag on status read. */
    sprite_collision = false;

    if (mode_pal)
       status |= STATUS_PAL;

#ifdef GWENESIS_MCD
    if ((int)m68k.cycles < gwenesis_vdp_dma_end)
       status |= STATUS_DMAPROGRESS;
    if ((int)m68k.cycles + READ_CYCLES >= gwenesis_vdp_vint_at)
       status |= STATUS_VIRQPENDING;
#endif

    // reading the status clears the pending flag for command words
    command_word_pending = 0;

    //gwenesis_vdp_status = status;

   // printf("VDP status read:%04X H?%d V?%d line=%d\n",status, status & STATUS_HBLANK ,status & STATUS_VBLANK,scan_line);
    return status;
}
/******************************************************************************
 *
 *   SEGA 315-5313 Get Register
 *   Read an value from specified register
 *
 ******************************************************************************/
unsigned int gwenesis_vdp_get_reg(int reg)
{
    return gwenesis_vdp_regs[reg];
}

/******************************************************************************
 *
 *   SEGA 315-5313 DMA Fill
 *   DMA process to fill memory
 *
 ******************************************************************************/
static inline __attribute__((always_inline)) 
void gwenesis_vdp_dma_fill(unsigned short value)
{
  //vdpm_log(__FUNCTION__,"@%x len:%x val:%x",REG21_DMA_SRCADDR_LOW,REG19_DMA_LENGTH,value);
  int dma_length = REG19_DMA_LENGTH;

  // This address is not required for fills,
  // but it's still updated by the DMA engine.
  unsigned short src_addr_low = REG21_DMA_SRCADDR_LOW;

  if (dma_length == 0)
    dma_length = 0xFFFF;

#ifdef GWENESIS_MCD
  vdp_dma_busy(dma_length);
#endif

    /*
    vdpm_log(__FUNCTION__, "DMA %s fill: dst:%04x, length:%d, increment:%d, value=%02x",
        (code_reg&0xF)==1 ? "VRAM" : ( (code_reg&0xF)==3 ? "CRAM" : "VSRAM"),
        address_reg, dma_length, REG15_DMA_INCREMENT, value>>8);
        */
        
  switch (code_reg & 0xF) {
  case 0x1:
    do {
      gwenesis_vdp_vram_write((address_reg ^ 1) & 0xFFFF, value >> 8);
      address_reg += REG15_DMA_INCREMENT;
      src_addr_low++;
    } while (--dma_length);
    break;
  case 0x3: // undocumented and buggy, see vdpfifotesting
    LINE_BEGUN();
    do {
      CRAM[(address_reg & 0x7f) >> 1] = fifo[3];
      CRAM_TOUCHED();

      unsigned short pixel;
      // Blue >> 9 << 2
      pixel = (fifo[3] & 0xe00) >> 7;
      // Green  >> 5 << 5 << 3
      pixel |= (fifo[3] & 0x0e0) << 3;
      // Red  >>1 << 11 << 2
      pixel |= (fifo[3] & 0x00e) << 12;

      // pixel_shadow = pixel >> 1;
      // pixel_highlight = pixel_shadow | 0x8410;

      // Normal pixel values when SHI is not enabled
      CRAM565[(address_reg & 0x7f) >> 1] = pixel;
      CRAM565[0x40 + ((address_reg & 0x7f) >> 1)] = pixel;
      CRAM565[0x80 + ((address_reg & 0x7f) >> 1)] = pixel;
      CRAM565[0xC0 + ((address_reg & 0x7f) >> 1)] = pixel;

      address_reg += REG15_DMA_INCREMENT;
      address_reg &= 0x7F;
      src_addr_low++;
    } while (--dma_length);
    break;
  case 0x5: // undocumented and buggy, see vdpfifotesting:
    do {
      VSRAM[(address_reg & 0x7f) >> 1] = fifo[3] & 0x03FF;
      address_reg += REG15_DMA_INCREMENT;
      address_reg &= 0x7F;
      src_addr_low++;
    } while (--dma_length);
    break;
  default:
    printf("Invalid code during DMA fill\n");
  }


  // Clear DMA length at the end of transfer
  gwenesis_vdp_regs[19] = gwenesis_vdp_regs[20] = 0;

  // Update DMA source address after end of transfer
  gwenesis_vdp_regs[21] = src_addr_low & 0xFF;
  gwenesis_vdp_regs[22] = src_addr_low >> 8;

  // gwenesis_vdp_regs[21] = src_addr_low >> 1 & 0xFF;
  // gwenesis_vdp_regs[22] = src_addr_low >> 9 & 0xFF;
  // gwenesis_vdp_regs[23] = src_addr_low >> 17 & 0xFF;

}

#ifdef GWENESIS_MCD
/* DMA to the VRAM, the usual kind: from memory that is read directly, to an
 * even address, increment 2. Copies what it can in blocks (up to the end of
 * the 64 KB of either side) and returns the words done; the caller's loop
 * does the rest, if any. Same result as that loop: the VRAM, the SAT cache
 * and the FIFO. */
typedef uint16_t __attribute__((may_alias)) vdp_u16;
typedef uint32_t __attribute__((may_alias, aligned(2))) vdp_u32;   /* (memcpy() is a call) */
static int vdp_dma_vram_block(unsigned int src_addr, int length)
{
  int done = 0;
  if (REG15_DMA_INCREMENT != 2 || (address_reg & 1)) return 0;
  while (length > 0) {
    const unsigned char *src;
    unsigned int dst = address_reg & 0xFFFF, so = src_addr & 0xFFFF;
    if (src_addr & 0x800000) {
      src = M68K_RAM + so;
    } else {
      cpu_memory_map *m = &m68k.memory_map[(src_addr >> 16) & 0xFF];
      if (m->read16) break;
      src = m->base + so;
    }
    unsigned int bytes = (unsigned int)length * 2;
    if (bytes > 0x10000 - so) bytes = 0x10000 - so;
    if (bytes > 0x10000 - dst) bytes = 0x10000 - dst;
    unsigned char *d = VRAM + dst;
    unsigned int n = bytes;
    for (; n >= 8; n -= 8, src += 8, d += 8) {   /* swap the bytes of each word */
      uint32_t a = ((const vdp_u32 *)src)[0], b = ((const vdp_u32 *)src)[1];
      a = ((a >> 8) & 0x00FF00FFu) | ((a & 0x00FF00FFu) << 8);
      b = ((b >> 8) & 0x00FF00FFu) | ((b & 0x00FF00FFu) << 8);
      ((vdp_u32 *)d)[0] = a;
      ((vdp_u32 *)d)[1] = b;
    }
    for (; n; n -= 2, src += 2, d += 2) {
      d[0] = src[1];
      d[1] = src[0];
    }
    for (int i = bytes >= 8 ? 4 : (int)bytes / 2; i > 0; i--)   /* the last words */
      push_fifo(*(const unsigned short *)(src - 2 * i));
    /* the part in the sprite table */
    {
      unsigned int sat = REG5_SAT_ADDRESS, from = dst > sat ? dst : sat, to = dst + bytes;
      if (to > sat + REG5_SAT_SIZE) to = sat + REG5_SAT_SIZE;
      if (from < to) memcpy((unsigned char *)SAT_CACHE + (from - sat), VRAM + from, to - from);
    }
    address_reg += bytes;
    src_addr += bytes;
    length -= bytes / 2;
    done += bytes / 2;
  }
  return done;
}
#endif

/******************************************************************************
 *
 *   SEGA 315-5313 DMA M68K
 *   DMA process to copy from m68k to memory
 *
 ******************************************************************************/
static inline __attribute__((always_inline)) 
void gwenesis_vdp_dma_m68k()
{

    int dma_length = REG19_DMA_LENGTH;

    // This address is not required for fills,
    // but it's still updated by the DMA engine.
    unsigned short src_addr_low = REG21_DMA_SRCADDR_LOW;
    unsigned int src_addr_high = REG23_DMA_SRCADDR_HIGH;
    unsigned int src_addr = (src_addr_high | src_addr_low) << 1;
    unsigned int value;

    if (dma_length == 0)
        dma_length = 0xFFFF;

    /*
    vdpm_log(__FUNCTION__,"DMA M68k->%s copy: src:%04x, dst:%04x, length:%d, increment:%d",
        (code_reg&0xF)==1 ? "VRAM" : ( (code_reg&0xF)==3 ? "CRAM" : "VSRAM"),
        (src_addr_high | src_addr_low) << 1, address_reg, dma_length, REG15_DMA_INCREMENT);
    */

    /* Source is : 
        68K_RAM if dma_source_high == 0x00FF : FETCH16RAM(dma_source_low << 1)
        68K_ROM otherwise                    : memory_map read16 on src_addr
    */

/* Read a 16-bit word from the M68K address space for DMA purposes.
 * Uses the memory_map table so SSF2/mirror/QuackShot base pointers are honoured
 * without any conditional branches. */
#ifdef GWENESIS_MCD
/* Mega-CD: Word-RAM in 1M mode has handlers (cell image area). */
#define DMA_READ16(addr) ({ \
    cpu_memory_map *m_ = &m68k.memory_map[((addr) >> 16) & 0xFF]; \
    m_->read16 ? m_->read16((addr) & 0xFFFFFF) : *(uint16 *)(m_->base + ((addr) & 0xFFFF)); })
#else
#define DMA_READ16(addr) \
    *(uint16 *)(m68k.memory_map[((addr) >> 16) & 0xFF].base + ((addr) & 0xFFFF))
#endif

    /* Source is 68K RAM */
    if ( src_addr & 0x800000) {

      switch (code_reg & 0xF) {

      case 0x1: // dest is VRAM
#ifdef GWENESIS_MCD
        {
          int done = vdp_dma_vram_block(src_addr, dma_length);
          src_addr += 2 * done;
          dma_length -= done;
        }
        if (dma_length)
#endif
        do {
          value = FETCH16RAM( src_addr );
          push_fifo(value);
          gwenesis_vdp_vram_write((address_reg)&0xFFFF, value >> 8);
          gwenesis_vdp_vram_write((address_reg ^ 1) & 0xFFFF, value & 0xFF);
          address_reg += REG15_DMA_INCREMENT;
          src_addr += 2;
        } while (--dma_length);
        break;

      case 0x3: // dest is CRAM
        LINE_BEGUN();
        do {
          value = FETCH16RAM( src_addr );
          push_fifo(value);
          CRAM[(address_reg & 0x7f) >> 1] = value;
          CRAM_TOUCHED();

          unsigned short pixel;
         // unsigned short pixel_shadow, pixel_highlight;
          // Blue >> 9 << 2
          pixel = (value & 0xe00) >> 7;
          // Green  >> 5 << 5 << 3
          pixel |= (value & 0x0e0) << 3;
          // Red  >>1 << 11 << 2
          pixel |= (value & 0x00e) << 12;

          // Normal pixel values when SHI is not enabled
          // add mirror 0x80 when high priority flag is set
          CRAM565[(address_reg & 0x7f) >> 1] = pixel;
          CRAM565[0x40 + ((address_reg & 0x7f) >> 1)] = pixel;
          CRAM565[0x80 + ((address_reg & 0x7f) >> 1)] = pixel;
          CRAM565[0xC0 + ((address_reg & 0x7f) >> 1)] = pixel;

          address_reg += REG15_DMA_INCREMENT;
          address_reg &= 0x7F;
          src_addr += 2;
        } while (--dma_length);
        break;

      case 0x5: // dest is VSRAM

        do {
          value = FETCH16RAM( src_addr );
          push_fifo(value);
          VSRAM[(address_reg & 0x7f) >> 1] = value & 0x03FF;
          address_reg += REG15_DMA_INCREMENT;
          address_reg &= 0x7F;
          src_addr += 2;
        } while (--dma_length);
        break;
      default: // dest in unknown
        break;
      }

    /* source is 68K ROM */
    } else {
#ifdef GWENESIS_MCD
      /* Mega-CD Word-RAM ($200000-$3FFFFF) is read with one word of delay:
       * the VDP first writes what was on the bus, and the last source word
       * is dropped (Genesis Plus GX vdp_ctrl.c). */
      if ((src_addr & 0xE00000) == 0x200000 && dma_length > 1) {
        address_reg += REG15_DMA_INCREMENT;
        dma_length--;
      }
#endif

     // unsigned int dma_source_address = (dma_source_high | dma_source_low) << 1; 

      switch (code_reg & 0xF) {

      case 0x1: // dest is VRAM

#ifdef GWENESIS_MCD
        {
          int done = vdp_dma_vram_block(src_addr, dma_length);
          src_addr += 2 * done;
          dma_length -= done;
        }
        if (dma_length)
#endif
        do {
          value = DMA_READ16(src_addr);
          push_fifo(value);
          gwenesis_vdp_vram_write((address_reg)&0xFFFF, value >> 8);
          gwenesis_vdp_vram_write((address_reg ^ 1) & 0xFFFF, value & 0xFF);
          address_reg += REG15_DMA_INCREMENT;
          src_addr += 2;
        } while (--dma_length);
        break;

      case 0x3: // dest is CRAM
        LINE_BEGUN();

        do {
          value = DMA_READ16(src_addr);
          push_fifo(value);
          CRAM[(address_reg & 0x7f) >> 1] = value;
          CRAM_TOUCHED();

          unsigned short pixel;
       //   unsigned short pixel_shadow, pixel_highlight;
          // Blue >> 9 << 2
          pixel = (value & 0xe00) >> 7;
          // Green  >> 5 << 5 << 3
          pixel |= (value & 0x0e0) << 3;
          // Red  >>1 << 11 << 2
          pixel |= (value & 0x00e) << 12;

        //   pixel_shadow = pixel >> 1;
        //   pixel_highlight = pixel_shadow | 0x8410;

          // Normal pixel values when SHI is not enabled
          // add mirror 0x80 when high priority flag is set
          CRAM565[(address_reg & 0x7f) >> 1] = pixel;
          CRAM565[0x40 + ((address_reg & 0x7f) >> 1)] = pixel;
          CRAM565[0x80 + ((address_reg & 0x7f) >> 1)] = pixel;
          CRAM565[0xC0 + ((address_reg & 0x7f) >> 1)] = pixel;

          address_reg += REG15_DMA_INCREMENT;
          address_reg &= 0x7F;
          src_addr += 2;
        } while (--dma_length);
        break;

      case 0x5: // dest is VSRAM

        do {
          value = DMA_READ16(src_addr);
          push_fifo(value);
          VSRAM[(address_reg & 0x7f) >> 1] = value & 0x03FF;
          address_reg += REG15_DMA_INCREMENT;
          address_reg &= 0x7F;
          src_addr += 2;
        } while (--dma_length);
        break;
      default: // dest in unknown
        break;
      }

    }

    // Update DMA source address after end of transfer
    gwenesis_vdp_regs[21] = src_addr & 0xFF; //src_addr_low & 0xFF;
    gwenesis_vdp_regs[22] = (src_addr >> 8 ) & 0xFF; //src_addr_low >> 8;

    // Clear DMA length at the end of transfer
    gwenesis_vdp_regs[19] = gwenesis_vdp_regs[20] = 0;

}
/******************************************************************************
 *
 *   SEGA 315-5313 DMA Copy
 *   DMA process to copy from memory to memory
 *
 ******************************************************************************/
static inline __attribute__((always_inline))
void gwenesis_vdp_dma_copy()
{
   // DMA_RUN=1;

    int dma_length = REG19_DMA_LENGTH;
    unsigned short src_addr_low = REG21_DMA_SRCADDR_LOW;
    //vdpm_log(__FUNCTION__,"length:%x src:%x",dma_length,src_addr_low);
#ifdef GWENESIS_MCD
    if (dma_length == 0)
        dma_length = 0x10000;
    vdp_dma_busy(dma_length);
#endif

    do
    {
        unsigned short value = VRAM[src_addr_low ^ 1];
        gwenesis_vdp_vram_write(address_reg ^ 1, value);

        address_reg += REG15_DMA_INCREMENT;
        src_addr_low++;
    } while (--dma_length);

    // Update DMA source address after end of transfer
    gwenesis_vdp_regs[21] = src_addr_low & 0xFF;
    gwenesis_vdp_regs[22] = src_addr_low >> 8;

    // Clear DMA length at the end of transfer
    gwenesis_vdp_regs[19] = gwenesis_vdp_regs[20] = 0;

}

/******************************************************************************
 *
 *   SEGA 315-5313 read data R16
 *   Read an data value from mapped memory on specified address
 *   and return as word
 *
 ******************************************************************************/
static inline __attribute__((always_inline))
unsigned int gwenesis_vdp_read_data_port_16()
{
    enum
    {
        CRAM_BITMASK = 0x0EEE,
        VSRAM_BITMASK = 0x07FF,
        VRAM8_BITMASK = 0x00FF
    };
    unsigned int value;
    command_word_pending = 0;
#ifdef GWENESIS_MCD
    if (gwenesis_vdp_queue_n) gwenesis_vdp_lines_sync();
#endif

    //if (code_reg & 1) /* check if write is set */
   // {
        switch (code_reg & 0xF)
        {
        case 0x0:
            // No byteswapping here
            value = VRAM[(address_reg)&0xFFFE] << 8;
            value |= VRAM[(address_reg | 1) & 0xFFFF];
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0xFFFF;
            //vdpm_log(__FUNCTION__,"%04x",value);

            return value;
        case 0x4:
            if (((address_reg & 0x7f) >> 1) >= 0x28)
                value = VSRAM[0];
            else
                value = VSRAM[(address_reg & 0x7f) >> 1];
            value = (value & VSRAM_BITMASK) | (fifo[3] & ~VSRAM_BITMASK);
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0x7F;
            // vdpm_log(__FUNCTION__,"%04x",value);

            return value;
        case 0x8:
            value = CRAM[(address_reg & 0x7f) >> 1];
            value = (value & CRAM_BITMASK) | (fifo[3] & ~CRAM_BITMASK);
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0x7F;
            // vdpm_log(__FUNCTION__,"%04x",value);

            return value;
        case 0xC: /* 8-Bit memory access */
            value = VRAM[(address_reg ^ 1) & 0xFFFF];
            value = (value & VRAM8_BITMASK) | (fifo[3] & ~VRAM8_BITMASK);
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0xFFFF;
            // vdpm_log(__FUNCTION__,"%04x",value);

            return value;
        default:
            printf("unhandled gwenesis_vdp_read_data_port_16(%x)\n", address_reg);
            return 0xFF;
        }
   // }
  //  return 0x00;
}


/******************************************************************************
 *
 *   SEGA 315-5313 write to control port
 *   Write an control value to SEGA 315-5313 control port
 *
 ******************************************************************************/
static inline __attribute__((always_inline))
void gwenesis_vdp_control_port_write(unsigned int value)
{
    //vdpm_log(__FUNCTION__,"%04x",value);

  if (command_word_pending == 1) {
    // second half of the command word
    code_reg &= ~0x3C;
    code_reg |= (value >> 2) & 0x3C;
    address_reg &= 0x3FFF;
    address_reg |= value << 14;
    command_word_pending = 0;
    //vdpm_log(__FUNCTION__,"command word 2nd code:%x address:%x", code_reg, address_reg);


    // DMA trigger
    if (code_reg & (1<<5)) {

      // Check master DMA enable, otherwise skip
      if (REG1_DMA_ENABLED == 0)
        return;

      // gwenesis_vdp_status |= 0x2;
      switch (REG23_DMA_TYPE) {
      case 0:
      case 1: {
        int dma_len = REG19_DMA_LENGTH;
        if (dma_len == 0) dma_len = 0x10000;

        gwenesis_vdp_dma_m68k();

        /* Bus stall: M68K is halted during DMA.
         *
         * Three cases:
         *  - Display OFF (any line): all VDP slots free → fast rate (~167/line).
         *    Needed so that display-toggle raster effects (e.g. Formula One) let
         *    the CPU re-enable display at the right scan line.
         *  - Active display + display ON: only ~16 slots/line available → slow
         *    rate.  Needed to correctly time per-line scroll DMA (e.g. European
         *    Club Soccer).
         *  - VBlank + display ON: no stall.  Hardware-accurate but games are
         *    already designed around this and adding a stall here costs VBlank
         *    CPU time unnecessarily, causing slowdowns in games like Earthion.
         */
        {
          unsigned int stall = 0;
          if (!REG1_DISP_ENABLED) {
            /* Display blanked: all VRAM slots available (GPGX blank row). */
            stall = vdp_dma_blank_stall_cycles((unsigned int)dma_len);
          } else if (scan_line < (int)screen_height) {
            /* Active display + display ON: ~16 VRAM slots/line.
             * A large DMA may overflow past the end of active display and
             * continue into VBlank (167 slots/line there).  Compute the stall
             * piecewise so that the carry-over into the next frame stays small
             * (otherwise the inter-frame normalization "m68k.cycles -= system_clock"
             * leaves the CPU stalled for the first N lines of the next frame,
             * which breaks HINT-based raster effects in games like Landstalker). */
            int active_lines_left = (int)screen_height - scan_line;
            int words_in_active   = active_lines_left * 16;
            if (dma_len <= words_in_active) {
              /* Entire DMA fits within remaining active display. */
              stall = (unsigned int)dma_len * (unsigned int)(VDP_CYCLES_PER_LINE / 16);
            } else {
              /* DMA spills into VBlank: active portion consumes all remaining
               * active-display lines, remainder goes at the fast VBlank rate. */
              unsigned int active_stall  = (unsigned int)active_lines_left * VDP_CYCLES_PER_LINE;
              unsigned int vblank_words  = (unsigned int)(dma_len - words_in_active);
              unsigned int vblank_bytes_per_line = REG12_MODE_H40 ? 204u : 166u;
              unsigned int vblank_stall  =
                  vblank_words * 2u * (unsigned int)VDP_CYCLES_PER_LINE / vblank_bytes_per_line;
              stall = active_stall + vblank_stall;
            }
          }
          vdp_dma_apply_stall(stall);
        }
        break;
      }

      case 2:

        // VRAM fill will trigger on next data port write
        dma_fill_pending = 1;
        break;

      case 3:

        gwenesis_vdp_dma_copy();
        break;
      }
    }
    return;
  }
      if ((value >> 14) == 2) {

    gwenesis_vdp_register_w((value >> 8) & 0x1F, value & 0xFF);
    return;
  }

  // Anything else is treated as first half of the command word
  // We directly update the code reg and address reg
  code_reg &= ~0x3;
  code_reg |= value >> 14;
  address_reg &= ~0x3FFF;
  address_reg |= value & 0x3FFF;
  command_word_pending = 1;
 // vdpm_log(__FUNCTION__,"command word 1st code:%x address:%x", code_reg, address_reg);
}

/******************************************************************************
 *
 *   SEGA 315-5313 write data W16
 *   Write an data value to mapped memory on specified address
 *
 ******************************************************************************/
#ifdef GWENESIS_MCD
/* VDP FIFO: during active display with the display on, the 68000 can only
 * write the data port at the VDP's access slots (16 or 18 per line) and waits
 * when the 4-entry FIFO is full. Mega-CD games time their two CPUs against
 * this (Batman Returns' title clears VRAM by hand while the sub CPU loads PCM
 * samples). Genesis Plus GX vdp_ctrl.c, vdp_68k_data_w_m5(). */
#define FIFO_MCPL VDP_CYCLES_PER_LINE
static const int fifo_timing_h32[] = {
  230, 510, 810, 970, 1130, 1450, 1610, 1770, 2090, 2250, 2410, 2730, 2890, 3050, 3350, 3370,
  FIFO_MCPL + 230, FIFO_MCPL + 510, FIFO_MCPL + 810, FIFO_MCPL + 970,
  FIFO_MCPL + 1130, FIFO_MCPL + 1450, FIFO_MCPL + 1610, FIFO_MCPL + 1770,
  FIFO_MCPL + 2090, FIFO_MCPL + 2250, FIFO_MCPL + 2410, FIFO_MCPL + 2730 };
static const int fifo_timing_h40[] = {
  352, 820, 948, 1076, 1332, 1460, 1588, 1844, 1972, 2100, 2356, 2484, 2612, 2868, 2996, 3124, 3364, 3380,
  FIFO_MCPL + 352, FIFO_MCPL + 820, FIFO_MCPL + 948, FIFO_MCPL + 1076,
  FIFO_MCPL + 1332, FIFO_MCPL + 1460, FIFO_MCPL + 1588, FIFO_MCPL + 1844,
  FIFO_MCPL + 1972, FIFO_MCPL + 2100, FIFO_MCPL + 2356, FIFO_MCPL + 2484 };
unsigned int gwenesis_vdp_fifo_cycles[4];   /* read-out cycle of each FIFO entry (frame-relative) */
static int fifo_w_idx;

static inline void vdp_fifo_wait(void)
{
  if ((gwenesis_vdp_status & STATUS_VBLANK) || !REG1_DISP_ENABLED)
    return;
  int cycles = (int)m68k.cycles;
  if (cycles < (int)gwenesis_vdp_fifo_cycles[(fifo_w_idx + 3) & 3]) {
    /* FIFO full: the 68000 waits for the oldest entry */
    if (cycles < (int)gwenesis_vdp_fifo_cycles[fifo_w_idx])
      m68k.cycles = ((gwenesis_vdp_fifo_cycles[fifo_w_idx] + 6) / 7) * 7;
    cycles = gwenesis_vdp_fifo_cycles[(fifo_w_idx + 3) & 3];
  }
  const int *t = REG12_MODE_H40 ? fifo_timing_h40 : fifo_timing_h32;
  int slot = 0;
  cycles -= system_clock;
  /* the 68000 may be lines ahead of the VDP (after a long wait): find the slot
     in the line it is on. The table only covers one line and the next's start;
     searching past it read whatever followed it (on the console, code in flash:
     a huge time, and the 68000 stopped for good -- Sonic CD's first level). */
  int line_off = 0;
  if (cycles < 0) cycles = 0;
  else if (cycles >= FIFO_MCPL) { line_off = (cycles / FIFO_MCPL) * FIFO_MCPL; cycles -= line_off; }
  /* (from the slot of the last write: they come in order within a line) */
  static int last_slot;
  slot = last_slot;
  if (slot && cycles < t[slot - 1]) slot = 0;
  while (cycles >= t[slot]) slot++;
  last_slot = slot;
  /* VRAM takes two slots per word (byte access) */
  int byte_access = ((code_reg & 0x0F) < 0x03);
  gwenesis_vdp_fifo_cycles[fifo_w_idx] = system_clock + line_off + t[slot + byte_access];
  fifo_w_idx = (fifo_w_idx + 1) & 3;
}
#endif

static inline __attribute__((always_inline))
void gwenesis_vdp_write_data_port_16(unsigned int value)
{
      vdpm_log(__FUNCTION__,"%04x",value);
#ifdef GWENESIS_MCD
    vdp_fifo_wait();
#endif

    command_word_pending = 0;

    push_fifo(value);

        switch (code_reg & 0xF)
        {
        case 0x1: /* VRAM write */
        case 0x9:
            //vdpm_log(__FUNCTION__,"VRAM write : addr:%x increment:%d value:%04x",
             // address_reg, REG15_DMA_INCREMENT, value);
#ifdef GWENESIS_MCD
            if (!(address_reg & 1)) {   /* (a word, and the sprite table is even too) */
              unsigned int a_ = address_reg & 0xFFFF, v_ = __builtin_bswap16(value);
              if (gwenesis_vdp_lines_wait) {
                if (gwenesis_vdp_queue_line != scan_line) {
                  gwenesis_vdp_queue_line = scan_line;
                  gwenesis_vdp_queue[gwenesis_vdp_queue_n++] = QUEUE_LINE | scan_line;
                }
                gwenesis_vdp_queue[gwenesis_vdp_queue_n++] = a_ << 15 | v_;
              } else {
              *(vdp_u16 *)(VRAM + a_) = v_;
              if (a_ - REG5_SAT_ADDRESS < REG5_SAT_SIZE)
                *(vdp_u16 *)((unsigned char *)SAT_CACHE + (a_ - REG5_SAT_ADDRESS)) = v_;
              }
            } else
#endif
            {
            gwenesis_vdp_vram_write(address_reg& 0xFFFF, (value >> 8) & 0xFF);
            gwenesis_vdp_vram_write((address_reg^1)& 0xFFFF, (value)&0xFF);
            }
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0xFFFF;

            break;
        case 0x3: /* CRAM write */
        case 0x7:
            //vdpm_log(__FUNCTION__,"CRAM write : addr:%x increment:%d value:%04x",
             // address_reg, REG15_DMA_INCREMENT, value);
            LINE_BEGUN();
            CRAM[(address_reg & 0x7f) >> 1] = value;
            CRAM_TOUCHED();

            unsigned short pixel;
            //unsigned short pixel_shadow,pixel_highlight;

            // Blue >> 9 << 2
            pixel = (value & 0xe00) >> 7; 
            // Green  >> 5 << 5 << 3
            pixel |= (value & 0x0e0) << 3;
            // Red  >>1 << 11 << 2
            pixel |= (value & 0x00e) << 12;

            // Normal pixel values when SHI is not enabled
            CRAM565[(address_reg & 0x7f) >> 1] = pixel;
            CRAM565[0x40 + ((address_reg & 0x7f) >> 1)] = pixel;
            CRAM565[0x80 + ((address_reg & 0x7f) >> 1)] = pixel;
            CRAM565[0xC0 + ((address_reg & 0x7f) >> 1)] = pixel;

            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0x7F;

            break;
        case 0x5: /* VSRAM write */
            //vdpm_log(__FUNCTION__,"VSRAM write : addr:%x increment:%d value:%04x",
            //  address_reg, REG15_DMA_INCREMENT, value);
           // printf("write dataport 16: VSRAM@%04x:%04x\n",address_reg,value);
            VSRAM[(address_reg & 0x7f) >> 1] = value & 0X03FF;
            address_reg += REG15_DMA_INCREMENT;
            address_reg &= 0x7F;
            break;
        case 0x0:
        case 0x4:
        case 0x8: // Write operation after setting up
                  // Makes Compatible with Alladin and Ecco 2
            break;
        default:
            printf("VDP Data Port invalid: %x\n", code_reg & 0xF);
        }

    /* if a DMA is scheduled, do it */
    if (dma_fill_pending)
    {
        dma_fill_pending = 0;
        gwenesis_vdp_dma_fill(value);
        return;
    }
}

/******************************************************************************
 *
 *   SEGA 315-5313 Get Status
 *   Return current VDP Status
 *
 ******************************************************************************/
unsigned int gwenesis_vdp_get_status()
{
    return gwenesis_vdp_status;
}


/******************************************************************************
 *
 *   SEGA 315-5313 read from memory R8
 *   Read an value from mapped memory on specified address
 *   and return as byte
 *
 ******************************************************************************/
 //static inline 
unsigned int gwenesis_vdp_read_memory_8(unsigned int address)
{
    unsigned int ret = gwenesis_vdp_read_memory_16(address & ~1);
    if (address & 1)
        return ret & 0xFF;

   // vdpm_log(__FUNCTION__,"%04x : %04x",address,ret);

    return ret >> 8;
}

/******************************************************************************
 *
 *   SEGA 315-5313 read from memory R16
 *   Read an value from mapped memory on specified address
 *   and return as word
 *
 ******************************************************************************/
 //static inline 
unsigned int gwenesis_vdp_read_memory_16(unsigned int address)
{
    
    address &= 0x1F;
    
    if (address < 0X4)
      return gwenesis_vdp_read_data_port_16();
    else if (address < 0x8) {
#ifdef GWENESIS_MCD
      /* Bits 15-10 are not driven by the VDP: they read back the 68000's
       * prefetched opcode (Genesis Plus GX mem68k.c). Snatcher's VINT handler
       * tests bit 11 ("btst #3,$C00004") and never leaves on a fixed 0x3C00. */
      const unsigned char *b_ = m68k.memory_map[(m68k.pc >> 16) & 0xff].base;
      if (b_)
        return (status_register_r() & 0x03FF) | (*(const unsigned short *)(b_ + (m68k.pc & 0xffff)) & 0xFC00);
#endif
      return status_register_r();
    }
    else if (address < 0x10) /* 0x08-0x0F : HV counter mirrors */
      return gwenesis_vdp_hvcounter();
    else 
      return 0xff;

}

/******************************************************************************
 *
 *   SEGA 315-5313 write to memory W8
 *   Write an byte value to mapped memory on specified address
 *
 ******************************************************************************/
 //static inline 
void gwenesis_vdp_write_memory_8(unsigned int address, unsigned int value)
{
  gwenesis_vdp_write_memory_16(address & ~1, (value << 8) | value);

}

#ifdef GWENESIS_MCD
/* Can the lines that wait to be drawn go on waiting with this write? An
 * address, or a register that does not draw: it changes nothing of them. A
 * word for the VRAM: into the queue (gwenesis_vdp_lines_sync). */
static __attribute__((noinline)) int vdp_control_waits(unsigned int value)
{
  if (command_word_pending == 1)
    return !(value & 0x80) || REG1_DMA_ENABLED == 0 || REG23_DMA_TYPE == 2;  /* no DMA (a fill: at the next data) */
  if ((value >> 14) == 2) {
    unsigned int reg = (value >> 8) & 0x1F, diff = gwenesis_vdp_regs[reg] ^ (value & 0xFF);
    if (reg == 10 || reg == 15 || reg >= 19) return 1;
    if (reg == 0) diff &= ~0x12;                     /* horizontal interrupt, counter latch */
    if (reg == 1) diff &= ~0x30;                     /* vertical interrupt, DMA enabled */
    return diff == 0;
  }
  return 1;
}

static inline int vdp_write_waits(unsigned int address, unsigned int value)
{
  if (address >= 4) return vdp_control_waits(value);
  return (code_reg & 7) == 1 && !(address_reg & 1) && !dma_fill_pending &&
         gwenesis_vdp_queue_n < gwenesis_vdp_queue_max;
}
#endif

/******************************************************************************
 *
 *   SEGA 315-5313 write to memory W16
 *   Write an word value to mapped memory on specified address
 *
 ******************************************************************************/
 //static inline
void gwenesis_vdp_write_memory_16(unsigned int address, unsigned int value) {
  address = address & 0x1F;
#ifdef GWENESIS_MCD
  if (gwenesis_vdp_lines_wait && address < 8 && !vdp_write_waits(address, value)) gwenesis_vdp_lines_sync();
#endif

  if (address < 0x4) {
    gwenesis_vdp_write_data_port_16(value);
    return;
  }
  if (address < 0x8) {
    gwenesis_vdp_control_port_write(value);
    return;
  }
  if (address < 0x18) { // PSG 8 bits write
      vdpm_log(__FUNCTION__,"PSG sclk=%d,mclk=%d", system_clock,  m68k_cycles_master());
    gwenesis_SN76489_Write(value, m68k_cycles_master());

    return;
  }
  // UNHANDLED
  printf("unhandled gwenesis_vdp_write(%x, %x)\n", address, value);

}

void gwenesis_vdp_mem_save_state(FILE *file) {
#ifdef GWENESIS_MCD
  fwrite(gwenesis_vdp_fifo_cycles, sizeof(gwenesis_vdp_fifo_cycles), 1, file);
  fwrite(&fifo_w_idx, sizeof(fifo_w_idx), 1, file);
#endif
  fwrite((unsigned char *)VRAM, VRAM_MAX_SIZE, 1, file);
  fwrite((unsigned char *)CRAM, sizeof(CRAM), 1, file);
  fwrite((unsigned char *)SAT_CACHE, sizeof(SAT_CACHE), 1, file);
  fwrite((unsigned char *)gwenesis_vdp_regs, sizeof(gwenesis_vdp_regs), 1, file);
  fwrite((unsigned char *)fifo, sizeof(fifo), 1, file);
  fwrite((unsigned char *)CRAM565, sizeof(CRAM565), 1, file);
  fwrite((unsigned char *)VSRAM, sizeof(VSRAM), 1, file);

  fwrite((unsigned char *)&code_reg, SS_SIZE(code_reg), 1, file);
  fwrite((unsigned char *)&address_reg, SS_SIZE(address_reg), 1, file);
  fwrite((unsigned char *)&command_word_pending, SS_SIZE(command_word_pending), 1, file);
  fwrite((unsigned char *)&gwenesis_vdp_status, sizeof(gwenesis_vdp_status), 1, file);
  fwrite((unsigned char *)&dma_fill_pending, SS_SIZE(dma_fill_pending), 1, file);
  fwrite((unsigned char *)&hvcounter_latch, SS_SIZE(hvcounter_latch), 1, file);
  fwrite((unsigned char *)&hvcounter_latched, SS_SIZE(hvcounter_latched), 1, file);
  fwrite((unsigned char *)&hint_pending, SS_SIZE(hint_pending), 1, file);
}

void gwenesis_vdp_mem_load_state(FILE *file, int ss_version) {
  uint16_t dummy;
#ifdef GWENESIS_MCD
  fread(gwenesis_vdp_fifo_cycles, sizeof(gwenesis_vdp_fifo_cycles), 1, file);
  gwenesis_vdp_dma_end = 0;
  fread(&fifo_w_idx, sizeof(fifo_w_idx), 1, file);
  fifo_w_idx &= 3;
#endif
  fread((unsigned char *)VRAM, VRAM_MAX_SIZE, 1, file);
  fread((unsigned char *)CRAM, sizeof(CRAM), 1, file);
  fread((unsigned char *)SAT_CACHE, sizeof(SAT_CACHE), 1, file);
  fread((unsigned char *)gwenesis_vdp_regs, sizeof(gwenesis_vdp_regs), 1, file);
  fread((unsigned char *)fifo, sizeof(fifo), 1, file);
  fread((unsigned char *)CRAM565, sizeof(CRAM565), 1, file);
  fread((unsigned char *)VSRAM, sizeof(VSRAM), 1, file);

  fread((unsigned char *)&code_reg, SS_SIZE(code_reg), 1, file);
  fread((unsigned char *)&address_reg, SS_SIZE(address_reg), 1, file);
  fread((unsigned char *)&command_word_pending, SS_SIZE(command_word_pending), 1, file);
  if (ss_version == 0) {
    fread((unsigned char *)&gwenesis_vdp_status, 2, 1, file);
    fread((unsigned char *)&dummy, 2, 1, file); // For compatibility with old savestates
  } else {
    fread((unsigned char *)&gwenesis_vdp_status, sizeof(gwenesis_vdp_status), 1, file);
  }
  fread((unsigned char *)&dma_fill_pending, SS_SIZE(dma_fill_pending), 1, file);
  fread((unsigned char *)&hvcounter_latch, SS_SIZE(hvcounter_latch), 1, file);
  fread((unsigned char *)&hvcounter_latched, SS_SIZE(hvcounter_latched), 1, file);
  fread((unsigned char *)&hint_pending, SS_SIZE(hint_pending), 1, file);
}
