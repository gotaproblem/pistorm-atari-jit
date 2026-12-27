/* pad_key host test: joy_usb.c built in, fake evdev events, the keys and
 * joystick bytes it would send. sh tools/joy-usb-test/run.sh */
#include "../../platforms/atari/joy_usb.c"
#include <assert.h>
#include <fcntl.h>
static char log_[4096]; static int nl;
static void sk(uint8_t s, int p){ nl+=sprintf(log_+nl,"%c%02X ",p?'+':'-',s); }
static uint8_t lj, lp; static int sj(int port, uint8_t st, uint8_t pb){ (void)port; lj=st; lp=pb; return 1; }
static void ev(int type,int code,int val){ struct input_event e={0}; e.type=type;e.code=code;e.value=val; joy_usb_handle_event(0,&e); }
static void syn(void){ ev(EV_SYN,0,0); joy_usb_tick(); }
#define CHK(c,...) do{ if(!(c)){printf("FAIL %s: ",#c);printf(__VA_ARGS__);puts("");fails++;} }while(0)
int main(void){ int fails=0;
 joy_usb_emit_hooks h={0}; h.send_key=sk; h.send_joy=sj; joy_usb_set_hooks(&h);
 const char *cfg[]={"lb z","lt z","rb slash","rt slash","a down","x x","b dot","y up","start p","back f2"};
 joy_usb_keys_clear(); for(unsigned i=0;i<10;i++) CHK(joy_usb_key_line(cfg[i])==0,"%s",cfg[i]);
 CHK(joy_usb_key_line("zz q")<0,""); CHK(joy_usb_key_line("lb nokey")<0,""); CHK(joy_usb_key_line("lb")<0,""); CHK(joy_usb_key_line("lb $2C")==0,"");
 CHK(joy_usb_key_line("lb f10")==0,""); CHK(padkey[4]==0x44,"f10 %x",padkey[4]); CHK(joy_usb_key_line("lb f11")<0,"");
 joy_usb_key_line("lb z");
 int fd=open("/dev/null",0); int pd=joy_usb_dev_open(fd,"test"); CHK(pd==0,"open");
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TL,1); syn(); CHK(!strcmp(log_,"+2C "),"LB down: %s",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TL2,1); syn(); CHK(!strcmp(log_,""),"LT too, Z already held: '%s'",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TL,0); syn(); CHK(!strcmp(log_,""),"LB up, LT still: '%s'",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TL2,0); syn(); CHK(!strcmp(log_,"-2C "),"both up: %s",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SOUTH,1); syn(); CHK(!strcmp(log_,"+50 "),"A: %s",log_); CHK(!(lj&STJOY_FIRE) && !(lp&STPAD_A),"A no fire j%02X p%02X",lj,lp);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SOUTH,0); syn(); CHK(!strcmp(log_,"-50 "),"A up: %s",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_START,1); syn(); CHK(!strcmp(log_,"+19 "),"start=P only, no space: %s",log_); CHK(!(lp&STPAD_PAUSE),"no pause");
 nl=0;log_[0]=0; ev(EV_KEY,BTN_START,0); ev(EV_KEY,BTN_SELECT,1); syn(); CHK(!strcmp(log_,"-19 +3C "),"start up, back F2: %s",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SELECT,0); ev(EV_KEY,BTN_EAST,1); ev(EV_KEY,BTN_NORTH,1); ev(EV_KEY,BTN_WEST,1); syn(); CHK(!strcmp(log_,"+2D +34 -3C +48 "),"B X Y: %s",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_EAST,0); ev(EV_KEY,BTN_NORTH,0); ev(EV_KEY,BTN_WEST,0); syn();
 /* d-pad hat still joystick */
 nl=0;log_[0]=0; ev(EV_ABS,ABS_HAT0X,-1); syn(); CHK(lj==STJOY_LEFT && !strcmp(log_,""),"hat left j%02X '%s'",lj,log_); ev(EV_ABS,ABS_HAT0X,0); syn();
 /* analogue trigger: fake its range */
 pads[0].an[AX_RT].ok=1; pads[0].an[AX_RT].code=ABS_RZ; pads[0].an[AX_RT].min=0; pads[0].an[AX_RT].max=1023;
 nl=0;log_[0]=0; ev(EV_ABS,ABS_RZ,400); syn(); CHK(!strcmp(log_,""),"RT 39%%: %s",log_);
 nl=0;log_[0]=0; ev(EV_ABS,ABS_RZ,600); syn(); CHK(!strcmp(log_,"+35 "),"RT 59%%: %s",log_);
 nl=0;log_[0]=0; ev(EV_ABS,ABS_RZ,400); syn(); CHK(!strcmp(log_,""),"RT back to 39%% holds: %s",log_);
 nl=0;log_[0]=0; ev(EV_ABS,ABS_RZ,300); syn(); CHK(!strcmp(log_,"-35 "),"RT 29%% lets go: %s",log_);
 /* held key released when the pad goes */
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TR,1); syn(); joy_usb_dev_close(0); CHK(!strcmp(log_,"+35 -35 "),"close releases: %s",log_);
 /* no pad_key lines: old behaviour */
 joy_usb_keys_clear(); fd=open("/dev/null",0); joy_usb_dev_open(fd,"t2");
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SOUTH,1); ev(EV_KEY,BTN_START,1); syn(); CHK((lj&STJOY_FIRE)&&(lp&STPAD_A)&&(lp&STPAD_PAUSE)&&!strcmp(log_,"+39 "),"default j%02X p%02X %s",lj,lp,log_);
 printf("%s: %d failure(s)\n", fails?"FAILED":"PASSED", fails); return fails!=0; }
