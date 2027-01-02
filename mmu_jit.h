/* mmu_jit.h - 68030/040/060 MMU translation with the JIT on (see mmu_jit.cpp) */
#ifndef MMU_JIT_H
#define MMU_JIT_H

extern int mmujit_enabled;
extern int mmujit_on;
extern int mmujit_flush_pending;
extern int mmujit_src;              /* debug: 0 interpreter, 1 JIT slow path, 2 JIT bank call */   /* hard JIT flush at the next block boundary */

uae_u32 mmujit_bget(uae_u32 a);
uae_u32 mmujit_wget(uae_u32 a);
uae_u32 mmujit_lget(uae_u32 a);
void mmujit_bput(uae_u32 a, uae_u32 v);
void mmujit_wput(uae_u32 a, uae_u32 v);
void mmujit_lput(uae_u32 a, uae_u32 v);
uae_u8 *mmujit_xlate(uae_u32 a);
uae_u32 mmujit_plpa(uae_u32 a, int super, int data, int write);

void mmujit_init(int enable, int cpu);
void mmujit_set030(uae_u32 tc, uae_u32 tt0, uae_u32 tt1, uae_u64 srp, uae_u64 crp);
void mmujit_update(void);
void mmujit_reset(void);
void mmujit_flushed(void);
int mmujit_grd_set(unsigned page, const addrbank *b);

#endif
