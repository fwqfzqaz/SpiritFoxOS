#ifndef SF_GPT_H
#define SF_GPT_H
#include "fs_driver.h"
/* GPT 分区表解析（只读、无分配、固定 512 字节逻辑扇区）。
 *
 * 分区层只回答"这块盘上有哪些区域"：每个 SfPartition 给出起始 LBA 与长度，
 * 文件系统驱动再通过 sf_fs_dev_partition 拿到该区域的卷内视图，永远看不到
 * 其它分区。解析失败必须可诊断：没有 GPT 返回 SF_NOT_FOUND（legacy 固定
 * 布局继续可用），PMBR/头/条目损坏返回 SF_BAD_FORMAT，条目超过本实现的
 * 固定上限返回 SF_NO_SPACE。 */
#define SF_GPT_ENTRY_MAX 16
/* 分区标志：底层设备没有写回调时置位，挂载器据此强制只读。 */
#define SF_PART_FLAG_READ_ONLY (1u<<0)
/* Microsoft 基本数据分区（FAT32/exFAT 使用的类型 GUID）。 */
#define SF_GPT_GUID_BASIC_DATA "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
/* Linux 文件系统数据分区（ext2 数据卷 /persist 使用的类型 GUID）。 */
#define SF_GPT_GUID_LINUX_DATA "0FC63DAF-8483-4772-8E79-3D69D8477DE4"

typedef struct {
 uint64_t base,length;  /* 分区起始 LBA 与扇区数 */
 unsigned index,flags;  /* 条目序号与 SF_PART_FLAG_* */
 uint8_t type[16],guid[16];
} SfPartition;

typedef struct {
 SfPartition parts[SF_GPT_ENTRY_MAX];
 unsigned count,flags;
 uint8_t disk_guid[16];
 uint64_t logical_bytes;
} SfGpt;

/* UEFI 规范的 CRC32（反射多项式 0xEDB88320），用于头与条目数组校验。 */
uint32_t sf_gpt_crc32(const void*data,size_t bytes);
/* 文本 GUID 转磁盘字节序：前三段小端，后两段大端；接受带/不带连字符。 */
int sf_gpt_guid(const char*text,uint8_t out[16]);
/* 解析整盘设备视图；disk->base 应为 0。 */
int sf_gpt_parse(const SfFsDev*disk,SfGpt*out);
/* 从序号 from 起查找第一个类型匹配的分区；out 返回条目序号。 */
int sf_gpt_find(const SfGpt*g,const uint8_t type[16],unsigned from,unsigned*out);
/* 按条目序号取分区，未使用或不存在返回 0。 */
const SfPartition*sf_gpt_at(const SfGpt*g,unsigned index);
#endif
