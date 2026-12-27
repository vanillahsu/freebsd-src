typedef unsigned int u32; typedef unsigned long u64; typedef unsigned char u8;
#define D 0x2f000000ul
#define C 0x2f100000ul
#define U 0x10000ul
static inline void w4(u64 a,u32 v){__asm__ volatile("dsb sy; str %w0,[%1]"::"r"(v),"r"(a):"memory");}
static inline u32 r4(u64 a){u32 v;__asm__ volatile("ldr %w0,[%1]; dsb sy":"=r"(v):"r"(a):"memory");return v;}
static inline void w1(u64 a,u32 v){__asm__ volatile("dsb sy; strb %w0,[%1]"::"r"(v),"r"(a):"memory");}
static inline void dmb(void){__asm__ volatile("dsb sy":::"memory");}
#define on() __asm__ volatile("msr daifclr,#2":::"memory")
#define off() __asm__ volatile("msr daifset,#2":::"memory")
static u64 cnt(void){u64 v;__asm__ volatile("isb; mrs %0,cntvct_el0":"=r"(v));return v;}
static u64 frq(void){u64 v;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(v));return v;}
static void ms(u32 n){u64 e=cnt()+frq()/1000*n;while(cnt()<e);}
u8 stacks[9<<16] __attribute__((aligned(65536)));
static void pc(char c){while(r4(U+0x18)&0x20);w4(U,c);}
static void ps(const char*s){while(*s){if(*s=='\n')pc('\r');pc(*s++);}}
static void pn(u64 v){char b[24];int i=0;do{b[i++]='0'+v%10;v/=10;}while(v);while(i)pc(b[--i]);}
static void px(u64 v){for(int i=60;i>=0;i-=4)pc("0123456789abcdef"[(v>>i)&15]);}
extern char sec[];
static u64 psci(u64 f,u64 a,u64 b,u64 c){register u64 x0 __asm__("x0")=f,x1 __asm__("x1")=a,x2 __asm__("x2")=b,x3 __asm__("x3")=c;__asm__ volatile("hvc #0":"+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)::"memory","x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17");return x0;}
static int cpu(void){u64 v;__asm__ volatile("mrs %0,mpidr_el1":"=r"(v));return v&0xff;}
#define NC 4
volatile u32 lg[NC][256], ln[NC], up[NC], cmd, ack[NC], perirq[NC][128], spur[NC];
volatile u32 rd9,rd10; volatile int mode; volatile u32 depth,maxdepth,eoi[64],neoi;
static int fails;
void cbad(u64 a,u64 b,u64 c){ps("G: EXC esr ");px(a);ps(" elr ");px(b);ps(" far ");px(c);ps("\n");psci(0x84000008,0,0,0);for(;;);}
void cirq(void){int c=cpu();u32 ia=r4(C+0xc),i=ia&0x3ff;
 if(i>=1020){spur[c]++;return;}
 if(ln[c]<256)lg[c][ln[c]]=ia;ln[c]++;perirq[c][i&127]++;
 if(mode==1&&c==0&&i>=40&&i<60){ /* nest: raise the next more important one */
  depth++;if(depth>maxdepth)maxdepth=depth;
  if(i<59){w4(D+0x200+4*((i+1)/32),1u<<((i+1)%32));on();for(volatile int k=0;k<2000;k++);off();}
  eoi[neoi++&63]=i;depth--;}
 if(mode==2&&i==32){w4(U+0x38,0);} /* UART: mask */
 if(i==27)__asm__ volatile("msr cntv_ctl_el0,xzr; isb");
 w4(C+0x10,ia);}
static void ck(const char*n,int ok){ps(ok?"G: ok   ":"G: FAIL ");ps(n);ps("\n");if(!ok)fails++;}
static void clr(void){for(int c=0;c<NC;c++){ln[c]=0;spur[c]=0;for(int i=0;i<128;i++)perirq[c][i]=0;}dmb();}
static void prio(u32 i,u32 p){w1(D+0x400+i,p);}
static void tgt(u32 i,u32 m){w1(D+0x800+i,m);}
static void setp(u32 i){w4(D+0x200+4*(i/32),1u<<(i%32));}
static void clrp(u32 i){w4(D+0x280+4*(i/32),1u<<(i%32));}
static void en(u32 i){w4(D+0x100+4*(i/32),1u<<(i%32));}
static void dis(u32 i){w4(D+0x180+4*(i/32),1u<<(i%32));}
static void edge(u32 i,int e){u32 r=r4(D+0xc00+4*(i/16));r&=~(3u<<(2*(i%16)));if(e)r|=2u<<(2*(i%16));w4(D+0xc00+4*(i/16),r);}
static void cinit(void){w4(C+4,0xff);w4(C+8,0);w4(C,1);for(int i=0;i<16;i++)prio(i,0x80);}
static int waitn(int c,u32 n){u64 e=cnt()+frq();while(ln[c]<n)if(cnt()>e)return 0;ms(2);return ln[c]==n;}
static void other(int c){u32 last=0;cinit();up[c]=1;dmb();on();u32 seed=c*7919+1;
 for(;;){dmb();u32 k=cmd;if(k==last){__asm__ volatile("yield");continue;}last=k;if(!((k>>8)&(1u<<c)))continue; /* only for the named vCPUs */
  switch(k&0xff){
  case 1:off();w4(D+0xf00,(1<<16)|5);on();break;            /* SGI 5 to cpu0 */
  case 2:for(int i=0;i<3000;i++){seed=seed*1103515245+12345;w4(D+0xf00,(1u<<(16+((seed>>16)&3)))|(8+((seed>>20)&3)));}break;
  case 3:off();break; case 4:on();break;
  case 5:for(int i=0;i<2000;i++){u32 q=64+c;setp(q);tgt(q,1<<((i+c)&3));if(i%7==0){dis(q);en(q);}}break;
  case 6:w4(D+0x380+4*(70/32),1u<<(70%32));break;            /* ICACTIVER 70 */
  case 7:clrp(71);break;
  case 9:setp(72);rd9=0;break; case 10:rd9=r4(D+0x308);rd10=r4(D+0x208);break;
  case 8:{int d=0;for(int i=0;i<200;i++){__asm__ volatile("wfi");d++;}(void)d;break;}
  }
  ack[c]=k;dmb();}}
static int go(u32 k,int cpus){static u32 g;g++;u32 v=(g<<12)|((u32)cpus<<8)|k;cmd=v;dmb();u64 e=cnt()+20*frq();for(int c=1;c<NC;c++)if(cpus&(1<<c))while(dmb(),ack[c]!=v)if(cnt()>e)return 0;return 1;}
void cmain(u64 me){if(me){other(me);return;}
 w4(U+0x30,0x301);
 ps("G: raw guest up, GICD_TYPER ");px(r4(D+4));ps(" IIDR ");px(r4(D+8));ps(" GICC_IIDR ");px(r4(C+0xfc));ps("\n");
 w4(D,1);for(int i=0;i<256;i++){int zero=1;(void)zero;}
 cinit();up[0]=1;
 for(int i=32;i<128;i++){tgt(i,1);prio(i,0xa0);edge(i,1);}
 int ok;
 /* 1: more pending than list registers, in the order of priority */
 for(int i=40;i<60;i++){prio(i,0xf0-(i-40)*8);en(i);}
 clr();for(int i=40;i<60;i++)setp(i);on();ok=waitn(0,20);off();for(int i=0;i<20;i++)if((lg[0][i]&0x3ff)!=59-i)ok=0;ck("20 pending, priority order",ok);
 /* 2: twenty nested */
 clr();mode=1;setp(40);on();ok=waitn(0,20);off();mode=0;for(int i=0;i<20;i++)if((lg[0][i]&0x3ff)!=40+i||eoi[i]!=59-i)ok=0;
 ps("G: depth ");pn(maxdepth);ps(" n ");pn(ln[0]);ps("\n");ck("nested by priority",ok&&maxdepth>=4&&r4(D+0x304)==0&&r4(D+0x204)==0&&r4(C+0x14)==0xff);
 clr();for(int i=40;i<60;i++)setp(i);on();ok=waitn(0,20);off();ck("20 pending again",ok);
 /* 3 */
 clr();dis(40);setp(40);on();ms(3);ok=ln[0]==0;ok&=(r4(D+0x204)>>8)&1;en(40);ok&=waitn(0,1);off();ck("disabled while pending",ok);
 clr();setp(40);setp(41);clrp(40);on();ok=waitn(0,1)&&(lg[0][0]&0x3ff)==41;off();ck("clear pending",ok);
 clr();edge(42,0);setp(42);on();ok=waitn(0,1);off();edge(42,1);ck("level, set by software, once",ok&&!spur[0]);
 clr();w4(D,0);setp(43);on();ms(3);ok=ln[0]==0;w4(D,1);ok&=waitn(0,1);off();ck("distributor off and on",ok);
 clr();w4(D+0xf00,(2u<<24)|3);w4(D+0xf00,(2u<<24)|3);on();ok=waitn(0,1)&&(lg[0][0]&0x3ff)==3;off();ck("SGI to self",ok);
 clr();w4(D+0xf24,0x00000500);on();ok=waitn(0,2);off();ck("GICD_SPENDSGIR two sources",ok&&((lg[0][0]>>10)&7)==0&&((lg[0][1]>>10)&7)==2&&(lg[0][0]&0x3ff)==5);
 /* priority mask */
 clr();w4(C+4,0xa0);setp(40);on();ms(3);ok=ln[0]==0;w4(C+4,0xff);ok&=waitn(0,1);off();ck("priority mask",ok);
 /* UART transmit interrupt: level from the device model */
 clr();mode=2;edge(32,0);en(32);on();w4(U+0x38,0x20);pc('.');pc('\n');ok=waitn(0,1);ms(5);ok&=ln[0]==1;off();mode=0;dis(32);ck("UART level interrupt",ok);
 /* WFI with the timer */
 clr();{u64 v=frq()/200;en(27);int n=0;u64 t0=cnt();for(int i=0;i<20;i++){off();__asm__ volatile("msr cntv_tval_el0,%0; msr cntv_ctl_el0,%1; isb"::"r"(v),"r"(1ul));{u32 w=ln[0];on();while(ln[0]==w){__asm__ volatile("wfi");}off();}__asm__ volatile("msr cntv_ctl_el0,xzr; isb");on();for(volatile int k=0;k<100;k++);off();n++;}u64 t=(cnt()-t0)*1000/frq();ps("G: 20 x 5ms wfi took ms ");pn(t);ps(" irqs ");pn(ln[0]);ps("\n");ck("timer wfi",t>=95&&t<5000);dis(27);}
 for(int c=1;c<NC;c++){u64 r=psci(0xC4000003ul,c,(u64)sec,c);if(r){ps("G: no cpu ");pn(c);ps("\n");goto out;}}
 {u64 e=cnt()+2*frq();while((dmb(),!(up[1]&&up[2]&&up[3])))if(cnt()>e){ck("cpus up",0);goto out;}}
 clr();off();ok=go(1,0xe);on();ok&=waitn(0,3);off();{u32 m=0;for(int i=0;i<3;i++)m|=1u<<((lg[0][i]>>10)&7);ck("one SGI of three vCPUs",ok&&m==0xe);}
 /* move a pending interrupt */
 clr();off();setp(44);tgt(44,4);ok=waitn(2,1);on();ms(2);ok&=ln[0]==0&&(lg[2][0]&0x3ff)==44;off();tgt(44,1);ck("move a pending interrupt",ok);
 clr();tgt(45,0);setp(45);on();ms(3);ok=!ln[0]&&!ln[1]&&!ln[2]&&!ln[3];tgt(45,8);ok&=waitn(3,1);tgt(45,1);off();ck("no target, then vCPU 3",ok);
 /* deactivate from another vCPU while this one has it active */
 clr();prio(70,0xa0);en(70);setp(70);{u32 ia=0;for(int i=0;i<100000&&(ia&0x3ff)!=70;i++)ia=r4(C+0xc);ok=(ia&0x3ff)==70;ok&=(r4(D+0x308)>>6)&1;ok&=go(6,2);ms(5);ok&=!((r4(D+0x308)>>6)&1);w4(C+0x10,ia);}
 setp(70);on();ok&=waitn(0,1);off();ck("GICD_ICACTIVER from another vCPU",ok);
 clr();en(71);setp(71);ms(2);ok=go(7,2);ms(5);on();ms(3);ok&=ln[0]==0;off();ck("GICD_ICPENDR from another vCPU",ok);
 /* active without an exit: another vCPU has to see it */
 clr();en(73);setp(73);ms(1);{u32 ia=r4(C+0xc);ok=(ia&0x3ff)==73;ok&=go(10,2);ok&=(rd9>>9)&1;ok&=!((rd10>>9)&1);w4(C+0x10,ia);ok&=go(10,2);ok&=!((rd9>>9)&1);ck("active state seen by another vCPU",ok);}
 clr();edge(72,0);en(72);setp(72);ms(1);{u32 ia=r4(C+0xc);ok=(ia&0x3ff)==72;ok&=go(9,2);w4(C+0x10,ia);on();ok&=waitn(0,1);off();edge(72,1);ck("level set pending again while active",ok);}
 /* nested over more than the list registers, the outer ones pending again */
 clr();for(int i=80;i<86;i++){en(i);prio(i,0xa0-8*(i-80));}w4(C+8,2);{ok=1;for(int i=80;i<86;i++){setp(i);u32 ia=0x3ff;u64 e=cnt()+frq()/4;while((ia&0x3ff)==0x3ff&&cnt()<e)ia=r4(C+0xc);ok&=(ia&0x3ff)==i;}
  setp(80);setp(81);setp(85);ms(2);for(int i=85;i>=80;i--){w4(C+0x10,i);ms(1);if(i==85||i<=81){u32 ia=r4(C+0xc);ok&=(ia&0x3ff)==i;w4(C+0x10,ia);}}ok&=(r4(C+0xc)&0x3ff)==0x3ff;ok&=((r4(D+0x308)>>16)&0x3f)==0;}w4(C+8,0);ck("nested ones pending again",ok);
 /* EOImode: five of one priority, more than list registers */
 clr();for(int i=74;i<79;i++){en(i);prio(i,0xa0);}w4(C,0x201);for(int i=74;i<79;i++)setp(i);{u32 m=0;for(int n=0;n<5;n++){u32 ia=0x3ff;u64 e=cnt()+frq()/4;while((ia&0x3ff)==0x3ff&&cnt()<e)ia=r4(C+0xc);if((ia&0x3ff)==0x3ff)break;m|=1u<<((ia&0x3ff)-74);w4(C+0x10,ia);}
  ok=m==0x1f;ok&=((r4(D+0x308)>>10)&0x1f)==0x1f;w4(C+0x1000,77);ok&=((r4(D+0x308)>>10)&0x1f)==0x17;setp(77);ms(1);u32 ia=r4(C+0xc);ok&=(ia&0x3ff)==77;w4(C+0x10,ia);setp(74);ms(1);ok&=(r4(C+0xc)&0x3ff)==0x3ff;for(int i=78;i>=74;i--)w4(C+0x1000,i);ms(1);ia=r4(C+0xc);ok&=(ia&0x3ff)==74;w4(C+0x10,ia);w4(C+0x1000,74);ok&=((r4(D+0x308)>>10)&0x1f)==0;}w4(C,1);ck("EOImode with GICC_DIR",ok);
 /* storms */
 clr();on();ok=go(2,0xe);ms(20);off();{u32 t=0,p=0;for(int c=0;c<4;c++)for(int i=8;i<12;i++)t+=perirq[c][i];for(int c=0;c<4;c++)p+=spur[c];ps("G: SGI storm 9000 sent, taken ");pn(t);ps(" spurious ");pn(p);ps("\n");ck("SGI storm",ok&&t>100&&t<=9000);}
 for(int c=1;c<4;c++){en(64+c);}
 clr();on();ok=go(5,0xe);ms(20);{u64 e=cnt()+5*frq();while(((r4(D+0x208)|r4(D+0x308))&0xe)&&cnt()<e)ms(1);}off();{u32 t=0;for(int c=0;c<4;c++)for(int i=65;i<68;i++)t+=perirq[c][i];ps("G: target storm 6000 set, taken ");pn(t);ps("\n");ck("target storm",ok&&t>100&&t<=6000&&!(r4(D+0x208)&0xe)&&!(r4(D+0x308)&0xe));}
 clr();for(int i=40;i<60;i++)setp(i);on();ok=waitn(0,20);off();ck("20 pending at the end",ok);
out: ps("G: raw failures ");pn(fails);ps("\n");ms(20);psci(0x84000008,0,0,0);for(;;);}
