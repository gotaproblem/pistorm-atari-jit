/* guard.c - host test of bc_guard_delay_cyc (beam_clock.c): sh tools/beam-clock-test/run.sh */
#include <stdio.h>
#include "platforms/atari/video/beam_clock.h"
int main(void){
  int f=0;
  #define T(l,c,cls,w,exp) do{int d=bc_guard_delay_cyc(l,c,cls,w); int ok=(exp)<0? d>0 : d==(exp); if(!ok){printf("FAIL line %d cyc %d work %d -> %d\n",l,c,w,d);f++;}}while(0)
  /* 50 Hz: protected lines 260..263 (cycles 260*512 .. 264*512) */
  T(100,0,50,8000,0);            /* far before: go */
  T(232,0,50,8000,0);            /* 232*512=118784 + 8000 + 4512 < 133120: go */
  T(240,0,50,8000,-1);           /* 122880 + 8000 + 4512 > 133120: wait */
  T(244,0,50,8000,-1);           /* 124928+8000+4512 > 133120: wait */
  /* run 14: work estimated ~3.2 ms (25700 cyc), render started line 208 */
  T(208,0,50,25700,-1);
  T(262,400,50,100,-1);          /* inside: wait */
  T(262,400,50,100,(264*512)-(262*512+400));
  T(264,0,50,8000,0);            /* after: go */
  T(300,0,50,8000,0);
  /* work longer than the gap from frame start: wraps */
  T(5,0,50,16000,0);
  /* an estimate past a frame (6 Dec 2026: 19.8 ms = 158800 cycles after
   * one 54 ms render): must still hold at line 227, not run through */
  T(227,232,50,158800,(264*512)-(227*512+232));
  T(227,232,50,433000,-1);
  T(200,0,50,140000,-1);
  T(264,10,50,158800,0);          /* just after the span: go */
  T(270,0,50,158800,-1);          /* later: wait for the next p1 */
  /* 60 Hz: protected 231..234 */
  T(232,0,60,1000,-1);
  T(235,0,60,1000,0);
  T(200,0,60,1000,0);
  printf(f? "FAILURES %d\n":"guard: all pass\n", f); return f;
}
#include <stdint.h>
#include <time.h>
uint64_t bc_ticks_host(void){struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec*1000000000ull+t.tv_nsec;}
int bc_test_reg_cls(void){return 50;}
uint32_t bc_test_base(void){return 0;}
int bc_test_read_counter(uint32_t *c, uint64_t *t){(void)c;(void)t;return 0;}
int bc_test_read_sync(uint8_t *v){(void)v;return 0;}
int bc_test_ste_extras(void){return 0;}
