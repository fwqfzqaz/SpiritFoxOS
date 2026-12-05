#include <stdio.h>
#include "../../include/iommu.h"

enum {RSDP=0x20,ROOT=0x80,MADT=0x120};
static uint8_t image[4096];
static unsigned checks,cursor;
#define CHECK(x) do{checks++;if(!(x)){printf("MADT FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)

static void put32(unsigned offset,uint32_t value){memcpy(image+offset,&value,4);}
static void put64(unsigned offset,uint64_t value){memcpy(image+offset,&value,8);}
static void checksum(unsigned offset,unsigned bytes,unsigned field){
 image[offset+field]=0;
 uint8_t sum=0;
 for(unsigned i=0;i<bytes;i++)sum+=image[offset+i];
 image[offset+field]=(uint8_t)(0u-sum);
}
static int physical_read(void*context,uint64_t address,void*output,size_t bytes){
 const uint8_t*data=context;
 if(address>sizeof(image)||bytes>sizeof(image)-address)return 1;
 memcpy(output,data+address,bytes);return 0;
}
static void table_start(int xsdt){
 memset(image,0,sizeof(image));
 memcpy(image+RSDP,"RSD PTR ",8);
 put32(RSDP+16,ROOT);
 if(xsdt){image[RSDP+15]=2;put32(RSDP+20,36);put64(RSDP+24,ROOT);}
 checksum(RSDP,20,8);
 if(xsdt)checksum(RSDP,36,32);
 memcpy(image+ROOT,xsdt?"XSDT":"RSDT",4);
 put32(ROOT+4,xsdt?44:40);
 put64(ROOT+36,MADT);
 checksum(ROOT,xsdt?44:40,9);
 memcpy(image+MADT,"APIC",4);put32(MADT+36,0xfee00000u);
 cursor=MADT+44;
}
static void local_apic(uint8_t id,uint32_t flags){
 image[cursor]=0;image[cursor+1]=8;image[cursor+3]=id;
 put32(cursor+4,flags);cursor+=8;
}
static void x2apic(uint32_t id,uint32_t flags){
 image[cursor]=9;image[cursor+1]=16;
 put32(cursor+4,id);put32(cursor+8,flags);cursor+=16;
}
static int parse(SfMadtInfo*out){
 put32(MADT+4,cursor-MADT);
 checksum(MADT,cursor-MADT,9);
 return sf_acpi_madt(physical_read,image,RSDP,out);
}

int main(void){
 SfMadtInfo info;
 table_start(1);
 local_apic(2,1);local_apic(4,1);local_apic(2,1);
 local_apic(7,2);local_apic(UINT8_MAX,1);
 x2apic(0x12345678,1);x2apic(0x23456778,1);x2apic(0x12345678,1);
 x2apic(0x10000,2);x2apic(UINT32_MAX,1);
 CHECK(parse(&info)==SF_OK&&info.lapic_base==0xfee00000u);
 CHECK(info.count==2&&info.apic_ids[0]==2&&info.apic_ids[1]==4);
 CHECK(info.x2apic_count==2&&info.x2apic_ids[0]==0x12345678&&info.x2apic_ids[1]==0x23456778);

 table_start(0);x2apic(0x01020304,1);
 CHECK(parse(&info)==SF_OK&&!info.count&&info.x2apic_count==1&&info.x2apic_ids[0]==0x01020304);
 table_start(1);local_apic(7,0);x2apic(0x10000,2);
 CHECK(parse(&info)==SF_NOT_FOUND&&!info.count&&!info.x2apic_count);
 table_start(1);
 for(unsigned i=0;i<SF_MAX_CPUS+4;i++)x2apic(0x20000+i,1);
 CHECK(parse(&info)==SF_OK&&info.x2apic_count==SF_MAX_CPUS);
 CHECK(info.x2apic_ids[SF_MAX_CPUS-1]==0x20000+SF_MAX_CPUS-1);

 table_start(1);local_apic(2,1);
 image[cursor]=9;image[cursor+1]=12;cursor+=12;
 CHECK(parse(&info)==SF_BAD_FORMAT&&!info.count&&!info.x2apic_count&&!info.lapic_base);
 table_start(1);local_apic(2,1);
 image[cursor+2]=1;x2apic(0x10000,1);
 CHECK(parse(&info)==SF_BAD_FORMAT&&!info.count&&!info.x2apic_count);
 table_start(1);x2apic(0x10000,1);
 CHECK(parse(&info)==SF_OK);
 image[MADT+44+4]^=1;
 CHECK(sf_acpi_madt(physical_read,image,RSDP,&info)==SF_BAD_FORMAT&&!info.x2apic_count);
 printf("MADT PASS: %u checks; RSDT/XSDT, 32-bit IDs, duplicate and disabled records, bounds and checksum\n",checks);
 return 0;
}
