/* sf-doom 入口：初始化文件层，补齐缺省命令行，然后交给 doomgeneric。
 * 平台层只依赖 D0 的 surface 协议、输入环、文件 RPC 与时钟，不引入
 * SDL/X11/Wayland，也不新增内核系统调用。 */
#include "port.h"
#include "arguments.h"
#include <string.h>

void doomgeneric_Create(int argc, char **argv);
void doomgeneric_Tick(void);

uint32_t sf_doom_manager;
uint32_t sf_doom_reply;

#define SF_DOOM_ARGV_MAX 32u

static int has_option(char **argv, unsigned argc, const char *name)
{
    for (unsigned i = 0; i < argc; i++)
        if (!strcmp(argv[i], name)) return 1;
    return 0;
}

long sf_main(const SfBootArgs *boot, size_t bytes)
{
    if (sf_boot_arguments_validate(boot, bytes)) return 1;
    sf_doom_manager = boot->manager;
    sf_doom_reply = boot->service;
    if (sf_doom_files_init(boot->manager, boot->service, boot->root_cap, boot->pid)) {
        sf_log("DOOM: file layer init failed\n");
        return 2;
    }

    static char *argv[SF_DOOM_ARGV_MAX];
    unsigned argc = 0;
    argv[argc++] = "doom";
    for (unsigned i = 0; i < boot->argc && argc + 4 < SF_DOOM_ARGV_MAX; i++) {
        const char *argument = sf_argument(boot, bytes, i);
        if (argument) argv[argc++] = (char *)argument;
    }
    if (!has_option(argv, argc, "-iwad")) {
        argv[argc++] = "-iwad";
        argv[argc++] = "doom1.wad";
    }
    if (!has_option(argv, argc, "-mb")) {
        argv[argc++] = "-mb";
        argv[argc++] = "6";
    }
    if (!has_option(argv, argc, "-nosound")) argv[argc++] = "-nosound";
    if (!has_option(argv, argc, "-nomouse")) argv[argc++] = "-nomouse";

    sf_log("DOOM: starting\n");
    doomgeneric_Create((int)argc, argv);
    for (;;) doomgeneric_Tick();
    return 0;
}
