// PSIMG GEM .IMG reader test: decode at native size, compare with the
// RGB test_mkimg.py says each pixel must be. run-test.sh runs it.
#include "platforms/atari/psimg/psimg.h"
#include <stdio.h>
#include <stdlib.h>
volatile int pst_verbose = 1;
int main(int c, char **v) {
  int w, h; if (psimg_probe(v[1], &w, &h)) { printf("probe failed\n"); return 1; }
  uint8_t *o; size_t n;
  if (psimg_load_scaled(v[1], w, h, 32, 0, &o, &n)) { printf("load failed\n"); return 1; }
  FILE *f = fopen(v[2], "rb"); unsigned char *e = (unsigned char*)malloc(w*h*3); fread(e,1,w*h*3,f);
  int bad=0, maxd=0; for (int i=0;i<w*h;i++) for (int k=0;k<3;k++){int d=abs(o[i*4+1+k]-e[i*3+k]); if(d>maxd)maxd=d; if(d>2)bad++;}
  printf("%s %dx%d: %d channel values off by >2 (max diff %d)\n", v[1], w, h, bad, maxd);
  return bad != 0;
}
