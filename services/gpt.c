/* GPT 分区表解析：只依赖块设备视图，不做分配、不写盘。
 *
 * 支持 PMBR + 保护性 MBR 的常规 GPT；条目按 UEFI 规范做 CRC 与范围校验，
 * 分区之间不允许重叠。legacy 固定双卷镜像没有 0xEE 保护分区，返回
 * SF_NOT_FOUND，由上层回退到旧布局。 */
#include "gpt.h"

#define PMBR_TYPE_GPT 0xEEu
#define GPT_SIGNATURE "EFI PART"
#define GPT_HEADER_MIN 92u
#define GPT_ENTRY_MIN 128u
#define GPT_ENTRY_MAX 512u

static uint32_t u32(const uint8_t*p){
 return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static uint64_t u64(const uint8_t*p){
 return(uint64_t)u32(p)|((uint64_t)u32(p+4)<<32);
}
static void put32(uint8_t*p,uint32_t v){
 p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);
}
static int hexval(unsigned char c){
 if(c>='0'&&c<='9')return c-'0';
 if(c>='a'&&c<='f')return c-'a'+10;
 if(c>='A'&&c<='F')return c-'A'+10;
 return-1;
}
static uint32_t crc_update(uint32_t crc,const uint8_t*p,size_t bytes){
 for(size_t i=0;i<bytes;i++){
  crc^=p[i];
  for(unsigned bit=0;bit<8;bit++)crc=(crc&1u)?(crc>>1)^0xEDB88320u:(crc>>1);
 }
 return crc;
}
uint32_t sf_gpt_crc32(const void*data,size_t bytes){
 return~crc_update(0xFFFFFFFFu,(const uint8_t*)data,bytes);
}
int sf_gpt_guid(const char*text,uint8_t out[16]){
 if(!text||!out)return SF_INVALID;
 char raw[32];unsigned n=0;
 for(unsigned i=0;text[i];i++){
  if(text[i]=='-')continue;
  if(n==32||hexval((unsigned char)text[i])<0)return SF_INVALID;
  raw[n++]=text[i];
 }
 if(n!=32)return SF_INVALID;
 /* 前三段按小端、后两段按大端写入，与磁盘上的 GUID 字节序一致。 */
 static const uint8_t order[16]={6,4,2,0,10,8,14,12,16,18,20,22,24,26,28,30};
 for(unsigned i=0;i<16;i++){
  int hi=hexval((unsigned char)raw[order[i]]),lo=hexval((unsigned char)raw[order[i]+1]);
  if(hi<0||lo<0)return SF_INVALID;
  out[i]=(uint8_t)((hi<<4)|lo);
 }
 return 0;
}
static int used_entry(const uint8_t*entry){
 for(unsigned i=0;i<16;i++)if(entry[i])return 1;
 return 0;
}
static int overlap(uint64_t a,uint64_t an,uint64_t b,uint64_t bn){
 return a<=b?b-a<an:a-b<bn;
}
int sf_gpt_parse(const SfFsDev*disk,SfGpt*out){
 if(!out||!sf_fs_dev_ok(disk)||disk->sectors<3)return SF_INVALID;
 memset(out,0,sizeof(*out));
 uint8_t mbr[512];int r=sf_fs_dev_read(disk,0,mbr);if(r)return r;
 /* 先看保护分区：没有 0xEE 就是 legacy/裸盘，与 MBR 签名无关。 */
 unsigned protective=0;
 for(unsigned i=0;i<4;i++)if(mbr[446+i*16+4]==PMBR_TYPE_GPT){protective=1;break;}
 if(!protective)return SF_NOT_FOUND;
 if(mbr[510]!=0x55u||mbr[511]!=0xAAu)return SF_BAD_FORMAT;
 uint8_t hdr[512];r=sf_fs_dev_read(disk,1,hdr);if(r)return r;
 if(memcmp(hdr,GPT_SIGNATURE,8))return SF_BAD_FORMAT;
 uint32_t header_bytes=u32(hdr+12);
 if(header_bytes<GPT_HEADER_MIN||header_bytes>512)return SF_BAD_FORMAT;
 uint32_t stored=u32(hdr+16);put32(hdr+16,0);
 uint32_t actual=sf_gpt_crc32(hdr,header_bytes);put32(hdr+16,stored);
 if(actual!=stored)return SF_BAD_FORMAT;
 uint64_t header_lba=u64(hdr+24),alternate=u64(hdr+32);
 uint64_t first_usable=u64(hdr+40),last_usable=u64(hdr+48);
 uint64_t entries_lba=u64(hdr+72);
 uint32_t entry_count=u32(hdr+80),entry_bytes=u32(hdr+84);
 if(header_lba!=1||!alternate||alternate>=disk->sectors)return SF_BAD_FORMAT;
 if(!entry_count)return SF_BAD_FORMAT;
 if(entry_count>SF_GPT_ENTRY_MAX)return SF_NO_SPACE;
 if(entry_bytes<GPT_ENTRY_MIN||entry_bytes>GPT_ENTRY_MAX||512u%entry_bytes)return SF_BAD_FORMAT;
 if(first_usable<2||last_usable<first_usable||last_usable>=disk->sectors)return SF_BAD_FORMAT;
 if(entries_lba<2||entries_lba>=disk->sectors)return SF_BAD_FORMAT;
 uint64_t entry_total=(uint64_t)entry_count*entry_bytes;
 if(entries_lba+(entry_total+511u)/512u>disk->sectors)return SF_BAD_FORMAT;
 uint8_t sector[512];uint64_t cached=UINT64_MAX;
 uint32_t crc=0xFFFFFFFFu;unsigned count=0;
 for(uint32_t i=0;i<entry_count;i++){
  uint64_t offset=(uint64_t)i*entry_bytes;
  uint64_t lba=entries_lba+offset/512u;
  unsigned shift=(unsigned)(offset%512u);
  if(lba!=cached){r=sf_fs_dev_read(disk,lba,sector);if(r)return r;cached=lba;}
  const uint8_t*entry=sector+shift;
  crc=crc_update(crc,entry,entry_bytes);
  if(!used_entry(entry))continue;
  uint64_t first=u64(entry+32),last=u64(entry+40);
  if(last<first||first<first_usable||last>last_usable)return SF_BAD_FORMAT;
  uint64_t length=last-first+1;
  for(unsigned k=0;k<count;k++)
   if(overlap(first,length,out->parts[k].base,out->parts[k].length))return SF_BAD_FORMAT;
  SfPartition*part=&out->parts[count++];
  memset(part,0,sizeof(*part));
  part->base=first;part->length=length;part->index=i;
  memcpy(part->type,entry,16);memcpy(part->guid,entry+16,16);
  if(!disk->write)part->flags|=SF_PART_FLAG_READ_ONLY;
 }
 if((~crc)!=u32(hdr+88))return SF_BAD_FORMAT;
 memcpy(out->disk_guid,hdr+56,16);
 out->count=count;out->logical_bytes=512;
 return 0;
}
int sf_gpt_find(const SfGpt*g,const uint8_t type[16],unsigned from,unsigned*out){
 if(!g||!type)return SF_INVALID;
 for(unsigned i=0;i<g->count;i++){
  if(g->parts[i].index<from||memcmp(g->parts[i].type,type,16))continue;
  if(out)*out=g->parts[i].index;
  return 0;
 }
 return SF_NOT_FOUND;
}
const SfPartition*sf_gpt_at(const SfGpt*g,unsigned index){
 if(!g)return 0;
 for(unsigned i=0;i<g->count;i++)if(g->parts[i].index==index)return&g->parts[i];
 return 0;
}
