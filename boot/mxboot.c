/* mxboot phase 2 (MXBOOT/MXBOOT.ELF): started by phase 1 (kelf/, the
   "system update" the ROM starts at power-on, installed by mxboot-install).
   It starts one ELF of the card it booted from, named by a config file in
   mxboot's directory:

     MXBOOT/BOOTONCE.CFG  once: removed, then its ELF is started. If that ELF
                          hangs, the next boot starts the default.
     MXBOOT/BOOT.CFG      otherwise: the default.

   A config file's first line that is not empty and does not start with '#'
   is the path of the ELF; "mc?:" in it is the card the config is on. The ELF
   gets its path as argv[0].

   Nothing else: no pad, no menu. The IOP is left as the ROM had it (the
   program started resets it), unless the card cannot be read with it: then a
   reset and the ROM's memory card drivers. If no ELF can be started the
   screen shows a colour (see fail()) and the PS2 stays there.

   Linked high (Makefile), so it loads ELFs anywhere in 0x82000
   up to its own start: mxlink (0x88000), programs at 0x100000.

   Freestanding (common/rom.h): only the BIOS and the ROM's modules. The card it
   was started from (argv[0]) comes first, else mc0, then mc1. A build with
   DEBUG=1 says what it does on the EE's serial port (PCSX2's console). */

#define ROM_FULL
#include "../common/rom.h"

#ifdef DEBUG
static void say(const char *s) {
  for (; *s; s++)
    *(volatile u8 *)0x1000F180 = (u8)*s; /* SIO_TXFIFO */
}
#else
#define say(s) ((void)0)
#endif

#define CFG_ONCE "MXBOOT/BOOTONCE.CFG"
#define CFG_BOOT "MXBOOT/BOOT.CFG"

/* The screen colours of fail() */
#define FAIL_NO_CARD 0x0000ffu /* red: no card could be read */
#define FAIL_NO_CFG 0x00ffffu  /* yellow: no MXBOOT/BOOT.CFG on it */
#define FAIL_NO_ELF 0xff00ffu  /* magenta: its ELF is missing or not one we load */

/* ---- RPC ------------------------------------------------------------------- */

#define SID_FILEIO 0x80000001u
#define SID_HEAP 0x80000003u
#define SID_LOADFILE 0x80000006u
#define SID_CDVD_SCMD 0x80000593u

static int bind(struct client *c, u32 sid, u32 ms) {
  c->server = 0;
  for (u32 t0 = ticks;;) {
    rpc_send(c, CMD_RPC_BIND, sid, 0, 0, 0, 0);
    if (c->done && c->server)
      return 0;
    if (sif_dead || ticks - t0 > TICKS_MS(ms))
      return -1;
    sleep_ms(10); /* bind after bind keeps the IOP from starting its servers */
  }
}

static s32 call(struct client *c, u32 fno, void *buf, u32 ssize) {
  rpc_send(c, CMD_RPC_CALL, fno, buf, ssize, res, 16);
  return c->done ? ((volatile s32 *)UNCACHED(res))[0] : -1;
}

/* FILEIO's functions that take a path only */
#define FIO_REMOVE 6
#define FIO_DOPEN 9
#define FIO_DCLOSE 10
static s32 fio_path(int fno, const char *path) {
  u32 i = 0;
  for (; path[i] && i < sizeof arg.path - 1; i++)
    arg.path[i] = path[i];
  arg.path[i] = 0;
  return fio_call(fno, sizeof arg.path);
}

/* ---- the IOP's memory ------------------------------------------------------ */

static u8 bounce[128] ALIGNED;

