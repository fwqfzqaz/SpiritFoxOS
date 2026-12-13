/* 有界 ACPI 发掘：经 SfPhysRead 回调逐段读取物理内存，校验 RSDP→
 * RSDT/XSDT→DMAR 表（魔数、长度、校验和）。DMAR 仅接受单一 DRHD、
 * 段 0、include-all 或显式 0 号总线端点 scope 的布局，其余一律关闭
 * （fail closed）——不支持的拓扑拒绝启用 VT-d。 */
#include "iommu.h"
static uint16_t u16(const uint8_t*p){uint16_t x;memcpy(&x,p,2);return x;}
static uint32_t u32(const uint8_t*p){uint32_t x;memcpy(&x,p,4);return x;}
static uint64_t u64(const uint8_t*p){uint64_t x;memcpy(&x,p,8);return x;}
/* ACPI 表校验和：按 256 字节分块累加，总和为零视为有效。 */
static int checksum(SfPhysRead read,void*c,uint64_t address,uint32_t bytes){
 if(address>UINT64_MAX-bytes)return 0;uint8_t block[256],sum=0;
 for(unsigned off=0;off<bytes;){unsigned n=bytes-off;if(n>sizeof(block))n=sizeof(block);if(read(c,address+off,block,n))return 0;for(unsigned i=0;i<n;i++)sum+=block[i];off+=n;}return !sum;
}
/* 读取并校验单张 ACPI 表头（魔数、长度 36–4096、校验和）。 */
static int table(SfPhysRead read,void*c,uint64_t address,const char*magic,uint32_t*bytes){
 uint8_t h[36];if(read(c,address,h,sizeof(h))||memcmp(h,magic,4))return SF_BAD_FORMAT;
 *bytes=u32(h+4);return *bytes>=36&&*bytes<=4096&&checksum(read,c,address,*bytes)?0:SF_BAD_FORMAT;
}
static void record_apic(uint32_t*ids,uint32_t*count,uint32_t id){
 for(unsigned i=0;i<*count;i++)if(ids[i]==id)return;
 if(*count<SF_MAX_CPUS){ids[*count]=id;(*count)++;}
}
/* 解析 MADT 中启用的 type 0 和 type 9 处理器记录。保留 type 9 的完整 32 位 ID。 */
int sf_acpi_madt(SfPhysRead read,void*c,uint64_t rsdp,SfMadtInfo*out){
 memset(out,0,sizeof(*out));if(!rsdp)return SF_NOT_FOUND;uint8_t r[36];if(read(c,rsdp,r,20)||memcmp(r,"RSD PTR ",8)||!checksum(read,c,rsdp,20))return SF_BAD_FORMAT;
 uint64_t root=u32(r+16);unsigned stride=4;uint32_t bytes;
 if(r[15]>=2){if(read(c,rsdp,r,36)||u32(r+20)<36||u32(r+20)>4096||!checksum(read,c,rsdp,u32(r+20)))return SF_BAD_FORMAT;if(u64(r+24)){root=u64(r+24);stride=8;}}
 if(table(read,c,root,stride==8?"XSDT":"RSDT",&bytes)||(bytes-36)%stride)return SF_BAD_FORMAT;
 uint64_t madt=0;for(unsigned off=36;off<bytes;off+=stride){uint8_t e[8]={0},sig[4];if(read(c,root+off,e,stride))return SF_BAD_FORMAT;uint64_t address=stride==8?u64(e):u32(e);if(read(c,address,sig,4))return SF_BAD_FORMAT;if(!memcmp(sig,"APIC",4)){if(madt)return SF_BAD_FORMAT;madt=address;}}
 if(!madt)return SF_NOT_FOUND;if(table(read,c,madt,"APIC",&bytes)||bytes<44)return SF_BAD_FORMAT;
 uint8_t h[44];if(read(c,madt,h,44))return SF_BAD_FORMAT;
 SfMadtInfo topology={0};topology.lapic_base=u32(h+36);
 unsigned off=44;
 while(off<bytes){
  uint8_t e[4];if(bytes-off<4||read(c,madt+off,e,4))return SF_BAD_FORMAT;
  unsigned type=e[0],n=e[1];if(n<4||n>bytes-off)return SF_BAD_FORMAT;
  if(type==0){
   uint8_t lapic[8];
   if(n<sizeof(lapic)||read(c,madt+off,lapic,sizeof(lapic)))return SF_BAD_FORMAT;
   if((u32(lapic+4)&1)&&lapic[3]!=UINT8_MAX)record_apic(topology.apic_ids,&topology.count,lapic[3]);
  }else if(type==9){
   uint8_t x2apic[16];
   if(n<sizeof(x2apic)||read(c,madt+off,x2apic,sizeof(x2apic))||u16(x2apic+2))return SF_BAD_FORMAT;
   uint32_t id=u32(x2apic+4);
   if((u32(x2apic+8)&1)&&id!=UINT32_MAX)record_apic(topology.x2apic_ids,&topology.x2apic_count,id);
  }
  off+=n;
 }
 if(!topology.count&&!topology.x2apic_count)return SF_NOT_FOUND;
 *out=topology;return SF_OK;
}
int sf_acpi_dmar(SfPhysRead read,void*c,uint64_t rsdp,SfDmarInfo*out){
 memset(out,0,sizeof(*out));if(!rsdp)return SF_NOT_FOUND;uint8_t r[36];if(read(c,rsdp,r,20)||memcmp(r,"RSD PTR ",8)||!checksum(read,c,rsdp,20))return SF_BAD_FORMAT;
 uint64_t root=u32(r+16);unsigned stride=4;uint32_t bytes;
 if(r[15]>=2){if(read(c,rsdp,r,36)||u32(r+20)<36||u32(r+20)>4096||!checksum(read,c,rsdp,u32(r+20)))return SF_BAD_FORMAT;if(u64(r+24)){root=u64(r+24);stride=8;}}
 if(table(read,c,root,stride==8?"XSDT":"RSDT",&bytes)||(bytes-36)%stride)return SF_BAD_FORMAT;
 uint64_t dmar=0;for(unsigned off=36;off<bytes;off+=stride){uint8_t e[8]={0},sig[4];if(read(c,root+off,e,stride))return SF_BAD_FORMAT;uint64_t address=stride==8?u64(e):u32(e);if(read(c,address,sig,4))return SF_BAD_FORMAT;if(!memcmp(sig,"DMAR",4)){if(dmar)return SF_BAD_FORMAT;dmar=address;}}
 if(!dmar)return SF_NOT_FOUND;if(table(read,c,dmar,"DMAR",&bytes)||bytes<48)return SF_BAD_FORMAT;
 uint8_t h[48];if(read(c,dmar,h,48)||h[36]<38||h[36]>63)return SF_BAD_FORMAT;for(unsigned i=38;i<48;i++)if(h[i])return SF_BAD_FORMAT;
 unsigned units=0;for(unsigned off=48;off<bytes;){uint8_t e[16];if(bytes-off<4||read(c,dmar+off,e,4))return SF_BAD_FORMAT;unsigned type=u16(e),n=u16(e+2);if(n<4||n>bytes-off)return SF_BAD_FORMAT;
  /* One DRHD, segment zero; include-all or explicit bus-zero endpoint scopes. */
  if(type!=0||n<16||read(c,dmar+off,e,16)||e[4]>1||e[5]||u16(e+6)||u64(e+8)!=SF_VTD_MMIO||++units!=1)return SF_DENIED;
  if(e[4])memset(out->covered,1,sizeof(out->covered));
  for(unsigned pos=16;pos<n;){uint8_t scope[8];if(n-pos<8||read(c,dmar+off+pos,scope,8)||!scope[0]||scope[0]>5||scope[1]<8||scope[1]>n-pos||((scope[1]-6)&1)||scope[2]||scope[3])return SF_BAD_FORMAT;
   if(scope[0]==1){if(scope[1]!=8||scope[5]||scope[6]>31||scope[7]>7)return SF_DENIED;out->covered[scope[6]*8+scope[7]]=1;}pos+=scope[1];}
  off+=n;
 }
 if(units!=1)return SF_BAD_FORMAT;out->base=SF_VTD_MMIO;return 0;
}
/* FADT 只提取平台电源机制需要的字段：PM1a 控制块、复位寄存器与 RTC
 * 世纪寄存器。表缺失返回 SF_NOT_FOUND，表结构非法返回 SF_BAD_FORMAT。 */
