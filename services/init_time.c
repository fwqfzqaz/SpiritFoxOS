#include "init_internal.h"
static int time_slot=-1;
static uint32_t time_pid,time_ep;
int time_start(void){
 if(time_slot<0){time_slot=sfmod_add(&manager,"org.spiritfox.time",0,0);if(time_slot<0)return time_slot;}
 int r=sfmod_start(&manager,time_slot);if(r)return r;
 uint32_t ep=sf_sys(SYS_EP_CREATE,0,0,0);if((int)ep<0)return (int)ep;
 time_pid=spawn_package_device("sf-time.sfmod",ep,RIGHT_RECV,0,0);
 if((int)time_pid<0){sf_cap_close(ep);return (int)time_pid;}
 r=sf_sys(SYS_PLATFORM_GRANT,time_pid,SF_PLATFORM_RTC,0);
 if(r){sf_sys(SYS_KILL,time_pid,SF_DENIED,0);sf_cap_close(ep);time_pid=0;return r;}
 time_ep=ep;return 0;
}