/* n (at most 64) bytes of IOP memory at a */
static int iop_read(u32 a, void *dst, u32 n) {
  static struct client c;
  u32 base = a & ~15u;
  flush_cache(0);
  dcache_invalidate(bounce, sizeof bounce);
  rpc_send(&c, CMD_RPC_RDATA, base, 0, 0, bounce, (a - base + n + 15) & ~15u);
  if (!c.done)
    return -1;
  const volatile u8 *b = UNCACHED(bounce);
  for (u32 i = 0; i < n; i++)
    ((u8 *)dst)[i] = b[a - base + i];
  return 0;
}
static u32 iop_word(u32 a) {
  u32 v;
  return iop_read(a, &v, 4) < 0 ? 0 : v;
}
/* n bytes from src (an ALIGNED buffer), to a, all multiples of 16 */
static void iop_write(u32 a, const void *src, u32 n) {
  struct {
    u32 src, dest;
    s32 size, attr;
  } t = {PHYS(src), a, (s32)n, 0};
  flush_cache(0);
  __asm__ volatile("sync.l");
  u32 id;
  while (!(id = sif_set_dma(&t, 1)))
    ;
  while (sif_dma_stat(id) >= 0)
    ;
}
static int iop_write_word(u32 a, u32 v) {
  static u32 blk[4] ALIGNED;
  if (iop_read(a & ~15u, blk, 16) < 0)
    return -1;
  blk[(a & 15) / 4] = v;
  iop_write(a & ~15u, blk, 16);
  return 0;
}

/* ---- the IOP's FILEIO ------------------------------------------------------ */

struct module {
  u32 next, name;
  u16 version, flags, id, unused;
  u32 entry, gp, text_start, text_size, data_size, bss_size;
};

#define JAL(a) (0x0c000000u | (0x3ffffffu & ((a) >> 2)))
#define J(a) (0x08000000u | (0x3ffffffu & ((a) >> 2)))

/* rom0:FILEIO 1.1: remove goes on into mkdir, and getstat and dread call
   sceSifSetDma with interrupts on (maxsdk's mx_iop_patch_fileio, ps2sdk's
   sbv). At .text + 0x738 fio_remove, + 0xce8 the end of the RPC handler,
   + 0x108c CpuSuspendIntr, + 0x1094 CpuResumeIntr, + 0x10c0 sceSifSetDma. */
static void patch_fileio(void) {
  static const u32 code[20] = {
      0x0c0001ce, /* jal fio_remove */
      0x00000000, /* nop */
      0x0800033a, /* j the end of the handler */
      0x00000000, /* nop */
      0x27bdfff0, /* addiu sp, sp, -16 */
      0xafbf0000, /* sw ra, 0(sp) */
      0xafa40004, /* sw a0, 4(sp) */
      0xafa50008, /* sw a1, 8(sp) */
      0x0c000423, /* jal CpuSuspendIntr */
      0x27a4000c, /* addiu a0, sp, 12 */
      0x8fa40004, /* lw a0, 4(sp) */
      0x0c000430, /* jal sceSifSetDma */
      0x8fa50008, /* lw a1, 8(sp) */
      0x8fa4000c, /* lw a0, 12(sp) */
      0x0c000425, /* jal CpuResumeIntr */
      0xafa20004, /* sw v0, 4(sp) */
      0x8fbf0000, /* lw ra, 0(sp) */
      0x8fa20004, /* lw v0, 4(sp) */
      0x03e00008, /* jr ra */
      0x27bd0010, /* addiu sp, sp, 16 */
  };
  static u32 stub[20] ALIGNED;
  static struct client heap;
  struct module m;
  char name[16];
  u32 a = 0x800; /* LOADCORE's list of modules */
  for (int k = 0;; k++, a = m.next) {
    if (!a || k == 256 || iop_read(a, &m, sizeof m) < 0)
      return;
    if (m.name && iop_read(m.name, name, 15) == 0) {
      static const char want[15] = "FILEIO_service";
      int i = 0;
      while (i < 15 && name[i] == want[i])
        i++;
      if (i == 15)
        break;
    }
  }
  u32 t = m.text_start;
  if (m.version != 0x101 || iop_word(t + 0x9cc) != JAL(t + 0x10c0) ||
      iop_word(t + 0xa58) != JAL(t + 0x10c0) || iop_word(t + 0xbb8) >> 26 != 3 ||
      bind(&heap, SID_HEAP, 1000) < 0)
    return; /* patched already, or not the code the patch is for */
  arg.w[0] = sizeof stub;
  u32 p = (u32)call(&heap, 1, &arg, 16);
  if (!p || p == ~0u)
    return;
  for (int i = 0; i < 20; i++)
    stub[i] = code[i] + (i == 0 || i == 2 || i == 8 || i == 11 || i == 14 ? t >> 2 : 0);
  iop_write(p, stub, sizeof stub);
  iop_write_word(t + 0xbb8, J(p));
  iop_write_word(t + 0x9cc, JAL(p + 16));
  iop_write_word(t + 0xa58, JAL(p + 16));
  say("mxboot: FILEIO patched\n");
}

