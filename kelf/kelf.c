/* mxboot's phase 1: the system update the ROM starts at power-on (the KELF,
   one copy per model's update path). It starts phase 2, MXBOOT/MXBOOT.ELF of
   the card it booted from (argv[0] names it; else mc0, then mc1), with
   ExecPS2, and does nothing else: phase 2 reads the configs and starts the
   ELF they name.

   Freestanding, to stay small (common/rom.h): of the ROM's FILEIO only open,
   read, lseek and close. The IOP is left as
   the ROM had it: it has just read this KELF from the card, so its memory
   card drivers and FILEIO are there. Waits sleep on a semaphore the SIF0
   interrupt signals.

   If phase 2 cannot be started, the screen turns red and the PS2 stays
   there. */

#include "../common/rom.h"

#define PHASE2 "MXBOOT/MXBOOT.ELF"

int main(int argc, char **argv) {
  if (sif_init() < 0)
    fail(0x0000ff);
  for (int i = 0; i < 1000 && !fio.server; i++) /* until FILEIO answers a bind */
    rpc_send(&fio, CMD_RPC_BIND, 0x80000001u, 0, 0, 0, 0);
  if (!fio.server)
    fail(0x0000ff);
  char first = argc > 0 && argv[0][0] == 'm' && argv[0][1] == 'c' && argv[0][2] == '1' ? '1' : '0';
  static char path[] = "mc0:/" PHASE2;
  /* a card's first access may fail while it is detected: a few rounds */
  for (int round = 0; round < 20; round++)
    for (int s = 0; s < 2; s++) {
      path[2] = s ? (char)('0' + '1' - first) : first;
      run(path);
    }
  fail(0x0000ff);
  return 0;
}
