/* EOS RP 1.7.0: one shared ROM -> RAM remap for ML's runtime ROM data patches (romremap_rp.c).
 * Users: reclimit_rp.c (page 0xE04FC000), silent_rp.c (page 0xE0F6C000). */
#ifndef ROMREMAP_RP_H
#define ROMREMAP_RP_H

#include <stdint.h>
#include <stddef.h>

int rr_init(void);                          /* 0, or a negative step number (sticky for this power-on) */
int rr_on(void);                            /* 1 once cpu0 runs on our tables */
int rr_on1(void);                           /* 1 once cpu1 runs on our tables */
const char *rr_stage(void);                 /* last setup step, for error messages */
uint8_t *rr_ram(uint32_t rom_addr);         /* RAM alias of a remapped ROM address, NULL if not remapped */
void rr_flush(void *ram, size_t n);         /* after writing through rr_ram() */
/* switch cpu1 to the same tables once (Canon RPC), then check that cpu1 reads expected at probe_addr.
 * 0 = OK. A failed switch is not retried in the same power-on. Waits up to 1 s: never from the GUI task. */
int rr_cpu1(uint32_t probe_addr, uint32_t expected);

#endif
