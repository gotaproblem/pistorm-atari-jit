/* pad_key host test: joy_usb.c built in, fake evdev events, the keys and
 * joystick bytes it would send. sh tools/joy-usb-test/run.sh */
#include "../../platforms/atari/joy_usb.c"
#include "../../platforms/atari/padmap.c"
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
static char log_[4096]; static int nl;
static void sk(uint8_t s, int p){ nl+=sprintf(log_+nl,"%c%02X ",p?'+':'-',s); }
static uint8_t lj, lp; static int sj(int port, uint8_t st, uint8_t pb){ (void)port; lj=st; lp=pb; return 1; }
static int mb_, mdx, mdy; static void smb(int b){ mb_=b; } static void amo(int dx,int dy){ mdx+=dx; mdy+=dy; }
static void ev(int type,int code,int val){ struct input_event e={0}; e.type=type;e.code=code;e.value=val; joy_usb_handle_event(0,&e); }
static void syn(void){ ev(EV_SYN,0,0); joy_usb_tick(); }
#define CHK(c,...) do{ if(!(c)){printf("FAIL %s: ",#c);printf(__VA_ARGS__);puts("");fails++;} }while(0)
static void load_builtin(const char *name){ for(int i=0;i<padmap_nbuiltins;i++) if(!strcmp(padmap_builtins[i].name,name)) for(int j=0;padmap_builtins[i].lines[j];j++){ char b[16],t[48]; sscanf(padmap_builtins[i].lines[j],"%15s %47[^\n]",b,t); joy_usb_map_set(b,t);} }
int main(void){ int fails=0;
 joy_usb_emit_hooks h={0}; h.send_key=sk; h.send_joy=sj; h.set_pad_mbuttons=smb; h.add_pad_mouse=amo; joy_usb_set_hooks(&h);
 const char *cfg[]={"lb z","lt z","rb slash","rt slash","a down","x x","b dot","y up","start p","back f2"};
 joy_usb_map_clear(); for(unsigned i=0;i<10;i++) CHK(joy_usb_key_line(cfg[i])==0,"%s",cfg[i]);
 CHK(joy_usb_key_line("zz q")<0,""); CHK(joy_usb_key_line("lb nokey")<0,""); CHK(joy_usb_key_line("lb")<0,""); CHK(joy_usb_key_line("lb $2C")==0,"");
 CHK(joy_usb_key_line("lb f10")==0,""); CHK(map_act[4][0]==PT(PT_KEY,0x44),"f10 %x",map_act[4][0]); CHK(joy_usb_key_line("lb f11")<0,"");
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
 joy_usb_map_clear(); fd=open("/dev/null",0); joy_usb_dev_open(fd,"t2");
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SOUTH,1); ev(EV_KEY,BTN_START,1); syn(); CHK((lj&STJOY_FIRE)&&(lp&STPAD_A)&&(lp&STPAD_PAUSE)&&!strcmp(log_,"+39 "),"default j%02X p%02X %s",lj,lp,log_);
 /* Jaguar mode: buttons by position, keypad on the enhanced port */
 joy_usb_dev_close(0); joy_usb_map_clear(); load_builtin("jaguar"); JOY_USB_enabled=1; fd=open("/dev/null",0); joy_usb_dev_open(fd,"jag");
 #define COL(c) (joy_usb_ste_write(0xFF9202,2,(uint16_t)(0xFFF0|(0xF & ~(1<<(c))))), (joy_usb_ste_read(0xFF9202,2,0xFFFF)>>8)&0xF)
 #define BTN(c) (joy_usb_ste_write(0xFF9202,2,(uint16_t)(0xFFF0|(0xF & ~(1<<(c))))), (joy_usb_ste_read(0xFF9200,2,0xFFFF))&0x3)
 nl=0;log_[0]=0; ev(EV_KEY,BTN_EAST,1); syn(); CHK((lp&STPAD_A) && !(lp&STPAD_B) && !(lj&STJOY_FIRE),"Xbox B = Jag A p%02X j%02X",lp,lj); CHK(BTN(0)==0x1,"col0 fire A btn %x",BTN(0)); ev(EV_KEY,BTN_EAST,0);
 ev(EV_KEY,BTN_SOUTH,1); syn(); CHK((lp&STPAD_B) && (lj&STJOY_FIRE),"Xbox A = Jag B + fire p%02X",lp); CHK(BTN(1)==0x1,"col1 B btn %x",BTN(1)); ev(EV_KEY,BTN_SOUTH,0);
 ev(EV_KEY,BTN_NORTH,1); syn(); CHK(lp&STPAD_C,"Xbox X = Jag C"); CHK(BTN(2)==0x1,"col2 C"); ev(EV_KEY,BTN_NORTH,0);
 ev(EV_KEY,BTN_SELECT,1); ev(EV_KEY,BTN_START,1); syn(); CHK((lp&STPAD_OPTION)&&(lp&STPAD_PAUSE)&&!strcmp(log_,""),"View/Menu = Option/Pause, no Space '%s'",log_); CHK(BTN(3)==0x1,"col3 option"); CHK(BTN(0)==0x2,"col0 pause %x",BTN(0)); ev(EV_KEY,BTN_SELECT,0); ev(EV_KEY,BTN_START,0); syn();
 ev(EV_KEY,BTN_TL,1); syn(); CHK(COL(1)==0xE,"LB = * (col1 bit0) %x",COL(1)); ev(EV_KEY,BTN_TL,0);
 ev(EV_KEY,BTN_TR,1); syn(); CHK(COL(3)==0xE,"RB = # (col3 bit0) %x",COL(3)); ev(EV_KEY,BTN_TR,0);
 ev(EV_KEY,BTN_TL2,1); syn(); CHK(COL(1)==0x7,"LT = 1 (col1 bit3) %x",COL(1)); ev(EV_KEY,BTN_TL2,0);
 ev(EV_KEY,BTN_WEST,1); syn(); CHK(COL(3)==0x7,"Y = 3 (col3 bit3) %x",COL(3)); ev(EV_KEY,BTN_WEST,0);
 ev(EV_KEY,BTN_THUMBL,1); syn(); CHK(COL(1)==0xB,"L3 = 4 (col1 bit2) %x",COL(1)); ev(EV_KEY,BTN_THUMBL,0); syn();
 CHK(COL(1)==0xF && COL(2)==0xF && COL(3)==0xF,"all keys up");
 ev(EV_ABS,ABS_HAT0Y,-1); syn(); CHK(COL(0)==0xE,"up on col0 %x",COL(0)); ev(EV_ABS,ABS_HAT0Y,0); syn();
 /* a mapped d-pad: keys, not the joystick; the stick still is */
 joy_usb_dev_close(0); joy_usb_map_clear(); CHK(joy_usb_map_set("dleft","key_left")==0,""); CHK(joy_usb_map_set("dup","kp_9 fire")==0,"");
 CHK(joy_usb_map_set("dup","kp_9 fire jag_a")<0,"three"); CHK(joy_usb_map_set("zz","fire")<0,""); CHK(joy_usb_map_set("a","kp_x")<0,"");
 fd=open("/dev/null",0); joy_usb_dev_open(fd,"dp");
 nl=0;log_[0]=0; ev(EV_ABS,ABS_HAT0X,-1); syn(); CHK(!(lj&STJOY_LEFT) && !strcmp(log_,"+4B "),"dleft key j%02X '%s'",lj,log_);
 ev(EV_ABS,ABS_HAT0X,0); ev(EV_ABS,ABS_HAT0Y,-1); syn(); CHK((lj&STJOY_FIRE) && !(lj&STJOY_UP) && COL(3)==0xD,"dup = kp9 + fire j%02X col %x",lj,COL(3));
 ev(EV_ABS,ABS_HAT0Y,0); syn();
 /* normal puts a button back */
 CHK(joy_usb_map_set("dleft","normal")==0,""); nl=0;log_[0]=0; ev(EV_ABS,ABS_HAT0X,-1); syn(); CHK((lj&STJOY_LEFT)&&!strcmp(log_,""),"dleft normal j%02X '%s'",lj,log_); ev(EV_ABS,ABS_HAT0X,0); syn();
 /* every built-in line parses, and every choice round-trips */
 for(int i=0;i<padmap_nbuiltins;i++) for(int j=0;padmap_builtins[i].lines[j];j++){ char b[16],t[48]; sscanf(padmap_builtins[i].lines[j],"%15s %47[^\n]",b,t); CHK(joy_usb_map_set(b,t)==0,"%s",padmap_builtins[i].lines[j]); }
 { const uint16_t *c; int n=padmap_choices(0,&c); for(int i=0;i<n;i++){ char t[32]; padmap_token(c[i],t,sizeof t); CHK(padmap_parse(t)==c[i],"round trip %s",t); CHK(padmap_fits(0,c[i]),"fits %s",t);} CHK(n>70,"choices %d",n);
   n=padmap_choices(PADMAP_STICK0,&c); CHK(n==5,"stick choices %d",n); for(int i=0;i<n;i++){ char t[32]; padmap_token(c[i],t,sizeof t); CHK(padmap_parse(t)==c[i],"stick round trip %s",t);} }
 /* sticks take stick targets only, buttons the rest */
 CHK(joy_usb_map_set("ls","key_w")<0,"ls key"); CHK(joy_usb_map_set("a","stick_mouse")<0,"a stick"); CHK(joy_usb_map_set("rs","stick_arrows")==0,"rs arrows");
 /* Dread: left stick W A S D, right stick the mouse, triggers its buttons */
 joy_usb_dev_close(0); joy_usb_map_clear(); load_builtin("dread"); fd=open("/dev/null",0); joy_usb_dev_open(fd,"dread");
 for(int a=0;a<AX_RT+1;a++){ pads[0].an[a].ok=1; pads[0].an[a].min=-32768; pads[0].an[a].max=32767; }
 pads[0].an[AX_LX].code=ABS_X; pads[0].an[AX_LY].code=ABS_Y; pads[0].an[AX_RX].code=ABS_RX; pads[0].an[AX_RY].code=ABS_RY;
 pads[0].an[AX_LT].code=ABS_Z; pads[0].an[AX_RT].code=ABS_RZ; pads[0].an[AX_LT].min=pads[0].an[AX_RT].min=0; pads[0].an[AX_LT].max=pads[0].an[AX_RT].max=1023;
 pads[0].ax[0].centre=pads[0].ax[1].centre=0; pads[0].ax[0].on=pads[0].ax[1].on=16384; pads[0].ax[0].off=pads[0].ax[1].off=11469;
 nl=0;log_[0]=0; ev(EV_ABS,ABS_Y,-30000); syn(); CHK(!strcmp(log_,"+11 ") && !(lj&STJOY_UP),"ls up = W, no joystick '%s' j%02X",log_,lj);
 nl=0;log_[0]=0; ev(EV_ABS,ABS_X,30000); syn(); CHK(!strcmp(log_,"+20 "),"ls right = D '%s'",log_);
 nl=0;log_[0]=0; ev(EV_ABS,ABS_Y,0); ev(EV_ABS,ABS_X,0); syn(); CHK(!strcmp(log_,"-11 -20 "),"ls centre lets go '%s'",log_);
 nl=0;log_[0]=0; ev(EV_KEY,BTN_TL,1); ev(EV_KEY,BTN_SOUTH,1); syn(); CHK(!strcmp(log_,"+10 +39 "),"LB Q, A Space '%s'",log_); ev(EV_KEY,BTN_TL,0); ev(EV_KEY,BTN_SOUTH,0); syn();
 nl=0;log_[0]=0; ev(EV_ABS,ABS_HAT0Y,-1); syn(); CHK(!strcmp(log_,"+02 "),"dup 1 '%s'",log_); ev(EV_ABS,ABS_HAT0Y,0); syn();
 mb_=0; ev(EV_ABS,ABS_RZ,900); syn(); CHK(mb_==2,"RT left button %d",mb_); ev(EV_ABS,ABS_RZ,0); syn(); CHK(mb_==0,"RT up %d",mb_);
 ev(EV_ABS,ABS_Z,900); syn(); CHK(mb_==1,"LT right button %d",mb_); ev(EV_ABS,ABS_Z,0); syn(); CHK(mb_==0,"LT up %d",mb_);
 /* right stick: nothing inside the dead zone, then motion that grows with the push */
 mdx=mdy=0; ev(EV_ABS,ABS_RX,5000); for(int i=0;i<50;i++){ usleep(2000); syn(); } CHK(mdx==0&&mdy==0,"dead zone %d,%d",mdx,mdy);
 mdx=0; ev(EV_ABS,ABS_RX,32767); for(int i=0;i<100;i++){ usleep(2000); syn(); } { int full=mdx; CHK(full>100 && full<260,"full right ~0.2 s: %d",full);
 mdx=0; ev(EV_ABS,ABS_RX,-20000); for(int i=0;i<100;i++){ usleep(2000); syn(); } CHK(mdx<0 && -mdx<full/2,"part left %d (full %d)",mdx,full); }
 ev(EV_ABS,ABS_RX,0); syn(); nl=0;log_[0]=0; CHK(!(lj&(STJOY_LEFT|STJOY_RIGHT)),"rs is not the joystick");
 /* PSPAD: a new mapping while a key is held lets go of it, then reads the pad as it is */
 nl=0;log_[0]=0; ev(EV_KEY,BTN_SOUTH,1); syn(); CHK(!strcmp(log_,"+39 "),"A holds Space '%s'",log_); CHK(joy_usb_held()==JOYB_A,"held %x",joy_usb_held());
 { uint16_t m[PADMAP_NBTN][2]; memset(m,0,sizeof m); m[0][0]=PT(PT_KEY,0x2C); joy_usb_map_live(m); nl=0;log_[0]=0; joy_usb_tick(); CHK(!strcmp(log_,"-39 +2C "),"swap to Z '%s'",log_);
   memset(m,0,sizeof m); joy_usb_map_live(m); nl=0;log_[0]=0; joy_usb_tick(); CHK(!strcmp(log_,"-2C ") && (lj&STJOY_FIRE),"swap to Normal '%s' j%02X",log_,lj); }
 ev(EV_KEY,BTN_SOUTH,0); syn(); CHK(!(lj&STJOY_FIRE),"let go");
 printf("%s: %d failure(s)\n", fails?"FAILED":"PASSED", fails); return fails!=0; }