int sf_acpi_fadt(SfPhysRead read,void*c,uint64_t rsdp,SfFadtInfo*out){
 memset(out,0,sizeof(*out));if(!rsdp)return SF_NOT_FOUND;uint8_t r[36];
 if(read(c,rsdp,r,20)||memcmp(r,"RSD PTR ",8)||!checksum(read,c,rsdp,20))return SF_BAD_FORMAT;
 uint64_t root=u32(r+16);unsigned stride=4;uint32_t bytes;
 if(r[15]>=2){if(read(c,rsdp,r,36)||u32(r+20)<36||u32(r+20)>4096||!checksum(read,c,rsdp,u32(r+20)))return SF_BAD_FORMAT;if(u64(r+24)){root=u64(r+24);stride=8;}}
 if(table(read,c,root,stride==8?"XSDT":"RSDT",&bytes)||(bytes-36)%stride)return SF_BAD_FORMAT;
 uint64_t facp=0;
 for(unsigned off=36;off<bytes;off+=stride){uint8_t e[8]={0},sig[4];if(read(c,root+off,e,stride))return SF_BAD_FORMAT;uint64_t address=stride==8?u64(e):u32(e);if(read(c,address,sig,4))return SF_BAD_FORMAT;if(!memcmp(sig,"FACP",4)){if(facp)return SF_BAD_FORMAT;facp=address;}}
 if(!facp)return SF_NOT_FOUND;
 if(table(read,c,facp,"FACP",&bytes)||bytes<116)return SF_BAD_FORMAT;
 uint8_t h[132];unsigned n=bytes<sizeof(h)?bytes:sizeof(h);
 if(read(c,facp,h,n))return SF_BAD_FORMAT;
 out->pm1a_cnt=u32(h+64);out->pm1_cnt_len=h[89];out->rtc_century=h[108];
 if(out->rtc_century==0xff)out->rtc_century=0;
 if(!out->pm1a_cnt&&bytes>=184){uint8_t gas[12];if(!read(c,facp+172,gas,12)&&gas[0]==1){uint64_t address=u64(gas+4);if(address)out->pm1a_cnt=address;}}
 uint32_t flags=u32(h+112);
 if((flags&(1u<<10))&&bytes>=129){
  uint8_t gas[12],value=0;
  if(!read(c,facp+116,gas,12)&&!read(c,facp+128,&value,1)){
   uint8_t space=gas[0],width=gas[1];uint64_t address=u64(gas+4);
   if((space==0||space==1)&&width>=8&&width<=32&&address){
    out->reset_supported=1;out->reset_space=space;out->reset_width=width;
    out->reset_address=address;out->reset_value=value;
   }
  }
 }
 return SF_OK;
}