/* ---- the IOP reset ---------------------------------------------------------- */

static int load_module(const char *path) {
  static struct client lf;
  static struct {
    s32 len, modres;
    char path[252], args[252];
  } a ALIGNED;
  if (bind(&lf, SID_LOADFILE, 10000) < 0)
    return -1;
  for (u32 i = 0; path[i]; i++)
    a.path[i] = path[i], a.path[i + 1] = 0;
  return call(&lf, 0, &a, sizeof a);
}

/* The IOP as it comes from its ROM, with the memory card drivers */
static int iop_reset(void) {
  static struct {
    u32 size, dest, cid, opt;
    s32 arglen, mode;
    char arg[80];
  } p __attribute__((aligned(64))) = {.size = 104, .cid = 0x80000003u};
  struct {
    u32 src, dest;
    s32 size, attr;
  } t = {PHYS(&p), (u32)sif_get_reg(SYSREG_SUBADDR), 104, 0x44};
  sif_stop_dma();
  sif_set_reg(4, 0x40000); /* SMFLAG: BOOTEND */
  flush_cache(0);
  if (!sif_set_dma(&t, 1))
    return -1;
  sif_set_reg(4, 0x10000); /* SIFINIT */
  sif_set_reg(4, 0x20000); /* CMDINIT */
  sif_set_reg(SYSREG_RPCINIT, 0);
  sif_set_reg(SYSREG_SUBADDR, 0);
  remove_dmac_handler(5, sif_id);
  sif_dead = 0;
  sreg0 = 0;
  for (u32 t0 = ticks; !(sif_get_reg(4) & 0x40000); nap())
    if (ticks - t0 > TICKS_MS(10000))
      return -1;
  if (sif_init() < 0 || load_module("rom0:SIO2MAN") < 0 || load_module("rom0:MCMAN") < 0 ||
      load_module("rom0:MCSERV") < 0)
    return -1;
  return bind(&fio, SID_FILEIO, 10000);
}

/* ---- the card --------------------------------------------------------------- */

static char slots[2] = {'0', '1'};

/* "mcN:/" + rest */
static void card_path(char *out, char slot, const char *rest) {
  memcpy(out, "mc0:/", 5);
  out[2] = slot;
  for (out += 5; (*out++ = *rest++);)
    ;
}

/* The file at path into buf (room bytes, 0-terminated): its size, < 0 if it
   is not there. */
static int read_small(const char *path, char *buf, u32 room) {
  int fd = fio_open(path);
  if (fd < 0)
    return -1;
  int n = fio_read(fd, buf, room - 1);
  fio_close(fd);
  if (n >= 0)
    buf[n] = 0;
  return n;
}

/* Can the IOP as it is read the cards? The first access takes a card a
   while: a few tries. A card's root always opens. */
static int cards_readable(void) {
  char root[8];
  for (int t = 0; t < 10; t++) {
    for (int s = 0; s < 2; s++) {
      card_path(root, slots[s], "");
      int fd = fio_path(FIO_DOPEN, root);
      if (fd >= 0) {
        arg.w[0] = fd;
        fio_call(FIO_DCLOSE, 16);
        return 1;
      }
    }
    sleep_ms(100);
  }
  return 0;
}

/* ---- config ----------------------------------------------------------------- */

