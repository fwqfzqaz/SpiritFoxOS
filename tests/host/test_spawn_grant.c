#include "core_fixture.h"

static long call(uint64_t operation,uint64_t a,uint64_t b,uint64_t c){
 Frame frame={0};frame.rax=operation;frame.rdi=a;frame.rsi=b;frame.rdx=c;
 return syscall(&frame);
}
static long grant(uint64_t pid,const SfLoadPlan*image,uint64_t pages){
 return call(SYS_SPAWN_GRANT,pid,(uintptr_t)image,pages);
}
static long redeem(uint64_t ticket){return call(SYS_SPAWN_REDEEM,ticket,0,0);}
static void service(unsigned slot,uint32_t pid){
 tasks[slot]=(Task){.pid=pid,.state=T_READY,.main=1,.main_slot=slot,.tid=1,.cpu=-1};
}

int main(void){
 reset(42);
 service(1,2);service(2,3);
 SfLoadPlan image=plan();
 memset(segment,0x5a,sizeof(segment));
 current=1;
 CHECK(grant(2,&image,64)==SF_DENIED&&redeem(1)==SF_DENIED);
 current=0;
 CHECK(grant(1,&image,64)==SF_INVALID&&grant(1ull<<32|2,&image,64)==SF_INVALID);
 CHECK(grant(100,&image,64)==SF_NOT_FOUND&&grant(2,&image,0)==SF_INVALID);
 CHECK(grant(2,&image,UINT32_MAX)==SF_INVALID&&grant(2,0,64)==SF_DENIED);
 image.grant_manager=1;CHECK(grant(2,&image,64)==SF_DENIED);image.grant_manager=0;
 image.grant_service=1;CHECK(grant(2,&image,64)==SF_DENIED);image.grant_service=0;
 image.service_rights=RIGHT_SEND;CHECK(grant(2,&image,64)==SF_DENIED);image.service_rights=0;
 image.grant_bundle=1;CHECK(grant(2,&image,64)==SF_DENIED);image.grant_bundle=0;
 image.grant_device=1;CHECK(grant(2,&image,64)==SF_DENIED);image.grant_device=0;
 image.device_rights=SF_DEVICE_WRITE;CHECK(grant(2,&image,64)==SF_DENIED);image.device_rights=0;
 image.segments[0].flags=7;CHECK(grant(2,&image,64)==SF_INVALID);image.segments[0].flags=5;
 image.segments[0].bytes=sizeof(spawn_grant.image)+1;
 CHECK(grant(2,&image,64)==SF_NO_SPACE);
 image.segments[0].bytes=SF_FRAME_BYTES;
 CHECK(!spawn_grant.target&&!spawn_grant.ticket&&!spawn_ticket_seq&&next_pid==42&&!space_calls);

 /* If a later copy fails, discard all bytes copied for the unpublished grant. */
 static uint8_t second[SF_FRAME_BYTES];
 image.count=2;
 image.segments[1]=(SfLoadSegment){SF_FRAME_BYTES,SF_FRAME_BYTES,(uintptr_t)second,3,0};
 core_copy_in_blocked=(uintptr_t)second;
 CHECK(grant(2,&image,64)==SF_DENIED&&!spawn_grant.target&&!spawn_grant.bytes);
 CHECK(!spawn_grant.image[0]&&!spawn_grant.image[SF_FRAME_BYTES-1]&&!spawn_ticket_seq);
 core_copy_in_blocked=0;
 image.count=1;

 long ticket=grant(2,&image,64);
 CHECK(ticket>0&&next_pid==42&&!space_calls&&grant(2,&image,64)==SF_BUSY);
 memset(segment,0x79,sizeof(segment));image.entry=1;image.grant_bundle=1;
 CHECK(redeem((uint64_t)ticket)==SF_DENIED);
 current=2;
 CHECK(redeem((uint64_t)ticket)==SF_DENIED&&grant(0,0,0)==SF_DENIED);
 current=1;
 CHECK(call(SYS_SPAWN_REDEEM,ticket,1,0)==SF_INVALID);
 CHECK(redeem((uint64_t)ticket | (1ull<<32))==SF_STALE_HANDLE&&next_pid==42&&!space_calls);
 CHECK(call(SYS_SPAWN_LIMITED,0,64,0)==SF_DENIED);
 CHECK(redeem((uint64_t)ticket)==42&&next_pid==43&&space_calls==1);
 Task*child=&tasks[3];
 CHECK(child->state==T_READY&&child->page_limit==64&&child->frame->rip==SF_BASE);
 CHECK(mock_pages[0][0]==0x5a&&mock_pages[0][SF_FRAME_BYTES-1]==0x5a);
 const SfBootArgs*args=(const void*)mock_pages[17];
 CHECK(args->pid==42&&!args->manager&&!args->service&&!args->bundle);
 CHECK(redeem((uint64_t)ticket)==SF_DENIED&&!spawn_grant.image[0]);

 current=0;image=plan();
 long cancelled=grant(2,&image,64);
 CHECK(cancelled>ticket&&grant(0,0,0)==SF_OK&&!spawn_grant.target);
 long replacement=grant(2,&image,64);
 current=1;
 CHECK(replacement>cancelled&&redeem((uint64_t)cancelled)==SF_STALE_HANDLE);
 current=0;task_dead(&tasks[1],-1);
 CHECK(!spawn_grant.target&&grant(2,&image,64)==SF_NOT_FOUND);
 service(1,4);current=1;
 CHECK(redeem((uint64_t)replacement)==SF_DENIED);
 current=0;
 long too_small=grant(4,&image,1);current=1;
 CHECK(too_small>replacement&&redeem((uint64_t)too_small)==SF_NO_SPACE&&next_pid==44);
 CHECK(freed_pid==43&&!spawn_grant.target&&redeem((uint64_t)too_small)==SF_DENIED);
 printf("SPAWN GRANT PASS: %u checks; authority, image snapshot, revocation, replay and rollback\n",checks);
 return 0;
}
