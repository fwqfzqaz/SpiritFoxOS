"""兼容入口：生成只读资源盘。

旧的 SFRFS1/SFRFS2 构建器已删除，磁盘统一为双 FAT32 卷。保留本模块名与
create() 签名，避免测试与脚本大范围改动；format/image_bytes 参数不再有
意义，卷大小由内核布局固定为 64 MiB。"""
from mkfat import create as create_fat32


def create(files, image_bytes=None, format=1):
    if image_bytes is not None and image_bytes < 0:
        raise ValueError('invalid image size')
    if format not in (1, 2):
        raise ValueError('unsupported legacy format id')
    return create_fat32(files)