/* The ELF path of a config's text, "mc?:" made "mcN:"; 0 if it names none. */
static int cfg_elf(char *text, char slot, char *path, u32 room) {
  char *p = text;
  while (*p) {
    char *line = p;
    while (*p && *p != '\n')
      p++;
    char *end = p;
    if (*p)
      p++;
    while (end > line && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
      end--;
    while (line < end && (*line == ' ' || *line == '\t'))
      line++;
    if (line == end || *line == '#')
      continue;
    u32 n = (u32)(end - line);
    if (n >= room)
      return 0;
    memcpy(path, line, n);
    path[n] = 0;
    if (n > 3 && path[0] == 'm' && path[1] == 'c' && path[2] == '?')
      path[2] = slot;
    return 1;
  }
  return 0;
}

/* ---- the drive -------------------------------------------------------------- */

/* Unlock the CD/DVD drive for discs (what the ROM's browser does before it
   boots anything): S-command 0x1A with ROMVER's version and region, e.g.
   "0160HC" = 1, 60, 'H', 'C'. Without it the drive refuses disc reads.
   Sent through CDVDFSV's sceCdApplySCmd (0x0B), which every CDVDFSV has:
   its boot certify call (0x1E) left the drive locked. Early models do not
   have the command: the result does not matter. */
static void boot_certify(void) {
  static struct client c;
  static u8 send[20] ALIGNED; /* u8 command, u8 0, u16 size, u8 data[16] */
  static char rv[16] ALIGNED;
  if (read_small("rom0:ROMVER", rv, sizeof rv) < 6 || bind(&c, SID_CDVD_SCMD, 500) < 0)
    return;
  send[0] = 0x1A;
  send[2] = 4;
  send[4] = (u8)((rv[0] - '0') * 10 + (rv[1] - '0'));
  send[5] = (u8)((rv[2] - '0') * 10 + (rv[3] - '0'));
  send[6] = (u8)rv[4];
  send[7] = (u8)rv[5];
  call(&c, 0x0B, send, 20);
}

/* ---- main ------------------------------------------------------------------- */

int main(int argc, char **argv) {
  static char text[512] ALIGNED, again[64] ALIGNED, path[256], cfg[64];
  if (argc > 0 && argv[0][0] == 'm' && argv[0][1] == 'c' && argv[0][2] == '1')
    slots[0] = '1', slots[1] = '0';
  time_init();
  if (sif_init() < 0 || bind(&fio, SID_FILEIO, 3000) < 0 || !cards_readable()) {
    say("mxboot: IOP reset\n");
    if (iop_reset() < 0 || !cards_readable()) {
      say("mxboot: no memory card can be read\n");
      fail(FAIL_NO_CARD);
    }
  }
  /* the ROM's FILEIO: remove goes on into mkdir without this */
  patch_fileio();
  boot_certify();
#ifdef TEST
  screen(0x00ff00); /* green for a second: this phase 2 runs, not the installed one */
  sleep_ms(1000);
#endif

  int any_cfg = 0;
  for (int s = 0; s < 2; s++)
    for (int once = 1; once >= 0; once--) {
      card_path(cfg, slots[s], once ? CFG_ONCE : CFG_BOOT);
      if (read_small(cfg, text, sizeof text) < 0)
        continue;
      any_cfg = 1;
      /* once: gone before its ELF runs, or it does not run: a hang must not
         come back at the next boot */
      if (once && (fio_path(FIO_REMOVE, cfg) < 0 || read_small(cfg, again, sizeof again) >= 0)) {
        say("mxboot: cannot remove BOOTONCE.CFG, not started\n");
        continue;
      }
      if (cfg_elf(text, slots[s], path, sizeof path)) {
        say("mxboot: start ");
        say(path);
        say("\n");
        run(path);
        say("mxboot: not started\n");
      }
    }
  say(any_cfg ? "mxboot: no ELF could be started\n" : "mxboot: no " CFG_BOOT "\n");
  fail(any_cfg ? FAIL_NO_ELF : FAIL_NO_CFG);
  return 0;
}
