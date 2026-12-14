/* 文件层：把 DOOM 的 stdio/WAD 读取接到 Root 的文件 RPC。
 * 目录句柄来自 BootArgs.root_cap（guit 以只读方式授予 /disk/games）；
 * 每次读取都是独立的 pread，端口不需要维护文件游标。 */
#include "port.h"
#include <string.h>

static SfFileClient client;
static uint64_t root;
uint32_t sf_doom_pid;

int sf_doom_files_init(uint32_t manager, uint32_t reply, uint32_t root_cap, uint32_t pid)
{
    if (sf_file_client_init(&client, manager, reply, 3000)) return -1;
    if (root_cap) root = root_cap;
    else {
        int64_t found = sf_file_root(&client);
        if (found < 0) return -1;
        root = (uint64_t)found;
    }
    sf_doom_pid = pid;
    return 0;
}

/* 启动器授予的是 /disk/games，引擎拿到的路径可能是 "doom1.wad" 或绝对路径；
 * 绝对路径按根目录内的相对路径解释，失败时退回最后一段文件名。 */
static const char *normalize(const char *path, char *buffer, size_t bytes)
{
    while (*path == '/') path++;
    if (strlen(path) >= bytes) return 0;
    strcpy(buffer, path);
    return buffer;
}

int64_t sf_doom_file_open(const char *path, uint32_t mode)
{
    char buffer[256];
    const char *name = normalize(path, buffer, sizeof(buffer));
    if (!name) return SF_INVALID;
    int64_t handle = sf_file_openat(&client, root, name, mode);
    if (handle >= 0) return handle;
    const char *slash = strrchr(name, '/');
    if (slash && slash[1]) return sf_file_openat(&client, root, slash + 1, mode);
    return handle;
}

int64_t sf_doom_file_pread(uint64_t handle, void *buffer, size_t bytes, uint64_t offset)
{
    return sf_file_pread(&client, handle, buffer, bytes, offset);
}

int64_t sf_doom_file_stat(uint64_t handle, SfFileStat *info)
{
    return sf_file_stat(&client, handle, info);
}

int64_t sf_doom_file_close(uint64_t handle)
{
    return sf_file_close(&client, handle);
}
