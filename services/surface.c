#include "surface.h"
/* surface 参数校验、damage 裁剪与最近邻缩放：纯整数运算，无 libc。
 * wm 只在 attach/present 时调用这些函数，像素搬运仍由 wm 自己完成。 */

uint32_t sf_surface_bytes(uint16_t width,uint16_t height,uint16_t buffers){
 uint64_t bytes=(uint64_t)width*height*4u*buffers;
 return bytes>SF_SHM_SLOT_BYTES?0u:(uint32_t)bytes;
}

static int valid_extent(uint16_t value,uint16_t minimum,uint16_t maximum){
 return value>=minimum&&value<=maximum;
}

int sf_surface_validate(const SfSurfaceInfo*info,uint32_t shm_bytes){
 if(!info)return SF_INVALID;
 if(info->size!=sizeof(*info))return SF_BAD_FORMAT;
 if(info->version!=SF_SURFACE_VERSION)return SF_VERSION_REJECTED;
 if(info->format!=SF_SURFACE_ARGB8888)return SF_BAD_FORMAT;
 if(info->buffers!=SF_SURFACE_BUFFERS)return SF_BAD_FORMAT;
 if(info->flags)return SF_BAD_FORMAT;
 if(!valid_extent(info->width,SF_SURFACE_MIN_WIDTH,SF_SURFACE_MAX_WIDTH))return SF_BAD_FORMAT;
 if(!valid_extent(info->height,SF_SURFACE_MIN_HEIGHT,SF_SURFACE_MAX_HEIGHT))return SF_BAD_FORMAT;
 if((uint32_t)info->stride!=(uint32_t)info->width*4u)return SF_BAD_FORMAT;
 uint32_t bytes=sf_surface_bytes(info->width,info->height,info->buffers);
 if(!bytes||shm_bytes<bytes)return SF_NO_SPACE;
 return SF_OK;
}

int sf_surface_present_validate(const SfSurfacePresent*present){
 if(!present)return SF_INVALID;
 if(present->size!=sizeof(*present))return SF_BAD_FORMAT;
 if(present->version!=SF_SURFACE_VERSION)return SF_VERSION_REJECTED;
 if(present->buffer>=SF_SURFACE_BUFFERS)return SF_BAD_FORMAT;
 if(!present->rect_count||present->rect_count>SF_SURFACE_RECTS)return SF_BAD_FORMAT;
 return SF_OK;
}

int sf_surface_clip(SfSurfaceRect*rect,uint32_t width,uint32_t height){
 if(!rect||!width||!height)return 0;
 uint32_t x=rect->x,y=rect->y,w=rect->w,h=rect->h;
 if(!w||!h||x>=width||y>=height)return 0;
 if(w>width-x)w=width-x;
 if(h>height-y)h=height-y;
 if(w>UINT16_MAX)w=UINT16_MAX;
 if(h>UINT16_MAX)h=UINT16_MAX;
 rect->w=(uint16_t)w;rect->h=(uint16_t)h;
 return 1;
}

int sf_surface_fit(uint32_t dest_width,uint32_t dest_height,
                   uint32_t source_width,uint32_t source_height,SfSurfaceRect*out){
 if(!out||!dest_width||!dest_height||!source_width||!source_height)return 0;
 uint64_t w,h;
 if((uint64_t)source_width*dest_height<=(uint64_t)source_height*dest_width){
  /* 源更窄（或等宽高比）：以目标高度为准。 */
  h=dest_height;
  w=(uint64_t)source_width*dest_height/source_height;
 }else{
  w=dest_width;
  h=(uint64_t)source_height*dest_width/source_width;
 }
 if(!w||!h||w>UINT16_MAX||h>UINT16_MAX)return 0;
 out->x=(uint16_t)((dest_width-(uint32_t)w)/2u);
 out->y=(uint16_t)((dest_height-(uint32_t)h)/2u);
 out->w=(uint16_t)w;
 out->h=(uint16_t)h;
 return 1;
}

int sf_surface_sample(const SfSurfaceRect*fit,uint32_t source_width,uint32_t source_height,
                      uint32_t x,uint32_t y,uint32_t*out_x,uint32_t*out_y){
 if(!fit||!out_x||!out_y||!fit->w||!fit->h||!source_width||!source_height)return 0;
 if(x<fit->x||y<fit->y)return 0;
 uint32_t dx=x-fit->x,dy=y-fit->y;
 if(dx>=fit->w||dy>=fit->h)return 0;
 uint32_t sx=(uint32_t)((uint64_t)dx*source_width/fit->w);
 uint32_t sy=(uint32_t)((uint64_t)dy*source_height/fit->h);
 if(sx>=source_width)sx=source_width-1u;
 if(sy>=source_height)sy=source_height-1u;
 *out_x=sx;*out_y=sy;
 return 1;
}
