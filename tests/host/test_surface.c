#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "surface.h"
static unsigned checks;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"SURFACE FAIL line %d\n",__LINE__);exit(1);}}while(0)

static SfSurfaceInfo info(uint16_t width,uint16_t height){
 SfSurfaceInfo value;
 memset(&value,0,sizeof(value));
 value.size=sizeof(value);
 value.version=SF_SURFACE_VERSION;
 value.shm_id=3;
 value.width=width;
 value.height=height;
 value.stride=(uint16_t)(width*4u);
 value.format=SF_SURFACE_ARGB8888;
 value.buffers=SF_SURFACE_BUFFERS;
 return value;
}

int main(void){
 /* 双缓冲字节数：320×200 恰好 512 KiB，1024×768 为 6 MiB，越界或溢出返回 0 */
 CHECK(sf_surface_bytes(320,200,2)==320u*200u*4u*2u);
 CHECK(sf_surface_bytes(320,200,2)==512000u);
 CHECK(sf_surface_bytes(1024,768,2)==6291456u);
 CHECK(sf_surface_bytes(1024,768,2)<=SF_SHM_SLOT_BYTES);
 CHECK(sf_surface_bytes(65535,65535,2)==0);
 CHECK(sf_surface_bytes(0,200,2)==0);
 CHECK(sf_surface_bytes(320,200,0)==0);

 /* ATTACH 字段校验 */
 SfSurfaceInfo good=info(320,200);
 CHECK(sf_surface_validate(&good,512000)==SF_OK);
 CHECK(sf_surface_validate(&good,511999)==SF_NO_SPACE);
 CHECK(sf_surface_validate(&good,0xffffffffu)==SF_OK);
 CHECK(sf_surface_validate(NULL,512000)==SF_INVALID);
 {
  SfSurfaceInfo bad=good;
  bad.size=sizeof(bad)-4;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.version=SF_SURFACE_VERSION+1;CHECK(sf_surface_validate(&bad,512000)==SF_VERSION_REJECTED);
  bad=good;bad.format=2;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.buffers=1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.flags=1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.width=SF_SURFACE_MIN_WIDTH-1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.width=SF_SURFACE_MAX_WIDTH+1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.height=SF_SURFACE_MIN_HEIGHT-1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.height=SF_SURFACE_MAX_HEIGHT+1;CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
  bad=good;bad.stride=(uint16_t)(good.stride+4);CHECK(sf_surface_validate(&bad,512000)==SF_BAD_FORMAT);
 }
 /* 上限与下限都是合法值 */
 {
  SfSurfaceInfo top=info(SF_SURFACE_MAX_WIDTH,SF_SURFACE_MAX_HEIGHT);
  CHECK(sf_surface_validate(&top,6291456)==SF_OK);
  SfSurfaceInfo bottom=info(SF_SURFACE_MIN_WIDTH,SF_SURFACE_MIN_HEIGHT);
  CHECK(sf_surface_validate(&bottom,512000)==SF_OK);
 }
 /* 尺寸略大时通知 SHM 不足而不是格式错误 */
 CHECK(sf_surface_validate(&good,512000-4)==SF_NO_SPACE);

 /* PRESENT 头字段校验 */
 {
  SfSurfacePresent present;
  memset(&present,0,sizeof(present));
  present.size=sizeof(present);
  present.version=SF_SURFACE_VERSION;
  present.rect_count=1;
  present.rects[0].w=320;present.rects[0].h=200;
  CHECK(sf_surface_present_validate(&present)==SF_OK);
  CHECK(sf_surface_present_validate(NULL)==SF_INVALID);
  present.buffer=2;CHECK(sf_surface_present_validate(&present)==SF_BAD_FORMAT);
  present.buffer=1;present.rect_count=0;CHECK(sf_surface_present_validate(&present)==SF_BAD_FORMAT);
  present.rect_count=SF_SURFACE_RECTS+1;CHECK(sf_surface_present_validate(&present)==SF_BAD_FORMAT);
  present.rect_count=SF_SURFACE_RECTS;CHECK(sf_surface_present_validate(&present)==SF_OK);
  present.size=sizeof(present)-4;CHECK(sf_surface_present_validate(&present)==SF_BAD_FORMAT);
  present.size=sizeof(present);present.version=2;CHECK(sf_surface_present_validate(&present)==SF_VERSION_REJECTED);
 }

 /* damage 裁剪：完全在内不变，越界截断，完全在外返回 0 且不写 */
 {
  SfSurfaceRect rect={10,10,20,20};
  CHECK(sf_surface_clip(&rect,320,200)==1);
  CHECK(rect.x==10&&rect.y==10&&rect.w==20&&rect.h==20);
  rect=(SfSurfaceRect){310,190,20,20};
  CHECK(sf_surface_clip(&rect,320,200)==1);
  CHECK(rect.x==310&&rect.y==190&&rect.w==10&&rect.h==10);
  rect=(SfSurfaceRect){0,0,65535,65535};
  CHECK(sf_surface_clip(&rect,320,200)==1);
  CHECK(rect.w==320&&rect.h==200);
  rect=(SfSurfaceRect){319,199,1,1};
  CHECK(sf_surface_clip(&rect,320,200)==1&&rect.w==1&&rect.h==1);
  rect=(SfSurfaceRect){320,0,4,4};
  CHECK(sf_surface_clip(&rect,320,200)==0);
  CHECK(rect.x==320&&rect.y==0&&rect.w==4&&rect.h==4);
  rect=(SfSurfaceRect){0,200,4,4};
  CHECK(sf_surface_clip(&rect,320,200)==0);
  rect=(SfSurfaceRect){0,0,0,4};
  CHECK(sf_surface_clip(&rect,320,200)==0);
  CHECK(sf_surface_clip(NULL,320,200)==0);
  rect=(SfSurfaceRect){0,0,4,4};
  CHECK(sf_surface_clip(&rect,0,0)==0);
 }

 /* 等比适配：640×400 显示 320×200 恰好铺满；宽屏/竖屏留边 */
 {
  SfSurfaceRect fit;
  CHECK(sf_surface_fit(640,400,320,200,&fit)==1);
  CHECK(fit.x==0&&fit.y==0&&fit.w==640&&fit.h==400);
  CHECK(sf_surface_fit(800,400,320,200,&fit)==1);
  CHECK(fit.x==80&&fit.y==0&&fit.w==640&&fit.h==400);
  CHECK(sf_surface_fit(400,400,320,200,&fit)==1);
  CHECK(fit.x==0&&fit.y==75&&fit.w==400&&fit.h==250);
  CHECK(sf_surface_fit(400,250,320,200,&fit)==1);
  CHECK(fit.x==0&&fit.y==0&&fit.w==400&&fit.h==250);
  CHECK(sf_surface_fit(200,100,320,200,&fit)==1);
  CHECK(fit.x==20&&fit.y==0&&fit.w==160&&fit.h==100);
  CHECK(sf_surface_fit(0,100,320,200,&fit)==0);
  CHECK(sf_surface_fit(100,100,0,200,&fit)==0);
  CHECK(sf_surface_fit(100,100,320,200,NULL)==0);
 }

 /* 最近邻采样：目标像素映射回源坐标，越界返回 0 */
 {
  SfSurfaceRect fit={0,0,640,400};
  uint32_t x=99,y=99;
  CHECK(sf_surface_sample(&fit,320,200,0,0,&x,&y)==1&&x==0&&y==0);
  CHECK(sf_surface_sample(&fit,320,200,639,399,&x,&y)==1&&x==319&&y==199);
  CHECK(sf_surface_sample(&fit,320,200,320,200,&x,&y)==1&&x==160&&y==100);
  CHECK(sf_surface_sample(&fit,320,200,640,0,&x,&y)==0);
  CHECK(sf_surface_sample(&fit,320,200,0,400,&x,&y)==0);
  CHECK(sf_surface_sample(&fit,0,200,0,0,&x,&y)==0);
  SfSurfaceRect offset={80,0,640,400};
  CHECK(sf_surface_sample(&offset,320,200,80,0,&x,&y)==1&&x==0&&y==0);
  CHECK(sf_surface_sample(&offset,320,200,79,0,&x,&y)==0);
 }
 printf("surface checks: %u\n",checks);
 return 0;
}
