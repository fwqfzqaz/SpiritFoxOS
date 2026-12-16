"""兼容入口：生成带持久化卷的可写盘镜像。

卷 1 放系统资源，卷 2 预置空版本清单（generation 8），与既有持久化测试
期望的初始代次保持一致。旧的双银行 SFTXN 格式已删除。"""
from mkfat import create as create_fat32


def create(files, generation=8):
    return create_fat32(files, generation=generation)
