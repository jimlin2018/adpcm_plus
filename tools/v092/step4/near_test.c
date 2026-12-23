#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "podmic_adpcm.h"
#include "podmic_adpcm_tables.h"
#include "near.h"
static int lin(float r, const float *t, int nl){ float bd=1e30f; int li=0; for(int j=0;j<nl;j++){ float dd=r-t[j]; dd=dd<0.0f?-dd:dd; if(dd<bd){bd=dd;li=j;} } return li; }
static uint64_t st=88172645463325252ull; static uint32_t rnd(void){ st^=st<<13; st^=st>>7; st^=st<<17; return (uint32_t)(st>>16); }
int main(void){
  long bad=0,n=0;
  for(int i=0;i<ADP_ORDER;i++){ const float *t=adp_tab.lsf_tab[i]; int nl=1<<adp_tab.lsf_bits[i];
    /* table values, midpoints, +-k ulp around each */
    for(int j=0;j<nl;j++) for(int jj=0;jj<nl;jj++){ float c[3]={t[j], 0.5f*(t[j]+t[jj]), (t[j]+t[jj])/2.0f};
      for(int q=0;q<3;q++){ float r=c[q]; for(int k=0;k<40;k++){ r=nextafterf(r,-1e9f);} for(int k=0;k<81;k++){ n++; if(lin(r,t,nl)!=lsf_near(r,t,nl)){ if(bad<5) printf("bad i%d r%.9g\n",i,r); bad++; } r=nextafterf(r,1e9f);} } }
    for(long k=0;k<20000000;k++){ float r; uint32_t u=rnd(); 
      if(k%3==0){ r=((float)(int32_t)rnd()/2147483648.0f)*0.7f; } else if(k%3==1){ memcpy(&r,&u,4); if(!isfinite(r)) continue; } else { r=t[rnd()%nl]+((float)(int32_t)rnd()/2147483648.0f)*1e-6f; }
      n++; if(lin(r,t,nl)!=lsf_near(r,t,nl)){ if(bad<5) printf("bad i%d r%.9g\n",i,r); bad++; } }
  }
  printf("FR %d tested %ld bad %ld\n", ADP_FRAME_NS, n, bad); return bad!=0;
}
